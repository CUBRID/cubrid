/*
 * bmt_hnsw_core.cpp - WP-10 CUBRID Native Vector Engine Core BMT Benchmark
 *
 * Benchmarks:
 *   1. SIMD Microbenchmark (1536D FP32 & INT8 Cosine/L2: SCALAR vs AVX2_FMA / AVX512)
 *   2. HNSW Scale Benchmark:
 *        - 50,000 x 128D (INT8 + 2-Stage FP32 Re-rank)
 *        - 20,000 x 1536D (OpenAI / eGovFrame RAG standard, INT8 + 2-Stage FP32 Re-rank)
 *      Reports: parallel bulk build throughput, memory footprint, Recall@10 (unfiltered &
 *      1%/10%/50% filtered Iterative HNSW Scan), P50/P95/P99 latency, and multi-thread QPS.
 */

#include "hnsw_engine.hpp"
#include "vector_graph_cache.hpp"
#include "vector_simd.hpp"
#include "vector_type.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <random>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace cubvector;

namespace
{
  class BenchMemStore final : public IVectorIndexStore
  {
  public:
    explicit BenchMemStore (uint64_t idx_id) : idx_id_ (idx_id) {}
    uint64_t index_id () const noexcept override { return idx_id_; }

    int read_meta (cubthread::entry *, vector_index_meta &out) noexcept override
    {
      if (!has_meta_) return -1;
      out = meta_;
      return 0;
    }

    int update_meta (cubthread::entry *, const vector_index_meta &m) noexcept override
    {
      meta_ = m;
      has_meta_ = true;
      return 0;
    }

    int allocate_node_id (cubthread::entry *, node_id_t &out) noexcept override
    {
      out = next_id_.fetch_add (1, std::memory_order_acq_rel);
      return 0;
    }

    int read_node (cubthread::entry *, int16_t level, node_id_t id,
		   hnsw_node_record &out, bool &found) noexcept override
    {
      auto it = nodes_.find (pack_key (level, id));
      if (it == nodes_.end ())
	{
	  found = false;
	  return 0;
	}
      out = it->second;
      found = true;
      return 0;
    }

    int read_nodes_batch (cubthread::entry *tp, int16_t level, const std::vector<node_id_t> &ids,
			  std::vector<hnsw_node_record> &out) noexcept override
    {
      out.clear ();
      for (auto id : ids)
	{
	  hnsw_node_record r;
	  bool f = false;
	  read_node (tp, level, id, r, f);
	  if (f) out.push_back (std::move (r));
	}
      return 0;
    }

    int upsert_node (cubthread::entry *, const hnsw_node_record &n) noexcept override
    {
      nodes_[pack_key (n.level, n.node_id)] = n;
      return 0;
    }

    int bulk_upsert_nodes (cubthread::entry *, const std::vector<hnsw_node_record> &nodes) noexcept override
    {
      nodes_.reserve (nodes.size ());
      for (const auto &n : nodes)
	{
	  nodes_[pack_key (n.level, n.node_id)] = n;
	}
      return 0;
    }

    int find_node_by_row_oid (cubthread::entry *, const vec_oid &, node_id_t &, int16_t &, bool &f) noexcept override
    {
      f = false;
      return 0;
    }

    int mark_deleted (cubthread::entry *, node_id_t, int16_t) noexcept override { return 0; }

  private:
    static uint64_t pack_key (int16_t level, node_id_t id) noexcept
    {
      return (static_cast<uint64_t> (static_cast<uint16_t> (level)) << 48)
	     | (static_cast<uint64_t> (id) & 0x0000FFFFFFFFFFFFULL);
    }

    uint64_t idx_id_;
    bool has_meta_ = false;
    vector_index_meta meta_;
    std::atomic<node_id_t> next_id_{1};
    std::unordered_map<uint64_t, hnsw_node_record> nodes_;
  };

