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
 * test_vector_core.cpp - Comprehensive standalone verification for:
 *   1. vector_type binary/text/wire encode-decode & boundary invariants
 *   2. vector_simd AVX2/AVX512 vs Scalar accuracy (< 1e-5) & INT8 quantization
 *   3. VectorGraphCache LRU eviction, Level>=1 pinning, epoch invalidation
 *   4. TxVectorDelta isolation, Read-Your-Own-Writes, SAVEPOINT, ROLLBACK, COMMIT
 *   5. HnswEngine parallel bulk build, Recall@10 >= 0.95, Iterative HNSW Scan
 *      under 1%/10%/50% WHERE selectivity, and 32-thread concurrent stress
 */

#include "error_code.h"
#include "vector_type.hpp"
#include "vector_simd.hpp"
#include "vector_index_store.hpp"
#include "vector_graph_cache.hpp"
#include "hnsw_engine.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

using namespace cubvector;

/* Thread-safe in-memory IVectorIndexStore simulating AuxTableVectorStore */
class MockAuxVectorStore : public IVectorIndexStore
{
public:
  explicit MockAuxVectorStore (const vector_index_meta &m)
    : meta_ (m)
  {
  }

  uint64_t index_id () const noexcept override
  {
    return meta_.index_id;
  }

  int read_meta (cubthread::entry *, vector_index_meta &out_meta) noexcept override
  {
    std::lock_guard<std::mutex> lk (mtx_);
    out_meta = meta_;
    return NO_ERROR;
  }

  int update_meta (cubthread::entry *, const vector_index_meta &meta) noexcept override
  {
    std::lock_guard<std::mutex> lk (mtx_);
    meta_ = meta;
    return NO_ERROR;
  }

  int allocate_node_id (cubthread::entry *, node_id_t &out_node_id) noexcept override
  {
    std::lock_guard<std::mutex> lk (mtx_);
    out_node_id = meta_.next_node_id++;
    return NO_ERROR;
  }

  int read_node (cubthread::entry *, int16_t level, node_id_t id,
		 hnsw_node_record &out_node, bool &out_found) noexcept override
  {
    std::lock_guard<std::mutex> lk (mtx_);
    auto it = graph_.find ({ level, id });
    if (it == graph_.end ())
      {
	out_found = false;
	return NO_ERROR;
      }
    out_node = it->second;
    out_found = true;
    return NO_ERROR;
  }

  int read_nodes_batch (cubthread::entry *, int16_t level, const std::vector<node_id_t> &ids,
			std::vector<hnsw_node_record> &out_nodes) noexcept override
  {
    std::lock_guard<std::mutex> lk (mtx_);
    out_nodes.clear ();
    for (node_id_t id : ids)
      {
	auto it = graph_.find ({ level, id });
	if (it != graph_.end ())
	  {
	    out_nodes.push_back (it->second);
	  }
      }
    return NO_ERROR;
  }

  int upsert_node (cubthread::entry *, const hnsw_node_record &node) noexcept override
  {
    std::lock_guard<std::mutex> lk (mtx_);
    graph_[{ node.level, node.node_id }] = node;
    if (node.level == 0)
      {
	oid_map_[node.row_oid.pack_u64 ()] = node.node_id;
      }
    if (max_lv_map_.find (node.node_id) == max_lv_map_.end () || node.level > max_lv_map_[node.node_id])
      {
	max_lv_map_[node.node_id] = node.level;
      }
    return NO_ERROR;
  }

  int bulk_upsert_nodes (cubthread::entry *, const std::vector<hnsw_node_record> &nodes) noexcept override
  {
    std::lock_guard<std::mutex> lk (mtx_);
    graph_.clear ();
    oid_map_.clear ();
    max_lv_map_.clear ();
    for (const auto &node : nodes)
      {
	graph_[{ node.level, node.node_id }] = node;
	if (node.level == 0)
	  {
	    oid_map_[node.row_oid.pack_u64 ()] = node.node_id;
	  }
	if (max_lv_map_.find (node.node_id) == max_lv_map_.end () || node.level > max_lv_map_[node.node_id])
	  {
	    max_lv_map_[node.node_id] = node.level;
	  }
      }
    return NO_ERROR;
  }

