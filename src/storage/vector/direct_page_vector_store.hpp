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
 * direct_page_vector_store.hpp - Phase 3 v2 IVectorIndexStore (Direct Slotted-Page Addressing)
 *
 * Key optimizations over v1 AuxTableVectorStore while keeping 100% native WAL/MVCC/TDE/HA safety:
 *   1. O(1) NodeSlotDirectory: maps (level, node_id) -> physical CUBRID slotted-page OID directly,
 *      completely bypassing B+Tree PK traversal (3-4 page fixes saved per cold node read).
 *   2. Page-Sorted Batch Prefetch (read_nodes_batch): sorts candidate node OIDs by
 *      (volid, pageid, slotid) and fetches all co-located nodes in a single HEAP_SCANCACHE pin.
 *   3. Single-pass sequential warm-up after server restart / crash recovery.
 */

#ifndef _DIRECT_PAGE_VECTOR_STORE_HPP_
#define _DIRECT_PAGE_VECTOR_STORE_HPP_

#include "aux_table_vector_store.hpp"
#include "heap_file.h"

#include <atomic>
#include <shared_mutex>
#include <unordered_map>

namespace cubvector
{

  class DirectPageVectorStore final : public IVectorIndexStore
  {
  public:
    explicit DirectPageVectorStore (const aux_table_handles &handles);
    ~DirectPageVectorStore () override = default;

    uint64_t index_id () const noexcept override
    {
      return backing_.index_id ();
    }

    uint8_t storage_version () const noexcept override
    {
      return VECTOR_STORAGE_VER_DIRECT_PAGE;
    }

    const char *storage_backend_name () const noexcept override
    {
      return "DIRECT_PAGE";
    }

    const aux_table_handles &handles () const noexcept
    {
      return backing_.handles ();
    }

    int read_meta (cubthread::entry *thread_p, vector_index_meta &out_meta) noexcept override;
    int update_meta (cubthread::entry *thread_p, const vector_index_meta &meta) noexcept override;
    int allocate_node_id (cubthread::entry *thread_p, node_id_t &out_node_id) noexcept override;

    /* Direct slotted-page OID read (bypasses B+Tree PK lookup on slot directory hit). */
    int read_node (cubthread::entry *thread_p, int16_t level, node_id_t id,
		   hnsw_node_record &out_node, bool &out_found) noexcept override;

    /* Physical (volid, pageid, slotid)-sorted batch fetch sharing a single HEAP_SCANCACHE. */
    int read_nodes_batch (cubthread::entry *thread_p, int16_t level,
			  const std::vector<node_id_t> &ids,
			  std::vector<hnsw_node_record> &out_nodes) noexcept override;

    int upsert_node (cubthread::entry *thread_p, const hnsw_node_record &node) noexcept override;
    int upsert_nodes_batch (cubthread::entry *thread_p,
			    const std::vector<hnsw_node_record> &nodes) noexcept override;
    int bulk_upsert_nodes (cubthread::entry *thread_p,
			   const std::vector<hnsw_node_record> &nodes) noexcept override;
    int scan_all_nodes (cubthread::entry *thread_p, std::vector<hnsw_node_record> &out_nodes,
			size_t max_nodes = 0) noexcept override;

    int find_node_by_row_oid (cubthread::entry *thread_p, const vec_oid &row_oid,
			      node_id_t &out_node_id, int16_t &out_max_level,
			      bool &out_found) noexcept override;
    int mark_deleted (cubthread::entry *thread_p, node_id_t node_id, int16_t max_level) noexcept override;

    int acquire_read_lock (cubthread::entry *thread_p) noexcept override;
    int acquire_class_write_lock (cubthread::entry *thread_p) noexcept override;
    int acquire_write_lock (cubthread::entry *thread_p) noexcept override;
    int scan_node_health (cubthread::entry *thread_p, int64_t &out_live_l0,
			  int64_t &out_tombstone_l0, int64_t &out_upper_nodes) noexcept override;

    bool get_direct_page_stats (direct_page_stats &out_stats) const noexcept override;

    void get_split_storage_stats (split_storage_stats &out_stats) const noexcept override
    {
      backing_.get_split_storage_stats (out_stats);
    }

    /* Warm NodeSlotDirectory via a single sequential heap scan (called lazily after restart). */
    void ensure_slot_directory_warmed (cubthread::entry *thread_p) noexcept;
    void invalidate_slot_directory () noexcept;
    void invalidate_local_cache () noexcept override
    {
      invalidate_slot_directory ();
      backing_.invalidate_local_cache ();
    }

    void invalidate_node_slot_cache (int16_t level, node_id_t node_id) noexcept override
    {
      erase_slot_oid (AuxTableVectorStore::pack_node_key (level, node_id));
    }

    bool get_aux_attr_ids (int &out_meta_blob_attr, int &out_graph_key_attr,
			   int *out_vec_id_attr = nullptr) const noexcept override
    {
      return backing_.get_aux_attr_ids (out_meta_blob_attr, out_graph_key_attr, out_vec_id_attr);
    }

  private:
    bool lookup_slot_oid (int64_t node_key, OID &out_oid) const noexcept;
    void record_slot_oid (int64_t node_key, const OID &oid) noexcept;
    void erase_slot_oid (int64_t node_key) noexcept;
    bool lookup_vec_slot_oid (node_id_t node_id, OID &out_oid) const noexcept;
    void record_vec_slot_oid (node_id_t node_id, const OID &oid) noexcept;
    void erase_vec_slot_oid (node_id_t node_id) noexcept;
    int fetch_split_vec_for_node (cubthread::entry *thread_p, hnsw_node_record &io_node) noexcept;
    int fetch_split_vecs_for_batch (cubthread::entry *thread_p, std::vector<hnsw_node_record> &io_nodes) noexcept;
    int read_node_direct_by_oid (cubthread::entry *thread_p, const OID &slot_oid,
				 int16_t expected_level, node_id_t expected_id,
				 HEAP_SCANCACHE &scan_cache, HEAP_CACHE_ATTRINFO &attr_info,
				 std::vector<char> &rec_buf, hnsw_node_record &out_node,
				 bool &out_found) noexcept;

    AuxTableVectorStore backing_;

    mutable std::shared_mutex dir_mu_;
    std::unordered_map<int64_t, OID> slot_dir_;   /* pack_node_key(level, node_id) -> physical _graph OID */
    std::unordered_map<node_id_t, OID> vec_slot_dir_; /* node_id -> physical _vec OID (Stage 3 write-once) */
    std::atomic<bool> dir_warmed_{false};

    mutable std::atomic<uint64_t> slot_dir_hits_{0};
    mutable std::atomic<uint64_t> slot_dir_misses_{0};
    mutable std::atomic<uint64_t> batch_page_sorts_{0};
  };

} /* namespace cubvector */

#endif /* _DIRECT_PAGE_VECTOR_STORE_HPP_ */
