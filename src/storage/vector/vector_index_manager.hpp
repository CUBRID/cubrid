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
 * vector_index_manager.hpp - Server-side Vector Index Registry, TxVectorDelta Lifecycle,
 *                            Bulk Build, DML Maintenance & HA Cache Invalidation
 */

#ifndef _VECTOR_INDEX_MANAGER_HPP_
#define _VECTOR_INDEX_MANAGER_HPP_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "oid.h"
#include "storage_common.h"
#include "vector_index_store.hpp"
#include "sparse_inverted_index.hpp"
#include "vector_filter_expr.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct recdes;
typedef struct recdes RECDES;

namespace cubthread
{
  class entry;
}

namespace cubvector
{
  class AuxTableVectorStore;
  struct FlatGraphSnapshot;
  class HnswEngine;
  class TxVectorDelta;

  struct VectorIndexHandle
  {
    uint64_t index_id = 0;
    std::string index_name;
    std::string class_name;
    std::string col_name;
    std::string meta_table;
    std::string graph_table;

    OID class_oid = OID_INITIALIZER;
    OID meta_cls_oid = OID_INITIALIZER;
    OID vec_cls_oid = OID_INITIALIZER;
    OID graph_cls_oid = OID_INITIALIZER;
    ATTR_ID attr_id = -1;
    uint16_t dim = 0;
    distance_metric metric = distance_metric::COSINE;
    uint16_t m = 16;
    uint16_t ef_construction = 64;
    uint8_t quantization = static_cast<uint8_t> (elem_type::INT8);
    uint8_t storage_version = VECTOR_STORAGE_VER_AUX_TABLE;
    bool is_sparse = false;
    std::atomic<uint32_t> sparse_max_dim { 0 };

    /* WP-14 / WP-15 extended catalog metadata */
    bool is_partial = false;
    std::string filter_sql;
    std::string filter_spec_json;
    std::unique_ptr<VectorFilterExpr> filter_expr;
    uint64_t parent_index_id = 0;
    bool is_partition_parent = false;
    std::string ext_options_json;

    /* WP-16: Streaming parallel build & Online Concurrent Rebuild state */
    int parallel_threads = 0;
    bool streaming_build = false;
    std::atomic<uint64_t> version_epoch { 1 };
    std::atomic<bool> rebuild_in_progress { false };
    std::atomic<int> rebuild_phase { 0 }; /* 0=IDLE, 1=SNAPSHOT, 2=CATCHUP, 3=SWAP */
    /* OPT-4 / H-10: Lock-free non-rebuild reader fast-path synchronization.
     * rebuild_or_swap_active > 0 forces readers onto SCH_S_LOCK; Phase D & drop_index drain fast_readers == 0. */
    std::atomic<int> rebuild_or_swap_active { 0 };
    std::atomic<int> fast_readers { 0 };
    /* Phase 5-A: Lazy FlatGraphSnapshot warm-up & linearizable commit sequencing */
    std::atomic<uint64_t> dml_commit_seq { 0 };
    std::atomic<bool> snapshot_warming { false };
    std::atomic<uint64_t> snapshot_skip_epoch { 0 };
    std::atomic<size_t> snapshot_skip_max_bytes { 0 };
    std::atomic<uint64_t> ha_incremental_evictions { 0 };
    std::atomic<uint64_t> ha_full_invalidations { 0 };
    std::mutex snapshot_install_mu;
    std::atomic<bool> capture_active { false };
    std::mutex capture_mu;
    struct ShadowCaptureOp
    {
      uint64_t index_id = 0;
      vec_oid row_oid;
      bool is_delete = false;
      std::vector<float> fp32;
    };
    std::vector<ShadowCaptureOp> capture_queue;

    mutable std::mutex store_mu;
    std::shared_ptr<IVectorIndexStore> store;
    std::shared_ptr<IVectorIndexStore> prev_store;
    std::atomic<int> swap_pending_tran_index { -1 };
    std::shared_ptr<IVectorIndexStore> get_store () const
    {
      std::lock_guard<std::mutex> lk (store_mu);
      return store;
    }
    void set_store (std::shared_ptr<IVectorIndexStore> s)
    {
      std::lock_guard<std::mutex> lk (store_mu);
      store = std::move (s);
    }
    void begin_pending_swap (int tran_index, std::shared_ptr<IVectorIndexStore> new_store)
    {
      std::lock_guard<std::mutex> lk (store_mu);
      prev_store = std::move (store);
      store = std::move (new_store);
      swap_pending_tran_index.store (tran_index, std::memory_order_release);
    }
    void commit_pending_swap ()
    {
      std::lock_guard<std::mutex> lk (store_mu);
      prev_store.reset ();
      swap_pending_tran_index.store (-1, std::memory_order_release);
    }
    void abort_pending_swap ()
    {
      std::lock_guard<std::mutex> lk (store_mu);
      if (prev_store != nullptr)
	{
	  store = std::move (prev_store);
	}
      swap_pending_tran_index.store (-1, std::memory_order_release);
    }
    std::unique_ptr<SparseInvertedIndex> sparse_index;
    std::atomic<bool> sparse_warmed { false };
    std::mutex sparse_warm_mu;
  };

