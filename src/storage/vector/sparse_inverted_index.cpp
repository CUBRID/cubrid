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
 * sparse_inverted_index.cpp - Inverted posting list index & exact DAAT Top-K scoring for SPARSEVEC
 */

#include "sparse_inverted_index.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubvector
{

  SparseInvertedIndex::SparseInvertedIndex (uint32_t max_dim, distance_metric metric) noexcept
    : max_dim_ (max_dim)
    , metric_ (metric)
  {
  }

  void SparseInvertedIndex::clear () noexcept
  {
    std::unique_lock<std::shared_mutex> lk (mu_);
    docs_.clear ();
    postings_.clear ();
  }

  void SparseInvertedIndex::remove_doc_locked (uint64_t oid_u64)
  {
    auto it = docs_.find (oid_u64);
    if (it == docs_.end ())
      {
	return;
      }
    for (uint32_t term_id : it->second.vec.indices)
      {
	auto pit = postings_.find (term_id);
	if (pit == postings_.end ())
	  {
	    continue;
	  }
	auto &plist = pit->second;
	for (size_t i = 0; i < plist.size (); ++i)
	  {
	    if (plist[i].row_oid_u64 == oid_u64)
	      {
		plist[i] = plist.back ();
		plist.pop_back ();
		break;
	      }
	  }
	if (plist.empty ())
	  {
	    postings_.erase (pit);
	  }
      }
    docs_.erase (it);
  }

  void SparseInvertedIndex::upsert_doc_locked (const vec_oid &row_oid, const sparse_vector &sv)
  {
    if (sv.indices.size () != sv.values.size ())
      {
	return;
      }
    const uint64_t oid_u64 = row_oid.pack_u64 ();
    remove_doc_locked (oid_u64);

    sparse_doc_entry entry;
    entry.row_oid = row_oid;
    entry.vec = sv;
    double n2 = 0.0;
    double n1 = 0.0;
    size_t pushed = 0;
    try
      {
	for (size_t i = 0; i < sv.indices.size (); ++i)
	  {
	    const float w = sv.values[i];
	    n2 += static_cast<double> (w) * static_cast<double> (w);
	    n1 += std::fabs (static_cast<double> (w));
	    postings_[sv.indices[i]].push_back ({ oid_u64, w });
	    ++pushed;
	  }
	entry.norm_l2_sq = n2;
	entry.norm_l2 = std::sqrt (n2);
	entry.norm_l1 = n1;
	docs_[oid_u64] = std::move (entry);
      }
    catch (...)
      {
	/* Roll back partially inserted postings so postings_ never holds orphan entries. */
	for (size_t i = 0; i < pushed; ++i)
	  {
	    auto pit = postings_.find (sv.indices[i]);
	    if (pit != postings_.end () && !pit->second.empty () && pit->second.back ().row_oid_u64 == oid_u64)
	      {
		pit->second.pop_back ();
		if (pit->second.empty ())
		  {
		    postings_.erase (pit);
		  }
	      }
	  }
	throw;
      }
  }

  void SparseInvertedIndex::build_from_items (const std::vector<sparse_bulk_item> &items) noexcept
  {
    try
      {
	std::unique_lock<std::shared_mutex> lk (mu_);
	docs_.clear ();
	postings_.clear ();
	docs_.reserve (items.size ());
	for (const auto &it : items)
	  {
	    upsert_doc_locked (it.row_oid, it.vec);
	  }
      }
    catch (...)
      {
      }
  }

  void SparseInvertedIndex::upsert_doc (const vec_oid &row_oid, const sparse_vector &sv) noexcept
  {
    try
      {
	std::unique_lock<std::shared_mutex> lk (mu_);
	upsert_doc_locked (row_oid, sv);
      }
    catch (...)
      {
      }
  }

  void SparseInvertedIndex::remove_doc (const vec_oid &row_oid) noexcept
  {
    try
      {
	std::unique_lock<std::shared_mutex> lk (mu_);
	remove_doc_locked (row_oid.pack_u64 ());
      }
    catch (...)
      {
      }
  }

  void SparseInvertedIndex::search_top_k (
    const sparse_vector &query,
    int32_t k,
    const std::unordered_set<uint64_t> *tx_deleted_oids,
    const std::unordered_map<uint64_t, sparse_vector> *tx_inserted_docs,
    std::vector<std::pair<double, vec_oid>> &out_candidates) const noexcept
  {
    out_candidates.clear ();
    if (k <= 0 || query.indices.size () != query.values.size ())
      {
	return;
      }
    try
      {
	std::shared_lock<std::shared_mutex> lk (mu_);

	/* Compute query norms once. */
	double q_norm_sq = 0.0;
	double q_norm_l1 = 0.0;
	for (float w : query.values)
	  {
	    q_norm_sq += static_cast<double> (w) * static_cast<double> (w);
	    q_norm_l1 += std::fabs (static_cast<double> (w));
	  }
	const double q_norm = std::sqrt (q_norm_sq);

	/* Accumulate exact dot product via inverted posting lists. */
	std::unordered_map<uint64_t, double> acc_dot;
	acc_dot.reserve (256);

	for (size_t i = 0; i < query.indices.size (); ++i)
	  {
	    const uint32_t term_id = query.indices[i];
	    const double qw = static_cast<double> (query.values[i]);
	    auto pit = postings_.find (term_id);
	    if (pit == postings_.end ())
	      {
		continue;
	      }
	    for (const auto &p : pit->second)
	      {
		if (tx_deleted_oids != nullptr && tx_deleted_oids->count (p.row_oid_u64) > 0)
		  {
		    continue;
		  }
		if (tx_inserted_docs != nullptr && tx_inserted_docs->count (p.row_oid_u64) > 0)
		  {
		    continue; /* Scored from latest uncommitted version below */
		  }
		acc_dot[p.row_oid_u64] += qw * static_cast<double> (p.weight);
	      }
	  }

	std::vector<std::pair<double, vec_oid>> scored;
	scored.reserve (acc_dot.size () + (tx_inserted_docs ? tx_inserted_docs->size () : 0) + 16);

	const uint8_t mcode = static_cast<uint8_t> (metric_);

	for (const auto &kv : acc_dot)
	  {
	    auto dit = docs_.find (kv.first);
	    if (dit == docs_.end ())
	      {
		continue;
	      }
	    double dist = 0.0;
	    if (metric_ == distance_metric::NEG_INNER_PRODUCT)
	      {
		dist = (kv.second == 0.0) ? 0.0 : -kv.second;
	      }
	    else if (metric_ == distance_metric::COSINE)
	      {
		const double denom = dit->second.norm_l2 * q_norm;
		if (denom <= 0.0 || !std::isfinite (denom))
		  {
		    dist = 1.0;
		  }
		else
		  {
		    double sim = kv.second / denom;
		    if (sim > 1.0) sim = 1.0;
		    else if (sim < -1.0) sim = -1.0;
		    dist = 1.0 - sim;
		  }
	      }
	    else
	      {
		/* Exact merge-walk distance for L2 / L1 (immune to ||d||^2 + ||q||^2 - 2<d,q> cancellation). */
		dist = compute_sparse_distance (mcode, dit->second.vec, query);
	      }
	    scored.emplace_back (dist, dit->second.row_oid);
	  }

	/* Score uncommitted TxVectorDelta sparse inserts/updates. */
	if (tx_inserted_docs != nullptr)
	  {
	    for (const auto &kv : *tx_inserted_docs)
	      {
		if (tx_deleted_oids != nullptr && tx_deleted_oids->count (kv.first) > 0)
		  {
		    continue;
		  }
		double dist = compute_sparse_distance (mcode, kv.second, query);
		scored.emplace_back (dist, vec_oid::unpack_u64 (kv.first));
	      }
	  }

	/* Check whether zero-overlap documents can enter Top-K:
	 * - COSINE: zero-overlap distance is 1.0 (beats negative-cosine docs or fills < k).
	 * - NEG_INNER_PRODUCT: zero-overlap distance is 0.0 (beats negative-dot docs or fills < k).
	 * - L2 / L1: zero-overlap distance is sqrt(norm_l2_sq + q_norm_sq) / (norm_l1 + q_norm_l1),
	 *   which can strictly beat positive-overlap docs with large mismatched weights! */
	const size_t want_k = static_cast<size_t> (k);
	double kth_dist = std::numeric_limits<double>::infinity ();
	if (scored.size () >= want_k)
	  {
	    std::nth_element (scored.begin (), scored.begin () + (want_k - 1), scored.end (),
			      [] (const std::pair<double, vec_oid> &a, const std::pair<double, vec_oid> &b)
			      { return a.first < b.first; });
	    kth_dist = scored[want_k - 1].first;
	  }

	const bool need_zero_overlap =
	  (scored.size () < want_k)
	  || (metric_ == distance_metric::COSINE && kth_dist > 1.0)
	  || (metric_ == distance_metric::NEG_INNER_PRODUCT && kth_dist > 0.0)
	  || (metric_ == distance_metric::L2)
	  || (metric_ == distance_metric::L1);

	if (need_zero_overlap)
	  {
	    const bool fixed_zero_dist = (metric_ == distance_metric::COSINE
					  || metric_ == distance_metric::NEG_INNER_PRODUCT);
	    const double zero_dist = (metric_ == distance_metric::COSINE) ? 1.0 : 0.0;
	    size_t zero_added = 0;
	    const size_t max_fixed_zero = want_k;

	    for (const auto &kv : docs_)
	      {
		if (acc_dot.count (kv.first) > 0) continue;
		if (tx_deleted_oids != nullptr && tx_deleted_oids->count (kv.first) > 0) continue;
		if (tx_inserted_docs != nullptr && tx_inserted_docs->count (kv.first) > 0) continue;

		if (fixed_zero_dist)
		  {
		    if (zero_added >= max_fixed_zero)
		      {
			break;
		      }
		    scored.emplace_back (zero_dist, kv.second.row_oid);
		    ++zero_added;
		  }
		else if (metric_ == distance_metric::L2)
		  {
		    const double d = std::sqrt (kv.second.norm_l2_sq + q_norm_sq);
		    if (scored.size () < want_k || d < kth_dist)
		      {
			scored.emplace_back (d, kv.second.row_oid);
		      }
		  }
		else
		  {
		    const double d = kv.second.norm_l1 + q_norm_l1;
		    if (scored.size () < want_k || d < kth_dist)
		      {
			scored.emplace_back (d, kv.second.row_oid);
		      }
		  }
	      }
	  }

	const size_t limit = std::min<size_t> (scored.size (), want_k);
	if (limit < scored.size ())
	  {
	    std::partial_sort (scored.begin (), scored.begin () + limit, scored.end (),
			       [] (const std::pair<double, vec_oid> &a, const std::pair<double, vec_oid> &b)
			       { return a.first < b.first; });
	    scored.resize (limit);
	  }
	else
	  {
	    std::sort (scored.begin (), scored.end (),
		       [] (const std::pair<double, vec_oid> &a, const std::pair<double, vec_oid> &b)
		       { return a.first < b.first; });
	  }
	out_candidates = std::move (scored);
      }
    catch (...)
      {
	out_candidates.clear ();
      }
  }

  size_t SparseInvertedIndex::live_doc_count () const noexcept
  {
    std::shared_lock<std::shared_mutex> lk (mu_);
    return docs_.size ();
  }

  size_t SparseInvertedIndex::posting_term_count () const noexcept
  {
    std::shared_lock<std::shared_mutex> lk (mu_);
    return postings_.size ();
  }

} /* namespace cubvector */
