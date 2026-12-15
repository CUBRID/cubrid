/*
 * Phase 4 WP-11 Unit & 5-Way Quantization Benchmark:
 *  - F16C hardware FP16 conversion & distance kernel accuracy + speedup verification
 *  - BQ1 (1-bit Binary Quantization, ~32x compression) + 2-stage FP32 exact reranking recall
 *  - L1 (Manhattan), HAMMING, JACCARD distance kernel accuracy (Scalar vs AVX2/F16C)
 */

#include "error_code.h"
#include "vector_type.hpp"
#include "vector_simd.hpp"
#include "vector_pq.hpp"
#include "hnsw_engine.hpp"
#include "vector_graph_cache.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace cubvector;

class MemStore : public IVectorIndexStore
{
public:
  explicit MemStore (uint64_t id) : id_ (id) {}
  uint64_t index_id () const noexcept override { return id_; }
  int read_meta (cubthread::entry *, vector_index_meta &out) noexcept override
  {
    out = meta_;
    return NO_ERROR;
  }
  int update_meta (cubthread::entry *, const vector_index_meta &m) noexcept override
  {
    meta_ = m;
    return NO_ERROR;
  }
  int read_node (cubthread::entry *, int16_t level, node_id_t id,
		 hnsw_node_record &out, bool &found) noexcept override
  {
    auto it = nodes_.find ((static_cast<int64_t> (level) << 48) | id);
    if (it == nodes_.end ())
      {
	found = false;
	return NO_ERROR;
      }
    out = it->second;
    found = true;
    return NO_ERROR;
  }
  int allocate_node_id (cubthread::entry *, node_id_t &out_id) noexcept override
  {
    out_id = meta_.next_node_id++;
    return NO_ERROR;
  }
  int read_nodes_batch (cubthread::entry *t, int16_t level, const std::vector<node_id_t> &ids,
			std::vector<hnsw_node_record> &out) noexcept override
  {
    out.clear ();
    for (node_id_t id : ids)
      {
	hnsw_node_record rec;
	bool found = false;
	read_node (t, level, id, rec, found);
	if (found) out.push_back (std::move (rec));
      }
    return NO_ERROR;
  }
  int upsert_node (cubthread::entry *, const hnsw_node_record &rec) noexcept override
  {
    nodes_[(static_cast<int64_t> (rec.level) << 48) | rec.node_id] = rec;
    if (rec.level == 0)
      {
	oid_to_node_[rec.row_oid.pack_u64 ()] = std::make_pair (rec.node_id, rec.level);
      }
    return NO_ERROR;
  }
  int bulk_upsert_nodes (cubthread::entry *t, const std::vector<hnsw_node_record> &recs) noexcept override
  {
    for (const auto &r : recs)
      {
	upsert_node (t, r);
      }
    return NO_ERROR;
  }
  int find_node_by_row_oid (cubthread::entry *, const vec_oid &row_oid,
			    node_id_t &out_node_id, int16_t &out_max_lv, bool &found) noexcept override
  {
    auto it = oid_to_node_.find (row_oid.pack_u64 ());
    if (it == oid_to_node_.end ())
      {
	found = false;
	return NO_ERROR;
      }
    out_node_id = it->second.first;
    out_max_lv = it->second.second;
    found = true;
    return NO_ERROR;
  }
  int mark_deleted (cubthread::entry *, node_id_t id, int16_t) noexcept override
  {
    auto it = nodes_.find (id);
    if (it != nodes_.end ())
      {
	it->second.is_deleted = true;
      }
    return NO_ERROR;
  }
  int scan_node_health (cubthread::entry *, int64_t &live, int64_t &tomb, int64_t &upper) noexcept override
  {
    live = tomb = upper = 0;
    for (const auto &kv : nodes_)
      {
	if (kv.second.level == 0)
	  {
	    if (kv.second.is_deleted) ++tomb;
	    else ++live;
	  }
	else ++upper;
      }
    return NO_ERROR;
  }

private:
  uint64_t id_;
  vector_index_meta meta_;
  std::unordered_map<int64_t, hnsw_node_record> nodes_;
  std::unordered_map<uint64_t, std::pair<node_id_t, int16_t>> oid_to_node_;
};