  class VectorIndexManager
  {
  public:
    static VectorIndexManager *instance () noexcept;
    static int init () noexcept;
    static void finalize () noexcept;

    bool has_any_index () const noexcept
    {
      return has_any_index_.load (std::memory_order_acquire);
    }

    /* Lazily loads persisted indexes from _cub_vector_indexes after server restart. */
    void ensure_catalog_loaded (cubthread::entry *thread_p) noexcept;

    /* Server-side HNSW bulk build + registration. */
    int build_index (cubthread::entry *thread_p, const OID &class_oid, ATTR_ID attr_id,
		     uint16_t dim, distance_metric metric, uint16_t m, uint16_t ef_construction,
		     int quantization_packed, uint64_t index_id, const char *index_name,
		     const char *meta_table, const char *graph_table) noexcept;

    /* WP-16: Online non-blocking REBUILD CONCURRENTLY (Shadow Graph + Capture Queue + Catch-Up + Atomic Swap). */
    int rebuild_index_concurrent (cubthread::entry *thread_p, const OID &class_oid, uint64_t index_id,
				  const char *index_name, const char *shadow_meta_table,
				  const char *shadow_graph_table) noexcept;

    /* Unregister + evict VectorGraphCache. */
    int drop_index (cubthread::entry *thread_p, const char *index_name, uint64_t index_id) noexcept;

    /* Find matching vector index for (class_oid, attr_id, metric), preferring implied partial index. */
    std::shared_ptr<VectorIndexHandle> find_index (cubthread::entry *thread_p, const OID &class_oid,
						   ATTR_ID attr_id, distance_metric metric,
						   const char *query_pred_json = nullptr) noexcept;

    /* Find vector index by index_id. */
    std::shared_ptr<VectorIndexHandle> find_index_by_id (cubthread::entry *thread_p, uint64_t index_id) noexcept;

    /* Find physical vector index for S_VECTOR_SCAN (resolves partition child index when index_id is a logical parent). */
    std::shared_ptr<VectorIndexHandle> find_index_for_scan (cubthread::entry *thread_p, uint64_t index_id,
							    const OID &scan_class_oid,
							    bool *out_is_empty_parent = nullptr) noexcept;

    /* Live diagnostics JSON for a named vector index (or global summary when index_name is NULL/empty/"*"). */
    int get_stats_json (cubthread::entry *thread_p, const char *index_name, std::string &out_json) noexcept;

    /* Lazily warms a SPARSE_INV index from its parent heap after cold restart. */
    int ensure_sparse_warmed (cubthread::entry *thread_p, const std::shared_ptr<VectorIndexHandle> &h) noexcept;

    /* Phase 5-A: Single-flight lazy FlatGraphSnapshot warm-up (cold restart / post-invalidation). */
    void try_warm_flat_snapshot (cubthread::entry *thread_p,
				 const std::shared_ptr<VectorIndexHandle> &handle,
				 const std::shared_ptr<IVectorIndexStore> &store_pin) noexcept;

    /* Extracts uncommitted sparse insert/delete overlay for current transaction. */
    void get_tx_sparse_overlay (int tran_index, uint64_t index_id,
				std::unordered_set<uint64_t> &out_deleted,
				std::unordered_map<uint64_t, sparse_vector> &out_inserted) noexcept;

    /* Per-transaction TxVectorDelta lifecycle (ADR-VEC-001). */
    std::shared_ptr<TxVectorDelta> get_or_create_tx_delta (int tran_index);
    std::shared_ptr<TxVectorDelta> find_tx_delta (int tran_index) noexcept;
    void on_tran_commit (int tran_index) noexcept;
    void on_tran_abort (int tran_index) noexcept;
    void on_savepoint (int tran_index, const char *savepoint_name) noexcept;
    void on_rollback_savepoint (int tran_index, const char *savepoint_name) noexcept;

    /* DML hooks invoked from locator_sr.c (outside if (has_index)). */
    int on_row_insert (cubthread::entry *thread_p, const OID &class_oid, const OID &inst_oid,
		       RECDES *recdes) noexcept;
    int on_row_update (cubthread::entry *thread_p, const OID &class_oid, const OID &inst_oid,
		       RECDES *old_recdes, RECDES *new_recdes, const ATTR_ID *att_id, int n_att_id) noexcept;
    int on_row_delete (cubthread::entry *thread_p, const OID &class_oid, const OID &inst_oid) noexcept;

