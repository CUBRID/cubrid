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
 * vector_simd.cpp - Scalar kernels, INT8 quantizer, and CPUID runtime dispatcher
 */

#include "vector_simd.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#endif

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubvector
{

  static float scalar_l2_sq_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    double sum = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	double d = static_cast<double> (a[i]) - static_cast<double> (b[i]);
	sum += d * d;
      }
    return static_cast<float> (sum);
  }

  static float scalar_cosine_dist_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    double dot = 0.0;
    double na = 0.0;
    double nb = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	double va = static_cast<double> (a[i]);
	double vb = static_cast<double> (b[i]);
	dot += va * vb;
	na += va * va;
	nb += vb * vb;
      }
    double denom = std::sqrt (na * nb);
    if (denom <= 0.0)
      {
	return 1.0f; /* Zero-norm contract: return 1.0, never NaN */
      }
    double sim = dot / denom;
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

  static float scalar_neg_ip_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    double dot = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	dot += static_cast<double> (a[i]) * static_cast<double> (b[i]);
      }
    return static_cast<float> (-dot);
  }

  static float scalar_l1_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    double sum = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	sum += std::fabs (static_cast<double> (a[i]) - static_cast<double> (b[i]));
      }
    return static_cast<float> (sum);
  }

  static float scalar_l2_sq_int8 (const int8_t *a, float min_a, float scale_a,
				  const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    double sum = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	double va = static_cast<double> (min_a) + static_cast<double> (static_cast<int> (a[i]) + 127) * static_cast<double> (scale_a);
	double vb = static_cast<double> (min_b) + static_cast<double> (static_cast<int> (b[i]) + 127) * static_cast<double> (scale_b);
	double d = va - vb;
	sum += d * d;
      }
    return static_cast<float> (sum);
  }

  static float scalar_cosine_dist_int8 (const int8_t *a, float min_a, float scale_a,
					const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    double dot = 0.0;
    double na = 0.0;
    double nb = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	double va = static_cast<double> (min_a) + static_cast<double> (static_cast<int> (a[i]) + 127) * static_cast<double> (scale_a);
	double vb = static_cast<double> (min_b) + static_cast<double> (static_cast<int> (b[i]) + 127) * static_cast<double> (scale_b);
	dot += va * vb;
	na += va * va;
	nb += vb * vb;
      }
    double denom = std::sqrt (na * nb);
    if (denom <= 0.0)
      {
	return 1.0f;
      }
    double sim = std::max (-1.0, std::min (1.0, dot / denom));
    return static_cast<float> (1.0 - sim);
  }

  static float scalar_neg_ip_int8 (const int8_t *a, float min_a, float scale_a,
				   const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    double dot = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	double va = static_cast<double> (min_a) + static_cast<double> (static_cast<int> (a[i]) + 127) * static_cast<double> (scale_a);
	double vb = static_cast<double> (min_b) + static_cast<double> (static_cast<int> (b[i]) + 127) * static_cast<double> (scale_b);
	dot += va * vb;
      }
    return static_cast<float> (-dot);
  }

  static float scalar_l1_int8 (const int8_t *a, float min_a, float scale_a,
			       const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    double sum = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	double va = static_cast<double> (min_a) + static_cast<double> (static_cast<int> (a[i]) + 127) * static_cast<double> (scale_a);
	double vb = static_cast<double> (min_b) + static_cast<double> (static_cast<int> (b[i]) + 127) * static_cast<double> (scale_b);
	sum += std::fabs (va - vb);
      }
    return static_cast<float> (sum);
  }

  static int32_t scalar_dot_u7_i8 (const uint8_t *q_u7, const int8_t *b_i8, uint16_t dim) noexcept
  {
    int32_t sum = 0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	sum += static_cast<int32_t> (q_u7[i]) * static_cast<int32_t> (b_i8[i]);
      }
    return sum;
  }

  static void scalar_dot_u7_i8_4x (const uint8_t *q_u7, const int8_t *b0, const int8_t *b1,
				   const int8_t *b2, const int8_t *b3, uint16_t dim, int32_t out[4]) noexcept
  {
    int32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	const int32_t q = static_cast<int32_t> (q_u7[i]);
	s0 += q * static_cast<int32_t> (b0[i]);
	s1 += q * static_cast<int32_t> (b1[i]);
	s2 += q * static_cast<int32_t> (b2[i]);
	s3 += q * static_cast<int32_t> (b3[i]);
      }
    out[0] = s0;
    out[1] = s1;
    out[2] = s2;
    out[3] = s3;
  }

  static int32_t scalar_dot_i8_i8 (const int8_t *a_i8, const int8_t *b_i8, uint16_t dim) noexcept
  {
    int32_t sum = 0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	sum += static_cast<int32_t> (a_i8[i]) * static_cast<int32_t> (b_i8[i]);
      }
    return sum;
  }

  static void scalar_dot_i8_i8_4x (const int8_t *a_i8, const int8_t *b0, const int8_t *b1,
				   const int8_t *b2, const int8_t *b3, uint16_t dim, int32_t out[4]) noexcept
  {
    int32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	const int32_t a = static_cast<int32_t> (a_i8[i]);
	s0 += a * static_cast<int32_t> (b0[i]);
	s1 += a * static_cast<int32_t> (b1[i]);
	s2 += a * static_cast<int32_t> (b2[i]);
	s3 += a * static_cast<int32_t> (b3[i]);
      }
    out[0] = s0;
    out[1] = s1;
    out[2] = s2;
    out[3] = s3;
  }

  static void scalar_dot_fp32_4x (const float *q, const float *b0, const float *b1,
				  const float *b2, const float *b3, uint16_t dim, float out[4]) noexcept
  {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    for (uint16_t i = 0; i < dim; ++i)
      {
	const float qi = q[i];
	s0 += qi * b0[i];
	s1 += qi * b1[i];
	s2 += qi * b2[i];
	s3 += qi * b3[i];
      }
    out[0] = s0;
    out[1] = s1;
    out[2] = s2;
    out[3] = s3;
  }

  static void scalar_l2_sq_fp32_4x (const float *q, const float *b0, const float *b1,
				    const float *b2, const float *b3, uint16_t dim, float out[4]) noexcept
  {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    for (uint16_t i = 0; i < dim; ++i)
      {
	const float qi = q[i];
	const float d0 = qi - b0[i];
	const float d1 = qi - b1[i];
	const float d2 = qi - b2[i];
	const float d3 = qi - b3[i];
	s0 += d0 * d0;
	s1 += d1 * d1;
	s2 += d2 * d2;
	s3 += d3 * d3;
      }
    out[0] = s0;
    out[1] = s1;
    out[2] = s2;
    out[3] = s3;
  }

  static void scalar_dot_fp16_fp32_4x (const float *q_fp32, const uint16_t *b0, const uint16_t *b1,
				       const uint16_t *b2, const uint16_t *b3, uint16_t dim, float out[4]) noexcept
  {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    for (uint16_t i = 0; i < dim; ++i)
      {
	const float qi = q_fp32[i];
	s0 += qi * fp16_to_fp32 (b0[i]);
	s1 += qi * fp16_to_fp32 (b1[i]);
	s2 += qi * fp16_to_fp32 (b2[i]);
	s3 += qi * fp16_to_fp32 (b3[i]);
      }
    out[0] = s0;
    out[1] = s1;
    out[2] = s2;
    out[3] = s3;
  }

  static void scalar_l2_sq_fp16_fp32_4x (const float *q_fp32, const uint16_t *b0, const uint16_t *b1,
					 const uint16_t *b2, const uint16_t *b3, uint16_t dim, float out[4]) noexcept
  {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    for (uint16_t i = 0; i < dim; ++i)
      {
	const float qi = q_fp32[i];
	const float d0 = qi - fp16_to_fp32 (b0[i]);
	const float d1 = qi - fp16_to_fp32 (b1[i]);
	const float d2 = qi - fp16_to_fp32 (b2[i]);
	const float d3 = qi - fp16_to_fp32 (b3[i]);
	s0 += d0 * d0;
	s1 += d1 * d1;
	s2 += d2 * d2;
	s3 += d3 * d3;
      }
    out[0] = s0;
    out[1] = s1;
    out[2] = s2;
    out[3] = s3;
  }

  static void scalar_dot_fp16_4x (const uint16_t *a_fp16, const uint16_t *b0, const uint16_t *b1,
				  const uint16_t *b2, const uint16_t *b3, uint16_t dim, float out[4]) noexcept
  {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    for (uint16_t i = 0; i < dim; ++i)
      {
	const float ai = fp16_to_fp32 (a_fp16[i]);
	s0 += ai * fp16_to_fp32 (b0[i]);
	s1 += ai * fp16_to_fp32 (b1[i]);
	s2 += ai * fp16_to_fp32 (b2[i]);
	s3 += ai * fp16_to_fp32 (b3[i]);
      }
    out[0] = s0;
    out[1] = s1;
    out[2] = s2;
    out[3] = s3;
  }

  static void scalar_l2_sq_fp16_4x (const uint16_t *a_fp16, const uint16_t *b0, const uint16_t *b1,
				    const uint16_t *b2, const uint16_t *b3, uint16_t dim, float out[4]) noexcept
  {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    for (uint16_t i = 0; i < dim; ++i)
      {
	const float ai = fp16_to_fp32 (a_fp16[i]);
	const float d0 = ai - fp16_to_fp32 (b0[i]);
	const float d1 = ai - fp16_to_fp32 (b1[i]);
	const float d2 = ai - fp16_to_fp32 (b2[i]);
	const float d3 = ai - fp16_to_fp32 (b3[i]);
	s0 += d0 * d0;
	s1 += d1 * d1;
	s2 += d2 * d2;
	s3 += d3 * d3;
      }
    out[0] = s0;
    out[1] = s1;
    out[2] = s2;
    out[3] = s3;
  }

  const simd_ops &get_scalar_ops () noexcept
  {
    static const simd_ops ops = {
      scalar_l2_sq_fp32,
      scalar_cosine_dist_fp32,
      scalar_neg_ip_fp32,
      scalar_l1_fp32,
      scalar_l2_sq_int8,
      scalar_cosine_dist_int8,
      scalar_neg_ip_int8,
      scalar_l1_int8,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      scalar_dot_u7_i8,
      scalar_dot_u7_i8_4x,
      scalar_dot_i8_i8,
      scalar_dot_i8_i8_4x,
      scalar_dot_fp32_4x,
      scalar_l2_sq_fp32_4x,
      scalar_dot_fp16_fp32_4x,
      scalar_l2_sq_fp16_fp32_4x,
      scalar_dot_fp16_4x,
      scalar_l2_sq_fp16_4x,
      "SCALAR",
      false
    };
    return ops;
  }

  static const simd_ops *select_best_ops () noexcept
  {
#if defined(__x86_64__) && defined(__GNUC__)
    __builtin_cpu_init ();
    if (__builtin_cpu_supports ("avx512f") && __builtin_cpu_supports ("avx512vl"))
      {
	return &get_avx512_ops ();
      }
    if (__builtin_cpu_supports ("avx2") && __builtin_cpu_supports ("fma"))
      {
	unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
	if (__get_cpuid (1, &eax, &ebx, &ecx, &edx) && ((ecx & (1u << 29)) != 0u))
	  {
	    return &get_avx2_f16c_ops ();
	  }
	return &get_avx2_ops ();
      }
#endif
    return &get_scalar_ops ();
  }

  const simd_ops &get_simd_ops () noexcept
  {
    static const simd_ops *const best = select_best_ops ();
    return *best;
  }

  bool has_f16c_runtime () noexcept
  {
    return get_simd_ops ().has_f16c;
  }

  double compute_hamming_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    uint32_t diff = 0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	const bool ba = (a[i] > 0.0f);
	const bool bb = (b[i] > 0.0f);
	if (ba != bb)
	  {
	    ++diff;
	  }
      }
    return static_cast<double> (diff);
  }

  double compute_jaccard_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    uint32_t inter = 0;
    uint32_t uni = 0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	const bool ba = (a[i] > 0.0f);
	const bool bb = (b[i] > 0.0f);
	if (ba && bb)
	  {
	    ++inter;
	    ++uni;
	  }
	else if (ba || bb)
	  {
	    ++uni;
	  }
      }
    if (uni == 0)
      {
	return 0.0;
      }
    return 1.0 - static_cast<double> (inter) / static_cast<double> (uni);
  }

  double compute_distance_fp32 (distance_metric metric, const float *a, const float *b, uint16_t dim) noexcept
  {
    const simd_ops &ops = get_simd_ops ();
    switch (metric)
      {
      case distance_metric::L2:
	{
	  float sq = ops.l2_sq_fp32 (a, b, dim);
	  return (sq > 0.0f) ? std::sqrt (static_cast<double> (sq)) : 0.0;
	}
      case distance_metric::COSINE:
	return static_cast<double> (ops.cosine_dist_fp32 (a, b, dim));
      case distance_metric::NEG_INNER_PRODUCT:
	return static_cast<double> (ops.neg_ip_fp32 (a, b, dim));
      case distance_metric::L1:
	return static_cast<double> (ops.l1_fp32 (a, b, dim));
      case distance_metric::HAMMING:
	return compute_hamming_fp32 (a, b, dim);
      case distance_metric::JACCARD:
	return compute_jaccard_fp32 (a, b, dim);
      }
    return 1.0;
  }

  double compute_norm_fp32 (const float *a, uint16_t dim) noexcept
  {
    double sum = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	double v = static_cast<double> (a[i]);
	sum += v * v;
      }
    return std::sqrt (sum);
  }

  float compute_distance_int8 (distance_metric metric,
			       const int8_t *a, float min_a, float scale_a,
			       const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    const simd_ops &ops = get_simd_ops ();
    switch (metric)
      {
      case distance_metric::L2:
	{
	  float sq = ops.l2_sq_int8 (a, min_a, scale_a, b, min_b, scale_b, dim);
	  return (sq > 0.0f) ? std::sqrt (sq) : 0.0f;
	}
      case distance_metric::COSINE:
	return ops.cosine_dist_int8 (a, min_a, scale_a, b, min_b, scale_b, dim);
      case distance_metric::NEG_INNER_PRODUCT:
	return ops.neg_ip_int8 (a, min_a, scale_a, b, min_b, scale_b, dim);
      case distance_metric::L1:
	return ops.l1_int8 (a, min_a, scale_a, b, min_b, scale_b, dim);
      case distance_metric::HAMMING:
	{
	  uint32_t diff = 0;
	  for (uint16_t i = 0; i < dim; ++i)
	    {
	      const bool ba = (min_a + static_cast<float> (static_cast<int> (a[i]) + 127) * scale_a) > 0.0f;
	      const bool bb = (min_b + static_cast<float> (static_cast<int> (b[i]) + 127) * scale_b) > 0.0f;
	      if (ba != bb)
		{
		  ++diff;
		}
	    }
	  return static_cast<float> (diff);
	}
      case distance_metric::JACCARD:
	{
	  uint32_t inter = 0;
	  uint32_t uni = 0;
	  for (uint16_t i = 0; i < dim; ++i)
	    {
	      const bool ba = (min_a + static_cast<float> (static_cast<int> (a[i]) + 127) * scale_a) > 0.0f;
	      const bool bb = (min_b + static_cast<float> (static_cast<int> (b[i]) + 127) * scale_b) > 0.0f;
	      if (ba && bb)
		{
		  ++inter;
		  ++uni;
		}
	      else if (ba || bb)
		{
		  ++uni;
		}
	    }
	  return (uni == 0) ? 0.0f : static_cast<float> (1.0 - static_cast<double> (inter) / static_cast<double> (uni));
	}
      }
    return 1.0f;
  }

  void quantize_fp32_to_int8 (const float *src, uint16_t dim,
			      int8_t *dst, float &out_min, float &out_scale) noexcept
  {
    if (dim == 0 || src == nullptr || dst == nullptr)
      {
	out_min = 0.0f;
	out_scale = 0.0f;
	return;
      }

    float vmin = src[0];
    float vmax = src[0];
    for (uint16_t i = 1; i < dim; ++i)
      {
	if (src[i] < vmin)
	  {
	    vmin = src[i];
	  }
	if (src[i] > vmax)
	  {
	    vmax = src[i];
	  }
      }

    out_min = vmin;
    const double range = static_cast<double> (vmax) - static_cast<double> (vmin);
    if (!(range > 0.0) || !std::isfinite (range))
      {
	out_scale = 0.0f;
	for (uint16_t i = 0; i < dim; ++i)
	  {
	    dst[i] = static_cast<int8_t> (-127);
	  }
	return;
      }

    const double scale_d = range / 254.0;
    const double inv_scale = 254.0 / range;
    out_scale = static_cast<float> (scale_d);
    for (uint16_t i = 0; i < dim; ++i)
      {
	int q = static_cast<int> (std::lround ((static_cast<double> (src[i]) - static_cast<double> (vmin)) * inv_scale))
		- 127;
	if (q < -127)
	  {
	    q = -127;
	  }
	else if (q > 127)
	  {
	    q = 127;
	  }
	dst[i] = static_cast<int8_t> (q);
      }
  }

  void quantize_fp32_to_u7 (const float *src, uint16_t dim,
			    uint8_t *dst, float &out_min, float &out_scale,
			    int32_t &out_sum_u, double &out_norm_sq) noexcept
  {
    out_sum_u = 0;
    out_norm_sq = 0.0;
    if (dim == 0 || src == nullptr || dst == nullptr)
      {
	out_min = 0.0f;
	out_scale = 0.0f;
	return;
      }
    float vmin = src[0];
    float vmax = src[0];
    for (uint16_t i = 1; i < dim; ++i)
      {
	if (src[i] < vmin)
	  {
	    vmin = src[i];
	  }
	if (src[i] > vmax)
	  {
	    vmax = src[i];
	  }
      }
    out_min = vmin;
    const double range = static_cast<double> (vmax) - static_cast<double> (vmin);
    if (range <= 0.0 || !std::isfinite (range))
      {
	out_scale = 0.0f;
	std::memset (dst, 0, dim);
	out_norm_sq = static_cast<double> (dim) * static_cast<double> (vmin) * static_cast<double> (vmin);
	return;
      }
    const double scale_d = range / 127.0;
    const double inv_scale = 127.0 / range;
    out_scale = static_cast<float> (scale_d);
    int32_t sum_u = 0;
    double nsq = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	long q = std::lround ((static_cast<double> (src[i]) - static_cast<double> (vmin)) * inv_scale);
	if (q < 0)
	  {
	    q = 0;
	  }
	else if (q > 127)
	  {
	    q = 127;
	  }
	dst[i] = static_cast<uint8_t> (q);
	sum_u += static_cast<int32_t> (q);
	const double recon = static_cast<double> (vmin) + static_cast<double> (q) * scale_d;
	nsq += recon * recon;
      }
    out_sum_u = sum_u;
    out_norm_sq = nsq;
  }

  void dequantize_int8_to_fp32 (const int8_t *src, uint16_t dim,
				float q_min, float q_scale, float *dst) noexcept
  {
    for (uint16_t i = 0; i < dim; ++i)
      {
	dst[i] = q_min + static_cast<float> (static_cast<int> (src[i]) + 127) * q_scale;
      }
  }

  uint16_t fp32_to_fp16 (float f) noexcept
  {
    uint32_t bits = 0;
    std::memcpy (&bits, &f, sizeof (bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exp = static_cast<int32_t> ((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;

    if (exp <= 0)
      {
	if (exp < -10)
	  {
	    return static_cast<uint16_t> (sign);
	  }
	mant |= 0x00800000u;
	const uint32_t shift = static_cast<uint32_t> (14 - exp);
	const uint32_t round_bit = 1u << (shift - 1u);
	uint32_t half_mant = mant >> shift;
	const uint32_t rem = mant & ((1u << shift) - 1u);
	if (rem > round_bit || (rem == round_bit && (half_mant & 1u) != 0u))
	  {
	    ++half_mant;
	  }
	return static_cast<uint16_t> (sign | half_mant);
      }
    if (exp >= 31)
      {
	/* Clamp finite overflow to max finite binary16 (65504.0) to never emit Inf/NaN. */
	return static_cast<uint16_t> (sign | 0x7BFFu);
      }

    uint32_t half_mant = mant >> 13;
    const uint32_t rem = mant & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (half_mant & 1u) != 0u))
      {
	++half_mant;
	if (half_mant >= 0x0400u)
	  {
	    half_mant = 0;
	    ++exp;
	    if (exp >= 31)
	      {
		return static_cast<uint16_t> (sign | 0x7BFFu);
	      }
	  }
      }
    return static_cast<uint16_t> (sign | (static_cast<uint32_t> (exp) << 10) | half_mant);
  }

  static float fp16_to_fp32_compute (uint16_t h) noexcept
  {
    const uint32_t sign = static_cast<uint32_t> (h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;

    if (exp == 0)
      {
	if (mant == 0)
	  {
	    bits = sign;
	  }
	else
	  {
	    /* Subnormal binary16 -> normalized binary32 */
	    exp = 127 - 14;
	    while ((mant & 0x0400u) == 0u)
	      {
		mant <<= 1;
		--exp;
	      }
	    mant &= 0x03FFu;
	    bits = sign | (exp << 23) | (mant << 13);
	  }
      }
    else if (exp == 31)
      {
	bits = sign | 0x7F800000u | (mant << 13);
      }
    else
      {
	bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
      }

    float out = 0.0f;
    std::memcpy (&out, &bits, sizeof (out));
    return out;
  }

  static const float *get_fp16_lut () noexcept
  {
    static float lut[65536];
    static const bool inited = [] ()
      {
	for (uint32_t h = 0; h < 65536u; ++h)
	  {
	    lut[h] = fp16_to_fp32_compute (static_cast<uint16_t> (h));
	  }
	return true;
      } ();
    (void) inited;
    return lut;
  }

  float fp16_to_fp32 (uint16_t h) noexcept
  {
    return get_fp16_lut ()[h];
  }

  void quantize_fp32_to_fp16 (const float *src, uint16_t dim, uint16_t *dst) noexcept
  {
    const simd_ops &ops = get_simd_ops ();
    if (ops.fp32_to_fp16_batch != nullptr)
      {
	ops.fp32_to_fp16_batch (src, dim, dst);
	return;
      }
    for (uint16_t i = 0; i < dim; ++i)
      {
	dst[i] = fp32_to_fp16 (src[i]);
      }
  }

  void dequantize_fp16_to_fp32 (const uint16_t *src, uint16_t dim, float *dst) noexcept
  {
    const simd_ops &ops = get_simd_ops ();
    if (ops.fp16_to_fp32_batch != nullptr)
      {
	ops.fp16_to_fp32_batch (src, dim, dst);
	return;
      }
    const float *lut = get_fp16_lut ();
    for (uint16_t i = 0; i < dim; ++i)
      {
	dst[i] = lut[src[i]];
      }
  }

  float compute_distance_fp16 (distance_metric metric,
			       const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept
  {
    const simd_ops &ops = get_simd_ops ();
    if (ops.has_f16c)
      {
	switch (metric)
	  {
	  case distance_metric::L2:
	    {
	      float sq = ops.l2_sq_fp16 (a, b, dim);
	      return (sq > 0.0f) ? std::sqrt (sq) : 0.0f;
	    }
	  case distance_metric::COSINE:
	    return ops.cosine_dist_fp16 (a, b, dim);
	  case distance_metric::NEG_INNER_PRODUCT:
	    return ops.neg_ip_fp16 (a, b, dim);
	  case distance_metric::L1:
	    return ops.l1_fp16 (a, b, dim);
	  case distance_metric::HAMMING:
	  case distance_metric::JACCARD:
	    break;
	  }
      }

    constexpr uint16_t CHUNK = 256;
    alignas (32) float buf_a[CHUNK];
    alignas (32) float buf_b[CHUNK];

    switch (metric)
      {
      case distance_metric::L2:
	{
	  double sum = 0.0;
	  for (uint32_t off = 0; off < dim; off += CHUNK)
	    {
	      const uint16_t n = static_cast<uint16_t> ((dim - off > CHUNK) ? CHUNK : (dim - off));
	      dequantize_fp16_to_fp32 (a + off, n, buf_a);
	      dequantize_fp16_to_fp32 (b + off, n, buf_b);
	      sum += static_cast<double> (ops.l2_sq_fp32 (buf_a, buf_b, n));
	    }
	  return static_cast<float> (std::sqrt (sum > 0.0 ? sum : 0.0));
	}
      case distance_metric::NEG_INNER_PRODUCT:
	{
	  double sum = 0.0;
	  for (uint32_t off = 0; off < dim; off += CHUNK)
	    {
	      const uint16_t n = static_cast<uint16_t> ((dim - off > CHUNK) ? CHUNK : (dim - off));
	      dequantize_fp16_to_fp32 (a + off, n, buf_a);
	      dequantize_fp16_to_fp32 (b + off, n, buf_b);
	      sum += static_cast<double> (ops.neg_ip_fp32 (buf_a, buf_b, n));
	    }
	  return static_cast<float> (sum);
	}
      case distance_metric::L1:
	{
	  double sum = 0.0;
	  for (uint32_t off = 0; off < dim; off += CHUNK)
	    {
	      const uint16_t n = static_cast<uint16_t> ((dim - off > CHUNK) ? CHUNK : (dim - off));
	      dequantize_fp16_to_fp32 (a + off, n, buf_a);
	      dequantize_fp16_to_fp32 (b + off, n, buf_b);
	      sum += static_cast<double> (ops.l1_fp32 (buf_a, buf_b, n));
	    }
	  return static_cast<float> (sum);
	}
      case distance_metric::HAMMING:
	{
	  uint32_t diff = 0;
	  for (uint16_t i = 0; i < dim; ++i)
	    {
	      const bool ba = ((a[i] & 0x8000u) == 0u) && ((a[i] & 0x7FFFu) != 0u);
	      const bool bb = ((b[i] & 0x8000u) == 0u) && ((b[i] & 0x7FFFu) != 0u);
	      if (ba != bb)
		{
		  ++diff;
		}
	    }
	  return static_cast<float> (diff);
	}
      case distance_metric::JACCARD:
	{
	  uint32_t inter = 0;
	  uint32_t uni = 0;
	  for (uint16_t i = 0; i < dim; ++i)
	    {
	      const bool ba = ((a[i] & 0x8000u) == 0u) && ((a[i] & 0x7FFFu) != 0u);
	      const bool bb = ((b[i] & 0x8000u) == 0u) && ((b[i] & 0x7FFFu) != 0u);
	      if (ba && bb)
		{
		  ++inter;
		  ++uni;
		}
	      else if (ba || bb)
		{
		  ++uni;
		}
	    }
	  return (uni == 0) ? 0.0f : static_cast<float> (1.0 - static_cast<double> (inter) / static_cast<double> (uni));
	}
      case distance_metric::COSINE:
      default:
	{
	  double dot = 0.0;
	  double na = 0.0;
	  double nb = 0.0;
	  for (uint32_t off = 0; off < dim; off += CHUNK)
	    {
	      const uint16_t n = static_cast<uint16_t> ((dim - off > CHUNK) ? CHUNK : (dim - off));
	      dequantize_fp16_to_fp32 (a + off, n, buf_a);
	      dequantize_fp16_to_fp32 (b + off, n, buf_b);
	      dot -= static_cast<double> (ops.neg_ip_fp32 (buf_a, buf_b, n));
	      na -= static_cast<double> (ops.neg_ip_fp32 (buf_a, buf_a, n));
	      nb -= static_cast<double> (ops.neg_ip_fp32 (buf_b, buf_b, n));
	    }
	  if (na <= 0.0 || nb <= 0.0)
	    {
	      return 1.0f;
	    }
	  double cos_sim = dot / std::sqrt (na * nb);
	  if (cos_sim > 1.0)
	    {
	      cos_sim = 1.0;
	    }
	  else if (cos_sim < -1.0)
	    {
	      cos_sim = -1.0;
	    }
	  return static_cast<float> (1.0 - cos_sim);
	}
      }
  }

  float compute_distance_fp16_fp32 (distance_metric metric,
				    const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept
  {
    const simd_ops &ops = get_simd_ops ();
    if (ops.has_f16c)
      {
	switch (metric)
	  {
	  case distance_metric::L2:
	    {
	      float sq = ops.l2_sq_fp16_fp32 (a_fp16, b_fp32, dim);
	      return (sq > 0.0f) ? std::sqrt (sq) : 0.0f;
	    }
	  case distance_metric::COSINE:
	    return ops.cosine_dist_fp16_fp32 (a_fp16, b_fp32, dim);
	  case distance_metric::NEG_INNER_PRODUCT:
	    return ops.neg_ip_fp16_fp32 (a_fp16, b_fp32, dim);
	  case distance_metric::L1:
	    return ops.l1_fp16_fp32 (a_fp16, b_fp32, dim);
	  case distance_metric::HAMMING:
	  case distance_metric::JACCARD:
	    break;
	  }
      }

    constexpr uint16_t CHUNK = 256;
    alignas (32) float buf_a[CHUNK];

    switch (metric)
      {
      case distance_metric::L2:
	{
	  double sum = 0.0;
	  for (uint32_t off = 0; off < dim; off += CHUNK)
	    {
	      const uint16_t n = static_cast<uint16_t> ((dim - off > CHUNK) ? CHUNK : (dim - off));
	      dequantize_fp16_to_fp32 (a_fp16 + off, n, buf_a);
	      sum += static_cast<double> (ops.l2_sq_fp32 (buf_a, b_fp32 + off, n));
	    }
	  return static_cast<float> (std::sqrt (sum > 0.0 ? sum : 0.0));
	}
      case distance_metric::NEG_INNER_PRODUCT:
	{
	  double sum = 0.0;
	  for (uint32_t off = 0; off < dim; off += CHUNK)
	    {
	      const uint16_t n = static_cast<uint16_t> ((dim - off > CHUNK) ? CHUNK : (dim - off));
	      dequantize_fp16_to_fp32 (a_fp16 + off, n, buf_a);
	      sum += static_cast<double> (ops.neg_ip_fp32 (buf_a, b_fp32 + off, n));
	    }
	  return static_cast<float> (sum);
	}
      case distance_metric::L1:
	{
	  double sum = 0.0;
	  for (uint32_t off = 0; off < dim; off += CHUNK)
	    {
	      const uint16_t n = static_cast<uint16_t> ((dim - off > CHUNK) ? CHUNK : (dim - off));
	      dequantize_fp16_to_fp32 (a_fp16 + off, n, buf_a);
	      sum += static_cast<double> (ops.l1_fp32 (buf_a, b_fp32 + off, n));
	    }
	  return static_cast<float> (sum);
	}
      case distance_metric::HAMMING:
	{
	  uint32_t diff = 0;
	  for (uint16_t i = 0; i < dim; ++i)
	    {
	      const bool ba = ((a_fp16[i] & 0x8000u) == 0u) && ((a_fp16[i] & 0x7FFFu) != 0u);
	      const bool bb = (b_fp32[i] > 0.0f);
	      if (ba != bb)
		{
		  ++diff;
		}
	    }
	  return static_cast<float> (diff);
	}
      case distance_metric::JACCARD:
	{
	  uint32_t inter = 0;
	  uint32_t uni = 0;
	  for (uint16_t i = 0; i < dim; ++i)
	    {
	      const bool ba = ((a_fp16[i] & 0x8000u) == 0u) && ((a_fp16[i] & 0x7FFFu) != 0u);
	      const bool bb = (b_fp32[i] > 0.0f);
	      if (ba && bb)
		{
		  ++inter;
		  ++uni;
		}
	      else if (ba || bb)
		{
		  ++uni;
		}
	    }
	  return (uni == 0) ? 0.0f : static_cast<float> (1.0 - static_cast<double> (inter) / static_cast<double> (uni));
	}
      case distance_metric::COSINE:
      default:
	{
	  double dot = 0.0;
	  double na = 0.0;
	  double nb = 0.0;
	  for (uint32_t off = 0; off < dim; off += CHUNK)
	    {
	      const uint16_t n = static_cast<uint16_t> ((dim - off > CHUNK) ? CHUNK : (dim - off));
	      dequantize_fp16_to_fp32 (a_fp16 + off, n, buf_a);
	      const float *bp = b_fp32 + off;
	      dot -= static_cast<double> (ops.neg_ip_fp32 (buf_a, bp, n));
	      na -= static_cast<double> (ops.neg_ip_fp32 (buf_a, buf_a, n));
	      nb -= static_cast<double> (ops.neg_ip_fp32 (bp, bp, n));
	    }
	  if (na <= 0.0 || nb <= 0.0)
	    {
	      return 1.0f;
	    }
	  double cos_sim = dot / std::sqrt (na * nb);
	  if (cos_sim > 1.0)
	    {
	      cos_sim = 1.0;
	    }
	  else if (cos_sim < -1.0)
	    {
	      cos_sim = -1.0;
	    }
	  return static_cast<float> (1.0 - cos_sim);
	}
      }
  }

  static inline uint32_t popcount64 (uint64_t x) noexcept
  {
#if defined(__GNUC__) || defined(__clang__)
    return static_cast<uint32_t> (__builtin_popcountll (x));
#else
    uint32_t c = 0;
    while (x != 0)
      {
	x &= (x - 1);
	++c;
      }
    return c;
#endif
  }

  void quantize_fp32_to_bq1 (const float *src, uint16_t dim, uint8_t *dst_payload) noexcept
  {
    if (dim == 0 || src == nullptr || dst_payload == nullptr)
      {
	return;
      }
    const size_t nwords = (static_cast<size_t> (dim) + 63u) / 64u;
    std::memset (dst_payload, 0, nwords * sizeof (uint64_t));

    double norm_sq = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	const float v = src[i];
	norm_sq += static_cast<double> (v) * static_cast<double> (v);
	if (v > 0.0f)
	  {
	    const size_t w = i >> 6;
	    const uint64_t bit = uint64_t (1) << (i & 63u);
	    uint64_t cur = 0;
	    std::memcpy (&cur, dst_payload + w * sizeof (uint64_t), sizeof (uint64_t));
	    cur |= bit;
	    std::memcpy (dst_payload + w * sizeof (uint64_t), &cur, sizeof (uint64_t));
	  }
      }
    const float norm = static_cast<float> (std::sqrt (norm_sq));
    std::memcpy (dst_payload + nwords * sizeof (uint64_t), &norm, sizeof (float));
  }

  float compute_distance_bq1 (distance_metric metric,
			      const uint8_t *a_payload, const uint8_t *b_payload, uint16_t dim) noexcept
  {
    if (dim == 0 || a_payload == nullptr || b_payload == nullptr)
      {
	return 1.0f;
      }
    const size_t nwords = (static_cast<size_t> (dim) + 63u) / 64u;
    if (metric == distance_metric::JACCARD)
      {
	uint32_t inter = 0;
	uint32_t uni = 0;
	for (size_t w = 0; w < nwords; ++w)
	  {
	    uint64_t wa = 0, wb = 0;
	    std::memcpy (&wa, a_payload + w * sizeof (uint64_t), sizeof (uint64_t));
	    std::memcpy (&wb, b_payload + w * sizeof (uint64_t), sizeof (uint64_t));
	    inter += popcount64 (wa & wb);
	    uni += popcount64 (wa | wb);
	  }
	return (uni == 0) ? 0.0f : static_cast<float> (1.0 - static_cast<double> (inter) / static_cast<double> (uni));
      }

    uint32_t hamming = 0;
    for (size_t w = 0; w < nwords; ++w)
      {
	uint64_t wa = 0, wb = 0;
	std::memcpy (&wa, a_payload + w * sizeof (uint64_t), sizeof (uint64_t));
	std::memcpy (&wb, b_payload + w * sizeof (uint64_t), sizeof (uint64_t));
	hamming += popcount64 (wa ^ wb);
      }

    if (metric == distance_metric::HAMMING)
      {
	return static_cast<float> (hamming);
      }

    /* Monotonic angular proxy for COSINE / L2 / IP / L1:
     * cos(theta) ~= cos(pi * hamming / dim), so 1 - cos(theta) is in [0, 2] matching FP32 & LUT. */
    float na = 0.0f, nb = 0.0f;
    std::memcpy (&na, a_payload + nwords * sizeof (uint64_t), sizeof (float));
    std::memcpy (&nb, b_payload + nwords * sizeof (uint64_t), sizeof (float));
    const double frac = static_cast<double> (hamming) / static_cast<double> (dim);
    const double cos_est = std::cos (3.14159265358979323846 * frac);
    if (metric == distance_metric::COSINE)
      {
	if (na <= 0.0f || nb <= 0.0f)
	  {
	    return 1.0f;
	  }
	return static_cast<float> (1.0 - cos_est);
      }

    if (metric == distance_metric::NEG_INNER_PRODUCT)
      {
	double v = -(static_cast<double> (na) * static_cast<double> (nb) * cos_est);
	return (v == 0.0) ? 0.0f : static_cast<float> (v);
      }
    /* L2 / L1 proxy using norm + angular cosine estimate */
    const double l2_sq = static_cast<double> (na) * na + static_cast<double> (nb) * nb
			 - 2.0 * static_cast<double> (na) * nb * cos_est;
    return static_cast<float> (std::sqrt (l2_sq > 0.0 ? l2_sq : 0.0));
  }

  void build_bq1_query_lut (const float *query_fp32, uint16_t dim,
			    float *out_lut, float &out_query_norm) noexcept
  {
    if (dim == 0 || query_fp32 == nullptr || out_lut == nullptr)
      {
	out_query_norm = 0.0f;
	return;
      }
    double norm_sq = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	norm_sq += static_cast<double> (query_fp32[i]) * static_cast<double> (query_fp32[i]);
      }
    out_query_norm = static_cast<float> (std::sqrt (norm_sq));
    const float inv_norm = (out_query_norm > 0.0f && std::isfinite (out_query_norm))
			   ? (1.0f / out_query_norm) : 0.0f;

    const size_t nbytes = (static_cast<size_t> (dim) + 7u) / 8u;
    for (size_t b = 0; b < nbytes; ++b)
      {
	const uint16_t base = static_cast<uint16_t> (b * 8u);
	const uint16_t cnt = (base + 8u <= dim) ? 8u : static_cast<uint16_t> (dim - base);
	float qv[8] = { 0.0f };
	for (uint16_t k = 0; k < cnt; ++k)
	  {
	    qv[k] = query_fp32[base + k] * inv_norm;
	  }
	float *tbl = out_lut + b * 256u;
	for (uint32_t mask = 0; mask < 256u; ++mask)
	  {
	    float acc = 0.0f;
	    for (uint16_t k = 0; k < cnt; ++k)
	      {
		acc += ((mask & (1u << k)) != 0u) ? qv[k] : -qv[k];
	      }
	    tbl[mask] = acc;
	  }
      }
  }

  float compute_distance_bq1_lut (distance_metric metric,
				  const uint8_t *node_payload, const float *query_lut,
				  float query_norm, uint16_t dim) noexcept
  {
    if (dim == 0 || node_payload == nullptr || query_lut == nullptr)
      {
	return 1.0f;
      }
    const size_t nwords = (static_cast<size_t> (dim) + 63u) / 64u;
    float node_norm = 0.0f;
    std::memcpy (&node_norm, node_payload + nwords * sizeof (uint64_t), sizeof (float));

    const size_t nbytes = (static_cast<size_t> (dim) + 7u) / 8u;
    float asym_dot = 0.0f;
    for (size_t b = 0; b < nbytes; ++b)
      {
	asym_dot += query_lut[b * 256u + node_payload[b]];
      }
    /* asym_dot ~= sqrt(dim) * cos(theta), so higher asym_dot => smaller cosine distance. */
    const double inv_sqrt_dim = 1.0 / std::sqrt (static_cast<double> (dim));
    if (metric == distance_metric::COSINE)
      {
	if (node_norm <= 0.0f || query_norm <= 0.0f)
	  {
	    return 1.0f;
	  }
	double sim = static_cast<double> (asym_dot) * inv_sqrt_dim;
	if (sim > 1.0) sim = 1.0;
	else if (sim < -1.0) sim = -1.0;
	return static_cast<float> (1.0 - sim);
      }
    const double nn = static_cast<double> (node_norm);
    const double qn = static_cast<double> (query_norm);
    const double ip_est = nn * qn * (static_cast<double> (asym_dot) * inv_sqrt_dim);
    if (metric == distance_metric::NEG_INNER_PRODUCT)
      {
	return (ip_est == 0.0) ? 0.0f : static_cast<float> (-ip_est);
      }
    const double l2_sq = nn * nn + qn * qn - 2.0 * ip_est;
    return static_cast<float> (std::sqrt (l2_sq > 0.0 ? l2_sq : 0.0));
  }

} /* namespace cubvector */