  /* Generate realistic clustered embeddings (resembling real sentence/document embeddings). */
  std::vector<std::vector<float>>
  generate_clustered_vectors (int n, uint16_t dim, int n_clusters, uint32_t seed)
  {
    std::mt19937 rng (seed);
    std::normal_distribution<float> nd (0.0f, 1.0f);
    /* Scale perturbation to 1/sqrt(dim) so intra-cluster cosine similarity (~0.90)
     * stays realistic across both 128D and 1536D (matching OpenAI/KoE5 embeddings). */
    std::normal_distribution<float> noise (0.0f, 0.45f / std::sqrt (static_cast<float> (dim)));

    std::vector<std::vector<float>> centroids (n_clusters, std::vector<float> (dim));
    for (int c = 0; c < n_clusters; ++c)
      {
	double n2 = 0.0;
	for (uint16_t d = 0; d < dim; ++d)
	  {
	    centroids[c][d] = nd (rng);
	    n2 += centroids[c][d] * centroids[c][d];
	  }
	float inv = static_cast<float> (1.0 / std::sqrt (n2));
	for (uint16_t d = 0; d < dim; ++d) centroids[c][d] *= inv;
      }

    std::vector<std::vector<float>> vecs (n, std::vector<float> (dim));
    for (int i = 0; i < n; ++i)
      {
	const auto &cen = centroids[i % n_clusters];
	double n2 = 0.0;
	for (uint16_t d = 0; d < dim; ++d)
	  {
	    float val = cen[d] + noise (rng);
	    vecs[i][d] = val;
	    n2 += val * val;
	  }
	float inv = static_cast<float> (1.0 / std::sqrt (n2));
	for (uint16_t d = 0; d < dim; ++d) vecs[i][d] *= inv;
      }
    return vecs;
  }

  double
  percentile (std::vector<double> v, double p)
  {
    if (v.empty ()) return 0.0;
    std::sort (v.begin (), v.end ());
    size_t idx = static_cast<size_t> (std::min<double> (v.size () - 1, std::floor (p * (v.size () - 1))));
    return v[idx];
  }

