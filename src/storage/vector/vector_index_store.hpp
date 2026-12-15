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
 * vector_index_store.hpp - Abstract persistence interface (IVectorIndexStore)
 *
 * Clean separation between HNSW/IVF algorithms and storage backends:
 *   v1 = AuxTableVectorStore (hidden CUBRID auxiliary tables: WAL/MVCC/HA automatic)
 *   v2 = DirectPageVectorStore (reserved for future dedicated FILE_VECTOR pages)
 */

#ifndef _VECTOR_INDEX_STORE_HPP_
#define _VECTOR_INDEX_STORE_HPP_

#include "vector_pq.hpp"
#include "vector_simd.hpp"
#include "vector_type.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace cubthread
{
  class entry;
}

namespace cubvector
{

  using node_id_t = int64_t;
  constexpr node_id_t INVALID_NODE_ID = -1;

  constexpr uint8_t VECTOR_STORAGE_VER_AUX_TABLE = 1;
  constexpr uint8_t VECTOR_STORAGE_VER_DIRECT_PAGE = 2;

  /* Compact 8-byte OID value (matches CUBRID OID layout: volid(2) + pageid(4) + slotid(2)). */
  struct vec_oid
  {
    int32_t pageid = -1;
    int16_t slotid = -1;
    int16_t volid = -1;

    bool is_null () const noexcept
    {
      return pageid < 0 || slotid < 0 || volid < 0;
    }

    bool operator== (const vec_oid &o) const noexcept
    {
      return pageid == o.pageid && slotid == o.slotid && volid == o.volid;
    }

    bool operator!= (const vec_oid &o) const noexcept
    {
      return ! (*this == o);
    }

    bool operator< (const vec_oid &o) const noexcept
    {
      if (volid != o.volid)
	{
	  return volid < o.volid;
	}
      if (pageid != o.pageid)
	{
	  return pageid < o.pageid;
	}
      return slotid < o.slotid;
    }

    uint64_t pack_u64 () const noexcept
    {
      return (static_cast<uint64_t> (static_cast<uint16_t> (volid)) << 48)
	     | (static_cast<uint64_t> (static_cast<uint32_t> (pageid)) << 16)
	     | static_cast<uint64_t> (static_cast<uint16_t> (slotid));
    }

    static vec_oid unpack_u64 (uint64_t v) noexcept
    {
      vec_oid o;
      o.volid = static_cast<int16_t> ((v >> 48) & 0xFFFFu);
      o.pageid = static_cast<int32_t> ((v >> 16) & 0xFFFFFFFFu);
      o.slotid = static_cast<int16_t> (v & 0xFFFFu);
      return o;
    }
  };

  struct vector_index_meta
  {
    uint64_t index_id = 0;         /* Packed index OID or logical ID */
    node_id_t entry_node_id = INVALID_NODE_ID;
    int16_t max_level = -1;
    node_id_t next_node_id = 1;
    uint16_t dim = 0;
    distance_metric metric = distance_metric::COSINE;
    uint16_t m = 16;
    uint16_t ef_construction = 64;
    uint8_t quantization = static_cast<uint8_t> (elem_type::INT8);
    uint8_t storage_version = VECTOR_STORAGE_VER_AUX_TABLE;
    uint64_t version_epoch = 1;
    std::shared_ptr<const PqCodebook> pq_codebook;
  };

  struct hnsw_node_record
  {
    node_id_t node_id = INVALID_NODE_ID;
    int16_t level = 0;
    vec_oid row_oid;
    bool is_deleted = false;
    float q_min = 0.0f;
    float q_scale = 0.0f;
    /* Stored ONLY on level 0 (empty on level >= 1 to eliminate duplication).
     * When quantization == INT8, holds dim int8 bytes; when FP32, holds 4*dim float bytes. */
    std::vector<uint8_t> vec_bytes;
    std::vector<node_id_t> neighbors;

    size_t approx_memory_bytes () const noexcept
    {
      return sizeof (hnsw_node_record) + vec_bytes.capacity () + neighbors.capacity () * sizeof (node_id_t);
    }
  };

  /* Abstract storage backend interface (ADR-VEC-001).
   * All methods return NO_ERROR (0) or negative CUBRID ER_* error code; never throw. */
  class IVectorIndexStore
  {
  public:
    virtual ~IVectorIndexStore () = default;

    virtual uint64_t index_id () const noexcept = 0;

    virtual int read_meta (cubthread::entry *thread_p, vector_index_meta &out_meta) noexcept = 0;
    virtual int update_meta (cubthread::entry *thread_p, const vector_index_meta &meta) noexcept = 0;
    virtual int allocate_node_id (cubthread::entry *thread_p, node_id_t &out_node_id) noexcept = 0;

