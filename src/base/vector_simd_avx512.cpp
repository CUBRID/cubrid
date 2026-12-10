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
    double denom = std::sqrt (na * nb);
    if (denom <= 0.0)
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
    return -dot;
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
    double denom = std::sqrt (na * nb);
    if (denom <= 0.0)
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
    return -dot;
  }

  const simd_ops &get_avx512_ops () noexcept
  {
    static const simd_ops ops = {
      avx512_l2_sq_fp32,
      avx512_cosine_dist_fp32,
      avx512_neg_ip_fp32,
      avx512_l2_sq_int8,
      avx512_cosine_dist_int8,
      avx512_neg_ip_int8,
      "AVX512"
    };
    return ops;
  }

#endif /* __x86_64__ */

} /* namespace cubvector */