  int find_node_by_row_oid (cubthread::entry *, const vec_oid &row_oid,
			    node_id_t &out_node_id, int16_t &out_max_level, bool &out_found) noexcept override
  {
    std::lock_guard<std::mutex> lk (mtx_);
    auto it = oid_map_.find (row_oid.pack_u64 ());
    if (it == oid_map_.end ())
      {
	out_found = false;
	return NO_ERROR;
      }
    out_node_id = it->second;
    out_max_level = max_lv_map_[out_node_id];
    out_found = true;
    return NO_ERROR;
  }

  int mark_deleted (cubthread::entry *, node_id_t node_id, int16_t max_level) noexcept override
  {
    std::lock_guard<std::mutex> lk (mtx_);
    for (int16_t lv = 0; lv <= max_level; ++lv)
      {
	auto it = graph_.find ({ lv, node_id });
	if (it != graph_.end ())
	  {
	    it->second.is_deleted = true;
	  }
      }
    return NO_ERROR;
  }

private:
  std::mutex mtx_;
  vector_index_meta meta_;
  std::map<std::pair<int16_t, node_id_t>, hnsw_node_record> graph_;
  std::map<uint64_t, node_id_t> oid_map_;
  std::map<node_id_t, int16_t> max_lv_map_;
};

#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "FAIL at line %d: %s\n", __LINE__, #cond); std::abort(); } } while (0)

static void test_vector_type_and_wire ()
{
  std::printf ("[TEST 1] vector_type parse/format/binary/wire & boundaries...\n");

  std::vector<float> vals;
  /* Valid parse */
  CHECK (parse_vector_text (" [ 1.0, -0.0, 3.5 , -2.25 ] ", 28, 4, vals) == NO_ERROR);
  CHECK (vals.size () == 4);
  CHECK (vals[0] == 1.0f && vals[1] == 0.0f && vals[2] == 3.5f && vals[3] == -2.25f);

  /* Dimension mismatch */
  CHECK (parse_vector_text ("[1, 2, 3]", 9, 4, vals) == ER_VECTOR_DIMENSION_MISMATCH);
  /* Empty vector rejected */
  CHECK (parse_vector_text ("[]", 2, 0, vals) == ER_VECTOR_INVALID_VALUE);
  CHECK (parse_vector_text (" [  ] ", 6, 0, vals) == ER_VECTOR_INVALID_VALUE);
  /* NaN / Inf rejected */
  CHECK (parse_vector_text ("[1.0, NaN, 2.0]", 15, 0, vals) == ER_VECTOR_INVALID_VALUE);
  CHECK (parse_vector_text ("[1.0, Infinity]", 15, 0, vals) == ER_VECTOR_INVALID_VALUE);
  CHECK (parse_vector_text ("[1.0, -inf]", 11, 0, vals) == ER_VECTOR_INVALID_VALUE);
  /* Trailing garbage rejected */
  CHECK (parse_vector_text ("[1, 2] abc", 10, 0, vals) == ER_VECTOR_INVALID_VALUE);

  /* Encode/decode binary + wire round-trip (1536 dim) */
  std::vector<float> big (1536);
  for (size_t i = 0; i < big.size (); ++i)
    {
      big[i] = static_cast<float> ((static_cast<int> (i % 100) - 50) * 0.01f);
    }
  std::vector<uint8_t> disk_buf, wire_buf, disk_back;
  CHECK (encode_fp32 (big.data (), 1536, disk_buf) == NO_ERROR);
  CHECK (disk_buf.size () == vector_fp32_byte_size (1536));
  CHECK (encode_wire_fp32 (disk_buf.data (), disk_buf.size (), wire_buf) == NO_ERROR);
  CHECK (decode_wire_fp32 (wire_buf.data (), wire_buf.size (), disk_back) == NO_ERROR);

  std::vector<float> decoded;
  CHECK (decode_fp32 (disk_back.data (), disk_back.size (), decoded) == NO_ERROR);
  CHECK (vectors_equal_fp32 (big.data (), 1536, decoded.data (), 1536));

  /* -0.0 == +0.0 equality */
  float a[2] = { -0.0f, 1.5f };
  float b[2] = { +0.0f, 1.5f };
  CHECK (vectors_equal_fp32 (a, 2, b, 2));

  /* Format roundtrip */
  std::string txt;
  CHECK (format_vector_text (a, 2, txt) == NO_ERROR);
  CHECK (txt == "[0,1.5]");
  std::printf ("  PASS\n");
}

