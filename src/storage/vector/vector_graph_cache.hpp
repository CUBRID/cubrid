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
 * vector_graph_cache.hpp - Leaf-lock Striped VectorGraphCache + TxVectorDelta overlay
 *
 * Strict Lock Ordering (ADR-VEC-001):
 *   Level 5 (Leaf Lock): VectorGraphCache shard locks MUST NEVER be held while
 *   calling pgbuf_fix(), heap/B-tree, or IVectorIndexStore I/O.
 */

#ifndef _VECTOR_GRAPH_CACHE_HPP_
#define _VECTOR_GRAPH_CACHE_HPP_

#include "vector_index_store.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace cubvector
{

  struct cache_node_key
  {
    uint64_t index_id;
    int16_t level;
    node_id_t node_id;

    bool operator== (const cache_node_key &o) const noexcept
    {
      return index_id == o.index_id && level == o.level && node_id == o.node_id;
    }
  };

  struct cache_node_key_hash
  {
    size_t operator() (const cache_node_key &k) const noexcept
    {
      uint64_t h = k.index_id * 0x9E3779B97F4A7C15ULL;
      h ^= static_cast<uint64_t> (k.node_id) * 0xBF58476D1CE4E5B9ULL;
      h ^= static_cast<uint64_t> (static_cast<uint16_t> (k.level)) * 0x94D049BB133111EBULL;
      h ^= (h >> 30);
      return static_cast<size_t> (h);
    }
  };

  using cached_node_ptr = std::shared_ptr<const hnsw_node_record>;

  /* Immutable contiguous CSR snapshot of a built HNSW index for lock-free O(1) traversal.
   * Strictly a volatile read-through cache representation (WAL/IVectorIndexStore remains
   * the durable source of truth). Post-build committed DML marks affected nodes in
   * dirty_l0_bits / has_dirty_upper so readers seamlessly fall back to sharded cache/store. */
  struct FlatGraphSnapshot
  {
    uint64_t index_id = 0;
    uint64_t version_epoch = 0;
    uint32_t num_nodes = 0;     /* Dense node IDs 1 .. num_nodes */
    int16_t max_level = 0;
    uint32_t vec_bytes_len = 0; /* Encoded vector payload bytes per node */
    uint32_t vec_stride = 0;    /* 64-byte aligned stride in vec_arena */
    size_t total_bytes = 0;

    /* 64-byte aligned contiguous Level-0 vector arena: node id -> vec_arena + (id - 1) * vec_stride. */
    std::vector<uint8_t> vec_arena_storage;
    uint8_t *vec_arena = nullptr;

    /* Compact Level-0 CSR neighbor lists (index id in [1..num_nodes]). */
    std::vector<uint32_t> l0_nb_offsets; /* size num_nodes + 2 */
    std::vector<node_id_t> l0_nb_arena;

    /* Compact Level-0 per-node metadata (index id in [1..num_nodes]). */
    std::vector<vec_oid> l0_row_oids;    /* size num_nodes + 1 */
    std::vector<uint8_t> l0_deleted;     /* size num_nodes + 1 */
    std::vector<float> l0_qmins;         /* size num_nodes + 1 (INT8 only) */
    std::vector<float> l0_qscales;       /* size num_nodes + 1 (INT8 only) */
    /* OPT-1 / H-4: Conditional precomputed per-node distance metadata (allocated only when metric uses it). */
    std::vector<float> l0_norm_inv;      /* size num_nodes + 1 (COSINE for INT8/FP16/FP32) */
    std::vector<float> l0_norm_sq;       /* size num_nodes + 1 (L2 for INT8 only) */
    std::vector<int32_t> l0_sum_b;       /* size num_nodes + 1 (INT8 COSINE/L2/NEG_IP) */
    std::vector<float> l0_cb;            /* size num_nodes + 1 (INT8 COSINE/L2/NEG_IP: q_min + 127*q_scale) */

    /* Compact upper-level CSR slices (upper_levels[lv - 1] for lv >= 1). */
    struct upper_level_data
    {
      std::unordered_map<node_id_t, std::pair<uint32_t, uint32_t>> node_slice;
      std::vector<node_id_t> nb_arena;
    };
    std::vector<upper_level_data> upper_levels;

    /* Atomic dirty tracking for post-build committed DML (put_node / evict_node). */
    std::unique_ptr<std::atomic<uint64_t>[]> dirty_l0_bits;
    size_t dirty_l0_words = 0;
    std::atomic<bool> has_dirty_l0 {false};
    std::atomic<bool> has_dirty_upper {false};

    FlatGraphSnapshot () = default;
    ~FlatGraphSnapshot () = default;
    FlatGraphSnapshot (const FlatGraphSnapshot &) = delete;
    FlatGraphSnapshot &operator= (const FlatGraphSnapshot &) = delete;

    bool allocate_vec_arena (uint32_t count, uint32_t payload_bytes) noexcept;
    void init_dirty_bitmap (uint32_t count);

    inline bool is_l0_dirty (node_id_t id) const noexcept
    {
      if (id < 1 || id > static_cast<node_id_t> (num_nodes))
	{
	  return true;
	}
      if (!has_dirty_l0.load (std::memory_order_acquire))
	{
	  return false;
	}
      const size_t idx = static_cast<size_t> (id);
      const size_t w = idx >> 6;
      if (w >= dirty_l0_words)
	{
	  return true;
	}
      return (dirty_l0_bits[w].load (std::memory_order_acquire) & (1ULL << (idx & 63u))) != 0ULL;
    }

    inline void mark_dirty (int16_t level, node_id_t id) noexcept
    {
      if (level > 0)
	{
	  if (!has_dirty_upper.load (std::memory_order_relaxed))
	    {
	      has_dirty_upper.store (true, std::memory_order_release);
	    }
	  return;
	}
      if (id >= 1 && id <= static_cast<node_id_t> (num_nodes))
	{
	  const size_t idx = static_cast<size_t> (id);
	  const size_t w = idx >> 6;
	  if (w < dirty_l0_words)
	    {
	      dirty_l0_bits[w].fetch_or (1ULL << (idx & 63u), std::memory_order_release);
	    }
	}
      if (id >= 1 && !has_dirty_l0.load (std::memory_order_relaxed))
	{
	  has_dirty_l0.store (true, std::memory_order_release);
	}
    }

    inline const uint8_t *l0_vec_ptr (node_id_t id) const noexcept
    {
      return vec_arena + static_cast<size_t> (id - 1) * static_cast<size_t> (vec_stride);
    }
  };

  using flat_snapshot_ptr = std::shared_ptr<const FlatGraphSnapshot>;

  /* Server-wide shared read-through cache for HNSW graph nodes & index metadata.
   * Level >= 1 nodes are pinned with priority; Level 0 nodes use per-shard LRU eviction. */
  class VectorGraphCache
  {
  public:
    static constexpr size_t NUM_SHARDS = 64;

    explicit VectorGraphCache (size_t max_bytes = 256ULL * 1024ULL * 1024ULL) noexcept;
    ~VectorGraphCache () = default;

    VectorGraphCache (const VectorGraphCache &) = delete;
    VectorGraphCache &operator= (const VectorGraphCache &) = delete;

    void set_max_bytes (size_t max_bytes) noexcept;
    size_t max_bytes () const noexcept;
    size_t current_bytes () const noexcept;

    /* Pure memory lookups (Leaf Lock only; NEVER performs disk I/O). */
    bool get_meta (uint64_t index_id, vector_index_meta &out_meta) const noexcept;
    void put_meta (const vector_index_meta &meta) noexcept;
    void evict_meta (uint64_t index_id) noexcept;

    cached_node_ptr get_node (uint64_t index_id, int16_t level, node_id_t node_id) noexcept;
    void put_node (uint64_t index_id, const hnsw_node_record &node, bool mark_snapshot_dirty = false) noexcept;
    void evict_node (uint64_t index_id, int16_t level, node_id_t node_id) noexcept;

    /* Contiguous CSR snapshot cache (returns nullptr when max_bytes == 0 or not installed). */
    flat_snapshot_ptr get_snapshot (uint64_t index_id) const noexcept;
    bool put_snapshot (uint64_t index_id, std::shared_ptr<FlatGraphSnapshot> snap) noexcept;
    void add_hits (uint64_t index_id, uint64_t count) noexcept;

    /* Invalidate entire index (on DROP INDEX, DROP TABLE, or HA applylogdb replay). */
    void invalidate_index (uint64_t index_id) noexcept;
    uint64_t get_index_epoch (uint64_t index_id) const noexcept;
    void clear_all () noexcept;

    struct stats_snapshot
    {
      uint64_t hits;
      uint64_t misses;
      uint64_t evictions;
      size_t used_bytes;
    };
    stats_snapshot get_stats () const noexcept;

  private:
    struct shard_entry
    {
      cached_node_ptr node;
      size_t bytes;
      bool pinned; /* true for level >= 1 */
      std::list<cache_node_key>::iterator lru_it;
    };

    struct alignas (64) cache_shard
    {
      mutable std::shared_mutex mtx;
      std::unordered_map<cache_node_key, shard_entry, cache_node_key_hash> map;
      std::list<cache_node_key> lru_level0; /* MRU at front, LRU at back */
    };

    /* Separate cache-line-aligned per-shard counters eliminate false sharing
     * both across 64 shards and with shard.mtx under high read concurrency. */
    struct alignas (64) shard_counters
    {
      mutable std::atomic<uint64_t> hits {0};
      mutable std::atomic<uint64_t> misses {0};
      std::atomic<uint64_t> evictions {0};
    };

    size_t shard_index (const cache_node_key &k) const noexcept;
    void evict_if_needed_locked (size_t sidx) noexcept;
    void mark_snapshot_dirty_if_present (uint64_t index_id, int16_t level, node_id_t node_id) noexcept;

    std::atomic<size_t> max_bytes_;
    std::atomic<size_t> current_bytes_;
    mutable std::atomic<uint64_t> disabled_misses_;
    std::atomic<size_t> snapshot_count_;

    mutable std::shared_mutex meta_mtx_;
    std::unordered_map<uint64_t, vector_index_meta> meta_map_;
    std::unordered_map<uint64_t, uint64_t> epoch_map_;
    std::unordered_map<uint64_t, std::shared_ptr<FlatGraphSnapshot>> snapshot_map_;

    cache_shard shards_[NUM_SHARDS];
    shard_counters shard_stats_[NUM_SHARDS];
  };

  /* Global server VectorGraphCache singleton lifecycle (called by boot_sr.c). */
  int vector_graph_cache_init (size_t max_bytes) noexcept;
  void vector_graph_cache_finalize () noexcept;
  VectorGraphCache *vector_graph_cache_get () noexcept;

  /* Per-transaction uncommitted delta overlay.
   * Ensures uncommitted INSERT/UPDATE/DELETE never pollute VectorGraphCache,
   * while still supporting Read-Your-Own-Writes and SAVEPOINT rollback. */
  class TxVectorDelta
  {
  public:
    TxVectorDelta () = default;
    ~TxVectorDelta () = default;

    void record_meta (const vector_index_meta &meta) noexcept;
    void record_node (uint64_t index_id, const hnsw_node_record &node) noexcept;
    void record_delete (uint64_t index_id, node_id_t node_id, int16_t max_level) noexcept;

    bool lookup_meta (uint64_t index_id, vector_index_meta &out_meta) const noexcept;
    cached_node_ptr lookup_node (uint64_t index_id, int16_t level, node_id_t node_id) const noexcept;
    bool is_deleted (uint64_t index_id, node_id_t node_id) const noexcept;

    /* Savepoint support: returns an opaque undo log watermark. */
    size_t create_savepoint () const noexcept;
    void rollback_to_savepoint (size_t sp_mark) noexcept;

    /* Called ONLY after transaction WAL COMMIT succeeds. */
    void publish_to_cache (VectorGraphCache *cache) noexcept;
    /* Called on transaction ROLLBACK / abort. */
    void discard () noexcept;
    bool empty () const noexcept;
    bool has_changes_for (uint64_t index_id) const noexcept;
    void collect_affected_index_ids (std::vector<uint64_t> &out_ids) const noexcept;

  private:
    enum class op_kind : uint8_t
    {
      META_SET,
      NODE_PUT,
      NODE_DEL
    };

    struct undo_entry
    {
      op_kind kind;
      uint64_t index_id;
      int16_t level;
      node_id_t node_id;
      bool had_prev;
      int16_t prev_del_max_level = 0;
      vector_index_meta prev_meta;
      cached_node_ptr prev_node;
    };

    std::unordered_map<uint64_t, vector_index_meta> meta_overlay_;
    std::unordered_map<cache_node_key, cached_node_ptr, cache_node_key_hash> node_overlay_;
    std::unordered_map<cache_node_key, int16_t, cache_node_key_hash> deleted_nodes_;
    std::vector<undo_entry> undo_log_;
  };

} /* namespace cubvector */

#endif /* _VECTOR_GRAPH_CACHE_HPP_ */
