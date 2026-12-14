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
 * vector_pq.cpp - Product Quantization (PQ8) Training, Encoding, ADC LUT & Serialization
 */

#include "vector_pq.hpp"
#include "vector_type.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <random>
#include <thread>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubvector
{

  namespace
  {
    template <typename T>
    inline void
    pq_append_le (std::vector<uint8_t> &out, T val)
    {
      const uint8_t *p = reinterpret_cast<const uint8_t *> (&val);
      out.insert (out.end (), p, p + sizeof (T));
    }

    template <typename T>
    inline bool
    pq_read_le (const uint8_t *data, size_t len, size_t &off, T &out) noexcept
    {
      if (off + sizeof (T) > len)
	{
	  return false;
	}
      std::memcpy (&out, data + off, sizeof (T));
      off += sizeof (T);
      return true;
    }

    inline float
    sub_l2_sq (const float *a, const float *b, uint16_t len) noexcept
    {
      float sum = 0.0f;
      for (uint16_t i = 0; i < len; ++i)
	{
	  float d = a[i] - b[i];
	  sum += d * d;
	}
      return sum;
    }

    inline float
    sub_dot (const float *a, const float *b, uint16_t len) noexcept
    {
      float sum = 0.0f;
      for (uint16_t i = 0; i < len; ++i)
	{
	  sum += a[i] * b[i];
	}
      return sum;
    }

    inline void
    normalize_copy (const float *src, uint16_t dim, std::vector<float> &dst)
    {
      dst.resize (dim);
      double n2 = 0.0;
      for (uint16_t i = 0; i < dim; ++i)
	{
	  double v = static_cast<double> (src[i]);
	  n2 += v * v;
	}
      if (n2 > 0.0)
	{
	  float inv = static_cast<float> (1.0 / std::sqrt (n2));
	  for (uint16_t i = 0; i < dim; ++i)
	    {
	      dst[i] = src[i] * inv;
	    }
	}
      else
	{
	  std::fill (dst.begin (), dst.end (), 0.0f);
	}
    }
  } /* anonymous namespace */

  uint16_t
  PqCodebook::choose_subspaces (uint16_t dim) noexcept
  {
    if (dim == 0)
      {
	return 0;
      }
    if (dim <= 4)
      {
	return dim;
      }
    uint16_t target_sub_dim = 4;
    if (dim >= 1024)
      {
	target_sub_dim = 16; /* 1536D -> 96 subspaces (64x compression) */
      }
    else if (dim >= 256)
      {
	target_sub_dim = 8;  /* 768D -> 96 subspaces, 512D -> 64 subspaces (32x compression) */
      }
    else if (dim >= 32)
      {
	target_sub_dim = 4;  /* 128D -> 32 subspaces (16x compression) */
      }
    else
      {
	target_sub_dim = 2;
      }

    uint16_t m = static_cast<uint16_t> ((dim + target_sub_dim - 1) / target_sub_dim);
    if (m < 1)
      {
	m = 1;
      }
    if (m > dim)
      {
	m = dim;
      }
    return m;
  }

  void
  PqCodebook::init_subspace_layout (uint16_t dim, uint16_t m_sub)
  {
    dim_ = dim;
    m_sub_ = m_sub;
    sub_offsets_.resize (m_sub);
    sub_lens_.resize (m_sub);

    const uint16_t base = static_cast<uint16_t> (dim / m_sub);
    const uint16_t rem = static_cast<uint16_t> (dim % m_sub);
    uint16_t off = 0;
    for (uint16_t s = 0; s < m_sub; ++s)
      {
	const uint16_t len = static_cast<uint16_t> (base + ((s < rem) ? 1 : 0));
	sub_offsets_[s] = off;
	sub_lens_[s] = len;
	off = static_cast<uint16_t> (off + len);
      }
  }

  bool
  PqCodebook::train (const std::vector<const float *> &samples, uint16_t dim,
		     distance_metric metric, int num_threads) noexcept
  {
    try
      {
	if (samples.empty () || dim == 0 || dim > VECTOR_MAX_DIM)
	  {
	    return false;
	  }

	const uint16_t m_sub = choose_subspaces (dim);
	const size_t max_train = std::min<size_t> (samples.size (), 4096);
	const uint16_t k_sub = static_cast<uint16_t> (std::min<size_t> (PQ_MAX_K, max_train));

	/* Validate sample pointers and prepare training matrix BEFORE mutating *this. */
	std::vector<float> train_buf (max_train * dim);
	const bool norm_cos = (metric == distance_metric::COSINE);
	for (size_t i = 0; i < max_train; ++i)
	  {
	    const size_t sidx = (samples.size () > max_train)
				? ((i * samples.size ()) / max_train)
				: i;
	    const float *src = samples[sidx];
	    if (src == nullptr)
	      {
		return false;
	      }
	    float *dst = train_buf.data () + i * dim;
	    if (norm_cos)
	      {
		double n2 = 0.0;
		for (uint16_t d = 0; d < dim; ++d)
		  {
		    double v = static_cast<double> (src[d]);
		    n2 += v * v;
		  }
		float inv = (n2 > 0.0 && std::isfinite (n2)) ? static_cast<float> (1.0 / std::sqrt (n2)) : 0.0f;
		for (uint16_t d = 0; d < dim; ++d)
		  {
		    dst[d] = src[d] * inv;
		  }
	      }
	    else
	      {
		std::memcpy (dst, src, static_cast<size_t> (dim) * sizeof (float));
	      }
	  }

	init_subspace_layout (dim, m_sub);
	k_sub_ = k_sub;
	normalize_for_cosine_ = norm_cos;
	centroids_.assign (static_cast<size_t> (dim_) * k_sub_, 0.0f);

	auto sub_l2_sq_d = [] (const float *a, const float *b, uint16_t len) noexcept -> double
	  {
	    double sum = 0.0;
	    for (uint16_t j = 0; j < len; ++j)
	      {
		double diff = static_cast<double> (a[j]) - static_cast<double> (b[j]);
		sum += diff * diff;
	      }
	    return sum;
	  };

	/* Train each subspace independently in parallel via K-Means++ seeding + Lloyd iterations. */
	std::atomic<uint16_t> next_sub{0};
	std::atomic<bool> worker_failed{false};
	auto worker = [&] () noexcept
	  {
	    try
	      {
		constexpr int LLOYD_ITERS = 12;
		std::vector<double> min_dist_sq (max_train);
		std::vector<uint16_t> assign (max_train);
		std::vector<double> accum;
		std::vector<uint32_t> counts (k_sub_);

		while (!worker_failed.load (std::memory_order_relaxed))
		  {
		    const uint16_t s = next_sub.fetch_add (1, std::memory_order_relaxed);
		    if (s >= m_sub_)
		      {
			break;
		      }
		    const uint16_t soff = sub_offsets_[s];
		    const uint16_t slen = sub_lens_[s];
		    std::mt19937 rng (1337u + static_cast<uint32_t> (s) * 97u);

		    /* 1. K-Means++ initialization */
		    const size_t first_idx = rng () % max_train;
		    std::memcpy (centroid_ptr_mut (s, 0), train_buf.data () + first_idx * dim_ + soff,
				 static_cast<size_t> (slen) * sizeof (float));
		    for (size_t i = 0; i < max_train; ++i)
		      {
			min_dist_sq[i] = sub_l2_sq_d (train_buf.data () + i * dim_ + soff, centroid_ptr (s, 0), slen);
		      }

		    for (uint16_t c = 1; c < k_sub_; ++c)
		      {
			double sum_d = 0.0;
			for (size_t i = 0; i < max_train; ++i)
			  {
			    sum_d += min_dist_sq[i];
			  }
			size_t chosen = c % max_train;
			if (sum_d > 1e-12 && std::isfinite (sum_d))
			  {
			    std::uniform_real_distribution<double> u (0.0, sum_d);
			    double target = u (rng);
			    double acc = 0.0;
			    for (size_t i = 0; i < max_train; ++i)
			      {
				acc += min_dist_sq[i];
				if (acc >= target)
				  {
				    chosen = i;
				    break;
				  }
			      }
			  }
			std::memcpy (centroid_ptr_mut (s, c), train_buf.data () + chosen * dim_ + soff,
				     static_cast<size_t> (slen) * sizeof (float));
			for (size_t i = 0; i < max_train; ++i)
			  {
			    double d = sub_l2_sq_d (train_buf.data () + i * dim_ + soff, centroid_ptr (s, c), slen);
			    if (d < min_dist_sq[i])
			      {
				min_dist_sq[i] = d;
			      }
			  }
		      }

		    /* 2. Lloyd iterations */
		    accum.resize (static_cast<size_t> (k_sub_) * slen);
		    for (int iter = 0; iter < LLOYD_ITERS; ++iter)
		      {
			std::fill (accum.begin (), accum.end (), 0.0);
			std::fill (counts.begin (), counts.end (), 0u);
			bool changed = false;

			for (size_t i = 0; i < max_train; ++i)
			  {
			    const float *x = train_buf.data () + i * dim_ + soff;
			    uint16_t best_c = 0;
			    double best_d = std::numeric_limits<double>::infinity ();
			    for (uint16_t c = 0; c < k_sub_; ++c)
			      {
				double d = sub_l2_sq_d (x, centroid_ptr (s, c), slen);
				if (d < best_d)
				  {
				    best_d = d;
				    best_c = c;
				  }
			      }
			    if (iter == 0 || assign[i] != best_c)
			      {
				changed = true;
			      }
			    assign[i] = best_c;
			    counts[best_c]++;
			    double *ac = accum.data () + static_cast<size_t> (best_c) * slen;
			    for (uint16_t j = 0; j < slen; ++j)
			      {
				ac[j] += static_cast<double> (x[j]);
			      }
			  }

			for (uint16_t c = 0; c < k_sub_; ++c)
			  {
			    float *cp = centroid_ptr_mut (s, c);
			    if (counts[c] > 0)
			      {
				double inv = 1.0 / static_cast<double> (counts[c]);
				const double *ac = accum.data () + static_cast<size_t> (c) * slen;
				for (uint16_t j = 0; j < slen; ++j)
				  {
				    cp[j] = static_cast<float> (ac[j] * inv);
				  }
			      }
			    else
			      {
				/* Re-seed empty cluster to a training point to avoid dead centroids. */
				const size_t ri = rng () % max_train;
				std::memcpy (cp, train_buf.data () + ri * dim_ + soff,
					     static_cast<size_t> (slen) * sizeof (float));
			      }
			  }
			if (!changed && iter > 0)
			  {
			    break;
			  }
		      }
		  }
	      }
	    catch (...)
	      {
		worker_failed.store (true, std::memory_order_relaxed);
	      }
	  };

	const int n_thr = std::max<int> (1, std::min<int> (num_threads, static_cast<int> (m_sub_)));
	if (n_thr <= 1)
	  {
	    worker ();
	  }
	else
	  {
	    std::vector<std::thread> threads;
	    threads.reserve (static_cast<size_t> (n_thr));
	    try
	      {
		for (int t = 0; t < n_thr; ++t)
		  {
		    threads.emplace_back (worker);
		  }
	      }
	    catch (...)
	      {
		worker_failed.store (true, std::memory_order_relaxed);
		for (auto &th : threads)
		  {
		    if (th.joinable ())
		      {
			th.join ();
		      }
		  }
		throw;
	      }
	    for (auto &th : threads)
	      {
		th.join ();
	      }
	  }
	if (worker_failed.load (std::memory_order_relaxed))
	  {
	    dim_ = 0;
	    m_sub_ = 0;
	    k_sub_ = 0;
	    centroids_.clear ();
	    return false;
	  }
	return true;
      }
    catch (...)
      {
	dim_ = 0;
	m_sub_ = 0;
	k_sub_ = 0;
	centroids_.clear ();
	return false;
      }
  }

  void
  PqCodebook::encode (const float *fp32, uint8_t *out_codes) const noexcept
  {
    if (!is_valid () || fp32 == nullptr || out_codes == nullptr)
      {
	return;
      }

    /* Stack buffer for unit-normalization when COSINE metric is used (avoids heap alloc for dim <= 2048). */
    alignas (32) float stack_norm[2048];
    std::vector<float> heap_norm;
    const float *vec = fp32;

    if (normalize_for_cosine_)
      {
	double n2 = 0.0;
	for (uint16_t d = 0; d < dim_; ++d)
	  {
	    double v = static_cast<double> (fp32[d]);
	    n2 += v * v;
	  }
	float inv = (n2 > 0.0) ? static_cast<float> (1.0 / std::sqrt (n2)) : 0.0f;
	float *dst = stack_norm;
	if (dim_ > 2048)
	  {
	    try
	      {
		heap_norm.resize (dim_);
		dst = heap_norm.data ();
	      }
	    catch (...)
	      {
		return;
	      }
	  }
	for (uint16_t d = 0; d < dim_; ++d)
	  {
	    dst[d] = fp32[d] * inv;
	  }
	vec = dst;
      }

    for (uint16_t s = 0; s < m_sub_; ++s)
      {
	const float *x = vec + sub_offsets_[s];
	const uint16_t slen = sub_lens_[s];
	uint16_t best_c = 0;
	float best_d = std::numeric_limits<float>::max ();
	for (uint16_t c = 0; c < k_sub_; ++c)
	  {
	    float d = sub_l2_sq (x, centroid_ptr (s, c), slen);
	    if (d < best_d)
	      {
		best_d = d;
		best_c = c;
	      }
	  }
	out_codes[s] = static_cast<uint8_t> (best_c);
      }
  }

  void
  PqCodebook::decode (const uint8_t *codes, float *out_fp32) const noexcept
  {
    if (!is_valid () || codes == nullptr || out_fp32 == nullptr)
      {
	return;
      }
    for (uint16_t s = 0; s < m_sub_; ++s)
      {
	const uint16_t c = (codes[s] < k_sub_) ? codes[s] : 0;
	std::memcpy (out_fp32 + sub_offsets_[s], centroid_ptr (s, c),
		     static_cast<size_t> (sub_lens_[s]) * sizeof (float));
      }
  }

  void
  PqCodebook::build_adc_lut (distance_metric metric, const float *query_fp32,
			     std::vector<float> &out_lut) const
  {
    out_lut.assign (static_cast<size_t> (m_sub_) * k_sub_, 0.0f);
    if (!is_valid () || query_fp32 == nullptr)
      {
	return;
      }

    std::vector<float> q_norm;
    const float *q = query_fp32;
    bool q_is_zero = false;
    if (metric == distance_metric::COSINE || normalize_for_cosine_)
      {
	normalize_copy (query_fp32, dim_, q_norm);
	double qn2 = 0.0;
	for (uint16_t d = 0; d < dim_; ++d)
	  {
	    qn2 += static_cast<double> (q_norm[d]) * static_cast<double> (q_norm[d]);
	  }
	q_is_zero = (qn2 == 0.0);
	q = q_norm.data ();
      }

    for (uint16_t s = 0; s < m_sub_; ++s)
      {
	const float *qs = q + sub_offsets_[s];
	const uint16_t slen = sub_lens_[s];
	float *row = out_lut.data () + static_cast<size_t> (s) * k_sub_;
	if (metric == distance_metric::NEG_INNER_PRODUCT)
	  {
	    for (uint16_t c = 0; c < k_sub_; ++c)
	      {
		row[c] = -sub_dot (qs, centroid_ptr (s, c), slen);
	      }
	  }
	else if (metric == distance_metric::L1)
	  {
	    for (uint16_t c = 0; c < k_sub_; ++c)
	      {
		const float *cp = centroid_ptr (s, c);
		float acc = 0.0f;
		for (uint16_t j = 0; j < slen; ++j)
		  {
		    acc += std::fabs (qs[j] - cp[j]);
		  }
		row[c] = acc;
	      }
	  }
	else if (metric == distance_metric::COSINE)
	  {
	    if (q_is_zero)
	      {
		/* Cosine distance with a zero query is identically 1.0 across all subspaces. */
		const float per_sub = 2.0f / static_cast<float> (m_sub_);
		for (uint16_t c = 0; c < k_sub_; ++c)
		  {
		    row[c] = per_sub;
		  }
	      }
	    else
	      {
		for (uint16_t c = 0; c < k_sub_; ++c)
		  {
		    row[c] = sub_l2_sq (qs, centroid_ptr (s, c), slen);
		  }
	      }
	  }
	else
	  {
	    for (uint16_t c = 0; c < k_sub_; ++c)
	      {
		row[c] = sub_l2_sq (qs, centroid_ptr (s, c), slen);
	      }
	  }
      }
  }

  float
  PqCodebook::adc_distance (distance_metric metric, const float *lut,
			    const uint8_t *codes) const noexcept
  {
    if (lut == nullptr || codes == nullptr || m_sub_ == 0 || k_sub_ == 0)
      {
	return 1e9f;
      }

    float sum = 0.0f;
    uint16_t s = 0;
    const size_t k = static_cast<size_t> (k_sub_);
    if (k_sub_ == PQ_MAX_K)
      {
	/* k_sub_ == 256: every uint8_t code is guaranteed in [0, 255]. */
	for (; s + 4 <= m_sub_; s = static_cast<uint16_t> (s + 4))
	  {
	    sum += lut[(s + 0) * k + codes[s + 0]]
		   + lut[(s + 1) * k + codes[s + 1]]
		   + lut[(s + 2) * k + codes[s + 2]]
		   + lut[(s + 3) * k + codes[s + 3]];
	  }
	for (; s < m_sub_; ++s)
	  {
	    sum += lut[s * k + codes[s]];
	  }
      }
    else
      {
	for (; s < m_sub_; ++s)
	  {
	    const size_t c = (codes[s] < k_sub_) ? static_cast<size_t> (codes[s]) : 0u;
	    sum += lut[s * k + c];
	  }
      }

    if (metric == distance_metric::L2)
      {
	return (sum > 0.0f) ? std::sqrt (sum) : 0.0f;
      }
    if (metric == distance_metric::COSINE)
      {
	/* For unit vectors: ||a - b||^2 = 2 * (1 - cos(a, b)) */
	return 0.5f * sum;
      }
    return sum; /* NEG_INNER_PRODUCT, L1, or L2-based approximation */
  }

  float
  PqCodebook::symmetric_distance (distance_metric metric, const uint8_t *codes_a,
				  const uint8_t *codes_b) const noexcept
  {
    if (!is_valid () || codes_a == nullptr || codes_b == nullptr)
      {
	return 1e9f;
      }

    float sum = 0.0f;
    if (metric == distance_metric::NEG_INNER_PRODUCT)
      {
	for (uint16_t s = 0; s < m_sub_; ++s)
	  {
	    const uint16_t ca = (codes_a[s] < k_sub_) ? codes_a[s] : 0;
	    const uint16_t cb = (codes_b[s] < k_sub_) ? codes_b[s] : 0;
	    sum -= sub_dot (centroid_ptr (s, ca), centroid_ptr (s, cb), sub_lens_[s]);
	  }
	return (sum == 0.0f) ? 0.0f : sum;
      }
    if (metric == distance_metric::L1)
      {
	for (uint16_t s = 0; s < m_sub_; ++s)
	  {
	    const uint16_t ca = (codes_a[s] < k_sub_) ? codes_a[s] : 0;
	    const uint16_t cb = (codes_b[s] < k_sub_) ? codes_b[s] : 0;
	    if (ca != cb)
	      {
		const float *pa = centroid_ptr (s, ca);
		const float *pb = centroid_ptr (s, cb);
		for (uint16_t j = 0; j < sub_lens_[s]; ++j)
		  {
		    sum += std::fabs (pa[j] - pb[j]);
		  }
	      }
	  }
	return sum;
      }

    for (uint16_t s = 0; s < m_sub_; ++s)
      {
	const uint16_t ca = (codes_a[s] < k_sub_) ? codes_a[s] : 0;
	const uint16_t cb = (codes_b[s] < k_sub_) ? codes_b[s] : 0;
	if (ca != cb)
	  {
	    sum += sub_l2_sq (centroid_ptr (s, ca), centroid_ptr (s, cb), sub_lens_[s]);
	  }
      }
    if (metric == distance_metric::L2)
      {
	return (sum > 0.0f) ? std::sqrt (sum) : 0.0f;
      }
    if (metric == distance_metric::COSINE)
      {
	return 0.5f * sum;
      }
    return sum;
  }

  void
  PqCodebook::serialize (std::vector<uint8_t> &out) const
  {
    out.clear ();
    if (!is_valid ())
      {
	return;
      }
    const size_t n_floats = centroids_.size ();
    bool fits_fp16 = true;
    for (size_t i = 0; i < n_floats; ++i)
      {
	if (!std::isfinite (centroids_[i]) || std::fabs (centroids_[i]) > 60000.0f)
	  {
	    fits_fp16 = false;
	    break;
	  }
      }
    const uint8_t ver = fits_fp16 ? 1u : 2u;
    out.reserve (16 + n_floats * (fits_fp16 ? sizeof (uint16_t) : sizeof (float)));
    pq_append_le<uint32_t> (out, PQ_MAGIC);
    pq_append_le<uint16_t> (out, dim_);
    pq_append_le<uint16_t> (out, m_sub_);
    pq_append_le<uint16_t> (out, k_sub_);
    pq_append_le<uint8_t> (out, normalize_for_cosine_ ? 1u : 0u);
    pq_append_le<uint8_t> (out, ver); /* 1=FP16 centroids, 2=exact FP32 centroids */
    if (ver == 1u)
      {
	for (size_t i = 0; i < n_floats; ++i)
	  {
	    pq_append_le<uint16_t> (out, fp32_to_fp16 (centroids_[i]));
	  }
      }
    else
      {
	for (size_t i = 0; i < n_floats; ++i)
	  {
	    pq_append_le<float> (out, centroids_[i]);
	  }
      }
  }

  bool
  PqCodebook::deserialize (const uint8_t *data, size_t len) noexcept
  {
    try
      {
	size_t off = 0;
	uint32_t magic = 0;
	uint16_t dim = 0, m_sub = 0, k_sub = 0;
	uint8_t norm_flag = 0, ver = 0;

	if (!pq_read_le (data, len, off, magic) || magic != PQ_MAGIC
	    || !pq_read_le (data, len, off, dim)
	    || !pq_read_le (data, len, off, m_sub)
	    || !pq_read_le (data, len, off, k_sub)
	    || !pq_read_le (data, len, off, norm_flag)
	    || !pq_read_le (data, len, off, ver)
	    || dim == 0 || dim > VECTOR_MAX_DIM || m_sub == 0 || m_sub > dim
	    || k_sub == 0 || k_sub > PQ_MAX_K || (ver != 1u && ver != 2u))
	  {
	    return false;
	  }

	const size_t n_floats = static_cast<size_t> (dim) * k_sub;
	const size_t elem_sz = (ver == 1u) ? sizeof (uint16_t) : sizeof (float);
	if (off + n_floats * elem_sz != len)
	  {
	    return false;
	  }

	std::vector<float> tmp (n_floats);
	if (ver == 1u)
	  {
	    for (size_t i = 0; i < n_floats; ++i)
	      {
		uint16_t h = 0;
		(void) pq_read_le (data, len, off, h);
		float v = fp16_to_fp32 (h);
		if (!std::isfinite (v))
		  {
		    return false;
		  }
		tmp[i] = v;
	      }
	  }
	else
	  {
	    for (size_t i = 0; i < n_floats; ++i)
	      {
		float v = 0.0f;
		(void) pq_read_le (data, len, off, v);
		if (!std::isfinite (v))
		  {
		    return false;
		  }
		tmp[i] = v;
	      }
	  }

	init_subspace_layout (dim, m_sub);
	k_sub_ = k_sub;
	normalize_for_cosine_ = (norm_flag != 0);
	centroids_ = std::move (tmp);
	return true;
      }
    catch (...)
      {
	return false;
      }
  }

} /* namespace cubvector */