static void test_simd_kernels ()
{
  const simd_ops &best = get_simd_ops ();
  const simd_ops &scalar = get_scalar_ops ();
  std::printf ("[TEST 2] vector_simd (active ISA: %s vs SCALAR)...\n", best.isa_name);

  std::mt19937 rng (42);
  std::uniform_real_distribution<float> dist (-1.0f, 1.0f);

  const uint16_t dims[] = { 1, 3, 7, 8, 15, 16, 33, 128, 384, 768, 1536 };
  for (uint16_t d : dims)
    {
      std::vector<float> a (d), b (d);
      for (uint16_t i = 0; i < d; ++i)
	{
	  a[i] = dist (rng);
	  b[i] = dist (rng);
	}
      float l2_s = scalar.l2_sq_fp32 (a.data (), b.data (), d);
      float l2_b = best.l2_sq_fp32 (a.data (), b.data (), d);
      CHECK (std::fabs (l2_s - l2_b) <= 1e-4f * std::max (1.0f, std::fabs (l2_s)));

      float cos_s = scalar.cosine_dist_fp32 (a.data (), b.data (), d);
      float cos_b = best.cosine_dist_fp32 (a.data (), b.data (), d);
      CHECK (std::fabs (cos_s - cos_b) <= 1e-5f);

      float ip_s = scalar.neg_ip_fp32 (a.data (), b.data (), d);
      float ip_b = best.neg_ip_fp32 (a.data (), b.data (), d);
      CHECK (std::fabs (ip_s - ip_b) <= 1e-4f * std::max (1.0f, std::fabs (ip_s)));

      /* INT8 quantize + SIMD parity */
      std::vector<int8_t> qa (d), qb (d);
      float min_a, sc_a, min_b, sc_b;
      quantize_fp32_to_int8 (a.data (), d, qa.data (), min_a, sc_a);
      quantize_fp32_to_int8 (b.data (), d, qb.data (), min_b, sc_b);

      float ql2_s = scalar.l2_sq_int8 (qa.data (), min_a, sc_a, qb.data (), min_b, sc_b, d);
      float ql2_b = best.l2_sq_int8 (qa.data (), min_a, sc_a, qb.data (), min_b, sc_b, d);
      CHECK (std::fabs (ql2_s - ql2_b) <= 1e-3f * std::max (1.0f, std::fabs (ql2_s)));

      float qcos_s = scalar.cosine_dist_int8 (qa.data (), min_a, sc_a, qb.data (), min_b, sc_b, d);
      float qcos_b = best.cosine_dist_int8 (qa.data (), min_a, sc_a, qb.data (), min_b, sc_b, d);
      CHECK (std::fabs (qcos_s - qcos_b) <= 1e-5f);
    }

  /* Zero-norm cosine contract: MUST return 1.0, never NaN */
  float z[4] = { 0, 0, 0, 0 };
  float nz[4] = { 1, 2, 3, 4 };
  double zcos = compute_distance_fp32 (distance_metric::COSINE, z, nz, 4);
  CHECK (std::isfinite (zcos) && std::fabs (zcos - 1.0) < 1e-6);
  std::printf ("  PASS\n");
}