  void
  run_simd_microbench ()
  {
    constexpr uint16_t DIM = 1536;
    constexpr int ITERS = 200000;
    std::mt19937 rng (42);
    std::normal_distribution<float> nd (0.0f, 1.0f);

    std::vector<float> a (DIM), b (DIM);
    for (uint16_t i = 0; i < DIM; ++i)
      {
	a[i] = nd (rng);
	b[i] = nd (rng);
      }

    std::vector<int8_t> qa (DIM), qb (DIM);
    float amin, ascale, bmin, bscale;
    quantize_fp32_to_int8 (a.data (), DIM, qa.data (), amin, ascale);
    quantize_fp32_to_int8 (b.data (), DIM, qb.data (), bmin, bscale);

    std::vector<uint16_t> ha (DIM), hb (DIM);
    quantize_fp32_to_fp16 (a.data (), DIM, ha.data ());
    quantize_fp32_to_fp16 (b.data (), DIM, hb.data ());

    const size_t bq_words = (DIM + 63) / 64;
    const size_t bq_payload_bytes = bq_words * sizeof (uint64_t) + sizeof (float);
    std::vector<uint8_t> bqa (bq_payload_bytes), bqb (bq_payload_bytes);
    quantize_fp32_to_bq1 (a.data (), DIM, bqa.data ());
    quantize_fp32_to_bq1 (b.data (), DIM, bqb.data ());
    const size_t bq_num_bytes = (DIM + 7) / 8;
    std::vector<float> bq_lut (bq_num_bytes * 256);
    float bq_qnorm = 0.0f;
    build_bq1_query_lut (a.data (), DIM, bq_lut.data (), bq_qnorm);

    volatile double sink = 0.0;
    auto bench_fn = [&] (auto &&fn)
      {
	auto t0 = std::chrono::steady_clock::now ();
	double acc = 0.0;
	for (int i = 0; i < ITERS; ++i) acc += fn ();
	sink = acc;
	auto t1 = std::chrono::steady_clock::now ();
	double sec = std::chrono::duration<double> (t1 - t0).count ();
	return ITERS / sec;
      };

    const simd_ops &scalar = get_scalar_ops ();
    const simd_ops &simd = get_simd_ops ();
    const char *hw_name = simd.isa_name;

    double scalar_cos = bench_fn ([&] () { return scalar.cosine_dist_fp32 (a.data (), b.data (), DIM); });
    double simd_cos = bench_fn ([&] () { return simd.cosine_dist_fp32 (a.data (), b.data (), DIM); });
    double scalar_l2 = bench_fn ([&] () { return scalar.l2_sq_fp32 (a.data (), b.data (), DIM); });
    double simd_l2 = bench_fn ([&] () { return simd.l2_sq_fp32 (a.data (), b.data (), DIM); });
    double simd_int8 = bench_fn ([&] ()
      {
	return simd.cosine_dist_int8 (qa.data (), amin, ascale, qb.data (), bmin, bscale, DIM);
      });
    double simd_fp16 = bench_fn ([&] ()
      {
	return compute_distance_fp16 (distance_metric::COSINE, ha.data (), hb.data (), DIM);
      });
    double simd_bq1_lut = bench_fn ([&] ()
      {
	return compute_distance_bq1_lut (distance_metric::COSINE, bqb.data (), bq_lut.data (), bq_qnorm, DIM);
      });
    double simd_bq1_sym = bench_fn ([&] ()
      {
	return compute_distance_bq1 (distance_metric::COSINE, bqa.data (), bqb.data (), DIM);
      });

    (void) sink;
    std::printf ("=== [1] SIMD Microbenchmark (dim=%u, active ISA=%s) ===\n", DIM, hw_name);
    std::printf ("  FP32 Cosine     : Scalar = %8.2f M vec/s | %s = %8.2f M vec/s (%.2fx speedup)\n",
		 scalar_cos / 1e6, hw_name, simd_cos / 1e6, simd_cos / scalar_cos);
    std::printf ("  FP32 L2         : Scalar = %8.2f M vec/s | %s = %8.2f M vec/s (%.2fx speedup)\n",
		 scalar_l2 / 1e6, hw_name, simd_l2 / 1e6, simd_l2 / scalar_l2);
    std::printf ("  FP16 Cosine     : %s = %8.2f M vec/s (%.2fx vs FP32 Scalar)\n",
		 hw_name, simd_fp16 / 1e6, simd_fp16 / scalar_cos);
    std::printf ("  INT8 Cosine     : %s = %8.2f M vec/s (%.2fx vs FP32 Scalar)\n",
		 hw_name, simd_int8 / 1e6, simd_int8 / scalar_cos);
    std::printf ("  BQ1 Asym LUT    : %s = %8.2f M vec/s (%.2fx vs FP32 Scalar)\n",
		 hw_name, simd_bq1_lut / 1e6, simd_bq1_lut / scalar_cos);
    std::printf ("  BQ1 Sym Popcnt  : %s = %8.2f M vec/s (%.2fx vs FP32 Scalar)\n\n",
		 hw_name, simd_bq1_sym / 1e6, simd_bq1_sym / scalar_cos);
  }