    /* Invalidate cache if an auxiliary table is modified externally (e.g., HA applylogdb).
     * Uses per-node incremental eviction on _graph and epoch-checked meta eviction on _meta
     * so standby read-replicas keep their FlatGraphSnapshot alive across normal DML replay. */
    bool check_and_invalidate_aux_table (cubthread::entry *thread_p, const OID &class_oid,
					 const OID &inst_oid, RECDES *recdes, bool is_delete) noexcept;

    /* Invalidate in-memory SPARSE_INV index on HA standby when applylogdb replays parent table rows. */
    void invalidate_sparse_for_ha_applier (const OID &class_oid) noexcept;

    static uint64_t pack_oid (const OID &oid) noexcept
    {
      vec_oid v;
      v.volid = oid.volid;
      v.pageid = oid.pageid;
      v.slotid = oid.slotid;
      return v.pack_u64 ();
    }

  private:
    VectorIndexManager () = default;
    ~VectorIndexManager () = default;

    void register_handle_locked (std::shared_ptr<VectorIndexHandle> handle);

    enum class AuxTableKind : uint8_t
    {
      META = 0,
      GRAPH = 1,
      VEC = 2
    };

    struct AuxTableRef
    {
      uint64_t index_id = 0;
      AuxTableKind kind = AuxTableKind::GRAPH;
    };

    mutable std::shared_mutex reg_mu_;
    std::unordered_map<uint64_t, std::vector<std::shared_ptr<VectorIndexHandle>>> by_class_;
    std::unordered_map<uint64_t, std::shared_ptr<VectorIndexHandle>> by_id_;
    std::unordered_map<std::string, std::shared_ptr<VectorIndexHandle>> by_name_;
    std::unordered_map<uint64_t, AuxTableRef> aux_oid_to_ref_;

    std::atomic<bool> catalog_loaded_{false};
    std::mutex catalog_load_mu_;
    std::atomic<bool> has_any_index_{false};
    std::atomic<uint32_t> active_rebuilds_{0};

    /* Per-transaction uncommitted delta registry (keyed by CUBRID tran_index). */
    struct SparseTxOp
    {
      uint64_t index_id = 0;
      uint64_t oid_u64 = 0;
      bool is_delete = false;
      sparse_vector vec;
    };

    struct SavepointMark
    {
      std::string name;
      size_t delta_mark = 0;
      size_t sparse_mark = 0;
      size_t shadow_mark = 0;
    };

    struct PendingStoreSwap
    {
      uint64_t index_id = 0;
      std::shared_ptr<VectorIndexHandle> handle;
      OID old_meta_cls_oid = OID_INITIALIZER;
      OID old_vec_cls_oid = OID_INITIALIZER;
      OID old_graph_cls_oid = OID_INITIALIZER;
      std::string old_meta_table;
      std::string old_graph_table;
      uint64_t old_epoch = 1;
      /* Phase 5-A: Pre-built post-rebuild meta + FlatGraphSnapshot installed atomically on COMMIT. */
      vector_index_meta new_meta;
      bool has_new_meta = false;
      std::shared_ptr<FlatGraphSnapshot> new_snap;
    };

    struct TxDeltaEntry
    {
      std::shared_ptr<TxVectorDelta> delta;
      std::vector<SavepointMark> savepoints;
      std::vector<uint64_t> invalidate_on_abort;
      std::vector<SparseTxOp> sparse_ops;
      std::vector<VectorIndexHandle::ShadowCaptureOp> shadow_ops;
      std::vector<PendingStoreSwap> pending_swaps;
    };
    std::mutex tx_mu_;
    std::unordered_map<int, TxDeltaEntry> tx_deltas_;
  };

} /* namespace cubvector */

/* C-callable server hooks (all exceptions caught internally). */
extern int vector_index_manager_init (void);
extern void vector_index_manager_finalize (void);

extern void vector_tx_on_commit (int tran_index);
extern void vector_tx_on_abort (int tran_index);
extern void vector_tx_on_savepoint (int tran_index, const char *savepoint_name);
extern void vector_tx_on_rollback_savepoint (int tran_index, const char *savepoint_name);

extern int vector_locator_on_insert (cubthread::entry *thread_p, const OID *class_oid,
				     const OID *inst_oid, RECDES *recdes);
extern int vector_locator_on_update (cubthread::entry *thread_p, const OID *class_oid,
				     const OID *inst_oid, RECDES *old_recdes, RECDES *new_recdes,
				     const ATTR_ID *att_id, int n_att_id);
extern int vector_locator_on_delete (cubthread::entry *thread_p, const OID *class_oid,
				     const OID *inst_oid);
extern int vector_index_get_stats_json (cubthread::entry *thread_p, const char *index_name,
					char *out_buf, size_t out_buf_size);

#endif /* _VECTOR_INDEX_MANAGER_HPP_ */