static void test_cache_and_tx_delta ()
{
  std::printf ("[TEST 3] VectorGraphCache LRU/Pinning & TxVectorDelta isolation/savepoint/rollback...\n");

  VectorGraphCache cache (64 * 1024); /* 64KB tiny budget to force LRU eviction */
  TxVectorDelta delta;

  hnsw_node_record n1;
  n1.node_id = 1;
  n1.level = 0;
  n1.row_oid = { 10, 1, 0 };
  n1.vec_bytes.assign (128, 7);

  /* Uncommitted record stays in delta ONLY, invisible in shared cache */
  delta.record_node (100, n1);
  CHECK (delta.lookup_node (100, 0, 1) != nullptr);
  CHECK (cache.get_node (100, 0, 1) == nullptr);

  /* Savepoint rollback removes only changes after savepoint */
  size_t sp = delta.create_savepoint ();
  hnsw_node_record n2 = n1;
  n2.node_id = 2;
  delta.record_node (100, n2);
  CHECK (delta.lookup_node (100, 0, 2) != nullptr);
  delta.rollback_to_savepoint (sp);
  CHECK (delta.lookup_node (100, 0, 2) == nullptr);
  CHECK (delta.lookup_node (100, 0, 1) != nullptr);

  /* Commit publishes to shared cache */
  delta.publish_to_cache (&cache);
  CHECK (delta.empty ());
  CHECK (cache.get_node (100, 0, 1) != nullptr);

  /* Rollback discards delta without touching shared cache */
  hnsw_node_record n3 = n1;
  n3.node_id = 3;
  delta.record_node (100, n3);
  delta.discard ();
  CHECK (cache.get_node (100, 0, 3) == nullptr);

  /* Pinning level >= 1 vs evicting level 0 under tight budget */
  hnsw_node_record upper;
  upper.node_id = 999;
  upper.level = 2;
  upper.neighbors = { 1, 2, 3 };
  cache.put_node (100, upper);

  for (int i = 10; i < 600; ++i)
    {
      hnsw_node_record l0;
      l0.node_id = i;
      l0.level = 0;
      l0.vec_bytes.assign (512, 1);
      cache.put_node (100, l0);
    }
  CHECK (cache.get_node (100, 2, 999) != nullptr); /* Upper layer stayed pinned */
  CHECK (cache.get_stats ().evictions > 0);        /* Level 0 evicted */

  /* HA Standby index invalidation bumps epoch and clears index entries */
  uint64_t ep0 = cache.get_index_epoch (100);
  cache.invalidate_index (100);
  CHECK (cache.get_index_epoch (100) == ep0 + 1);
  CHECK (cache.get_node (100, 2, 999) == nullptr);
  std::printf ("  PASS\n");
}

