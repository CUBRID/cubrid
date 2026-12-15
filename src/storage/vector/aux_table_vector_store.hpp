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
 * aux_table_vector_store.hpp - v1 IVectorIndexStore backed by CUBRID auxiliary tables
 *
 * Auxiliary table schemas (created with parent table TDE inheritance):
 *   __cub_vec_<id>_meta  (id INT PRIMARY KEY, meta_blob VARBIT)
 *   __cub_vec_<id>_graph (node_key BIGINT PRIMARY KEY, row_oid_u64 BIGINT UNIQUE, node_blob VARBIT)
 *
 * Because all mutations flow through CUBRID's native heap/B-tree/locator layer,
 * WAL crash recovery, MVCC, TDE encryption, HA applylogdb, backup/restore, and
 * unloaddb/loaddb work automatically without any new disk format or recovery index.
 */

#ifndef _AUX_TABLE_VECTOR_STORE_HPP_
#define _AUX_TABLE_VECTOR_STORE_HPP_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "heap_file.h"
#include "oid.h"
#include "storage_common.h"
#include "vector_index_store.hpp"

#include <atomic>
#include <cstdint>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

namespace cubvector
{

  struct aux_table_handles
  {
    uint64_t index_id = 0;

    OID meta_cls_oid = OID_INITIALIZER;
    HFID meta_hfid = HFID_INITIALIZER;
    BTID meta_pk_btid = BTID_INITIALIZER;
    ATTR_ID meta_id_attr = 0;
    ATTR_ID meta_blob_attr = 1;

    OID graph_cls_oid = OID_INITIALIZER;
    HFID graph_hfid = HFID_INITIALIZER;
    BTID graph_pk_btid = BTID_INITIALIZER;
    BTID graph_rowoid_btid = BTID_INITIALIZER;
    ATTR_ID graph_key_attr = 0;
    ATTR_ID graph_rowoid_attr = 1;
    ATTR_ID graph_blob_attr = 2;

    /* Stage 3 (storage_format_ver=2): optional immutable write-once vector table (__cub_vec_<id>_vec). */
    bool has_split_vec_table = false;
    OID vec_cls_oid = OID_INITIALIZER;
    HFID vec_hfid = HFID_INITIALIZER;
    BTID vec_pk_btid = BTID_INITIALIZER;
    ATTR_ID vec_id_attr = 0;
    ATTR_ID vec_blob_attr = 1;
  };

  class AuxTableVectorStore final : public IVectorIndexStore
  {
  public:
    explicit AuxTableVectorStore (const aux_table_handles &handles);
    ~AuxTableVectorStore () override = default;

    uint64_t index_id () const noexcept override
    {
      return handles_.index_id;
    }

    const aux_table_handles &handles () const noexcept
    {
      return handles_;
    }

    int read_meta (cubthread::entry *thread_p, vector_index_meta &out_meta) noexcept override;
    int update_meta (cubthread::entry *thread_p, const vector_index_meta &meta) noexcept override;
    int allocate_node_id (cubthread::entry *thread_p, node_id_t &out_node_id) noexcept override;

    int read_node (cubthread::entry *thread_p, int16_t level, node_id_t id,
		   hnsw_node_record &out_node, bool &out_found) noexcept override;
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
    uint8_t storage_version () const noexcept override
    {
      return VECTOR_STORAGE_VER_AUX_TABLE;
    }

    const char *storage_backend_name () const noexcept override
    {
      return "AUX_TABLE";
    }

    int mark_deleted (cubthread::entry *thread_p, node_id_t node_id, int16_t max_level) noexcept override;

    /* Acquire SCH_S_LOCK on meta -> graph aux classes so REBUILD CONCURRENTLY / DROP TABLE
     * cannot destroy disk sectors while a reader is scanning and uncommitted shadow tables
     * wait cleanly for COMMIT before readers access them. Compatible with all DML IX_LOCKs. */
    int acquire_read_lock (cubthread::entry *thread_p) noexcept override;

