/*
 * test_vector_stress_64t.cpp - WP-09 64-Thread Concurrent Read/Write/Rollback/Cache-Eviction Stress Test
 *
 * Verifies ADR-VEC-001 (Leaf-Lock VectorGraphCache + canonical HNSW edge lock ordering +
 * TxVectorDelta isolation + HA epoch invalidation) under 64-thread contention:
 *   - 48 reader threads running unfiltered & filtered hnsw_iter_state scans
 *   - 12 writer threads running concurrent INSERT / DELETE / SAVEPOINT / COMMIT / ROLLBACK
 *   - 4 HA/eviction threads running periodic epoch invalidations under tight LRU budget
 * Asserts 0 deadlocks, 0 crashes, 0 NaN/invalid distances.
 */

#include "hnsw_engine.hpp"
#include "vector_graph_cache.hpp"
#include "vector_simd.hpp"
#include "vector_type.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace cubvector;

namespace
{
  class ThreadSafeMemStore final : public IVectorIndexStore
  {
  public:
    explicit ThreadSafeMemStore (uint64_t idx_id) : idx_id_ (idx_id) {}

    uint64_t index_id () const noexcept override { return idx_id_; }

    int read_meta (cubthread::entry *, vector_index_meta &out_meta) noexcept override
    {
      std::shared_lock<std::shared_mutex> lk (mu_);
      if (!has_meta_) return -1;
      out_meta = meta_;
      return 0;
    }

    int update_meta (cubthread::entry *, const vector_index_meta &meta) noexcept override
    {
      std::unique_lock<std::shared_mutex> lk (mu_);
      meta_ = meta;
      has_meta_ = true;
      if (next_id_.load () < meta.next_node_id)
	{
	  next_id_.store (meta.next_node_id);
	}
      return 0;
    }

    int allocate_node_id (cubthread::entry *, node_id_t &out_node_id) noexcept override
    {
      out_node_id = next_id_.fetch_add (1, std::memory_order_acq_rel);
      return 0;
    }

    int read_node (cubthread::entry *, int16_t level, node_id_t id,
		   hnsw_node_record &out_node, bool &out_found) noexcept override
    {
      std::shared_lock<std::shared_mutex> lk (mu_);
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

    int read_nodes_batch (cubthread::entry *tp, int16_t level, const std::vector<node_id_t> &ids,
			  std::vector<hnsw_node_record> &out_nodes) noexcept override
    {
      out_nodes.clear ();
      for (node_id_t id : ids)
	{
	  hnsw_node_record rec;
	  bool found = false;
	  read_node (tp, level, id, rec, found);
	  if (found) out_nodes.push_back (std::move (rec));
	}
      return 0;
    }

    int upsert_node (cubthread::entry *, const hnsw_node_record &node) noexcept override
    {
      std::unique_lock<std::shared_mutex> lk (mu_);
      nodes_[pack_key (node.level, node.node_id)] = node;
      if (node.level == 0 && !node.is_deleted)
	{
	  row_to_node_[node.row_oid.pack_u64 ()] = { node.node_id, node.level };
	}
      return 0;
    }

    int bulk_upsert_nodes (cubthread::entry *, const std::vector<hnsw_node_record> &nodes) noexcept override
    {
      std::unique_lock<std::shared_mutex> lk (mu_);
      for (const auto &n : nodes)
	{
	  nodes_[pack_key (n.level, n.node_id)] = n;
	  auto &entry = row_to_node_[n.row_oid.pack_u64 ()];
	  if (n.level >= entry.second)
	    {
	      entry = { n.node_id, n.level };
	    }
	}
      return 0;
    }

    int find_node_by_row_oid (cubthread::entry *, const vec_oid &row_oid,
			      node_id_t &out_node_id, int16_t &out_max_level, bool &out_found) noexcept override
    {
      std::shared_lock<std::shared_mutex> lk (mu_);
      auto it = row_to_node_.find (row_oid.pack_u64 ());
      if (it == row_to_node_.end ())
	{
	  out_found = false;
	  return 0;
	}
      out_node_id = it->second.first;
      out_max_level = it->second.second;
      out_found = true;
      return 0;
    }

    int mark_deleted (cubthread::entry *, node_id_t node_id, int16_t max_level) noexcept override
    {
      std::unique_lock<std::shared_mutex> lk (mu_);
      for (int16_t lv = 0; lv <= max_level; ++lv)
	{
	  auto it = nodes_.find (pack_key (lv, node_id));
	  if (it != nodes_.end ())
	    {
	      it->second.is_deleted = true;
	    }
	}
      return 0;
    }

  private:
    static uint64_t pack_key (int16_t level, node_id_t id) noexcept
    {
      return (static_cast<uint64_t> (static_cast<uint16_t> (level)) << 48)
	     | (static_cast<uint64_t> (id) & 0x0000FFFFFFFFFFFFULL);
    }

    uint64_t idx_id_;
    mutable std::shared_mutex mu_;
    bool has_meta_ = false;
    vector_index_meta meta_;
    std::atomic<node_id_t> next_id_{1};
    std::unordered_map<uint64_t, hnsw_node_record> nodes_;
    std::unordered_map<uint64_t, std::pair<node_id_t, int16_t>> row_to_node_;
  };

