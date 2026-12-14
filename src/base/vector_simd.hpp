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
 * vector_simd.hpp - Runtime-dispatched SIMD distance kernels & INT8 quantizer
 */

#ifndef _VECTOR_SIMD_HPP_
#define _VECTOR_SIMD_HPP_

#include <cstdint>

namespace cubvector
{

  enum class distance_metric : uint8_t
  {
    L2 = 0,
    COSINE = 1,
    NEG_INNER_PRODUCT = 2,
    L1 = 3,
    HAMMING = 4,
    JACCARD = 5
  };

  struct simd_ops
  {
    float (*l2_sq_fp32) (const float *a, const float *b, uint16_t dim) noexcept;
    float (*cosine_dist_fp32) (const float *a, const float *b, uint16_t dim) noexcept;
    float (*neg_ip_fp32) (const float *a, const float *b, uint16_t dim) noexcept;
    float (*l1_fp32) (const float *a, const float *b, uint16_t dim) noexcept;
    float (*l2_sq_int8) (const int8_t *a, float min_a, float scale_a,
			 const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept;
    float (*cosine_dist_int8) (const int8_t *a, float min_a, float scale_a,
			       const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept;
    float (*neg_ip_int8) (const int8_t *a, float min_a, float scale_a,
			  const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept;
    float (*l1_int8) (const int8_t *a, float min_a, float scale_a,
		      const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept;
    void (*fp32_to_fp16_batch) (const float *src, uint16_t dim, uint16_t *dst) noexcept;
    void (*fp16_to_fp32_batch) (const uint16_t *src, uint16_t dim, float *dst) noexcept;
    float (*l2_sq_fp16) (const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept;
    float (*cosine_dist_fp16) (const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept;
    float (*neg_ip_fp16) (const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept;
    float (*l1_fp16) (const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept;
    float (*l2_sq_fp16_fp32) (const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept;
    float (*cosine_dist_fp16_fp32) (const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept;
    float (*neg_ip_fp16_fp32) (const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept;
    float (*l1_fp16_fp32) (const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept;
    /* OPT-1 / OPT-2: Fast integer & 4-way batched dot / L2 kernels for HNSW search & bulk build */
    int32_t (*dot_u7_i8) (const uint8_t *q_u7, const int8_t *b_i8, uint16_t dim) noexcept;
    void (*dot_u7_i8_4x) (const uint8_t *q_u7, const int8_t *b0, const int8_t *b1,
			  const int8_t *b2, const int8_t *b3, uint16_t dim, int32_t out[4]) noexcept;
    int32_t (*dot_i8_i8) (const int8_t *a_i8, const int8_t *b_i8, uint16_t dim) noexcept;
    void (*dot_i8_i8_4x) (const int8_t *a_i8, const int8_t *b0, const int8_t *b1,
			  const int8_t *b2, const int8_t *b3, uint16_t dim, int32_t out[4]) noexcept;
    void (*dot_fp32_4x) (const float *q, const float *b0, const float *b1,
			 const float *b2, const float *b3, uint16_t dim, float out[4]) noexcept;
    void (*l2_sq_fp32_4x) (const float *q, const float *b0, const float *b1,
			   const float *b2, const float *b3, uint16_t dim, float out[4]) noexcept;
    void (*dot_fp16_fp32_4x) (const float *q_fp32, const uint16_t *b0, const uint16_t *b1,
			      const uint16_t *b2, const uint16_t *b3, uint16_t dim, float out[4]) noexcept;
    void (*l2_sq_fp16_fp32_4x) (const float *q_fp32, const uint16_t *b0, const uint16_t *b1,
				const uint16_t *b2, const uint16_t *b3, uint16_t dim, float out[4]) noexcept;
    void (*dot_fp16_4x) (const uint16_t *a_fp16, const uint16_t *b0, const uint16_t *b1,
			 const uint16_t *b2, const uint16_t *b3, uint16_t dim, float out[4]) noexcept;
    void (*l2_sq_fp16_4x) (const uint16_t *a_fp16, const uint16_t *b0, const uint16_t *b1,
			   const uint16_t *b2, const uint16_t *b3, uint16_t dim, float out[4]) noexcept;
    const char *isa_name;
    bool has_f16c;
  };

  /* Runtime-dispatched best ISA for current CPU. */
  const simd_ops &get_simd_ops () noexcept;

  /* Explicit scalar reference implementation (for testing / fallback). */
  const simd_ops &get_scalar_ops () noexcept;

  bool has_f16c_runtime () noexcept;

#if defined(__x86_64__) || defined(_M_X64)
  const simd_ops &get_avx2_ops () noexcept;
  const simd_ops &get_avx2_f16c_ops () noexcept;
  const simd_ops &get_avx512_ops () noexcept;
#endif

  /* High-level distance helpers (L2 returns sqrt(l2_sq), Cosine zero-norm returns 1.0). */
  double compute_distance_fp32 (distance_metric metric, const float *a, const float *b, uint16_t dim) noexcept;
  double compute_norm_fp32 (const float *a, uint16_t dim) noexcept;
  double compute_hamming_fp32 (const float *a, const float *b, uint16_t dim) noexcept;
  double compute_jaccard_fp32 (const float *a, const float *b, uint16_t dim) noexcept;
  float compute_distance_int8 (distance_metric metric,
			       const int8_t *a, float min_a, float scale_a,
			       const int8_t *b, float min_b, float scale_b, uint16_t dim) noexcept;

  /* Scalar quantization: maps FP32 vector into signed INT8 [-127, 127] with (min, scale). */
  void quantize_fp32_to_int8 (const float *src, uint16_t dim,
			      int8_t *dst, float &out_min, float &out_scale) noexcept;
  /* 7-bit unsigned query quantization [0, 127] for overflow-free AVX2 VPMADDUBSW against signed INT8 nodes. */
  void quantize_fp32_to_u7 (const float *src, uint16_t dim,
			    uint8_t *dst, float &out_min, float &out_scale,
			    int32_t &out_sum_u, double &out_norm_sq) noexcept;
  void dequantize_int8_to_fp32 (const int8_t *src, uint16_t dim,
				float q_min, float q_scale, float *dst) noexcept;

  /* IEEE-754 binary16 (FP16) half-precision conversion & F16C/AVX2/AVX-512-accelerated distance helpers. */
  uint16_t fp32_to_fp16 (float f) noexcept;
  float fp16_to_fp32 (uint16_t h) noexcept;
  void quantize_fp32_to_fp16 (const float *src, uint16_t dim, uint16_t *dst) noexcept;
  void dequantize_fp16_to_fp32 (const uint16_t *src, uint16_t dim, float *dst) noexcept;
  float compute_distance_fp16 (distance_metric metric,
			       const uint16_t *a, const uint16_t *b, uint16_t dim) noexcept;
  float compute_distance_fp16_fp32 (distance_metric metric,
				    const uint16_t *a_fp16, const float *b_fp32, uint16_t dim) noexcept;

  /* 1-bit Binary Quantization (BQ1): payload = uint64_t[(dim+63)/64] + float norm_l2 (32x compression). */
  void quantize_fp32_to_bq1 (const float *src, uint16_t dim, uint8_t *dst_payload) noexcept;
  float compute_distance_bq1 (distance_metric metric,
			      const uint8_t *a_payload, const uint8_t *b_payload, uint16_t dim) noexcept;
  /* Asymmetric BQ1 x FP32 query LUT: 256 entries per 8-dim byte (L1-resident, preserves full query precision). */
  void build_bq1_query_lut (const float *query_fp32, uint16_t dim, float *out_lut, float &out_query_norm) noexcept;
  float compute_distance_bq1_lut (distance_metric metric,
				  const uint8_t *node_payload, const float *query_lut,
				  float query_norm, uint16_t dim) noexcept;

} /* namespace cubvector */

#endif /* _VECTOR_SIMD_HPP_ */