    /* Acquire IX_LOCK on meta -> graph aux classes BEFORE accessing any B-tree/heap page so
     * writers waiting across a REBUILD CONCURRENTLY swap never touch freed sectors. */
    int acquire_class_write_lock (cubthread::entry *thread_p) noexcept override;

    /* Acquire canonical per-index writer X_LOCK on meta row (id=1) before mutating graph rows.
     * Readers use MVCC/VectorGraphCache and never block; concurrent writers serialize deadlock-free. */
    int acquire_write_lock (cubthread::entry *thread_p) noexcept override;

    /* Lightweight MVCC scan of graph auxiliary table to count live/tombstone/upper-level nodes. */
    int scan_node_health (cubthread::entry *thread_p, int64_t &out_live_l0,
			  int64_t &out_tombstone_l0, int64_t &out_upper_nodes) noexcept override;

    /* Upsert a node and return its physical heap OID (used by DirectPageVectorStore v2). */
    int upsert_node_returning_oid (cubthread::entry *thread_p, const hnsw_node_record &node,
				   OID &out_slot_oid) noexcept;

    /* Bulk-upsert nodes and optionally return (node_key, physical_oid) pairs for DirectPage v2. */
    int bulk_upsert_nodes_returning_oids (cubthread::entry *thread_p,
					  const std::vector<hnsw_node_record> &nodes,
					  std::vector<std::pair<int64_t, OID>> *out_slot_oids,
					  std::vector<std::pair<int64_t, OID>> *out_vec_slot_oids = nullptr) noexcept;

    /* Helper for deriving immutable _vec table name from _graph table name. */
    static std::string derive_vec_table_name (const char *graph_table_name);

    /* Helper for resolving auxiliary table OID/HFID/BTID handles by table name on the server.
     * OPT-3: allow_deferred_graph_btids permits NULL graph/vec PK/UNIQUE BTIDs during heap-only bulk load;
     * ensure_graph_btids_resolved() lazily populates them once after deferred DDL creates the B+Trees. */
    static int resolve_handles (cubthread::entry *thread_p, uint64_t index_id,
				const char *meta_table_name, const char *graph_table_name,
				aux_table_handles &out_handles,
				bool allow_deferred_graph_btids = false) noexcept;

    void invalidate_local_cache () noexcept override;

    void get_split_storage_stats (split_storage_stats &out_stats) const noexcept override;

    bool get_aux_attr_ids (int &out_meta_blob_attr, int &out_graph_key_attr,
			   int *out_vec_id_attr = nullptr) const noexcept override
    {
      out_meta_blob_attr = static_cast<int> (handles_.meta_blob_attr);
      out_graph_key_attr = static_cast<int> (handles_.graph_key_attr);
      if (out_vec_id_attr != nullptr)
	{
	  *out_vec_id_attr = handles_.has_split_vec_table ? static_cast<int> (handles_.vec_id_attr) : -1;
	}
      return out_meta_blob_attr >= 0 && out_graph_key_attr >= 0;
    }

    /* Read immutable level-0 vector payload from split _vec table by node_id PK. */
    int read_vec_payload (cubthread::entry *thread_p, node_id_t node_id, hnsw_node_record &io_node,
			  OID *out_vec_oid = nullptr) noexcept;

    /* Direct slotted-page read of immutable level-0 vector payload from split _vec table by OID. */
    int read_vec_payload_by_oid (cubthread::entry *thread_p, const OID &vec_slot_oid,
				 node_id_t expected_id, HEAP_SCANCACHE &scan_cache,
				 HEAP_CACHE_ATTRINFO &attr_info, std::vector<char> &rec_buf,
				 hnsw_node_record &io_node, bool &out_found) noexcept;

    /* Canonical (level, node_id) 64-bit sort key for graph PK. */
    static int64_t pack_node_key (int16_t level, node_id_t node_id) noexcept
    {
      return (static_cast<int64_t> (level) << 48) | (node_id & 0x0000FFFFFFFFFFFFLL);
    }