static void test_f16c_and_extended_metrics ()
{
  const simd_ops &ops = get_simd_ops ();
  const simd_ops &sc = get_scalar_ops ();
  std::printf ("=== [1/3] ISA & Extended Metrics Check (ISA=%s, f16c=%s) ===\n",
	       ops.isa_name, has_f16c_runtime () ? "true" : "false");

  std::mt19937 rng (20261210);
  std::normal_distribution<float> nd (0.0f, 1.0f);
  constexpr uint16_t DIM = 1536;
  std::vector<float> a (DIM), b (DIM);
  for (uint16_t i = 0; i < DIM; ++i)
    {
      a[i] = nd (rng);
      b[i] = nd (rng);
    }

  float l1_simd = ops.l1_fp32 (a.data (), b.data (), DIM);
  float l1_ref = sc.l1_fp32 (a.data (), b.data (), DIM);
  assert (std::fabs (l1_simd - l1_ref) < 1e-2f);

  float x[4] = { 1.0f, -1.0f, 0.5f, 0.0f };
  float y[4] = { 1.0f,  2.0f, 0.0f, -3.0f };
  double h_xy = compute_distance_fp32 (distance_metric::HAMMING, x, y, 4);
  double j_xy = compute_distance_fp32 (distance_metric::JACCARD, x, y, 4);
  assert (std::fabs (h_xy - 2.0) < 1e-9);
  assert (std::fabs (j_xy - (2.0 / 3.0)) < 1e-9);

  std::vector<uint8_t> bq_a (bq1_payload_byte_size (DIM)), bq_b (bq1_payload_byte_size (DIM));
  quantize_fp32_to_bq1 (a.data (), DIM, bq_a.data ());
  quantize_fp32_to_bq1 (b.data (), DIM, bq_b.data ());
  assert (bq_a.size () == 196);
  double h_ref = compute_distance_fp32 (distance_metric::HAMMING, a.data (), b.data (), DIM);
  double h_bq1 = compute_distance_bq1 (distance_metric::HAMMING, bq_a.data (), bq_b.data (), DIM);
  double j_ref = compute_distance_fp32 (distance_metric::JACCARD, a.data (), b.data (), DIM);
  double j_bq1 = compute_distance_bq1 (distance_metric::JACCARD, bq_a.data (), bq_b.data (), DIM);
  assert (std::fabs (h_ref - h_bq1) < 1e-6);
  assert (std::fabs (j_ref - j_bq1) < 1e-6);

  std::vector<float> extreme (16, 1e10f);
  extreme[1] = -1e10f;
  std::vector<uint16_t> h16 (16);
  std::vector<float> back (16);
  quantize_fp32_to_fp16 (extreme.data (), 16, h16.data ());
  dequantize_fp16_to_fp32 (h16.data (), 16, back.data ());
  for (int i = 0; i < 16; ++i)
    {
      assert (std::isfinite (back[i]));
      assert (std::fabs (std::fabs (back[i]) - 65504.0f) < 1.0f);
    }

  std::vector<uint16_t> ha (DIM), hb (DIM);
  quantize_fp32_to_fp16 (a.data (), DIM, ha.data ());
  quantize_fp32_to_fp16 (b.data (), DIM, hb.data ());
  for (distance_metric m : { distance_metric::L2, distance_metric::COSINE,
			     distance_metric::NEG_INNER_PRODUCT, distance_metric::L1 })
    {
      double ref = compute_distance_fp32 (m, a.data (), b.data (), DIM);
      float d_ff = compute_distance_fp16 (m, ha.data (), hb.data (), DIM);
      float d_f3 = compute_distance_fp16_fp32 (m, ha.data (), b.data (), DIM);
      double rel = std::fabs (ref - d_ff) / (std::fabs (ref) + 1.0);
      double rel2 = std::fabs (ref - d_f3) / (std::fabs (ref) + 1.0);
      assert (rel < 1e-3 && rel2 < 1e-3);
    }
  std::printf ("  OK: L1(diff=%.5f), Hamming(%.0f), Jaccard(%.4f), BQ1(1536D=%zuB), F16C finite clamp & distances verified.\n",
	       std::fabs (l1_simd - l1_ref), h_bq1, j_bq1, bq_a.size ());
}

