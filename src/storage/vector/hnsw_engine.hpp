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
 * hnsw_engine.hpp - HNSW insert, tombstone delete, parallel bulk build, and
 *                   stateful Iterative HNSW Scan with 2-stage FP32 re-ranking.
 */

#ifndef _HNSW_ENGINE_HPP_
#define _HNSW_ENGINE_HPP_

#include "vector_graph_cache.hpp"
#include "vector_index_store.hpp"

#include <cstdint>
#include <functional>
#include <queue>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cubvector
{

  struct hnsw_candidate
  {
    float dist;
    node_id_t node_id;
    vec_oid row_oid;
  };

  struct hnsw_min_dist_cmp
  {
    bool operator() (const hnsw_candidate &a, const hnsw_candidate &b) const noexcept
    {
      return a.dist > b.dist; /* min-heap on dist */
    }
  };

  struct hnsw_max_dist_cmp
  {
    bool operator() (const hnsw_candidate &a, const hnsw_candidate &b) const noexcept
    {
      return a.dist < b.dist; /* max-heap on dist */
    }
  };

  struct bulk_vector_item
  {
    vec_oid row_oid;
    std::vector<float> fp32;
  };

  /* Callback for 2-stage exact FP32 re-ranking: loads exact FP32 vector for a row_oid.
   * Returns NO_ERROR on success, or sets out_visible=false if MVCC/WHERE rejects row. */
  using fp32_loader_fn = std::function<int (const vec_oid &row_oid, std::vector<float> &out_fp32, bool &out_visible)>;

  /* Stateful Iterative HNSW Scan (pgvector 0.8 relaxed/strict iterative scan pattern).
   * Preserves priority queue & visited set across batch expansions so filtered WHERE
   * queries always return K matching rows without restarting HNSW from scratch. */
  class hnsw_iter_state
  {
  public:
    hnsw_iter_state () = default;
    ~hnsw_iter_state () noexcept;

    hnsw_iter_state (const hnsw_iter_state &) = delete;
    hnsw_iter_state &operator= (const hnsw_iter_state &) = delete;

    int init (cubthread::entry *thread_p,
	      IVectorIndexStore *store,
	      VectorGraphCache *cache,
	      const TxVectorDelta *delta,
	      const float *query_fp32,
	      uint16_t dim,
	      int32_t initial_ef,
	      int32_t max_scan_tuples,
	      bool has_filter = true) noexcept;

    /* Advance HNSW graph traversal to yield up to `batch_size` nearest unemitted non-deleted
     * candidates. Dynamically expands ef up to max_scan_tuples. */
    int advance (cubthread::entry *thread_p, int32_t batch_size,
		 std::vector<hnsw_candidate> &out_batch) noexcept;

    bool is_exhausted () const noexcept
    {
      return exhausted_;
    }

    int32_t visited_count () const noexcept
    {
      return visited_count_;
    }

    const vector_index_meta &meta () const noexcept
    {
      return meta_;
    }

  private:
    cached_node_ptr load_node (cubthread::entry *thread_p, int16_t level, node_id_t id, int &err) noexcept;
    float eval_dist_to_query (const hnsw_node_record &l0_node) const noexcept;
    float eval_dist_raw_to_query (const uint8_t *vec_ptr, size_t vec_len,
				  float node_qmin, float node_qscale) const noexcept;
    float eval_flat_dist_1x (const FlatGraphSnapshot &snap, node_id_t id) const noexcept;
    void eval_flat_dist_4x (const FlatGraphSnapshot &snap, const node_id_t ids[4], float out[4]) const noexcept;
    void release_visited_table () noexcept;
    void flush_snap_hits () noexcept;
    bool visited_test_and_set (node_id_t id);

    IVectorIndexStore *store_ = nullptr;
    VectorGraphCache *cache_ = nullptr;
    const TxVectorDelta *delta_ = nullptr;
    flat_snapshot_ptr snap_;
    bool has_delta_ = false;
    uint64_t snap_hits_ = 0;

    vector_index_meta meta_;
    std::vector<float> query_fp32_;
    float query_fp32_norm_inv_ = 0.0f;
    std::vector<int8_t> query_int8_;
    float query_qmin_ = 0.0f;
    float query_qscale_ = 0.0f;
    /* OPT-1: 7-bit unsigned query representation for overflow-free AVX2 VPMADDUBSW INT8 search */
    std::vector<uint8_t> query_u7_;
    float query_u7_min_ = 0.0f;
    float query_u7_scale_ = 0.0f;
    int32_t query_u7_sum_ = 0;
    double query_u7_norm_sq_ = 0.0;
    float query_u7_norm_inv_ = 0.0f;
    std::vector<float> query_pq_lut_;
    std::vector<uint8_t> query_bq1_;
    std::vector<float> query_bq1_lut_;
    float query_bq1_norm_ = 0.0f;

    int32_t cur_ef_ = 40;
    int32_t max_scan_tuples_ = 20000;
    int32_t visited_count_ = 0;
    bool exhausted_ = false;
    bool initialized_ = false;
    bool has_filter_ = true;
    bool first_pass_ = true;

    /* Fast generation-stamped visited array (TLS-reused when available, zero mallocs per query). */
    bool owns_tls_visited_ = false;
    uint32_t *visited_stamps_ = nullptr;
    size_t visited_stamps_size_ = 0;
    uint32_t visited_gen_ = 0;
    std::unordered_set<node_id_t> visited_overflow_;

    std::priority_queue<hnsw_candidate, std::vector<hnsw_candidate>, hnsw_min_dist_cmp> frontier_;
    std::priority_queue<hnsw_candidate, std::vector<hnsw_candidate>, hnsw_min_dist_cmp> ready_heap_;
    std::priority_queue<hnsw_candidate, std::vector<hnsw_candidate>, hnsw_max_dist_cmp> beam_w_;
    std::vector<hnsw_candidate> overflow_frontier_;
    std::vector<hnsw_candidate> overflow_ready_;
  };

  /* Core HNSW Operations */
  class HnswEngine
  {
  public:
    /* Single-row INSERT: inserts vector into store + TxVectorDelta (never directly into shared cache).
     * dml_ef_override > 0 caps online DML beam width (vector_dml_ef_construction); 0 uses meta.ef_construction. */
    static int insert_node (cubthread::entry *thread_p,
			    IVectorIndexStore &store,
			    VectorGraphCache *cache,
			    TxVectorDelta *delta,
			    const vec_oid &row_oid,
			    const float *fp32_vec,
			    uint16_t dim,
			    node_id_t *out_node_id = nullptr,
			    uint16_t dml_ef_override = 0) noexcept;

    /* Phase 5-A: Build a contiguous CSR FlatGraphSnapshot from all committed rows in store
     * (used after REBUILD CONCURRENTLY Phase D and lazily on cold restart / post-invalidation).
     * Sets *out_too_large = true if graph exceeds max_bytes so callers can skip repeated scans. */
    static int build_snapshot_from_store (cubthread::entry *thread_p,
					  IVectorIndexStore &store,
					  const vector_index_meta &meta,
					  size_t max_bytes,
					  std::shared_ptr<FlatGraphSnapshot> &out_snap,
					  bool *out_too_large = nullptr) noexcept;

    /* Tombstone DELETE by row_oid. */
    static int delete_by_row_oid (cubthread::entry *thread_p,
				  IVectorIndexStore &store,
				  TxVectorDelta *delta,
				  const vec_oid &row_oid) noexcept;

    /* Parallel in-memory HNSW build + sorted bulk flush into store (CREATE VECTOR INDEX). */
    static int bulk_build (cubthread::entry *thread_p,
			   IVectorIndexStore &store,
			   VectorGraphCache *cache,
			   const vector_index_meta &initial_meta,
			   const std::vector<bulk_vector_item> &items,
			   int num_threads = 4) noexcept;

    /* WP-16: Encode a single FP32 vector directly into compact quantized hnsw_node_record (streaming Pass 1). */
    static int encode_node_for_bulk (const vector_index_meta &meta,
				     node_id_t id,
				     const vec_oid &row_oid,
				     const float *fp32_vec,
				     uint16_t dim,
				     hnsw_node_record &out_l0) noexcept;

    /* WP-16: Memory-bounded parallel HNSW build directly from pre-encoded compact nodes (no raw FP32 in RAM). */
    static int bulk_build_encoded (cubthread::entry *thread_p,
				   IVectorIndexStore &store,
				   VectorGraphCache *cache,
				   const vector_index_meta &initial_meta,
				   std::vector<hnsw_node_record> &encoded_nodes,
				   int num_threads = 4,
				   size_t cache_warm_limit_bytes = 0) noexcept;

    /* High-level Filtered Iterative Top-K Search with optional 2-stage FP32 exact re-ranking. */
    static int search_top_k (cubthread::entry *thread_p,
			     IVectorIndexStore &store,
			     VectorGraphCache *cache,
			     const TxVectorDelta *delta,
			     const float *query_fp32,
			     uint16_t dim,
			     int32_t k,
			     int32_t ef_search,
			     int32_t max_scan_tuples,
			     const fp32_loader_fn &filter_and_load_fp32,
			     std::vector<std::pair<double, vec_oid>> &out_results) noexcept;
  };

} /* namespace cubvector */

#endif /* _HNSW_ENGINE_HPP_ */
