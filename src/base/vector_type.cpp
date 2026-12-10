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

#include "error_code.h"

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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
    else if (out_hdr.etype == static_cast<uint8_t> (elem_type::INT8))
      {
	if (byte_len != vector_int8_byte_size (out_hdr.dim))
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
	    if (parse_end != num_buf + tok_len || errno == ERANGE || !std::isfinite (val))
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
	    int n = std::snprintf (buf, sizeof (buf), "%.7g", static_cast<double> (val));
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

} /* namespace cubvector */