  void
  run_hnsw_scale_bench (const char *label, int n, uint16_t dim, uint16_t m, uint16_t ef_c,
			int32_t ef_search, int num_queries, uint64_t idx_id)
  {
    std::printf ("=== [2] HNSW Scale Benchmark: %s (N=%d, dim=%u, M=%u, efC=%u, efS=%d, INT8+FP32 Rerank) ===\n",
		 label, n, dim, m, ef_c, ef_search);

    auto all_vecs = generate_clustered_vectors (n + num_queries, dim, 64, static_cast<uint32_t> (idx_id));
    std::vector<std::vector<float>> vecs (all_vecs.begin (), all_vecs.begin () + n);
    std::vector<std::vector<float>> queries (all_vecs.begin () + n, all_vecs.end ());

    std::vector<bulk_vector_item> items;
    items.reserve (n);
    for (int i = 0; i < n; ++i)
      {
	bulk_vector_item it;
	it.row_oid = { i / 1000 + 1, static_cast<int16_t> (i % 1000), 0 };
	it.fp32 = vecs[i];
	items.push_back (std::move (it));
      }

    VectorGraphCache cache (512ULL * 1024ULL * 1024ULL);
    BenchMemStore store (idx_id);
    vector_index_meta meta;
    meta.index_id = idx_id;
    meta.dim = dim;
    meta.metric = distance_metric::COSINE;
    meta.m = m;
    meta.ef_construction = ef_c;
    meta.quantization = static_cast<uint8_t> (elem_type::INT8);

    auto tb0 = std::chrono::steady_clock::now ();
    int err = HnswEngine::bulk_build (nullptr, store, &cache, meta, items, 8);
    auto tb1 = std::chrono::steady_clock::now ();
    double build_sec = std::chrono::duration<double> (tb1 - tb0).count ();
    if (err != 0)
      {
	std::printf ("  ERROR: bulk_build failed (%d)\n", err);
	return;
      }

    auto cstats = cache.get_stats ();
    double raw_fp32_mb = (static_cast<double> (n) * dim * sizeof (float)) / (1024.0 * 1024.0);
    double cache_mb = static_cast<double> (cstats.used_bytes) / (1024.0 * 1024.0);
    std::printf ("  Parallel Build (8T): %.2f s (%.0f vec/s) | Raw FP32: %.1f MB -> INT8 Graph Cache: %.1f MB\n",
		 build_sec, n / build_sec, raw_fp32_mb, cache_mb);

    // Map row_oid -> index for ground truth & 2-stage FP32 loader
    auto oid_to_idx = [] (const vec_oid &o) -> int { return (o.pageid - 1) * 1000 + o.slotid; };

    const int K = 10;
    const int selectivities[4] = { 100, 50, 10, 2 }; // %

    for (int sel_pct : selectivities)
      {
	int mod = (sel_pct == 100) ? 1 : (100 / sel_pct);
	std::vector<double> lat_ms;
	lat_ms.reserve (num_queries);
	double total_recall = 0.0;
	int full_k_count = 0;

	for (int qi = 0; qi < num_queries; ++qi)
	  {
	    const auto &q = queries[qi];

	    // Exact brute-force Top-K ground truth under selectivity filter
	    std::vector<std::pair<double, int>> gt;
	    gt.reserve (n / mod + 16);
	    for (int i = 0; i < n; ++i)
	      {
		if (i % mod != 0) continue;
		double d = compute_distance_fp32 (distance_metric::COSINE, vecs[i].data (), q.data (), dim);
		gt.emplace_back (d, i);
	      }
	    std::partial_sort (gt.begin (), gt.begin () + K, gt.end ());
	    std::unordered_set<int> gt_set;
	    for (int j = 0; j < K; ++j) gt_set.insert (gt[j].second);

	    auto loader = [&] (const vec_oid &oid, std::vector<float> &out_fp32, bool &out_vis) -> int
	      {
		int idx = oid_to_idx (oid);
		if (idx < 0 || idx >= n || (idx % mod != 0))
		  {
		    out_vis = false;
		    return 0;
		  }
		out_fp32 = vecs[idx];
		out_vis = true;
		return 0;
	      };

	    std::vector<std::pair<double, vec_oid>> out_res;
	    auto tq0 = std::chrono::steady_clock::now ();
	    int serr = HnswEngine::search_top_k (nullptr, store, &cache, nullptr, q.data (), dim,
						 K, ef_search, std::min (n, 20000), loader, out_res);
	    auto tq1 = std::chrono::steady_clock::now ();
	    if (serr == 0)
	      {
		lat_ms.push_back (std::chrono::duration<double, std::milli> (tq1 - tq0).count ());
		if (static_cast<int> (out_res.size ()) == K) full_k_count++;
		int hits = 0;
		for (const auto &c : out_res)
		  {
		    if (gt_set.count (oid_to_idx (c.second))) hits++;
		  }
		total_recall += static_cast<double> (hits) / K;
	      }
	  }

	std::printf ("  Selectivity %3d%% | Recall@10 = %.3f | Full-K = %d/%d | P50 = %6.3f ms | P95 = %6.3f ms | P99 = %6.3f ms\n",
		     sel_pct, total_recall / num_queries, full_k_count, num_queries,
		     percentile (lat_ms, 0.50), percentile (lat_ms, 0.95), percentile (lat_ms, 0.99));
      }

    // 8-Thread QPS throughput test (unfiltered Top-10)
    constexpr int QPS_THREADS = 8;
    constexpr int QPS_PER_THREAD = 200;
    auto tqps0 = std::chrono::steady_clock::now ();
    std::vector<std::thread> workers;
    for (int t = 0; t < QPS_THREADS; ++t)
      {
	workers.emplace_back ([&, t] ()
	  {
	    for (int i = 0; i < QPS_PER_THREAD; ++i)
	      {
		const auto &q = queries[(t * 31 + i) % num_queries];
		auto loader = [&] (const vec_oid &oid, std::vector<float> &out_fp32, bool &out_vis) -> int
		  {
		    int idx = oid_to_idx (oid);
		    if (idx < 0 || idx >= n) { out_vis = false; return 0; }
		    out_fp32 = vecs[idx];
		    out_vis = true;
		    return 0;
		  };
		std::vector<std::pair<double, vec_oid>> out_res;
		(void) HnswEngine::search_top_k (nullptr, store, &cache, nullptr, q.data (), dim,
						 K, ef_search, 20000, loader, out_res);
	      }
	  });
      }
    for (auto &w : workers) w.join ();
    auto tqps1 = std::chrono::steady_clock::now ();
    double qps_sec = std::chrono::duration<double> (tqps1 - tqps0).count ();
    std::printf ("  8-Thread Concurrent QPS (Unfiltered Top-10): %.1f QPS\n\n",
		 (QPS_THREADS * QPS_PER_THREAD) / qps_sec);
  }
  void
  run_quantization_matrix (const char *label, int n, uint16_t dim, uint16_t m, uint16_t ef_c,
			   int32_t ef_search, int num_queries, uint64_t base_id)
  {
    std::printf ("=== [3] Phase 4 5-Quantization Matrix: %s (N=%d, dim=%u, M=%u, efC=%u, efS=%d, 8T Build) ===\n",
		 label, n, dim, m, ef_c, ef_search);
    auto all_vecs = generate_clustered_vectors (n + num_queries, dim, 64, static_cast<uint32_t> (base_id));
    std::vector<std::vector<float>> vecs (all_vecs.begin (), all_vecs.begin () + n);
    std::vector<std::vector<float>> queries (all_vecs.begin () + n, all_vecs.end ());

    const int K = 10;
    std::vector<std::unordered_set<int>> gts (num_queries);
    for (int qi = 0; qi < num_queries; ++qi)
      {
	std::vector<std::pair<double, int>> gt;
	gt.reserve (n);
	for (int i = 0; i < n; ++i)
	  {
	    gt.emplace_back (compute_distance_fp32 (distance_metric::COSINE, vecs[i].data (), queries[qi].data (), dim), i);
	  }
	std::partial_sort (gt.begin (), gt.begin () + K, gt.end ());
	for (int j = 0; j < K; ++j) gts[qi].insert (gt[j].second);
      }

    struct QSpec { const char *name; uint8_t q; };
    const QSpec specs[5] = {
      { "FP32", static_cast<uint8_t> (elem_type::FP32) },
      { "FP16", static_cast<uint8_t> (elem_type::FP16) },
      { "INT8", static_cast<uint8_t> (elem_type::INT8) },
      { "PQ8",  static_cast<uint8_t> (elem_type::PQ8)  },
      { "BQ1",  static_cast<uint8_t> (elem_type::BQ1)  }
    };

    auto oid_to_idx = [] (const vec_oid &o) -> int { return (o.pageid - 1) * 1000 + o.slotid; };

    for (int si = 0; si < 5; ++si)
      {
	std::vector<bulk_vector_item> items;
	items.reserve (n);
	for (int i = 0; i < n; ++i)
	  {
	    bulk_vector_item it;
	    it.row_oid = { i / 1000 + 1, static_cast<int16_t> (i % 1000), 0 };
	    it.fp32 = vecs[i];
	    items.push_back (std::move (it));
	  }
	VectorGraphCache cache (512ULL * 1024ULL * 1024ULL);
	BenchMemStore store (base_id + si);
	vector_index_meta meta;
	meta.index_id = base_id + si;
	meta.dim = dim;
	meta.metric = distance_metric::COSINE;
	meta.m = m;
	meta.ef_construction = ef_c;
	meta.quantization = specs[si].q;

	auto tb0 = std::chrono::steady_clock::now ();
	int err = HnswEngine::bulk_build (nullptr, store, &cache, meta, items, 8);
	auto tb1 = std::chrono::steady_clock::now ();
	double build_sec = std::chrono::duration<double> (tb1 - tb0).count ();
	if (err != 0)
	  {
	    std::printf ("  %-4s : build FAILED (%d)\n", specs[si].name, err);
	    continue;
	  }
	auto cstats = cache.get_stats ();
	double cache_mb = static_cast<double> (cstats.used_bytes) / (1024.0 * 1024.0);

	std::vector<double> lat_ms;
	lat_ms.reserve (num_queries);
	double total_recall = 0.0;
	for (int qi = 0; qi < num_queries; ++qi)
	  {
	    auto loader = [&] (const vec_oid &oid, std::vector<float> &out_fp32, bool &out_vis) -> int
	      {
		int idx = oid_to_idx (oid);
		if (idx < 0 || idx >= n) { out_vis = false; return 0; }
		out_fp32 = vecs[idx];
		out_vis = true;
		return 0;
	      };
	    std::vector<std::pair<double, vec_oid>> out_res;
	    auto tq0 = std::chrono::steady_clock::now ();
	    (void) HnswEngine::search_top_k (nullptr, store, &cache, nullptr, queries[qi].data (), dim,
					     K, ef_search, n, loader, out_res);
	    auto tq1 = std::chrono::steady_clock::now ();
	    lat_ms.push_back (std::chrono::duration<double, std::milli> (tq1 - tq0).count ());
	    int hits = 0;
	    for (const auto &c : out_res)
	      {
		if (gts[qi].count (oid_to_idx (c.second))) hits++;
	      }
	    total_recall += static_cast<double> (hits) / K;
	  }
	double p50 = percentile (lat_ms, 0.50);
	double mean_ms = std::accumulate (lat_ms.begin (), lat_ms.end (), 0.0) / lat_ms.size ();
	std::printf ("  %-4s | Build(8T): %5.2fs | Cache: %5.1f MB | Recall@10: %.4f | P50: %6.3f ms | 1T QPS: %6.0f\n",
		     specs[si].name, build_sec, cache_mb, total_recall / num_queries, p50, 1000.0 / mean_ms);
      }
    std::printf ("\n");
  }
}

int
main ()
{
  run_simd_microbench ();
  run_hnsw_scale_bench ("Standard Embedding (128D)", 50000, 128, 16, 100, 64, 50, 1001ULL);
  run_hnsw_scale_bench ("OpenAI / eGovFrame RAG (1536D)", 20000, 1536, 16, 64, 64, 40, 2002ULL);
  run_quantization_matrix ("5-Quantization 128D", 10000, 128, 16, 64, 64, 50, 3001ULL);
  run_quantization_matrix ("5-Quantization 1536D", 10000, 1536, 16, 64, 64, 50, 4001ULL);
  return 0;
}
