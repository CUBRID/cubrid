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
 * vector_graph_cache.cpp - Leaf-lock Striped VectorGraphCache + TxVectorDelta
 */

#include "vector_graph_cache.hpp"

#include "error_code.h"

#include <mutex>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubvector
{

  static std::unique_ptr<VectorGraphCache> g_vector_graph_cache;
  static std::mutex g_cache_init_mtx;

  bool FlatGraphSnapshot::allocate_vec_arena (uint32_t count, uint32_t payload_bytes) noexcept
  {
    try
      {
	vec_bytes_len = payload_bytes;
	/* Round stride up to 64 bytes so every vector starts on an AVX-512 / cache-line boundary. */
	vec_stride = (payload_bytes + 63u) & ~63u;
	if (vec_stride == 0u)
	  {
	    vec_stride = 64u;
	  }
	const size_t total = static_cast<size_t> (count) * static_cast<size_t> (vec_stride) + 64u;
	vec_arena_storage.assign (total, 0u);
	uintptr_t raw = reinterpret_cast<uintptr_t> (vec_arena_storage.data ());
	uintptr_t aligned = (raw + 63u) & ~static_cast<uintptr_t> (63u);
	vec_arena = reinterpret_cast<uint8_t *> (aligned);
	return true;
      }
    catch (...)
      {
	vec_arena_storage.clear ();
	vec_arena = nullptr;
	return false;
      }
  }

  void FlatGraphSnapshot::init_dirty_bitmap (uint32_t count)
  {
    dirty_l0_words = (static_cast<size_t> (count) + 64u) / 64u;
    dirty_l0_bits = std::make_unique<std::atomic<uint64_t>[]> (dirty_l0_words);
    for (size_t i = 0; i < dirty_l0_words; ++i)
      {
	dirty_l0_bits[i].store (0ULL, std::memory_order_relaxed);
      }
    has_dirty_l0.store (false, std::memory_order_relaxed);
    has_dirty_upper.store (false, std::memory_order_relaxed);
  }

  VectorGraphCache::VectorGraphCache (size_t max_bytes) noexcept
    : max_bytes_ (max_bytes)
    , current_bytes_ (0)
    , disabled_misses_ (0)
    , snapshot_count_ (0)
  {
  }

  void VectorGraphCache::set_max_bytes (size_t max_bytes) noexcept
  {
    max_bytes_.store (max_bytes, std::memory_order_relaxed);
    if (max_bytes == 0)
      {
	clear_all ();
	return;
      }
    /* Evict snapshots first if global budget shrank below current usage. */
    if (current_bytes_.load (std::memory_order_relaxed) > max_bytes
	&& snapshot_count_.load (std::memory_order_acquire) > 0)
      {
	std::unique_lock<std::shared_mutex> lk (meta_mtx_);
	for (auto it = snapshot_map_.begin ();
	     it != snapshot_map_.end () && current_bytes_.load (std::memory_order_relaxed) > max_bytes; )
	  {
	    current_bytes_.fetch_sub (it->second->total_bytes, std::memory_order_relaxed);
	    it = snapshot_map_.erase (it);
	  }
	snapshot_count_.store (snapshot_map_.size (), std::memory_order_release);
      }
    const size_t shard_budget = max_bytes / NUM_SHARDS;
    for (size_t i = 0; i < NUM_SHARDS; ++i)
      {
	std::unique_lock<std::shared_mutex> lk (shards_[i].mtx);
	evict_if_needed_locked (i, shard_budget);
      }
  }

  size_t VectorGraphCache::max_bytes () const noexcept
  {
    return max_bytes_.load (std::memory_order_relaxed);
  }

  size_t VectorGraphCache::current_bytes () const noexcept
  {
    return current_bytes_.load (std::memory_order_relaxed);
  }

  size_t VectorGraphCache::shard_index (const cache_node_key &k) const noexcept
  {
    return cache_node_key_hash {} (k) & (NUM_SHARDS - 1);
  }

  bool VectorGraphCache::get_meta (uint64_t index_id, vector_index_meta &out_meta) const noexcept
  {
    if (max_bytes_.load (std::memory_order_relaxed) == 0)
      {
	return false;
      }
    std::shared_lock<std::shared_mutex> lk (meta_mtx_);
    auto it = meta_map_.find (index_id);
    if (it == meta_map_.end ())
      {
	return false;
      }
    out_meta = it->second;
    return true;
  }

  void VectorGraphCache::put_meta (const vector_index_meta &meta) noexcept
  {
    if (max_bytes_.load (std::memory_order_relaxed) == 0)
      {
	return;
      }
    try
      {
	std::unique_lock<std::shared_mutex> lk (meta_mtx_);
	meta_map_[meta.index_id] = meta;
	epoch_map_[meta.index_id] = meta.version_epoch;
      }
    catch (...)
      {
	/* Cache is best-effort; never fail a caller on cache OOM */
      }
  }

  cached_node_ptr VectorGraphCache::get_node (uint64_t index_id, int16_t level, node_id_t node_id) noexcept
  {
    if (max_bytes_.load (std::memory_order_relaxed) == 0)
      {
	disabled_misses_.fetch_add (1, std::memory_order_relaxed);
	return nullptr;
      }

    cache_node_key key { index_id, level, node_id };
    const size_t sidx = shard_index (key);
    cache_shard &shard = shards_[sidx];

    /* Fast path: shared lock lookup, update per-shard counter outside lock */
    cached_node_ptr res;
    {
      std::shared_lock<std::shared_mutex> lk (shard.mtx);
      auto it = shard.map.find (key);
      if (it != shard.map.end ())
	{
	  res = it->second.node;
	}
    }
    if (res != nullptr)
      {
	shard_stats_[sidx].hits.fetch_add (1, std::memory_order_relaxed);
      }
    else
      {
	shard_stats_[sidx].misses.fetch_add (1, std::memory_order_relaxed);
      }
    return res;
  }

  void VectorGraphCache::mark_snapshot_dirty_if_present (uint64_t index_id, int16_t level,
							 node_id_t node_id) noexcept
  {
    if (snapshot_count_.load (std::memory_order_acquire) == 0)
      {
	return;
      }
    std::shared_lock<std::shared_mutex> lk (meta_mtx_);
    auto it = snapshot_map_.find (index_id);
    if (it != snapshot_map_.end () && it->second != nullptr)
      {
	it->second->mark_dirty (level, node_id);
      }
  }

  flat_snapshot_ptr VectorGraphCache::get_snapshot (uint64_t index_id) const noexcept
  {
    if (max_bytes_.load (std::memory_order_relaxed) == 0
	|| snapshot_count_.load (std::memory_order_acquire) == 0)
      {
	return nullptr;
      }
    std::shared_lock<std::shared_mutex> lk (meta_mtx_);
    auto it = snapshot_map_.find (index_id);
    if (it == snapshot_map_.end ())
      {
	return nullptr;
      }
    return it->second;
  }

  bool VectorGraphCache::put_snapshot (uint64_t index_id, std::shared_ptr<FlatGraphSnapshot> snap) noexcept
  {
    const size_t limit = max_bytes_.load (std::memory_order_relaxed);
    if (limit == 0 || snap == nullptr || snap->total_bytes == 0 || snap->total_bytes > limit)
      {
	return false;
      }
    try
      {
	std::unique_lock<std::shared_mutex> lk (meta_mtx_);
	auto existing = snapshot_map_.find (index_id);
	if (existing != snapshot_map_.end () && existing->second != nullptr)
	  {
	    current_bytes_.fetch_sub (existing->second->total_bytes, std::memory_order_relaxed);
	    snapshot_map_.erase (existing);
	  }
	/* Evict other index snapshots if needed to keep total memory within max_bytes_. */
	for (auto it = snapshot_map_.begin ();
	     it != snapshot_map_.end ()
	     && current_bytes_.load (std::memory_order_relaxed) + snap->total_bytes > limit; )
	  {
	    current_bytes_.fetch_sub (it->second->total_bytes, std::memory_order_relaxed);
	    it = snapshot_map_.erase (it);
	  }
	if (current_bytes_.load (std::memory_order_relaxed) + snap->total_bytes > limit)
	  {
	    snapshot_count_.store (snapshot_map_.size (), std::memory_order_release);
	    return false;
	  }
	const size_t added = snap->total_bytes;
	snapshot_map_[index_id] = std::move (snap);
	current_bytes_.fetch_add (added, std::memory_order_relaxed);
	snapshot_count_.store (snapshot_map_.size (), std::memory_order_release);
	return true;
      }
    catch (...)
      {
	return false;
      }
  }

  void VectorGraphCache::add_hits (uint64_t index_id, uint64_t count) noexcept
  {
    if (count > 0)
      {
	shard_stats_[static_cast<size_t> (index_id) & (NUM_SHARDS - 1)].hits.fetch_add (
	  count, std::memory_order_relaxed);
      }
  }

  void VectorGraphCache::put_node (uint64_t index_id, const hnsw_node_record &node) noexcept
  {
    mark_snapshot_dirty_if_present (index_id, node.level, node.node_id);

    const size_t limit = max_bytes_.load (std::memory_order_relaxed);
    if (limit == 0)
      {
	return;
      }

    try
      {
	cached_node_ptr ptr = std::make_shared<hnsw_node_record> (node);
	const size_t entry_bytes = node.approx_memory_bytes () + sizeof (shard_entry);
	cache_node_key key { index_id, node.level, node.node_id };
	const size_t sidx = shard_index (key);
	cache_shard &shard = shards_[sidx];

	std::unique_lock<std::shared_mutex> lk (shard.mtx);
	auto it = shard.map.find (key);
	if (it != shard.map.end ())
	  {
	    current_bytes_.fetch_sub (it->second.bytes, std::memory_order_relaxed);
	    it->second.node = std::move (ptr);
	    it->second.bytes = entry_bytes;
	    if (!it->second.pinned)
	      {
		shard.lru_level0.splice (shard.lru_level0.begin (), shard.lru_level0, it->second.lru_it);
	      }
	    current_bytes_.fetch_add (entry_bytes, std::memory_order_relaxed);
	  }
	else
	  {
	    shard_entry ent;
	    ent.node = std::move (ptr);
	    ent.bytes = entry_bytes;
	    ent.pinned = (node.level >= 1);
	    if (!ent.pinned)
	      {
		shard.lru_level0.push_front (key);
		ent.lru_it = shard.lru_level0.begin ();
	      }
	    shard.map.emplace (key, std::move (ent));
	    current_bytes_.fetch_add (entry_bytes, std::memory_order_relaxed);
	  }

	const size_t shard_budget = (limit >= NUM_SHARDS) ? (limit / NUM_SHARDS) : limit;
	evict_if_needed_locked (sidx, shard_budget);
      }
    catch (...)
      {
	/* Best-effort cache insertion */
      }
  }

  void VectorGraphCache::evict_node (uint64_t index_id, int16_t level, node_id_t node_id) noexcept
  {
    mark_snapshot_dirty_if_present (index_id, level, node_id);

    cache_node_key key { index_id, level, node_id };
    cache_shard &shard = shards_[shard_index (key)];

    std::unique_lock<std::shared_mutex> lk (shard.mtx);
    auto it = shard.map.find (key);
    if (it != shard.map.end ())
      {
	if (!it->second.pinned)
	  {
	    shard.lru_level0.erase (it->second.lru_it);
	  }
	current_bytes_.fetch_sub (it->second.bytes, std::memory_order_relaxed);
	shard.map.erase (it);
      }
  }

  void VectorGraphCache::invalidate_index (uint64_t index_id) noexcept
  {
    {
      std::unique_lock<std::shared_mutex> lk (meta_mtx_);
      meta_map_.erase (index_id);
      epoch_map_[index_id] += 1;
      auto sit = snapshot_map_.find (index_id);
      if (sit != snapshot_map_.end ())
	{
	  if (sit->second != nullptr)
	    {
	      current_bytes_.fetch_sub (sit->second->total_bytes, std::memory_order_relaxed);
	    }
	  snapshot_map_.erase (sit);
	  snapshot_count_.store (snapshot_map_.size (), std::memory_order_release);
	}
    }

    for (size_t i = 0; i < NUM_SHARDS; ++i)
      {
	cache_shard &shard = shards_[i];
	std::unique_lock<std::shared_mutex> lk (shard.mtx);
	for (auto it = shard.map.begin (); it != shard.map.end (); )
	  {
	    if (it->first.index_id == index_id)
	      {
		if (!it->second.pinned)
		  {
		    shard.lru_level0.erase (it->second.lru_it);
		  }
		current_bytes_.fetch_sub (it->second.bytes, std::memory_order_relaxed);
		it = shard.map.erase (it);
	      }
	    else
	      {
		++it;
	      }
	  }
      }
  }

  uint64_t VectorGraphCache::get_index_epoch (uint64_t index_id) const noexcept
  {
    std::shared_lock<std::shared_mutex> lk (meta_mtx_);
    auto it = epoch_map_.find (index_id);
    return (it != epoch_map_.end ()) ? it->second : 0;
  }

  void VectorGraphCache::clear_all () noexcept
  {
    {
      std::unique_lock<std::shared_mutex> lk (meta_mtx_);
      meta_map_.clear ();
      snapshot_map_.clear ();
      snapshot_count_.store (0, std::memory_order_release);
      for (auto &kv : epoch_map_)
	{
	  kv.second += 1;
	}
    }
    for (size_t i = 0; i < NUM_SHARDS; ++i)
      {
	std::unique_lock<std::shared_mutex> lk (shards_[i].mtx);
	shards_[i].map.clear ();
	shards_[i].lru_level0.clear ();
      }
    current_bytes_.store (0, std::memory_order_relaxed);
  }

  void VectorGraphCache::evict_if_needed_locked (size_t sidx, size_t shard_budget) noexcept
  {
    cache_shard &shard = shards_[sidx];
    /* Evict Level 0 nodes first when global budget is exceeded; keep Level >= 1 pinned. */
    while (current_bytes_.load (std::memory_order_relaxed) > max_bytes_.load (std::memory_order_relaxed)
	   && !shard.lru_level0.empty ())
      {
	const cache_node_key victim_key = shard.lru_level0.back ();
	shard.lru_level0.pop_back ();
	auto it = shard.map.find (victim_key);
	if (it != shard.map.end ())
	  {
	    current_bytes_.fetch_sub (it->second.bytes, std::memory_order_relaxed);
	    shard.map.erase (it);
	    shard_stats_[sidx].evictions.fetch_add (1, std::memory_order_relaxed);
	  }
      }
    (void) shard_budget;
  }

  VectorGraphCache::stats_snapshot VectorGraphCache::get_stats () const noexcept
  {
    uint64_t total_hits = 0;
    uint64_t total_misses = disabled_misses_.load (std::memory_order_relaxed);
    uint64_t total_evictions = 0;
    for (size_t i = 0; i < NUM_SHARDS; ++i)
      {
	total_hits += shard_stats_[i].hits.load (std::memory_order_relaxed);
	total_misses += shard_stats_[i].misses.load (std::memory_order_relaxed);
	total_evictions += shard_stats_[i].evictions.load (std::memory_order_relaxed);
      }
    return {
      total_hits,
      total_misses,
      total_evictions,
      current_bytes_.load (std::memory_order_relaxed)
    };
  }

  int vector_graph_cache_init (size_t max_bytes) noexcept
  {
    try
      {
	std::lock_guard<std::mutex> lk (g_cache_init_mtx);
	g_vector_graph_cache = std::make_unique<VectorGraphCache> (max_bytes);
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  void vector_graph_cache_finalize () noexcept
  {
    std::lock_guard<std::mutex> lk (g_cache_init_mtx);
    g_vector_graph_cache.reset ();
  }

  VectorGraphCache *vector_graph_cache_get () noexcept
  {
    return g_vector_graph_cache.get ();
  }

  /* ==================== TxVectorDelta ==================== */

  void TxVectorDelta::record_meta (const vector_index_meta &meta) noexcept
  {
    try
      {
	undo_entry u;
	u.kind = op_kind::META_SET;
	u.index_id = meta.index_id;
	u.level = 0;
	u.node_id = INVALID_NODE_ID;
	auto it = meta_overlay_.find (meta.index_id);
	if (it != meta_overlay_.end ())
	  {
	    u.had_prev = true;
	    u.prev_meta = it->second;
	  }
	else
	  {
	    u.had_prev = false;
	  }
	undo_log_.push_back (std::move (u));
	meta_overlay_[meta.index_id] = meta;
      }
    catch (...)
      {
      }
  }

  void TxVectorDelta::record_node (uint64_t index_id, const hnsw_node_record &node) noexcept
  {
    try
      {
	cache_node_key key { index_id, node.level, node.node_id };
	undo_entry u;
	u.kind = op_kind::NODE_PUT;
	u.index_id = index_id;
	u.level = node.level;
	u.node_id = node.node_id;
	auto it = node_overlay_.find (key);
	if (it != node_overlay_.end ())
	  {
	    u.had_prev = true;
	    u.prev_node = it->second;
	  }
	else
	  {
	    u.had_prev = false;
	  }
	undo_log_.push_back (std::move (u));
	node_overlay_[key] = std::make_shared<hnsw_node_record> (node);
      }
    catch (...)
      {
      }
  }

  void TxVectorDelta::record_delete (uint64_t index_id, node_id_t node_id, int16_t max_level) noexcept
  {
    for (int16_t lv = 0; lv <= max_level; ++lv)
      {
	try
	  {
	    cache_node_key key { index_id, lv, node_id };
	    hnsw_node_record tombstone;
	    auto it = node_overlay_.find (key);
	    if (it != node_overlay_.end () && it->second != nullptr)
	      {
		tombstone = *it->second;
	      }
	    else
	      {
		tombstone.node_id = node_id;
		tombstone.level = lv;
	      }
	    tombstone.is_deleted = true;
	    record_node (index_id, tombstone);
	  }
	catch (...)
	  {
	  }
      }
  }

  bool TxVectorDelta::lookup_meta (uint64_t index_id, vector_index_meta &out_meta) const noexcept
  {
    auto it = meta_overlay_.find (index_id);
    if (it == meta_overlay_.end ())
      {
	return false;
      }
    out_meta = it->second;
    return true;
  }

  cached_node_ptr TxVectorDelta::lookup_node (uint64_t index_id, int16_t level, node_id_t node_id) const noexcept
  {
    cache_node_key key { index_id, level, node_id };
    auto it = node_overlay_.find (key);
    if (it == node_overlay_.end ())
      {
	return nullptr;
      }
    return it->second;
  }

  bool TxVectorDelta::is_deleted (uint64_t index_id, node_id_t node_id) const noexcept
  {
    cached_node_ptr n = lookup_node (index_id, 0, node_id);
    return n != nullptr && n->is_deleted;
  }

  size_t TxVectorDelta::create_savepoint () const noexcept
  {
    return undo_log_.size ();
  }

  void TxVectorDelta::rollback_to_savepoint (size_t sp_mark) noexcept
  {
    while (undo_log_.size () > sp_mark)
      {
	const undo_entry &u = undo_log_.back ();
	if (u.kind == op_kind::META_SET)
	  {
	    if (u.had_prev)
	      {
		meta_overlay_[u.index_id] = u.prev_meta;
	      }
	    else
	      {
		meta_overlay_.erase (u.index_id);
	      }
	  }
	else
	  {
	    cache_node_key key { u.index_id, u.level, u.node_id };
	    if (u.had_prev)
	      {
		node_overlay_[key] = u.prev_node;
	      }
	    else
	      {
		node_overlay_.erase (key);
	      }
	  }
	undo_log_.pop_back ();
      }
  }

  void TxVectorDelta::publish_to_cache (VectorGraphCache *cache) noexcept
  {
    if (cache != nullptr)
      {
	for (const auto &kv : node_overlay_)
	  {
	    if (kv.second != nullptr)
	      {
		if (kv.second->is_deleted && kv.second->vec_bytes.empty () && kv.second->neighbors.empty ())
		  {
		    /* Tombstone-only record: evict stale entry so next read reloads updated AuxTable row */
		    cache->evict_node (kv.first.index_id, kv.first.level, kv.first.node_id);
		  }
		else
		  {
		    cache->put_node (kv.first.index_id, *kv.second);
		  }
	      }
	  }
	for (const auto &kv : meta_overlay_)
	  {
	    vector_index_meta updated = kv.second;
	    updated.version_epoch += 1;
	    cache->put_meta (updated);
	  }
      }
    discard ();
  }

  void TxVectorDelta::discard () noexcept
  {
    meta_overlay_.clear ();
    node_overlay_.clear ();
    undo_log_.clear ();
  }

  bool TxVectorDelta::empty () const noexcept
  {
    return meta_overlay_.empty () && node_overlay_.empty ();
  }

} /* namespace cubvector */