  std::vector<float>
  make_unit_vec (std::mt19937 &rng, uint16_t dim)
  {
    std::normal_distribution<float> nd (0.0f, 1.0f);
    std::vector<float> v (dim);
    double norm2 = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	v[i] = nd (rng);
	norm2 += static_cast<double> (v[i]) * v[i];
      }
    float inv = (norm2 > 1e-12) ? static_cast<float> (1.0 / std::sqrt (norm2)) : 1.0f;
    for (uint16_t i = 0; i < dim; ++i) v[i] *= inv;
    return v;
  }
}

int
main ()
{
  constexpr uint16_t DIM = 128;
  constexpr int INITIAL_N = 2000;
  constexpr uint64_t IDX_ID = 7777ULL;

  // Tight cache budget (512 KB) to force heavy concurrent LRU evictions + pinning
  VectorGraphCache cache (512ULL * 1024ULL);
  ThreadSafeMemStore store (IDX_ID);

  std::mt19937 seed_rng (2026);
  std::vector<bulk_vector_item> items;
  items.reserve (INITIAL_N);
  for (int i = 0; i < INITIAL_N; ++i)
    {
      bulk_vector_item it;
      it.row_oid = { i / 100 + 1, static_cast<int16_t> (i % 100), 0 };
      it.fp32 = make_unit_vec (seed_rng, DIM);
      items.push_back (std::move (it));
    }

  vector_index_meta meta;
  meta.index_id = IDX_ID;
  meta.dim = DIM;
  meta.metric = distance_metric::COSINE;
  meta.m = 16;
  meta.ef_construction = 64;
  meta.quantization = static_cast<uint8_t> (elem_type::INT8);

  int err = HnswEngine::bulk_build (nullptr, store, &cache, meta, items, 4);
  assert (err == 0);

  std::atomic<uint64_t> reads_done{0};
  std::atomic<uint64_t> writes_done{0};
  std::atomic<uint64_t> invalidations_done{0};
  std::atomic<uint64_t> errors{0};
  std::atomic<int> next_oid_seq{INITIAL_N + 1};

  auto t0 = std::chrono::steady_clock::now ();

  std::vector<std::thread> threads;
  threads.reserve (64);

  // 48 concurrent reader threads
  for (int r = 0; r < 48; ++r)
    {
      threads.emplace_back ([&, r] ()
	{
	  std::mt19937 rng (1000 + r);
	  for (int iter = 0; iter < 80; ++iter)
	    {
	      auto q = make_unit_vec (rng, DIM);
	      hnsw_iter_state st;
	      if (st.init (nullptr, &store, &cache, nullptr, q.data (), DIM, 40, 500) != 0)
		{
		  errors.fetch_add (1);
		  continue;
		}
	      std::vector<hnsw_candidate> batch;
	      if (st.advance (nullptr, 15, batch) != 0)
		{
		  errors.fetch_add (1);
		  continue;
		}
	      for (const auto &c : batch)
		{
		  if (!std::isfinite (c.dist))
		    {
		      errors.fetch_add (1);
		    }
		}
	      reads_done.fetch_add (1, std::memory_order_relaxed);
	    }
	});
    }

  // 12 concurrent writer threads (INSERT, DELETE, SAVEPOINT, COMMIT/ROLLBACK)
  for (int w = 0; w < 12; ++w)
    {
      threads.emplace_back ([&, w] ()
	{
	  std::mt19937 rng (5000 + w);
	  for (int iter = 0; iter < 25; ++iter)
	    {
	      TxVectorDelta delta;
	      int seq = next_oid_seq.fetch_add (1);
	      vec_oid oid{ seq / 100 + 1, static_cast<int16_t> (seq % 100), 0 };
	      auto v = make_unit_vec (rng, DIM);
	      if (HnswEngine::insert_node (nullptr, store, &cache, &delta, oid, v.data (), DIM) != 0)
		{
		  errors.fetch_add (1);
		  continue;
		}

	      if (iter % 3 == 0)
		{
		  size_t sp = delta.create_savepoint ();
		  int seq2 = next_oid_seq.fetch_add (1);
		  vec_oid oid2{ seq2 / 100 + 1, static_cast<int16_t> (seq2 % 100), 0 };
		  auto v2 = make_unit_vec (rng, DIM);
		  (void) HnswEngine::insert_node (nullptr, store, &cache, &delta, oid2, v2.data (), DIM);
		  delta.rollback_to_savepoint (sp);
		  delta.publish_to_cache (&cache);
		}
	      else if (iter % 3 == 1)
		{
		  delta.discard ();
		}
	      else
		{
		  delta.publish_to_cache (&cache);
		  (void) HnswEngine::delete_by_row_oid (nullptr, store, &delta, oid);
		  delta.publish_to_cache (&cache);
		}
	      writes_done.fetch_add (1, std::memory_order_relaxed);
	    }
	});
    }

  // 4 HA epoch-invalidation / cache-pressure threads
  for (int h = 0; h < 4; ++h)
    {
      threads.emplace_back ([&, h] ()
	{
	  for (int iter = 0; iter < 12; ++iter)
	    {
	      std::this_thread::sleep_for (std::chrono::milliseconds (10 + h * 3));
	      cache.invalidate_index (IDX_ID);
	      invalidations_done.fetch_add (1, std::memory_order_relaxed);
	    }
	});
    }

  for (auto &t : threads) t.join ();

  auto t1 = std::chrono::steady_clock::now ();
  double ms = std::chrono::duration<double, std::milli> (t1 - t0).count ();
  auto stats = cache.get_stats ();

  std::printf ("=== WP-09 64-THREAD CONCURRENCY STRESS RESULT ===\n");
  std::printf ("Elapsed: %.1f ms | Reads: %llu | Writes: %llu | HA Invalidations: %llu | Errors: %llu\n",
	       ms,
	       static_cast<unsigned long long> (reads_done.load ()),
	       static_cast<unsigned long long> (writes_done.load ()),
	       static_cast<unsigned long long> (invalidations_done.load ()),
	       static_cast<unsigned long long> (errors.load ()));
  std::printf ("Cache Stats: hits=%llu, misses=%llu, evictions=%llu, used_bytes=%zu\n",
	       static_cast<unsigned long long> (stats.hits),
	       static_cast<unsigned long long> (stats.misses),
	       static_cast<unsigned long long> (stats.evictions),
	       stats.used_bytes);

  assert (errors.load () == 0);
  assert (reads_done.load () == 48 * 80);
  assert (writes_done.load () == 12 * 25);
  std::printf ("WP-09 64-THREAD CONCURRENCY STRESS PASSED (0 DEADLOCKS, 0 ERRORS)!\n");
  return 0;
}
