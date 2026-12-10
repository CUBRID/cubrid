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
 * vector_type.hpp - Core VECTOR binary format, validation, text parse/format
 */

#ifndef _VECTOR_TYPE_HPP_
#define _VECTOR_TYPE_HPP_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace cubvector
{

  constexpr uint16_t VECTOR_MIN_DIM = 1;
  constexpr uint16_t VECTOR_MAX_DIM = 16384;

  enum class elem_type : uint8_t
  {
    FP32 = 0,
    FP16 = 1,
    INT8 = 2,
    PQ8 = 3,
    BQ1 = 4,
    SPARSE_FP32 = 5
  };

  enum vector_flags : uint8_t
  {
    VEC_FLAG_NONE = 0x00,
    VEC_FLAG_NORMALIZED = 0x01
  };

#pragma pack(push, 1)
  struct vector_header
  {
    uint8_t flags;
    uint8_t etype;
    uint16_t dim; /* little-endian dimension (1..16384) */
  };
#pragma pack(pop)

  static_assert (sizeof (vector_header) == 4, "vector_header must be 4 bytes");

  constexpr size_t vector_fp32_byte_size (uint16_t dim) noexcept
  {
    return sizeof (vector_header) + static_cast<size_t> (dim) * sizeof (float);
  }

  constexpr size_t vector_fp16_byte_size (uint16_t dim) noexcept
  {
    return sizeof (vector_header) + static_cast<size_t> (dim) * sizeof (uint16_t);
  }

  constexpr size_t vector_int8_byte_size (uint16_t dim) noexcept
  {
    return sizeof (vector_header) + 2 * sizeof (float) + static_cast<size_t> (dim);
  }

  constexpr size_t bq1_word_count (uint16_t dim) noexcept
  {
    return (static_cast<size_t> (dim) + 63u) / 64u;
  }

  constexpr size_t bq1_payload_byte_size (uint16_t dim) noexcept
  {
    return bq1_word_count (dim) * sizeof (uint64_t) + sizeof (float);
  }

  constexpr size_t vector_bq1_byte_size (uint16_t dim) noexcept
  {
    return sizeof (vector_header) + bq1_payload_byte_size (dim);
  }

  /* Validate a dimension value against [VECTOR_MIN_DIM, VECTOR_MAX_DIM]. */
  bool is_valid_dimension (int64_t dim) noexcept;

  /* Validate that every element is finite (no NaN/Inf). Also detects unit-norm vectors. */
  bool validate_fp32_elements (const float *data, uint16_t dim, bool *out_is_normalized = nullptr) noexcept;

  /* Encode an FP32 array into canonical on-disk binary format (little-endian header + IEEE-754 float32).
   * Returns NO_ERROR or negative ER_VECTOR_* error code (never throws). */
  int encode_fp32 (const float *data, uint16_t dim, std::vector<uint8_t> &out_buf) noexcept;

  /* Decode canonical on-disk binary format to header + non-owning float pointer (aligned copy if needed).
   * Returns NO_ERROR or ER_VECTOR_INVALID_VALUE. */
  int decode_header (const uint8_t *buf, size_t byte_len, vector_header &out_hdr) noexcept;
  int decode_fp32 (const uint8_t *buf, size_t byte_len, std::vector<float> &out_vals) noexcept;

  /* Parse text literal "[f1, f2, ...]" into FP32 values.
   * Rejects empty "[]", NaN, Inf, trailing garbage, or dim > VECTOR_MAX_DIM.
   * If expected_dim > 0, enforces exact dimension match (ER_VECTOR_DIMENSION_MISMATCH). */
  int parse_vector_text (const char *text, size_t len, uint16_t expected_dim,
			 std::vector<float> &out_vals) noexcept;

  /* Format FP32 array into "[f1,f2,...]" canonical text (normalizes -0.0 to 0). */
  int format_vector_text (const float *data, uint16_t dim, std::string &out_text) noexcept;

  /* Exact semantic equality: same dim and every element equal (-0.0 == +0.0). */
  bool vectors_equal_fp32 (const float *a, uint16_t dim_a, const float *b, uint16_t dim_b) noexcept;

  /* Network wire format (big-endian dim + big-endian float32) for CAS PROTOCOL_V14. */
  int encode_wire_fp32 (const uint8_t *disk_buf, size_t disk_len, std::vector<uint8_t> &out_wire) noexcept;
  int decode_wire_fp32 (const uint8_t *wire_buf, size_t wire_len, std::vector<uint8_t> &out_disk) noexcept;

} /* namespace cubvector */

#endif /* _VECTOR_TYPE_HPP_ */
