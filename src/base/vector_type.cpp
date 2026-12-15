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
 * vector_type.cpp - Core VECTOR binary format, validation, text parse/format
 */

#include "vector_type.hpp"
#include "vector_simd.hpp"

#include "error_code.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubvector
{

  static inline uint16_t read_u16_le (const uint8_t *p) noexcept
  {
    return static_cast<uint16_t> (static_cast<uint16_t> (p[0]) | (static_cast<uint16_t> (p[1]) << 8));
  }

  static inline void write_u16_le (uint8_t *p, uint16_t v) noexcept
  {
    p[0] = static_cast<uint8_t> (v & 0xFFu);
    p[1] = static_cast<uint8_t> ((v >> 8) & 0xFFu);
  }

  static inline uint16_t read_u16_be (const uint8_t *p) noexcept
  {
    return static_cast<uint16_t> ((static_cast<uint16_t> (p[0]) << 8) | static_cast<uint16_t> (p[1]));
  }

  static inline void write_u16_be (uint8_t *p, uint16_t v) noexcept
  {
    p[0] = static_cast<uint8_t> ((v >> 8) & 0xFFu);
    p[1] = static_cast<uint8_t> (v & 0xFFu);
  }

  static inline uint32_t read_u32_be (const uint8_t *p) noexcept
  {
    return (static_cast<uint32_t> (p[0]) << 24) | (static_cast<uint32_t> (p[1]) << 16)
	   | (static_cast<uint32_t> (p[2]) << 8) | static_cast<uint32_t> (p[3]);
  }

  static inline void write_u32_be (uint8_t *p, uint32_t v) noexcept
  {
    p[0] = static_cast<uint8_t> ((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t> ((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t> ((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t> (v & 0xFFu);
  }

  bool is_valid_dimension (int64_t dim) noexcept
  {
    return dim >= static_cast<int64_t> (VECTOR_MIN_DIM) && dim <= static_cast<int64_t> (VECTOR_MAX_DIM);
  }

  bool validate_fp32_elements (const float *data, uint16_t dim, bool *out_is_normalized) noexcept
  {
    if (data == nullptr || !is_valid_dimension (dim))
      {
	return false;
      }

    double norm_sq = 0.0;
    for (uint16_t i = 0; i < dim; ++i)
      {
	if (!std::isfinite (data[i]))
	  {
	    return false;
	  }
	norm_sq += static_cast<double> (data[i]) * static_cast<double> (data[i]);
      }

    if (out_is_normalized != nullptr)
      {
	*out_is_normalized = (std::fabs (norm_sq - 1.0) <= 1e-4);
      }

    return true;
  }

  int encode_fp32 (const float *data, uint16_t dim, std::vector<uint8_t> &out_buf) noexcept
  {
    if (!is_valid_dimension (dim))
      {
	return ER_VECTOR_INVALID_DIMENSION;
      }

    bool is_norm = false;
    if (!validate_fp32_elements (data, dim, &is_norm))
      {
	return ER_VECTOR_INVALID_VALUE;
      }

    try
      {
	const size_t total = vector_fp32_byte_size (dim);
	out_buf.resize (total);

	out_buf[0] = is_norm ? VEC_FLAG_NORMALIZED : VEC_FLAG_NONE;
	out_buf[1] = static_cast<uint8_t> (elem_type::FP32);
	write_u16_le (out_buf.data () + 2, dim);

	for (uint16_t i = 0; i < dim; ++i)
	  {
	    /* Normalize -0.0f to +0.0f for canonical equality */
	    float val = (data[i] == 0.0f) ? 0.0f : data[i];
	    std::memcpy (out_buf.data () + sizeof (vector_header) + static_cast<size_t> (i) * sizeof (float),
			 &val, sizeof (float));
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	out_buf.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int encode_fp16 (const float *data, uint16_t dim, std::vector<uint8_t> &out_buf) noexcept
  {
    if (!is_valid_dimension (dim))
      {
	return ER_VECTOR_INVALID_DIMENSION;
      }
    bool is_norm = false;
    if (!validate_fp32_elements (data, dim, &is_norm))
      {
	return ER_VECTOR_INVALID_VALUE;
      }
    try
      {
	const size_t total = vector_fp16_byte_size (dim);
	out_buf.resize (total);
	out_buf[0] = is_norm ? VEC_FLAG_NORMALIZED : VEC_FLAG_NONE;
	out_buf[1] = static_cast<uint8_t> (elem_type::FP16);
	write_u16_le (out_buf.data () + 2, dim);

	std::vector<uint16_t> fp16_vals (dim);
	quantize_fp32_to_fp16 (data, dim, fp16_vals.data ());
	std::memcpy (out_buf.data () + sizeof (vector_header), fp16_vals.data (),
		     static_cast<size_t> (dim) * sizeof (uint16_t));
	return NO_ERROR;
      }
    catch (...)
      {
	out_buf.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int encode_int8 (const float *data, uint16_t dim, std::vector<uint8_t> &out_buf) noexcept
  {
    if (!is_valid_dimension (dim))
      {
	return ER_VECTOR_INVALID_DIMENSION;
      }
    bool is_norm = false;
    if (!validate_fp32_elements (data, dim, &is_norm))
      {
	return ER_VECTOR_INVALID_VALUE;
      }
    try
      {
	const size_t total = vector_int8_byte_size (dim);
	out_buf.resize (total);
	out_buf[0] = is_norm ? VEC_FLAG_NORMALIZED : VEC_FLAG_NONE;
	out_buf[1] = static_cast<uint8_t> (elem_type::INT8);
	write_u16_le (out_buf.data () + 2, dim);

	float q_min = 0.0f;
	float q_scale = 0.0f;
	int8_t *dst_i8 = reinterpret_cast<int8_t *> (out_buf.data () + sizeof (vector_header) + 2 * sizeof (float));
	quantize_fp32_to_int8 (data, dim, dst_i8, q_min, q_scale);
	std::memcpy (out_buf.data () + sizeof (vector_header), &q_min, sizeof (float));
	std::memcpy (out_buf.data () + sizeof (vector_header) + sizeof (float), &q_scale, sizeof (float));
	return NO_ERROR;
      }
    catch (...)
      {
	out_buf.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int encode_bq1 (const float *data, uint16_t dim, std::vector<uint8_t> &out_buf) noexcept
  {
    if (!is_valid_dimension (dim))
      {
	return ER_VECTOR_INVALID_DIMENSION;
      }
    bool is_norm = false;
    if (!validate_fp32_elements (data, dim, &is_norm))
      {
	return ER_VECTOR_INVALID_VALUE;
      }
    try
      {
	const size_t total = vector_bq1_byte_size (dim);
	out_buf.resize (total);
	out_buf[0] = is_norm ? VEC_FLAG_NORMALIZED : VEC_FLAG_NONE;
	out_buf[1] = static_cast<uint8_t> (elem_type::BQ1);
	write_u16_le (out_buf.data () + 2, dim);
	quantize_fp32_to_bq1 (data, dim, out_buf.data () + sizeof (vector_header));
	return NO_ERROR;
      }
    catch (...)
      {
	out_buf.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int encode_dense (elem_type etype, const float *data, uint16_t dim, std::vector<uint8_t> &out_buf) noexcept
  {
    switch (etype)
      {
      case elem_type::FP32:
	return encode_fp32 (data, dim, out_buf);
      case elem_type::FP16:
	return encode_fp16 (data, dim, out_buf);
      case elem_type::INT8:
	return encode_int8 (data, dim, out_buf);
      case elem_type::BQ1:
	return encode_bq1 (data, dim, out_buf);
      default:
	return ER_VECTOR_INVALID_VALUE;
      }
  }

  bool parse_dense_elem_type (const char *name, size_t len, elem_type &out_etype) noexcept
  {
    if (name == nullptr)
      {
	return false;
      }
    size_t s = 0;
    size_t e = len;
    while (s < e && std::isspace (static_cast<unsigned char> (name[s]))) ++s;
    while (e > s && std::isspace (static_cast<unsigned char> (name[e - 1]))) --e;
    if (s >= e)
      {
	return false;
      }
    std::string up;
    up.reserve (e - s);
    for (size_t i = s; i < e; ++i)
      {
	up.push_back (static_cast<char> (std::toupper (static_cast<unsigned char> (name[i]))));
      }
    if (up == "FP32" || up == "FLOAT32" || up == "FLOAT")
      {
	out_etype = elem_type::FP32;
	return true;
      }
    if (up == "FP16" || up == "FLOAT16" || up == "HALF" || up == "HALFVEC")
      {
	out_etype = elem_type::FP16;
	return true;
      }
    if (up == "INT8" || up == "SQ8")
      {
	out_etype = elem_type::INT8;
	return true;
      }
    if (up == "BINARY" || up == "BQ1" || up == "BQ" || up == "BIT")
      {
	out_etype = elem_type::BQ1;
	return true;
      }
    return false;
  }

  const char *dense_elem_type_name (elem_type etype) noexcept
  {
    switch (etype)
      {
      case elem_type::FP32:
	return "FP32";
      case elem_type::FP16:
	return "FP16";
      case elem_type::INT8:
	return "INT8";
      case elem_type::PQ8:
	return "PQ8";
      case elem_type::BQ1:
	return "BINARY";
      case elem_type::SPARSE_FP32:
	return "SPARSE_FP32";
      default:
	return "UNKNOWN";
      }
  }

  int decode_header (const uint8_t *buf, size_t byte_len, vector_header &out_hdr) noexcept
  {
    if (buf == nullptr || byte_len < sizeof (vector_header))
      {
	return ER_VECTOR_INVALID_VALUE;
      }

    out_hdr.flags = buf[0];
    out_hdr.etype = buf[1];
    out_hdr.dim = read_u16_le (buf + 2);

    if (!is_valid_dimension (out_hdr.dim))
      {
	return ER_VECTOR_INVALID_DIMENSION;
      }

    if (out_hdr.etype == static_cast<uint8_t> (elem_type::FP32))
      {
	if (byte_len != vector_fp32_byte_size (out_hdr.dim))
	  {
	    return ER_VECTOR_INVALID_VALUE;
	  }
      }
    else if (out_hdr.etype == static_cast<uint8_t> (elem_type::FP16))
      {
	if (byte_len != vector_fp16_byte_size (out_hdr.dim))
	  {
	    return ER_VECTOR_INVALID_VALUE;
	  }
      }
    else if (out_hdr.etype == static_cast<uint8_t> (elem_type::INT8))
      {
	if (byte_len != vector_int8_byte_size (out_hdr.dim))
	  {
	    return ER_VECTOR_INVALID_VALUE;
	  }
      }
    else if (out_hdr.etype == static_cast<uint8_t> (elem_type::BQ1))
      {
	if (byte_len != vector_bq1_byte_size (out_hdr.dim))
	  {
	    return ER_VECTOR_INVALID_VALUE;
	  }
      }
    else
      {
	return ER_VECTOR_INVALID_VALUE;
      }

    return NO_ERROR;
  }

  int decode_fp32 (const uint8_t *buf, size_t byte_len, std::vector<float> &out_vals) noexcept
  {
    vector_header hdr;
    int err = decode_header (buf, byte_len, hdr);
    if (err != NO_ERROR)
      {
	return err;
      }
    if (hdr.etype != static_cast<uint8_t> (elem_type::FP32))
      {
	return ER_VECTOR_INVALID_VALUE;
      }

    try
      {
	out_vals.resize (hdr.dim);
	std::memcpy (out_vals.data (), buf + sizeof (vector_header), static_cast<size_t> (hdr.dim) * sizeof (float));
	if (!validate_fp32_elements (out_vals.data (), hdr.dim))
	  {
	    out_vals.clear ();
	    return ER_VECTOR_INVALID_VALUE;
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	out_vals.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int decode_dense_to_fp32 (const uint8_t *buf, size_t byte_len, std::vector<float> &out_vals,
			    elem_type *out_etype) noexcept
  {
    vector_header hdr;
    int err = decode_header (buf, byte_len, hdr);
    if (err != NO_ERROR)
      {
	return err;
      }
    if (out_etype != nullptr)
      {
	*out_etype = static_cast<elem_type> (hdr.etype);
      }

    try
      {
	const uint8_t *payload = buf + sizeof (vector_header);
	out_vals.resize (hdr.dim);

	if (hdr.etype == static_cast<uint8_t> (elem_type::FP32))
	  {
	    std::memcpy (out_vals.data (), payload, static_cast<size_t> (hdr.dim) * sizeof (float));
	    if (!validate_fp32_elements (out_vals.data (), hdr.dim))
	      {
		out_vals.clear ();
		return ER_VECTOR_INVALID_VALUE;
	      }
	    return NO_ERROR;
	  }
	if (hdr.etype == static_cast<uint8_t> (elem_type::FP16))
	  {
	    std::vector<uint16_t> fp16_vals (hdr.dim);
	    std::memcpy (fp16_vals.data (), payload, static_cast<size_t> (hdr.dim) * sizeof (uint16_t));
	    dequantize_fp16_to_fp32 (fp16_vals.data (), hdr.dim, out_vals.data ());
	    if (!validate_fp32_elements (out_vals.data (), hdr.dim))
	      {
		out_vals.clear ();
		return ER_VECTOR_INVALID_VALUE;
	      }
	    return NO_ERROR;
	  }
	if (hdr.etype == static_cast<uint8_t> (elem_type::INT8))
	  {
	    float q_min = 0.0f;
	    float q_scale = 0.0f;
	    std::memcpy (&q_min, payload, sizeof (float));
	    std::memcpy (&q_scale, payload + sizeof (float), sizeof (float));
	    if (!std::isfinite (q_min) || !std::isfinite (q_scale) || q_scale < 0.0f)
	      {
		out_vals.clear ();
		return ER_VECTOR_INVALID_VALUE;
	      }
	    const int8_t *i8_ptr = reinterpret_cast<const int8_t *> (payload + 2 * sizeof (float));
	    dequantize_int8_to_fp32 (i8_ptr, hdr.dim, q_min, q_scale, out_vals.data ());
	    return NO_ERROR;
	  }
	if (hdr.etype == static_cast<uint8_t> (elem_type::BQ1))
	  {
	    const size_t n_words = bq1_word_count (hdr.dim);
	    float norm_l2 = 0.0f;
	    std::memcpy (&norm_l2, payload + n_words * sizeof (uint64_t), sizeof (float));
	    if (!std::isfinite (norm_l2) || norm_l2 < 0.0f)
	      {
		out_vals.clear ();
		return ER_VECTOR_INVALID_VALUE;
	      }
	    const float mag = (norm_l2 > 0.0f)
			      ? static_cast<float> (static_cast<double> (norm_l2) / std::sqrt (static_cast<double> (hdr.dim)))
			      : 0.0f;
	    for (uint16_t i = 0; i < hdr.dim; ++i)
	      {
		uint64_t w = 0;
		std::memcpy (&w, payload + (static_cast<size_t> (i >> 6) * sizeof (uint64_t)), sizeof (uint64_t));
		const bool bit = ((w >> (i & 63u)) & 1ULL) != 0ULL;
		out_vals[i] = bit ? mag : -mag;
	      }
	    return NO_ERROR;
	  }
	out_vals.clear ();
	return ER_VECTOR_INVALID_VALUE;
      }
    catch (...)
      {
	out_vals.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int parse_vector_text (const char *text, size_t len, uint16_t expected_dim,
			 std::vector<float> &out_vals) noexcept
  {
    if (text == nullptr)
      {
	return ER_VECTOR_INVALID_VALUE;
      }

    try
      {
	out_vals.clear ();

	const char *p = text;
	const char *end = text + len;

	while (p < end && std::isspace (static_cast<unsigned char> (*p)))
	  {
	    ++p;
	  }
	if (p >= end || *p != '[')
	  {
	    return ER_VECTOR_INVALID_VALUE;
	  }
	++p;

	while (p < end && std::isspace (static_cast<unsigned char> (*p)))
	  {
	    ++p;
	  }
	if (p >= end || *p == ']')
	  {
	    /* Empty vector "[]" is forbidden (dim >= 1) */
	    return ER_VECTOR_INVALID_VALUE;
	  }

	if (expected_dim > 0)
	  {
	    out_vals.reserve (expected_dim);
	  }

	while (true)
	  {
	    while (p < end && std::isspace (static_cast<unsigned char> (*p)))
	      {
		++p;
	      }
	    if (p >= end)
	      {
		out_vals.clear ();
		return ER_VECTOR_INVALID_VALUE;
	      }

	    /* Copy single token into NUL-terminated stack buffer for strtof safety */
	    const char *tok_start = p;
	    while (p < end && *p != ',' && *p != ']' && !std::isspace (static_cast<unsigned char> (*p)))
	      {
		++p;
	      }
	    const size_t tok_len = static_cast<size_t> (p - tok_start);
	    if (tok_len == 0 || tok_len >= 128)
	      {
		out_vals.clear ();
		return ER_VECTOR_INVALID_VALUE;
	      }

	    char num_buf[128];
	    std::memcpy (num_buf, tok_start, tok_len);
	    num_buf[tok_len] = '\0';

	    errno = 0;
	    char *parse_end = nullptr;
	    float val = std::strtof (num_buf, &parse_end);
	    /* Accept valid subnormals/underflow (errno==ERANGE with finite val); reject overflow/NaN/Inf. */
	    if (parse_end != num_buf + tok_len || !std::isfinite (val))
	      {
		out_vals.clear ();
		return ER_VECTOR_INVALID_VALUE;
	      }

	    if (out_vals.size () >= VECTOR_MAX_DIM)
	      {
		out_vals.clear ();
		return ER_VECTOR_INVALID_DIMENSION;
	      }

	    out_vals.push_back ((val == 0.0f) ? 0.0f : val);

	    while (p < end && std::isspace (static_cast<unsigned char> (*p)))
	      {
		++p;
	      }
	    if (p >= end)
	      {
		out_vals.clear ();
		return ER_VECTOR_INVALID_VALUE;
	      }
	    if (*p == ',')
	      {
		++p;
		continue;
	      }
	    if (*p == ']')
	      {
		++p;
		break;
	      }
	    out_vals.clear ();
	    return ER_VECTOR_INVALID_VALUE;
	  }

	while (p < end && std::isspace (static_cast<unsigned char> (*p)))
	  {
	    ++p;
	  }
	if (p != end)
	  {
	    out_vals.clear ();
	    return ER_VECTOR_INVALID_VALUE;
	  }

	if (expected_dim > 0 && out_vals.size () != expected_dim)
	  {
	    out_vals.clear ();
	    return ER_VECTOR_DIMENSION_MISMATCH;
	  }

	return NO_ERROR;
      }
    catch (...)
      {
	out_vals.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int format_vector_text (const float *data, uint16_t dim, std::string &out_text) noexcept
  {
    if (data == nullptr || !is_valid_dimension (dim))
      {
	return ER_VECTOR_INVALID_VALUE;
      }

    try
      {
	out_text.clear ();
	out_text.reserve (static_cast<size_t> (dim) * 10 + 2);
	out_text.push_back ('[');

	char buf[32];
	for (uint16_t i = 0; i < dim; ++i)
	  {
	    if (i > 0)
	      {
		out_text.push_back (',');
	      }
	    float val = (data[i] == 0.0f) ? 0.0f : data[i];
	    int n = std::snprintf (buf, sizeof (buf), "%.9g", static_cast<double> (val));
	    if (n <= 0 || static_cast<size_t> (n) >= sizeof (buf))
	      {
		out_text.clear ();
		return ER_VECTOR_INVALID_VALUE;
	      }
	    out_text.append (buf, static_cast<size_t> (n));
	  }
	out_text.push_back (']');
	return NO_ERROR;
      }
    catch (...)
      {
	out_text.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  bool vectors_equal_fp32 (const float *a, uint16_t dim_a, const float *b, uint16_t dim_b) noexcept
  {
    if (dim_a != dim_b)
      {
	return false;
      }
    if (a == nullptr || b == nullptr)
      {
	return a == b;
      }
    for (uint16_t i = 0; i < dim_a; ++i)
      {
	/* IEEE-754 == treats -0.0f == +0.0f as true; NaN is forbidden by invariant */
	if (a[i] != b[i])
	  {
	    return false;
	  }
      }
    return true;
  }

  int encode_wire_fp32 (const uint8_t *disk_buf, size_t disk_len, std::vector<uint8_t> &out_wire) noexcept
  {
    vector_header hdr;
    int err = decode_header (disk_buf, disk_len, hdr);
    if (err != NO_ERROR)
      {
	return err;
      }
    if (hdr.etype != static_cast<uint8_t> (elem_type::FP32))
      {
	return ER_VECTOR_INVALID_VALUE;
      }

    try
      {
	out_wire.resize (disk_len);
	out_wire[0] = hdr.flags;
	out_wire[1] = hdr.etype;
	write_u16_be (out_wire.data () + 2, hdr.dim);

	const uint8_t *src = disk_buf + sizeof (vector_header);
	uint8_t *dst = out_wire.data () + sizeof (vector_header);
	for (uint16_t i = 0; i < hdr.dim; ++i)
	  {
	    uint32_t bits = 0;
	    std::memcpy (&bits, src + static_cast<size_t> (i) * sizeof (uint32_t), sizeof (uint32_t));
	    write_u32_be (dst + static_cast<size_t> (i) * sizeof (uint32_t), bits);
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	out_wire.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int decode_wire_fp32 (const uint8_t *wire_buf, size_t wire_len, std::vector<uint8_t> &out_disk) noexcept
  {
    if (wire_buf == nullptr || wire_len < sizeof (vector_header))
      {
	return ER_VECTOR_INVALID_VALUE;
      }

    uint8_t flags = wire_buf[0];
    uint8_t etype = wire_buf[1];
    uint16_t dim = read_u16_be (wire_buf + 2);
    if (!is_valid_dimension (dim))
      {
	return ER_VECTOR_INVALID_DIMENSION;
      }
    if (etype != static_cast<uint8_t> (elem_type::FP32) || wire_len != vector_fp32_byte_size (dim))
      {
	return ER_VECTOR_INVALID_VALUE;
      }

    try
      {
	std::vector<float> vals (dim);
	const uint8_t *src = wire_buf + sizeof (vector_header);
	for (uint16_t i = 0; i < dim; ++i)
	  {
	    uint32_t bits = read_u32_be (src + static_cast<size_t> (i) * sizeof (uint32_t));
	    float v = 0.0f;
	    std::memcpy (&v, &bits, sizeof (float));
	    vals[i] = v;
	  }
	int err = encode_fp32 (vals.data (), dim, out_disk);
	if (err == NO_ERROR && (flags & VEC_FLAG_NORMALIZED) != 0)
	  {
	    /* Re-validated inside encode_fp32; keep server-verified flag */
	  }
	return err;
      }
    catch (...)
      {
	out_disk.clear ();
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  /* ==================== SPARSEVEC (CSR FP32, etype = 5) ==================== */

  static inline uint32_t read_u32_le (const uint8_t *p) noexcept
  {
    return static_cast<uint32_t> (p[0])
	   | (static_cast<uint32_t> (p[1]) << 8)
	   | (static_cast<uint32_t> (p[2]) << 16)
	   | (static_cast<uint32_t> (p[3]) << 24);
  }

  static inline void write_u32_le (uint8_t *p, uint32_t v) noexcept
  {
    p[0] = static_cast<uint8_t> (v & 0xFFu);
    p[1] = static_cast<uint8_t> ((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t> ((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t> ((v >> 24) & 0xFFu);
  }

  bool is_sparse_vector_bytes (const uint8_t *buf, size_t byte_len) noexcept
  {
    if (buf == nullptr || byte_len < sizeof (sparse_vector_header))
      {
	return false;
      }
    return buf[1] == static_cast<uint8_t> (elem_type::SPARSE_FP32)
	   && read_u16_le (buf + 2) == SPARSEVEC_EXT_MARKER;
  }

  int encode_sparse_fp32 (const sparse_vector &sv, std::vector<uint8_t> &out_buf) noexcept
  {
    try
      {
	if (sv.max_dim < SPARSEVEC_MIN_DIM || sv.max_dim > SPARSEVEC_MAX_DIM
	    || sv.indices.size () != sv.values.size ()
	    || sv.indices.size () > SPARSEVEC_MAX_NNZ)
	  {
	    return ER_SPARSEVEC_INVALID_DIMENSION;
	  }
	const uint32_t nnz = static_cast<uint32_t> (sv.indices.size ());
	for (uint32_t i = 0; i < nnz; ++i)
	  {
	    if (sv.indices[i] >= sv.max_dim || !std::isfinite (sv.values[i]))
	      {
		return ER_VECTOR_INVALID_VALUE;
	      }
	    if (i > 0 && sv.indices[i] <= sv.indices[i - 1])
	      {
		return ER_VECTOR_INVALID_VALUE;
	      }
	  }
	const size_t total = sizeof (sparse_vector_header)
			     + static_cast<size_t> (nnz) * (sizeof (uint32_t) + sizeof (float));
	out_buf.resize (total);
	out_buf[0] = VEC_FLAG_NONE;
	out_buf[1] = static_cast<uint8_t> (elem_type::SPARSE_FP32);
	write_u16_le (out_buf.data () + 2, SPARSEVEC_EXT_MARKER);
	write_u32_le (out_buf.data () + 4, sv.max_dim);
	write_u32_le (out_buf.data () + 8, nnz);
	uint8_t *p = out_buf.data () + sizeof (sparse_vector_header);
	for (uint32_t i = 0; i < nnz; ++i)
	  {
	    write_u32_le (p + static_cast<size_t> (i) * sizeof (uint32_t), sv.indices[i]);
	  }
	p += static_cast<size_t> (nnz) * sizeof (uint32_t);
	for (uint32_t i = 0; i < nnz; ++i)
	  {
	    float v = (sv.values[i] == 0.0f) ? 0.0f : sv.values[i];
	    std::memcpy (p + static_cast<size_t> (i) * sizeof (float), &v, sizeof (float));
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int decode_sparse_fp32 (const uint8_t *buf, size_t byte_len, sparse_vector &out_sv) noexcept
  {
    try
      {
	if (!is_sparse_vector_bytes (buf, byte_len))
	  {
	    return ER_VECTOR_INVALID_VALUE;
	  }
	const uint32_t max_dim = read_u32_le (buf + 4);
	const uint32_t nnz = read_u32_le (buf + 8);
	if (max_dim < SPARSEVEC_MIN_DIM || max_dim > SPARSEVEC_MAX_DIM || nnz > SPARSEVEC_MAX_NNZ)
	  {
	    return ER_SPARSEVEC_INVALID_DIMENSION;
	  }
	const size_t expected = sizeof (sparse_vector_header)
				+ static_cast<size_t> (nnz) * (sizeof (uint32_t) + sizeof (float));
	if (byte_len != expected)
	  {
	    return ER_VECTOR_INVALID_VALUE;
	  }
	out_sv.max_dim = max_dim;
	out_sv.indices.resize (nnz);
	out_sv.values.resize (nnz);
	const uint8_t *p = buf + sizeof (sparse_vector_header);
	for (uint32_t i = 0; i < nnz; ++i)
	  {
	    const uint32_t idx = read_u32_le (p + static_cast<size_t> (i) * sizeof (uint32_t));
	    if (idx >= max_dim || (i > 0 && idx <= out_sv.indices[i - 1]))
	      {
		return ER_VECTOR_INVALID_VALUE;
	      }
	    out_sv.indices[i] = idx;
	  }
	p += static_cast<size_t> (nnz) * sizeof (uint32_t);
	for (uint32_t i = 0; i < nnz; ++i)
	  {
	    float v = 0.0f;
	    std::memcpy (&v, p + static_cast<size_t> (i) * sizeof (float), sizeof (float));
	    if (!std::isfinite (v))
	      {
		return ER_VECTOR_INVALID_VALUE;
	      }
	    out_sv.values[i] = v;
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int parse_sparse_vector_text (const char *text, size_t len, uint32_t expected_dim,
				sparse_vector &out_sv) noexcept
  {
    try
      {
	if (text == nullptr || len == 0)
	  {
	    return ER_VECTOR_INVALID_VALUE;
	  }
	size_t pos = 0;
	while (pos < len && std::isspace (static_cast<unsigned char> (text[pos]))) ++pos;
	size_t end = len;
	while (end > pos && std::isspace (static_cast<unsigned char> (text[end - 1]))) --end;
	if (end - pos < 4 || text[pos] != '{')
	  {
	    return ER_VECTOR_INVALID_VALUE;
	  }
	size_t rbrace = pos + 1;
	while (rbrace < end && text[rbrace] != '}') ++rbrace;
	if (rbrace >= end || rbrace + 2 > end || text[rbrace + 1] != '/')
	  {
	    return ER_VECTOR_INVALID_VALUE;
	  }
	std::string dim_str (text + rbrace + 2, end - (rbrace + 2));
	if (dim_str.empty () || !std::isdigit (static_cast<unsigned char> (dim_str[0])))
	  {
	    return ER_SPARSEVEC_INVALID_DIMENSION;
	  }
	char *dim_end = nullptr;
	errno = 0;
	unsigned long parsed_dim = std::strtoul (dim_str.c_str (), &dim_end, 10);
	if (errno != 0 || dim_end == dim_str.c_str () || *dim_end != '\0'
	    || parsed_dim < SPARSEVEC_MIN_DIM || parsed_dim > SPARSEVEC_MAX_DIM)
	  {
	    return ER_SPARSEVEC_INVALID_DIMENSION;
	  }
	const uint32_t max_dim = static_cast<uint32_t> (parsed_dim);
	if (expected_dim > 0 && max_dim != expected_dim)
	  {
	    return ER_VECTOR_DIMENSION_MISMATCH;
	  }

	std::vector<std::pair<uint32_t, float>> pairs;
	std::vector<uint32_t> all_seen_indices;
	size_t cur = pos + 1;
	bool expect_entry = false;
	while (cur < rbrace)
	  {
	    while (cur < rbrace && std::isspace (static_cast<unsigned char> (text[cur]))) ++cur;
	    if (cur >= rbrace)
	      {
		if (expect_entry)
		  {
		    return ER_VECTOR_INVALID_VALUE; /* Trailing comma */
		  }
		break;
	      }

	    size_t colon = cur;
	    while (colon < rbrace && text[colon] != ':') ++colon;
	    if (colon >= rbrace)
	      {
		return ER_VECTOR_INVALID_VALUE;
	      }
	    std::string idx_s (text + cur, colon - cur);
	    if (idx_s.empty () || !std::isdigit (static_cast<unsigned char> (idx_s[0])))
	      {
		return ER_VECTOR_INVALID_VALUE;
	      }
	    char *idx_end = nullptr;
	    errno = 0;
	    unsigned long idx1 = std::strtoul (idx_s.c_str (), &idx_end, 10);
	    if (errno != 0 || idx_end == idx_s.c_str () || idx1 < 1 || idx1 > max_dim)
	      {
		return ER_VECTOR_INVALID_VALUE;
	      }
	    while (*idx_end != '\0')
	      {
		if (!std::isspace (static_cast<unsigned char> (*idx_end))) return ER_VECTOR_INVALID_VALUE;
		++idx_end;
	      }

	    size_t comma = colon + 1;
	    while (comma < rbrace && text[comma] != ',') ++comma;
	    std::string val_s (text + colon + 1, comma - (colon + 1));
	    char *val_end = nullptr;
	    errno = 0;
	    float val = std::strtof (val_s.c_str (), &val_end);
	    /* Accept valid subnormals/underflow; reject overflow/NaN/Inf. */
	    if (val_end == val_s.c_str () || !std::isfinite (val))
	      {
		return ER_VECTOR_INVALID_VALUE;
	      }
	    while (*val_end != '\0')
	      {
		if (!std::isspace (static_cast<unsigned char> (*val_end))) return ER_VECTOR_INVALID_VALUE;
		++val_end;
	      }

	    all_seen_indices.push_back (static_cast<uint32_t> (idx1 - 1));
	    if (val != 0.0f)
	      {
		pairs.emplace_back (static_cast<uint32_t> (idx1 - 1), val);
		if (pairs.size () > SPARSEVEC_MAX_NNZ)
		  {
		    return ER_SPARSEVEC_INVALID_DIMENSION;
		  }
	      }
	    if (comma < rbrace)
	      {
		cur = comma + 1;
		expect_entry = true;
	      }
	    else
	      {
		cur = rbrace;
		expect_entry = false;
	      }
	  }
	if (expect_entry)
	  {
	    return ER_VECTOR_INVALID_VALUE;
	  }

	std::sort (all_seen_indices.begin (), all_seen_indices.end ());
	for (size_t i = 1; i < all_seen_indices.size (); ++i)
	  {
	    if (all_seen_indices[i] == all_seen_indices[i - 1])
	      {
		return ER_VECTOR_INVALID_VALUE;
	      }
	  }

	std::sort (pairs.begin (), pairs.end (),
		   [] (const std::pair<uint32_t, float> &x, const std::pair<uint32_t, float> &y)
		   { return x.first < y.first; });

	out_sv.max_dim = max_dim;
	out_sv.indices.resize (pairs.size ());
	out_sv.values.resize (pairs.size ());
	for (size_t i = 0; i < pairs.size (); ++i)
	  {
	    out_sv.indices[i] = pairs[i].first;
	    out_sv.values[i] = pairs[i].second;
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int format_sparse_vector_text (const sparse_vector &sv, std::string &out_text) noexcept
  {
    if (sv.indices.size () != sv.values.size ())
      {
	return ER_VECTOR_INVALID_VALUE;
      }
    try
      {
	out_text.clear ();
	out_text.reserve (sv.indices.size () * 14 + 16);
	out_text.push_back ('{');
	char buf[64];
	for (size_t i = 0; i < sv.indices.size (); ++i)
	  {
	    if (i > 0) out_text.push_back (',');
	    float v = (sv.values[i] == 0.0f) ? 0.0f : sv.values[i];
	    std::snprintf (buf, sizeof (buf), "%u:%.9g", sv.indices[i] + 1u, static_cast<double> (v));
	    out_text.append (buf);
	  }
	std::snprintf (buf, sizeof (buf), "}/%u", sv.max_dim);
	out_text.append (buf);
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  double compute_sparse_distance (uint8_t metric_code, const sparse_vector &a, const sparse_vector &b) noexcept
  {
    const size_t na = a.indices.size ();
    const size_t nb = b.indices.size ();
    size_t ia = 0, ib = 0;

    if (metric_code == 2) /* NEG_INNER_PRODUCT */
      {
	double dot = 0.0;
	while (ia < na && ib < nb)
	  {
	    if (a.indices[ia] == b.indices[ib])
	      {
		dot += static_cast<double> (a.values[ia]) * static_cast<double> (b.values[ib]);
		++ia;
		++ib;
	      }
	    else if (a.indices[ia] < b.indices[ib]) ++ia;
	    else ++ib;
	  }
	return -dot;
      }

    if (metric_code == 1) /* COSINE */
      {
	double dot = 0.0, norm_a = 0.0, norm_b = 0.0;
	for (size_t i = 0; i < na; ++i) norm_a += static_cast<double> (a.values[i]) * a.values[i];
	for (size_t i = 0; i < nb; ++i) norm_b += static_cast<double> (b.values[i]) * b.values[i];
	const double denom = std::sqrt (norm_a * norm_b);
	if (denom <= 0.0) return 1.0;
	while (ia < na && ib < nb)
	  {
	    if (a.indices[ia] == b.indices[ib])
	      {
		dot += static_cast<double> (a.values[ia]) * static_cast<double> (b.values[ib]);
		++ia;
		++ib;
	      }
	    else if (a.indices[ia] < b.indices[ib]) ++ia;
	    else ++ib;
	  }
	double sim = dot / denom;
	if (sim > 1.0) sim = 1.0;
	else if (sim < -1.0) sim = -1.0;
	return 1.0 - sim;
      }

    if (metric_code == 3) /* L1 */
      {
	double sum = 0.0;
	while (ia < na && ib < nb)
	  {
	    if (a.indices[ia] == b.indices[ib])
	      {
		sum += std::fabs (static_cast<double> (a.values[ia]) - static_cast<double> (b.values[ib]));
		++ia;
		++ib;
	      }
	    else if (a.indices[ia] < b.indices[ib]) sum += std::fabs (static_cast<double> (a.values[ia++]));
	    else sum += std::fabs (static_cast<double> (b.values[ib++]));
	  }
	while (ia < na) sum += std::fabs (static_cast<double> (a.values[ia++]));
	while (ib < nb) sum += std::fabs (static_cast<double> (b.values[ib++]));
	return sum;
      }

    /* L2 */
    double l2_sq = 0.0;
    while (ia < na && ib < nb)
      {
	if (a.indices[ia] == b.indices[ib])
	  {
	    double d = static_cast<double> (a.values[ia]) - static_cast<double> (b.values[ib]);
	    l2_sq += d * d;
	    ++ia;
	    ++ib;
	  }
	else if (a.indices[ia] < b.indices[ib])
	  {
	    double v = static_cast<double> (a.values[ia++]);
	    l2_sq += v * v;
	  }
	else
	  {
	    double v = static_cast<double> (b.values[ib++]);
	    l2_sq += v * v;
	  }
      }
    while (ia < na) { double v = static_cast<double> (a.values[ia++]); l2_sq += v * v; }
    while (ib < nb) { double v = static_cast<double> (b.values[ib++]); l2_sq += v * v; }
    return (l2_sq > 0.0) ? std::sqrt (l2_sq) : 0.0;
  }

} /* namespace cubvector */
