/*
 * Phase 3 Unit Test & 3-Way Quantization Benchmark (FP32 vs FP16 vs INT8)
 */
#include "hnsw_engine.hpp"
#include "vector_graph_cache.hpp"
#include "vector_index_store.hpp"
#include "vector_simd.hpp"
#include "vector_type.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <random>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace cubvector;

class MemStore final : public IVectorIndexStore
{
public:
  explicit MemStore (uint64_t idx_id) : idx_id_ (idx_id) {}

  uint64_t index_id () const noexcept override { return idx_id_; }

  int read_meta (cubthread::entry *, vector_index_meta &out_meta) noexcept override
  {
    std::lock_guard<std::mutex> lk (mu_);
    out_meta = meta_;
    return 0;
  }

  int update_meta (cubthread::entry *, const vector_index_meta &meta) noexcept override
  {
    std::lock_guard<std::mutex> lk (mu_);
    meta_ = meta;
    return 0;
  }

  int allocate_node_id (cubthread::entry *, node_id_t &out_node_id) noexcept override
  {
    std::lock_guard<std::mutex> lk (mu_);
    out_node_id = meta_.next_node_id++;
    return 0;
  }

  int read_node (cubthread::entry *, int16_t level, node_id_t id,
		 hnsw_node_record &out_node, bool &out_found) noexcept override
  {
    std::lock_guard<std::mutex> lk (mu_);
    auto it = nodes_.find (pack_key (level, id));
    if (it == nodes_.end ())
      {
	out_found = false;
	return 0;
      }
    out_node = it->second;
    out_found = true;
    return 0;
  }

  int read_nodes_batch (cubthread::entry *t, int16_t level, const std::vector<node_id_t> &ids,
			std::vector<hnsw_node_record> &out_nodes) noexcept override
  {
    out_nodes.clear ();
    for (node_id_t id : ids)
      {
	hnsw_node_record rec;
	bool found = false;
	read_node (t, level, id, rec, found);
	if (found)
	  {
	    out_nodes.push_back (std::move (rec));
	  }
      }
    return 0;
  }

  int upsert_node (cubthread::entry *, const hnsw_node_record &node) noexcept override
  {
    std::lock_guard<std::mutex> lk (mu_);
    nodes_[pack_key (node.level, node.node_id)] = node;
    if (node.level == 0)
      {
	oid_to_id_[node.row_oid.pack_u64 ()] = node.node_id;
      }
    return 0;
  }

  int bulk_upsert_nodes (cubthread::entry *t, const std::vector<hnsw_node_record> &nodes) noexcept override
  {
    for (const auto &n : nodes)
      {
	upsert_node (t, n);
      }
    return 0;
  }

  int find_node_by_row_oid (cubthread::entry *, const vec_oid &row_oid,
			    node_id_t &out_node_id, int16_t &out_max_level, bool &out_found) noexcept override
  {
    std::lock_guard<std::mutex> lk (mu_);
    auto it = oid_to_id_.find (row_oid.pack_u64 ());
    if (it == oid_to_id_.end ())
      {
	out_found = false;
	return 0;
      }
    out_node_id = it->second;
    out_max_level = 0;
    out_found = true;
    return 0;
  }

  int mark_deleted (cubthread::entry *, node_id_t node_id, int16_t) noexcept override
  {
    std::lock_guard<std::mutex> lk (mu_);
    auto it = nodes_.find (pack_key (0, node_id));
    if (it != nodes_.end ())
      {
	it->second.is_deleted = true;
      }
    return 0;
  }

  size_t total_vec_bytes () const
  {
    size_t sum = 0;
    for (const auto &kv : nodes_)
      {
	sum += kv.second.vec_bytes.size ();
      }
    return sum;
  }

private:
  static uint64_t pack_key (int16_t level, node_id_t id)
  {
    return (static_cast<uint64_t> (static_cast<uint16_t> (level)) << 48)
	   | (static_cast<uint64_t> (id) & 0x0000FFFFFFFFFFFFULL);
  }

