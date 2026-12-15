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
 * aux_table_vector_store.cpp - v1 IVectorIndexStore backed by CUBRID auxiliary tables
 */

#include "aux_table_vector_store.hpp"

#include "btree.h"
#include "dbtype.h"
#include "error_code.h"
#include "error_manager.h"
#include "heap_file.h"
#include "locator_sr.h"
#include "lock_manager.h"
#include "log_manager.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "oid.h"
#include "record_descriptor.hpp"
#include "thread_entry.hpp"
#include "xserver_interface.h"

#include <cstring>
#include <exception>
#include <unordered_map>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubvector
{

  namespace
  {
    thread_local bool tl_in_vector_aux_write = false;

    constexpr uint32_t META_BLOB_MAGIC = 0x564D4554u; /* "VMET" */
    constexpr uint32_t NODE_BLOB_MAGIC = 0x564E4F44u; /* "VNOD" */
    constexpr uint32_t VEC_BLOB_MAGIC = 0x56564543u;  /* "VVEC" */

    template <typename T>
    inline void
    append_le (std::vector<uint8_t> &out, T val)
    {
      const uint8_t *p = reinterpret_cast<const uint8_t *> (&val);
      out.insert (out.end (), p, p + sizeof (T));
    }

    template <typename T>
    inline bool
    read_le (const uint8_t *data, size_t len, size_t &off, T &val) noexcept
    {
      if (off + sizeof (T) > len)
	{
	  return false;
	}
      std::memcpy (&val, data + off, sizeof (T));
      off += sizeof (T);
      return true;
    }

    /* Resolve class OID (trying both bare name and dba.<name> if needed). */
    int
    find_aux_class_oid (cubthread::entry *thread_p, const char *table_name, OID &out_oid) noexcept
    {
      OID_SET_NULL (&out_oid);
      if (table_name == nullptr || table_name[0] == '\0')
	{
	  return ER_FAILED;
	}

      LC_FIND_CLASSNAME res = xlocator_find_class_oid (thread_p, table_name, &out_oid, IS_LOCK);
      if (res == LC_CLASSNAME_EXIST && !OID_ISNULL (&out_oid))
	{
	  return NO_ERROR;
	}

      if (std::strchr (table_name, '.') == nullptr)
	{
	  std::string qualified = std::string ("dba.") + table_name;
	  res = xlocator_find_class_oid (thread_p, qualified.c_str (), &out_oid, IS_LOCK);
	  if (res == LC_CLASSNAME_EXIST && !OID_ISNULL (&out_oid))
	    {
	      return NO_ERROR;
	    }
	}

      return ER_LC_UNKNOWN_CLASSNAME;
    }

    /* Extract attribute IDs (mapped by SQL def_order) & B-tree IDs from class representation. */
    int
    resolve_table_layout (cubthread::entry *thread_p, const OID &cls_oid, HFID &out_hfid,
			  std::vector<ATTR_ID> &out_col_ids,
			  std::vector<BTID> &out_btids, std::vector<int> &out_btid_first_def_order) noexcept
    {
      HFID_SET_NULL (&out_hfid);
      bool found_info = false;
      if (heap_get_class_info (thread_p, &cls_oid, &out_hfid, nullptr, &found_info) != NO_ERROR || !found_info
	  || HFID_IS_NULL (&out_hfid))
	{
	  return ER_FAILED;
	}

      int cache_idx = -1;
      OID cls_oid_mut = cls_oid;
      OR_CLASSREP *repr = heap_classrepr_get (thread_p, &cls_oid_mut, nullptr, NULL_REPRID, &cache_idx);
      if (repr == nullptr)
	{
	  return ER_FAILED;
	}

      out_col_ids.assign (static_cast<size_t> (repr->n_attributes), -1);
      for (int i = 0; i < repr->n_attributes; ++i)
	{
	  const OR_ATTRIBUTE &att = repr->attributes[i];
	  if (att.def_order >= 0 && att.def_order < repr->n_attributes)
	    {
	      out_col_ids[static_cast<size_t> (att.def_order)] = att.id;
	    }
	}

      for (int i = 0; i < repr->n_indexes; ++i)
	{
	  const OR_INDEX &idx = repr->indexes[i];
	  out_btids.push_back (idx.btid);
	  int first_def_order = (idx.n_atts > 0 && idx.atts != nullptr) ? idx.atts[0]->def_order : -1;
	  out_btid_first_def_order.push_back (first_def_order);
	}

      heap_classrepr_free_and_init (repr, &cache_idx);
      return NO_ERROR;
    }

    /* Read VARBIT payload bytes from a DB_VALUE (deep copy into std::vector<uint8_t>). */
    bool
    extract_varbit_bytes (const DB_VALUE *val, std::vector<uint8_t> &out) noexcept
    {
      if (val == nullptr || DB_IS_NULL (val))
	{
	  return false;
	}
      DB_TYPE t = DB_VALUE_TYPE (val);
      if (t != DB_TYPE_VARBIT && t != DB_TYPE_BIT)
	{
	  return false;
	}
      int bit_len = 0;
      const char *ptr = db_get_bit (val, &bit_len);
      if (ptr == nullptr || bit_len <= 0 || (bit_len % 8) != 0)
	{
	  return false;
	}
      const size_t nbytes = static_cast<size_t> (bit_len / 8);
      out.assign (reinterpret_cast<const uint8_t *> (ptr),
		  reinterpret_cast<const uint8_t *> (ptr) + nbytes);
      return true;
    }

    /* Read RECDES using an already-initialized HEAP_SCANCACHE (e.g., modify scancache with dirty/latest snapshot). */
    int
    read_record_with_scancache (cubthread::entry *thread_p, const OID &cls_oid, const OID &inst_oid,
				HEAP_SCANCACHE &scan_cache, std::vector<char> &buf, RECDES &out_recdes,
				bool &out_found) noexcept
    {
      out_found = false;
      OID cls_mut = cls_oid;
      size_t cap = (buf.size () >= 4096) ? buf.size () : 4096;
      for (int attempt = 0; attempt < 6; ++attempt)
	{
	  buf.resize (cap);
	  out_recdes.data = buf.data ();
	  out_recdes.area_size = static_cast<int> (buf.size ());
	  out_recdes.length = 0;
	  out_recdes.type = REC_UNKNOWN;

	  SCAN_CODE sc = heap_get_visible_version (thread_p, &inst_oid, &cls_mut, &out_recdes, &scan_cache,
						   COPY, NULL_CHN, HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	  if (sc == S_SUCCESS)
	    {
	      out_found = true;
	      return NO_ERROR;
	    }
	  else if (sc == S_DOESNT_FIT)
	    {
	      cap = (out_recdes.length > 0) ? (static_cast<size_t> (out_recdes.length) + 128) : (cap * 4);
	      continue;
	    }
	  else if (sc == S_DOESNT_EXIST || sc == S_SNAPSHOT_NOT_SATISFIED)
	    {
	      out_found = false;
	      return NO_ERROR;
	    }
	  else
	    {
	      return ER_FAILED;
	    }
	}
      return ER_FAILED;
    }

    /* Read latest committed/self-modified RECDES for a writer holding acquire_write_lock(). */
    int
    read_latest_record_for_write (cubthread::entry *thread_p, const OID &cls_oid, const HFID &hfid,
				  const OID &inst_oid, std::vector<char> &buf, RECDES &out_recdes,
				  bool &out_found) noexcept
    {
      out_found = false;
      HEAP_SCANCACHE scan_cache;
      OID cls_mut = cls_oid;
      HFID hfid_mut = hfid;
      if (heap_scancache_start_modify (thread_p, &scan_cache, &hfid_mut, &cls_mut, SINGLE_ROW_UPDATE, nullptr)
	  != NO_ERROR)
	{
	  return ER_FAILED;
	}
      int err = read_record_with_scancache (thread_p, cls_oid, inst_oid, scan_cache, buf, out_recdes, out_found);
      heap_scancache_end_modify (thread_p, &scan_cache);
      return err;
    }

    /* Read visible RECDES by OID into a deep-copied buffer. */
    int
    read_visible_record (cubthread::entry *thread_p, const OID &cls_oid, const OID &inst_oid,
			 std::vector<char> &buf, RECDES &out_recdes, bool &out_found) noexcept
    {
      out_found = false;
      HEAP_SCANCACHE scan_cache;
      OID cls_mut = cls_oid;
      HFID hfid = HFID_INITIALIZER;
      bool found_info = false;
      if (heap_get_class_info (thread_p, &cls_oid, &hfid, nullptr, &found_info) != NO_ERROR || !found_info)
	{
	  return ER_FAILED;
	}

      if (heap_scancache_start (thread_p, &scan_cache, &hfid, &cls_mut, true,
				logtb_get_mvcc_snapshot (thread_p)) != NO_ERROR)
	{
	  return ER_FAILED;
	}

      int err = read_record_with_scancache (thread_p, cls_oid, inst_oid, scan_cache, buf, out_recdes, out_found);
      heap_scancache_end (thread_p, &scan_cache);
      return err;
    }

    int
    read_committed_record_fresh_snapshot (cubthread::entry *thread_p, const OID &cls_oid, const HFID &hfid_in,
					  const OID &inst_oid, std::vector<char> &buf, RECDES &out_recdes,
					  bool &out_found) noexcept
    {
      out_found = false;
      HFID hfid = hfid_in;
      if (HFID_IS_NULL (&hfid))
	{
	  bool found_info = false;
	  if (heap_get_class_info (thread_p, &cls_oid, &hfid, nullptr, &found_info) != NO_ERROR || !found_info)
	    {
	      return ER_FAILED;
	    }
	}
      OID cls_mut = cls_oid;
      MVCC_SNAPSHOT local_snap;
      bool holds_vac = false;
      MVCC_SNAPSHOT *snap = (thread_p != nullptr && !thread_is_px_worker (thread_p))
			    ? logtb_get_catalog_read_snapshot (thread_p, &local_snap, &holds_vac)
			    : logtb_get_mvcc_snapshot (thread_p);
      HEAP_SCANCACHE scan_cache;
      if (heap_scancache_start (thread_p, &scan_cache, &hfid, &cls_mut, true, snap) != NO_ERROR)
	{
	  if (holds_vac)
	    {
	      logtb_release_catalog_read_snapshot (thread_p, &local_snap);
	    }
	  return ER_FAILED;
	}
      int err = read_record_with_scancache (thread_p, cls_oid, inst_oid, scan_cache, buf, out_recdes, out_found);
      heap_scancache_end (thread_p, &scan_cache);
      if (holds_vac)
	{
	  logtb_release_catalog_read_snapshot (thread_p, &local_snap);
	}
      return err;
    }

  } /* anonymous namespace */

  ScopedAuxWriteGuard::ScopedAuxWriteGuard () noexcept
    : prev_ (tl_in_vector_aux_write)
  {
    tl_in_vector_aux_write = true;
  }

  ScopedAuxWriteGuard::~ScopedAuxWriteGuard () noexcept
  {
    tl_in_vector_aux_write = prev_;
  }

  bool
  ScopedAuxWriteGuard::is_active () noexcept
  {
    return tl_in_vector_aux_write;
  }

  AuxTableVectorStore::AuxTableVectorStore (const aux_table_handles &handles)
    : handles_ (handles),
      graph_btids_ready_ (!BTID_IS_NULL (&handles_.graph_pk_btid)
			  && !BTID_IS_NULL (&handles_.graph_rowoid_btid)
			  && (!handles_.has_split_vec_table || !BTID_IS_NULL (&handles_.vec_pk_btid)))
  {
  }

  void
  AuxTableVectorStore::invalidate_local_cache () noexcept
  {
    std::unique_lock<std::shared_mutex> lk (btid_mu_);
    graph_btids_ready_ = false;
    BTID_SET_NULL (&handles_.graph_pk_btid);
    BTID_SET_NULL (&handles_.graph_rowoid_btid);
    BTID_SET_NULL (&handles_.vec_pk_btid);
  }

  void
  AuxTableVectorStore::get_split_storage_stats (split_storage_stats &out_stats) const noexcept
  {
    out_stats.storage_format_ver = handles_.has_split_vec_table ? 2 : 1;
    out_stats.split_vec_table = handles_.has_split_vec_table;
    out_stats.split_vec_writes = split_vec_writes_.load (std::memory_order_relaxed);
    out_stats.split_edge_only_updates = split_edge_only_updates_.load (std::memory_order_relaxed);
  }

  int
  AuxTableVectorStore::ensure_graph_btids_resolved (cubthread::entry *thread_p,
						    BTID *out_pk_btid,
						    BTID *out_rowoid_btid,
						    BTID *out_vec_pk_btid) noexcept
  {
    {
      std::shared_lock<std::shared_mutex> lk (btid_mu_);
      if (graph_btids_ready_)
	{
	  if (out_pk_btid != nullptr)
	    {
	      *out_pk_btid = handles_.graph_pk_btid;
	    }
	  if (out_rowoid_btid != nullptr)
	    {
	      *out_rowoid_btid = handles_.graph_rowoid_btid;
	    }
	  if (out_vec_pk_btid != nullptr)
	    {
	      *out_vec_pk_btid = handles_.vec_pk_btid;
	    }
	  return NO_ERROR;
	}
    }
    try
      {
	std::unique_lock<std::shared_mutex> lk (btid_mu_);
	if (!graph_btids_ready_)
	  {
	    HFID hfid_tmp = HFID_INITIALIZER;
	    std::vector<ATTR_ID> col_ids;
	    std::vector<BTID> btids;
	    std::vector<int> first_def_orders;
	    if (resolve_table_layout (thread_p, handles_.graph_cls_oid, hfid_tmp,
				      col_ids, btids, first_def_orders) != NO_ERROR)
	      {
		return ER_FAILED;
	      }
	    BTID pk_btid = BTID_INITIALIZER;
	    BTID rowoid_btid = BTID_INITIALIZER;
	    for (size_t i = 0; i < btids.size (); ++i)
	      {
		if (first_def_orders[i] == 0)
		  {
		    pk_btid = btids[i];
		  }
		else if (first_def_orders[i] == 1)
		  {
		    rowoid_btid = btids[i];
		  }
	      }
	    if (BTID_IS_NULL (&pk_btid) || BTID_IS_NULL (&rowoid_btid))
	      {
		return ER_FAILED;
	      }
	    BTID vec_pk = BTID_INITIALIZER;
	    if (handles_.has_split_vec_table)
	      {
		HFID v_hfid_tmp = HFID_INITIALIZER;
		std::vector<ATTR_ID> v_cols;
		std::vector<BTID> v_btids;
		std::vector<int> v_defs;
		if (resolve_table_layout (thread_p, handles_.vec_cls_oid, v_hfid_tmp, v_cols, v_btids, v_defs)
		    != NO_ERROR)
		  {
		    return ER_FAILED;
		  }
		for (size_t i = 0; i < v_btids.size (); ++i)
		  {
		    if (v_defs[i] == 0)
		      {
			vec_pk = v_btids[i];
		      }
		  }
		if (BTID_IS_NULL (&vec_pk))
		  {
		    return ER_FAILED;
		  }
	      }
	    handles_.graph_pk_btid = pk_btid;
	    handles_.graph_rowoid_btid = rowoid_btid;
	    if (handles_.has_split_vec_table)
	      {
		handles_.vec_pk_btid = vec_pk;
	      }
	    graph_btids_ready_ = true;
	  }
	if (out_pk_btid != nullptr)
	  {
	    *out_pk_btid = handles_.graph_pk_btid;
	  }
	if (out_rowoid_btid != nullptr)
	  {
	    *out_rowoid_btid = handles_.graph_rowoid_btid;
	  }
	if (out_vec_pk_btid != nullptr)
	  {
	    *out_vec_pk_btid = handles_.vec_pk_btid;
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  void
  AuxTableVectorStore::serialize_meta (const vector_index_meta &meta, std::vector<uint8_t> &out)
  {
    out.clear ();
    out.reserve (64);
    append_le<uint32_t> (out, META_BLOB_MAGIC);
    append_le<uint64_t> (out, meta.index_id);
    append_le<int64_t> (out, meta.entry_node_id);
    append_le<int16_t> (out, meta.max_level);
    append_le<int64_t> (out, meta.next_node_id);
    append_le<uint16_t> (out, meta.dim);
    append_le<uint8_t> (out, static_cast<uint8_t> (meta.metric));
    append_le<uint16_t> (out, meta.m);
    append_le<uint16_t> (out, meta.ef_construction);
    append_le<uint8_t> (out, meta.quantization);
    append_le<uint8_t> (out, meta.storage_version);
    append_le<uint64_t> (out, meta.version_epoch);
    if (meta.pq_codebook != nullptr && meta.pq_codebook->is_valid ())
      {
	std::vector<uint8_t> pq_bytes;
	meta.pq_codebook->serialize (pq_bytes);
	append_le<uint32_t> (out, static_cast<uint32_t> (pq_bytes.size ()));
	out.insert (out.end (), pq_bytes.begin (), pq_bytes.end ());
      }
    else
      {
	append_le<uint32_t> (out, 0u);
      }
  }

  bool
  AuxTableVectorStore::deserialize_meta (const uint8_t *data, size_t len, vector_index_meta &out) noexcept
  {
    size_t off = 0;
    uint32_t magic = 0;
    uint8_t metric_u8 = 0;
    if (!read_le (data, len, off, magic) || magic != META_BLOB_MAGIC)
      {
	return false;
      }
    if (!read_le (data, len, off, out.index_id)
	|| !read_le (data, len, off, out.entry_node_id)
	|| !read_le (data, len, off, out.max_level)
	|| !read_le (data, len, off, out.next_node_id)
	|| !read_le (data, len, off, out.dim)
	|| !read_le (data, len, off, metric_u8)
	|| !read_le (data, len, off, out.m)
	|| !read_le (data, len, off, out.ef_construction)
	|| !read_le (data, len, off, out.quantization)
	|| !read_le (data, len, off, out.storage_version)
	|| !read_le (data, len, off, out.version_epoch))
      {
	return false;
      }
    out.metric = static_cast<distance_metric> (metric_u8);
    out.pq_codebook.reset ();
    if (off + sizeof (uint32_t) <= len)
      {
	uint32_t pq_len = 0;
	if (read_le (data, len, off, pq_len) && pq_len > 0 && off + pq_len <= len)
	  {
	    auto cb = std::make_shared<PqCodebook> ();
	    if (cb->deserialize (data + off, pq_len))
	      {
		out.pq_codebook = std::move (cb);
	      }
	  }
      }
    return true;
  }

  bool
  AuxTableVectorStore::deserialize_meta_epoch (const uint8_t *data, size_t len, uint64_t &out_epoch) noexcept
  {
    /* Fixed meta_blob header layout before optional PQ8 codebook:
     * magic(4) + index_id(8) + entry_node_id(8) + max_level(2) + next_node_id(8) +
     * dim(2) + metric(1) + m(2) + ef_construction(2) + quantization(1) + storage_version(1) + version_epoch(8) = 47B. */
    constexpr size_t EPOCH_OFFSET = 4 + 8 + 8 + 2 + 8 + 2 + 1 + 2 + 2 + 1 + 1;
    if (data == nullptr || len < EPOCH_OFFSET + sizeof (uint64_t))
      {
	return false;
      }
    size_t off = 0;
    uint32_t magic = 0;
    if (!read_le (data, len, off, magic) || magic != META_BLOB_MAGIC)
      {
	return false;
      }
    off = EPOCH_OFFSET;
    return read_le (data, len, off, out_epoch);
  }

  bool
  AuxTableVectorStore::extract_graph_node_key_from_recdes (cubthread::entry *thread_p, const OID &graph_cls_oid,
							   ATTR_ID graph_key_attr, const OID &inst_oid, RECDES *recdes,
							   int16_t &out_level, node_id_t &out_node_id) noexcept
  {
    if (thread_p == nullptr || recdes == nullptr || recdes->data == nullptr || recdes->length <= 0
	|| graph_key_attr < 0 || OID_ISNULL (&graph_cls_oid))
      {
	return false;
      }
    try
      {
	OID cls_mut = graph_cls_oid;
	HEAP_CACHE_ATTRINFO attr_info;
	ATTR_ID attrs[1] = { graph_key_attr };
	if (heap_attrinfo_start (thread_p, &cls_mut, 1, attrs, &attr_info) != NO_ERROR)
	  {
	    return false;
	  }
	bool ok = false;
	if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, recdes, &attr_info) == NO_ERROR)
	  {
	    DB_VALUE *v = heap_attrinfo_access (graph_key_attr, &attr_info);
	    if (v != nullptr && !DB_IS_NULL (v) && DB_VALUE_TYPE (v) == DB_TYPE_BIGINT)
	      {
		const int64_t raw_key = static_cast<int64_t> (db_get_bigint (v));
		unpack_node_key (raw_key, out_level, out_node_id);
		ok = (out_level >= 0 && out_node_id >= 1);
	      }
	  }
	heap_attrinfo_end (thread_p, &attr_info);
	return ok;
      }
    catch (...)
      {
	return false;
      }
  }

  bool
  AuxTableVectorStore::extract_meta_epoch_from_recdes (cubthread::entry *thread_p, const OID &meta_cls_oid,
						       ATTR_ID meta_blob_attr, const OID &inst_oid, RECDES *recdes,
						       uint64_t &out_version_epoch) noexcept
  {
    if (thread_p == nullptr || recdes == nullptr || recdes->data == nullptr || recdes->length <= 0
	|| meta_blob_attr < 0 || OID_ISNULL (&meta_cls_oid))
      {
	return false;
      }
    try
      {
	OID cls_mut = meta_cls_oid;
	HEAP_CACHE_ATTRINFO attr_info;
	ATTR_ID attrs[1] = { meta_blob_attr };
	if (heap_attrinfo_start (thread_p, &cls_mut, 1, attrs, &attr_info) != NO_ERROR)
	  {
	    return false;
	  }
	bool ok = false;
	if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, recdes, &attr_info) == NO_ERROR)
	  {
	    DB_VALUE *v = heap_attrinfo_access (meta_blob_attr, &attr_info);
	    if (v != nullptr && !DB_IS_NULL (v))
	      {
		DB_TYPE t = DB_VALUE_TYPE (v);
		if (t == DB_TYPE_VARBIT || t == DB_TYPE_BIT)
		  {
		    int bit_len = 0;
		    const char *bits = db_get_bit (v, &bit_len);
		    if (bits != nullptr && bit_len >= 47 * 8 && (bit_len % 8) == 0)
		      {
			ok = deserialize_meta_epoch (reinterpret_cast<const uint8_t *> (bits),
						     static_cast<size_t> (bit_len / 8), out_version_epoch);
		      }
		  }
	      }
	  }
	heap_attrinfo_end (thread_p, &attr_info);
	return ok;
      }
    catch (...)
      {
	return false;
      }
  }

  bool
  AuxTableVectorStore::extract_vec_node_id_from_recdes (cubthread::entry *thread_p, const OID &vec_cls_oid,
							ATTR_ID vec_id_attr, const OID &inst_oid, RECDES *recdes,
							node_id_t &out_node_id) noexcept
  {
    if (thread_p == nullptr || recdes == nullptr || recdes->data == nullptr || recdes->length <= 0
	|| vec_id_attr < 0 || OID_ISNULL (&vec_cls_oid))
      {
	return false;
      }
    try
      {
	OID cls_mut = vec_cls_oid;
	HEAP_CACHE_ATTRINFO attr_info;
	ATTR_ID attrs[1] = { vec_id_attr };
	if (heap_attrinfo_start (thread_p, &cls_mut, 1, attrs, &attr_info) != NO_ERROR)
	  {
	    return false;
	  }
	bool ok = false;
	if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, recdes, &attr_info) == NO_ERROR)
	  {
	    DB_VALUE *v = heap_attrinfo_access (vec_id_attr, &attr_info);
	    if (v != nullptr && !DB_IS_NULL (v) && DB_VALUE_TYPE (v) == DB_TYPE_BIGINT)
	      {
		out_node_id = static_cast<node_id_t> (db_get_bigint (v));
		ok = (out_node_id >= 1);
	      }
	  }
	heap_attrinfo_end (thread_p, &attr_info);
	return ok;
      }
    catch (...)
      {
	return false;
      }
  }

  std::string
  AuxTableVectorStore::derive_vec_table_name (const char *graph_table_name)
  {
    if (graph_table_name == nullptr || graph_table_name[0] == '\0')
      {
	return {};
      }
    std::string s (graph_table_name);
    constexpr const char *SUFFIX = "_graph";
    constexpr size_t SUFFIX_LEN = 6;
    if (s.size () >= SUFFIX_LEN && s.compare (s.size () - SUFFIX_LEN, SUFFIX_LEN, SUFFIX) == 0)
      {
	s.replace (s.size () - SUFFIX_LEN, SUFFIX_LEN, "_vec");
      }
    else
      {
	s += "_vec";
      }
    return s;
  }

  void
  AuxTableVectorStore::serialize_node (const hnsw_node_record &node, int16_t max_level_hint,
				       std::vector<uint8_t> &out)
  {
    out.clear ();
    out.reserve (48 + node.vec_bytes.size () + node.neighbors.size () * sizeof (int64_t));
    append_le<uint32_t> (out, NODE_BLOB_MAGIC);
    append_le<uint8_t> (out, node.is_deleted ? 1u : 0u);
    append_le<int16_t> (out, node.level);
    append_le<int16_t> (out, max_level_hint);
    append_le<int64_t> (out, node.node_id);
    append_le<uint64_t> (out, node.row_oid.pack_u64 ());
    append_le<float> (out, node.q_min);
    append_le<float> (out, node.q_scale);

    const uint32_t vec_len = static_cast<uint32_t> (node.vec_bytes.size ());
    append_le<uint32_t> (out, vec_len);
    if (vec_len > 0)
      {
	out.insert (out.end (), node.vec_bytes.begin (), node.vec_bytes.end ());
      }

    const uint32_t n_nbrs = static_cast<uint32_t> (node.neighbors.size ());
    append_le<uint32_t> (out, n_nbrs);
    for (node_id_t nb : node.neighbors)
      {
	append_le<int64_t> (out, nb);
      }
  }

  void
  AuxTableVectorStore::serialize_node_edge_only (const hnsw_node_record &node, int16_t max_level_hint,
						 std::vector<uint8_t> &out)
  {
    out.clear ();
    out.reserve (48 + node.neighbors.size () * sizeof (int64_t));
    append_le<uint32_t> (out, NODE_BLOB_MAGIC);
    append_le<uint8_t> (out, node.is_deleted ? 1u : 0u);
    append_le<int16_t> (out, node.level);
    append_le<int16_t> (out, max_level_hint);
    append_le<int64_t> (out, node.node_id);
    append_le<uint64_t> (out, node.row_oid.pack_u64 ());
    append_le<float> (out, 0.0f);
    append_le<float> (out, 0.0f);
    append_le<uint32_t> (out, 0u); /* vec_len = 0: immutable vector lives in __cub_vec_<id>_vec */

    const uint32_t n_nbrs = static_cast<uint32_t> (node.neighbors.size ());
    append_le<uint32_t> (out, n_nbrs);
    for (node_id_t nb : node.neighbors)
      {
	append_le<int64_t> (out, nb);
      }
  }

  void
  AuxTableVectorStore::serialize_vec_payload (float q_min, float q_scale,
					      const std::vector<uint8_t> &vec_bytes,
					      std::vector<uint8_t> &out)
  {
    out.clear ();
    out.reserve (16 + vec_bytes.size ());
    append_le<uint32_t> (out, VEC_BLOB_MAGIC);
    append_le<float> (out, q_min);
    append_le<float> (out, q_scale);
    append_le<uint32_t> (out, static_cast<uint32_t> (vec_bytes.size ()));
    if (!vec_bytes.empty ())
      {
	out.insert (out.end (), vec_bytes.begin (), vec_bytes.end ());
      }
  }

  bool
  AuxTableVectorStore::deserialize_vec_payload (const uint8_t *data, size_t len,
						float &out_q_min, float &out_q_scale,
						std::vector<uint8_t> &out_vec_bytes) noexcept
  {
    try
      {
	size_t off = 0;
	uint32_t magic = 0;
	uint32_t vec_len = 0;
	if (!read_le (data, len, off, magic) || magic != VEC_BLOB_MAGIC
	    || !read_le (data, len, off, out_q_min)
	    || !read_le (data, len, off, out_q_scale)
	    || !read_le (data, len, off, vec_len))
	  {
	    return false;
	  }
	if (off + vec_len > len)
	  {
	    return false;
	  }
	out_vec_bytes.assign (data + off, data + off + vec_len);
	return true;
      }
    catch (...)
      {
	return false;
      }
  }

  bool
  AuxTableVectorStore::deserialize_node (const uint8_t *data, size_t len, hnsw_node_record &out,
					 int16_t *out_max_level_hint) noexcept
  {
    try
      {
	size_t off = 0;
	uint32_t magic = 0;
	uint8_t flags = 0;
	int16_t max_lvl = 0;
	uint64_t row_u64 = 0;
	uint32_t vec_len = 0;
	uint32_t n_nbrs = 0;

	if (!read_le (data, len, off, magic) || magic != NODE_BLOB_MAGIC)
	  {
	    return false;
	  }
	if (!read_le (data, len, off, flags)
	    || !read_le (data, len, off, out.level)
	    || !read_le (data, len, off, max_lvl)
	    || !read_le (data, len, off, out.node_id)
	    || !read_le (data, len, off, row_u64)
	    || !read_le (data, len, off, out.q_min)
	    || !read_le (data, len, off, out.q_scale)
	    || !read_le (data, len, off, vec_len))
	  {
	    return false;
	  }
	if (off + vec_len > len)
	  {
	    return false;
	  }
	out.is_deleted = (flags & 1u) != 0;
	out.row_oid = vec_oid::unpack_u64 (row_u64);
	out.vec_bytes.assign (data + off, data + off + vec_len);
	off += vec_len;

	if (!read_le (data, len, off, n_nbrs))
	  {
	    return false;
	  }
	if (off + static_cast<size_t> (n_nbrs) * sizeof (int64_t) > len)
	  {
	    return false;
	  }
	out.neighbors.resize (n_nbrs);
	for (uint32_t i = 0; i < n_nbrs; ++i)
	  {
	    int64_t nb = INVALID_NODE_ID;
	    if (!read_le (data, len, off, nb))
	      {
		return false;
	      }
	    out.neighbors[i] = nb;
	  }

	if (out_max_level_hint != nullptr)
	  {
	    *out_max_level_hint = max_lvl;
	  }
	return true;
      }
    catch (...)
      {
	return false;
      }
  }

  int
  AuxTableVectorStore::resolve_handles (cubthread::entry *thread_p, uint64_t index_id,
					const char *meta_table_name, const char *graph_table_name,
					aux_table_handles &out_handles,
					bool allow_deferred_graph_btids) noexcept
  {
    try
      {
	out_handles = aux_table_handles{};
	out_handles.index_id = index_id;

	if (find_aux_class_oid (thread_p, meta_table_name, out_handles.meta_cls_oid) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }
	if (find_aux_class_oid (thread_p, graph_table_name, out_handles.graph_cls_oid) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }

	std::vector<ATTR_ID> meta_col_ids;
	std::vector<BTID> meta_btids;
	std::vector<int> meta_first_def_orders;
	if (resolve_table_layout (thread_p, out_handles.meta_cls_oid, out_handles.meta_hfid,
				  meta_col_ids, meta_btids, meta_first_def_orders) != NO_ERROR
	    || meta_col_ids.size () < 2)
	  {
	    return ER_FAILED;
	  }
	out_handles.meta_id_attr = meta_col_ids[0];
	out_handles.meta_blob_attr = meta_col_ids[1];
	for (size_t i = 0; i < meta_btids.size (); ++i)
	  {
	    if (meta_first_def_orders[i] == 0)
	      {
		out_handles.meta_pk_btid = meta_btids[i];
	      }
	  }
	if (BTID_IS_NULL (&out_handles.meta_pk_btid))
	  {
	    return ER_FAILED;
	  }

	std::vector<ATTR_ID> graph_col_ids;
	std::vector<BTID> graph_btids;
	std::vector<int> graph_first_def_orders;
	if (resolve_table_layout (thread_p, out_handles.graph_cls_oid, out_handles.graph_hfid,
				  graph_col_ids, graph_btids, graph_first_def_orders) != NO_ERROR
	    || graph_col_ids.size () < 3)
	  {
	    return ER_FAILED;
	  }
	out_handles.graph_key_attr = graph_col_ids[0];
	out_handles.graph_rowoid_attr = graph_col_ids[1];
	out_handles.graph_blob_attr = graph_col_ids[2];
	for (size_t i = 0; i < graph_btids.size (); ++i)
	  {
	    if (graph_first_def_orders[i] == 0)
	      {
		out_handles.graph_pk_btid = graph_btids[i];
	      }
	    else if (graph_first_def_orders[i] == 1)
	      {
		out_handles.graph_rowoid_btid = graph_btids[i];
	      }
	  }
	if (!allow_deferred_graph_btids
	    && (BTID_IS_NULL (&out_handles.graph_pk_btid) || BTID_IS_NULL (&out_handles.graph_rowoid_btid)))
	  {
	    return ER_FAILED;
	  }

	/* Stage 3 (storage_format_ver=2): auto-detect immutable write-once _vec auxiliary table. */
	std::string vec_table_name = derive_vec_table_name (graph_table_name);
	if (!vec_table_name.empty ()
	    && find_aux_class_oid (thread_p, vec_table_name.c_str (), out_handles.vec_cls_oid) == NO_ERROR)
	  {
	    std::vector<ATTR_ID> vec_col_ids;
	    std::vector<BTID> vec_btids;
	    std::vector<int> vec_first_def_orders;
	    if (resolve_table_layout (thread_p, out_handles.vec_cls_oid, out_handles.vec_hfid,
				      vec_col_ids, vec_btids, vec_first_def_orders) != NO_ERROR
		|| vec_col_ids.size () < 2)
	      {
		return ER_FAILED;
	      }
	    out_handles.vec_id_attr = vec_col_ids[0];
	    out_handles.vec_blob_attr = vec_col_ids[1];
	    for (size_t i = 0; i < vec_btids.size (); ++i)
	      {
		if (vec_first_def_orders[i] == 0)
		  {
		    out_handles.vec_pk_btid = vec_btids[i];
		  }
	      }
	    if (!allow_deferred_graph_btids && BTID_IS_NULL (&out_handles.vec_pk_btid))
	      {
		return ER_FAILED;
	      }
	    out_handles.has_split_vec_table = true;
	  }
	else
	  {
	    /* Legacy single-table v1 index or SPARSE_INV: clear lookup error and stay in v1 mode. */
	    er_clear ();
	    OID_SET_NULL (&out_handles.vec_cls_oid);
	    HFID_SET_NULL (&out_handles.vec_hfid);
	    BTID_SET_NULL (&out_handles.vec_pk_btid);
	    out_handles.has_split_vec_table = false;
	  }

	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  AuxTableVectorStore::read_meta (cubthread::entry *thread_p, vector_index_meta &out_meta) noexcept
  {
    try
      {
	DB_VALUE key;
	db_make_int (&key, 1);

	OID inst_oid = OID_INITIALIZER;
	OID cls_oid = handles_.meta_cls_oid;
	BTID pk_btid = handles_.meta_pk_btid;
	BTREE_SEARCH bres = xbtree_find_unique (thread_p, &pk_btid, S_SELECT, &key, &cls_oid, &inst_oid, false);
	if (bres == BTREE_ERROR_OCCURRED)
	  {
	    return ER_FAILED;
	  }

	std::vector<char> rec_buf;
	RECDES recdes;
	bool found = false;
	if (bres == BTREE_KEY_FOUND && !OID_ISNULL (&inst_oid))
	  {
	    if (read_visible_record (thread_p, cls_oid, inst_oid, rec_buf, recdes, found) != NO_ERROR)
	      {
		return ER_FAILED;
	      }
	  }
	if (!found)
	  {
	    /* If a concurrent REBUILD CONCURRENTLY committed a brand-new shadow meta table AFTER this
	     * transaction acquired its statement MVCC snapshot, S_SELECT won't see the newly committed row.
	     * Fall back to a fresh committed catalog-read snapshot without mutating the tx snapshot
	     * (parent-table rows are still strictly filtered by the reader's original MVCC snapshot). */
	    OID_SET_NULL (&inst_oid);
	    bres = xbtree_find_unique_unlocked (thread_p, &pk_btid, S_UPDATE, &key, &cls_oid, &inst_oid, false);
	    if (bres != BTREE_KEY_FOUND || OID_ISNULL (&inst_oid))
	      {
		return ER_FAILED;
	      }
	    if (read_committed_record_fresh_snapshot (thread_p, cls_oid, handles_.meta_hfid, inst_oid,
						      rec_buf, recdes, found) != NO_ERROR || !found)
	      {
		return ER_FAILED;
	      }
	  }

	ATTR_ID attr_ids[1] = { handles_.meta_blob_attr };
	HEAP_CACHE_ATTRINFO attr_info;
	if (heap_attrinfo_start (thread_p, &cls_oid, 1, attr_ids, &attr_info) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }

	int err = NO_ERROR;
	if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &recdes, &attr_info) != NO_ERROR)
	  {
	    err = ER_FAILED;
	  }
	else
	  {
	    DB_VALUE *v = heap_attrinfo_access (handles_.meta_blob_attr, &attr_info);
	    std::vector<uint8_t> blob;
	    if (!extract_varbit_bytes (v, blob) || !deserialize_meta (blob.data (), blob.size (), out_meta))
	      {
		err = ER_FAILED;
	      }
	    else
	      {
		if (!next_node_id_inited_.load (std::memory_order_acquire))
		  {
		    int64_t expected = next_node_id_.load (std::memory_order_relaxed);
		    while (expected < out_meta.next_node_id
			   && !next_node_id_.compare_exchange_weak (expected, out_meta.next_node_id))
		      {
		      }
		    next_node_id_inited_.store (true, std::memory_order_release);
		  }
	      }
	  }

	heap_attrinfo_end (thread_p, &attr_info);
	return err;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  AuxTableVectorStore::update_meta (cubthread::entry *thread_p, const vector_index_meta &meta) noexcept
  {
    try
      {
	ScopedAuxWriteGuard guard;

	std::vector<uint8_t> blob;
	serialize_meta (meta, blob);

	/* Keep local atomic allocator in sync with persisted metadata. */
	int64_t cur = next_node_id_.load (std::memory_order_relaxed);
	while (cur < meta.next_node_id && !next_node_id_.compare_exchange_weak (cur, meta.next_node_id))
	  {
	  }
	next_node_id_inited_.store (true, std::memory_order_release);

	DB_VALUE key;
	db_make_int (&key, 1);

	OID inst_oid = OID_INITIALIZER;
	OID cls_oid = handles_.meta_cls_oid;
	HFID hfid = handles_.meta_hfid;
	BTID pk_btid = handles_.meta_pk_btid;
	BTREE_SEARCH bres = xbtree_find_unique (thread_p, &pk_btid, S_UPDATE, &key, &cls_oid, &inst_oid, false);
	if (bres == BTREE_ERROR_OCCURRED)
	  {
	    return ER_FAILED;
	  }

	HEAP_CACHE_ATTRINFO attr_info;
	if (heap_attrinfo_start (thread_p, &cls_oid, -1, nullptr, &attr_info) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }

	int err = NO_ERROR;
	DB_VALUE id_val, blob_val;
	db_make_int (&id_val, 1);
	db_make_varbit (&blob_val, TP_FLOATING_PRECISION_VALUE,
			reinterpret_cast<DB_CONST_C_BIT> (blob.data ()),
			static_cast<int> (blob.size () * 8));

	HEAP_SCANCACHE scan_cache;
	if (heap_scancache_start_modify (thread_p, &scan_cache, &hfid, &cls_oid, SINGLE_ROW_UPDATE, nullptr) != NO_ERROR)
	  {
	    heap_attrinfo_end (thread_p, &attr_info);
	    return ER_FAILED;
	  }

	int force_count = 0;
	if (bres == BTREE_KEY_FOUND && !OID_ISNULL (&inst_oid))
	  {
	    std::vector<char> old_buf;
	    RECDES old_recdes;
	    bool found = false;
	    if (read_record_with_scancache (thread_p, cls_oid, inst_oid, scan_cache, old_buf, old_recdes, found)
		!= NO_ERROR || !found)
	      {
		err = ER_FAILED;
	      }
	    else if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &old_recdes, &attr_info) != NO_ERROR
		     || heap_attrinfo_set (&inst_oid, handles_.meta_blob_attr, &blob_val, &attr_info) != NO_ERROR)
	      {
		err = ER_FAILED;
	      }
	    else
	      {
		ATTR_ID upd_atts[1] = { handles_.meta_blob_attr };
		err = locator_attribute_info_force (thread_p, &hfid, &inst_oid, &attr_info, upd_atts, 1,
						    LC_FLUSH_UPDATE, SINGLE_ROW_UPDATE, &scan_cache, &force_count,
						    true, REPL_INFO_TYPE_RBR_NORMAL, DB_NOT_PARTITIONED_CLASS,
						    nullptr, nullptr, nullptr, UPDATE_INPLACE_NONE, &old_recdes,
						    LOCATOR_LOCK_AT_FORCE);
	      }
	  }
	else
	  {
	    OID new_oid = OID_INITIALIZER;
	    if (heap_attrinfo_set (&new_oid, handles_.meta_id_attr, &id_val, &attr_info) != NO_ERROR
		|| heap_attrinfo_set (&new_oid, handles_.meta_blob_attr, &blob_val, &attr_info) != NO_ERROR)
	      {
		err = ER_FAILED;
	      }
	    else
	      {
		record_descriptor new_rec_desc;
		if (heap_attrinfo_transform_to_disk (thread_p, &attr_info, nullptr, &new_rec_desc) != S_SUCCESS)
		  {
		    err = ER_FAILED;
		  }
		else
		  {
		    RECDES new_recdes = new_rec_desc.get_recdes ();
		    err = locator_insert_force (thread_p, &hfid, &cls_oid, &new_oid, &new_recdes,
						true, SINGLE_ROW_INSERT, &scan_cache, &force_count,
						DB_NOT_PARTITIONED_CLASS, nullptr, nullptr,
						UPDATE_INPLACE_NONE, nullptr, LC_FORCE_FLAG_DONT_CHECK_FK);
		  }
	      }
	  }

	heap_scancache_end_modify (thread_p, &scan_cache);
	heap_attrinfo_end (thread_p, &attr_info);
	return err;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  AuxTableVectorStore::allocate_node_id (cubthread::entry *thread_p, node_id_t &out_node_id) noexcept
  {
    if (!next_node_id_inited_.load (std::memory_order_acquire))
      {
	vector_index_meta meta;
	if (read_meta (thread_p, meta) == NO_ERROR)
	  {
	    int64_t expected = next_node_id_.load (std::memory_order_relaxed);
	    while (expected < meta.next_node_id
		   && !next_node_id_.compare_exchange_weak (expected, meta.next_node_id))
	      {
	      }
	  }
	next_node_id_inited_.store (true, std::memory_order_release);
      }

    out_node_id = next_node_id_.fetch_add (1, std::memory_order_acq_rel);
    return NO_ERROR;
  }

  int
  AuxTableVectorStore::read_vec_payload (cubthread::entry *thread_p, node_id_t node_id,
					 hnsw_node_record &io_node, OID *out_vec_oid) noexcept
  {
    if (!handles_.has_split_vec_table)
      {
	return NO_ERROR;
      }
    try
      {
	DB_VALUE key;
	db_make_bigint (&key, static_cast<DB_BIGINT> (node_id));

	OID inst_oid = OID_INITIALIZER;
	OID cls_oid = handles_.vec_cls_oid;
	BTID vec_pk_btid = BTID_INITIALIZER;
	if (ensure_graph_btids_resolved (thread_p, nullptr, nullptr, &vec_pk_btid) != NO_ERROR
	    || BTID_IS_NULL (&vec_pk_btid))
	  {
	    return ER_FAILED;
	  }
	BTREE_SEARCH bres = xbtree_find_unique (thread_p, &vec_pk_btid, S_SELECT, &key, &cls_oid, &inst_oid, false);
	if (bres == BTREE_ERROR_OCCURRED)
	  {
	    return ER_FAILED;
	  }

	std::vector<char> rec_buf;
	RECDES recdes;
	bool rec_found = false;
	if (bres == BTREE_KEY_FOUND && !OID_ISNULL (&inst_oid))
	  {
	    if (read_visible_record (thread_p, cls_oid, inst_oid, rec_buf, recdes, rec_found) != NO_ERROR)
	      {
		return ER_FAILED;
	      }
	  }
	if (!rec_found)
	  {
	    OID_SET_NULL (&inst_oid);
	    bres = xbtree_find_unique_unlocked (thread_p, &vec_pk_btid, S_UPDATE, &key, &cls_oid, &inst_oid, false);
	    if (bres == BTREE_ERROR_OCCURRED)
	      {
		return ER_FAILED;
	      }
	    if (bres != BTREE_KEY_FOUND || OID_ISNULL (&inst_oid))
	      {
		return ER_FAILED;
	      }
	    if (read_committed_record_fresh_snapshot (thread_p, cls_oid, handles_.vec_hfid, inst_oid,
						      rec_buf, recdes, rec_found) != NO_ERROR || !rec_found)
	      {
		return ER_FAILED;
	      }
	  }

	ATTR_ID attr_ids[1] = { handles_.vec_blob_attr };
	HEAP_CACHE_ATTRINFO attr_info;
	if (heap_attrinfo_start (thread_p, &cls_oid, 1, attr_ids, &attr_info) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }
	int err = NO_ERROR;
	if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &recdes, &attr_info) != NO_ERROR)
	  {
	    err = ER_FAILED;
	  }
	else
	  {
	    DB_VALUE *v = heap_attrinfo_access (handles_.vec_blob_attr, &attr_info);
	    std::vector<uint8_t> blob;
	    if (!extract_varbit_bytes (v, blob)
		|| !deserialize_vec_payload (blob.data (), blob.size (),
					     io_node.q_min, io_node.q_scale, io_node.vec_bytes))
	      {
		err = ER_FAILED;
	      }
	    else if (out_vec_oid != nullptr)
	      {
		COPY_OID (out_vec_oid, &inst_oid);
	      }
	  }
	heap_attrinfo_end (thread_p, &attr_info);
	return err;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  AuxTableVectorStore::read_vec_payload_by_oid (cubthread::entry *thread_p, const OID &vec_slot_oid,
						node_id_t expected_id, HEAP_SCANCACHE &scan_cache,
						HEAP_CACHE_ATTRINFO &attr_info, std::vector<char> &rec_buf,
						hnsw_node_record &io_node, bool &out_found) noexcept
  {
    out_found = false;
    if (!handles_.has_split_vec_table)
      {
	out_found = true;
	return NO_ERROR;
      }
    try
      {
	OID cls_mut = handles_.vec_cls_oid;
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
	    sc = heap_get_visible_version (thread_p, &vec_slot_oid, &cls_mut, &recdes, &scan_cache,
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
	if (heap_attrinfo_read_dbvalues (thread_p, &vec_slot_oid, &recdes, &attr_info) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }
	DB_VALUE *v_id = heap_attrinfo_access (handles_.vec_id_attr, &attr_info);
	if (v_id == nullptr || DB_IS_NULL (v_id) || DB_VALUE_TYPE (v_id) != DB_TYPE_BIGINT
	    || static_cast<node_id_t> (db_get_bigint (v_id)) != expected_id)
	  {
	    out_found = false;
	    return NO_ERROR;
	  }
	DB_VALUE *v_blob = heap_attrinfo_access (handles_.vec_blob_attr, &attr_info);
	std::vector<uint8_t> blob;
	if (!extract_varbit_bytes (v_blob, blob)
	    || !deserialize_vec_payload (blob.data (), blob.size (),
					 io_node.q_min, io_node.q_scale, io_node.vec_bytes))
	  {
	    return ER_FAILED;
	  }
	out_found = true;
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  AuxTableVectorStore::read_node (cubthread::entry *thread_p, int16_t level, node_id_t id,
				  hnsw_node_record &out_node, bool &out_found) noexcept
  {
    try
      {
	out_found = false;
	DB_VALUE key;
	db_make_bigint (&key, pack_node_key (level, id));

	OID inst_oid = OID_INITIALIZER;
	OID cls_oid = handles_.graph_cls_oid;
	BTID pk_btid = BTID_INITIALIZER;
	if (ensure_graph_btids_resolved (thread_p, &pk_btid, nullptr) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }
	BTREE_SEARCH bres = xbtree_find_unique (thread_p, &pk_btid, S_SELECT, &key, &cls_oid, &inst_oid, false);
	if (bres == BTREE_ERROR_OCCURRED)
	  {
	    return ER_FAILED;
	  }

	std::vector<char> rec_buf;
	RECDES recdes;
	bool rec_found = false;
	if (bres == BTREE_KEY_FOUND && !OID_ISNULL (&inst_oid))
	  {
	    if (read_visible_record (thread_p, cls_oid, inst_oid, rec_buf, recdes, rec_found) != NO_ERROR)
	      {
		return ER_FAILED;
	      }
	  }
	if (!rec_found)
	  {
	    /* Fallback for shadow_graph rows committed by REBUILD CONCURRENTLY after this reader's
	     * statement snapshot was taken: read committed version via fresh snapshot without locking. */
	    OID_SET_NULL (&inst_oid);
	    bres = xbtree_find_unique_unlocked (thread_p, &pk_btid, S_UPDATE, &key, &cls_oid, &inst_oid, false);
	    if (bres == BTREE_ERROR_OCCURRED)
	      {
		return ER_FAILED;
	      }
	    if (bres != BTREE_KEY_FOUND || OID_ISNULL (&inst_oid))
	      {
		return NO_ERROR;
	      }
	    if (read_committed_record_fresh_snapshot (thread_p, cls_oid, handles_.graph_hfid, inst_oid,
						      rec_buf, recdes, rec_found) != NO_ERROR)
	      {
		return ER_FAILED;
	      }
	    if (!rec_found)
	      {
		return NO_ERROR;
	      }
	  }

	ATTR_ID attr_ids[1] = { handles_.graph_blob_attr };
	HEAP_CACHE_ATTRINFO attr_info;
	if (heap_attrinfo_start (thread_p, &cls_oid, 1, attr_ids, &attr_info) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }

	int err = NO_ERROR;
	if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &recdes, &attr_info) != NO_ERROR)
	  {
	    err = ER_FAILED;
	  }
	else
	  {
	    DB_VALUE *v = heap_attrinfo_access (handles_.graph_blob_attr, &attr_info);
	    std::vector<uint8_t> blob;
	    if (!extract_varbit_bytes (v, blob) || !deserialize_node (blob.data (), blob.size (), out_node))
	      {
		err = ER_FAILED;
	      }
	    else
	      {
		out_found = true;
	      }
	  }

	heap_attrinfo_end (thread_p, &attr_info);
	if (err == NO_ERROR && out_found && level == 0 && handles_.has_split_vec_table && out_node.vec_bytes.empty ())
	  {
	    err = read_vec_payload (thread_p, id, out_node, nullptr);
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
  AuxTableVectorStore::read_nodes_batch (cubthread::entry *thread_p, int16_t level,
					 const std::vector<node_id_t> &ids,
					 std::vector<hnsw_node_record> &out_nodes) noexcept
  {
    try
      {
	out_nodes.clear ();
	out_nodes.reserve (ids.size ());
	for (node_id_t id : ids)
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
  AuxTableVectorStore::insert_vec_row_internal (cubthread::entry *thread_p, node_id_t node_id,
						float q_min, float q_scale,
						const std::vector<uint8_t> &vec_bytes,
						HEAP_SCANCACHE *existing_sc,
						HEAP_CACHE_ATTRINFO *existing_ai,
						OID *out_vec_oid) noexcept
  {
    if (!handles_.has_split_vec_table)
      {
	return NO_ERROR;
      }
    try
      {
	std::vector<uint8_t> vblob;
	serialize_vec_payload (q_min, q_scale, vec_bytes, vblob);

	DB_VALUE id_val, blob_val;
	db_make_bigint (&id_val, static_cast<DB_BIGINT> (node_id));
	db_make_varbit (&blob_val, TP_FLOATING_PRECISION_VALUE,
			reinterpret_cast<DB_CONST_C_BIT> (vblob.data ()),
			static_cast<int> (vblob.size () * 8));

	OID cls_oid = handles_.vec_cls_oid;
	HFID hfid = handles_.vec_hfid;

	HEAP_CACHE_ATTRINFO local_ai;
	HEAP_SCANCACHE local_sc;
	HEAP_CACHE_ATTRINFO *ai = existing_ai;
	HEAP_SCANCACHE *sc = existing_sc;
	bool owns_ai = false;
	bool owns_sc = false;

	if (ai == nullptr)
	  {
	    if (heap_attrinfo_start (thread_p, &cls_oid, -1, nullptr, &local_ai) != NO_ERROR)
	      {
		return ER_FAILED;
	      }
	    ai = &local_ai;
	    owns_ai = true;
	  }
	if (sc == nullptr)
	  {
	    if (heap_scancache_start_modify (thread_p, &local_sc, &hfid, &cls_oid, SINGLE_ROW_INSERT, nullptr)
		!= NO_ERROR)
	      {
		if (owns_ai)
		  {
		    heap_attrinfo_end (thread_p, ai);
		  }
		return ER_FAILED;
	      }
	    sc = &local_sc;
	    owns_sc = true;
	  }

	int err = NO_ERROR;
	int force_count = 0;
	OID new_oid = OID_INITIALIZER;
	if (heap_attrinfo_set (&new_oid, handles_.vec_id_attr, &id_val, ai) != NO_ERROR
	    || heap_attrinfo_set (&new_oid, handles_.vec_blob_attr, &blob_val, ai) != NO_ERROR)
	  {
	    err = ER_FAILED;
	  }
	else
	  {
	    record_descriptor new_rec_desc;
	    if (heap_attrinfo_transform_to_disk (thread_p, ai, nullptr, &new_rec_desc) != S_SUCCESS)
	      {
		err = ER_FAILED;
	      }
	    else
	      {
		RECDES new_recdes = new_rec_desc.get_recdes ();
		err = locator_insert_force (thread_p, &hfid, &cls_oid, &new_oid, &new_recdes,
					    true, SINGLE_ROW_INSERT, sc, &force_count,
					    DB_NOT_PARTITIONED_CLASS, nullptr, nullptr,
					    UPDATE_INPLACE_NONE, nullptr, LC_FORCE_FLAG_DONT_CHECK_FK);
		if (err == NO_ERROR)
		  {
		    split_vec_writes_.fetch_add (1, std::memory_order_relaxed);
		    if (out_vec_oid != nullptr)
		      {
			COPY_OID (out_vec_oid, &new_oid);
		      }
		  }
	      }
	  }

	heap_attrinfo_clear_dbvalues (ai);
	if (owns_sc)
	  {
	    heap_scancache_end_modify (thread_p, sc);
	  }
	if (owns_ai)
	  {
	    heap_attrinfo_end (thread_p, ai);
	  }
	return err;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  AuxTableVectorStore::upsert_graph_row_internal (cubthread::entry *thread_p, const hnsw_node_record &node,
						  int16_t max_level_hint, bool clear_row_oid,
						  OID *out_slot_oid) noexcept
  {
    try
      {
	ScopedAuxWriteGuard guard;

	const int64_t node_key = pack_node_key (node.level, node.node_id);
	std::vector<uint8_t> blob;
	if (handles_.has_split_vec_table)
	  {
	    serialize_node_edge_only (node, max_level_hint, blob);
	  }
	else
	  {
	    serialize_node (node, max_level_hint, blob);
	  }

	DB_VALUE key_val, rowoid_val, blob_val;
	db_make_bigint (&key_val, node_key);
	if (node.level == 0 && !clear_row_oid && !node.is_deleted && !node.row_oid.is_null ())
	  {
	    db_make_bigint (&rowoid_val, static_cast<DB_BIGINT> (node.row_oid.pack_u64 ()));
	  }
	else
	  {
	    db_make_null (&rowoid_val);
	  }
	db_make_varbit (&blob_val, TP_FLOATING_PRECISION_VALUE,
			reinterpret_cast<DB_CONST_C_BIT> (blob.data ()),
			static_cast<int> (blob.size () * 8));

	OID inst_oid = OID_INITIALIZER;
	OID cls_oid = handles_.graph_cls_oid;
	HFID hfid = handles_.graph_hfid;
	BTID pk_btid = BTID_INITIALIZER;
	if (ensure_graph_btids_resolved (thread_p, &pk_btid, nullptr) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }
	BTREE_SEARCH bres = xbtree_find_unique (thread_p, &pk_btid, S_UPDATE, &key_val, &cls_oid, &inst_oid, false);
	if (bres == BTREE_ERROR_OCCURRED)
	  {
	    return ER_FAILED;
	  }

	HEAP_CACHE_ATTRINFO attr_info;
	if (heap_attrinfo_start (thread_p, &cls_oid, -1, nullptr, &attr_info) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }

	HEAP_SCANCACHE scan_cache;
	if (heap_scancache_start_modify (thread_p, &scan_cache, &hfid, &cls_oid, SINGLE_ROW_UPDATE, nullptr) != NO_ERROR)
	  {
	    heap_attrinfo_end (thread_p, &attr_info);
	    return ER_FAILED;
	  }

	int err = NO_ERROR;
	int force_count = 0;
	bool inserted_new_l0 = false;
	if (bres == BTREE_KEY_FOUND && !OID_ISNULL (&inst_oid))
	  {
	    std::vector<char> old_buf;
	    RECDES old_recdes;
	    bool found = false;
	    if (read_record_with_scancache (thread_p, cls_oid, inst_oid, scan_cache, old_buf, old_recdes, found)
		!= NO_ERROR || !found)
	      {
		err = ER_FAILED;
	      }
	    else if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &old_recdes, &attr_info) != NO_ERROR)
	      {
		err = ER_FAILED;
	      }
	    else
	      {
		/* Preserve higher existing max_level_hint on level-0 updates (e.g. reverse edges to multi-level node). */
		if (node.level == 0 && !clear_row_oid)
		  {
		    DB_VALUE *old_v = heap_attrinfo_access (handles_.graph_blob_attr, &attr_info);
		    int old_bits = 0;
		    const char *old_raw = (old_v != nullptr && !DB_IS_NULL (old_v)) ? db_get_bit (old_v, &old_bits) : nullptr;
		    if (old_raw != nullptr && old_bits >= 9 * 8)
		      {
			int16_t old_max_lvl = 0;
			std::memcpy (&old_max_lvl, old_raw + 7, sizeof (int16_t));
			if (old_max_lvl > max_level_hint)
			  {
			    std::memcpy (blob.data () + 7, &old_max_lvl, sizeof (int16_t));
			    db_make_varbit (&blob_val, TP_FLOATING_PRECISION_VALUE,
					    reinterpret_cast<DB_CONST_C_BIT> (blob.data ()),
					    static_cast<int> (blob.size () * 8));
			  }
		      }
		  }
		if ((clear_row_oid
		     && heap_attrinfo_set (&inst_oid, handles_.graph_rowoid_attr, &rowoid_val, &attr_info) != NO_ERROR)
		    || heap_attrinfo_set (&inst_oid, handles_.graph_blob_attr, &blob_val, &attr_info) != NO_ERROR)
		  {
		    err = ER_FAILED;
		  }
		else
		  {
		    /* Only mutate row_oid_u64 (UNIQUE index) on tombstone deletion (clear_row_oid=true).
		     * Neighbor-edge updates leave row_oid_u64 AND immutable _vec table untouched! */
		    ATTR_ID upd_atts[2];
		    int n_upd_atts = 0;
		    if (clear_row_oid)
		      {
			upd_atts[n_upd_atts++] = handles_.graph_rowoid_attr;
		      }
		    upd_atts[n_upd_atts++] = handles_.graph_blob_attr;
		    err = locator_attribute_info_force (thread_p, &hfid, &inst_oid, &attr_info, upd_atts, n_upd_atts,
							LC_FLUSH_UPDATE, SINGLE_ROW_UPDATE, &scan_cache, &force_count,
							true, REPL_INFO_TYPE_RBR_NORMAL, DB_NOT_PARTITIONED_CLASS,
							nullptr, nullptr, nullptr, UPDATE_INPLACE_NONE, &old_recdes,
							LOCATOR_LOCK_AT_FORCE);
		    if (err == NO_ERROR)
		      {
			if (handles_.has_split_vec_table)
			  {
			    split_edge_only_updates_.fetch_add (1, std::memory_order_relaxed);
			  }
			if (out_slot_oid != nullptr)
			  {
			    COPY_OID (out_slot_oid, &inst_oid);
			  }
		      }
		  }
	      }
	  }
	else
	  {
	    OID new_oid = OID_INITIALIZER;
	    if (heap_attrinfo_set (&new_oid, handles_.graph_key_attr, &key_val, &attr_info) != NO_ERROR
		|| heap_attrinfo_set (&new_oid, handles_.graph_rowoid_attr, &rowoid_val, &attr_info) != NO_ERROR
		|| heap_attrinfo_set (&new_oid, handles_.graph_blob_attr, &blob_val, &attr_info) != NO_ERROR)
	      {
		err = ER_FAILED;
	      }
	    else
	      {
		record_descriptor new_rec_desc;
		if (heap_attrinfo_transform_to_disk (thread_p, &attr_info, nullptr, &new_rec_desc) != S_SUCCESS)
		  {
		    err = ER_FAILED;
		  }
		else
		  {
		    RECDES new_recdes = new_rec_desc.get_recdes ();
		    err = locator_insert_force (thread_p, &hfid, &cls_oid, &new_oid, &new_recdes,
						true, SINGLE_ROW_INSERT, &scan_cache, &force_count,
						DB_NOT_PARTITIONED_CLASS, nullptr, nullptr,
						UPDATE_INPLACE_NONE, nullptr, LC_FORCE_FLAG_DONT_CHECK_FK);
		    if (err == NO_ERROR)
		      {
			inserted_new_l0 = (node.level == 0);
			if (out_slot_oid != nullptr)
			  {
			    COPY_OID (out_slot_oid, &new_oid);
			  }
		      }
		  }
	      }
	  }

	heap_scancache_end_modify (thread_p, &scan_cache);
	heap_attrinfo_end (thread_p, &attr_info);

	if (err == NO_ERROR && inserted_new_l0 && handles_.has_split_vec_table)
	  {
	    err = insert_vec_row_internal (thread_p, node.node_id, node.q_min, node.q_scale, node.vec_bytes);
	  }
	return err;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  AuxTableVectorStore::upsert_node (cubthread::entry *thread_p, const hnsw_node_record &node) noexcept
  {
    /* Preserve existing max_level hint on level 0 if updating an existing node. */
    int16_t max_lvl_hint = node.level;
    return upsert_graph_row_internal (thread_p, node, max_lvl_hint, node.is_deleted, nullptr);
  }

  int
  AuxTableVectorStore::upsert_nodes_batch (cubthread::entry *thread_p,
					   const std::vector<hnsw_node_record> &nodes) noexcept
  {
    try
      {
	if (nodes.empty ())
	  {
	    return NO_ERROR;
	  }
	if (nodes.size () == 1u)
	  {
	    return upsert_node (thread_p, nodes[0]);
	  }

	ScopedAuxWriteGuard guard;

	OID cls_oid = handles_.graph_cls_oid;
	HFID hfid = handles_.graph_hfid;
	BTID pk_btid = BTID_INITIALIZER;
	if (ensure_graph_btids_resolved (thread_p, &pk_btid, nullptr) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }

	/* Track max level for any multi-level node present in this batch (e.g., new inserted node). */
	std::unordered_map<node_id_t, int16_t> batch_max_lvl;
	for (const auto &n : nodes)
	  {
	    if (n.level > 0)
	      {
		auto it = batch_max_lvl.find (n.node_id);
		if (it == batch_max_lvl.end () || n.level > it->second)
		  {
		    batch_max_lvl[n.node_id] = n.level;
		  }
	      }
	  }

	HEAP_CACHE_ATTRINFO attr_info;
	if (heap_attrinfo_start (thread_p, &cls_oid, -1, nullptr, &attr_info) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }

	HEAP_SCANCACHE scan_cache;
	if (heap_scancache_start_modify (thread_p, &scan_cache, &hfid, &cls_oid,
					 SINGLE_ROW_UPDATE, nullptr) != NO_ERROR)
	  {
	    heap_attrinfo_end (thread_p, &attr_info);
	    return ER_FAILED;
	  }

	std::vector<uint8_t> blob;
	blob.reserve (handles_.has_split_vec_table ? 512 : 4096);
	std::vector<char> old_buf;
	old_buf.reserve (handles_.has_split_vec_table ? 512 : 4096);

	/* Lazily open write-once _vec modify scancache only if this batch contains a brand-new level-0 node. */
	bool vec_sc_open = false;
	HEAP_CACHE_ATTRINFO vec_ai;
	HEAP_SCANCACHE vec_sc;
	OID vec_cls_oid = handles_.vec_cls_oid;
	HFID vec_hfid = handles_.vec_hfid;

	int err = NO_ERROR;
	int force_count = 0;

	for (const auto &node : nodes)
	  {
	    int16_t max_lvl_hint = node.level;
	    if (node.level == 0 && !batch_max_lvl.empty ())
	      {
		auto mit = batch_max_lvl.find (node.node_id);
		if (mit != batch_max_lvl.end ())
		  {
		    max_lvl_hint = mit->second;
		  }
	      }
	    const bool clear_row_oid = node.is_deleted;
	    const int64_t node_key = pack_node_key (node.level, node.node_id);
	    if (handles_.has_split_vec_table)
	      {
		serialize_node_edge_only (node, max_lvl_hint, blob);
	      }
	    else
	      {
		serialize_node (node, max_lvl_hint, blob);
	      }

	    DB_VALUE key_val, rowoid_val, blob_val;
	    db_make_bigint (&key_val, node_key);
	    if (node.level == 0 && !clear_row_oid && !node.is_deleted && !node.row_oid.is_null ())
	      {
		db_make_bigint (&rowoid_val, static_cast<DB_BIGINT> (node.row_oid.pack_u64 ()));
	      }
	    else
	      {
		db_make_null (&rowoid_val);
	      }
	    db_make_varbit (&blob_val, TP_FLOATING_PRECISION_VALUE,
			    reinterpret_cast<DB_CONST_C_BIT> (blob.data ()),
			    static_cast<int> (blob.size () * 8));

	    OID inst_oid = OID_INITIALIZER;
	    BTREE_SEARCH bres = xbtree_find_unique (thread_p, &pk_btid, S_UPDATE, &key_val,
						    &cls_oid, &inst_oid, false);
	    if (bres == BTREE_ERROR_OCCURRED)
	      {
		err = ER_FAILED;
		break;
	      }

	    if (bres == BTREE_KEY_FOUND && !OID_ISNULL (&inst_oid))
	      {
		RECDES old_recdes;
		bool found = false;
		if (read_record_with_scancache (thread_p, cls_oid, inst_oid, scan_cache,
						old_buf, old_recdes, found) != NO_ERROR || !found)
		  {
		    err = ER_FAILED;
		  }
		else if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &old_recdes, &attr_info) != NO_ERROR)
		  {
		    err = ER_FAILED;
		  }
		else
		  {
		    if (node.level == 0 && !clear_row_oid)
		      {
			DB_VALUE *old_v = heap_attrinfo_access (handles_.graph_blob_attr, &attr_info);
			int old_bits = 0;
			const char *old_raw = (old_v != nullptr && !DB_IS_NULL (old_v))
					      ? db_get_bit (old_v, &old_bits)
					      : nullptr;
			if (old_raw != nullptr && old_bits >= 9 * 8)
			  {
			    int16_t old_max_lvl = 0;
			    std::memcpy (&old_max_lvl, old_raw + 7, sizeof (int16_t));
			    if (old_max_lvl > max_lvl_hint)
			      {
				std::memcpy (blob.data () + 7, &old_max_lvl, sizeof (int16_t));
				db_make_varbit (&blob_val, TP_FLOATING_PRECISION_VALUE,
						reinterpret_cast<DB_CONST_C_BIT> (blob.data ()),
						static_cast<int> (blob.size () * 8));
			      }
			  }
		      }
		    if ((clear_row_oid
			 && heap_attrinfo_set (&inst_oid, handles_.graph_rowoid_attr, &rowoid_val, &attr_info)
			    != NO_ERROR)
			|| heap_attrinfo_set (&inst_oid, handles_.graph_blob_attr, &blob_val, &attr_info) != NO_ERROR)
		      {
			err = ER_FAILED;
		      }
		    else
		      {
			ATTR_ID upd_atts[2];
			int n_upd_atts = 0;
			if (clear_row_oid)
			  {
			    upd_atts[n_upd_atts++] = handles_.graph_rowoid_attr;
			  }
			upd_atts[n_upd_atts++] = handles_.graph_blob_attr;
			err = locator_attribute_info_force (thread_p, &hfid, &inst_oid, &attr_info,
							    upd_atts, n_upd_atts,
							    LC_FLUSH_UPDATE, SINGLE_ROW_UPDATE, &scan_cache,
							    &force_count, true, REPL_INFO_TYPE_RBR_NORMAL,
							    DB_NOT_PARTITIONED_CLASS, nullptr, nullptr, nullptr,
							    UPDATE_INPLACE_NONE, &old_recdes,
							    LOCATOR_LOCK_AT_FORCE);
			if (err == NO_ERROR && handles_.has_split_vec_table)
			  {
			    split_edge_only_updates_.fetch_add (1, std::memory_order_relaxed);
			  }
		      }
		  }
	      }
	    else
	      {
		OID new_oid = OID_INITIALIZER;
		if (heap_attrinfo_set (&new_oid, handles_.graph_key_attr, &key_val, &attr_info) != NO_ERROR
		    || heap_attrinfo_set (&new_oid, handles_.graph_rowoid_attr, &rowoid_val, &attr_info) != NO_ERROR
		    || heap_attrinfo_set (&new_oid, handles_.graph_blob_attr, &blob_val, &attr_info) != NO_ERROR)
		  {
		    err = ER_FAILED;
		  }
		else
		  {
		    record_descriptor new_rec_desc;
		    if (heap_attrinfo_transform_to_disk (thread_p, &attr_info, nullptr, &new_rec_desc) != S_SUCCESS)
		      {
			err = ER_FAILED;
		      }
		    else
		      {
			RECDES new_recdes = new_rec_desc.get_recdes ();
			err = locator_insert_force (thread_p, &hfid, &cls_oid, &new_oid, &new_recdes,
						    true, SINGLE_ROW_INSERT, &scan_cache, &force_count,
						    DB_NOT_PARTITIONED_CLASS, nullptr, nullptr,
						    UPDATE_INPLACE_NONE, nullptr, LC_FORCE_FLAG_DONT_CHECK_FK);
			if (err == NO_ERROR && handles_.has_split_vec_table && node.level == 0)
			  {
			    if (!vec_sc_open)
			      {
				if (heap_attrinfo_start (thread_p, &vec_cls_oid, -1, nullptr, &vec_ai) != NO_ERROR)
				  {
				    err = ER_FAILED;
				  }
				else if (heap_scancache_start_modify (thread_p, &vec_sc, &vec_hfid, &vec_cls_oid,
								      SINGLE_ROW_INSERT, nullptr) != NO_ERROR)
				  {
				    heap_attrinfo_end (thread_p, &vec_ai);
				    err = ER_FAILED;
				  }
				else
				  {
				    vec_sc_open = true;
				  }
			      }
			    if (err == NO_ERROR)
			      {
				err = insert_vec_row_internal (thread_p, node.node_id, node.q_min, node.q_scale,
							       node.vec_bytes, &vec_sc, &vec_ai, nullptr);
			      }
			  }
		      }
		  }
	      }

	    heap_attrinfo_clear_dbvalues (&attr_info);
	    if (err != NO_ERROR)
	      {
		break;
	      }
	  }

	if (vec_sc_open)
	  {
	    heap_scancache_end_modify (thread_p, &vec_sc);
	    heap_attrinfo_end (thread_p, &vec_ai);
	  }
	heap_scancache_end_modify (thread_p, &scan_cache);
	heap_attrinfo_end (thread_p, &attr_info);
	return err;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  AuxTableVectorStore::upsert_node_returning_oid (cubthread::entry *thread_p, const hnsw_node_record &node,
						  OID &out_slot_oid) noexcept
  {
    OID_SET_NULL (&out_slot_oid);
    return upsert_graph_row_internal (thread_p, node, node.level, node.is_deleted, &out_slot_oid);
  }

  int
  AuxTableVectorStore::bulk_upsert_nodes_returning_oids (cubthread::entry *thread_p,
							 const std::vector<hnsw_node_record> &nodes,
							 std::vector<std::pair<int64_t, OID>> *out_slot_oids,
							 std::vector<std::pair<int64_t, OID>> *out_vec_slot_oids) noexcept
  {
    try
      {
	if (out_slot_oids != nullptr)
	  {
	    out_slot_oids->clear ();
	    out_slot_oids->reserve (nodes.size ());
	  }
	if (out_vec_slot_oids != nullptr)
	  {
	    out_vec_slot_oids->clear ();
	    out_vec_slot_oids->reserve (nodes.size ());
	  }
	if (nodes.empty ())
	  {
	    return NO_ERROR;
	  }

	/* Compute per-node max_level so level 0 rows know their upper tower height for O(1) delete.
	 * Use a flat array when node IDs are dense to avoid hash-table allocations. */
	node_id_t max_id = 0;
	for (const auto &n : nodes)
	  {
	    if (n.node_id > max_id)
	      {
		max_id = n.node_id;
	      }
	  }
	const bool use_flat_lvl = (max_id >= 0 && max_id <= 10000000LL);
	std::vector<int16_t> max_lvl_vec;
	std::unordered_map<node_id_t, int16_t> max_lvl_map;
	if (use_flat_lvl)
	  {
	    max_lvl_vec.assign (static_cast<size_t> (max_id) + 1u, 0);
	    for (const auto &n : nodes)
	      {
		if (n.node_id >= 0 && n.level > max_lvl_vec[static_cast<size_t> (n.node_id)])
		  {
		    max_lvl_vec[static_cast<size_t> (n.node_id)] = n.level;
		  }
	      }
	  }
	else
	  {
	    max_lvl_map.reserve (nodes.size ());
	    for (const auto &n : nodes)
	      {
		auto it = max_lvl_map.find (n.node_id);
		if (it == max_lvl_map.end () || n.level > it->second)
		  {
		    max_lvl_map[n.node_id] = n.level;
		  }
	      }
	  }

	/* Check ONCE if graph table has 0 visible rows (always true for CREATE/REBUILD/CONCURRENTLY).
	 * When empty, hoist ScopedAuxWriteGuard, attrinfo, modify scancache, and blob buffer outside
	 * the loop and skip per-row xbtree_find_unique probes. */
	bool is_empty = false;
	{
	  OID cls_chk = handles_.graph_cls_oid;
	  HFID hfid_chk = handles_.graph_hfid;
	  HEAP_SCANCACHE chk_cache;
	  if (heap_scancache_start (thread_p, &chk_cache, &hfid_chk, &cls_chk, true,
				    logtb_get_mvcc_snapshot (thread_p)) == NO_ERROR)
	    {
	      char tiny_buf[256];
	      RECDES recdes;
	      recdes.data = tiny_buf;
	      recdes.area_size = static_cast<int> (sizeof (tiny_buf));
	      recdes.length = 0;
	      recdes.type = REC_UNKNOWN;
	      OID first_oid = OID_INITIALIZER;
	      SCAN_CODE sc = heap_first (thread_p, &hfid_chk, &cls_chk, &first_oid, &recdes, &chk_cache, COPY);
	      is_empty = (sc == S_END);
	      heap_scancache_end (thread_p, &chk_cache);
	    }
	}

	if (is_empty)
	  {
	    ScopedAuxWriteGuard guard;
	    OID cls_oid = handles_.graph_cls_oid;
	    HFID hfid = handles_.graph_hfid;

	    HEAP_CACHE_ATTRINFO attr_info;
	    if (heap_attrinfo_start (thread_p, &cls_oid, -1, nullptr, &attr_info) != NO_ERROR)
	      {
		return ER_FAILED;
	      }

	    HEAP_SCANCACHE scan_cache;
	    if (heap_scancache_start_modify (thread_p, &scan_cache, &hfid, &cls_oid,
					     SINGLE_ROW_INSERT, nullptr) != NO_ERROR)
	      {
		heap_attrinfo_end (thread_p, &attr_info);
		return ER_FAILED;
	      }

	    std::vector<uint8_t> blob;
	    blob.reserve (4096);
	    int err = NO_ERROR;
	    int force_count = 0;

	    for (const auto &n : nodes)
	      {
		const int16_t max_lvl = (n.level == 0 && n.node_id >= 0)
					? ((use_flat_lvl && static_cast<size_t> (n.node_id) < max_lvl_vec.size ())
					   ? max_lvl_vec[static_cast<size_t> (n.node_id)]
					   : max_lvl_map[n.node_id])
					: n.level;
		const int64_t node_key = pack_node_key (n.level, n.node_id);
		if (handles_.has_split_vec_table)
		  {
		    serialize_node_edge_only (n, max_lvl, blob);
		  }
		else
		  {
		    serialize_node (n, max_lvl, blob);
		  }

		DB_VALUE key_val, rowoid_val, blob_val;
		db_make_bigint (&key_val, node_key);
		if (n.level == 0 && !n.is_deleted && !n.row_oid.is_null ())
		  {
		    db_make_bigint (&rowoid_val, static_cast<DB_BIGINT> (n.row_oid.pack_u64 ()));
		  }
		else
		  {
		    db_make_null (&rowoid_val);
		  }
		db_make_varbit (&blob_val, TP_FLOATING_PRECISION_VALUE,
				reinterpret_cast<DB_CONST_C_BIT> (blob.data ()),
				static_cast<int> (blob.size () * 8));

		OID new_oid = OID_INITIALIZER;
		if (heap_attrinfo_set (&new_oid, handles_.graph_key_attr, &key_val, &attr_info) != NO_ERROR
		    || heap_attrinfo_set (&new_oid, handles_.graph_rowoid_attr, &rowoid_val, &attr_info) != NO_ERROR
		    || heap_attrinfo_set (&new_oid, handles_.graph_blob_attr, &blob_val, &attr_info) != NO_ERROR)
		  {
		    err = ER_FAILED;
		    break;
		  }

		record_descriptor new_rec_desc;
		if (heap_attrinfo_transform_to_disk (thread_p, &attr_info, nullptr, &new_rec_desc) != S_SUCCESS)
		  {
		    err = ER_FAILED;
		    break;
		  }

		RECDES new_recdes = new_rec_desc.get_recdes ();
		err = locator_insert_force (thread_p, &hfid, &cls_oid, &new_oid, &new_recdes,
					    true, SINGLE_ROW_INSERT, &scan_cache, &force_count,
					    DB_NOT_PARTITIONED_CLASS, nullptr, nullptr,
					    UPDATE_INPLACE_NONE, nullptr, LC_FORCE_FLAG_DONT_CHECK_FK);
		heap_attrinfo_clear_dbvalues (&attr_info);
		if (err != NO_ERROR)
		  {
		    break;
		  }
		if (out_slot_oids != nullptr)
		  {
		    out_slot_oids->emplace_back (node_key, new_oid);
		  }
	      }

	    heap_scancache_end_modify (thread_p, &scan_cache);
	    heap_attrinfo_end (thread_p, &attr_info);

	    /* Stage 3: Bulk-insert immutable level-0 vectors into write-once _vec table in a single pass. */
	    if (err == NO_ERROR && handles_.has_split_vec_table)
	      {
		OID v_cls = handles_.vec_cls_oid;
		HFID v_hfid = handles_.vec_hfid;
		HEAP_CACHE_ATTRINFO v_ai;
		if (heap_attrinfo_start (thread_p, &v_cls, -1, nullptr, &v_ai) != NO_ERROR)
		  {
		    return ER_FAILED;
		  }
		HEAP_SCANCACHE v_sc;
		if (heap_scancache_start_modify (thread_p, &v_sc, &v_hfid, &v_cls, SINGLE_ROW_INSERT, nullptr)
		    != NO_ERROR)
		  {
		    heap_attrinfo_end (thread_p, &v_ai);
		    return ER_FAILED;
		  }
		for (const auto &n : nodes)
		  {
		    if (n.level != 0)
		      {
			continue;
		      }
		    OID new_vec_oid = OID_INITIALIZER;
		    err = insert_vec_row_internal (thread_p, n.node_id, n.q_min, n.q_scale, n.vec_bytes,
						   &v_sc, &v_ai,
						   (out_vec_slot_oids != nullptr) ? &new_vec_oid : nullptr);
		    if (err != NO_ERROR)
		      {
			break;
		      }
		    if (out_vec_slot_oids != nullptr && !OID_ISNULL (&new_vec_oid))
		      {
			out_vec_slot_oids->emplace_back (n.node_id, new_vec_oid);
		      }
		  }
		heap_scancache_end_modify (thread_p, &v_sc);
		heap_attrinfo_end (thread_p, &v_ai);
	      }
	    return err;
	  }

	/* Fallback for non-empty graph tables: per-row upsert. */
	for (const auto &n : nodes)
	  {
	    const int16_t max_lvl = (n.level == 0 && n.node_id >= 0)
				    ? ((use_flat_lvl && static_cast<size_t> (n.node_id) < max_lvl_vec.size ())
				       ? max_lvl_vec[static_cast<size_t> (n.node_id)]
				       : max_lvl_map[n.node_id])
				    : n.level;
	    OID slot_oid = OID_INITIALIZER;
	    int err = upsert_graph_row_internal (thread_p, n, max_lvl, n.is_deleted,
						 (out_slot_oids != nullptr) ? &slot_oid : nullptr);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    if (out_slot_oids != nullptr && !OID_ISNULL (&slot_oid))
	      {
		out_slot_oids->emplace_back (pack_node_key (n.level, n.node_id), slot_oid);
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
  AuxTableVectorStore::bulk_upsert_nodes (cubthread::entry *thread_p,
					  const std::vector<hnsw_node_record> &nodes) noexcept
  {
    return bulk_upsert_nodes_returning_oids (thread_p, nodes, nullptr);
  }

  int
  AuxTableVectorStore::find_node_by_row_oid (cubthread::entry *thread_p, const vec_oid &row_oid,
					     node_id_t &out_node_id, int16_t &out_max_level,
					     bool &out_found) noexcept
  {
    try
      {
	out_found = false;
	out_node_id = INVALID_NODE_ID;
	out_max_level = -1;

	DB_VALUE key;
	db_make_bigint (&key, static_cast<DB_BIGINT> (row_oid.pack_u64 ()));

	OID inst_oid = OID_INITIALIZER;
	OID cls_oid = handles_.graph_cls_oid;
	BTID idx_btid = BTID_INITIALIZER;
	if (ensure_graph_btids_resolved (thread_p, nullptr, &idx_btid) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }
	/* Called under writer X_LOCK: use S_UPDATE + latest-version modify scancache so neighbor updates
	 * committed by another writer while we waited on acquire_write_lock() are always visible. */
	BTREE_SEARCH bres = xbtree_find_unique (thread_p, &idx_btid, S_UPDATE, &key, &cls_oid, &inst_oid, false);
	if (bres == BTREE_ERROR_OCCURRED)
	  {
	    return ER_FAILED;
	  }
	if (bres != BTREE_KEY_FOUND || OID_ISNULL (&inst_oid))
	  {
	    return NO_ERROR;
	  }

	std::vector<char> rec_buf;
	RECDES recdes;
	bool rec_found = false;
	if (read_latest_record_for_write (thread_p, cls_oid, handles_.graph_hfid, inst_oid,
					  rec_buf, recdes, rec_found) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }
	if (!rec_found)
	  {
	    return NO_ERROR;
	  }

	ATTR_ID attr_ids[1] = { handles_.graph_blob_attr };
	HEAP_CACHE_ATTRINFO attr_info;
	if (heap_attrinfo_start (thread_p, &cls_oid, 1, attr_ids, &attr_info) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }

	int err = NO_ERROR;
	if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &recdes, &attr_info) != NO_ERROR)
	  {
	    err = ER_FAILED;
	  }
	else
	  {
	    DB_VALUE *v = heap_attrinfo_access (handles_.graph_blob_attr, &attr_info);
	    std::vector<uint8_t> blob;
	    hnsw_node_record rec;
	    int16_t max_lvl_hint = 0;
	    if (!extract_varbit_bytes (v, blob)
		|| !deserialize_node (blob.data (), blob.size (), rec, &max_lvl_hint))
	      {
		err = ER_FAILED;
	      }
	    else if (!rec.is_deleted)
	      {
		out_node_id = rec.node_id;
		/* Walk upward in case node was inserted incrementally with max_level > hint. */
		int16_t actual_max = max_lvl_hint;
		for (int16_t lv = static_cast<int16_t> (actual_max + 1); lv <= 32; ++lv)
		  {
		    hnsw_node_record upper;
		    bool up_found = false;
		    if (read_node (thread_p, lv, rec.node_id, upper, up_found) != NO_ERROR || !up_found)
		      {
			break;
		      }
		    actual_max = lv;
		  }
		out_max_level = actual_max;
		out_found = true;
	      }
	  }

	heap_attrinfo_end (thread_p, &attr_info);
	return err;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  AuxTableVectorStore::mark_deleted (cubthread::entry *thread_p, node_id_t node_id, int16_t max_level) noexcept
  {
    try
      {
	for (int16_t lv = 0; lv <= max_level; ++lv)
	  {
	    DB_VALUE key;
	    db_make_bigint (&key, pack_node_key (lv, node_id));

	    OID inst_oid = OID_INITIALIZER;
	    OID cls_oid = handles_.graph_cls_oid;
	    BTID pk_btid = BTID_INITIALIZER;
	    if (ensure_graph_btids_resolved (thread_p, &pk_btid, nullptr) != NO_ERROR)
	      {
		return ER_FAILED;
	      }
	    BTREE_SEARCH bres = xbtree_find_unique (thread_p, &pk_btid, S_UPDATE, &key, &cls_oid, &inst_oid, false);
	    if (bres == BTREE_ERROR_OCCURRED)
	      {
		return ER_FAILED;
	      }
	    if (bres != BTREE_KEY_FOUND || OID_ISNULL (&inst_oid))
	      {
		continue;
	      }

	    std::vector<char> rec_buf;
	    RECDES recdes;
	    bool rec_found = false;
	    if (read_latest_record_for_write (thread_p, cls_oid, handles_.graph_hfid, inst_oid,
					      rec_buf, recdes, rec_found) != NO_ERROR)
	      {
		return ER_FAILED;
	      }
	    if (!rec_found)
	      {
		continue;
	      }

	    ATTR_ID attr_ids[1] = { handles_.graph_blob_attr };
	    HEAP_CACHE_ATTRINFO attr_info;
	    if (heap_attrinfo_start (thread_p, &cls_oid, 1, attr_ids, &attr_info) != NO_ERROR)
	      {
		return ER_FAILED;
	      }
	    hnsw_node_record rec;
	    bool parsed = false;
	    if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &recdes, &attr_info) == NO_ERROR)
	      {
		DB_VALUE *v = heap_attrinfo_access (handles_.graph_blob_attr, &attr_info);
		std::vector<uint8_t> blob;
		if (extract_varbit_bytes (v, blob) && deserialize_node (blob.data (), blob.size (), rec))
		  {
		    parsed = true;
		  }
	      }
	    heap_attrinfo_end (thread_p, &attr_info);

	    if (parsed && !rec.is_deleted)
	      {
		rec.is_deleted = true;
		int err = upsert_graph_row_internal (thread_p, rec, max_level, true);
		if (err != NO_ERROR)
		  {
		    return err;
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
  AuxTableVectorStore::acquire_read_lock (cubthread::entry *thread_p) noexcept
  {
    if (thread_p == nullptr)
      {
	return NO_ERROR;
      }
    if (!OID_ISNULL (&handles_.meta_cls_oid))
      {
	if (lock_object (thread_p, &handles_.meta_cls_oid, oid_Root_class_oid, SCH_S_LOCK, LK_UNCOND_LOCK)
	    != LK_GRANTED)
	  {
	    return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	  }
      }
    if (handles_.has_split_vec_table && !OID_ISNULL (&handles_.vec_cls_oid))
      {
	if (lock_object (thread_p, &handles_.vec_cls_oid, oid_Root_class_oid, SCH_S_LOCK, LK_UNCOND_LOCK)
	    != LK_GRANTED)
	  {
	    return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	  }
      }
    if (!OID_ISNULL (&handles_.graph_cls_oid))
      {
	if (lock_object (thread_p, &handles_.graph_cls_oid, oid_Root_class_oid, SCH_S_LOCK, LK_UNCOND_LOCK)
	    != LK_GRANTED)
	  {
	    return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	  }
      }
    return NO_ERROR;
  }

  int
  AuxTableVectorStore::acquire_class_write_lock (cubthread::entry *thread_p) noexcept
  {
    if (thread_p == nullptr)
      {
	return NO_ERROR;
      }
    if (!OID_ISNULL (&handles_.meta_cls_oid))
      {
	if (lock_object (thread_p, &handles_.meta_cls_oid, oid_Root_class_oid, IX_LOCK, LK_UNCOND_LOCK)
	    != LK_GRANTED)
	  {
	    return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	  }
      }
    if (handles_.has_split_vec_table && !OID_ISNULL (&handles_.vec_cls_oid))
      {
	if (lock_object (thread_p, &handles_.vec_cls_oid, oid_Root_class_oid, IX_LOCK, LK_UNCOND_LOCK)
	    != LK_GRANTED)
	  {
	    return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	  }
      }
    if (!OID_ISNULL (&handles_.graph_cls_oid))
      {
	if (lock_object (thread_p, &handles_.graph_cls_oid, oid_Root_class_oid, IX_LOCK, LK_UNCOND_LOCK)
	    != LK_GRANTED)
	  {
	    return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	  }
      }
    return NO_ERROR;
  }

  int
  AuxTableVectorStore::acquire_write_lock (cubthread::entry *thread_p) noexcept
  {
    if (thread_p == nullptr || OID_ISNULL (&handles_.meta_cls_oid) || BTID_IS_NULL (&handles_.meta_pk_btid))
      {
	return NO_ERROR;
      }
    try
      {
	DB_VALUE key;
	db_make_int (&key, 1);

	OID inst_oid = OID_INITIALIZER;
	OID cls_oid = handles_.meta_cls_oid;
	BTID pk_btid = handles_.meta_pk_btid;
	/* S_UPDATE acquires X_LOCK atomically via btree_find_unique_internal (never S_LOCK -> X_LOCK upgrade). */
	BTREE_SEARCH bres = xbtree_find_unique (thread_p, &pk_btid, S_UPDATE, &key, &cls_oid, &inst_oid, false);
	if (bres == BTREE_ERROR_OCCURRED)
	  {
	    return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  AuxTableVectorStore::scan_node_health (cubthread::entry *thread_p, int64_t &out_live_l0,
					 int64_t &out_tombstone_l0, int64_t &out_upper_nodes) noexcept
  {
    out_live_l0 = 0;
    out_tombstone_l0 = 0;
    out_upper_nodes = 0;

    if (thread_p == nullptr || HFID_IS_NULL (&handles_.graph_hfid) || OID_ISNULL (&handles_.graph_cls_oid))
      {
	return NO_ERROR;
      }

    try
      {
	OID cls_mut = handles_.graph_cls_oid;
	HEAP_SCANCACHE scan_cache;
	int err = heap_scancache_start (thread_p, &scan_cache, &handles_.graph_hfid, &cls_mut, true,
					logtb_get_mvcc_snapshot (thread_p));
	if (err != NO_ERROR)
	  {
	    return err;
	  }

	HEAP_CACHE_ATTRINFO attr_info;
	ATTR_ID attrs[1] = { handles_.graph_blob_attr };
	err = heap_attrinfo_start (thread_p, &handles_.graph_cls_oid, 1, attrs, &attr_info);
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
		     ? heap_first (thread_p, &handles_.graph_hfid, &cls_mut, &cur_oid, &recdes, &scan_cache, COPY)
		     : heap_next (thread_p, &handles_.graph_hfid, &cls_mut, &cur_oid, &recdes, &scan_cache, COPY,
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
	    DB_VALUE *v_blob = heap_attrinfo_access (handles_.graph_blob_attr, &attr_info);
	    if (v_blob == nullptr || DB_IS_NULL (v_blob)
		|| (DB_VALUE_TYPE (v_blob) != DB_TYPE_VARBIT && DB_VALUE_TYPE (v_blob) != DB_TYPE_BIT))
	      {
		continue;
	      }
	    int bit_len = 0;
	    const char *raw = db_get_bit (v_blob, &bit_len);
	    if (raw == nullptr || bit_len < 7 * 8)
	      {
		continue;
	      }
	    const uint8_t *bytes = reinterpret_cast<const uint8_t *> (raw);
	    const size_t byte_len = static_cast<size_t> (bit_len / 8);
	    size_t off = 0;
	    uint32_t magic = 0;
	    uint8_t flags = 0;
	    int16_t level = 0;
	    if (!read_le (bytes, byte_len, off, magic) || magic != NODE_BLOB_MAGIC
		|| !read_le (bytes, byte_len, off, flags)
		|| !read_le (bytes, byte_len, off, level))
	      {
		continue;
	      }
	    if (level > 0)
	      {
		++out_upper_nodes;
	      }
	    else if ((flags & 1u) != 0)
	      {
		++out_tombstone_l0;
	      }
	    else
	      {
		++out_live_l0;
	      }
	  }

	heap_attrinfo_end (thread_p, &attr_info);
	heap_scancache_end (thread_p, &scan_cache);
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  AuxTableVectorStore::scan_all_nodes (cubthread::entry *thread_p,
				       std::vector<hnsw_node_record> &out_nodes,
				       size_t max_nodes) noexcept
  {
    out_nodes.clear ();
    if (thread_p == nullptr || HFID_IS_NULL (&handles_.graph_hfid) || OID_ISNULL (&handles_.graph_cls_oid))
      {
	return ER_FAILED;
      }

    try
      {
	OID cls_mut = handles_.graph_cls_oid;
	HFID hfid_mut = handles_.graph_hfid;
	HEAP_SCANCACHE scan_cache;
	int err = heap_scancache_start (thread_p, &scan_cache, &hfid_mut, &cls_mut, true,
					logtb_get_mvcc_snapshot (thread_p));
	if (err != NO_ERROR)
	  {
	    return err;
	  }

	HEAP_CACHE_ATTRINFO attr_info;
	ATTR_ID attrs[1] = { handles_.graph_blob_attr };
	err = heap_attrinfo_start (thread_p, &cls_mut, 1, attrs, &attr_info);
	if (err != NO_ERROR)
	  {
	    heap_scancache_end (thread_p, &scan_cache);
	    return err;
	  }

	std::vector<char> rec_buf (16384);
	RECDES recdes;
	OID cur_oid = OID_INITIALIZER;
	SCAN_CODE last_sc = S_END;
	bool exceeded = false;

	for (bool first = true; ; first = false)
	  {
	    SCAN_CODE sc = S_ERROR;
	    for (int attempt = 0; attempt < 6; ++attempt)
	      {
		recdes.data = rec_buf.data ();
		recdes.area_size = static_cast<int> (rec_buf.size ());
		recdes.length = 0;
		recdes.type = REC_UNKNOWN;
		sc = first
		     ? heap_first (thread_p, &hfid_mut, &cls_mut, &cur_oid, &recdes, &scan_cache, COPY)
		     : heap_next (thread_p, &hfid_mut, &cls_mut, &cur_oid, &recdes, &scan_cache, COPY,
				  HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
		if (sc == S_DOESNT_FIT)
		  {
		    size_t need = (recdes.length < 0) ? (static_cast<size_t> (-recdes.length) + 256u)
						      : (rec_buf.size () * 4u);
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
		last_sc = S_ERROR;
		break;
	      }
	    DB_VALUE *v_blob = heap_attrinfo_access (handles_.graph_blob_attr, &attr_info);
	    if (v_blob == nullptr || DB_IS_NULL (v_blob)
		|| (DB_VALUE_TYPE (v_blob) != DB_TYPE_VARBIT && DB_VALUE_TYPE (v_blob) != DB_TYPE_BIT))
	      {
		continue;
	      }
	    int bit_len = 0;
	    const char *raw = db_get_bit (v_blob, &bit_len);
	    if (raw == nullptr || bit_len <= 0 || (bit_len % 8) != 0)
	      {
		continue;
	      }
	    hnsw_node_record rec;
	    if (!deserialize_node (reinterpret_cast<const uint8_t *> (raw),
				   static_cast<size_t> (bit_len / 8), rec))
	      {
		continue;
	      }
	    out_nodes.push_back (std::move (rec));
	    if (max_nodes > 0 && out_nodes.size () > max_nodes)
	      {
		exceeded = true;
		break;
	      }
	  }

	heap_attrinfo_end (thread_p, &attr_info);
	heap_scancache_end (thread_p, &scan_cache);

	if (exceeded || last_sc != S_END)
	  {
	    out_nodes.clear ();
	    return ER_FAILED;
	  }

	/* Stage 3: Pass B sequential scan of immutable _vec table to join level-0 vectors in O(N). */
	if (handles_.has_split_vec_table && !out_nodes.empty ())
	  {
	    node_id_t max_l0_id = 0;
	    for (const auto &n : out_nodes)
	      {
		if (n.level == 0 && n.node_id > max_l0_id)
		  {
		    max_l0_id = n.node_id;
		  }
	      }
	    const bool use_flat = (max_l0_id >= 0 && max_l0_id <= 10000000LL);
	    constexpr size_t INVALID_IDX = static_cast<size_t> (-1);
	    std::vector<size_t> flat_idx;
	    std::unordered_map<node_id_t, size_t> map_idx;
	    if (use_flat)
	      {
		flat_idx.assign (static_cast<size_t> (max_l0_id) + 1u, INVALID_IDX);
		for (size_t i = 0; i < out_nodes.size (); ++i)
		  {
		    if (out_nodes[i].level == 0 && out_nodes[i].node_id >= 0)
		      {
			flat_idx[static_cast<size_t> (out_nodes[i].node_id)] = i;
		      }
		  }
	      }
	    else
	      {
		map_idx.reserve (out_nodes.size ());
		for (size_t i = 0; i < out_nodes.size (); ++i)
		  {
		    if (out_nodes[i].level == 0)
		      {
			map_idx[out_nodes[i].node_id] = i;
		      }
		  }
	      }

	    OID v_cls = handles_.vec_cls_oid;
	    HFID v_hfid = handles_.vec_hfid;
	    HEAP_SCANCACHE v_sc;
	    err = heap_scancache_start (thread_p, &v_sc, &v_hfid, &v_cls, true,
					logtb_get_mvcc_snapshot (thread_p));
	    if (err != NO_ERROR)
	      {
		out_nodes.clear ();
		return err;
	      }
	    HEAP_CACHE_ATTRINFO v_ai;
	    ATTR_ID v_attrs[2] = { handles_.vec_id_attr, handles_.vec_blob_attr };
	    err = heap_attrinfo_start (thread_p, &v_cls, 2, v_attrs, &v_ai);
	    if (err != NO_ERROR)
	      {
		heap_scancache_end (thread_p, &v_sc);
		out_nodes.clear ();
		return err;
	      }

	    OID v_oid = OID_INITIALIZER;
	    SCAN_CODE v_last_sc = S_END;
	    for (bool first = true; ; first = false)
	      {
		SCAN_CODE sc = S_ERROR;
		for (int attempt = 0; attempt < 6; ++attempt)
		  {
		    recdes.data = rec_buf.data ();
		    recdes.area_size = static_cast<int> (rec_buf.size ());
		    recdes.length = 0;
		    recdes.type = REC_UNKNOWN;
		    sc = first
			 ? heap_first (thread_p, &v_hfid, &v_cls, &v_oid, &recdes, &v_sc, COPY)
			 : heap_next (thread_p, &v_hfid, &v_cls, &v_oid, &recdes, &v_sc, COPY,
				      HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
		    if (sc == S_DOESNT_FIT)
		      {
			size_t need = (recdes.length < 0) ? (static_cast<size_t> (-recdes.length) + 256u)
							  : (rec_buf.size () * 4u);
			rec_buf.resize (need);
			continue;
		      }
		    break;
		  }
		v_last_sc = sc;
		if (sc != S_SUCCESS)
		  {
		    break;
		  }
		if (heap_attrinfo_read_dbvalues (thread_p, &v_oid, &recdes, &v_ai) != NO_ERROR)
		  {
		    v_last_sc = S_ERROR;
		    break;
		  }
		DB_VALUE *v_id = heap_attrinfo_access (handles_.vec_id_attr, &v_ai);
		DB_VALUE *v_blob = heap_attrinfo_access (handles_.vec_blob_attr, &v_ai);
		if (v_id == nullptr || DB_IS_NULL (v_id) || DB_VALUE_TYPE (v_id) != DB_TYPE_BIGINT
		    || v_blob == nullptr || DB_IS_NULL (v_blob)
		    || (DB_VALUE_TYPE (v_blob) != DB_TYPE_VARBIT && DB_VALUE_TYPE (v_blob) != DB_TYPE_BIT))
		  {
		    continue;
		  }
		const node_id_t nid = static_cast<node_id_t> (db_get_bigint (v_id));
		size_t target_idx = INVALID_IDX;
		if (use_flat)
		  {
		    if (nid >= 0 && static_cast<size_t> (nid) < flat_idx.size ())
		      {
			target_idx = flat_idx[static_cast<size_t> (nid)];
		      }
		  }
		else
		  {
		    auto it = map_idx.find (nid);
		    if (it != map_idx.end ())
		      {
			target_idx = it->second;
		      }
		  }
		if (target_idx == INVALID_IDX)
		  {
		    continue;
		  }
		int bit_len = 0;
		const char *raw = db_get_bit (v_blob, &bit_len);
		if (raw == nullptr || bit_len <= 0 || (bit_len % 8) != 0)
		  {
		    continue;
		  }
		(void) deserialize_vec_payload (reinterpret_cast<const uint8_t *> (raw),
						static_cast<size_t> (bit_len / 8),
						out_nodes[target_idx].q_min,
						out_nodes[target_idx].q_scale,
						out_nodes[target_idx].vec_bytes);
	      }
	    heap_attrinfo_end (thread_p, &v_ai);
	    heap_scancache_end (thread_p, &v_sc);
	    if (v_last_sc != S_END)
	      {
		out_nodes.clear ();
		return ER_FAILED;
	      }
	  }

	return NO_ERROR;
      }
    catch (...)
      {
	out_nodes.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

} /* namespace cubvector */
