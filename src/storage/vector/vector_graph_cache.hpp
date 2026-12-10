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

    cached_node_ptr get_node (uint64_t index_id, int16_t level, node_id_t node_id) noexcept;
    void put_node (uint64_t index_id, const hnsw_node_record &node) noexcept;
    void evict_node (uint64_t index_id, int16_t level, node_id_t node_id) noexcept;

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
    void evict_if_needed_locked (size_t sidx, size_t shard_budget) noexcept;

    std::atomic<size_t> max_bytes_;
    std::atomic<size_t> current_bytes_;
    mutable std::atomic<uint64_t> disabled_misses_;

    mutable std::shared_mutex meta_mtx_;
    std::unordered_map<uint64_t, vector_index_meta> meta_map_;
    std::unordered_map<uint64_t, uint64_t> epoch_map_;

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
      vector_index_meta prev_meta;
      cached_node_ptr prev_node;
    };

    std::unordered_map<uint64_t, vector_index_meta> meta_overlay_;
    std::unordered_map<cache_node_key, cached_node_ptr, cache_node_key_hash> node_overlay_;
    std::vector<undo_entry> undo_log_;
  };

} /* namespace cubvector */

#endif /* _VECTOR_GRAPH_CACHE_HPP_ */