  uint64_t idx_id_;
  std::mutex mu_;
  vector_index_meta meta_;
  std::unordered_map<uint64_t, hnsw_node_record> nodes_;
  std::unordered_map<uint64_t, node_id_t> oid_to_id_;
};

static void test_fp16_conversion_and_kernels ()
{
  std::printf ("=== [1/2] IEEE-754 FP16 Conversion & SIMD Distance Kernels ===\n");

  /* Exact special & boundary values */
  assert (fp16_to_fp32 (fp32_to_fp16 (0.0f)) == 0.0f);
  assert (fp16_to_fp32 (fp32_to_fp16 (1.0f)) == 1.0f);
  assert (fp16_to_fp32 (fp32_to_fp16 (-1.0f)) == -1.0f);
  assert (fp16_to_fp32 (fp32_to_fp16 (0.5f)) == 0.5f);
  assert (fp16_to_fp32 (fp32_to_fp16 (-2.25f)) == -2.25f);
  assert (fp16_to_fp32 (fp32_to_fp16 (65504.0f)) == 65504.0f);

  /* Overflow clamping must stay finite (never Inf/NaN) */
  float hi = fp16_to_fp32 (fp32_to_fp16 (1e9f));
  float lo = fp16_to_fp32 (fp32_to_fp16 (-1e9f));
  assert (std::isfinite (hi) && hi == 65504.0f);
  assert (std::isfinite (lo) && lo == -65504.0f);

  /* Subnormal preservation */
  float sub = fp16_to_fp32 (fp32_to_fp16 (2.0e-5f));
  assert (std::isfinite (sub) && std::fabs (sub - 2.0e-5f) < 1e-6f);

  /* Random 1536D vector distance accuracy across all 3 metrics */
  constexpr uint16_t D = 1536;
  std::mt19937 rng (2026);
  std::normal_distribution<float> nd (0.0f, 1.0f);
  std::vector<float> a (D), b (D);
  double na = 0.0, nb = 0.0;
  for (uint16_t i = 0; i < D; ++i)
    {
      a[i] = nd (rng);
      b[i] = nd (rng);
      na += a[i] * a[i];
      nb += b[i] * b[i];
    }
  na = std::sqrt (na);
  nb = std::sqrt (nb);
  for (uint16_t i = 0; i < D; ++i)
    {
      a[i] /= static_cast<float> (na);
      b[i] /= static_cast<float> (nb);
    }

  std::vector<uint16_t> a16 (D), b16 (D);
  quantize_fp32_to_fp16 (a.data (), D, a16.data ());
  quantize_fp32_to_fp16 (b.data (), D, b16.data ());

  for (distance_metric m : { distance_metric::COSINE, distance_metric::L2, distance_metric::NEG_INNER_PRODUCT })
    {
      double ref = compute_distance_fp32 (m, a.data (), b.data (), D);
      double d16 = compute_distance_fp16 (m, a16.data (), b16.data (), D);
      double d16_32 = compute_distance_fp16_fp32 (m, a16.data (), b.data (), D);
      double err1 = std::fabs (ref - d16);
      double err2 = std::fabs (ref - d16_32);
      std::printf ("  metric=%d: ref=%.6f fp16=%.6f (err=%.6f) fp16_fp32=%.6f (err=%.6f)\n",
		   static_cast<int> (m), ref, d16, err1, d16_32, err2);
      assert (err1 < 1e-3);
      assert (err2 < 1e-3);
    }
  std::printf ("  OK: FP16 conversion & 1536D SIMD distance kernels verified.\n");
}