    virtual int read_node (cubthread::entry *thread_p, int16_t level, node_id_t id,
			   hnsw_node_record &out_node, bool &out_found) noexcept = 0;
    virtual int read_nodes_batch (cubthread::entry *thread_p, int16_t level,
				  const std::vector<node_id_t> &ids,
				  std::vector<hnsw_node_record> &out_nodes) noexcept = 0;
    virtual int upsert_node (cubthread::entry *thread_p, const hnsw_node_record &node) noexcept = 0;

    /* Batched incremental upsert (shares attrinfo/scancache/buffers across DML node & reverse-edge writes). */
    virtual int upsert_nodes_batch (cubthread::entry *thread_p,
				    const std::vector<hnsw_node_record> &nodes) noexcept
    {
      for (const auto &n : nodes)
	{
	  int err = upsert_node (thread_p, n);
	  if (err != 0)
	    {
	      return err;
	    }
	}
      return 0;
    }

    /* Batch upsert in canonical (level, node_id) order for parallel bulk build. */
    virtual int bulk_upsert_nodes (cubthread::entry *thread_p,
				   const std::vector<hnsw_node_record> &nodes) noexcept = 0;

    /* Sequential scan of all committed graph records for FlatGraphSnapshot rebuild/warm-up. */
    virtual int scan_all_nodes (cubthread::entry *, std::vector<hnsw_node_record> &,
				size_t = 0) noexcept
    {
      return -1;
    }

    virtual int find_node_by_row_oid (cubthread::entry *thread_p, const vec_oid &row_oid,
				      node_id_t &out_node_id, int16_t &out_max_level,
				      bool &out_found) noexcept = 0;
    virtual int mark_deleted (cubthread::entry *thread_p, node_id_t node_id, int16_t max_level) noexcept = 0;

    /* Optional backend capabilities (implemented by v1 AuxTableVectorStore & v2 DirectPageVectorStore). */
    virtual uint8_t storage_version () const noexcept
    {
      return VECTOR_STORAGE_VER_AUX_TABLE;
    }

    virtual const char *storage_backend_name () const noexcept
    {
      return "AUX_TABLE";
    }

    virtual int acquire_read_lock (cubthread::entry *) noexcept
    {
      return 0;
    }

    virtual int acquire_class_write_lock (cubthread::entry *) noexcept
    {
      return 0;
    }

    virtual int acquire_write_lock (cubthread::entry *) noexcept
    {
      return 0;
    }

    virtual int scan_node_health (cubthread::entry *, int64_t &out_live_l0,
				  int64_t &out_tombstone_l0, int64_t &out_upper_nodes) noexcept
    {
      out_live_l0 = 0;
      out_tombstone_l0 = 0;
      out_upper_nodes = 0;
      return 0;
    }

    struct direct_page_stats
    {
      uint64_t slot_dir_entries = 0;
      uint64_t slot_dir_hits = 0;
      uint64_t slot_dir_misses = 0;
      uint64_t batch_page_sorts = 0;
    };

    virtual bool get_direct_page_stats (direct_page_stats &) const noexcept
    {
      return false;
    }

    struct split_storage_stats
    {
      uint8_t storage_format_ver = 1; /* 1=single _graph table, 2=split _vec (immutable) + _graph (edges) */
      bool split_vec_table = false;
      uint64_t split_vec_writes = 0;
      uint64_t split_edge_only_updates = 0;
    };

    virtual void get_split_storage_stats (split_storage_stats &out_stats) const noexcept
    {
      out_stats = split_storage_stats{};
    }

    virtual void invalidate_local_cache () noexcept
    {
    }

    /* Incremental per-node slot-directory invalidation (used on HA standby replay). */
    virtual void invalidate_node_slot_cache (int16_t /*level*/, node_id_t /*node_id*/) noexcept
    {
    }

    /* Return resolved auxiliary column IDs for lightweight single-attribute RECDES extraction. */
    virtual bool get_aux_attr_ids (int &out_meta_blob_attr, int &out_graph_key_attr,
				   int *out_vec_id_attr = nullptr) const noexcept
    {
      out_meta_blob_attr = -1;
      out_graph_key_attr = -1;
      if (out_vec_id_attr != nullptr)
	{
	  *out_vec_id_attr = -1;
	}
      return false;
    }
  };

} /* namespace cubvector */

#endif /* _VECTOR_INDEX_STORE_HPP_ */