    static void unpack_node_key (int64_t key, int16_t &out_level, node_id_t &out_node_id) noexcept
    {
      out_level = static_cast<int16_t> (static_cast<uint64_t> (key) >> 48);
      out_node_id = static_cast<node_id_t> (key & 0x0000FFFFFFFFFFFFLL);
    }

    /* Binary serializers (little-endian, self-describing). */
    static void serialize_meta (const vector_index_meta &meta, std::vector<uint8_t> &out);
    static bool deserialize_meta (const uint8_t *data, size_t len, vector_index_meta &out) noexcept;
    static bool deserialize_meta_epoch (const uint8_t *data, size_t len, uint64_t &out_epoch) noexcept;
    static void serialize_node (const hnsw_node_record &node, int16_t max_level_hint, std::vector<uint8_t> &out);
    static void serialize_node_edge_only (const hnsw_node_record &node, int16_t max_level_hint,
					  std::vector<uint8_t> &out);
    static bool deserialize_node (const uint8_t *data, size_t len, hnsw_node_record &out,
				  int16_t *out_max_level_hint = nullptr) noexcept;
    static void serialize_vec_payload (float q_min, float q_scale, const std::vector<uint8_t> &vec_bytes,
				       std::vector<uint8_t> &out);
    static bool deserialize_vec_payload (const uint8_t *data, size_t len, float &out_q_min, float &out_q_scale,
					 std::vector<uint8_t> &out_vec_bytes) noexcept;

    /* Lightweight single-column RECDES extractors for incremental HA standby invalidation. */
    static bool extract_graph_node_key_from_recdes (cubthread::entry *thread_p, const OID &graph_cls_oid,
						    ATTR_ID graph_key_attr, const OID &inst_oid, RECDES *recdes,
						    int16_t &out_level, node_id_t &out_node_id) noexcept;
    static bool extract_vec_node_id_from_recdes (cubthread::entry *thread_p, const OID &vec_cls_oid,
						 ATTR_ID vec_id_attr, const OID &inst_oid, RECDES *recdes,
						 node_id_t &out_node_id) noexcept;
    static bool extract_meta_epoch_from_recdes (cubthread::entry *thread_p, const OID &meta_cls_oid,
						ATTR_ID meta_blob_attr, const OID &inst_oid, RECDES *recdes,
						uint64_t &out_version_epoch) noexcept;

    /* Lazily resolves deferred OPT-3 graph/vec PK/UNIQUE BTIDs (safe for concurrent callers). */
    int ensure_graph_btids_resolved (cubthread::entry *thread_p,
				     BTID *out_pk_btid = nullptr,
				     BTID *out_rowoid_btid = nullptr,
				     BTID *out_vec_pk_btid = nullptr) noexcept;

  private:
    aux_table_handles handles_;
    mutable std::shared_mutex btid_mu_;
    bool graph_btids_ready_ = false;
    std::atomic<int64_t> next_node_id_{1};
    std::atomic<bool> next_node_id_inited_{false};
    std::atomic<uint64_t> split_vec_writes_{0};
    std::atomic<uint64_t> split_edge_only_updates_{0};

    int insert_vec_row_internal (cubthread::entry *thread_p, node_id_t node_id, float q_min, float q_scale,
				 const std::vector<uint8_t> &vec_bytes, HEAP_SCANCACHE *existing_sc = nullptr,
				 HEAP_CACHE_ATTRINFO *existing_ai = nullptr,
				 OID *out_vec_oid = nullptr) noexcept;

    int upsert_graph_row_internal (cubthread::entry *thread_p, const hnsw_node_record &node,
				   int16_t max_level_hint, bool clear_row_oid,
				   OID *out_slot_oid = nullptr) noexcept;
  };

  /* Thread-local reentrancy guard so writes into __cub_vec_* auxiliary tables never recurse into user DML hooks. */
  struct ScopedAuxWriteGuard
  {
    bool prev_;
    ScopedAuxWriteGuard () noexcept;
    ~ScopedAuxWriteGuard () noexcept;
    static bool is_active () noexcept;
  };

} /* namespace cubvector */

#endif /* _AUX_TABLE_VECTOR_STORE_HPP_ */