static void run_quant_bench (const char *label, elem_type qtype,
			     const std::vector<bulk_vector_item> &items,
			     const std::vector<std::vector<float>> &queries,
			     const std::vector<std::unordered_set<uint64_t>> &gt_top10,
			     uint16_t dim)
{
  MemStore store (100 + static_cast<uint64_t> (qtype));
  VectorGraphCache cache (256ULL * 1024ULL * 1024ULL);

  vector_index_meta meta;
  meta.index_id = store.index_id ();
  meta.dim = dim;
  meta.metric = distance_metric::COSINE;
  meta.m = 16;
  meta.ef_construction = 64;
  meta.quantization = static_cast<uint8_t> (qtype);

  auto t0 = std::chrono::steady_clock::now ();
  int err = HnswEngine::bulk_build (nullptr, store, &cache, meta, items, 8);
  assert (err == 0);
  auto t1 = std::chrono::steady_clock::now ();
  double build_s = std::chrono::duration<double> (t1 - t0).count ();

  auto fetch_fp32 = [&] (const vec_oid &oid, std::vector<float> &out, bool &passed) -> int
    {
      size_t idx = static_cast<size_t> (oid.pageid);
      if (idx >= items.size ())
	{
	  passed = false;
	  return 0;
	}
      out = items[idx].fp32;
      passed = true;
      return 0;
    };

  std::vector<double> lat_ms;
  double recall_sum = 0.0;
  auto q_start = std::chrono::steady_clock::now ();
  for (size_t qi = 0; qi < queries.size (); ++qi)
    {
      auto qs = std::chrono::steady_clock::now ();
      std::vector<std::pair<double, vec_oid>> out;
      err = HnswEngine::search_top_k (nullptr, store, &cache, nullptr, queries[qi].data (), dim,
				      10, 64, 5000, fetch_fp32, out);
      assert (err == 0);
      auto qe = std::chrono::steady_clock::now ();
      lat_ms.push_back (std::chrono::duration<double, std::milli> (qe - qs).count ());

      int hits = 0;
      for (const auto &c : out)
	{
	  if (gt_top10[qi].count (c.second.pack_u64 ()))
	    {
	      ++hits;
	    }
	}
      recall_sum += static_cast<double> (hits) / 10.0;
    }
  auto q_end = std::chrono::steady_clock::now ();
  double total_q_s = std::chrono::duration<double> (q_end - q_start).count ();

  std::sort (lat_ms.begin (), lat_ms.end ());
  double p50 = lat_ms[lat_ms.size () / 2];
  double p95 = lat_ms[(lat_ms.size () * 95) / 100];
  double recall = recall_sum / static_cast<double> (queries.size ());
  double vec_mb = static_cast<double> (store.total_vec_bytes ()) / (1024.0 * 1024.0);
  double qps = static_cast<double> (queries.size ()) / total_q_s;

  std::printf ("  %-6s | VecMem: %5.2f MB | Build: %5.2fs | Recall@10: %.4f | P50: %5.3f ms | P95: %5.3f ms | 1T QPS: %7.1f\n",
	       label, vec_mb, build_s, recall, p50, p95, qps);
  assert (recall >= 0.95);
}