static void bench_quant_mode (const char *name, elem_type q, const std::vector<bulk_vector_item> &items,
			      const std::vector<std::vector<float>> &queries,
			      const std::vector<std::unordered_set<uint64_t>> &gt,
			      uint16_t dim)
{
  MemStore store (1000 + static_cast<uint64_t> (q));
  VectorGraphCache cache (64ULL * 1024ULL * 1024ULL);
  vector_index_meta meta;
  meta.index_id = store.index_id ();
  meta.dim = dim;
  meta.metric = distance_metric::COSINE;
  meta.m = 16;
  meta.ef_construction = 64;
  meta.quantization = static_cast<uint8_t> (q);

  auto t0 = std::chrono::steady_clock::now ();
  int err = HnswEngine::bulk_build (nullptr, store, &cache, meta, items, 4);
  assert (err == NO_ERROR);
  auto t1 = std::chrono::steady_clock::now ();
  double build_s = std::chrono::duration<double> (t1 - t0).count ();

  std::unordered_map<uint64_t, const float *> fp32_map;
  fp32_map.reserve (items.size ());
  for (const auto &it : items)
    {
      fp32_map[it.row_oid.pack_u64 ()] = it.fp32.data ();
    }
  fp32_loader_fn loader = [&] (const vec_oid &oid, std::vector<float> &out, bool &passed) -> int
    {
      auto it = fp32_map.find (oid.pack_u64 ());
      if (it == fp32_map.end ())
	{
	  passed = false;
	  return NO_ERROR;
	}
      out.assign (it->second, it->second + dim);
      passed = true;
      return NO_ERROR;
    };

  std::vector<double> lat_ms;
  double recall_sum = 0.0;
  for (size_t qi = 0; qi < queries.size (); ++qi)
    {
      std::vector<std::pair<double, vec_oid>> res;
      auto s0 = std::chrono::steady_clock::now ();
      err = HnswEngine::search_top_k (nullptr, store, &cache, nullptr,
				      queries[qi].data (), dim, 10, 64, 20000, loader, res);
      auto s1 = std::chrono::steady_clock::now ();
      assert (err == NO_ERROR && res.size () == 10);
      lat_ms.push_back (std::chrono::duration<double, std::milli> (s1 - s0).count ());
      int hits = 0;
      for (const auto &r : res)
	{
	  if (gt[qi].count (r.second.pack_u64 ())) ++hits;
	}
      recall_sum += hits / 10.0;
    }
  std::sort (lat_ms.begin (), lat_ms.end ());
  double avg_recall = recall_sum / static_cast<double> (queries.size ());
  double p50 = lat_ms[lat_ms.size () / 2];
  double p95 = lat_ms[(lat_ms.size () * 95) / 100];
  double total_s = 0.0;
  for (double ms : lat_ms) total_s += ms / 1000.0;
  double qps = static_cast<double> (queries.size ()) / total_s;

  size_t vec_bytes_per = (q == elem_type::FP32) ? (dim * 4u)
			 : (q == elem_type::FP16) ? (dim * 2u)
			 : (q == elem_type::INT8) ? (dim + 8u)
			 : (q == elem_type::BQ1) ? bq1_payload_byte_size (dim)
			 : 32u;
  double mb = static_cast<double> (items.size () * vec_bytes_per) / (1024.0 * 1024.0);
  std::printf ("  %-6s | VecMem: %5.2f MB | Build: %5.2fs | Recall@10: %.4f | P50: %.3f ms | P95: %.3f ms | 1T QPS: %7.1f\n",
	       name, mb, build_s, avg_recall, p50, p95, qps);

  if (q == elem_type::BQ1)
    {
      assert (avg_recall >= 0.90);
    }
  else if (q == elem_type::PQ8)
    {
      assert (avg_recall >= 0.95);
    }
  else
    {
      assert (avg_recall >= 0.98);
    }
}

