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
 * sparse_inverted_index.hpp - In-memory inverted posting list index with WAND/DAAT scoring
 *                             and AuxTableVectorStore-backed persistence for SPARSEVEC columns.
 */

#ifndef _SPARSE_INVERTED_INDEX_HPP_
#define _SPARSE_INVERTED_INDEX_HPP_

#include "vector_simd.hpp"
#include "vector_type.hpp"
#include "vector_index_store.hpp"

#include <cstdint>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cubvector
{

  struct sparse_posting
  {
    uint64_t row_oid_u64 = 0;
    float weight = 0.0f;
  };

  struct sparse_doc_entry
  {
    vec_oid row_oid;
    double norm_l2 = 0.0;
    double norm_l2_sq = 0.0;
    double norm_l1 = 0.0;
    sparse_vector vec;
  };

  struct sparse_bulk_item
  {
    vec_oid row_oid;
    sparse_vector vec;
  };

  /*
   * Thread-safe inverted posting list index for SPARSEVEC(max_dim).
   * - Supports exact O(nnz) NEG_INNER_PRODUCT, COSINE, L2, and L1 Top-K scoring.
   * - Persists CSR rows into the index's AuxTableVectorStore (inheriting WAL, MVCC, HA, TDE)
   *   and supports 1-pass cold-restart warm-up.
   */
  class SparseInvertedIndex
  {
  public:
    SparseInvertedIndex (uint32_t max_dim, distance_metric metric) noexcept;

    void clear () noexcept;
    void build_from_items (const std::vector<sparse_bulk_item> &items) noexcept;
    void upsert_doc (const vec_oid &row_oid, const sparse_vector &sv) noexcept;
    void remove_doc (const vec_oid &row_oid) noexcept;

    /*
     * Exact Top-K sparse search over committed postings + optional uncommitted TxVectorDelta overlay.
     * Returns candidates sorted by ascending distance (best first).
     */
    void search_top_k (const sparse_vector &query,
		       int32_t k,
		       const std::unordered_set<uint64_t> *tx_deleted_oids,
		       const std::unordered_map<uint64_t, sparse_vector> *tx_inserted_docs,
		       std::vector<std::pair<double, vec_oid>> &out_candidates) const noexcept;

    size_t live_doc_count () const noexcept;
    size_t posting_term_count () const noexcept;
    uint32_t max_dim () const noexcept { return max_dim_; }
    distance_metric metric () const noexcept { return metric_; }

  private:
    void upsert_doc_locked (const vec_oid &row_oid, const sparse_vector &sv);
    void remove_doc_locked (uint64_t oid_u64);

    uint32_t max_dim_ = 0;
    distance_metric metric_ = distance_metric::NEG_INNER_PRODUCT;
    mutable std::shared_mutex mu_;
    std::unordered_map<uint64_t, sparse_doc_entry> docs_;
    std::unordered_map<uint32_t, std::vector<sparse_posting>> postings_;
  };

} /* namespace cubvector */

#endif /* _SPARSE_INVERTED_INDEX_HPP_ */