int main ()
{
  test_fp16_conversion_and_kernels ();

  std::printf ("=== [2/2] 3-Way HNSW Quantization Comparison (10,000 x 128D, COSINE, M=16, ef=64) ===\n");
  constexpr size_t N = 10000;
  constexpr uint16_t D = 128;
  constexpr size_t Q = 50;
  std::mt19937 rng (42);
  std::normal_distribution<float> nd (0.0f, 1.0f);

  /* Generate 32 clustered unit centroids so ANN structure is realistic */
  std::vector<std::vector<float>> centroids (32, std::vector<float> (D));
  for (auto &c : centroids)
    {
      double n2 = 0.0;
      for (float &x : c) { x = nd (rng); n2 += x * x; }
      float inv = static_cast<float> (1.0 / std::sqrt (n2));
      for (float &x : c) { x *= inv; }
    }

  const float noise = 0.45f / std::sqrt (static_cast<float> (D));
  std::vector<bulk_vector_item> items (N);
  for (size_t i = 0; i < N; ++i)
    {
      items[i].row_oid = { static_cast<int32_t> (i), 1, 0 };
      items[i].fp32.resize (D);
      const auto &c = centroids[i % centroids.size ()];
      double n2 = 0.0;
      for (uint16_t j = 0; j < D; ++j)
	{
	  items[i].fp32[j] = c[j] + nd (rng) * noise;
	  n2 += items[i].fp32[j] * items[i].fp32[j];
	}
      float inv = static_cast<float> (1.0 / std::sqrt (n2));
      for (float &x : items[i].fp32) { x *= inv; }
    }

  std::vector<std::vector<float>> queries (Q, std::vector<float> (D));
  std::vector<std::unordered_set<uint64_t>> gt (Q);
  for (size_t qi = 0; qi < Q; ++qi)
    {
      const auto &c = centroids[qi % centroids.size ()];
      double n2 = 0.0;
      for (uint16_t j = 0; j < D; ++j)
	{
	  queries[qi][j] = c[j] + nd (rng) * noise;
	  n2 += queries[qi][j] * queries[qi][j];
	}
      float inv = static_cast<float> (1.0 / std::sqrt (n2));
      for (float &x : queries[qi]) { x *= inv; }

      std::vector<std::pair<double, uint64_t>> exact;
      exact.reserve (N);
      for (size_t i = 0; i < N; ++i)
	{
	  double d = compute_distance_fp32 (distance_metric::COSINE, items[i].fp32.data (), queries[qi].data (), D);
	  exact.emplace_back (d, items[i].row_oid.pack_u64 ());
	}
      std::partial_sort (exact.begin (), exact.begin () + 10, exact.end ());
      for (int k = 0; k < 10; ++k)
	{
	  gt[qi].insert (exact[k].second);
	}
    }

  run_quant_bench ("FP32", elem_type::FP32, items, queries, gt, D);
  run_quant_bench ("FP16", elem_type::FP16, items, queries, gt, D);
  run_quant_bench ("INT8", elem_type::INT8, items, queries, gt, D);
  run_quant_bench ("PQ8",  elem_type::PQ8,  items, queries, gt, D);

  /* Verify PQ8 codebook serialization & 64x compression on 1536D */
  {
    std::vector<std::vector<float>> hi_vecs (64, std::vector<float> (1536));
    std::vector<const float *> ptrs;
    for (auto &v : hi_vecs)
      {
	double n2 = 0.0;
	for (float &x : v) { x = nd (rng); n2 += x * x; }
	float inv = static_cast<float> (1.0 / std::sqrt (n2));
	for (float &x : v) { x *= inv; }
	ptrs.push_back (v.data ());
      }
    PqCodebook cb;
    assert (cb.train (ptrs, 1536, distance_metric::COSINE, 4));
    assert (cb.m_sub () == 96);
    assert (cb.code_byte_size () == 96); /* 6144B -> 96B = 64.0x compression! */
    std::vector<uint8_t> ser;
    cb.serialize (ser);
    PqCodebook cb2;
    assert (cb2.deserialize (ser.data (), ser.size ()));
    assert (cb2.dim () == 1536 && cb2.m_sub () == 96 && cb2.k_sub () == cb.k_sub ());
    std::vector<uint8_t> c1 (96), c2 (96);
    cb.encode (hi_vecs[0].data (), c1.data ());
    cb2.encode (hi_vecs[0].data (), c2.data ());
    assert (c1 == c2);
    std::printf ("  OK: PQ8 1536D codebook verified (m_sub=%u, %zuB/vec, %.1fx compression, ser=%zu bytes).\n",
		 static_cast<unsigned> (cb.m_sub ()), cb.code_byte_size (), cb.compression_ratio (), ser.size ());
  }

  std::printf ("=== ALL PHASE 3 FP16 & PQ8 4-WAY BENCHMARK TESTS PASSED ===\n");
  return 0;
}