static void test_5way_benchmark ()
{
  std::printf ("=== [2/3] 5-Way HNSW Quantization Benchmark (10,000 x 128D, COSINE, M=16, ef=64) ===\n");
  constexpr uint16_t DIM = 128;
  constexpr size_t N = 10000;
  constexpr size_t Q = 50;

  std::mt19937 rng (42);
  std::normal_distribution<float> nd (0.0f, 1.0f);
  std::vector<std::vector<float>> centers (32, std::vector<float> (DIM));
  for (auto &c : centers)
    {
      double n2 = 0.0;
      for (float &x : c) { x = nd (rng); n2 += x * x; }
      float inv = static_cast<float> (1.0 / std::sqrt (n2));
      for (float &x : c) x *= inv;
    }

  std::vector<bulk_vector_item> items (N);
  for (size_t i = 0; i < N; ++i)
    {
      items[i].row_oid = { static_cast<int32_t> (i / 64 + 1), static_cast<int16_t> (i % 64), 0 };
      items[i].fp32.resize (DIM);
      const auto &c = centers[i % centers.size ()];
      double n2 = 0.0;
      for (uint16_t j = 0; j < DIM; ++j)
	{
	  items[i].fp32[j] = c[j] + 0.12f * nd (rng);
	  n2 += items[i].fp32[j] * items[i].fp32[j];
	}
      float inv = static_cast<float> (1.0 / std::sqrt (n2));
      for (float &x : items[i].fp32) x *= inv;
    }

  std::vector<std::vector<float>> queries (Q, std::vector<float> (DIM));
  std::vector<std::unordered_set<uint64_t>> gt (Q);
  for (size_t qi = 0; qi < Q; ++qi)
    {
      const auto &c = centers[qi % centers.size ()];
      double n2 = 0.0;
      for (uint16_t j = 0; j < DIM; ++j)
	{
	  queries[qi][j] = c[j] + 0.12f * nd (rng);
	  n2 += queries[qi][j] * queries[qi][j];
	}
      float inv = static_cast<float> (1.0 / std::sqrt (n2));
      for (float &x : queries[qi]) x *= inv;

      std::vector<std::pair<double, uint64_t>> all;
      all.reserve (N);
      for (const auto &it : items)
	{
	  double d = compute_distance_fp32 (distance_metric::COSINE, queries[qi].data (), it.fp32.data (), DIM);
	  all.emplace_back (d, it.row_oid.pack_u64 ());
	}
      std::partial_sort (all.begin (), all.begin () + 10, all.end ());
      for (int k = 0; k < 10; ++k) gt[qi].insert (all[k].second);
    }

  bench_quant_mode ("FP32", elem_type::FP32, items, queries, gt, DIM);
  bench_quant_mode ("FP16", elem_type::FP16, items, queries, gt, DIM);
  bench_quant_mode ("INT8", elem_type::INT8, items, queries, gt, DIM);
  bench_quant_mode ("PQ8",  elem_type::PQ8,  items, queries, gt, DIM);
  bench_quant_mode ("BQ1",  elem_type::BQ1,  items, queries, gt, DIM);
}

static void test_bq1_1536d_recall ()
{
  std::printf ("=== [3/3] BQ1 High-Dim (2,000 x 1536D, 31.3x compression) Recall@10 Check ===\n");
  constexpr uint16_t DIM = 1536;
  constexpr size_t N = 2000;
  constexpr size_t Q = 25;

  std::mt19937 rng (777);
  std::normal_distribution<float> nd (0.0f, 1.0f);
  std::vector<std::vector<float>> centers (16, std::vector<float> (DIM));
  for (auto &c : centers)
    {
      double n2 = 0.0;
      for (float &x : c) { x = nd (rng); n2 += x * x; }
      float inv = static_cast<float> (1.0 / std::sqrt (n2));
      for (float &x : c) x *= inv;
    }

  std::vector<bulk_vector_item> items (N);
  for (size_t i = 0; i < N; ++i)
    {
      items[i].row_oid = { static_cast<int32_t> (i / 64 + 1), static_cast<int16_t> (i % 64), 0 };
      items[i].fp32.resize (DIM);
      const auto &c = centers[i % centers.size ()];
      double n2 = 0.0;
      for (uint16_t j = 0; j < DIM; ++j)
	{
	  items[i].fp32[j] = c[j] + 0.15f * nd (rng);
	  n2 += items[i].fp32[j] * items[i].fp32[j];
	}
      float inv = static_cast<float> (1.0 / std::sqrt (n2));
      for (float &x : items[i].fp32) x *= inv;
    }

  std::vector<std::vector<float>> queries (Q, std::vector<float> (DIM));
  std::vector<std::unordered_set<uint64_t>> gt (Q);
  for (size_t qi = 0; qi < Q; ++qi)
    {
      const auto &c = centers[qi % centers.size ()];
      double n2 = 0.0;
      for (uint16_t j = 0; j < DIM; ++j)
	{
	  queries[qi][j] = c[j] + 0.15f * nd (rng);
	  n2 += queries[qi][j] * queries[qi][j];
	}
      float inv = static_cast<float> (1.0 / std::sqrt (n2));
      for (float &x : queries[qi]) x *= inv;

      std::vector<std::pair<double, uint64_t>> all;
      for (const auto &it : items)
	{
	  double d = compute_distance_fp32 (distance_metric::COSINE, queries[qi].data (), it.fp32.data (), DIM);
	  all.emplace_back (d, it.row_oid.pack_u64 ());
	}
      std::partial_sort (all.begin (), all.begin () + 10, all.end ());
      for (int k = 0; k < 10; ++k) gt[qi].insert (all[k].second);
    }

  bench_quant_mode ("BQ1", elem_type::BQ1, items, queries, gt, DIM);
}

int main ()
{
  test_f16c_and_extended_metrics ();
  test_5way_benchmark ();
  test_bq1_1536d_recall ();
  std::printf ("=== ALL PHASE 4 WP-11 C++ TESTS PASSED ===\n");
  return 0;
}
