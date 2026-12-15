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
 * vector_simd_avx2.cpp - AVX2+FMA vector distance kernels (compiled with -mavx2 -mfma)
 */

#include "vector_simd.hpp"

#include <cmath>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubvector
{

#if defined(__x86_64__) || defined(_M_X64)

  static inline float hsum256_ps (__m256 v) noexcept
  {
    __m128 low = _mm256_castps256_ps128 (v);
    __m128 high = _mm256_extractf128_ps (v, 1);
    __m128 sum = _mm_add_ps (low, high);
    __m128 shuf = _mm_movehdup_ps (sum);
    sum = _mm_add_ps (sum, shuf);
    shuf = _mm_movehl_ps (shuf, sum);
    sum = _mm_add_ss (sum, shuf);
    return _mm_cvtss_f32 (sum);
  }

  static float avx2_l2_sq_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    __m256 acc = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_loadu_ps (a + i);
	__m256 vb = _mm256_loadu_ps (b + i);
	__m256 diff = _mm256_sub_ps (va, vb);
	acc = _mm256_fmadd_ps (diff, diff, acc);
      }
    float sum = hsum256_ps (acc);
    for (; i < dim; ++i)
      {
	float d = a[i] - b[i];
	sum += d * d;
      }
    return sum;
  }

  static float avx2_cosine_dist_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    __m256 vdot = _mm256_setzero_ps ();
    __m256 vna = _mm256_setzero_ps ();
    __m256 vnb = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_loadu_ps (a + i);
	__m256 vb = _mm256_loadu_ps (b + i);
	vdot = _mm256_fmadd_ps (va, vb, vdot);
	vna = _mm256_fmadd_ps (va, va, vna);
	vnb = _mm256_fmadd_ps (vb, vb, vnb);
      }
    double dot = static_cast<double> (hsum256_ps (vdot));
    double na = static_cast<double> (hsum256_ps (vna));
    double nb = static_cast<double> (hsum256_ps (vnb));
    for (; i < dim; ++i)
      {
	double va = static_cast<double> (a[i]);
	double vb = static_cast<double> (b[i]);
	dot += va * vb;
	na += va * va;
	nb += vb * vb;
      }
    if (!std::isfinite (dot) || !std::isfinite (na) || !std::isfinite (nb) || na == 0.0 || nb == 0.0)
      {
	/* Recompute in double on FP32 overflow/underflow so AVX2 matches scalar exactly (never NaN). */
	dot = 0.0;
	na = 0.0;
	nb = 0.0;
	for (uint16_t j = 0; j < dim; ++j)
	  {
	    double va = static_cast<double> (a[j]);
	    double vb = static_cast<double> (b[j]);
	    dot += va * vb;
	    na += va * va;
	    nb += vb * vb;
	  }
      }
    double denom = std::sqrt (na) * std::sqrt (nb);
    if (denom <= 0.0 || !std::isfinite (denom))
      {
	return 1.0f;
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

  static float avx2_neg_ip_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    __m256 acc = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_loadu_ps (a + i);
	__m256 vb = _mm256_loadu_ps (b + i);
	acc = _mm256_fmadd_ps (va, vb, acc);
      }
    float dot = hsum256_ps (acc);
    for (; i < dim; ++i)
      {
	dot += a[i] * b[i];
      }
    return (dot == 0.0f) ? 0.0f : -dot;
  }

  static float avx2_l1_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    const __m256 sign_mask = _mm256_set1_ps (-0.0f);
    __m256 acc = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_loadu_ps (a + i);
	__m256 vb = _mm256_loadu_ps (b + i);
	__m256 diff = _mm256_sub_ps (va, vb);
	acc = _mm256_add_ps (acc, _mm256_andnot_ps (sign_mask, diff));
      }
    float sum = hsum256_ps (acc);
    for (; i < dim; ++i)
      {
	sum += std::fabs (a[i] - b[i]);
      }
    return sum;
  }

  static inline __m256 load_int8_as_fp32 (const int8_t *p, __m256 vmin, __m256 vscale, __m256 v127) noexcept
  {
    __m128i raw8 = _mm_loadl_epi64 (reinterpret_cast<const __m128i *> (p));
    __m256i i32 = _mm256_cvtepi8_epi32 (raw8);
    __m256 f32 = _mm256_add_ps (_mm256_cvtepi32_ps (i32), v127);
    return _mm256_fmadd_ps (f32, vscale, vmin);
  }

  static float avx2_l2_sq_int8 (const int8_t *a, float min_a, float scale_a,
				const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    __m256 vmin_a = _mm256_set1_ps (min_a);
    __m256 vscale_a = _mm256_set1_ps (scale_a);
    __m256 vmin_b = _mm256_set1_ps (min_b);
    __m256 vscale_b = _mm256_set1_ps (scale_b);
    __m256 v127 = _mm256_set1_ps (127.0f);
    __m256 acc = _mm256_setzero_ps ();

    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = load_int8_as_fp32 (a + i, vmin_a, vscale_a, v127);
	__m256 vb = load_int8_as_fp32 (b + i, vmin_b, vscale_b, v127);
	__m256 diff = _mm256_sub_ps (va, vb);
	acc = _mm256_fmadd_ps (diff, diff, acc);
      }
    float sum = hsum256_ps (acc);
    for (; i < dim; ++i)
      {
	float va = min_a + static_cast<float> (static_cast<int> (a[i]) + 127) * scale_a;
	float vb = min_b + static_cast<float> (static_cast<int> (b[i]) + 127) * scale_b;
	float d = va - vb;
	sum += d * d;
      }
    return sum;
  }

  static float avx2_cosine_dist_int8 (const int8_t *a, float min_a, float scale_a,
				      const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    __m256 vmin_a = _mm256_set1_ps (min_a);
    __m256 vscale_a = _mm256_set1_ps (scale_a);
    __m256 vmin_b = _mm256_set1_ps (min_b);
    __m256 vscale_b = _mm256_set1_ps (scale_b);
    __m256 v127 = _mm256_set1_ps (127.0f);
    __m256 vdot = _mm256_setzero_ps ();
    __m256 vna = _mm256_setzero_ps ();
    __m256 vnb = _mm256_setzero_ps ();

    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = load_int8_as_fp32 (a + i, vmin_a, vscale_a, v127);
	__m256 vb = load_int8_as_fp32 (b + i, vmin_b, vscale_b, v127);
	vdot = _mm256_fmadd_ps (va, vb, vdot);
	vna = _mm256_fmadd_ps (va, va, vna);
	vnb = _mm256_fmadd_ps (vb, vb, vnb);
      }
    double dot = static_cast<double> (hsum256_ps (vdot));
    double na = static_cast<double> (hsum256_ps (vna));
    double nb = static_cast<double> (hsum256_ps (vnb));
    for (; i < dim; ++i)
      {
	double va = static_cast<double> (min_a) + static_cast<double> (static_cast<int> (a[i]) + 127) * static_cast<double> (scale_a);
	double vb = static_cast<double> (min_b) + static_cast<double> (static_cast<int> (b[i]) + 127) * static_cast<double> (scale_b);
	dot += va * vb;
	na += va * va;
	nb += vb * vb;
      }
    if (!std::isfinite (dot) || !std::isfinite (na) || !std::isfinite (nb) || na == 0.0 || nb == 0.0)
      {
	dot = 0.0;
	na = 0.0;
	nb = 0.0;
	for (uint16_t j = 0; j < dim; ++j)
	  {
	    double va = static_cast<double> (min_a)
			+ static_cast<double> (static_cast<int> (a[j]) + 127) * static_cast<double> (scale_a);
	    double vb = static_cast<double> (min_b)
			+ static_cast<double> (static_cast<int> (b[j]) + 127) * static_cast<double> (scale_b);
	    dot += va * vb;
	    na += va * va;
	    nb += vb * vb;
	  }
      }
    double denom = std::sqrt (na) * std::sqrt (nb);
    if (denom <= 0.0 || !std::isfinite (denom))
      {
	return 1.0f;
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

  static float avx2_neg_ip_int8 (const int8_t *a, float min_a, float scale_a,
				 const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    __m256 vmin_a = _mm256_set1_ps (min_a);
    __m256 vscale_a = _mm256_set1_ps (scale_a);
    __m256 vmin_b = _mm256_set1_ps (min_b);
    __m256 vscale_b = _mm256_set1_ps (scale_b);
    __m256 v127 = _mm256_set1_ps (127.0f);
    __m256 acc = _mm256_setzero_ps ();

    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = load_int8_as_fp32 (a + i, vmin_a, vscale_a, v127);
	__m256 vb = load_int8_as_fp32 (b + i, vmin_b, vscale_b, v127);
	acc = _mm256_fmadd_ps (va, vb, acc);
      }
    float dot = hsum256_ps (acc);
    for (; i < dim; ++i)
      {
	float va = min_a + static_cast<float> (static_cast<int> (a[i]) + 127) * scale_a;
	float vb = min_b + static_cast<float> (static_cast<int> (b[i]) + 127) * scale_b;
	dot += va * vb;
      }
    return (dot == 0.0f) ? 0.0f : -dot;
  }

  static float avx2_l1_int8 (const int8_t *a, float min_a, float scale_a,
			     const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    const __m256 sign_mask = _mm256_set1_ps (-0.0f);
    __m256 vmin_a = _mm256_set1_ps (min_a);
    __m256 vscale_a = _mm256_set1_ps (scale_a);
    __m256 vmin_b = _mm256_set1_ps (min_b);
    __m256 vscale_b = _mm256_set1_ps (scale_b);
    __m256 v127 = _mm256_set1_ps (127.0f);
    __m256 acc = _mm256_setzero_ps ();

    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = load_int8_as_fp32 (a + i, vmin_a, vscale_a, v127);
	__m256 vb = load_int8_as_fp32 (b + i, vmin_b, vscale_b, v127);
	__m256 diff = _mm256_sub_ps (va, vb);
	acc = _mm256_add_ps (acc, _mm256_andnot_ps (sign_mask, diff));
      }
    float sum = hsum256_ps (acc);
    for (; i < dim; ++i)
      {
	float va = min_a + static_cast<float> (static_cast<int> (a[i]) + 127) * scale_a;
	float vb = min_b + static_cast<float> (static_cast<int> (b[i]) + 127) * scale_b;
	sum += std::fabs (va - vb);
      }
    return sum;
  }

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static void f16c_fp32_to_fp16_batch (const float *src, uint16_t dim, uint16_t *dst) noexcept
  {
    const __m256 vmax = _mm256_set1_ps (65504.0f);
    const __m256 vmin = _mm256_set1_ps (-65504.0f);
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 v = _mm256_loadu_ps (src + i);
	v = _mm256_max_ps (_mm256_min_ps (v, vmax), vmin);
	__m128i h = _mm256_cvtps_ph (v, _MM_FROUND_TO_NEAREST_INT);
	_mm_storeu_si128 (reinterpret_cast<__m128i *> (dst + i), h);
      }
    for (; i < dim; ++i)
      {
	dst[i] = fp32_to_fp16 (src[i]);
      }
  }

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static void f16c_fp16_to_fp32_batch (const uint16_t *src, uint16_t dim, float *dst) noexcept
  {
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m128i h = _mm_loadu_si128 (reinterpret_cast<const __m128i *> (src + i));
	__m256 v = _mm256_cvtph_ps (h);
	_mm256_storeu_ps (dst + i, v);
      }
    for (; i < dim; ++i)
      {
	dst[i] = fp16_to_fp32 (src[i]);
      }
  }

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static float f16c_l2_sq_fp16 (const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept
  {
    __m256 acc = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (a + i)));
	__m256 vb = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b + i)));
	__m256 diff = _mm256_sub_ps (va, vb);
	acc = _mm256_fmadd_ps (diff, diff, acc);
      }
    float sum = hsum256_ps (acc);
    for (; i < dim; ++i)
      {
	float d = fp16_to_fp32 (a[i]) - fp16_to_fp32 (b[i]);
	sum += d * d;
      }
    return sum;
  }

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static float f16c_cosine_dist_fp16 (const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept
  {
    __m256 vdot = _mm256_setzero_ps ();
    __m256 vna = _mm256_setzero_ps ();
    __m256 vnb = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (a + i)));
	__m256 vb = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b + i)));
	vdot = _mm256_fmadd_ps (va, vb, vdot);
	vna = _mm256_fmadd_ps (va, va, vna);
	vnb = _mm256_fmadd_ps (vb, vb, vnb);
      }
    double dot = static_cast<double> (hsum256_ps (vdot));
    double na = static_cast<double> (hsum256_ps (vna));
    double nb = static_cast<double> (hsum256_ps (vnb));
    for (; i < dim; ++i)
      {
	double va = static_cast<double> (fp16_to_fp32 (a[i]));
	double vb = static_cast<double> (fp16_to_fp32 (b[i]));
	dot += va * vb;
	na += va * va;
	nb += vb * vb;
      }
    if (!std::isfinite (dot) || !std::isfinite (na) || !std::isfinite (nb) || na == 0.0 || nb == 0.0)
      {
	dot = 0.0;
	na = 0.0;
	nb = 0.0;
	for (uint16_t j = 0; j < dim; ++j)
	  {
	    double va = static_cast<double> (fp16_to_fp32 (a[j]));
	    double vb = static_cast<double> (fp16_to_fp32 (b[j]));
	    dot += va * vb;
	    na += va * va;
	    nb += vb * vb;
	  }
      }
    double denom = std::sqrt (na) * std::sqrt (nb);
    if (denom <= 0.0 || !std::isfinite (denom))
      {
	return 1.0f;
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

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static float f16c_neg_ip_fp16 (const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept
  {
    __m256 acc = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (a + i)));
	__m256 vb = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b + i)));
	acc = _mm256_fmadd_ps (va, vb, acc);
      }
    float dot = hsum256_ps (acc);
    for (; i < dim; ++i)
      {
	dot += fp16_to_fp32 (a[i]) * fp16_to_fp32 (b[i]);
      }
    return (dot == 0.0f) ? 0.0f : -dot;
  }

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static float f16c_l1_fp16 (const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept
  {
    const __m256 sign_mask = _mm256_set1_ps (-0.0f);
    __m256 acc = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (a + i)));
	__m256 vb = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b + i)));
	acc = _mm256_add_ps (acc, _mm256_andnot_ps (sign_mask, _mm256_sub_ps (va, vb)));
      }
    float sum = hsum256_ps (acc);
    for (; i < dim; ++i)
      {
	sum += std::fabs (fp16_to_fp32 (a[i]) - fp16_to_fp32 (b[i]));
      }
    return sum;
  }

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static float f16c_l2_sq_fp16_fp32 (const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept
  {
    __m256 acc = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (a_fp16 + i)));
	__m256 vb = _mm256_loadu_ps (b_fp32 + i);
	__m256 diff = _mm256_sub_ps (va, vb);
	acc = _mm256_fmadd_ps (diff, diff, acc);
      }
    float sum = hsum256_ps (acc);
    for (; i < dim; ++i)
      {
	float d = fp16_to_fp32 (a_fp16[i]) - b_fp32[i];
	sum += d * d;
      }
    return sum;
  }

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static float f16c_cosine_dist_fp16_fp32 (const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept
  {
    __m256 vdot = _mm256_setzero_ps ();
    __m256 vna = _mm256_setzero_ps ();
    __m256 vnb = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (a_fp16 + i)));
	__m256 vb = _mm256_loadu_ps (b_fp32 + i);
	vdot = _mm256_fmadd_ps (va, vb, vdot);
	vna = _mm256_fmadd_ps (va, va, vna);
	vnb = _mm256_fmadd_ps (vb, vb, vnb);
      }
    double dot = static_cast<double> (hsum256_ps (vdot));
    double na = static_cast<double> (hsum256_ps (vna));
    double nb = static_cast<double> (hsum256_ps (vnb));
    for (; i < dim; ++i)
      {
	double va = static_cast<double> (fp16_to_fp32 (a_fp16[i]));
	double vb = static_cast<double> (b_fp32[i]);
	dot += va * vb;
	na += va * va;
	nb += vb * vb;
      }
    if (!std::isfinite (dot) || !std::isfinite (na) || !std::isfinite (nb) || na == 0.0 || nb == 0.0)
      {
	dot = 0.0;
	na = 0.0;
	nb = 0.0;
	for (uint16_t j = 0; j < dim; ++j)
	  {
	    double va = static_cast<double> (fp16_to_fp32 (a_fp16[j]));
	    double vb = static_cast<double> (b_fp32[j]);
	    dot += va * vb;
	    na += va * va;
	    nb += vb * vb;
	  }
      }
    double denom = std::sqrt (na) * std::sqrt (nb);
    if (denom <= 0.0 || !std::isfinite (denom))
      {
	return 1.0f;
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

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static float f16c_neg_ip_fp16_fp32 (const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept
  {
    __m256 acc = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (a_fp16 + i)));
	__m256 vb = _mm256_loadu_ps (b_fp32 + i);
	acc = _mm256_fmadd_ps (va, vb, acc);
      }
    float dot = hsum256_ps (acc);
    for (; i < dim; ++i)
      {
	dot += fp16_to_fp32 (a_fp16[i]) * b_fp32[i];
      }
    return (dot == 0.0f) ? 0.0f : -dot;
  }

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static float f16c_l1_fp16_fp32 (const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept
  {
    const __m256 sign_mask = _mm256_set1_ps (-0.0f);
    __m256 acc = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (a_fp16 + i)));
	__m256 vb = _mm256_loadu_ps (b_fp32 + i);
	acc = _mm256_add_ps (acc, _mm256_andnot_ps (sign_mask, _mm256_sub_ps (va, vb)));
      }
    float sum = hsum256_ps (acc);
    for (; i < dim; ++i)
      {
	sum += std::fabs (fp16_to_fp32 (a_fp16[i]) - b_fp32[i]);
      }
    return sum;
  }

  static inline int32_t hsum256_epi32 (__m256i v) noexcept
  {
    __m128i lo = _mm256_castsi256_si128 (v);
    __m128i hi = _mm256_extracti128_si256 (v, 1);
    __m128i s = _mm_add_epi32 (lo, hi);
    s = _mm_add_epi32 (s, _mm_shuffle_epi32 (s, _MM_SHUFFLE (2, 3, 0, 1)));
    s = _mm_add_epi32 (s, _mm_shuffle_epi32 (s, _MM_SHUFFLE (1, 0, 3, 2)));
    return _mm_cvtsi128_si32 (s);
  }

  /* Overflow-free 32-wide integer dot: q_u7 in [0, 127], b_i8 in [-127, 127] -> max pair sum 32258 < INT16_MAX. */
  static int32_t avx2_dot_u7_i8 (const uint8_t *q_u7, const int8_t *b_i8, uint16_t dim) noexcept
  {
    const __m256i ones16 = _mm256_set1_epi16 (1);
    __m256i acc = _mm256_setzero_si256 ();
    uint16_t i = 0;
    for (; i + 32 <= dim; i += 32)
      {
	__m256i vq = _mm256_loadu_si256 (reinterpret_cast<const __m256i *> (q_u7 + i));
	__m256i vb = _mm256_loadu_si256 (reinterpret_cast<const __m256i *> (b_i8 + i));
	acc = _mm256_add_epi32 (acc, _mm256_madd_epi16 (_mm256_maddubs_epi16 (vq, vb), ones16));
      }
    int32_t sum = hsum256_epi32 (acc);
    for (; i < dim; ++i)
      {
	sum += static_cast<int32_t> (q_u7[i]) * static_cast<int32_t> (b_i8[i]);
      }
    return sum;
  }

  static void avx2_dot_u7_i8_4x (const uint8_t *q_u7, const int8_t *b0, const int8_t *b1,
				 const int8_t *b2, const int8_t *b3, uint16_t dim, int32_t out[4]) noexcept
  {
    const __m256i ones16 = _mm256_set1_epi16 (1);
    __m256i acc0 = _mm256_setzero_si256 ();
    __m256i acc1 = _mm256_setzero_si256 ();
    __m256i acc2 = _mm256_setzero_si256 ();
    __m256i acc3 = _mm256_setzero_si256 ();
    uint16_t i = 0;
    for (; i + 32 <= dim; i += 32)
      {
	__m256i vq = _mm256_loadu_si256 (reinterpret_cast<const __m256i *> (q_u7 + i));
	__m256i vb0 = _mm256_loadu_si256 (reinterpret_cast<const __m256i *> (b0 + i));
	__m256i vb1 = _mm256_loadu_si256 (reinterpret_cast<const __m256i *> (b1 + i));
	__m256i vb2 = _mm256_loadu_si256 (reinterpret_cast<const __m256i *> (b2 + i));
	__m256i vb3 = _mm256_loadu_si256 (reinterpret_cast<const __m256i *> (b3 + i));
	acc0 = _mm256_add_epi32 (acc0, _mm256_madd_epi16 (_mm256_maddubs_epi16 (vq, vb0), ones16));
	acc1 = _mm256_add_epi32 (acc1, _mm256_madd_epi16 (_mm256_maddubs_epi16 (vq, vb1), ones16));
	acc2 = _mm256_add_epi32 (acc2, _mm256_madd_epi16 (_mm256_maddubs_epi16 (vq, vb2), ones16));
	acc3 = _mm256_add_epi32 (acc3, _mm256_madd_epi16 (_mm256_maddubs_epi16 (vq, vb3), ones16));
      }
    int32_t s0 = hsum256_epi32 (acc0);
    int32_t s1 = hsum256_epi32 (acc1);
    int32_t s2 = hsum256_epi32 (acc2);
    int32_t s3 = hsum256_epi32 (acc3);
    for (; i < dim; ++i)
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

  /* Full 8-bit exact signed dot (16-wide) for symmetric INT8 bulk HNSW graph construction. */
  static int32_t avx2_dot_i8_i8 (const int8_t *a_i8, const int8_t *b_i8, uint16_t dim) noexcept
  {
    __m256i acc = _mm256_setzero_si256 ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m256i va = _mm256_cvtepi8_epi16 (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (a_i8 + i)));
	__m256i vb = _mm256_cvtepi8_epi16 (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b_i8 + i)));
	acc = _mm256_add_epi32 (acc, _mm256_madd_epi16 (va, vb));
      }
    int32_t sum = hsum256_epi32 (acc);
    for (; i < dim; ++i)
      {
	sum += static_cast<int32_t> (a_i8[i]) * static_cast<int32_t> (b_i8[i]);
      }
    return sum;
  }

  static void avx2_dot_i8_i8_4x (const int8_t *a_i8, const int8_t *b0, const int8_t *b1,
				 const int8_t *b2, const int8_t *b3, uint16_t dim, int32_t out[4]) noexcept
  {
    __m256i acc0 = _mm256_setzero_si256 ();
    __m256i acc1 = _mm256_setzero_si256 ();
    __m256i acc2 = _mm256_setzero_si256 ();
    __m256i acc3 = _mm256_setzero_si256 ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m256i va = _mm256_cvtepi8_epi16 (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (a_i8 + i)));
	__m256i vb0 = _mm256_cvtepi8_epi16 (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b0 + i)));
	__m256i vb1 = _mm256_cvtepi8_epi16 (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b1 + i)));
	__m256i vb2 = _mm256_cvtepi8_epi16 (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b2 + i)));
	__m256i vb3 = _mm256_cvtepi8_epi16 (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b3 + i)));
	acc0 = _mm256_add_epi32 (acc0, _mm256_madd_epi16 (va, vb0));
	acc1 = _mm256_add_epi32 (acc1, _mm256_madd_epi16 (va, vb1));
	acc2 = _mm256_add_epi32 (acc2, _mm256_madd_epi16 (va, vb2));
	acc3 = _mm256_add_epi32 (acc3, _mm256_madd_epi16 (va, vb3));
      }
    int32_t s0 = hsum256_epi32 (acc0);
    int32_t s1 = hsum256_epi32 (acc1);
    int32_t s2 = hsum256_epi32 (acc2);
    int32_t s3 = hsum256_epi32 (acc3);
    for (; i < dim; ++i)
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

  static void avx2_dot_fp32_4x (const float *q, const float *b0, const float *b1,
				const float *b2, const float *b3, uint16_t dim, float out[4]) noexcept
  {
    __m256 acc0 = _mm256_setzero_ps ();
    __m256 acc1 = _mm256_setzero_ps ();
    __m256 acc2 = _mm256_setzero_ps ();
    __m256 acc3 = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 vq = _mm256_loadu_ps (q + i);
	acc0 = _mm256_fmadd_ps (vq, _mm256_loadu_ps (b0 + i), acc0);
	acc1 = _mm256_fmadd_ps (vq, _mm256_loadu_ps (b1 + i), acc1);
	acc2 = _mm256_fmadd_ps (vq, _mm256_loadu_ps (b2 + i), acc2);
	acc3 = _mm256_fmadd_ps (vq, _mm256_loadu_ps (b3 + i), acc3);
      }
    float s0 = hsum256_ps (acc0);
    float s1 = hsum256_ps (acc1);
    float s2 = hsum256_ps (acc2);
    float s3 = hsum256_ps (acc3);
    for (; i < dim; ++i)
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

  static void avx2_l2_sq_fp32_4x (const float *q, const float *b0, const float *b1,
				  const float *b2, const float *b3, uint16_t dim, float out[4]) noexcept
  {
    __m256 acc0 = _mm256_setzero_ps ();
    __m256 acc1 = _mm256_setzero_ps ();
    __m256 acc2 = _mm256_setzero_ps ();
    __m256 acc3 = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 vq = _mm256_loadu_ps (q + i);
	__m256 d0 = _mm256_sub_ps (vq, _mm256_loadu_ps (b0 + i));
	__m256 d1 = _mm256_sub_ps (vq, _mm256_loadu_ps (b1 + i));
	__m256 d2 = _mm256_sub_ps (vq, _mm256_loadu_ps (b2 + i));
	__m256 d3 = _mm256_sub_ps (vq, _mm256_loadu_ps (b3 + i));
	acc0 = _mm256_fmadd_ps (d0, d0, acc0);
	acc1 = _mm256_fmadd_ps (d1, d1, acc1);
	acc2 = _mm256_fmadd_ps (d2, d2, acc2);
	acc3 = _mm256_fmadd_ps (d3, d3, acc3);
      }
    float s0 = hsum256_ps (acc0);
    float s1 = hsum256_ps (acc1);
    float s2 = hsum256_ps (acc2);
    float s3 = hsum256_ps (acc3);
    for (; i < dim; ++i)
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

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static void f16c_dot_fp16_fp32_4x (const float *q_fp32, const uint16_t *b0, const uint16_t *b1,
				     const uint16_t *b2, const uint16_t *b3, uint16_t dim, float out[4]) noexcept
  {
    __m256 acc0 = _mm256_setzero_ps ();
    __m256 acc1 = _mm256_setzero_ps ();
    __m256 acc2 = _mm256_setzero_ps ();
    __m256 acc3 = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 vq = _mm256_loadu_ps (q_fp32 + i);
	__m256 vb0 = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b0 + i)));
	__m256 vb1 = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b1 + i)));
	__m256 vb2 = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b2 + i)));
	__m256 vb3 = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b3 + i)));
	acc0 = _mm256_fmadd_ps (vq, vb0, acc0);
	acc1 = _mm256_fmadd_ps (vq, vb1, acc1);
	acc2 = _mm256_fmadd_ps (vq, vb2, acc2);
	acc3 = _mm256_fmadd_ps (vq, vb3, acc3);
      }
    float s0 = hsum256_ps (acc0);
    float s1 = hsum256_ps (acc1);
    float s2 = hsum256_ps (acc2);
    float s3 = hsum256_ps (acc3);
    for (; i < dim; ++i)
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

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static void f16c_l2_sq_fp16_fp32_4x (const float *q_fp32, const uint16_t *b0, const uint16_t *b1,
				       const uint16_t *b2, const uint16_t *b3, uint16_t dim, float out[4]) noexcept
  {
    __m256 acc0 = _mm256_setzero_ps ();
    __m256 acc1 = _mm256_setzero_ps ();
    __m256 acc2 = _mm256_setzero_ps ();
    __m256 acc3 = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 vq = _mm256_loadu_ps (q_fp32 + i);
	__m256 d0 = _mm256_sub_ps (vq, _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b0 + i))));
	__m256 d1 = _mm256_sub_ps (vq, _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b1 + i))));
	__m256 d2 = _mm256_sub_ps (vq, _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b2 + i))));
	__m256 d3 = _mm256_sub_ps (vq, _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b3 + i))));
	acc0 = _mm256_fmadd_ps (d0, d0, acc0);
	acc1 = _mm256_fmadd_ps (d1, d1, acc1);
	acc2 = _mm256_fmadd_ps (d2, d2, acc2);
	acc3 = _mm256_fmadd_ps (d3, d3, acc3);
      }
    float s0 = hsum256_ps (acc0);
    float s1 = hsum256_ps (acc1);
    float s2 = hsum256_ps (acc2);
    float s3 = hsum256_ps (acc3);
    for (; i < dim; ++i)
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

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static void f16c_dot_fp16_4x (const uint16_t *a_fp16, const uint16_t *b0, const uint16_t *b1,
				const uint16_t *b2, const uint16_t *b3, uint16_t dim, float out[4]) noexcept
  {
    __m256 acc0 = _mm256_setzero_ps ();
    __m256 acc1 = _mm256_setzero_ps ();
    __m256 acc2 = _mm256_setzero_ps ();
    __m256 acc3 = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (a_fp16 + i)));
	__m256 vb0 = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b0 + i)));
	__m256 vb1 = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b1 + i)));
	__m256 vb2 = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b2 + i)));
	__m256 vb3 = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b3 + i)));
	acc0 = _mm256_fmadd_ps (va, vb0, acc0);
	acc1 = _mm256_fmadd_ps (va, vb1, acc1);
	acc2 = _mm256_fmadd_ps (va, vb2, acc2);
	acc3 = _mm256_fmadd_ps (va, vb3, acc3);
      }
    float s0 = hsum256_ps (acc0);
    float s1 = hsum256_ps (acc1);
    float s2 = hsum256_ps (acc2);
    float s3 = hsum256_ps (acc3);
    for (; i < dim; ++i)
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