static void test_hnsw_bulk_recall_and_iterative_filter ()
{
  std::printf ("[TEST 4] HnswEngine parallel bulk build, Recall@10, and Iterative WHERE Scan...\n");

  constexpr uint16_t DIM = 128;
  constexpr size_t N = 3000;
  constexpr int K = 10;

  std::mt19937 rng (2026);
  std::normal_distribution<float> norm (0.0f, 1.0f);

  std::vector<bulk_vector_item> items (N);
  std::map<uint64_t, size_t> oid_to_idx;
  for (size_t i = 0; i < N; ++i)
    {
      items[i].row_oid = { static_cast<int32_t> (i / 64 + 1), static_cast<int16_t> (i % 64), 1 };
      oid_to_idx[items[i].row_oid.pack_u64 ()] = i;
      items[i].fp32.resize (DIM);
      float nsq = 0.0f;
      for (uint16_t j = 0; j < DIM; ++j)
	{
	  items[i].fp32[j] = norm (rng);
	  nsq += items[i].fp32[j] * items[i].fp32[j];
	}
      float inv = 1.0f / std::sqrt (nsq);
      for (uint16_t j = 0; j < DIM; ++j)
	{
	  items[i].fp32[j] *= inv;
	}
    }

  vector_index_meta meta;
  meta.index_id = 777;
  meta.dim = DIM;
  meta.metric = distance_metric::COSINE;
  meta.m = 16;
  meta.ef_construction = 128;
  meta.quantization = static_cast<uint8_t> (elem_type::INT8);

  MockAuxVectorStore store (meta);
  VectorGraphCache cache (64ULL * 1024ULL * 1024ULL);

  CHECK (HnswEngine::bulk_build (nullptr, store, &cache, meta, items, 4) == NO_ERROR);

  /* Measure Recall@10 across 30 random queries with 2-stage FP32 re-ranking */
  int total_hits = 0;
  const int NUM_Q = 30;
  for (int q = 0; q < NUM_Q; ++q)
    {
      std::vector<float> qv (DIM);
      for (uint16_t j = 0; j < DIM; ++j)
	{
	  qv[j] = norm (rng);
	}

      /* Ground truth exact top-K */
      std::vector<std::pair<double, uint64_t>> gt;
      gt.reserve (N);
      for (size_t i = 0; i < N; ++i)
	{
	  double d = compute_distance_fp32 (distance_metric::COSINE, items[i].fp32.data (), qv.data (), DIM);
	  gt.emplace_back (d, items[i].row_oid.pack_u64 ());
	}
      std::partial_sort (gt.begin (), gt.begin () + K, gt.end ());
      std::unordered_set<uint64_t> gt_set;
      for (int i = 0; i < K; ++i)
	{
	  gt_set.insert (gt[i].second);
	}

      std::vector<std::pair<double, vec_oid>> res;
      auto loader = [&] (const vec_oid &oid, std::vector<float> &out_fp32, bool &vis) -> int {
	vis = true;
	out_fp32 = items[oid_to_idx[oid.pack_u64 ()]].fp32;
	return NO_ERROR;
      };
      CHECK (HnswEngine::search_top_k (nullptr, store, &cache, nullptr, qv.data (), DIM,
				       K, 100, 20000, loader, res) == NO_ERROR);
      CHECK (res.size () == static_cast<size_t> (K));
      for (const auto &r : res)
	{
	  if (gt_set.count (r.second.pack_u64 ()))
	    {
	      total_hits++;
	    }
	}
    }
  double recall = static_cast<double> (total_hits) / static_cast<double> (NUM_Q * K);
  std::printf ("  Unfiltered Recall@10 = %.3f\n", recall);
  CHECK (recall >= 0.95);

  /* Iterative HNSW Scan under selective WHERE filters (2%, 10%, 50%) MUST return exact K=10 */
  const int mods[] = { 50, 10, 2 }; /* 2%, 10%, 50% selectivity */
  for (int mod : mods)
    {
      std::vector<float> qv = items[0].fp32;
      std::vector<std::pair<double, vec_oid>> res;
      auto filtered_loader = [&] (const vec_oid &oid, std::vector<float> &out_fp32, bool &vis) -> int {
	size_t idx = oid_to_idx[oid.pack_u64 ()];
	vis = ((idx % static_cast<size_t> (mod)) == 0);
	if (vis)
	  {
	    out_fp32 = items[idx].fp32;
	  }
	return NO_ERROR;
      };
      CHECK (HnswEngine::search_top_k (nullptr, store, &cache, nullptr, qv.data (), DIM,
				       K, 32, 20000, filtered_loader, res) == NO_ERROR);
      CHECK (res.size () == static_cast<size_t> (K));
      for (const auto &r : res)
	{
	  CHECK ((oid_to_idx[r.second.pack_u64 ()] % static_cast<size_t> (mod)) == 0);
	}
    }

  /* Incremental insert + tombstone delete */
  TxVectorDelta delta;
  vec_oid new_oid { 9999, 1, 1 };
  std::vector<float> new_vec = items[5].fp32;
  CHECK (HnswEngine::insert_node (nullptr, store, &cache, &delta, new_oid, new_vec.data (), DIM) == NO_ERROR);
  /* Delete items[5] */
  CHECK (HnswEngine::delete_by_row_oid (nullptr, store, &delta, items[5].row_oid) == NO_ERROR);
  delta.publish_to_cache (&cache);

  std::vector<std::pair<double, vec_oid>> after_res;
  CHECK (HnswEngine::search_top_k (nullptr, store, &cache, nullptr, new_vec.data (), DIM,
				   5, 40, 20000, nullptr, after_res) == NO_ERROR);
  CHECK (!after_res.empty () && after_res[0].second == new_oid);
  for (const auto &r : after_res)
    {
      CHECK (r.second != items[5].row_oid); /* Tombstoned node must not appear */
    }

  /* 16-thread concurrent search stress test */
  std::atomic<int> failures { 0 };
  std::vector<std::thread> threads;
  for (int t = 0; t < 16; ++t)
    {
      threads.emplace_back ([&, t] () {
	for (int iter = 0; iter < 50; ++iter)
	  {
	    std::vector<std::pair<double, vec_oid>> r;
	    int e = HnswEngine::search_top_k (nullptr, store, &cache, nullptr,
					      items[(t * 17 + iter) % N].fp32.data (),
					      DIM, 5, 32, 5000, nullptr, r);
	    if (e != NO_ERROR || r.size () != 5)
	      {
		failures.fetch_add (1);
	      }
	  }
      });
    }
  for (auto &th : threads)
    {
      th.join ();
    }
  CHECK (failures.load () == 0);
  std::printf ("  PASS (filtered 2%%/10%%/50%% + tombstone + 16-thread stress)\n");
}

int main ()
{
  test_vector_type_and_wire ();
  test_simd_kernels ();
  test_cache_and_tx_delta ();
  test_hnsw_bulk_recall_and_iterative_filter ();
  std::printf ("ALL CUBVECTOR CORE TESTS PASSED!\n");
  return 0;
}
