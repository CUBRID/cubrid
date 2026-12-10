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

  const simd_ops &get_scalar_ops () noexcept
  {
    static const simd_ops ops = {
      scalar_l2_sq_fp32,
      scalar_cosine_dist_fp32,
      scalar_neg_ip_fp32,
      scalar_l2_sq_int8,
      scalar_cosine_dist_int8,
      scalar_neg_ip_int8,
      "SCALAR"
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
	return ops.l2_sq_int8 (a, min_a, scale_a, b, min_b, scale_b, dim);
      case distance_metric::COSINE:
	return ops.cosine_dist_int8 (a, min_a, scale_a, b, min_b, scale_b, dim);
      case distance_metric::NEG_INNER_PRODUCT:
	return ops.neg_ip_int8 (a, min_a, scale_a, b, min_b, scale_b, dim);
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
    float range = vmax - vmin;
    if (range <= 1e-12f)
      {
	out_scale = 0.0f;
	for (uint16_t i = 0; i < dim; ++i)
	  {
	    dst[i] = static_cast<int8_t> (-127);
	  }
	return;
      }

    out_scale = range / 254.0f;
    float inv_scale = 254.0f / range;
    for (uint16_t i = 0; i < dim; ++i)
      {
	int q = static_cast<int> (std::lround ((src[i] - vmin) * inv_scale)) - 127;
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
    for (uint16_t i = 0; i < dim; ++i)
      {
	dst[i] = fp32_to_fp16 (src[i]);
      }
  }

  void dequantize_fp16_to_fp32 (const uint16_t *src, uint16_t dim, float *dst) noexcept
  {
    const float *lut = get_fp16_lut ();
    for (uint16_t i = 0; i < dim; ++i)
      {
	dst[i] = lut[src[i]];
      }
  }

  float compute_distance_fp16 (distance_metric metric,
			       const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept
  {
    constexpr uint16_t CHUNK = 256;
    alignas (32) float buf_a[CHUNK];
    alignas (32) float buf_b[CHUNK];
    const simd_ops &ops = get_simd_ops ();

    switch (metric)
      {
      case distance_metric::L2:
	{
	  double sum = 0.0;
	  for (uint16_t off = 0; off < dim; off = static_cast<uint16_t> (off + CHUNK))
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
	  for (uint16_t off = 0; off < dim; off = static_cast<uint16_t> (off + CHUNK))
	    {
	      const uint16_t n = static_cast<uint16_t> ((dim - off > CHUNK) ? CHUNK : (dim - off));
	      dequantize_fp16_to_fp32 (a + off, n, buf_a);
	      dequantize_fp16_to_fp32 (b + off, n, buf_b);
	      sum += static_cast<double> (ops.neg_ip_fp32 (buf_a, buf_b, n));
	    }
	  return static_cast<float> (sum);
	}
      case distance_metric::COSINE:
      default:
	{
	  double dot = 0.0;
	  double na = 0.0;
	  double nb = 0.0;
	  for (uint16_t off = 0; off < dim; off = static_cast<uint16_t> (off + CHUNK))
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
    constexpr uint16_t CHUNK = 256;
    alignas (32) float buf_a[CHUNK];
    const simd_ops &ops = get_simd_ops ();

    switch (metric)
      {
      case distance_metric::L2:
	{
	  double sum = 0.0;
	  for (uint16_t off = 0; off < dim; off = static_cast<uint16_t> (off + CHUNK))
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
	  for (uint16_t off = 0; off < dim; off = static_cast<uint16_t> (off + CHUNK))
	    {
	      const uint16_t n = static_cast<uint16_t> ((dim - off > CHUNK) ? CHUNK : (dim - off));
	      dequantize_fp16_to_fp32 (a_fp16 + off, n, buf_a);
	      sum += static_cast<double> (ops.neg_ip_fp32 (buf_a, b_fp32 + off, n));
	    }
	  return static_cast<float> (sum);
	}
      case distance_metric::COSINE:
      default:
	{
	  double dot = 0.0;
	  double na = 0.0;
	  double nb = 0.0;
	  for (uint16_t off = 0; off < dim; off = static_cast<uint16_t> (off + CHUNK))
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

} /* namespace cubvector */
