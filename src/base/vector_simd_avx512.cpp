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
 * vector_simd_avx512.cpp - AVX-512F+VL vector distance kernels (compiled with -mavx512f -mavx512vl)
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

  static float avx512_l2_sq_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    __m512 acc = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = _mm512_loadu_ps (a + i);
	__m512 vb = _mm512_loadu_ps (b + i);
	__m512 diff = _mm512_sub_ps (va, vb);
	acc = _mm512_fmadd_ps (diff, diff, acc);
      }
    float sum = _mm512_reduce_add_ps (acc);
    for (; i < dim; ++i)
      {
	float d = a[i] - b[i];
	sum += d * d;
      }
    return sum;
  }

  static float avx512_cosine_dist_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    __m512 vdot = _mm512_setzero_ps ();
    __m512 vna = _mm512_setzero_ps ();
    __m512 vnb = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = _mm512_loadu_ps (a + i);
	__m512 vb = _mm512_loadu_ps (b + i);
	vdot = _mm512_fmadd_ps (va, vb, vdot);
	vna = _mm512_fmadd_ps (va, va, vna);
	vnb = _mm512_fmadd_ps (vb, vb, vnb);
      }
    double dot = static_cast<double> (_mm512_reduce_add_ps (vdot));
    double na = static_cast<double> (_mm512_reduce_add_ps (vna));
    double nb = static_cast<double> (_mm512_reduce_add_ps (vnb));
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

  static float avx512_neg_ip_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    __m512 acc = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = _mm512_loadu_ps (a + i);
	__m512 vb = _mm512_loadu_ps (b + i);
	acc = _mm512_fmadd_ps (va, vb, acc);
      }
    float dot = _mm512_reduce_add_ps (acc);
    for (; i < dim; ++i)
      {
	dot += a[i] * b[i];
      }
    return (dot == 0.0f) ? 0.0f : -dot;
  }

  static inline __m512 load_int8_as_fp32_512 (const int8_t *p, __m512 vmin, __m512 vscale, __m512 v127) noexcept
  {
    __m128i raw8 = _mm_loadu_si128 (reinterpret_cast<const __m128i *> (p));
    __m512i i32 = _mm512_cvtepi8_epi32 (raw8);
    __m512 f32 = _mm512_add_ps (_mm512_cvtepi32_ps (i32), v127);
    return _mm512_fmadd_ps (f32, vscale, vmin);
  }

  static float avx512_l2_sq_int8 (const int8_t *a, float min_a, float scale_a,
				  const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    __m512 vmin_a = _mm512_set1_ps (min_a);
    __m512 vscale_a = _mm512_set1_ps (scale_a);
    __m512 vmin_b = _mm512_set1_ps (min_b);
    __m512 vscale_b = _mm512_set1_ps (scale_b);
    __m512 v127 = _mm512_set1_ps (127.0f);
    __m512 acc = _mm512_setzero_ps ();

    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = load_int8_as_fp32_512 (a + i, vmin_a, vscale_a, v127);
	__m512 vb = load_int8_as_fp32_512 (b + i, vmin_b, vscale_b, v127);
	__m512 diff = _mm512_sub_ps (va, vb);
	acc = _mm512_fmadd_ps (diff, diff, acc);
      }
    float sum = _mm512_reduce_add_ps (acc);
    for (; i < dim; ++i)
      {
	float va = min_a + static_cast<float> (static_cast<int> (a[i]) + 127) * scale_a;
	float vb = min_b + static_cast<float> (static_cast<int> (b[i]) + 127) * scale_b;
	float d = va - vb;
	sum += d * d;
      }
    return sum;
  }

  static float avx512_cosine_dist_int8 (const int8_t *a, float min_a, float scale_a,
					const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    __m512 vmin_a = _mm512_set1_ps (min_a);
    __m512 vscale_a = _mm512_set1_ps (scale_a);
    __m512 vmin_b = _mm512_set1_ps (min_b);
    __m512 vscale_b = _mm512_set1_ps (scale_b);
    __m512 v127 = _mm512_set1_ps (127.0f);
    __m512 vdot = _mm512_setzero_ps ();
    __m512 vna = _mm512_setzero_ps ();
    __m512 vnb = _mm512_setzero_ps ();

    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = load_int8_as_fp32_512 (a + i, vmin_a, vscale_a, v127);
	__m512 vb = load_int8_as_fp32_512 (b + i, vmin_b, vscale_b, v127);
	vdot = _mm512_fmadd_ps (va, vb, vdot);
	vna = _mm512_fmadd_ps (va, va, vna);
	vnb = _mm512_fmadd_ps (vb, vb, vnb);
      }
    double dot = static_cast<double> (_mm512_reduce_add_ps (vdot));
    double na = static_cast<double> (_mm512_reduce_add_ps (vna));
    double nb = static_cast<double> (_mm512_reduce_add_ps (vnb));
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

  static float avx512_neg_ip_int8 (const int8_t *a, float min_a, float scale_a,
				   const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    __m512 vmin_a = _mm512_set1_ps (min_a);
    __m512 vscale_a = _mm512_set1_ps (scale_a);
    __m512 vmin_b = _mm512_set1_ps (min_b);
    __m512 vscale_b = _mm512_set1_ps (scale_b);
    __m512 v127 = _mm512_set1_ps (127.0f);
    __m512 acc = _mm512_setzero_ps ();

    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = load_int8_as_fp32_512 (a + i, vmin_a, vscale_a, v127);
	__m512 vb = load_int8_as_fp32_512 (b + i, vmin_b, vscale_b, v127);
	acc = _mm512_fmadd_ps (va, vb, acc);
      }
    float dot = _mm512_reduce_add_ps (acc);
    for (; i < dim; ++i)
      {
	float va = min_a + static_cast<float> (static_cast<int> (a[i]) + 127) * scale_a;
	float vb = min_b + static_cast<float> (static_cast<int> (b[i]) + 127) * scale_b;
	dot += va * vb;
      }
    return (dot == 0.0f) ? 0.0f : -dot;
  }

  static float avx512_l1_fp32 (const float *a, const float *b, uint16_t dim) noexcept
  {
    __m512 acc = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 diff = _mm512_sub_ps (_mm512_loadu_ps (a + i), _mm512_loadu_ps (b + i));
	acc = _mm512_add_ps (acc, _mm512_abs_ps (diff));
      }
    float sum = _mm512_reduce_add_ps (acc);
    for (; i < dim; ++i)
      {
	sum += std::fabs (a[i] - b[i]);
      }
    return sum;
  }

  static float avx512_l1_int8 (const int8_t *a, float min_a, float scale_a,
			       const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept
  {
    __m512 vmin_a = _mm512_set1_ps (min_a);
    __m512 vscale_a = _mm512_set1_ps (scale_a);
    __m512 vmin_b = _mm512_set1_ps (min_b);
    __m512 vscale_b = _mm512_set1_ps (scale_b);
    __m512 v127 = _mm512_set1_ps (127.0f);
    __m512 acc = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = load_int8_as_fp32_512 (a + i, vmin_a, vscale_a, v127);
	__m512 vb = load_int8_as_fp32_512 (b + i, vmin_b, vscale_b, v127);
	acc = _mm512_add_ps (acc, _mm512_abs_ps (_mm512_sub_ps (va, vb)));
      }
    float sum = _mm512_reduce_add_ps (acc);
    for (; i < dim; ++i)
      {
	float va = min_a + static_cast<float> (static_cast<int> (a[i]) + 127) * scale_a;
	float vb = min_b + static_cast<float> (static_cast<int> (b[i]) + 127) * scale_b;
	sum += std::fabs (va - vb);
      }
    return sum;
  }

  static void avx512_fp32_to_fp16_batch (const float *src, uint16_t dim, uint16_t *dst) noexcept
  {
    const __m512 vmax = _mm512_set1_ps (65504.0f);
    const __m512 vmin = _mm512_set1_ps (-65504.0f);
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 v = _mm512_max_ps (_mm512_min_ps (_mm512_loadu_ps (src + i), vmax), vmin);
	__m256i h = _mm512_cvtps_ph (v, _MM_FROUND_TO_NEAREST_INT);
	_mm256_storeu_si256 (reinterpret_cast<__m256i *> (dst + i), h);
      }
    for (; i < dim; ++i)
      {
	dst[i] = fp32_to_fp16 (src[i]);
      }
  }

  static void avx512_fp16_to_fp32_batch (const uint16_t *src, uint16_t dim, float *dst) noexcept
  {
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 v = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (src + i)));
	_mm512_storeu_ps (dst + i, v);
      }
    for (; i < dim; ++i)
      {
	dst[i] = fp16_to_fp32 (src[i]);
      }
  }

  static float avx512_l2_sq_fp16 (const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept
  {
    __m512 acc = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (a + i)));
	__m512 vb = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (b + i)));
	__m512 diff = _mm512_sub_ps (va, vb);
	acc = _mm512_fmadd_ps (diff, diff, acc);
      }
    float sum = _mm512_reduce_add_ps (acc);
    for (; i < dim; ++i)
      {
	float d = fp16_to_fp32 (a[i]) - fp16_to_fp32 (b[i]);
	sum += d * d;
      }
    return sum;
  }

  static float avx512_cosine_dist_fp16 (const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept
  {
    __m512 vdot = _mm512_setzero_ps ();
    __m512 vna = _mm512_setzero_ps ();
    __m512 vnb = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (a + i)));
	__m512 vb = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (b + i)));
	vdot = _mm512_fmadd_ps (va, vb, vdot);
	vna = _mm512_fmadd_ps (va, va, vna);
	vnb = _mm512_fmadd_ps (vb, vb, vnb);
      }
    double dot = static_cast<double> (_mm512_reduce_add_ps (vdot));
    double na = static_cast<double> (_mm512_reduce_add_ps (vna));
    double nb = static_cast<double> (_mm512_reduce_add_ps (vnb));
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

  static float avx512_neg_ip_fp16 (const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept
  {
    __m512 acc = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (a + i)));
	__m512 vb = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (b + i)));
	acc = _mm512_fmadd_ps (va, vb, acc);
      }
    float dot = _mm512_reduce_add_ps (acc);
    for (; i < dim; ++i)
      {
	dot += fp16_to_fp32 (a[i]) * fp16_to_fp32 (b[i]);
      }
    return (dot == 0.0f) ? 0.0f : -dot;
  }

  static float avx512_l1_fp16 (const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept
  {
    __m512 acc = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (a + i)));
	__m512 vb = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (b + i)));
	acc = _mm512_add_ps (acc, _mm512_abs_ps (_mm512_sub_ps (va, vb)));
      }
    float sum = _mm512_reduce_add_ps (acc);
    for (; i < dim; ++i)
      {
	sum += std::fabs (fp16_to_fp32 (a[i]) - fp16_to_fp32 (b[i]));
      }
    return sum;
  }

  static float avx512_l2_sq_fp16_fp32 (const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept
  {
    __m512 acc = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (a_fp16 + i)));
	__m512 vb = _mm512_loadu_ps (b_fp32 + i);
	__m512 diff = _mm512_sub_ps (va, vb);
	acc = _mm512_fmadd_ps (diff, diff, acc);
      }
    float sum = _mm512_reduce_add_ps (acc);
    for (; i < dim; ++i)
      {
	float d = fp16_to_fp32 (a_fp16[i]) - b_fp32[i];
	sum += d * d;
      }
    return sum;
  }

  static float avx512_cosine_dist_fp16_fp32 (const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept
  {
    __m512 vdot = _mm512_setzero_ps ();
    __m512 vna = _mm512_setzero_ps ();
    __m512 vnb = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (a_fp16 + i)));
	__m512 vb = _mm512_loadu_ps (b_fp32 + i);
	vdot = _mm512_fmadd_ps (va, vb, vdot);
	vna = _mm512_fmadd_ps (va, va, vna);
	vnb = _mm512_fmadd_ps (vb, vb, vnb);
      }
    double dot = static_cast<double> (_mm512_reduce_add_ps (vdot));
    double na = static_cast<double> (_mm512_reduce_add_ps (vna));
    double nb = static_cast<double> (_mm512_reduce_add_ps (vnb));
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

  static float avx512_neg_ip_fp16_fp32 (const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept
  {
    __m512 acc = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (a_fp16 + i)));
	__m512 vb = _mm512_loadu_ps (b_fp32 + i);
	acc = _mm512_fmadd_ps (va, vb, acc);
      }
    float dot = _mm512_reduce_add_ps (acc);
    for (; i < dim; ++i)
      {
	dot += fp16_to_fp32 (a_fp16[i]) * b_fp32[i];
      }
    return (dot == 0.0f) ? 0.0f : -dot;
  }

  static float avx512_l1_fp16_fp32 (const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept
  {
    __m512 acc = _mm512_setzero_ps ();
    uint16_t i = 0;
    for (; i + 16 <= dim; i += 16)
      {
	__m512 va = _mm512_cvtph_ps (_mm256_loadu_si256 (reinterpret_cast<const __m256i *> (a_fp16 + i)));
	__m512 vb = _mm512_loadu_ps (b_fp32 + i);
	acc = _mm512_add_ps (acc, _mm512_abs_ps (_mm512_sub_ps (va, vb)));
      }
    float sum = _mm512_reduce_add_ps (acc);
    for (; i < dim; ++i)
      {
	sum += std::fabs (fp16_to_fp32 (a_fp16[i]) - b_fp32[i]);
      }
    return sum;
  }

  const simd_ops &get_avx512_ops () noexcept
  {
    static const simd_ops ops = {
      avx512_l2_sq_fp32,
      avx512_cosine_dist_fp32,
      avx512_neg_ip_fp32,
      avx512_l1_fp32,
      avx512_l2_sq_int8,
      avx512_cosine_dist_int8,
      avx512_neg_ip_int8,
      avx512_l1_int8,
      avx512_fp32_to_fp16_batch,
      avx512_fp16_to_fp32_batch,
      avx512_l2_sq_fp16,
      avx512_cosine_dist_fp16,
      avx512_neg_ip_fp16,
      avx512_l1_fp16,
      avx512_l2_sq_fp16_fp32,
      avx512_cosine_dist_fp16_fp32,
      avx512_neg_ip_fp16_fp32,
      avx512_l1_fp16_fp32,
      "AVX512",
      true
    };
    return ops;
  }

#endif /* __x86_64__ */

} /* namespace cubvector */