#if defined(__GNUC__) || defined(__clang__)
  __attribute__ ((target ("avx2,fma,f16c")))
#endif
  static void f16c_l2_sq_fp16_4x (const uint16_t *a_fp16, const uint16_t *b0, const uint16_t *b1,
				  const uint16_t *b2, const uint16_t *b3, uint16_t dim, float out[4]) noexcept
  {
    __m256 acc0 = _mm256_setzero_ps ();
    __m256 acc1 = _mm256_setzero_ps ();
    __m256 acc2 = _mm256_setzero_ps ();
    __m256 acc3 = _mm256_setzero_ps ();
    uint16_t i = 0;
    for (; i + 8 <= dim; i += 8)
      {
	__m256 va = _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (a_fp16 + i)));
	__m256 d0 = _mm256_sub_ps (va, _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b0 + i))));
	__m256 d1 = _mm256_sub_ps (va, _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b1 + i))));
	__m256 d2 = _mm256_sub_ps (va, _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b2 + i))));
	__m256 d3 = _mm256_sub_ps (va, _mm256_cvtph_ps (_mm_loadu_si128 (reinterpret_cast<const __m128i *> (b3 + i))));
	acc0 = _mm256_fmadd_ps (d0, d0, acc0);
	acc1 = _mm256_fmadd_ps (d1, d1, acc1);
	acc2 = _mm256_fmadd_ps (d2, d2, acc2);
	acc3 = _mm256_fmadd_ps (d3, d3, acc3);
      }
    float s0 = hsum256_ps (acc0);
    float s1 = hsum256_ps (acc1);
    float s2 = hsum256_ps (acc2);
    float s3 = hsum256_ps (acc3);
    for (; i < dim; ++i)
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

  const simd_ops &get_avx2_ops () noexcept
  {
    static const simd_ops ops = {
      avx2_l2_sq_fp32,
      avx2_cosine_dist_fp32,
      avx2_neg_ip_fp32,
      avx2_l1_fp32,
      avx2_l2_sq_int8,
      avx2_cosine_dist_int8,
      avx2_neg_ip_int8,
      avx2_l1_int8,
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
      avx2_dot_u7_i8,
      avx2_dot_u7_i8_4x,
      avx2_dot_i8_i8,
      avx2_dot_i8_i8_4x,
      avx2_dot_fp32_4x,
      avx2_l2_sq_fp32_4x,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      "AVX2_FMA",
      false
    };
    return ops;
  }

  const simd_ops &get_avx2_f16c_ops () noexcept
  {
    static const simd_ops ops = {
      avx2_l2_sq_fp32,
      avx2_cosine_dist_fp32,
      avx2_neg_ip_fp32,
      avx2_l1_fp32,
      avx2_l2_sq_int8,
      avx2_cosine_dist_int8,
      avx2_neg_ip_int8,
      avx2_l1_int8,
      f16c_fp32_to_fp16_batch,
      f16c_fp16_to_fp32_batch,
      f16c_l2_sq_fp16,
      f16c_cosine_dist_fp16,
      f16c_neg_ip_fp16,
      f16c_l1_fp16,
      f16c_l2_sq_fp16_fp32,
      f16c_cosine_dist_fp16_fp32,
      f16c_neg_ip_fp16_fp32,
      f16c_l1_fp16_fp32,
      avx2_dot_u7_i8,
      avx2_dot_u7_i8_4x,
      avx2_dot_i8_i8,
      avx2_dot_i8_i8_4x,
      avx2_dot_fp32_4x,
      avx2_l2_sq_fp32_4x,
      f16c_dot_fp16_fp32_4x,
      f16c_l2_sq_fp16_fp32_4x,
      f16c_dot_fp16_4x,
      f16c_l2_sq_fp16_4x,
      "AVX2_FMA_F16C",
      true
    };
    return ops;
  }

#endif /* __x86_64__ */

} /* namespace cubvector */
