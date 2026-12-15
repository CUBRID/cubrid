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
 * vector_pq.hpp - Phase 3 Product Quantization (PQ8) Codebook & Asymmetric Distance Computation (ADC)
 *
 * Compresses D-dimensional FP32 vectors into M_sub 8-bit centroid codes (16x-64x memory reduction):
 *   - 128D  -> 32 bytes/vec (16x compression vs 512B FP32)
 *   - 768D  -> 96 bytes/vec (32x compression vs 3072B FP32)
 *   - 1536D -> 96 bytes/vec (64x compression vs 6144B FP32)
 *
 * Query evaluation precomputes an L1-resident (M_sub x K_sub) float lookup table (ADC LUT),
 * reducing each HNSW distance evaluation to M_sub scalar additions before 2-stage FP32 re-ranking.
 */

#ifndef _VECTOR_PQ_HPP_
#define _VECTOR_PQ_HPP_

#include "vector_simd.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace cubvector
{

  class PqCodebook
  {
  public:
    static constexpr uint32_t PQ_MAGIC = 0x56505138u; /* "VPQ8" */
    static constexpr uint16_t PQ_MAX_K = 256;

    PqCodebook () = default;

    bool is_valid () const noexcept
    {
      return dim_ > 0 && m_sub_ > 0 && k_sub_ > 0 && !centroids_.empty ();
    }

    uint16_t dim () const noexcept { return dim_; }
    uint16_t m_sub () const noexcept { return m_sub_; }
    uint16_t k_sub () const noexcept { return k_sub_; }
    uint16_t sub_dim (uint16_t sub) const noexcept { return sub_lens_[sub]; }
    size_t code_byte_size () const noexcept { return static_cast<size_t> (m_sub_); }
    double compression_ratio () const noexcept
    {
      return (m_sub_ > 0) ? (static_cast<double> (dim_) * 4.0 / static_cast<double> (m_sub_)) : 1.0;
    }

    static uint16_t choose_subspaces (uint16_t dim) noexcept;

    /* Train PQ8 codebook via parallel per-subspace K-Means++ + Lloyd iterations. */
    bool train (const std::vector<const float *> &samples, uint16_t dim,
		distance_metric metric, int num_threads = 4) noexcept;

    /* Encode one FP32 vector into m_sub_ uint8_t codes. */
    void encode (const float *fp32, uint8_t *out_codes) const noexcept;

    /* Decode m_sub_ uint8_t codes into approximate FP32 vector (dim_ floats). */
    void decode (const uint8_t *codes, float *out_fp32) const noexcept;

    /* Build query ADC lookup table of size (m_sub_ * k_sub_) floats. */
    void build_adc_lut (distance_metric metric, const float *query_fp32,
			std::vector<float> &out_lut) const;

    /* Ultra-fast Asymmetric Distance Computation using precomputed ADC LUT. */
    float adc_distance (distance_metric metric, const float *lut,
			const uint8_t *codes) const noexcept;

    /* Symmetric distance between two PQ-encoded vectors (used during HNSW graph construction). */
    float symmetric_distance (distance_metric metric, const uint8_t *codes_a,
			      const uint8_t *codes_b) const noexcept;

    /* Compact binary serialization (centroids stored in FP16 for 2x smaller meta blob). */
    void serialize (std::vector<uint8_t> &out) const;
    bool deserialize (const uint8_t *data, size_t len) noexcept;

  private:
    void init_subspace_layout (uint16_t dim, uint16_t m_sub);
    const float *centroid_ptr (uint16_t sub, uint16_t c) const noexcept
    {
      return centroids_.data () + (static_cast<size_t> (sub_offsets_[sub]) * k_sub_)
	     + static_cast<size_t> (c) * sub_lens_[sub];
    }
    float *centroid_ptr_mut (uint16_t sub, uint16_t c) noexcept
    {
      return centroids_.data () + (static_cast<size_t> (sub_offsets_[sub]) * k_sub_)
	     + static_cast<size_t> (c) * sub_lens_[sub];
    }

    uint16_t dim_ = 0;
    uint16_t m_sub_ = 0;
    uint16_t k_sub_ = 0;
    bool normalize_for_cosine_ = false;
    std::vector<uint16_t> sub_offsets_; /* [m_sub_] start dim offset in [0..dim_) */
    std::vector<uint16_t> sub_lens_;    /* [m_sub_] length of each subspace */
    std::vector<float> centroids_;      /* total size = dim_ * k_sub_ floats */
  };

} /* namespace cubvector */

#endif /* _VECTOR_PQ_HPP_ */
