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
 * hnsw_engine.cpp - HNSW insert, delete, parallel bulk build, and Iterative Scan
 */

#include "hnsw_engine.hpp"

#include "error_code.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubvector
{

  static int16_t sample_hnsw_level (uint16_t m, uint64_t seed_hint) noexcept
  {
    /* Fast thread-local PRNG seeded without std::random_device (never throws in noexcept)
     * and without re-seeding MT19937 per node. */
    static std::atomic<uint64_t> g_seed_counter {0xC0B1D1159E3779B9ULL};
    thread_local std::mt19937_64 rng (g_seed_counter.fetch_add (0x9E3779B97F4A7C15ULL, std::memory_order_relaxed)
				      ^ seed_hint);
    std::uniform_real_distribution<double> dist (1e-9, 1.0);
    double ml = 1.0 / std::log (static_cast<double> (std::max<uint16_t> (m, 2)));
    int16_t lv = static_cast<int16_t> (-std::log (dist (rng)) * ml);
    return (lv > 16) ? 16 : lv;
  }

  static float eval_raw_pair_dist (const vector_index_meta &meta,
				   const uint8_t *a_ptr, size_t a_len, float a_qmin, float a_qscale,
				   const uint8_t *b_ptr, size_t b_len, float b_qmin, float b_qscale) noexcept
  {
    const distance_metric metric = meta.metric;
    const uint8_t quantization = meta.quantization;
    const uint16_t dim = meta.dim;

    if (quantization == static_cast<uint8_t> (elem_type::PQ8)
	&& meta.pq_codebook != nullptr && meta.pq_codebook->is_valid ()
	&& a_len == meta.pq_codebook->code_byte_size ()
	&& b_len == meta.pq_codebook->code_byte_size ())
      {
	return meta.pq_codebook->symmetric_distance (metric, a_ptr, b_ptr);
      }
    if (quantization == static_cast<uint8_t> (elem_type::INT8))
      {
	if (a_len < dim || b_len < dim)
	  {
	    return 1e9f;
	  }
	return compute_distance_int8 (metric,
				      reinterpret_cast<const int8_t *> (a_ptr), a_qmin, a_qscale,
				      reinterpret_cast<const int8_t *> (b_ptr), b_qmin, b_qscale,
				      dim);
      }
    if (quantization == static_cast<uint8_t> (elem_type::BQ1))
      {
	const size_t need = bq1_payload_byte_size (dim);
	if (a_len < need || b_len < need)
	  {
	    return 1e9f;
	  }
	return compute_distance_bq1 (metric, a_ptr, b_ptr, dim);
      }
    if (quantization == static_cast<uint8_t> (elem_type::FP16))
      {
	if (a_len < static_cast<size_t> (dim) * sizeof (uint16_t)
	    || b_len < static_cast<size_t> (dim) * sizeof (uint16_t))
	  {
	    return 1e9f;
	  }
	return compute_distance_fp16 (metric,
				      reinterpret_cast<const uint16_t *> (a_ptr),
				      reinterpret_cast<const uint16_t *> (b_ptr),
				      dim);
      }
    if (a_len < static_cast<size_t> (dim) * sizeof (float)
	|| b_len < static_cast<size_t> (dim) * sizeof (float))
      {
	return 1e9f;
      }
    return static_cast<float> (compute_distance_fp32 (metric,
			       reinterpret_cast<const float *> (a_ptr),
			       reinterpret_cast<const float *> (b_ptr),
			       dim));
  }

  static float eval_node_pair_dist (const vector_index_meta &meta,
				    const hnsw_node_record &a, const hnsw_node_record &b) noexcept
  {
    return eval_raw_pair_dist (meta,
			       a.vec_bytes.data (), a.vec_bytes.size (), a.q_min, a.q_scale,
			       b.vec_bytes.data (), b.vec_bytes.size (), b.q_min, b.q_scale);
  }

  /* Fast precomputed SIMD distance between two clean nodes inside FlatGraphSnapshot (Phase 5-A). */
  static float eval_snap_pair_dist (const vector_index_meta &meta, const FlatGraphSnapshot &snap,
				    node_id_t id_a, node_id_t id_b) noexcept
  {
    const size_t ia = static_cast<size_t> (id_a);
    const size_t ib = static_cast<size_t> (id_b);
    const uint8_t *va = snap.l0_vec_ptr (id_a);
    const uint8_t *vb = snap.l0_vec_ptr (id_b);
    const size_t vlen = static_cast<size_t> (snap.vec_bytes_len);
    const uint16_t dim = meta.dim;
    const uint8_t q = meta.quantization;
    const simd_ops &simd = get_simd_ops ();

    if (q == static_cast<uint8_t> (elem_type::INT8) && vlen >= dim
	&& (meta.metric == distance_metric::COSINE || meta.metric == distance_metric::L2
	    || meta.metric == distance_metric::NEG_INNER_PRODUCT)
	&& snap.l0_cb.size () > ia && snap.l0_cb.size () > ib
	&& snap.l0_sum_b.size () > ia && snap.l0_sum_b.size () > ib
	&& snap.l0_qscales.size () > ia && snap.l0_qscales.size () > ib)
      {
	const int32_t idot = simd.dot_i8_i8 (reinterpret_cast<const int8_t *> (va),
					     reinterpret_cast<const int8_t *> (vb), dim);
	const double ca = static_cast<double> (snap.l0_cb[ia]);
	const double sa = static_cast<double> (snap.l0_qscales[ia]);
	const double cb = static_cast<double> (snap.l0_cb[ib]);
	const double sb = static_cast<double> (snap.l0_qscales[ib]);
	const double dot = static_cast<double> (dim) * ca * cb
			   + ca * sb * static_cast<double> (snap.l0_sum_b[ib])
			   + sa * cb * static_cast<double> (snap.l0_sum_b[ia])
			   + sa * sb * static_cast<double> (idot);
	if (meta.metric == distance_metric::COSINE
	    && snap.l0_norm_inv.size () > ia && snap.l0_norm_inv.size () > ib)
	  {
	    const float na = snap.l0_norm_inv[ia];
	    const float nb = snap.l0_norm_inv[ib];
	    if (na != 0.0f && nb != 0.0f && std::isfinite (dot))
	      {
		double sim = dot * static_cast<double> (na) * static_cast<double> (nb);
		if (std::isfinite (sim))
		  {
		    if (sim > 1.0)
		      {
			sim = 1.0;
		      }
		    else if (sim < -1.0)
		      {
			sim = -1.0;
		      }
		    return static_cast<float> (1.0 - sim);
		  }
	      }
	  }
	else if (meta.metric == distance_metric::L2
		 && snap.l0_norm_sq.size () > ia && snap.l0_norm_sq.size () > ib)
	  {
	    const float na_sq = snap.l0_norm_sq[ia];
	    const float nb_sq = snap.l0_norm_sq[ib];
	    if (std::isfinite (dot) && std::isfinite (na_sq) && std::isfinite (nb_sq))
	      {
		const double l2_sq = static_cast<double> (na_sq) + static_cast<double> (nb_sq) - 2.0 * dot;
		return (l2_sq > 0.0) ? static_cast<float> (std::sqrt (l2_sq)) : 0.0f;
	      }
	  }
	else if (meta.metric == distance_metric::NEG_INNER_PRODUCT && std::isfinite (dot))
	  {
	    return static_cast<float> (-dot);
	  }
      }
    else if (q == static_cast<uint8_t> (elem_type::FP16)
	     && vlen >= static_cast<size_t> (dim) * sizeof (uint16_t)
	     && meta.metric == distance_metric::COSINE && simd.neg_ip_fp16 != nullptr
	     && snap.l0_norm_inv.size () > ia && snap.l0_norm_inv.size () > ib)
      {
	const float na = snap.l0_norm_inv[ia];
	const float nb = snap.l0_norm_inv[ib];
	if (na != 0.0f && nb != 0.0f)
	  {
	    const float dot = -simd.neg_ip_fp16 (reinterpret_cast<const uint16_t *> (va),
						 reinterpret_cast<const uint16_t *> (vb), dim);
	    if (std::isfinite (dot))
	      {
		double sim = static_cast<double> (dot) * static_cast<double> (na) * static_cast<double> (nb);
		if (std::isfinite (sim))
		  {
		    if (sim > 1.0)
		      {
			sim = 1.0;
		      }
		    else if (sim < -1.0)
		      {
			sim = -1.0;
		      }
		    return static_cast<float> (1.0 - sim);
		  }
	      }
	  }
      }
    else if (q == static_cast<uint8_t> (elem_type::FP32)
	     && vlen >= static_cast<size_t> (dim) * sizeof (float)
	     && meta.metric == distance_metric::COSINE
	     && snap.l0_norm_inv.size () > ia && snap.l0_norm_inv.size () > ib)
      {
	const float na = snap.l0_norm_inv[ia];
	const float nb = snap.l0_norm_inv[ib];
	if (na != 0.0f && nb != 0.0f)
	  {
	    const float dot = -simd.neg_ip_fp32 (reinterpret_cast<const float *> (va),
						 reinterpret_cast<const float *> (vb), dim);
	    if (std::isfinite (dot))
	      {
		double sim = static_cast<double> (dot) * static_cast<double> (na) * static_cast<double> (nb);
		if (std::isfinite (sim))
		  {
		    if (sim > 1.0)
		      {
			sim = 1.0;
		      }
		    else if (sim < -1.0)
		      {
			sim = -1.0;
		      }
		    return static_cast<float> (1.0 - sim);
		  }
	      }
	  }
      }

    const float qa_min = (snap.l0_qmins.size () > ia) ? snap.l0_qmins[ia] : 0.0f;
    const float qa_sc = (snap.l0_qscales.size () > ia) ? snap.l0_qscales[ia] : 0.0f;
    const float qb_min = (snap.l0_qmins.size () > ib) ? snap.l0_qmins[ib] : 0.0f;
    const float qb_sc = (snap.l0_qscales.size () > ib) ? snap.l0_qscales[ib] : 0.0f;
    return eval_raw_pair_dist (meta, va, vlen, qa_min, qa_sc, vb, vlen, qb_min, qb_sc);
  }

  /* Precomputed anchor context for 1x & 4x SIMD distance from a newly inserted L0 node
   * against clean FlatGraphSnapshot nodes during incremental INSERT/UPDATE (Phase 5-A). */
  struct SnapAnchorDistCtx
  {
    const vector_index_meta &meta;
    const hnsw_node_record &anchor;
    bool is_int8 = false;
    bool is_fp16 = false;
    bool is_fp32 = false;
    bool is_dot_metric = false;
    int32_t sum_a = 0;
    double ca = 0.0;
    double sa = 0.0;
    float norm_inv_a = 0.0f;
    float norm_sq_a = std::numeric_limits<float>::infinity ();

    SnapAnchorDistCtx (const vector_index_meta &m, const hnsw_node_record &a) noexcept
      : meta (m), anchor (a)
    {
      is_int8 = (meta.quantization == static_cast<uint8_t> (elem_type::INT8));
      is_fp16 = (meta.quantization == static_cast<uint8_t> (elem_type::FP16));
      is_fp32 = (meta.quantization == static_cast<uint8_t> (elem_type::FP32));
      is_dot_metric = (meta.metric == distance_metric::COSINE
		       || meta.metric == distance_metric::L2
		       || meta.metric == distance_metric::NEG_INNER_PRODUCT);
      const uint16_t dim = meta.dim;
      if (is_int8 && is_dot_metric && anchor.vec_bytes.size () >= dim)
	{
	  const int8_t *v = reinterpret_cast<const int8_t *> (anchor.vec_bytes.data ());
	  const double qmin = static_cast<double> (anchor.q_min);
	  sa = static_cast<double> (anchor.q_scale);
	  ca = qmin + 127.0 * sa;
	  int32_t s = 0;
	  double nsq = 0.0;
	  for (uint16_t d = 0; d < dim; ++d)
	    {
	      const int32_t qv = static_cast<int32_t> (v[d]);
	      s += qv;
	      if (meta.metric == distance_metric::COSINE || meta.metric == distance_metric::L2)
		{
		  const double r = ca + sa * static_cast<double> (qv);
		  nsq += r * r;
		}
	    }
	  sum_a = s;
	  if (meta.metric == distance_metric::COSINE && nsq > 0.0 && std::isfinite (nsq))
	    {
	      const float ninv = static_cast<float> (1.0 / std::sqrt (nsq));
	      norm_inv_a = std::isfinite (ninv) ? ninv : 0.0f;
	    }
	  if (meta.metric == distance_metric::L2)
	    {
	      norm_sq_a = static_cast<float> (nsq);
	    }
	}
      else if (is_fp16 && meta.metric == distance_metric::COSINE
	       && anchor.vec_bytes.size () >= static_cast<size_t> (dim) * sizeof (uint16_t))
	{
	  const uint16_t *v = reinterpret_cast<const uint16_t *> (anchor.vec_bytes.data ());
	  double nsq = 0.0;
	  for (uint16_t d = 0; d < dim; ++d)
	    {
	      const double r = static_cast<double> (fp16_to_fp32 (v[d]));
	      nsq += r * r;
	    }
	  if (nsq > 0.0 && std::isfinite (nsq))
	    {
	      const float ninv = static_cast<float> (1.0 / std::sqrt (nsq));
	      norm_inv_a = std::isfinite (ninv) ? ninv : 0.0f;
	    }
	}
      else if (is_fp32 && meta.metric == distance_metric::COSINE
	       && anchor.vec_bytes.size () >= static_cast<size_t> (dim) * sizeof (float))
	{
	  const float *v = reinterpret_cast<const float *> (anchor.vec_bytes.data ());
	  double nsq = 0.0;
	  for (uint16_t d = 0; d < dim; ++d)
	    {
	      const double r = static_cast<double> (v[d]);
	      nsq += r * r;
	    }
	  if (nsq > 0.0 && std::isfinite (nsq))
	    {
	      const float ninv = static_cast<float> (1.0 / std::sqrt (nsq));
	      norm_inv_a = std::isfinite (ninv) ? ninv : 0.0f;
	    }
	}
    }

    float dist_1x (const FlatGraphSnapshot &snap, node_id_t id_b) const noexcept
    {
      const size_t ib = static_cast<size_t> (id_b);
      const uint8_t *vb = snap.l0_vec_ptr (id_b);
      const size_t vlen = static_cast<size_t> (snap.vec_bytes_len);
      const uint16_t dim = meta.dim;
      const simd_ops &simd = get_simd_ops ();

      if (is_int8 && is_dot_metric && anchor.vec_bytes.size () >= dim && vlen >= dim
	  && snap.l0_cb.size () > ib && snap.l0_sum_b.size () > ib && snap.l0_qscales.size () > ib)
	{
	  const int32_t idot = simd.dot_i8_i8 (reinterpret_cast<const int8_t *> (anchor.vec_bytes.data ()),
					       reinterpret_cast<const int8_t *> (vb), dim);
	  const double cb = static_cast<double> (snap.l0_cb[ib]);
	  const double sb = static_cast<double> (snap.l0_qscales[ib]);
	  const double dot = static_cast<double> (dim) * ca * cb
			     + ca * sb * static_cast<double> (snap.l0_sum_b[ib])
			     + sa * cb * static_cast<double> (sum_a)
			     + sa * sb * static_cast<double> (idot);
	  if (meta.metric == distance_metric::COSINE && snap.l0_norm_inv.size () > ib)
	    {
	      const float nb = snap.l0_norm_inv[ib];
	      if (norm_inv_a != 0.0f && nb != 0.0f && std::isfinite (dot))
		{
		  double sim = dot * static_cast<double> (norm_inv_a) * static_cast<double> (nb);
		  if (std::isfinite (sim))
		    {
		      if (sim > 1.0)
			{
			  sim = 1.0;
			}
		      else if (sim < -1.0)
			{
			  sim = -1.0;
			}
		      return static_cast<float> (1.0 - sim);
		    }
		}
	    }
	  else if (meta.metric == distance_metric::L2 && snap.l0_norm_sq.size () > ib)
	    {
	      const float nb_sq = snap.l0_norm_sq[ib];
	      if (std::isfinite (dot) && std::isfinite (norm_sq_a) && std::isfinite (nb_sq))
		{
		  const double l2_sq = static_cast<double> (norm_sq_a) + static_cast<double> (nb_sq) - 2.0 * dot;
		  return (l2_sq > 0.0) ? static_cast<float> (std::sqrt (l2_sq)) : 0.0f;
		}
	    }
	  else if (meta.metric == distance_metric::NEG_INNER_PRODUCT && std::isfinite (dot))
	    {
	      return static_cast<float> (-dot);
	    }
	}
      else if (is_fp16 && meta.metric == distance_metric::COSINE && simd.neg_ip_fp16 != nullptr
	       && anchor.vec_bytes.size () >= static_cast<size_t> (dim) * sizeof (uint16_t)
	       && vlen >= static_cast<size_t> (dim) * sizeof (uint16_t)
	       && snap.l0_norm_inv.size () > ib && norm_inv_a != 0.0f && snap.l0_norm_inv[ib] != 0.0f)
	{
	  const float dot = -simd.neg_ip_fp16 (reinterpret_cast<const uint16_t *> (anchor.vec_bytes.data ()),
					       reinterpret_cast<const uint16_t *> (vb), dim);
	  if (std::isfinite (dot))
	    {
	      double sim = static_cast<double> (dot) * static_cast<double> (norm_inv_a)
			   * static_cast<double> (snap.l0_norm_inv[ib]);
	      if (std::isfinite (sim))
		{
		  if (sim > 1.0)
		    {
		      sim = 1.0;
		    }
		  else if (sim < -1.0)
		    {
		      sim = -1.0;
		    }
		  return static_cast<float> (1.0 - sim);
		}
	    }
	}
      else if (is_fp32 && meta.metric == distance_metric::COSINE
	       && anchor.vec_bytes.size () >= static_cast<size_t> (dim) * sizeof (float)
	       && vlen >= static_cast<size_t> (dim) * sizeof (float)
	       && snap.l0_norm_inv.size () > ib && norm_inv_a != 0.0f && snap.l0_norm_inv[ib] != 0.0f)
	{
	  const float dot = -simd.neg_ip_fp32 (reinterpret_cast<const float *> (anchor.vec_bytes.data ()),
					       reinterpret_cast<const float *> (vb), dim);
	  if (std::isfinite (dot))
	    {
	      double sim = static_cast<double> (dot) * static_cast<double> (norm_inv_a)
			   * static_cast<double> (snap.l0_norm_inv[ib]);
	      if (std::isfinite (sim))
		{
		  if (sim > 1.0)
		    {
		      sim = 1.0;
		    }
		  else if (sim < -1.0)
		    {
		      sim = -1.0;
		    }
		  return static_cast<float> (1.0 - sim);
		}
	    }
	}

      const float qb_min = (snap.l0_qmins.size () > ib) ? snap.l0_qmins[ib] : 0.0f;
      const float qb_sc = (snap.l0_qscales.size () > ib) ? snap.l0_qscales[ib] : 0.0f;
      return eval_raw_pair_dist (meta, anchor.vec_bytes.data (), anchor.vec_bytes.size (),
				 anchor.q_min, anchor.q_scale, vb, vlen, qb_min, qb_sc);
    }

    void dist_4x (const FlatGraphSnapshot &snap, const node_id_t ids[4], float out[4]) const noexcept
    {
      const uint16_t dim = meta.dim;
      const size_t vlen = static_cast<size_t> (snap.vec_bytes_len);
      const simd_ops &simd = get_simd_ops ();

      if (is_int8 && is_dot_metric && anchor.vec_bytes.size () >= dim && vlen >= dim
	  && !snap.l0_cb.empty () && !snap.l0_sum_b.empty () && !snap.l0_qscales.empty ())
	{
	  int32_t idots[4];
	  simd.dot_i8_i8_4x (reinterpret_cast<const int8_t *> (anchor.vec_bytes.data ()),
			     reinterpret_cast<const int8_t *> (snap.l0_vec_ptr (ids[0])),
			     reinterpret_cast<const int8_t *> (snap.l0_vec_ptr (ids[1])),
			     reinterpret_cast<const int8_t *> (snap.l0_vec_ptr (ids[2])),
			     reinterpret_cast<const int8_t *> (snap.l0_vec_ptr (ids[3])),
			     dim, idots);
	  for (int k = 0; k < 4; ++k)
	    {
	      const size_t ib = static_cast<size_t> (ids[k]);
	      const double cb = static_cast<double> (snap.l0_cb[ib]);
	      const double sb = static_cast<double> (snap.l0_qscales[ib]);
	      const double dot = static_cast<double> (dim) * ca * cb
				 + ca * sb * static_cast<double> (snap.l0_sum_b[ib])
				 + sa * cb * static_cast<double> (sum_a)
				 + sa * sb * static_cast<double> (idots[k]);
	      if (meta.metric == distance_metric::COSINE && snap.l0_norm_inv.size () > ib)
		{
		  const float nb = snap.l0_norm_inv[ib];
		  if (norm_inv_a == 0.0f || nb == 0.0f || !std::isfinite (dot))
		    {
		      out[k] = dist_1x (snap, ids[k]);
		      continue;
		    }
		  double sim = dot * static_cast<double> (norm_inv_a) * static_cast<double> (nb);
		  if (!std::isfinite (sim))
		    {
		      out[k] = dist_1x (snap, ids[k]);
		      continue;
		    }
		  if (sim > 1.0)
		    {
		      sim = 1.0;
		    }
		  else if (sim < -1.0)
		    {
		      sim = -1.0;
		    }
		  out[k] = static_cast<float> (1.0 - sim);
		}
	      else if (meta.metric == distance_metric::L2 && snap.l0_norm_sq.size () > ib)
		{
		  const float nb_sq = snap.l0_norm_sq[ib];
		  if (!std::isfinite (dot) || !std::isfinite (norm_sq_a) || !std::isfinite (nb_sq))
		    {
		      out[k] = dist_1x (snap, ids[k]);
		      continue;
		    }
		  const double l2_sq = static_cast<double> (norm_sq_a) + static_cast<double> (nb_sq) - 2.0 * dot;
		  out[k] = (l2_sq > 0.0) ? static_cast<float> (std::sqrt (l2_sq)) : 0.0f;
		}
	      else
		{
		  out[k] = std::isfinite (dot) ? static_cast<float> (-dot) : dist_1x (snap, ids[k]);
		}
	    }
	  return;
	}

      if (is_fp16 && is_dot_metric && anchor.vec_bytes.size () >= static_cast<size_t> (dim) * sizeof (uint16_t)
	  && vlen >= static_cast<size_t> (dim) * sizeof (uint16_t))
	{
	  const uint16_t *va = reinterpret_cast<const uint16_t *> (anchor.vec_bytes.data ());
	  const uint16_t *b0 = reinterpret_cast<const uint16_t *> (snap.l0_vec_ptr (ids[0]));
	  const uint16_t *b1 = reinterpret_cast<const uint16_t *> (snap.l0_vec_ptr (ids[1]));
	  const uint16_t *b2 = reinterpret_cast<const uint16_t *> (snap.l0_vec_ptr (ids[2]));
	  const uint16_t *b3 = reinterpret_cast<const uint16_t *> (snap.l0_vec_ptr (ids[3]));
	  if (meta.metric == distance_metric::L2 && simd.l2_sq_fp16_4x != nullptr)
	    {
	      float sq[4];
	      simd.l2_sq_fp16_4x (va, b0, b1, b2, b3, dim, sq);
	      for (int k = 0; k < 4; ++k)
		{
		  out[k] = (sq[k] > 0.0f && std::isfinite (sq[k])) ? std::sqrt (sq[k]) : dist_1x (snap, ids[k]);
		}
	      return;
	    }
	  if ((meta.metric == distance_metric::COSINE || meta.metric == distance_metric::NEG_INNER_PRODUCT)
	      && simd.dot_fp16_4x != nullptr)
	    {
	      float dots[4];
	      simd.dot_fp16_4x (va, b0, b1, b2, b3, dim, dots);
	      for (int k = 0; k < 4; ++k)
		{
		  if (meta.metric == distance_metric::NEG_INNER_PRODUCT)
		    {
		      out[k] = std::isfinite (dots[k]) ? -dots[k] : dist_1x (snap, ids[k]);
		    }
		  else
		    {
		      const size_t ib = static_cast<size_t> (ids[k]);
		      const float nb = (snap.l0_norm_inv.size () > ib) ? snap.l0_norm_inv[ib] : 0.0f;
		      if (norm_inv_a == 0.0f || nb == 0.0f || !std::isfinite (dots[k]))
			{
			  out[k] = dist_1x (snap, ids[k]);
			  continue;
			}
		      double sim = static_cast<double> (dots[k]) * static_cast<double> (norm_inv_a)
				   * static_cast<double> (nb);
		      if (!std::isfinite (sim))
			{
			  out[k] = dist_1x (snap, ids[k]);
			  continue;
			}
		      if (sim > 1.0)
			{
			  sim = 1.0;
			}
		      else if (sim < -1.0)
			{
			  sim = -1.0;
			}
		      out[k] = static_cast<float> (1.0 - sim);
		    }
		}
	      return;
	    }
	}

      if (is_fp32 && is_dot_metric && anchor.vec_bytes.size () >= static_cast<size_t> (dim) * sizeof (float)
	  && vlen >= static_cast<size_t> (dim) * sizeof (float))
	{
	  const float *va = reinterpret_cast<const float *> (anchor.vec_bytes.data ());
	  const float *b0 = reinterpret_cast<const float *> (snap.l0_vec_ptr (ids[0]));
	  const float *b1 = reinterpret_cast<const float *> (snap.l0_vec_ptr (ids[1]));
	  const float *b2 = reinterpret_cast<const float *> (snap.l0_vec_ptr (ids[2]));
	  const float *b3 = reinterpret_cast<const float *> (snap.l0_vec_ptr (ids[3]));
	  if (meta.metric == distance_metric::L2 && simd.l2_sq_fp32_4x != nullptr)
	    {
	      float sq[4];
	      simd.l2_sq_fp32_4x (va, b0, b1, b2, b3, dim, sq);
	      for (int k = 0; k < 4; ++k)
		{
		  out[k] = (sq[k] > 0.0f && std::isfinite (sq[k])) ? std::sqrt (sq[k]) : dist_1x (snap, ids[k]);
		}
	      return;
	    }
	  if ((meta.metric == distance_metric::COSINE || meta.metric == distance_metric::NEG_INNER_PRODUCT)
	      && simd.dot_fp32_4x != nullptr)
	    {
	      float dots[4];
	      simd.dot_fp32_4x (va, b0, b1, b2, b3, dim, dots);
	      for (int k = 0; k < 4; ++k)
		{
		  if (meta.metric == distance_metric::NEG_INNER_PRODUCT)
		    {
		      out[k] = std::isfinite (dots[k]) ? -dots[k] : dist_1x (snap, ids[k]);
		    }
		  else
		    {
		      const size_t ib = static_cast<size_t> (ids[k]);
		      const float nb = (snap.l0_norm_inv.size () > ib) ? snap.l0_norm_inv[ib] : 0.0f;
		      if (norm_inv_a == 0.0f || nb == 0.0f || !std::isfinite (dots[k]))
			{
			  out[k] = dist_1x (snap, ids[k]);
			  continue;
			}
		      double sim = static_cast<double> (dots[k]) * static_cast<double> (norm_inv_a)
				   * static_cast<double> (nb);
		      if (!std::isfinite (sim))
			{
			  out[k] = dist_1x (snap, ids[k]);
			  continue;
			}
		      if (sim > 1.0)
			{
			  sim = 1.0;
			}
		      else if (sim < -1.0)
			{
			  sim = -1.0;
			}
		      out[k] = static_cast<float> (1.0 - sim);
		    }
		}
	      return;
	    }
	}

      for (int k = 0; k < 4; ++k)
	{
	  out[k] = dist_1x (snap, ids[k]);
	}
    }
  };

  static float eval_raw_query_dist (const vector_index_meta &meta,
				    const uint8_t *vec_ptr, size_t vec_len,
				    float node_qmin, float node_qscale,
				    const float *query_fp32,
				    const int8_t *query_int8, float qmin, float qscale,
				    const std::vector<float> &query_pq_lut,
				    const std::vector<uint8_t> &query_bq1,
				    const std::vector<float> &query_bq1_lut,
				    float query_bq1_norm) noexcept
  {
    const distance_metric metric = meta.metric;
    const uint8_t quantization = meta.quantization;
    const uint16_t dim = meta.dim;

    if (quantization == static_cast<uint8_t> (elem_type::BQ1))
      {
	const size_t need = bq1_payload_byte_size (dim);
	if (vec_len < need)
	  {
	    return 1e9f;
	  }
	if (metric != distance_metric::HAMMING && metric != distance_metric::JACCARD
	    && !query_bq1_lut.empty ())
	  {
	    return compute_distance_bq1_lut (metric, vec_ptr,
					     query_bq1_lut.data (), query_bq1_norm, dim);
	  }
	if (query_bq1.size () < need)
	  {
	    return 1e9f;
	  }
	return compute_distance_bq1 (metric, vec_ptr, query_bq1.data (), dim);
      }
    if (quantization == static_cast<uint8_t> (elem_type::PQ8)
	&& meta.pq_codebook != nullptr && meta.pq_codebook->is_valid ()
	&& !query_pq_lut.empty ()
	&& vec_len == meta.pq_codebook->code_byte_size ())
      {
	return meta.pq_codebook->adc_distance (metric, query_pq_lut.data (), vec_ptr);
      }
    if (quantization == static_cast<uint8_t> (elem_type::INT8))
      {
	if (vec_len < dim)
	  {
	    return 1e9f;
	  }
	return compute_distance_int8 (metric,
				      reinterpret_cast<const int8_t *> (vec_ptr),
				      node_qmin, node_qscale,
				      query_int8, qmin, qscale, dim);
      }
    if (quantization == static_cast<uint8_t> (elem_type::FP16))
      {
	if (vec_len < static_cast<size_t> (dim) * sizeof (uint16_t))
	  {
	    return 1e9f;
	  }
	return compute_distance_fp16_fp32 (metric,
					   reinterpret_cast<const uint16_t *> (vec_ptr),
					   query_fp32, dim);
      }
    if (vec_len < static_cast<size_t> (dim) * sizeof (float))
      {
	return 1e9f;
      }
    return static_cast<float> (compute_distance_fp32 (metric,
			       reinterpret_cast<const float *> (vec_ptr),
			       query_fp32, dim));
  }

  static float eval_node_query_dist (const vector_index_meta &meta,
				     const hnsw_node_record &node,
				     const float *query_fp32,
				     const int8_t *query_int8, float qmin, float qscale,
				     const std::vector<float> &query_pq_lut,
				     const std::vector<uint8_t> &query_bq1,
				     const std::vector<float> &query_bq1_lut,
				     float query_bq1_norm) noexcept
  {
    return eval_raw_query_dist (meta, node.vec_bytes.data (), node.vec_bytes.size (),
				node.q_min, node.q_scale,
				query_fp32, query_int8, qmin, qscale,
				query_pq_lut, query_bq1, query_bq1_lut, query_bq1_norm);
  }

  static void encode_node_vector (const vector_index_meta &meta, const float *fp32_vec,
				  hnsw_node_record &dst)
  {
    const uint8_t quantization = meta.quantization;
    const uint16_t dim = meta.dim;

    if (quantization == static_cast<uint8_t> (elem_type::PQ8)
	&& meta.pq_codebook != nullptr && meta.pq_codebook->is_valid ())
      {
	dst.vec_bytes.resize (meta.pq_codebook->code_byte_size ());
	meta.pq_codebook->encode (fp32_vec, dst.vec_bytes.data ());
	dst.q_min = 0.0f;
	dst.q_scale = 0.0f;
      }
    else if (quantization == static_cast<uint8_t> (elem_type::INT8))
      {
	dst.vec_bytes.resize (dim);
	quantize_fp32_to_int8 (fp32_vec, dim, reinterpret_cast<int8_t *> (dst.vec_bytes.data ()),
			       dst.q_min, dst.q_scale);
      }
    else if (quantization == static_cast<uint8_t> (elem_type::BQ1))
      {
	dst.vec_bytes.resize (bq1_payload_byte_size (dim));
	quantize_fp32_to_bq1 (fp32_vec, dim, dst.vec_bytes.data ());
	dst.q_min = 0.0f;
	dst.q_scale = 0.0f;
      }
    else if (quantization == static_cast<uint8_t> (elem_type::FP16))
      {
	dst.vec_bytes.resize (static_cast<size_t> (dim) * sizeof (uint16_t));
	quantize_fp32_to_fp16 (fp32_vec, dim, reinterpret_cast<uint16_t *> (dst.vec_bytes.data ()));
	dst.q_min = 0.0f;
	dst.q_scale = 0.0f;
      }
    else
      {
	dst.vec_bytes.resize (static_cast<size_t> (dim) * sizeof (float));
	std::memcpy (dst.vec_bytes.data (), fp32_vec, static_cast<size_t> (dim) * sizeof (float));
	dst.q_min = 0.0f;
	dst.q_scale = 0.0f;
      }
  }

  static cached_node_ptr fetch_node_through_layers (cubthread::entry *thread_p,
						    IVectorIndexStore *store,
						    VectorGraphCache *cache,
						    const TxVectorDelta *delta,
						    int16_t level,
						    node_id_t id,
						    int &err) noexcept
  {
    err = NO_ERROR;
    const uint64_t idx_id = store->index_id ();

    const bool tx_deleted = (delta != nullptr && delta->is_deleted (idx_id, id));

    /* 1. Transaction-local uncommitted overlay first (Read-Your-Own-Writes) */
    if (delta != nullptr)
      {
	cached_node_ptr dn = delta->lookup_node (idx_id, level, id);
	if (dn != nullptr)
	  {
	    if (tx_deleted && !dn->is_deleted)
	      {
		try
		  {
		    auto copy = std::make_shared<hnsw_node_record> (*dn);
		    copy->is_deleted = true;
		    return copy;
		  }
		catch (...)
		  {
		    err = ER_OUT_OF_VIRTUAL_MEMORY;
		    return nullptr;
		  }
	      }
	    return dn;
	  }
      }

    /* 2. Shared VectorGraphCache (Leaf Lock only, zero disk I/O) */
    if (cache != nullptr)
      {
	cached_node_ptr cn = cache->get_node (idx_id, level, id);
	if (cn != nullptr)
	  {
	    if (tx_deleted && !cn->is_deleted)
	      {
		try
		  {
		    auto copy = std::make_shared<hnsw_node_record> (*cn);
		    copy->is_deleted = true;
		    return copy;
		  }
		catch (...)
		  {
		    err = ER_OUT_OF_VIRTUAL_MEMORY;
		    return nullptr;
		  }
	      }
	    return cn;
	  }
      }

    /* 3. Cache miss: read from IVectorIndexStore WITHOUT holding any cache lock */
    try
      {
	hnsw_node_record rec;
	bool found = false;
	err = store->read_node (thread_p, level, id, rec, found);
	if (err != NO_ERROR || !found)
	  {
	    return nullptr;
	  }
	if (tx_deleted)
	  {
	    /* Never publish uncommitted tx tombstone into shared cache before commit. */
	    rec.is_deleted = true;
	  }
	else if (cache != nullptr)
	  {
	    cache->put_node (idx_id, rec);
	  }
	return std::make_shared<hnsw_node_record> (std::move (rec));
      }
    catch (...)
      {
	err = ER_OUT_OF_VIRTUAL_MEMORY;
	return nullptr;
      }
  }

  static bool fetch_meta_through_layers (cubthread::entry *thread_p,
					 IVectorIndexStore *store,
					 VectorGraphCache *cache,
					 const TxVectorDelta *delta,
					 vector_index_meta &out_meta,
					 int &err) noexcept
  {
    err = NO_ERROR;
    const uint64_t idx_id = store->index_id ();
    if (delta != nullptr && delta->lookup_meta (idx_id, out_meta))
      {
	return true;
      }
    if (cache != nullptr && cache->get_meta (idx_id, out_meta))
      {
	return true;
      }
    err = store->read_meta (thread_p, out_meta);
    if (err != NO_ERROR)
      {
	return false;
      }
    if (cache != nullptr)
      {
	cache->put_meta (out_meta);
      }
    return true;
  }

  /* Algorithm 4: HNSW Heuristic Neighbor Selection (promotes angular diversity).
   * Phase 5-A: Uses FlatGraphSnapshot zero-lock vectors + SIMD for all clean nodes,
   * and accepts an optional in-flight override_l0 (new node not yet flushed to store). */
  static std::vector<node_id_t> select_neighbors_heuristic (
    cubthread::entry *thread_p,
    IVectorIndexStore *store,
    VectorGraphCache *cache,
    const TxVectorDelta *delta,
    const vector_index_meta &meta,
    const std::vector<hnsw_candidate> &candidates,
    size_t max_conn,
    int &err,
    const FlatGraphSnapshot *snap = nullptr,
    const hnsw_node_record *override_l0 = nullptr)
  {
    err = NO_ERROR;
    if (candidates.size () <= max_conn)
      {
	std::vector<node_id_t> res;
	res.reserve (candidates.size ());
	for (const auto &c : candidates)
	  {
	    res.push_back (c.node_id);
	  }
	return res;
      }

    std::vector<hnsw_candidate> sorted = candidates;
    std::sort (sorted.begin (), sorted.end (), [] (const hnsw_candidate &a, const hnsw_candidate &b) {
      return a.dist < b.dist;
    });

    const uint64_t idx_id = store->index_id ();
    const node_id_t snap_n = (snap != nullptr) ? static_cast<node_id_t> (snap->num_nodes) : 0;
    const bool snap_clean = (snap != nullptr && !snap->has_dirty_l0.load (std::memory_order_acquire));

    auto is_clean_snap_id = [&] (node_id_t id) noexcept -> bool
    {
      if (snap == nullptr || id < 1 || id > snap_n)
	{
	  return false;
	}
      if (!snap_clean && snap->is_l0_dirty (id))
	{
	  return false;
	}
      if (delta != nullptr && (delta->is_deleted (idx_id, id) || delta->lookup_node (idx_id, 0, id) != nullptr))
	{
	  return false;
	}
      return true;
    };

    struct sel_ref
    {
      node_id_t id = INVALID_NODE_ID;
      bool from_snap = false;
      const hnsw_node_record *raw_rec = nullptr;
      cached_node_ptr owned_rec;
    };

    auto eval_ref_pair = [&] (const sel_ref &a, const sel_ref &b) noexcept -> float
    {
      if (a.from_snap && b.from_snap)
	{
	  return eval_snap_pair_dist (meta, *snap, a.id, b.id);
	}
      const uint8_t *pa = nullptr;
      size_t la = 0;
      float qma = 0.0f, qsa = 0.0f;
      if (a.from_snap)
	{
	  const size_t ia = static_cast<size_t> (a.id);
	  pa = snap->l0_vec_ptr (a.id);
	  la = static_cast<size_t> (snap->vec_bytes_len);
	  qma = (snap->l0_qmins.size () > ia) ? snap->l0_qmins[ia] : 0.0f;
	  qsa = (snap->l0_qscales.size () > ia) ? snap->l0_qscales[ia] : 0.0f;
	}
      else
	{
	  pa = a.raw_rec->vec_bytes.data ();
	  la = a.raw_rec->vec_bytes.size ();
	  qma = a.raw_rec->q_min;
	  qsa = a.raw_rec->q_scale;
	}

      const uint8_t *pb = nullptr;
      size_t lb = 0;
      float qmb = 0.0f, qsb = 0.0f;
      if (b.from_snap)
	{
	  const size_t ib = static_cast<size_t> (b.id);
	  pb = snap->l0_vec_ptr (b.id);
	  lb = static_cast<size_t> (snap->vec_bytes_len);
	  qmb = (snap->l0_qmins.size () > ib) ? snap->l0_qmins[ib] : 0.0f;
	  qsb = (snap->l0_qscales.size () > ib) ? snap->l0_qscales[ib] : 0.0f;
	}
      else
	{
	  pb = b.raw_rec->vec_bytes.data ();
	  lb = b.raw_rec->vec_bytes.size ();
	  qmb = b.raw_rec->q_min;
	  qsb = b.raw_rec->q_scale;
	}
      return eval_raw_pair_dist (meta, pa, la, qma, qsa, pb, lb, qmb, qsb);
    };

    std::vector<node_id_t> selected_ids;
    std::vector<sel_ref> selected_refs;
    std::vector<node_id_t> discarded_ids;
    selected_ids.reserve (max_conn);
    selected_refs.reserve (max_conn);

    for (const auto &cand : sorted)
      {
	if (selected_ids.size () >= max_conn)
	  {
	    break;
	  }
	sel_ref cref;
	cref.id = cand.node_id;
	if (override_l0 != nullptr && cand.node_id == override_l0->node_id)
	  {
	    cref.raw_rec = override_l0;
	  }
	else if (is_clean_snap_id (cand.node_id))
	  {
	    cref.from_snap = true;
	  }
	else
	  {
	    cref.owned_rec = fetch_node_through_layers (thread_p, store, cache, delta, 0, cand.node_id, err);
	    if (err != NO_ERROR)
	      {
		return {};
	      }
	    if (cref.owned_rec == nullptr)
	      {
		continue;
	      }
	    cref.raw_rec = cref.owned_rec.get ();
	  }

	bool good = true;
	for (const auto &sel : selected_refs)
	  {
	    const float d_sel = eval_ref_pair (cref, sel);
	    if (d_sel < cand.dist)
	      {
		good = false;
		break;
	      }
	  }
	if (good)
	  {
	    selected_ids.push_back (cand.node_id);
	    selected_refs.push_back (std::move (cref));
	  }
	else
	  {
	    discarded_ids.push_back (cand.node_id);
	  }
      }

    /* Keep-pruned-connections fallback to preserve graph connectivity */
    for (size_t i = 0; i < discarded_ids.size () && selected_ids.size () < max_conn; ++i)
      {
	selected_ids.push_back (discarded_ids[i]);
      }
    return selected_ids;
  }

  /* ==================== hnsw_iter_state ==================== */

  namespace
  {
    constexpr size_t TLS_VISITED_MAX_NODES = 16000000u;

    struct tls_visited_pool
    {
      bool in_use = false;
      uint32_t gen = 0;
      std::vector<uint32_t> stamps;
    };

    thread_local tls_visited_pool g_tls_visited;
  } /* anonymous namespace */

  hnsw_iter_state::~hnsw_iter_state () noexcept
  {
    flush_snap_hits ();
    release_visited_table ();
  }

  void hnsw_iter_state::flush_snap_hits () noexcept
  {
    if (cache_ != nullptr && store_ != nullptr && snap_hits_ > 0)
      {
	cache_->add_hits (store_->index_id (), snap_hits_);
	snap_hits_ = 0;
      }
  }

  void hnsw_iter_state::release_visited_table () noexcept
  {
    if (owns_tls_visited_)
      {
	g_tls_visited.in_use = false;
	owns_tls_visited_ = false;
      }
    visited_stamps_ = nullptr;
    visited_stamps_size_ = 0;
    visited_gen_ = 0;
  }

  bool hnsw_iter_state::visited_test_and_set (node_id_t id)
  {
    if (visited_stamps_ != nullptr && id >= 0 && static_cast<size_t> (id) < visited_stamps_size_)
      {
	uint32_t &slot = visited_stamps_[static_cast<size_t> (id)];
	if (slot == visited_gen_)
	  {
	    return true;
	  }
	slot = visited_gen_;
	return false;
      }
    return !visited_overflow_.insert (id).second;
  }

  cached_node_ptr hnsw_iter_state::load_node (cubthread::entry *thread_p, int16_t level,
					      node_id_t id, int &err) noexcept
  {
    return fetch_node_through_layers (thread_p, store_, cache_, delta_, level, id, err);
  }

  float hnsw_iter_state::eval_dist_to_query (const hnsw_node_record &l0_node) const noexcept
  {
    return eval_node_query_dist (meta_, l0_node,
				 query_fp32_.data (), query_int8_.data (), query_qmin_, query_qscale_,
				 query_pq_lut_, query_bq1_, query_bq1_lut_, query_bq1_norm_);
  }

  float hnsw_iter_state::eval_dist_raw_to_query (const uint8_t *vec_ptr, size_t vec_len,
						 float node_qmin, float node_qscale) const noexcept
  {
    return eval_raw_query_dist (meta_, vec_ptr, vec_len, node_qmin, node_qscale,
				query_fp32_.data (), query_int8_.data (), query_qmin_, query_qscale_,
				query_pq_lut_, query_bq1_, query_bq1_lut_, query_bq1_norm_);
  }

  float hnsw_iter_state::eval_flat_dist_1x (const FlatGraphSnapshot &snap, node_id_t id) const noexcept
  {
    const size_t idx = static_cast<size_t> (id);
    const distance_metric metric = meta_.metric;
    const uint8_t q = meta_.quantization;
    const uint16_t dim = meta_.dim;
    const bool snap_int8 = !snap.l0_qmins.empty ();
    auto fallback = [&] () noexcept -> float {
      const float qmin = snap_int8 ? snap.l0_qmins[idx] : 0.0f;
      const float qscale = snap_int8 ? snap.l0_qscales[idx] : 0.0f;
      return eval_dist_raw_to_query (snap.l0_vec_ptr (id), snap.vec_bytes_len, qmin, qscale);
    };

    /* H-1: Only COSINE, L2, NEG_INNER_PRODUCT use dot/l2_sq fast paths; L1/HAMMING/JACCARD/PQ8/BQ1 stay on exact kernels. */
    if (metric != distance_metric::COSINE && metric != distance_metric::L2
	&& metric != distance_metric::NEG_INNER_PRODUCT)
      {
	return fallback ();
      }

    const simd_ops &ops = get_simd_ops ();
    if (q == static_cast<uint8_t> (elem_type::INT8))
      {
	if (query_u7_.empty () || snap.l0_sum_b.empty () || snap.l0_cb.empty () || snap.vec_bytes_len < dim)
	  {
	    return fallback ();
	  }
	const int32_t idot = ops.dot_u7_i8 (query_u7_.data (),
					    reinterpret_cast<const int8_t *> (snap.l0_vec_ptr (id)), dim);
	const double cq = static_cast<double> (query_u7_min_);
	const double sq = static_cast<double> (query_u7_scale_);
	const double cb = static_cast<double> (snap.l0_cb[idx]);
	const double sb = static_cast<double> (snap.l0_qscales[idx]);
	const double dot = static_cast<double> (dim) * cq * cb
			   + cq * sb * static_cast<double> (snap.l0_sum_b[idx])
			   + sq * cb * static_cast<double> (query_u7_sum_)
			   + sq * sb * static_cast<double> (idot);
	if (metric == distance_metric::COSINE)
	  {
	    if (snap.l0_norm_inv.empty ())
	      {
		return fallback ();
	      }
	    const float nb_inv = snap.l0_norm_inv[idx];
	    if (query_u7_norm_inv_ == 0.0f || nb_inv == 0.0f || !std::isfinite (dot))
	      {
		return fallback ();
	      }
	    double sim = dot * static_cast<double> (query_u7_norm_inv_) * static_cast<double> (nb_inv);
	    if (!std::isfinite (sim))
	      {
		return fallback ();
	      }
	    if (sim > 1.0)
	      {
		sim = 1.0;
	      }
	    else if (sim < -1.0)
	      {
		sim = -1.0;
	      }
	    return static_cast<float> (1.0 - sim);
	  }
	if (metric == distance_metric::L2)
	  {
	    if (snap.l0_norm_sq.empty ())
	      {
		return fallback ();
	      }
	    const float nb_sq = snap.l0_norm_sq[idx];
	    if (!std::isfinite (dot) || !std::isfinite (nb_sq) || !std::isfinite (query_u7_norm_sq_))
	      {
		return fallback ();
	      }
	    const double l2_sq = query_u7_norm_sq_ + static_cast<double> (nb_sq) - 2.0 * dot;
	    return (l2_sq > 0.0) ? static_cast<float> (std::sqrt (l2_sq)) : 0.0f;
	  }
	return std::isfinite (dot) ? static_cast<float> (-dot) : fallback ();
      }

    if (q == static_cast<uint8_t> (elem_type::FP16))
      {
	if (metric == distance_metric::COSINE && !snap.l0_norm_inv.empty ()
	    && ops.neg_ip_fp16_fp32 != nullptr
	    && snap.vec_bytes_len >= static_cast<size_t> (dim) * sizeof (uint16_t))
	  {
	    const float nb_inv = snap.l0_norm_inv[idx];
	    if (query_fp32_norm_inv_ == 0.0f || nb_inv == 0.0f)
	      {
		return fallback ();
	      }
	    const float dot = -ops.neg_ip_fp16_fp32 (reinterpret_cast<const uint16_t *> (snap.l0_vec_ptr (id)),
						     query_fp32_.data (), dim);
	    if (!std::isfinite (dot))
	      {
		return fallback ();
	      }
	    double sim = static_cast<double> (dot) * static_cast<double> (query_fp32_norm_inv_)
			 * static_cast<double> (nb_inv);
	    if (!std::isfinite (sim))
	      {
		return fallback ();
	      }
	    if (sim > 1.0)
	      {
		sim = 1.0;
	      }
	    else if (sim < -1.0)
	      {
		sim = -1.0;
	      }
	    return static_cast<float> (1.0 - sim);
	  }
	return fallback ();
      }

    if (q == static_cast<uint8_t> (elem_type::FP32))
      {
	if (metric == distance_metric::COSINE && !snap.l0_norm_inv.empty ()
	    && snap.vec_bytes_len >= static_cast<size_t> (dim) * sizeof (float))
	  {
	    const float nb_inv = snap.l0_norm_inv[idx];
	    if (query_fp32_norm_inv_ == 0.0f || nb_inv == 0.0f)
	      {
		return fallback ();
	      }
	    const float dot = -ops.neg_ip_fp32 (reinterpret_cast<const float *> (snap.l0_vec_ptr (id)),
						query_fp32_.data (), dim);
	    if (!std::isfinite (dot))
	      {
		return fallback ();
	      }
	    double sim = static_cast<double> (dot) * static_cast<double> (query_fp32_norm_inv_)
			 * static_cast<double> (nb_inv);
	    if (!std::isfinite (sim))
	      {
		return fallback ();
	      }
	    if (sim > 1.0)
	      {
		sim = 1.0;
	      }
	    else if (sim < -1.0)
	      {
		sim = -1.0;
	      }
	    return static_cast<float> (1.0 - sim);
	  }
	return fallback ();
      }

    return fallback ();
  }

  void hnsw_iter_state::eval_flat_dist_4x (const FlatGraphSnapshot &snap, const node_id_t ids[4],
					   float out[4]) const noexcept
  {
    const distance_metric metric = meta_.metric;
    const uint8_t q = meta_.quantization;
    const uint16_t dim = meta_.dim;
    const bool snap_int8 = !snap.l0_qmins.empty ();
    auto fallback_lane = [&] (int k) noexcept -> float {
      const node_id_t nid = ids[k];
      const size_t idx = static_cast<size_t> (nid);
      const float qmin = snap_int8 ? snap.l0_qmins[idx] : 0.0f;
      const float qscale = snap_int8 ? snap.l0_qscales[idx] : 0.0f;
      return eval_dist_raw_to_query (snap.l0_vec_ptr (nid), snap.vec_bytes_len, qmin, qscale);
    };

    /* H-1: L1 / HAMMING / JACCARD / PQ8 / BQ1 stay on existing exact kernels. */
    if (metric != distance_metric::COSINE && metric != distance_metric::L2
	&& metric != distance_metric::NEG_INNER_PRODUCT)
      {
	for (int k = 0; k < 4; ++k)
	  {
	    out[k] = fallback_lane (k);
	  }
	return;
      }

    const simd_ops &ops = get_simd_ops ();
    if (q == static_cast<uint8_t> (elem_type::INT8))
      {
	if (query_u7_.empty () || snap.l0_sum_b.empty () || snap.l0_cb.empty () || snap.vec_bytes_len < dim
	    || (metric == distance_metric::COSINE && snap.l0_norm_inv.empty ())
	    || (metric == distance_metric::L2 && snap.l0_norm_sq.empty ()))
	  {
	    for (int k = 0; k < 4; ++k)
	      {
		out[k] = fallback_lane (k);
	      }
	    return;
	  }
	int32_t idots[4];
	ops.dot_u7_i8_4x (query_u7_.data (),
			  reinterpret_cast<const int8_t *> (snap.l0_vec_ptr (ids[0])),
			  reinterpret_cast<const int8_t *> (snap.l0_vec_ptr (ids[1])),
			  reinterpret_cast<const int8_t *> (snap.l0_vec_ptr (ids[2])),
			  reinterpret_cast<const int8_t *> (snap.l0_vec_ptr (ids[3])),
			  dim, idots);
	const double cq = static_cast<double> (query_u7_min_);
	const double sq = static_cast<double> (query_u7_scale_);
	const double dim_cq = static_cast<double> (dim) * cq;
	const double sq_sum_q = sq * static_cast<double> (query_u7_sum_);
	for (int k = 0; k < 4; ++k)
	  {
	    const size_t idx = static_cast<size_t> (ids[k]);
	    const double cb = static_cast<double> (snap.l0_cb[idx]);
	    const double sb = static_cast<double> (snap.l0_qscales[idx]);
	    const double dot = dim_cq * cb
			       + cq * sb * static_cast<double> (snap.l0_sum_b[idx])
			       + sq_sum_q * cb
			       + sq * sb * static_cast<double> (idots[k]);
	    if (metric == distance_metric::COSINE)
	      {
		const float nb_inv = snap.l0_norm_inv[idx];
		if (query_u7_norm_inv_ == 0.0f || nb_inv == 0.0f || !std::isfinite (dot))
		  {
		    out[k] = fallback_lane (k);
		  }
		else
		  {
		    double sim = dot * static_cast<double> (query_u7_norm_inv_) * static_cast<double> (nb_inv);
		    if (!std::isfinite (sim))
		      {
			out[k] = fallback_lane (k);
		      }
		    else
		      {
			if (sim > 1.0)
			  {
			    sim = 1.0;
			  }
			else if (sim < -1.0)
			  {
			    sim = -1.0;
			  }
			out[k] = static_cast<float> (1.0 - sim);
		      }
		  }
	      }
	    else if (metric == distance_metric::L2)
	      {
		const float nb_sq = snap.l0_norm_sq[idx];
		if (!std::isfinite (dot) || !std::isfinite (nb_sq) || !std::isfinite (query_u7_norm_sq_))
		  {
		    out[k] = fallback_lane (k);
		  }
		else
		  {
		    const double l2_sq = query_u7_norm_sq_ + static_cast<double> (nb_sq) - 2.0 * dot;
		    out[k] = (l2_sq > 0.0) ? static_cast<float> (std::sqrt (l2_sq)) : 0.0f;
		  }
	      }
	    else
	      {
		out[k] = std::isfinite (dot) ? static_cast<float> (-dot) : fallback_lane (k);
	      }
	  }
	return;
      }

    if (q == static_cast<uint8_t> (elem_type::FP16))
      {
	if (snap.vec_bytes_len < static_cast<size_t> (dim) * sizeof (uint16_t))
	  {
	    for (int k = 0; k < 4; ++k)
	      {
		out[k] = fallback_lane (k);
	      }
	    return;
	  }
	const uint16_t *p0 = reinterpret_cast<const uint16_t *> (snap.l0_vec_ptr (ids[0]));
	const uint16_t *p1 = reinterpret_cast<const uint16_t *> (snap.l0_vec_ptr (ids[1]));
	const uint16_t *p2 = reinterpret_cast<const uint16_t *> (snap.l0_vec_ptr (ids[2]));
	const uint16_t *p3 = reinterpret_cast<const uint16_t *> (snap.l0_vec_ptr (ids[3]));
	if (metric == distance_metric::L2)
	  {
	    /* H-2: Direct L2^2 accumulation (never ||q||^2+||b||^2-2*dot for FP16/FP32). */
	    float sqs[4];
	    ops.l2_sq_fp16_fp32_4x (query_fp32_.data (), p0, p1, p2, p3, dim, sqs);
	    for (int k = 0; k < 4; ++k)
	      {
		if (!std::isfinite (sqs[k]))
		  {
		    out[k] = fallback_lane (k);
		  }
		else
		  {
		    out[k] = (sqs[k] > 0.0f) ? std::sqrt (sqs[k]) : 0.0f;
		  }
	      }
	    return;
	  }
	if (metric == distance_metric::COSINE && snap.l0_norm_inv.empty ())
	  {
	    for (int k = 0; k < 4; ++k)
	      {
		out[k] = fallback_lane (k);
	      }
	    return;
	  }
	float dots[4];
	ops.dot_fp16_fp32_4x (query_fp32_.data (), p0, p1, p2, p3, dim, dots);
	if (metric == distance_metric::NEG_INNER_PRODUCT)
	  {
	    for (int k = 0; k < 4; ++k)
	      {
		out[k] = std::isfinite (dots[k]) ? -dots[k] : fallback_lane (k);
	      }
	    return;
	  }
	for (int k = 0; k < 4; ++k)
	  {
	    const float nb_inv = snap.l0_norm_inv[static_cast<size_t> (ids[k])];
	    if (query_fp32_norm_inv_ == 0.0f || nb_inv == 0.0f || !std::isfinite (dots[k]))
	      {
		out[k] = fallback_lane (k);
	      }
	    else
	      {
		double sim = static_cast<double> (dots[k]) * static_cast<double> (query_fp32_norm_inv_)
			     * static_cast<double> (nb_inv);
		if (!std::isfinite (sim))
		  {
		    out[k] = fallback_lane (k);
		  }
		else
		  {
		    if (sim > 1.0)
		      {
			sim = 1.0;
		      }
		    else if (sim < -1.0)
		      {
			sim = -1.0;
		      }
		    out[k] = static_cast<float> (1.0 - sim);
		  }
	      }
	  }
	return;
      }

    if (q == static_cast<uint8_t> (elem_type::FP32))
      {
	if (snap.vec_bytes_len < static_cast<size_t> (dim) * sizeof (float))
	  {
	    for (int k = 0; k < 4; ++k)
	      {
		out[k] = fallback_lane (k);
	      }
	    return;
	  }
	const float *p0 = reinterpret_cast<const float *> (snap.l0_vec_ptr (ids[0]));
	const float *p1 = reinterpret_cast<const float *> (snap.l0_vec_ptr (ids[1]));
	const float *p2 = reinterpret_cast<const float *> (snap.l0_vec_ptr (ids[2]));
	const float *p3 = reinterpret_cast<const float *> (snap.l0_vec_ptr (ids[3]));
	if (metric == distance_metric::L2)
	  {
	    float sqs[4];
	    ops.l2_sq_fp32_4x (query_fp32_.data (), p0, p1, p2, p3, dim, sqs);
	    for (int k = 0; k < 4; ++k)
	      {
		if (!std::isfinite (sqs[k]))
		  {
		    out[k] = fallback_lane (k);
		  }
		else
		  {
		    out[k] = (sqs[k] > 0.0f) ? std::sqrt (sqs[k]) : 0.0f;
		  }
	      }
	    return;
	  }
	if (metric == distance_metric::COSINE && snap.l0_norm_inv.empty ())
	  {
	    for (int k = 0; k < 4; ++k)
	      {
		out[k] = fallback_lane (k);
	      }
	    return;
	  }
	float dots[4];
	ops.dot_fp32_4x (query_fp32_.data (), p0, p1, p2, p3, dim, dots);
	if (metric == distance_metric::NEG_INNER_PRODUCT)
	  {
	    for (int k = 0; k < 4; ++k)
	      {
		out[k] = std::isfinite (dots[k]) ? -dots[k] : fallback_lane (k);
	      }
	    return;
	  }
	for (int k = 0; k < 4; ++k)
	  {
	    const float nb_inv = snap.l0_norm_inv[static_cast<size_t> (ids[k])];
	    if (query_fp32_norm_inv_ == 0.0f || nb_inv == 0.0f || !std::isfinite (dots[k]))
	      {
		out[k] = fallback_lane (k);
	      }
	    else
	      {
		double sim = static_cast<double> (dots[k]) * static_cast<double> (query_fp32_norm_inv_)
			     * static_cast<double> (nb_inv);
		if (!std::isfinite (sim))
		  {
		    out[k] = fallback_lane (k);
		  }
		else
		  {
		    if (sim > 1.0)
		      {
			sim = 1.0;
		      }
		    else if (sim < -1.0)
		      {
			sim = -1.0;
		      }
		    out[k] = static_cast<float> (1.0 - sim);
		  }
	      }
	  }
	return;
      }

    for (int k = 0; k < 4; ++k)
      {
	out[k] = fallback_lane (k);
      }
  }

  int hnsw_iter_state::init (cubthread::entry *thread_p,
			     IVectorIndexStore *store,
			     VectorGraphCache *cache,
			     const TxVectorDelta *delta,
			     const float *query_fp32,
			     uint16_t dim,
			     int32_t initial_ef,
			     int32_t max_scan_tuples,
			     bool has_filter) noexcept
  {
    if (store == nullptr || query_fp32 == nullptr || !is_valid_dimension (dim)
	|| !validate_fp32_elements (query_fp32, dim))
      {
	return ER_VECTOR_INVALID_VALUE;
      }

    try
      {
	initialized_ = false;
	flush_snap_hits ();
	release_visited_table ();
	store_ = store;
	cache_ = cache;
	delta_ = delta;
	const uint64_t idx_id = store_->index_id ();
	has_delta_ = (delta_ != nullptr && delta_->has_changes_for (idx_id));
	snap_.reset ();
	snap_hits_ = 0;
	cur_ef_ = std::max<int32_t> (1, initial_ef);
	max_scan_tuples_ = std::max<int32_t> (cur_ef_, max_scan_tuples);
	visited_count_ = 0;
	exhausted_ = false;
	has_filter_ = has_filter;
	first_pass_ = true;
	visited_overflow_.clear ();
	overflow_frontier_.clear ();
	overflow_ready_.clear ();
	while (!frontier_.empty ())
	  {
	    frontier_.pop ();
	  }
	while (!ready_heap_.empty ())
	  {
	    ready_heap_.pop ();
	  }
	while (!beam_w_.empty ())
	  {
	    beam_w_.pop ();
	  }

	int err = NO_ERROR;
	if (!fetch_meta_through_layers (thread_p, store_, cache_, delta_, meta_, err))
	  {
	    return err;
	  }
	if (meta_.dim != dim)
	  {
	    return ER_VECTOR_DIMENSION_MISMATCH;
	  }
	if (!has_delta_ && cache_ != nullptr)
	  {
	    auto cand_snap = cache_->get_snapshot (idx_id);
	    if (cand_snap != nullptr && cand_snap->version_epoch == meta_.version_epoch)
	      {
		snap_ = std::move (cand_snap);
	      }
	  }

	/* Acquire thread-local generation-stamped visited array (zero heap mallocs on steady state). */
	if (!g_tls_visited.in_use)
	  {
	    size_t want = (meta_.next_node_id > 0) ? (static_cast<size_t> (meta_.next_node_id) + 64u) : 1024u;
	    if (want > TLS_VISITED_MAX_NODES)
	      {
		want = TLS_VISITED_MAX_NODES;
	      }
	    if (g_tls_visited.stamps.size () < want)
	      {
		g_tls_visited.stamps.resize (want, 0);
	      }
	    g_tls_visited.gen += 1u;
	    if (g_tls_visited.gen == 0u)
	      {
		std::fill (g_tls_visited.stamps.begin (), g_tls_visited.stamps.end (), 0u);
		g_tls_visited.gen = 1u;
	      }
	    g_tls_visited.in_use = true;
	    owns_tls_visited_ = true;
	    visited_stamps_ = g_tls_visited.stamps.data ();
	    visited_stamps_size_ = g_tls_visited.stamps.size ();
	    visited_gen_ = g_tls_visited.gen;
	  }

	query_fp32_.assign (query_fp32, query_fp32 + dim);
	query_fp32_norm_inv_ = 0.0f;
	if (meta_.metric == distance_metric::COSINE
	    && (meta_.quantization == static_cast<uint8_t> (elem_type::FP16)
		|| meta_.quantization == static_cast<uint8_t> (elem_type::FP32)))
	  {
	    double qnsq = 0.0;
	    for (uint16_t d = 0; d < dim; ++d)
	      {
		const double v = static_cast<double> (query_fp32[d]);
		qnsq += v * v;
	      }
	    if (qnsq > 0.0 && std::isfinite (qnsq))
	      {
		const float ninv = static_cast<float> (1.0 / std::sqrt (qnsq));
		query_fp32_norm_inv_ = std::isfinite (ninv) ? ninv : 0.0f;
	      }
	  }
	query_int8_.clear ();
	query_qmin_ = 0.0f;
	query_qscale_ = 0.0f;
	query_u7_.clear ();
	query_u7_min_ = 0.0f;
	query_u7_scale_ = 0.0f;
	query_u7_sum_ = 0;
	query_u7_norm_sq_ = 0.0;
	query_u7_norm_inv_ = 0.0f;
	query_pq_lut_.clear ();
	query_bq1_.clear ();
	query_bq1_lut_.clear ();
	query_bq1_norm_ = 0.0f;
	if (meta_.quantization == static_cast<uint8_t> (elem_type::INT8))
	  {
	    query_int8_.resize (dim);
	    quantize_fp32_to_int8 (query_fp32, dim, query_int8_.data (), query_qmin_, query_qscale_);
	    if (meta_.metric == distance_metric::COSINE || meta_.metric == distance_metric::L2
		|| meta_.metric == distance_metric::NEG_INNER_PRODUCT)
	      {
		query_u7_.resize (dim);
		quantize_fp32_to_u7 (query_fp32, dim, query_u7_.data (),
				     query_u7_min_, query_u7_scale_, query_u7_sum_, query_u7_norm_sq_);
		if (query_u7_norm_sq_ > 0.0 && std::isfinite (query_u7_norm_sq_))
		  {
		    const float ninv = static_cast<float> (1.0 / std::sqrt (query_u7_norm_sq_));
		    query_u7_norm_inv_ = std::isfinite (ninv) ? ninv : 0.0f;
		  }
	      }
	  }
	else if (meta_.quantization == static_cast<uint8_t> (elem_type::BQ1))
	  {
	    query_bq1_.resize (bq1_payload_byte_size (dim));
	    quantize_fp32_to_bq1 (query_fp32, dim, query_bq1_.data ());
	    if (meta_.metric != distance_metric::HAMMING && meta_.metric != distance_metric::JACCARD)
	      {
		const size_t nbytes = (static_cast<size_t> (dim) + 7u) / 8u;
		query_bq1_lut_.resize (nbytes * 256u);
		build_bq1_query_lut (query_fp32, dim, query_bq1_lut_.data (), query_bq1_norm_);
	      }
	  }
	else if (meta_.quantization == static_cast<uint8_t> (elem_type::PQ8)
		 && meta_.pq_codebook != nullptr && meta_.pq_codebook->is_valid ())
	  {
	    meta_.pq_codebook->build_adc_lut (meta_.metric, query_fp32, query_pq_lut_);
	  }

	if (meta_.entry_node_id == INVALID_NODE_ID || meta_.max_level < 0)
	  {
	    exhausted_ = true;
	    initialized_ = true;
	    return NO_ERROR;
	  }

	/* Greedy descent from max_level down to level 1 */
	node_id_t cur_id = meta_.entry_node_id;
	const bool snap_upper_ok = (!has_delta_ && snap_ != nullptr
				    && !snap_->has_dirty_upper.load (std::memory_order_acquire));

	auto eval_l0_node_meta = [&] (node_id_t id, float &out_dist, vec_oid &out_oid, bool &out_deleted,
				      bool &out_found) -> int
	{
	  out_found = false;
	  if (!has_delta_ && snap_ != nullptr && id >= 1 && id <= static_cast<node_id_t> (snap_->num_nodes)
	      && !snap_->is_l0_dirty (id))
	    {
	      out_dist = eval_flat_dist_1x (*snap_, id);
	      out_oid = snap_->l0_row_oids[static_cast<size_t> (id)];
	      out_deleted = (snap_->l0_deleted[static_cast<size_t> (id)] != 0u);
	      out_found = true;
	      snap_hits_++;
	      return NO_ERROR;
	    }
	  int lerr = NO_ERROR;
	  cached_node_ptr rec = load_node (thread_p, 0, id, lerr);
	  if (lerr != NO_ERROR)
	    {
	      return lerr;
	    }
	  if (rec == nullptr)
	    {
	      return NO_ERROR;
	    }
	  out_dist = eval_dist_to_query (*rec);
	  out_oid = rec->row_oid;
	  out_deleted = rec->is_deleted;
	  out_found = true;
	  return NO_ERROR;
	};

	float cur_dist = 0.0f;
	vec_oid cur_oid;
	bool cur_deleted = false;
	bool cur_found = false;
	err = eval_l0_node_meta (cur_id, cur_dist, cur_oid, cur_deleted, cur_found);
	if (err != NO_ERROR)
	  {
	    return err;
	  }
	if (!cur_found)
	  {
	    exhausted_ = true;
	    initialized_ = true;
	    return NO_ERROR;
	  }

	for (int16_t lv = meta_.max_level; lv >= 1; --lv)
	  {
	    bool improved = true;
	    while (improved)
	      {
		improved = false;
		if (snap_upper_ok && lv <= snap_->max_level
		    && static_cast<size_t> (lv - 1) < snap_->upper_levels.size ())
		  {
		    const auto &ulv = snap_->upper_levels[static_cast<size_t> (lv - 1)];
		    auto uit = ulv.node_slice.find (cur_id);
		    if (uit == ulv.node_slice.end ())
		      {
			break;
		      }
		    snap_hits_++;
		    const uint32_t beg = uit->second.first;
		    const uint32_t end = uit->second.second;
		    for (uint32_t j = beg; j < end; ++j)
		      {
			node_id_t nb_id = ulv.nb_arena[j];
			float d = 0.0f;
			vec_oid nb_oid;
			bool nb_del = false;
			bool nb_found = false;
			err = eval_l0_node_meta (nb_id, d, nb_oid, nb_del, nb_found);
			if (err != NO_ERROR)
			  {
			    return err;
			  }
			if (nb_found && d < cur_dist)
			  {
			    cur_dist = d;
			    cur_id = nb_id;
			    cur_oid = nb_oid;
			    cur_deleted = nb_del;
			    improved = true;
			  }
		      }
		    continue;
		  }

		cached_node_ptr lv_node = load_node (thread_p, lv, cur_id, err);
		if (err != NO_ERROR)
		  {
		    return err;
		  }
		if (lv_node == nullptr)
		  {
		    break;
		  }
		for (node_id_t nb_id : lv_node->neighbors)
		  {
		    float d = 0.0f;
		    vec_oid nb_oid;
		    bool nb_del = false;
		    bool nb_found = false;
		    err = eval_l0_node_meta (nb_id, d, nb_oid, nb_del, nb_found);
		    if (err != NO_ERROR)
		      {
			return err;
		      }
		    if (nb_found && d < cur_dist)
		      {
			cur_dist = d;
			cur_id = nb_id;
			cur_oid = nb_oid;
			cur_deleted = nb_del;
			improved = true;
		      }
		  }
	      }
	  }

	/* Seed level 0 stateful priority queue */
	(void) visited_test_and_set (cur_id);
	visited_count_ = 1;
	hnsw_candidate seed { cur_dist, cur_id, cur_oid };
	frontier_.push (seed);
	beam_w_.push (seed);
	if (!cur_deleted && (!has_delta_ || !delta_->is_deleted (store_->index_id (), cur_id)))
	  {
	    ready_heap_.push (seed);
	  }

	initialized_ = true;
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int hnsw_iter_state::advance (cubthread::entry *thread_p, int32_t batch_size,
				std::vector<hnsw_candidate> &out_batch) noexcept
  {
    if (!initialized_)
      {
	return ER_VECTOR_INVALID_VALUE;
      }

    try
      {
	out_batch.clear ();
	if (exhausted_ || batch_size <= 0)
	  {
	    return NO_ERROR;
	  }

	int err = NO_ERROR;
	const bool strict_algo2 = (!has_filter_ && first_pass_);
	bool strict_mode = strict_algo2;
	const size_t target_ef = static_cast<size_t> (std::max<int32_t> (batch_size, cur_ef_));

	/* If an unfiltered query needed a 2nd pass (due to tombstones or MVCC invisibility),
	 * restore any pruned frontier/ready nodes so iterative expansion stays lossless. */
	if (!strict_algo2)
	  {
	    if (!overflow_frontier_.empty ())
	      {
		for (const auto &c : overflow_frontier_)
		  {
		    frontier_.push (c);
		  }
		overflow_frontier_.clear ();
	      }
	    if (!overflow_ready_.empty ())
	      {
		for (const auto &c : overflow_ready_)
		  {
		    ready_heap_.push (c);
		  }
		overflow_ready_.clear ();
	      }
	  }

	const uint64_t idx_id = store_->index_id ();
	const FlatGraphSnapshot *snap_raw = (!has_delta_) ? snap_.get () : nullptr;
	const node_id_t snap_n = (snap_raw != nullptr) ? static_cast<node_id_t> (snap_raw->num_nodes) : 0;
	const bool snap_clean = (snap_raw != nullptr && !snap_raw->has_dirty_l0.load (std::memory_order_acquire));
	const node_id_t *snap_nbs = (snap_raw != nullptr) ? snap_raw->l0_nb_arena.data () : nullptr;
	const uint32_t *snap_offs = (snap_raw != nullptr) ? snap_raw->l0_nb_offsets.data () : nullptr;
	const vec_oid *snap_oids = (snap_raw != nullptr) ? snap_raw->l0_row_oids.data () : nullptr;
	const uint8_t *snap_dels = (snap_raw != nullptr) ? snap_raw->l0_deleted.data () : nullptr;

	auto push_candidate = [&] (const hnsw_candidate &nc, bool is_live)
	{
	  if (beam_w_.size () < target_ef || nc.dist < beam_w_.top ().dist)
	    {
	      frontier_.push (nc);
	      beam_w_.push (nc);
	      if (beam_w_.size () > target_ef)
		{
		  beam_w_.pop ();
		}
	      if (is_live)
		{
		  ready_heap_.push (nc);
		}
	    }
	  else if (strict_mode)
	    {
	      overflow_frontier_.push_back (nc);
	      if (is_live)
		{
		  overflow_ready_.push_back (nc);
		}
	    }
	  else
	    {
	      frontier_.push (nc);
	      if (is_live)
		{
		  ready_heap_.push (nc);
		}
	    }
	};

	/* Standard HNSW beam search (Algorithm 2). If strict_algo2 hits high tombstone density
	 * and drains frontier_ before finding batch_size live candidates, restore overflow_frontier_
	 * and execute a second expansion attempt so advance() never returns an empty batch prematurely. */
	for (int drain_attempt = 0; drain_attempt < 2; ++drain_attempt)
	  {
	    while (!frontier_.empty () && visited_count_ < max_scan_tuples_)
	      {
		if (beam_w_.size () >= target_ef && frontier_.top ().dist > beam_w_.top ().dist
		    && static_cast<int32_t> (ready_heap_.size ()) >= batch_size)
		  {
		    break;
		  }

		hnsw_candidate cur = frontier_.top ();
		frontier_.pop ();

		/* Fast zero-lock CSR snapshot expansion path (0 mutexes, 0 hash lookups, 0 shared_ptr ops).
		 * OPT-2 / H-5: Chunked unvis_fast[64] + 4-way batched SIMD + 4-vector lookahead prefetch. */
		if (snap_raw != nullptr && cur.node_id >= 1 && cur.node_id <= snap_n
		    && (snap_clean || !snap_raw->is_l0_dirty (cur.node_id)))
		  {
		    snap_hits_++;
		    const uint32_t beg = snap_offs[static_cast<size_t> (cur.node_id)];
		    const uint32_t end = snap_offs[static_cast<size_t> (cur.node_id) + 1u];

		    node_id_t unvis_fast[64];
		    uint32_t j = beg;
		    while (j < end && visited_count_ < max_scan_tuples_)
		      {
			uint32_t nfast = 0u;
			while (j < end && visited_count_ < max_scan_tuples_ && nfast < 64u)
			  {
			    const node_id_t nb_id = snap_nbs[j++];
			    if (visited_test_and_set (nb_id))
			      {
				continue;
			      }
			    visited_count_++;
			    if (nb_id >= 1 && nb_id <= snap_n && (snap_clean || !snap_raw->is_l0_dirty (nb_id)))
			      {
				unvis_fast[nfast++] = nb_id;
			      }
			    else
			      {
				cached_node_ptr nb_l0 = load_node (thread_p, 0, nb_id, err);
				if (err != NO_ERROR)
				  {
				    return err;
				  }
				if (nb_l0 == nullptr)
				  {
				    continue;
				  }
				const float d = eval_dist_to_query (*nb_l0);
				const hnsw_candidate nc { d, nb_id, nb_l0->row_oid };
				const bool is_live = !nb_l0->is_deleted;
				push_candidate (nc, is_live);
			      }
			  }

#if defined (__GNUC__) || defined (__clang__)
			const uint32_t init_pf = (nfast < 4u) ? nfast : 4u;
			for (uint32_t p = 0u; p < init_pf; ++p)
			  {
			    __builtin_prefetch (snap_raw->l0_vec_ptr (unvis_fast[p]), 0, 1);
			  }
#endif
			uint32_t k = 0u;
			for (; k + 4u <= nfast; k += 4u)
			  {
#if defined (__GNUC__) || defined (__clang__)
			    if (k + 4u < nfast)
			      {
				const uint32_t pf_end = (k + 8u < nfast) ? (k + 8u) : nfast;
				for (uint32_t p = k + 4u; p < pf_end; ++p)
				  {
				    __builtin_prefetch (snap_raw->l0_vec_ptr (unvis_fast[p]), 0, 1);
				  }
			      }
#endif
			    float dists[4];
			    eval_flat_dist_4x (*snap_raw, &unvis_fast[k], dists);
			    snap_hits_ += 4u;
			    for (uint32_t t = 0u; t < 4u; ++t)
			      {
				const node_id_t nid = unvis_fast[k + t];
				const hnsw_candidate nc { dists[t], nid, snap_oids[static_cast<size_t> (nid)] };
				const bool is_live = (snap_dels[static_cast<size_t> (nid)] == 0u);
				push_candidate (nc, is_live);
			      }
			  }
			for (; k < nfast; ++k)
			  {
#if defined (__GNUC__) || defined (__clang__)
			    if (k + 1u < nfast)
			      {
				__builtin_prefetch (snap_raw->l0_vec_ptr (unvis_fast[k + 1u]), 0, 1);
			      }
#endif
			    const node_id_t nid = unvis_fast[k];
			    const float d = eval_flat_dist_1x (*snap_raw, nid);
			    snap_hits_++;
			    const hnsw_candidate nc { d, nid, snap_oids[static_cast<size_t> (nid)] };
			    const bool is_live = (snap_dels[static_cast<size_t> (nid)] == 0u);
			    push_candidate (nc, is_live);
			  }
		      }
		    continue;
		  }

		cached_node_ptr l0 = load_node (thread_p, 0, cur.node_id, err);
		if (err != NO_ERROR)
		  {
		    return err;
		  }
		if (l0 == nullptr)
		  {
		    continue;
		  }

		for (node_id_t nb_id : l0->neighbors)
		  {
		    if (visited_test_and_set (nb_id))
		      {
			continue;
		      }
		    visited_count_++;

		    if (snap_raw != nullptr && nb_id >= 1 && nb_id <= snap_n
			&& (snap_clean || !snap_raw->is_l0_dirty (nb_id)))
		      {
			const float d = eval_flat_dist_1x (*snap_raw, nb_id);
			snap_hits_++;
			const hnsw_candidate nc { d, nb_id, snap_oids[static_cast<size_t> (nb_id)] };
			const bool is_live = (snap_dels[static_cast<size_t> (nb_id)] == 0u);
			push_candidate (nc, is_live);
		      }
		    else
		      {
			cached_node_ptr nb_l0 = load_node (thread_p, 0, nb_id, err);
			if (err != NO_ERROR)
			  {
			    return err;
			  }
			if (nb_l0 == nullptr)
			  {
			    continue;
			  }
			const float d = eval_dist_to_query (*nb_l0);
			const hnsw_candidate nc { d, nb_id, nb_l0->row_oid };
			const bool is_live = (!nb_l0->is_deleted
					      && (!has_delta_ || !delta_->is_deleted (idx_id, nb_id)));
			push_candidate (nc, is_live);
		      }

		    if (visited_count_ >= max_scan_tuples_)
		      {
			break;
		      }
		  }
	      }

	    if (drain_attempt == 0 && strict_mode && static_cast<int32_t> (ready_heap_.size ()) < batch_size
		&& (!overflow_frontier_.empty () || !overflow_ready_.empty ()))
	      {
		for (const auto &c : overflow_ready_)
		  {
		    ready_heap_.push (c);
		  }
		overflow_ready_.clear ();
		for (const auto &c : overflow_frontier_)
		  {
		    frontier_.push (c);
		  }
		overflow_frontier_.clear ();
		strict_mode = false;
		if (static_cast<int32_t> (ready_heap_.size ()) < batch_size && !frontier_.empty ()
		    && visited_count_ < max_scan_tuples_)
		  {
		    continue;
		  }
	      }
	    break;
	  }

	out_batch.reserve (static_cast<size_t> (batch_size));
	while (!ready_heap_.empty () && static_cast<int32_t> (out_batch.size ()) < batch_size)
	  {
	    out_batch.push_back (ready_heap_.top ());
	    ready_heap_.pop ();
	  }

	first_pass_ = false;

	/* Double ef for subsequent iterative calls if caller needs more rows after WHERE/MVCC filter */
	if (cur_ef_ < max_scan_tuples_)
	  {
	    cur_ef_ = (cur_ef_ > max_scan_tuples_ / 2) ? max_scan_tuples_ : (cur_ef_ * 2);
	  }

	if (ready_heap_.empty () && overflow_ready_.empty ()
	    && ((frontier_.empty () && overflow_frontier_.empty ()) || visited_count_ >= max_scan_tuples_))
	  {
	    exhausted_ = true;
	  }

	return NO_ERROR;
      }
    catch (...)
      {
	out_batch.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  /* ==================== HnswEngine ==================== */

  int HnswEngine::insert_node (cubthread::entry *thread_p,
			       IVectorIndexStore &store,
			       VectorGraphCache *cache,
			       TxVectorDelta *delta,
			       const vec_oid &row_oid,
			       const float *fp32_vec,
			       uint16_t dim,
			       node_id_t *out_node_id,
			       uint16_t dml_ef_override) noexcept
  {
    if (!validate_fp32_elements (fp32_vec, dim))
      {
	return ER_VECTOR_INVALID_VALUE;
      }

    try
      {
	int err = NO_ERROR;
	vector_index_meta meta;
	if (!fetch_meta_through_layers (thread_p, &store, cache, delta, meta, err))
	  {
	    return err;
	  }
	if (meta.dim != dim)
	  {
	    return ER_VECTOR_DIMENSION_MISMATCH;
	  }

	node_id_t new_id = INVALID_NODE_ID;
	err = store.allocate_node_id (thread_p, new_id);
	if (err != NO_ERROR)
	  {
	    return err;
	  }

	const uint16_t safe_m = std::max<uint16_t> (meta.m, 2);
	meta.m = safe_m;
	const uint16_t eff_ef = (dml_ef_override > 0)
				? std::max<uint16_t> (safe_m, std::min<uint16_t> (meta.ef_construction, dml_ef_override))
				: std::max<uint16_t> (safe_m, meta.ef_construction);
	const int16_t new_level = sample_hnsw_level (safe_m, static_cast<uint64_t> (new_id));
	const uint64_t idx_id = store.index_id ();
	const bool next_id_advanced = (new_id + 1 > meta.next_node_id);
	if (next_id_advanced)
	  {
	    meta.next_node_id = new_id + 1;
	  }

	hnsw_node_record new_l0;
	new_l0.node_id = new_id;
	new_l0.level = 0;
	new_l0.row_oid = row_oid;
	new_l0.is_deleted = false;
	encode_node_vector (meta, fp32_vec, new_l0);

	/* First node in an empty HNSW index */
	if (meta.entry_node_id == INVALID_NODE_ID || meta.max_level < 0)
	  {
	    std::vector<hnsw_node_record> init_batch;
	    init_batch.reserve (static_cast<size_t> (new_level) + 1u);
	    for (int16_t lv = 0; lv <= new_level; ++lv)
	      {
		if (lv == 0)
		  {
		    init_batch.push_back (new_l0);
		  }
		else
		  {
		    hnsw_node_record rec;
		    rec.node_id = new_id;
		    rec.level = lv;
		    rec.row_oid = row_oid;
		    rec.is_deleted = false;
		    init_batch.push_back (std::move (rec));
		  }
	      }
	    err = store.upsert_nodes_batch (thread_p, init_batch);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    if (delta != nullptr)
	      {
		for (const auto &rec : init_batch)
		  {
		    delta->record_node (idx_id, rec);
		  }
	      }

	    meta.entry_node_id = new_id;
	    meta.max_level = new_level;
	    meta.version_epoch += 1;
	    err = store.update_meta (thread_p, meta);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    if (delta != nullptr)
	      {
		delta->record_meta (meta);
	      }
	    if (out_node_id != nullptr)
	      {
		*out_node_id = new_id;
	      }
	    return NO_ERROR;
	  }

	/* Phase 5-A: Pin FlatGraphSnapshot for zero-lock CSR + 4-way SIMD traversal & pruning.
	 * Per-node clean checks respect both snap->is_l0_dirty(id) and uncommitted TxVectorDelta
	 * (crucial for UPDATE where delta already carries the old row's delete tombstone). */
	flat_snapshot_ptr snap;
	if (cache != nullptr)
	  {
	    auto cand = cache->get_snapshot (idx_id);
	    if (cand != nullptr && cand->version_epoch == meta.version_epoch)
	      {
		snap = std::move (cand);
	      }
	  }
	const FlatGraphSnapshot *snap_raw = snap.get ();
	const node_id_t snap_n = (snap_raw != nullptr) ? static_cast<node_id_t> (snap_raw->num_nodes) : 0;
	const bool snap_clean_l0 = (snap_raw != nullptr && !snap_raw->has_dirty_l0.load (std::memory_order_acquire));
	const bool snap_upper_ok = (snap_raw != nullptr
				    && !snap_raw->has_dirty_upper.load (std::memory_order_acquire)
				    && (delta == nullptr || !delta->has_changes_for (idx_id)));

	auto is_snap_l0_clean = [&] (node_id_t id) noexcept -> bool
	{
	  if (snap_raw == nullptr || id < 1 || id > snap_n)
	    {
	      return false;
	    }
	  if (!snap_clean_l0 && snap_raw->is_l0_dirty (id))
	    {
	      return false;
	    }
	  if (delta != nullptr && (delta->is_deleted (idx_id, id) || delta->lookup_node (idx_id, 0, id) != nullptr))
	    {
	      return false;
	    }
	  return true;
	};

	SnapAnchorDistCtx new_ctx (meta, new_l0);

	auto eval_new_to_node = [&] (node_id_t id, float &out_d, vec_oid &out_oid, bool &out_found) -> int
	{
	  out_found = false;
	  if (is_snap_l0_clean (id))
	    {
	      out_d = new_ctx.dist_1x (*snap_raw, id);
	      out_oid = snap_raw->l0_row_oids[static_cast<size_t> (id)];
	      out_found = true;
	      return NO_ERROR;
	    }
	  int lerr = NO_ERROR;
	  cached_node_ptr rec = fetch_node_through_layers (thread_p, &store, cache, delta, 0, id, lerr);
	  if (lerr != NO_ERROR)
	    {
	      return lerr;
	    }
	  if (rec == nullptr)
	    {
	      return NO_ERROR;
	    }
	  out_d = eval_node_pair_dist (meta, new_l0, *rec);
	  out_oid = rec->row_oid;
	  out_found = true;
	  return NO_ERROR;
	};

	/* Greedy descent from meta.max_level down to new_level + 1 */
	node_id_t ep_id = meta.entry_node_id;
	float ep_dist = 0.0f;
	vec_oid ep_oid;
	bool ep_found = false;
	err = eval_new_to_node (ep_id, ep_dist, ep_oid, ep_found);
	if (err != NO_ERROR || !ep_found)
	  {
	    return (err != NO_ERROR) ? err : ER_FAILED;
	  }

	for (int16_t lv = meta.max_level; lv > new_level; --lv)
	  {
	    bool improved = true;
	    while (improved)
	      {
		improved = false;
		if (snap_upper_ok && lv <= snap_raw->max_level
		    && static_cast<size_t> (lv - 1) < snap_raw->upper_levels.size ())
		  {
		    const auto &ulv = snap_raw->upper_levels[static_cast<size_t> (lv - 1)];
		    auto uit = ulv.node_slice.find (ep_id);
		    if (uit == ulv.node_slice.end ())
		      {
			break;
		      }
		    const uint32_t beg = uit->second.first;
		    const uint32_t end = uit->second.second;
		    for (uint32_t j = beg; j < end; ++j)
		      {
			const node_id_t nb_id = ulv.nb_arena[j];
			float d = 0.0f;
			vec_oid nb_oid;
			bool nb_found = false;
			err = eval_new_to_node (nb_id, d, nb_oid, nb_found);
			if (err != NO_ERROR)
			  {
			    return err;
			  }
			if (nb_found && d < ep_dist)
			  {
			    ep_dist = d;
			    ep_id = nb_id;
			    ep_oid = nb_oid;
			    improved = true;
			  }
		      }
		    continue;
		  }

		cached_node_ptr lv_node = fetch_node_through_layers (thread_p, &store, cache, delta, lv, ep_id, err);
		if (err != NO_ERROR)
		  {
		    return err;
		  }
		if (lv_node == nullptr)
		  {
		    break;
		  }
		for (node_id_t nb_id : lv_node->neighbors)
		  {
		    float d = 0.0f;
		    vec_oid nb_oid;
		    bool nb_found = false;
		    err = eval_new_to_node (nb_id, d, nb_oid, nb_found);
		    if (err != NO_ERROR)
		      {
			return err;
		      }
		    if (nb_found && d < ep_dist)
		      {
			ep_dist = d;
			ep_id = nb_id;
			ep_oid = nb_oid;
			improved = true;
		      }
		  }
	      }
	  }

	/* RAII acquisition of thread-local generation-stamped visited array (0 mallocs on steady state). */
	struct ScopedInsertVisited
	{
	  bool owns_tls = false;
	  uint32_t *stamps = nullptr;
	  size_t stamps_size = 0;
	  uint32_t gen = 0;
	  std::unordered_set<node_id_t> overflow;

	  explicit ScopedInsertVisited (node_id_t max_id_hint)
	  {
	    if (!g_tls_visited.in_use)
	      {
		size_t want = (max_id_hint > 0) ? (static_cast<size_t> (max_id_hint) + 64u) : 1024u;
		if (want > TLS_VISITED_MAX_NODES)
		  {
		    want = TLS_VISITED_MAX_NODES;
		  }
		if (g_tls_visited.stamps.size () < want)
		  {
		    g_tls_visited.stamps.resize (want, 0u);
		  }
		g_tls_visited.in_use = true;
		owns_tls = true;
		stamps = g_tls_visited.stamps.data ();
		stamps_size = g_tls_visited.stamps.size ();
	      }
	  }

	  ~ScopedInsertVisited () noexcept
	  {
	    if (owns_tls)
	      {
		g_tls_visited.in_use = false;
	      }
	  }

	  void reset_for_layer ()
	  {
	    overflow.clear ();
	    if (owns_tls)
	      {
		g_tls_visited.gen += 1u;
		if (g_tls_visited.gen == 0u)
		  {
		    std::fill (g_tls_visited.stamps.begin (), g_tls_visited.stamps.end (), 0u);
		    g_tls_visited.gen = 1u;
		  }
		gen = g_tls_visited.gen;
	      }
	  }

	  bool test_and_set (node_id_t id)
	  {
	    if (owns_tls && id >= 0 && static_cast<size_t> (id) < stamps_size)
	      {
		uint32_t &slot = stamps[static_cast<size_t> (id)];
		if (slot == gen)
		  {
		    return true;
		  }
		slot = gen;
		return false;
	      }
	    return !overflow.insert (id).second;
	  }
	} visited_tbl (meta.next_node_id);

	/* Search and connect on layers min(new_level, meta.max_level) down to 0 */
	std::vector<hnsw_node_record> new_node_levels (static_cast<size_t> (new_level) + 1);
	for (int16_t lv = 0; lv <= new_level; ++lv)
	  {
	    if (lv == 0)
	      {
		new_node_levels[0] = new_l0;
	      }
	    else
	      {
		new_node_levels[static_cast<size_t> (lv)].node_id = new_id;
		new_node_levels[static_cast<size_t> (lv)].level = lv;
		new_node_levels[static_cast<size_t> (lv)].row_oid = row_oid;
		new_node_levels[static_cast<size_t> (lv)].is_deleted = false;
	      }
	  }

	/* Collect all neighbor updates across levels so we apply them in canonical ascending node_id order */
	struct pending_edge_update
	{
	  int16_t level;
	  node_id_t target_id;
	};
	std::vector<pending_edge_update> reverse_updates;
	reverse_updates.reserve (static_cast<size_t> (safe_m) * 3u);

	const int16_t top_connect_lv = std::min<int16_t> (new_level, meta.max_level);
	for (int16_t lv = top_connect_lv; lv >= 0; --lv)
	  {
	    visited_tbl.reset_for_layer ();
	    std::priority_queue<hnsw_candidate, std::vector<hnsw_candidate>, hnsw_min_dist_cmp> cands;
	    std::priority_queue<hnsw_candidate, std::vector<hnsw_candidate>, hnsw_max_dist_cmp> top_w;

	    (void) visited_tbl.test_and_set (ep_id);
	    cands.push ({ ep_dist, ep_id, ep_oid });
	    top_w.push ({ ep_dist, ep_id, ep_oid });

	    auto push_beam = [&] (float d, node_id_t nid, const vec_oid &noid)
	    {
	      if (top_w.size () < eff_ef || d < top_w.top ().dist)
		{
		  cands.push ({ d, nid, noid });
		  top_w.push ({ d, nid, noid });
		  if (top_w.size () > eff_ef)
		    {
		      top_w.pop ();
		    }
		}
	    };

	    auto expand_neighbors = [&] (const node_id_t *nb_ptr, size_t nb_cnt) -> int
	    {
	      node_id_t unvis_fast[64];
	      size_t j = 0u;
	      while (j < nb_cnt)
		{
		  uint32_t nfast = 0u;
		  while (j < nb_cnt && nfast < 64u)
		    {
		      const node_id_t nb_id = nb_ptr[j++];
		      if (visited_tbl.test_and_set (nb_id))
			{
			  continue;
			}
		      if (is_snap_l0_clean (nb_id))
			{
			  unvis_fast[nfast++] = nb_id;
			}
		      else
			{
			  cached_node_ptr nb_l0 =
			    fetch_node_through_layers (thread_p, &store, cache, delta, 0, nb_id, err);
			  if (err != NO_ERROR)
			    {
			      return err;
			    }
			  if (nb_l0 == nullptr)
			    {
			      continue;
			    }
			  const float d = eval_node_pair_dist (meta, new_l0, *nb_l0);
			  push_beam (d, nb_id, nb_l0->row_oid);
			}
		    }

#if defined (__GNUC__) || defined (__clang__)
		  const uint32_t init_pf = (nfast < 4u) ? nfast : 4u;
		  for (uint32_t p = 0u; p < init_pf; ++p)
		    {
		      __builtin_prefetch (snap_raw->l0_vec_ptr (unvis_fast[p]), 0, 1);
		    }
#endif
		  uint32_t k = 0u;
		  for (; k + 4u <= nfast; k += 4u)
		    {
#if defined (__GNUC__) || defined (__clang__)
		      if (k + 4u < nfast)
			{
			  const uint32_t pf_end = (k + 8u < nfast) ? (k + 8u) : nfast;
			  for (uint32_t p = k + 4u; p < pf_end; ++p)
			    {
			      __builtin_prefetch (snap_raw->l0_vec_ptr (unvis_fast[p]), 0, 1);
			    }
			}
#endif
		      float dists[4];
		      new_ctx.dist_4x (*snap_raw, &unvis_fast[k], dists);
		      for (uint32_t t = 0u; t < 4u; ++t)
			{
			  const node_id_t nid = unvis_fast[k + t];
			  push_beam (dists[t], nid, snap_raw->l0_row_oids[static_cast<size_t> (nid)]);
			}
		    }
		  for (; k < nfast; ++k)
		    {
		      const node_id_t nid = unvis_fast[k];
		      const float d = new_ctx.dist_1x (*snap_raw, nid);
		      push_beam (d, nid, snap_raw->l0_row_oids[static_cast<size_t> (nid)]);
		    }
		}
	      return NO_ERROR;
	    };

	    while (!cands.empty ())
	      {
		hnsw_candidate c = cands.top ();
		cands.pop ();
		if (c.dist > top_w.top ().dist && top_w.size () >= eff_ef)
		  {
		    break;
		  }

		if (lv == 0 && is_snap_l0_clean (c.node_id))
		  {
		    const uint32_t beg = snap_raw->l0_nb_offsets[static_cast<size_t> (c.node_id)];
		    const uint32_t end = snap_raw->l0_nb_offsets[static_cast<size_t> (c.node_id) + 1u];
		    if (end > beg)
		      {
			err = expand_neighbors (snap_raw->l0_nb_arena.data () + beg, end - beg);
			if (err != NO_ERROR)
			  {
			    return err;
			  }
		      }
		    continue;
		  }
		if (lv > 0 && snap_upper_ok && lv <= snap_raw->max_level
		    && static_cast<size_t> (lv - 1) < snap_raw->upper_levels.size ())
		  {
		    const auto &ulv = snap_raw->upper_levels[static_cast<size_t> (lv - 1)];
		    auto uit = ulv.node_slice.find (c.node_id);
		    if (uit != ulv.node_slice.end () && uit->second.second > uit->second.first)
		      {
			err = expand_neighbors (ulv.nb_arena.data () + uit->second.first,
						uit->second.second - uit->second.first);
			if (err != NO_ERROR)
			  {
			    return err;
			  }
		      }
		    continue;
		  }

		cached_node_ptr c_lv = fetch_node_through_layers (thread_p, &store, cache, delta, lv, c.node_id, err);
		if (err != NO_ERROR)
		  {
		    return err;
		  }
		if (c_lv == nullptr || c_lv->neighbors.empty ())
		  {
		    continue;
		  }
		err = expand_neighbors (c_lv->neighbors.data (), c_lv->neighbors.size ());
		if (err != NO_ERROR)
		  {
		    return err;
		  }
	      }

	    std::vector<hnsw_candidate> w_vec;
	    w_vec.reserve (top_w.size ());
	    while (!top_w.empty ())
	      {
		w_vec.push_back (top_w.top ());
		top_w.pop ();
	      }

	    const size_t max_m = (lv == 0) ? static_cast<size_t> (meta.m) * 2 : static_cast<size_t> (meta.m);
	    std::vector<node_id_t> chosen =
	      select_neighbors_heuristic (thread_p, &store, cache, delta, meta, w_vec, max_m, err,
					  snap_raw, &new_l0);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    new_node_levels[static_cast<size_t> (lv)].neighbors = chosen;

	    for (node_id_t nb_id : chosen)
	      {
		reverse_updates.push_back ({ lv, nb_id });
	      }

	    /* Best candidate becomes entry point for next lower layer */
	    if (!w_vec.empty ())
	      {
		auto best_it = std::min_element (w_vec.begin (), w_vec.end (),
		[] (const hnsw_candidate &a, const hnsw_candidate &b) {
		  return a.dist < b.dist;
		});
		ep_id = best_it->node_id;
		ep_dist = best_it->dist;
		ep_oid = best_it->row_oid;
	      }
	  }

	/* Canonical ascending (level, target_id) ordering before mutating neighbor rows (ADR-VEC-001) */
	std::sort (reverse_updates.begin (), reverse_updates.end (),
	[] (const pending_edge_update &a, const pending_edge_update &b) {
	  if (a.level != b.level)
	    {
	      return a.level < b.level;
	    }
	  return a.target_id < b.target_id;
	});

	/* Build single batched write list: new node levels + updated reverse-edge neighbor rows. */
	std::vector<hnsw_node_record> batch_upserts;
	batch_upserts.reserve (new_node_levels.size () + reverse_updates.size ());
	for (int16_t lv = 0; lv <= new_level; ++lv)
	  {
	    batch_upserts.push_back (new_node_levels[static_cast<size_t> (lv)]);
	  }

	/* Phase 5-A: Lazy reverse-edge pruning margin (+4 slack cuts O(M^2) heuristic calls by ~80%). */
	constexpr size_t REVERSE_PRUNE_SLACK = 4u;
	for (const auto &upd : reverse_updates)
	  {
	    hnsw_node_record nb_rec;
	    bool got_nb = false;
	    if (upd.level == 0 && is_snap_l0_clean (upd.target_id))
	      {
		const size_t tid = static_cast<size_t> (upd.target_id);
		nb_rec.node_id = upd.target_id;
		nb_rec.level = 0;
		nb_rec.row_oid = snap_raw->l0_row_oids[tid];
		nb_rec.is_deleted = (snap_raw->l0_deleted[tid] != 0u);
		if (snap_raw->l0_qmins.size () > tid)
		  {
		    nb_rec.q_min = snap_raw->l0_qmins[tid];
		    nb_rec.q_scale = snap_raw->l0_qscales[tid];
		  }
		const uint8_t *vp = snap_raw->l0_vec_ptr (upd.target_id);
		nb_rec.vec_bytes.assign (vp, vp + snap_raw->vec_bytes_len);
		const uint32_t beg = snap_raw->l0_nb_offsets[tid];
		const uint32_t end = snap_raw->l0_nb_offsets[tid + 1u];
		nb_rec.neighbors.assign (snap_raw->l0_nb_arena.data () + beg,
					 snap_raw->l0_nb_arena.data () + end);
		got_nb = true;
	      }
	    else
	      {
		cached_node_ptr nb_rec_ptr =
		  fetch_node_through_layers (thread_p, &store, cache, delta, upd.level, upd.target_id, err);
		if (err != NO_ERROR)
		  {
		    return err;
		  }
		if (nb_rec_ptr != nullptr)
		  {
		    nb_rec = *nb_rec_ptr;
		    got_nb = true;
		  }
	      }
	    if (!got_nb)
	      {
		continue;
	      }
	    if (std::find (nb_rec.neighbors.begin (), nb_rec.neighbors.end (), new_id) != nb_rec.neighbors.end ())
	      {
		continue;
	      }
	    nb_rec.neighbors.push_back (new_id);

	    const size_t max_m = (upd.level == 0) ? static_cast<size_t> (meta.m) * 2 : static_cast<size_t> (meta.m);
	    if (nb_rec.neighbors.size () > max_m + REVERSE_PRUNE_SLACK)
	      {
		const bool target_in_snap = is_snap_l0_clean (upd.target_id);
		cached_node_ptr nb_l0_owned;
		const hnsw_node_record *nb_l0_ptr = nullptr;
		if (!target_in_snap)
		  {
		    if (upd.level == 0)
		      {
			nb_l0_ptr = &nb_rec;
		      }
		    else
		      {
			nb_l0_owned =
			  fetch_node_through_layers (thread_p, &store, cache, delta, 0, upd.target_id, err);
			if (err != NO_ERROR)
			  {
			    return err;
			  }
			nb_l0_ptr = nb_l0_owned.get ();
		      }
		  }

		if (target_in_snap || nb_l0_ptr != nullptr)
		  {
		    std::vector<hnsw_candidate> nb_cands;
		    nb_cands.reserve (nb_rec.neighbors.size ());
		    for (node_id_t cid : nb_rec.neighbors)
		      {
			if (cid == new_id)
			  {
			    const float d = target_in_snap
					    ? new_ctx.dist_1x (*snap_raw, upd.target_id)
					    : eval_node_pair_dist (meta, *nb_l0_ptr, new_l0);
			    nb_cands.push_back ({ d, cid, new_l0.row_oid });
			  }
			else if (target_in_snap && is_snap_l0_clean (cid))
			  {
			    const float d = eval_snap_pair_dist (meta, *snap_raw, upd.target_id, cid);
			    nb_cands.push_back ({ d, cid, snap_raw->l0_row_oids[static_cast<size_t> (cid)] });
			  }
			else if (is_snap_l0_clean (cid))
			  {
			    const size_t ic = static_cast<size_t> (cid);
			    const float qmc = (snap_raw->l0_qmins.size () > ic) ? snap_raw->l0_qmins[ic] : 0.0f;
			    const float qsc = (snap_raw->l0_qscales.size () > ic) ? snap_raw->l0_qscales[ic] : 0.0f;
			    const float d = eval_raw_pair_dist (meta,
								nb_l0_ptr->vec_bytes.data (),
								nb_l0_ptr->vec_bytes.size (),
								nb_l0_ptr->q_min, nb_l0_ptr->q_scale,
								snap_raw->l0_vec_ptr (cid),
								snap_raw->vec_bytes_len, qmc, qsc);
			    nb_cands.push_back ({ d, cid, snap_raw->l0_row_oids[ic] });
			  }
			else
			  {
			    cached_node_ptr cl0 =
			      fetch_node_through_layers (thread_p, &store, cache, delta, 0, cid, err);
			    if (err != NO_ERROR)
			      {
				return err;
			      }
			    if (cl0 != nullptr)
			      {
				float d = 0.0f;
				if (target_in_snap)
				  {
				    const size_t it = static_cast<size_t> (upd.target_id);
				    const float qmt = (snap_raw->l0_qmins.size () > it) ? snap_raw->l0_qmins[it] : 0.0f;
				    const float qst = (snap_raw->l0_qscales.size () > it) ? snap_raw->l0_qscales[it] : 0.0f;
				    d = eval_raw_pair_dist (meta,
							    snap_raw->l0_vec_ptr (upd.target_id),
							    snap_raw->vec_bytes_len, qmt, qst,
							    cl0->vec_bytes.data (), cl0->vec_bytes.size (),
							    cl0->q_min, cl0->q_scale);
				  }
				else
				  {
				    d = eval_node_pair_dist (meta, *nb_l0_ptr, *cl0);
				  }
				nb_cands.push_back ({ d, cid, cl0->row_oid });
			      }
			  }
		      }
		    nb_rec.neighbors =
		      select_neighbors_heuristic (thread_p, &store, cache, delta, meta, nb_cands, max_m, err,
						  snap_raw, &new_l0);
		    if (err != NO_ERROR)
		      {
			return err;
		      }
		  }
	      }

	    batch_upserts.push_back (std::move (nb_rec));
	  }

	/* Phase 5-A: Persist new node + all reverse-edge updates in ONE batched store call. */
	err = store.upsert_nodes_batch (thread_p, batch_upserts);
	if (err != NO_ERROR)
	  {
	    return err;
	  }
	if (delta != nullptr)
	  {
	    for (const auto &rec : batch_upserts)
	      {
		delta->record_node (idx_id, rec);
	      }
	  }

	/* Persist meta whenever entry point/max_level changes OR next_node_id advanced so
	 * restart/crash recovery never re-allocates already committed node_ids.
	 * Keep version_epoch unchanged on incremental DML (publish_to_cache marks affected
	 * L0 bits / has_dirty_upper so FlatGraphSnapshot stays active for all clean nodes). */
	if (new_level > meta.max_level || next_id_advanced)
	  {
	    if (new_level > meta.max_level)
	      {
		meta.entry_node_id = new_id;
		meta.max_level = new_level;
	      }
	    err = store.update_meta (thread_p, meta);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    if (delta != nullptr)
	      {
		delta->record_meta (meta);
	      }
	  }

	if (out_node_id != nullptr)
	  {
	    *out_node_id = new_id;
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int HnswEngine::delete_by_row_oid (cubthread::entry *thread_p,
				     IVectorIndexStore &store,
				     TxVectorDelta *delta,
				     const vec_oid &row_oid) noexcept
  {
    try
      {
	node_id_t node_id = INVALID_NODE_ID;
	int16_t max_lv = 0;
	bool found = false;
	int err = store.find_node_by_row_oid (thread_p, row_oid, node_id, max_lv, found);
	if (err != NO_ERROR || !found)
	  {
	    return err;
	  }
	err = store.mark_deleted (thread_p, node_id, max_lv);
	if (err != NO_ERROR)
	  {
	    return err;
	  }
	if (delta != nullptr)
	  {
	    delta->record_delete (store.index_id (), node_id, max_lv);
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int HnswEngine::encode_node_for_bulk (const vector_index_meta &meta,
					node_id_t id,
					const vec_oid &row_oid,
					const float *fp32_vec,
					uint16_t dim,
					hnsw_node_record &out_l0) noexcept
  {
    try
      {
	if (fp32_vec == nullptr || dim != meta.dim)
	  {
	    return ER_VECTOR_DIMENSION_MISMATCH;
	  }
	if (!validate_fp32_elements (fp32_vec, dim))
	  {
	    return ER_VECTOR_INVALID_VALUE;
	  }
	out_l0.node_id = id;
	out_l0.level = 0;
	out_l0.row_oid = row_oid;
	out_l0.is_deleted = false;
	encode_node_vector (meta, fp32_vec, out_l0);
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int HnswEngine::bulk_build (cubthread::entry *thread_p,
			      IVectorIndexStore &store,
			      VectorGraphCache *cache,
			      const vector_index_meta &initial_meta,
			      const std::vector<bulk_vector_item> &items,
			      int num_threads) noexcept
  {
    try
      {
	vector_index_meta meta = initial_meta;
	const size_t n = items.size ();

	/* Train PQ8 codebook in parallel when quantization == PQ8 and sufficient training rows exist. */
	if (meta.quantization == static_cast<uint8_t> (elem_type::PQ8) && n >= 16)
	  {
	    std::vector<const float *> samples;
	    samples.reserve (n);
	    for (size_t i = 0; i < n; ++i)
	      {
		if (items[i].fp32.size () != meta.dim)
		  {
		    return ER_VECTOR_DIMENSION_MISMATCH;
		  }
		if (!validate_fp32_elements (items[i].fp32.data (), meta.dim))
		  {
		    return ER_VECTOR_INVALID_VALUE;
		  }
		samples.push_back (items[i].fp32.data ());
	      }
	    auto cb = std::make_shared<PqCodebook> ();
	    if (cb->train (samples, meta.dim, meta.metric, num_threads))
	      {
		meta.pq_codebook = std::move (cb);
	      }
	  }

	std::vector<hnsw_node_record> encoded;
	encoded.resize (n);
	for (size_t i = 0; i < n; ++i)
	  {
	    int err = encode_node_for_bulk (meta, static_cast<node_id_t> (i + 1), items[i].row_oid,
					    items[i].fp32.data (), static_cast<uint16_t> (items[i].fp32.size ()),
					    encoded[i]);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	  }

	return bulk_build_encoded (thread_p, store, cache, meta, encoded, num_threads, 0);
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int HnswEngine::bulk_build_encoded (cubthread::entry *thread_p,
				      IVectorIndexStore &store,
				      VectorGraphCache *cache,
				      const vector_index_meta &initial_meta,
				      std::vector<hnsw_node_record> &encoded_nodes,
				      int num_threads,
				      size_t cache_warm_limit_bytes) noexcept
  {
    try
      {
	vector_index_meta meta = initial_meta;
	meta.index_id = store.index_id ();
	meta.entry_node_id = INVALID_NODE_ID;
	meta.max_level = -1;
	meta.next_node_id = 1;

	const size_t n = encoded_nodes.size ();
	if (n == 0)
	  {
	    int err = store.update_meta (thread_p, meta);
	    if (err == NO_ERROR && cache != nullptr)
	      {
		cache->invalidate_index (meta.index_id);
		cache->put_meta (meta);
	      }
	    return err;
	  }

	struct mem_node
	{
	  hnsw_node_record l0;
	  int16_t max_lv;
	  std::vector<std::vector<node_id_t>> links; /* links[lv] */
	  std::mutex mtx;
	};

	std::vector<std::unique_ptr<mem_node>> nodes (n);
	for (size_t i = 0; i < n; ++i)
	  {
	    auto mn = std::make_unique<mem_node> ();
	    mn->l0 = std::move (encoded_nodes[i]);
	    mn->l0.node_id = static_cast<node_id_t> (i + 1);
	    mn->l0.level = 0;
	    mn->l0.is_deleted = false;
	    mn->max_lv = sample_hnsw_level (meta.m, static_cast<uint64_t> (i + 1));
	    mn->links.resize (static_cast<size_t> (mn->max_lv) + 1);
	    nodes[i] = std::move (mn);
	  }
	encoded_nodes.clear ();
	encoded_nodes.shrink_to_fit ();

	/* OPT-1 / OPT-2 / H-1..H-4: Precompute per-node metadata in double (1-based index 1..n)
	 * so both bulk_build_encoded() and the installed FlatGraphSnapshot share zero-copy arrays. */
	const bool is_int8_q = (meta.quantization == static_cast<uint8_t> (elem_type::INT8));
	const bool is_fp16_q = (meta.quantization == static_cast<uint8_t> (elem_type::FP16));
	const bool is_fp32_q = (meta.quantization == static_cast<uint8_t> (elem_type::FP32));
	const bool is_dot_metric = (meta.metric == distance_metric::COSINE
				    || meta.metric == distance_metric::L2
				    || meta.metric == distance_metric::NEG_INNER_PRODUCT);
	const bool need_norm_inv = (meta.metric == distance_metric::COSINE)
				   && (is_int8_q || is_fp16_q || is_fp32_q);
	const bool need_norm_sq = (meta.metric == distance_metric::L2) && is_int8_q;
	const bool need_int8_dot_meta = is_int8_q && is_dot_metric;

	std::vector<float> build_norm_inv;
	std::vector<float> build_norm_sq;
	std::vector<int32_t> build_sum_b;
	std::vector<float> build_cb;
	if (need_norm_inv)
	  {
	    build_norm_inv.assign (n + 1u, 0.0f);
	  }
	if (need_norm_sq)
	  {
	    build_norm_sq.assign (n + 1u, std::numeric_limits<float>::infinity ());
	  }
	if (need_int8_dot_meta)
	  {
	    build_sum_b.assign (n + 1u, 0);
	    build_cb.assign (n + 1u, 0.0f);
	  }

	if (need_int8_dot_meta || need_norm_inv)
	  {
	    const uint16_t dim = meta.dim;
	    for (size_t i = 0; i < n; ++i)
	      {
		const size_t id = i + 1u;
		const auto &vb = nodes[i]->l0.vec_bytes;
		if (is_int8_q && vb.size () >= dim)
		  {
		    const int8_t *v = reinterpret_cast<const int8_t *> (vb.data ());
		    const double qmin = static_cast<double> (nodes[i]->l0.q_min);
		    const double qscale = static_cast<double> (nodes[i]->l0.q_scale);
		    const double cb_d = qmin + 127.0 * qscale;
		    int32_t sb = 0;
		    double nsq = 0.0;
		    for (uint16_t d = 0; d < dim; ++d)
		      {
			const int32_t qv = static_cast<int32_t> (v[d]);
			sb += qv;
			if (need_norm_inv || need_norm_sq)
			  {
			    const double r = cb_d + qscale * static_cast<double> (qv);
			    nsq += r * r;
			  }
		      }
		    build_sum_b[id] = sb;
		    build_cb[id] = static_cast<float> (cb_d);
		    if (need_norm_inv)
		      {
			const float ninv = (nsq > 0.0 && std::isfinite (nsq))
					   ? static_cast<float> (1.0 / std::sqrt (nsq)) : 0.0f;
			build_norm_inv[id] = std::isfinite (ninv) ? ninv : 0.0f;
		      }
		    if (need_norm_sq)
		      {
			build_norm_sq[id] = static_cast<float> (nsq);
		      }
		  }
		else if (is_fp16_q && need_norm_inv && vb.size () >= static_cast<size_t> (dim) * sizeof (uint16_t))
		  {
		    const uint16_t *v = reinterpret_cast<const uint16_t *> (vb.data ());
		    double nsq = 0.0;
		    for (uint16_t d = 0; d < dim; ++d)
		      {
			const double r = static_cast<double> (fp16_to_fp32 (v[d]));
			nsq += r * r;
		      }
		    const float ninv = (nsq > 0.0 && std::isfinite (nsq))
				       ? static_cast<float> (1.0 / std::sqrt (nsq)) : 0.0f;
		    build_norm_inv[id] = std::isfinite (ninv) ? ninv : 0.0f;
		  }
		else if (is_fp32_q && need_norm_inv && vb.size () >= static_cast<size_t> (dim) * sizeof (float))
		  {
		    const float *v = reinterpret_cast<const float *> (vb.data ());
		    double nsq = 0.0;
		    for (uint16_t d = 0; d < dim; ++d)
		      {
			const double r = static_cast<double> (v[d]);
			nsq += r * r;
		      }
		    const float ninv = (nsq > 0.0 && std::isfinite (nsq))
				       ? static_cast<float> (1.0 / std::sqrt (nsq)) : 0.0f;
		    build_norm_inv[id] = std::isfinite (ninv) ? ninv : 0.0f;
		  }
	      }
	  }

	/* Seed entry point with node 0 (node_id = 1) */
	std::mutex ep_mtx;
	node_id_t global_ep = 1;
	int16_t global_max_lv = nodes[0]->max_lv;
	const simd_ops &simd = get_simd_ops ();

	auto dist_fn = [&] (size_t idx_a, size_t idx_b) noexcept -> float {
	  if (!is_dot_metric)
	    {
	      return eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b]->l0);
	    }
	  const uint16_t dim = meta.dim;
	  const auto &va = nodes[idx_a]->l0.vec_bytes;
	  const auto &vb = nodes[idx_b]->l0.vec_bytes;
	  if (is_int8_q && need_int8_dot_meta && va.size () >= dim && vb.size () >= dim)
	    {
	      /* H-3: Symmetric exact 8-bit dot_i8_i8 during bulk build (zero 7-bit asymmetry). */
	      const int32_t idot = simd.dot_i8_i8 (reinterpret_cast<const int8_t *> (va.data ()),
						   reinterpret_cast<const int8_t *> (vb.data ()), dim);
	      const size_t ida = idx_a + 1u;
	      const size_t idb = idx_b + 1u;
	      const double ca = static_cast<double> (build_cb[ida]);
	      const double sa = static_cast<double> (nodes[idx_a]->l0.q_scale);
	      const double cb = static_cast<double> (build_cb[idb]);
	      const double sb = static_cast<double> (nodes[idx_b]->l0.q_scale);
	      const double dot = static_cast<double> (dim) * ca * cb
				 + ca * sb * static_cast<double> (build_sum_b[idb])
				 + sa * cb * static_cast<double> (build_sum_b[ida])
				 + sa * sb * static_cast<double> (idot);
	      if (meta.metric == distance_metric::COSINE)
		{
		  const float na_inv = build_norm_inv[ida];
		  const float nb_inv = build_norm_inv[idb];
		  if (na_inv == 0.0f || nb_inv == 0.0f || !std::isfinite (dot))
		    {
		      return eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b]->l0);
		    }
		  double sim = dot * static_cast<double> (na_inv) * static_cast<double> (nb_inv);
		  if (!std::isfinite (sim))
		    {
		      return eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b]->l0);
		    }
		  if (sim > 1.0)
		    {
		      sim = 1.0;
		    }
		  else if (sim < -1.0)
		    {
		      sim = -1.0;
		    }
		  return static_cast<float> (1.0 - sim);
		}
	      if (meta.metric == distance_metric::L2)
		{
		  const float na_sq = build_norm_sq[ida];
		  const float nb_sq = build_norm_sq[idb];
		  if (!std::isfinite (dot) || !std::isfinite (na_sq) || !std::isfinite (nb_sq))
		    {
		      return eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b]->l0);
		    }
		  const double l2_sq = static_cast<double> (na_sq) + static_cast<double> (nb_sq) - 2.0 * dot;
		  return (l2_sq > 0.0) ? static_cast<float> (std::sqrt (l2_sq)) : 0.0f;
		}
	      return std::isfinite (dot) ? static_cast<float> (-dot)
					 : eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b]->l0);
	    }
	  if (is_fp16_q && meta.metric == distance_metric::COSINE && need_norm_inv
	      && simd.neg_ip_fp16 != nullptr
	      && va.size () >= static_cast<size_t> (dim) * sizeof (uint16_t)
	      && vb.size () >= static_cast<size_t> (dim) * sizeof (uint16_t))
	    {
	      const float na_inv = build_norm_inv[idx_a + 1u];
	      const float nb_inv = build_norm_inv[idx_b + 1u];
	      if (na_inv == 0.0f || nb_inv == 0.0f)
		{
		  return eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b]->l0);
		}
	      const float dot = -simd.neg_ip_fp16 (reinterpret_cast<const uint16_t *> (va.data ()),
						   reinterpret_cast<const uint16_t *> (vb.data ()), dim);
	      if (!std::isfinite (dot))
		{
		  return eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b]->l0);
		}
	      double sim = static_cast<double> (dot) * static_cast<double> (na_inv) * static_cast<double> (nb_inv);
	      if (!std::isfinite (sim))
		{
		  return eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b]->l0);
		}
	      if (sim > 1.0)
		{
		  sim = 1.0;
		}
	      else if (sim < -1.0)
		{
		  sim = -1.0;
		}
	      return static_cast<float> (1.0 - sim);
	    }
	  if (is_fp32_q && meta.metric == distance_metric::COSINE && need_norm_inv
	      && va.size () >= static_cast<size_t> (dim) * sizeof (float)
	      && vb.size () >= static_cast<size_t> (dim) * sizeof (float))
	    {
	      const float na_inv = build_norm_inv[idx_a + 1u];
	      const float nb_inv = build_norm_inv[idx_b + 1u];
	      if (na_inv == 0.0f || nb_inv == 0.0f)
		{
		  return eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b]->l0);
		}
	      const float dot = -simd.neg_ip_fp32 (reinterpret_cast<const float *> (va.data ()),
						   reinterpret_cast<const float *> (vb.data ()), dim);
	      if (!std::isfinite (dot))
		{
		  return eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b]->l0);
		}
	      double sim = static_cast<double> (dot) * static_cast<double> (na_inv) * static_cast<double> (nb_inv);
	      if (!std::isfinite (sim))
		{
		  return eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b]->l0);
		}
	      if (sim > 1.0)
		{
		  sim = 1.0;
		}
	      else if (sim < -1.0)
		{
		  sim = -1.0;
		}
	      return static_cast<float> (1.0 - sim);
	    }
	  return eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b]->l0);
	};

	auto dist_4x_fn = [&] (size_t idx_a, const size_t idx_b[4], float out[4]) noexcept {
	  if (!is_dot_metric)
	    {
	      for (int k = 0; k < 4; ++k)
		{
		  out[k] = dist_fn (idx_a, idx_b[k]);
		}
	      return;
	    }
	  const uint16_t dim = meta.dim;
	  const auto &va = nodes[idx_a]->l0.vec_bytes;
	  if (is_int8_q && need_int8_dot_meta && va.size () >= dim
	      && nodes[idx_b[0]]->l0.vec_bytes.size () >= dim
	      && nodes[idx_b[1]]->l0.vec_bytes.size () >= dim
	      && nodes[idx_b[2]]->l0.vec_bytes.size () >= dim
	      && nodes[idx_b[3]]->l0.vec_bytes.size () >= dim)
	    {
	      int32_t idots[4];
	      simd.dot_i8_i8_4x (reinterpret_cast<const int8_t *> (va.data ()),
				 reinterpret_cast<const int8_t *> (nodes[idx_b[0]]->l0.vec_bytes.data ()),
				 reinterpret_cast<const int8_t *> (nodes[idx_b[1]]->l0.vec_bytes.data ()),
				 reinterpret_cast<const int8_t *> (nodes[idx_b[2]]->l0.vec_bytes.data ()),
				 reinterpret_cast<const int8_t *> (nodes[idx_b[3]]->l0.vec_bytes.data ()),
				 dim, idots);
	      const size_t ida = idx_a + 1u;
	      const double ca = static_cast<double> (build_cb[ida]);
	      const double sa = static_cast<double> (nodes[idx_a]->l0.q_scale);
	      const double dim_ca = static_cast<double> (dim) * ca;
	      const double sa_sum_a = sa * static_cast<double> (build_sum_b[ida]);
	      for (int k = 0; k < 4; ++k)
		{
		  const size_t idb = idx_b[k] + 1u;
		  const double cb = static_cast<double> (build_cb[idb]);
		  const double sb = static_cast<double> (nodes[idx_b[k]]->l0.q_scale);
		  const double dot = dim_ca * cb
				     + ca * sb * static_cast<double> (build_sum_b[idb])
				     + sa_sum_a * cb
				     + sa * sb * static_cast<double> (idots[k]);
		  if (meta.metric == distance_metric::COSINE)
		    {
		      const float na_inv = build_norm_inv[ida];
		      const float nb_inv = build_norm_inv[idb];
		      if (na_inv == 0.0f || nb_inv == 0.0f || !std::isfinite (dot))
			{
			  out[k] = eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b[k]]->l0);
			}
		      else
			{
			  double sim = dot * static_cast<double> (na_inv) * static_cast<double> (nb_inv);
			  if (!std::isfinite (sim))
			    {
			      out[k] = eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b[k]]->l0);
			    }
			  else
			    {
			      if (sim > 1.0)
				{
				  sim = 1.0;
				}
			      else if (sim < -1.0)
				{
				  sim = -1.0;
				}
			      out[k] = static_cast<float> (1.0 - sim);
			    }
			}
		    }
		  else if (meta.metric == distance_metric::L2)
		    {
		      const float na_sq = build_norm_sq[ida];
		      const float nb_sq = build_norm_sq[idb];
		      if (!std::isfinite (dot) || !std::isfinite (na_sq) || !std::isfinite (nb_sq))
			{
			  out[k] = eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b[k]]->l0);
			}
		      else
			{
			  const double l2_sq = static_cast<double> (na_sq) + static_cast<double> (nb_sq) - 2.0 * dot;
			  out[k] = (l2_sq > 0.0) ? static_cast<float> (std::sqrt (l2_sq)) : 0.0f;
			}
		    }
		  else
		    {
		      out[k] = std::isfinite (dot) ? static_cast<float> (-dot)
						   : eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b[k]]->l0);
		    }
		}
	      return;
	    }
	  if (is_fp16_q)
	    {
	      const size_t need = static_cast<size_t> (dim) * sizeof (uint16_t);
	      if (va.size () >= need
		  && nodes[idx_b[0]]->l0.vec_bytes.size () >= need
		  && nodes[idx_b[1]]->l0.vec_bytes.size () >= need
		  && nodes[idx_b[2]]->l0.vec_bytes.size () >= need
		  && nodes[idx_b[3]]->l0.vec_bytes.size () >= need)
		{
		  const uint16_t *pa = reinterpret_cast<const uint16_t *> (va.data ());
		  const uint16_t *p0 = reinterpret_cast<const uint16_t *> (nodes[idx_b[0]]->l0.vec_bytes.data ());
		  const uint16_t *p1 = reinterpret_cast<const uint16_t *> (nodes[idx_b[1]]->l0.vec_bytes.data ());
		  const uint16_t *p2 = reinterpret_cast<const uint16_t *> (nodes[idx_b[2]]->l0.vec_bytes.data ());
		  const uint16_t *p3 = reinterpret_cast<const uint16_t *> (nodes[idx_b[3]]->l0.vec_bytes.data ());
		  if (meta.metric == distance_metric::L2)
		    {
		      float sqs[4];
		      simd.l2_sq_fp16_4x (pa, p0, p1, p2, p3, dim, sqs);
		      for (int k = 0; k < 4; ++k)
			{
			  out[k] = std::isfinite (sqs[k])
				   ? ((sqs[k] > 0.0f) ? std::sqrt (sqs[k]) : 0.0f)
				   : eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b[k]]->l0);
			}
		      return;
		    }
		  float dots[4];
		  simd.dot_fp16_4x (pa, p0, p1, p2, p3, dim, dots);
		  if (meta.metric == distance_metric::NEG_INNER_PRODUCT)
		    {
		      for (int k = 0; k < 4; ++k)
			{
			  out[k] = std::isfinite (dots[k])
				   ? -dots[k]
				   : eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b[k]]->l0);
			}
		      return;
		    }
		  const float na_inv = build_norm_inv[idx_a + 1u];
		  for (int k = 0; k < 4; ++k)
		    {
		      const float nb_inv = build_norm_inv[idx_b[k] + 1u];
		      if (na_inv == 0.0f || nb_inv == 0.0f || !std::isfinite (dots[k]))
			{
			  out[k] = eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b[k]]->l0);
			}
		      else
			{
			  double sim = static_cast<double> (dots[k]) * static_cast<double> (na_inv)
				       * static_cast<double> (nb_inv);
			  if (!std::isfinite (sim))
			    {
			      out[k] = eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b[k]]->l0);
			    }
			  else
			    {
			      if (sim > 1.0)
				{
				  sim = 1.0;
				}
			      else if (sim < -1.0)
				{
				  sim = -1.0;
				}
			      out[k] = static_cast<float> (1.0 - sim);
			    }
			}
		    }
		  return;
		}
	    }
	  if (is_fp32_q)
	    {
	      const size_t need = static_cast<size_t> (dim) * sizeof (float);
	      if (va.size () >= need
		  && nodes[idx_b[0]]->l0.vec_bytes.size () >= need
		  && nodes[idx_b[1]]->l0.vec_bytes.size () >= need
		  && nodes[idx_b[2]]->l0.vec_bytes.size () >= need
		  && nodes[idx_b[3]]->l0.vec_bytes.size () >= need)
		{
		  const float *pa = reinterpret_cast<const float *> (va.data ());
		  const float *p0 = reinterpret_cast<const float *> (nodes[idx_b[0]]->l0.vec_bytes.data ());
		  const float *p1 = reinterpret_cast<const float *> (nodes[idx_b[1]]->l0.vec_bytes.data ());
		  const float *p2 = reinterpret_cast<const float *> (nodes[idx_b[2]]->l0.vec_bytes.data ());
		  const float *p3 = reinterpret_cast<const float *> (nodes[idx_b[3]]->l0.vec_bytes.data ());
		  if (meta.metric == distance_metric::L2)
		    {
		      float sqs[4];
		      simd.l2_sq_fp32_4x (pa, p0, p1, p2, p3, dim, sqs);
		      for (int k = 0; k < 4; ++k)
			{
			  out[k] = std::isfinite (sqs[k])
				   ? ((sqs[k] > 0.0f) ? std::sqrt (sqs[k]) : 0.0f)
				   : eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b[k]]->l0);
			}
		      return;
		    }
		  float dots[4];
		  simd.dot_fp32_4x (pa, p0, p1, p2, p3, dim, dots);
		  if (meta.metric == distance_metric::NEG_INNER_PRODUCT)
		    {
		      for (int k = 0; k < 4; ++k)
			{
			  out[k] = std::isfinite (dots[k])
				   ? -dots[k]
				   : eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b[k]]->l0);
			}
		      return;
		    }
		  const float na_inv = build_norm_inv[idx_a + 1u];
		  for (int k = 0; k < 4; ++k)
		    {
		      const float nb_inv = build_norm_inv[idx_b[k] + 1u];
		      if (na_inv == 0.0f || nb_inv == 0.0f || !std::isfinite (dots[k]))
			{
			  out[k] = eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b[k]]->l0);
			}
		      else
			{
			  double sim = static_cast<double> (dots[k]) * static_cast<double> (na_inv)
				       * static_cast<double> (nb_inv);
			  if (!std::isfinite (sim))
			    {
			      out[k] = eval_node_pair_dist (meta, nodes[idx_a]->l0, nodes[idx_b[k]]->l0);
			    }
			  else
			    {
			      if (sim > 1.0)
				{
				  sim = 1.0;
				}
			      else if (sim < -1.0)
				{
				  sim = -1.0;
				}
			      out[k] = static_cast<float> (1.0 - sim);
			    }
			}
		    }
		  return;
		}
	    }
	  for (int k = 0; k < 4; ++k)
	    {
	      out[k] = dist_fn (idx_a, idx_b[k]);
	    }
	};

	auto select_mem = [&] (const std::vector<std::pair<float, node_id_t>> &cands, size_t max_m) {
	  if (cands.size () <= max_m)
	    {
	      std::vector<node_id_t> out;
	      out.reserve (cands.size ());
	      for (const auto &p : cands)
		{
		  out.push_back (p.second);
		}
	      return out;
	    }
	  auto sorted = cands;
	  std::sort (sorted.begin (), sorted.end ());
	  std::vector<node_id_t> sel;
	  std::vector<node_id_t> disc;
	  sel.reserve (max_m);
	  for (const auto &c : sorted)
	    {
	      if (sel.size () >= max_m)
		{
		  break;
		}
	      bool good = true;
	      for (node_id_t sid : sel)
		{
		  if (dist_fn (static_cast<size_t> (c.second - 1), static_cast<size_t> (sid - 1)) < c.first)
		    {
		      good = false;
		      break;
		    }
		}
	      if (good)
		{
		  sel.push_back (c.second);
		}
	      else
		{
		  disc.push_back (c.second);
		}
	    }
	  for (size_t i = 0; i < disc.size () && sel.size () < max_m; ++i)
	    {
	      sel.push_back (disc[i]);
	    }
	  return sel;
	};

	const size_t serial_seed_end = std::min<size_t> (n, 32);
	std::atomic<size_t> next_idx { serial_seed_end };
	int workers = std::max (1, std::min<int> (num_threads, static_cast<int> (n)));

	struct build_worker_scratch
	{
	  std::vector<uint32_t> stamps;
	  uint32_t gen = 0;
	  std::vector<node_id_t> nbs;
	  std::vector<std::pair<float, node_id_t>> w_vec;
	  std::vector<std::pair<float, node_id_t>> nb_cands;
	};

	auto insert_one = [&] (size_t idx, build_worker_scratch &sc) {
	      const node_id_t cur_id = static_cast<node_id_t> (idx + 1);
	      const int16_t cur_max_lv = nodes[idx]->max_lv;

	      node_id_t ep = 1;
	      int16_t top_lv = 0;
	      {
		std::lock_guard<std::mutex> lk (ep_mtx);
		ep = global_ep;
		top_lv = global_max_lv;
	      }

	      float ep_dist = dist_fn (idx, static_cast<size_t> (ep - 1));
	      for (int16_t lv = top_lv; lv > cur_max_lv; --lv)
		{
		  bool improved = true;
		  while (improved)
		    {
		      improved = false;
		      sc.nbs.clear ();
		      {
			std::lock_guard<std::mutex> lk (nodes[static_cast<size_t> (ep - 1)]->mtx);
			if (lv < static_cast<int16_t> (nodes[static_cast<size_t> (ep - 1)]->links.size ()))
			  {
			    sc.nbs = nodes[static_cast<size_t> (ep - 1)]->links[static_cast<size_t> (lv)];
			  }
		      }
		      for (node_id_t nb : sc.nbs)
			{
			  float d = dist_fn (idx, static_cast<size_t> (nb - 1));
			  if (d < ep_dist)
			    {
			      ep_dist = d;
			      ep = nb;
			      improved = true;
			    }
			}
		    }
		}

	      const int16_t start_lv = std::min<int16_t> (cur_max_lv, top_lv);
	      std::vector<std::vector<node_id_t>> chosen_per_lv (static_cast<size_t> (start_lv + 1));
	      for (int16_t lv = start_lv; lv >= 0; --lv)
		{
		  sc.gen += 1u;
		  if (sc.gen == 0u)
		    {
		      std::fill (sc.stamps.begin (), sc.stamps.end (), 0u);
		      sc.gen = 1u;
		    }
		  const uint32_t cur_gen = sc.gen;

		  using p_t = std::pair<float, node_id_t>;
		  std::priority_queue<p_t, std::vector<p_t>, std::greater<p_t>> cands;
		  std::priority_queue<p_t> top_w;

		  /* Mark both cur_id (prevents self-loops) and ep as visited. */
		  sc.stamps[static_cast<size_t> (cur_id)] = cur_gen;
		  sc.stamps[static_cast<size_t> (ep)] = cur_gen;
		  cands.push ({ ep_dist, ep });
		  top_w.push ({ ep_dist, ep });

		  while (!cands.empty ())
		    {
		      p_t c = cands.top ();
		      cands.pop ();
		      if (c.first > top_w.top ().first && top_w.size () >= meta.ef_construction)
			{
			  break;
			}
		      sc.nbs.clear ();
		      {
			std::lock_guard<std::mutex> lk (nodes[static_cast<size_t> (c.second - 1)]->mtx);
			if (lv < static_cast<int16_t> (nodes[static_cast<size_t> (c.second - 1)]->links.size ()))
			  {
			    sc.nbs = nodes[static_cast<size_t> (c.second - 1)]->links[static_cast<size_t> (lv)];
			  }
		      }
		      node_id_t unvis[64];
		      size_t j = 0u;
		      const size_t nb_cnt = sc.nbs.size ();
		      while (j < nb_cnt)
			{
			  size_t cnt = 0u;
			  while (j < nb_cnt && cnt < 64u)
			    {
			      const node_id_t nb = sc.nbs[j++];
			      uint32_t &slot = sc.stamps[static_cast<size_t> (nb)];
			      if (slot == cur_gen)
				{
				  continue;
				}
			      slot = cur_gen;
			      unvis[cnt++] = nb;
			    }
#if defined (__GNUC__) || defined (__clang__)
			  const size_t init_pf = (cnt < 4u) ? cnt : 4u;
			  for (size_t p = 0u; p < init_pf; ++p)
			    {
			      __builtin_prefetch (nodes[static_cast<size_t> (unvis[p] - 1)]->l0.vec_bytes.data (),
						  0, 1);
			    }
#endif
			  size_t k = 0u;
			  for (; k + 4u <= cnt; k += 4u)
			    {
#if defined (__GNUC__) || defined (__clang__)
			      if (k + 4u < cnt)
				{
				  const size_t pf_end = (k + 8u < cnt) ? (k + 8u) : cnt;
				  for (size_t p = k + 4u; p < pf_end; ++p)
				    {
				      __builtin_prefetch (
					nodes[static_cast<size_t> (unvis[p] - 1)]->l0.vec_bytes.data (), 0, 1);
				    }
				}
#endif
			      const size_t b_idxs[4] = {
				static_cast<size_t> (unvis[k] - 1),
				static_cast<size_t> (unvis[k + 1u] - 1),
				static_cast<size_t> (unvis[k + 2u] - 1),
				static_cast<size_t> (unvis[k + 3u] - 1)
			      };
			      float dists[4];
			      dist_4x_fn (idx, b_idxs, dists);
			      for (size_t t = 0u; t < 4u; ++t)
				{
				  const float d = dists[t];
				  const node_id_t nb = unvis[k + t];
				  if (top_w.size () < meta.ef_construction || d < top_w.top ().first)
				    {
				      cands.push ({ d, nb });
				      top_w.push ({ d, nb });
				      if (top_w.size () > meta.ef_construction)
					{
					  top_w.pop ();
					}
				    }
				}
			    }
			  for (; k < cnt; ++k)
			    {
			      const node_id_t nb = unvis[k];
			      const float d = dist_fn (idx, static_cast<size_t> (nb - 1));
			      if (top_w.size () < meta.ef_construction || d < top_w.top ().first)
				{
				  cands.push ({ d, nb });
				  top_w.push ({ d, nb });
				  if (top_w.size () > meta.ef_construction)
				    {
				      top_w.pop ();
				    }
				}
			    }
			}
		    }

		  sc.w_vec.clear ();
		  sc.w_vec.reserve (top_w.size ());
		  while (!top_w.empty ())
		    {
		      sc.w_vec.push_back (top_w.top ());
		      top_w.pop ();
		    }

		  const size_t max_m = (lv == 0) ? static_cast<size_t> (meta.m) * 2 : static_cast<size_t> (meta.m);
		  chosen_per_lv[static_cast<size_t> (lv)] = select_mem (sc.w_vec, max_m);

		  if (!sc.w_vec.empty ())
		    {
		      auto best_it = std::min_element (sc.w_vec.begin (), sc.w_vec.end ());
		      ep = best_it->second;
		      ep_dist = best_it->first;
		    }
		}

	      /* Install all outgoing links on cur_id FIRST (merging any concurrent reverse edges),
	       * THEN publish reverse edges bottom-up (lv = 0..start_lv) so no concurrent worker
	       * can reach cur_id via an upper layer while its level-0 links are still empty. */
	      {
		std::lock_guard<std::mutex> lk (nodes[idx]->mtx);
		for (int16_t lv = 0; lv <= start_lv; ++lv)
		  {
		    auto &dst = nodes[idx]->links[static_cast<size_t> (lv)];
		    const auto &chosen = chosen_per_lv[static_cast<size_t> (lv)];
		    const size_t max_m = (lv == 0) ? static_cast<size_t> (meta.m) * 2 : static_cast<size_t> (meta.m);
		    if (dst.empty ())
		      {
			dst = chosen;
		      }
		    else
		      {
			for (node_id_t nb : chosen)
			  {
			    if (nb != cur_id && std::find (dst.begin (), dst.end (), nb) == dst.end ())
			      {
				dst.push_back (nb);
			      }
			  }
			if (dst.size () > max_m)
			  {
			    sc.nb_cands.clear ();
			    sc.nb_cands.reserve (dst.size ());
			    for (node_id_t cid : dst)
			      {
				sc.nb_cands.push_back ({ dist_fn (idx, static_cast<size_t> (cid - 1)), cid });
			      }
			    dst = select_mem (sc.nb_cands, max_m);
			  }
		      }
		  }
	      }

	      for (int16_t lv = 0; lv <= start_lv; ++lv)
		{
		  const size_t max_m = (lv == 0) ? static_cast<size_t> (meta.m) * 2 : static_cast<size_t> (meta.m);
		  for (node_id_t nb : chosen_per_lv[static_cast<size_t> (lv)])
		    {
		      if (nb == cur_id)
			{
			  continue;
			}
		      std::lock_guard<std::mutex> lk (nodes[static_cast<size_t> (nb - 1)]->mtx);
		      auto &nb_links = nodes[static_cast<size_t> (nb - 1)]->links[static_cast<size_t> (lv)];
		      if (std::find (nb_links.begin (), nb_links.end (), cur_id) == nb_links.end ())
			{
			  nb_links.push_back (cur_id);
			  if (nb_links.size () > max_m)
			    {
			      sc.nb_cands.clear ();
			      sc.nb_cands.reserve (nb_links.size ());
			      for (node_id_t cid : nb_links)
				{
				  sc.nb_cands.push_back ({ dist_fn (static_cast<size_t> (nb - 1),
								    static_cast<size_t> (cid - 1)), cid });
				}
			      nb_links = select_mem (sc.nb_cands, max_m);
			    }
			}
		    }
		}

	      if (cur_max_lv > top_lv)
		{
		  std::lock_guard<std::mutex> lk (ep_mtx);
		  if (cur_max_lv > global_max_lv)
		    {
		      global_max_lv = cur_max_lv;
		      global_ep = cur_id;
		    }
		}
	};

	/* Seed initial connected skeleton serially before launching parallel workers */
	{
	  build_worker_scratch seed_sc;
	  seed_sc.stamps.assign (n + 1u, 0u);
	  seed_sc.nbs.reserve (static_cast<size_t> (meta.m) * 2u + 4u);
	  for (size_t s = 1; s < serial_seed_end; ++s)
	    {
	      insert_one (s, seed_sc);
	    }
	}

	std::atomic<bool> worker_failed {false};
	auto worker_fn = [&] () noexcept {
	  try
	    {
	      build_worker_scratch sc;
	      sc.stamps.assign (n + 1u, 0u);
	      sc.nbs.reserve (static_cast<size_t> (meta.m) * 2u + 4u);
	      while (!worker_failed.load (std::memory_order_relaxed))
		{
		  size_t idx = next_idx.fetch_add (1, std::memory_order_relaxed);
		  if (idx >= n)
		    {
		      break;
		    }
		  insert_one (idx, sc);
		}
	    }
	  catch (...)
	    {
	      worker_failed.store (true, std::memory_order_relaxed);
	    }
	};

	if (workers == 1)
	  {
	    worker_fn ();
	  }
	else
	  {
	    std::vector<std::thread> pool;
	    pool.reserve (static_cast<size_t> (workers));
	    try
	      {
		for (int t = 0; t < workers; ++t)
		  {
		    pool.emplace_back (worker_fn);
		  }
	      }
	    catch (...)
	      {
		worker_failed.store (true, std::memory_order_relaxed);
		for (auto &th : pool)
		  {
		    if (th.joinable ())
		      {
			th.join ();
		      }
		  }
		throw;
	      }
	    for (auto &th : pool)
	      {
		th.join ();
	      }
	  }
	if (worker_failed.load (std::memory_order_relaxed))
	  {
	    return ER_OUT_OF_VIRTUAL_MEMORY;
	  }

	/* Flatten all levels in sorted (level, node_id) order for sequential B+Tree bulk insert */
	std::vector<hnsw_node_record> flat;
	flat.reserve (n + n / 8);
	for (int16_t lv = 0; lv <= global_max_lv; ++lv)
	  {
	    for (size_t i = 0; i < n; ++i)
	      {
		if (nodes[i]->max_lv < lv)
		  {
		    continue;
		  }
		hnsw_node_record rec;
		if (lv == 0)
		  {
		    rec = std::move (nodes[i]->l0);
		  }
		else
		  {
		    rec.node_id = static_cast<node_id_t> (i + 1);
		    rec.level = lv;
		    rec.row_oid = nodes[i]->l0.row_oid;
		    rec.is_deleted = false;
		  }
		rec.neighbors = std::move (nodes[i]->links[static_cast<size_t> (lv)]);
		flat.push_back (std::move (rec));
	      }
	  }

	int err = store.bulk_upsert_nodes (thread_p, flat);
	if (err != NO_ERROR)
	  {
	    return err;
	  }

	meta.entry_node_id = global_ep;
	meta.max_level = global_max_lv;
	meta.next_node_id = static_cast<node_id_t> (n + 1);
	meta.version_epoch += 1;
	err = store.update_meta (thread_p, meta);
	if (err != NO_ERROR)
	  {
	    return err;
	  }

	if (cache != nullptr)
	  {
	    cache->invalidate_index (meta.index_id);
	    cache->put_meta (meta);

	    /* Try installing a single contiguous CSR FlatGraphSnapshot when it fits inside
	     * vector_cache_size (avoiding double-memory accounting and 64-shard map overhead).
	     * Falls back seamlessly to sharded LRU warming if max_bytes == 0 or budget exceeded. */
	    bool installed_snapshot = false;
	    const size_t cache_max = cache->max_bytes ();
	    const size_t eff_limit = (cache_warm_limit_bytes > 0 && cache_warm_limit_bytes < cache_max)
				     ? cache_warm_limit_bytes : cache_max;

	    if (cache_max > 0 && n > 0 && n <= 16000000u)
	      {
		uint32_t payload_bytes = 0u;
		size_t total_l0_edges = 0u;
		size_t total_upper_edges = 0u;
		size_t total_upper_nodes = 0u;
		for (const auto &rec : flat)
		  {
		    if (rec.level == 0)
		      {
			if (payload_bytes == 0u && !rec.vec_bytes.empty ())
			  {
			    payload_bytes = static_cast<uint32_t> (rec.vec_bytes.size ());
			  }
			total_l0_edges += rec.neighbors.size ();
		      }
		    else
		      {
			total_upper_nodes++;
			total_upper_edges += rec.neighbors.size ();
		      }
		  }

		const uint32_t stride = (payload_bytes + 63u) & ~63u;
		const size_t extra_meta_bytes =
		  (need_int8_dot_meta ? (n + 1u) * (sizeof (int32_t) + sizeof (float)) : 0u)
		  + (need_norm_inv ? (n + 1u) * sizeof (float) : 0u)
		  + (need_norm_sq ? (n + 1u) * sizeof (float) : 0u);
		const size_t est_bytes = sizeof (FlatGraphSnapshot) + 64u
					 + static_cast<size_t> (n) * static_cast<size_t> (stride ? stride : 64u)
					 + (n + 2u) * sizeof (uint32_t)
					 + total_l0_edges * sizeof (node_id_t)
					 + (n + 1u) * (sizeof (vec_oid) + sizeof (uint8_t))
					 + (is_int8_q ? (n + 1u) * 2u * sizeof (float) : 0u)
					 + extra_meta_bytes
					 + total_upper_edges * sizeof (node_id_t)
					 + total_upper_nodes * 48u
					 + ((n + 64u) / 64u) * sizeof (uint64_t);

		if (payload_bytes > 0u && total_l0_edges <= std::numeric_limits<uint32_t>::max ()
		    && total_upper_edges <= std::numeric_limits<uint32_t>::max ()
		    && est_bytes <= eff_limit)
		  {
		    auto snap = std::make_shared<FlatGraphSnapshot> ();
		    snap->index_id = meta.index_id;
		    snap->version_epoch = meta.version_epoch;
		    snap->num_nodes = static_cast<uint32_t> (n);
		    snap->max_level = global_max_lv;
		    snap->total_bytes = est_bytes;

		    if (snap->allocate_vec_arena (snap->num_nodes, payload_bytes))
		      {
			snap->init_dirty_bitmap (snap->num_nodes);
			snap->l0_nb_offsets.assign (n + 2u, 0u);
			snap->l0_nb_arena.reserve (total_l0_edges);
			snap->l0_row_oids.resize (n + 1u);
			snap->l0_deleted.assign (n + 1u, 0u);
			if (is_int8_q)
			  {
			    snap->l0_qmins.assign (n + 1u, 0.0f);
			    snap->l0_qscales.assign (n + 1u, 0.0f);
			  }
			if (need_norm_inv)
			  {
			    snap->l0_norm_inv = std::move (build_norm_inv);
			  }
			if (need_norm_sq)
			  {
			    snap->l0_norm_sq = std::move (build_norm_sq);
			  }
			if (need_int8_dot_meta)
			  {
			    snap->l0_sum_b = std::move (build_sum_b);
			    snap->l0_cb = std::move (build_cb);
			  }
			if (global_max_lv > 0)
			  {
			    snap->upper_levels.resize (static_cast<size_t> (global_max_lv));
			  }

			/* Populate Level 0 in sorted node_id order (1..n) */
			for (const auto &rec : flat)
			  {
			    if (rec.level == 0 && rec.node_id >= 1
				&& static_cast<size_t> (rec.node_id) <= n)
			      {
				const size_t id = static_cast<size_t> (rec.node_id);
				if (rec.vec_bytes.size () >= payload_bytes)
				  {
				    std::memcpy (snap->vec_arena + (id - 1u) * snap->vec_stride,
						 rec.vec_bytes.data (), payload_bytes);
				  }
				snap->l0_row_oids[id] = rec.row_oid;
				snap->l0_deleted[id] = rec.is_deleted ? 1u : 0u;
				if (is_int8_q)
				  {
				    snap->l0_qmins[id] = rec.q_min;
				    snap->l0_qscales[id] = rec.q_scale;
				  }
				snap->l0_nb_offsets[id] = static_cast<uint32_t> (snap->l0_nb_arena.size ());
				snap->l0_nb_arena.insert (snap->l0_nb_arena.end (),
							  rec.neighbors.begin (), rec.neighbors.end ());
				snap->l0_nb_offsets[id + 1u] = static_cast<uint32_t> (snap->l0_nb_arena.size ());
			      }
			    else if (rec.level >= 1 && rec.level <= global_max_lv)
			      {
				auto &ulv = snap->upper_levels[static_cast<size_t> (rec.level - 1)];
				const uint32_t beg = static_cast<uint32_t> (ulv.nb_arena.size ());
				ulv.nb_arena.insert (ulv.nb_arena.end (),
						     rec.neighbors.begin (), rec.neighbors.end ());
				const uint32_t end = static_cast<uint32_t> (ulv.nb_arena.size ());
				ulv.node_slice.emplace (rec.node_id, std::make_pair (beg, end));
			      }
			  }

			installed_snapshot = cache->put_snapshot (meta.index_id, std::move (snap));
		      }
		  }
	      }

	    if (!installed_snapshot)
	      {
		/* Warm upper levels first, then level 0 up to cache_warm_limit_bytes to avoid thrashing. */
		size_t warmed_bytes = 0;
		const size_t limit = cache_warm_limit_bytes;
		for (const auto &rec : flat)
		  {
		    if (rec.level > 0)
		      {
			cache->put_node (meta.index_id, rec);
			warmed_bytes += rec.neighbors.size () * sizeof (node_id_t) + 64u;
		      }
		  }
		for (const auto &rec : flat)
		  {
		    if (rec.level == 0)
		      {
			size_t est = rec.approx_memory_bytes ();
			if (limit > 0 && warmed_bytes + est > limit)
			  {
			    break;
			  }
			cache->put_node (meta.index_id, rec);
			warmed_bytes += est;
		      }
		  }
	      }
	  }

	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int HnswEngine::search_top_k (cubthread::entry *thread_p,
				IVectorIndexStore &store,
				VectorGraphCache *cache,
				const TxVectorDelta *delta,
				const float *query_fp32,
				uint16_t dim,
				int32_t k,
				int32_t ef_search,
				int32_t max_scan_tuples,
				const fp32_loader_fn &filter_and_load_fp32,
				std::vector<std::pair<double, vec_oid>> &out_results) noexcept
  {
    try
      {
	out_results.clear ();
	if (k <= 0)
	  {
	    return NO_ERROR;
	  }

	auto sat_i32 = [] (int64_t v) noexcept -> int32_t
	{
	  if (v < 1)
	    {
	      return 1;
	    }
	  if (v > std::numeric_limits<int32_t>::max ())
	    {
	      return std::numeric_limits<int32_t>::max ();
	    }
	  return static_cast<int32_t> (v);
	};

	hnsw_iter_state iter;
	int err = iter.init (thread_p, &store, cache, delta, query_fp32, dim,
			     sat_i32 (std::max<int64_t> (ef_search, static_cast<int64_t> (k) * 2)), max_scan_tuples);
	if (err != NO_ERROR)
	  {
	    return err;
	  }

	const distance_metric metric = iter.meta ().metric;
	const uint8_t q = iter.meta ().quantization;
	const int32_t oversample_k = (q == static_cast<uint8_t> (elem_type::PQ8)
				      || q == static_cast<uint8_t> (elem_type::BQ1))
				     ? sat_i32 (std::max<int64_t> (static_cast<int64_t> (ef_search) * 2,
								   static_cast<int64_t> (k) * 8))
				     : (q == static_cast<uint8_t> (elem_type::INT8))
				     ? sat_i32 (std::max<int64_t> (ef_search, static_cast<int64_t> (k) * 4))
				     : sat_i32 (std::max<int64_t> (static_cast<int64_t> (k) * 2,
								   static_cast<int64_t> (k) + 8));

	std::vector<hnsw_candidate> batch;
	std::vector<float> exact_fp32;
	std::unordered_set<uint64_t> seen_oids;

	while (!iter.is_exhausted () && static_cast<int32_t> (out_results.size ()) < oversample_k)
	  {
	    const int32_t need = std::max<int32_t> (oversample_k - static_cast<int32_t> (out_results.size ()), 16);
	    err = iter.advance (thread_p, need, batch);
	    if (err != NO_ERROR)
	      {
		out_results.clear ();
		return err;
	      }
	    if (batch.empty ())
	      {
		break;
	      }

	    for (const auto &cand : batch)
	      {
		if (!seen_oids.insert (cand.row_oid.pack_u64 ()).second)
		  {
		    continue;
		  }

		if (filter_and_load_fp32)
		  {
		    bool visible = false;
		    exact_fp32.clear ();
		    err = filter_and_load_fp32 (cand.row_oid, exact_fp32, visible);
		    if (err != NO_ERROR)
		      {
			out_results.clear ();
			return err;
		      }
		    if (!visible)
		      {
			continue;
		      }
		    double exact_dist = (!exact_fp32.empty () && exact_fp32.size () == dim)
					? compute_distance_fp32 (metric, exact_fp32.data (), query_fp32, dim)
					: static_cast<double> (cand.dist);
		    out_results.emplace_back (exact_dist, cand.row_oid);
		  }
		else
		  {
		    out_results.emplace_back (static_cast<double> (cand.dist), cand.row_oid);
		  }
	      }
	  }

	/* Final exact sort & truncate to K */
	std::sort (out_results.begin (), out_results.end (),
	[] (const std::pair<double, vec_oid> &a, const std::pair<double, vec_oid> &b) {
	  if (a.first != b.first)
	    {
	      return a.first < b.first;
	    }
	  return a.second < b.second;
	});
	if (static_cast<int32_t> (out_results.size ()) > k)
	  {
	    out_results.resize (static_cast<size_t> (k));
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	out_results.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int HnswEngine::build_snapshot_from_store (cubthread::entry *thread_p,
					     IVectorIndexStore &store,
					     const vector_index_meta &meta,
					     size_t max_bytes,
					     std::shared_ptr<FlatGraphSnapshot> &out_snap,
					     bool *out_too_large) noexcept
  {
    out_snap.reset ();
    if (out_too_large != nullptr)
      {
	*out_too_large = false;
      }
    if (max_bytes == 0u || meta.entry_node_id == INVALID_NODE_ID || meta.next_node_id <= 1)
      {
	return NO_ERROR;
      }
    if (meta.next_node_id > 16000001LL)
      {
	if (out_too_large != nullptr)
	  {
	    *out_too_large = true;
	  }
	return NO_ERROR;
      }

    /* Fast pre-scan budget lower bound so indexes larger than vector_cache_size skip heap scan. */
    const bool is_int8_q = (meta.quantization == static_cast<uint8_t> (elem_type::INT8));
    const bool is_fp16_q = (meta.quantization == static_cast<uint8_t> (elem_type::FP16));
    const bool is_fp32_q = (meta.quantization == static_cast<uint8_t> (elem_type::FP32));
    const bool is_bq1_q = (meta.quantization == static_cast<uint8_t> (elem_type::BQ1));
    size_t est_payload = 0u;
    if (is_int8_q)
      {
	est_payload = meta.dim;
      }
    else if (is_fp16_q)
      {
	est_payload = static_cast<size_t> (meta.dim) * sizeof (uint16_t);
      }
    else if (is_fp32_q)
      {
	est_payload = static_cast<size_t> (meta.dim) * sizeof (float);
      }
    else if (is_bq1_q)
      {
	est_payload = bq1_payload_byte_size (meta.dim);
      }
    if (est_payload > 0u)
      {
	const size_t est_stride = (est_payload + 63u) & ~static_cast<size_t> (63u);
	const size_t est_n = static_cast<size_t> (meta.next_node_id - 1);
	if (est_n > 0u && est_stride > 0u && (est_n > max_bytes / est_stride))
	  {
	    if (out_too_large != nullptr)
	      {
		*out_too_large = true;
	      }
	    return NO_ERROR;
	  }
      }

    try
      {
	std::vector<hnsw_node_record> records;
	int err = store.scan_all_nodes (thread_p, records, 32000000u);
	if (err != NO_ERROR || records.empty ())
	  {
	    return NO_ERROR;
	  }

	node_id_t max_l0_id = 0;
	int16_t max_lv = 0;
	uint32_t payload_bytes = 0u;
	size_t total_l0_edges = 0u;
	size_t total_upper_edges = 0u;
	size_t total_upper_nodes = 0u;

	for (const auto &rec : records)
	  {
	    if (rec.level == 0)
	      {
		if (rec.node_id > max_l0_id)
		  {
		    max_l0_id = rec.node_id;
		  }
		if (payload_bytes == 0u && !rec.vec_bytes.empty ())
		  {
		    payload_bytes = static_cast<uint32_t> (rec.vec_bytes.size ());
		  }
		total_l0_edges += rec.neighbors.size ();
	      }
	    else if (rec.level > 0)
	      {
		if (rec.level > max_lv)
		  {
		    max_lv = rec.level;
		  }
		total_upper_nodes++;
		total_upper_edges += rec.neighbors.size ();
	      }
	  }

	if (max_l0_id < 1 || payload_bytes == 0u)
	  {
	    return NO_ERROR;
	  }
	if (max_l0_id > 16000000LL)
	  {
	    if (out_too_large != nullptr)
	      {
		*out_too_large = true;
	      }
	    return NO_ERROR;
	  }

	const size_t n = static_cast<size_t> (max_l0_id);
	const bool is_dot_metric = (meta.metric == distance_metric::COSINE
				    || meta.metric == distance_metric::L2
				    || meta.metric == distance_metric::NEG_INNER_PRODUCT);
	const bool need_norm_inv = (meta.metric == distance_metric::COSINE)
				   && (is_int8_q || is_fp16_q || is_fp32_q);
	const bool need_norm_sq = (meta.metric == distance_metric::L2) && is_int8_q;
	const bool need_int8_dot_meta = is_int8_q && is_dot_metric;

	const uint32_t stride = (payload_bytes + 63u) & ~63u;
	const size_t extra_meta_bytes =
	  (need_int8_dot_meta ? (n + 1u) * (sizeof (int32_t) + sizeof (float)) : 0u)
	  + (need_norm_inv ? (n + 1u) * sizeof (float) : 0u)
	  + (need_norm_sq ? (n + 1u) * sizeof (float) : 0u);
	const size_t est_bytes = sizeof (FlatGraphSnapshot) + 64u
				 + n * static_cast<size_t> (stride ? stride : 64u)
				 + (n + 2u) * sizeof (uint32_t)
				 + total_l0_edges * sizeof (node_id_t)
				 + (n + 1u) * (sizeof (vec_oid) + sizeof (uint8_t))
				 + (is_int8_q ? (n + 1u) * 2u * sizeof (float) : 0u)
				 + extra_meta_bytes
				 + total_upper_edges * sizeof (node_id_t)
				 + total_upper_nodes * 48u
				 + ((n + 64u) / 64u) * sizeof (uint64_t);

	if (total_l0_edges > std::numeric_limits<uint32_t>::max ()
	    || total_upper_edges > std::numeric_limits<uint32_t>::max ()
	    || est_bytes > max_bytes)
	  {
	    if (out_too_large != nullptr)
	      {
		*out_too_large = true;
	      }
	    return NO_ERROR;
	  }

	/* Map L0 node_id -> index in records[] so CSR offsets are built in strict 1..n order
	 * even if heap scan returns rows out of order or has rolled-back node_id gaps. */
	std::vector<size_t> l0_idx (n + 1u, std::numeric_limits<size_t>::max ());
	for (size_t i = 0; i < records.size (); ++i)
	  {
	    const auto &rec = records[i];
	    if (rec.level == 0 && rec.node_id >= 1 && static_cast<size_t> (rec.node_id) <= n)
	      {
		l0_idx[static_cast<size_t> (rec.node_id)] = i;
	      }
	  }

	auto snap = std::make_shared<FlatGraphSnapshot> ();
	snap->index_id = meta.index_id;
	snap->version_epoch = meta.version_epoch;
	snap->num_nodes = static_cast<uint32_t> (n);
	snap->max_level = max_lv;
	snap->total_bytes = est_bytes;

	if (!snap->allocate_vec_arena (snap->num_nodes, payload_bytes))
	  {
	    return NO_ERROR;
	  }
	snap->init_dirty_bitmap (snap->num_nodes);
	snap->l0_nb_offsets.assign (n + 2u, 0u);
	snap->l0_nb_arena.reserve (total_l0_edges);
	snap->l0_row_oids.resize (n + 1u);
	/* Default deleted = 1 so rolled-back gap IDs are never emitted as live candidates. */
	snap->l0_deleted.assign (n + 1u, 1u);
	if (is_int8_q)
	  {
	    snap->l0_qmins.assign (n + 1u, 0.0f);
	    snap->l0_qscales.assign (n + 1u, 0.0f);
	  }
	if (need_norm_inv)
	  {
	    snap->l0_norm_inv.assign (n + 1u, 0.0f);
	  }
	if (need_norm_sq)
	  {
	    snap->l0_norm_sq.assign (n + 1u, std::numeric_limits<float>::infinity ());
	  }
	if (need_int8_dot_meta)
	  {
	    snap->l0_sum_b.assign (n + 1u, 0);
	    snap->l0_cb.assign (n + 1u, 0.0f);
	  }
	if (max_lv > 0)
	  {
	    snap->upper_levels.resize (static_cast<size_t> (max_lv));
	  }

	const uint16_t dim = meta.dim;
	for (size_t id = 1u; id <= n; ++id)
	  {
	    snap->l0_nb_offsets[id] = static_cast<uint32_t> (snap->l0_nb_arena.size ());
	    const size_t ridx = l0_idx[id];
	    if (ridx != std::numeric_limits<size_t>::max ())
	      {
		const auto &rec = records[ridx];
		if (rec.vec_bytes.size () >= payload_bytes)
		  {
		    std::memcpy (snap->vec_arena + (id - 1u) * snap->vec_stride,
				 rec.vec_bytes.data (), payload_bytes);
		  }
		snap->l0_row_oids[id] = rec.row_oid;
		snap->l0_deleted[id] = rec.is_deleted ? 1u : 0u;
		if (is_int8_q)
		  {
		    snap->l0_qmins[id] = rec.q_min;
		    snap->l0_qscales[id] = rec.q_scale;
		  }
		if (is_int8_q && need_int8_dot_meta && rec.vec_bytes.size () >= dim)
		  {
		    const int8_t *v = reinterpret_cast<const int8_t *> (rec.vec_bytes.data ());
		    const double qmin = static_cast<double> (rec.q_min);
		    const double qscale = static_cast<double> (rec.q_scale);
		    const double cb_d = qmin + 127.0 * qscale;
		    int32_t sb = 0;
		    double nsq = 0.0;
		    for (uint16_t d = 0; d < dim; ++d)
		      {
			const int32_t qv = static_cast<int32_t> (v[d]);
			sb += qv;
			if (need_norm_inv || need_norm_sq)
			  {
			    const double r = cb_d + qscale * static_cast<double> (qv);
			    nsq += r * r;
			  }
		      }
		    snap->l0_sum_b[id] = sb;
		    snap->l0_cb[id] = static_cast<float> (cb_d);
		    if (need_norm_inv)
		      {
			const float ninv = (nsq > 0.0 && std::isfinite (nsq))
					   ? static_cast<float> (1.0 / std::sqrt (nsq)) : 0.0f;
			snap->l0_norm_inv[id] = std::isfinite (ninv) ? ninv : 0.0f;
		      }
		    if (need_norm_sq)
		      {
			snap->l0_norm_sq[id] = static_cast<float> (nsq);
		      }
		  }
		else if (is_fp16_q && need_norm_inv
			 && rec.vec_bytes.size () >= static_cast<size_t> (dim) * sizeof (uint16_t))
		  {
		    const uint16_t *v = reinterpret_cast<const uint16_t *> (rec.vec_bytes.data ());
		    double nsq = 0.0;
		    for (uint16_t d = 0; d < dim; ++d)
		      {
			const double r = static_cast<double> (fp16_to_fp32 (v[d]));
			nsq += r * r;
		      }
		    const float ninv = (nsq > 0.0 && std::isfinite (nsq))
				       ? static_cast<float> (1.0 / std::sqrt (nsq)) : 0.0f;
		    snap->l0_norm_inv[id] = std::isfinite (ninv) ? ninv : 0.0f;
		  }
		else if (is_fp32_q && need_norm_inv
			 && rec.vec_bytes.size () >= static_cast<size_t> (dim) * sizeof (float))
		  {
		    const float *v = reinterpret_cast<const float *> (rec.vec_bytes.data ());
		    double nsq = 0.0;
		    for (uint16_t d = 0; d < dim; ++d)
		      {
			const double r = static_cast<double> (v[d]);
			nsq += r * r;
		      }
		    const float ninv = (nsq > 0.0 && std::isfinite (nsq))
				       ? static_cast<float> (1.0 / std::sqrt (nsq)) : 0.0f;
		    snap->l0_norm_inv[id] = std::isfinite (ninv) ? ninv : 0.0f;
		  }

		snap->l0_nb_arena.insert (snap->l0_nb_arena.end (),
					  rec.neighbors.begin (), rec.neighbors.end ());
	      }
	    snap->l0_nb_offsets[id + 1u] = static_cast<uint32_t> (snap->l0_nb_arena.size ());
	  }

	for (const auto &rec : records)
	  {
	    if (rec.level >= 1 && rec.level <= max_lv)
	      {
		auto &ulv = snap->upper_levels[static_cast<size_t> (rec.level - 1)];
		const uint32_t beg = static_cast<uint32_t> (ulv.nb_arena.size ());
		ulv.nb_arena.insert (ulv.nb_arena.end (), rec.neighbors.begin (), rec.neighbors.end ());
		const uint32_t end = static_cast<uint32_t> (ulv.nb_arena.size ());
		ulv.node_slice.emplace (rec.node_id, std::make_pair (beg, end));
	      }
	  }

	out_snap = std::move (snap);
	return NO_ERROR;
      }
    catch (...)
      {
	out_snap.reset ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

} /* namespace cubvector */
