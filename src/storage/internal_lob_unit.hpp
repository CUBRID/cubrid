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
 * internal_lob_unit.hpp - the layout of an Internal LOB chain's payload, shared by the server, which writes and reads
 *                         it, and the HA applier, which decodes a replicated chain for the SQL log.
 *
 * The value is cut from its end into units of INTERNAL_LOB_UNIT_CHUNKS chunks' worth of plain bytes; the head unit
 * holds what is left.  Each unit is stored as
 *
 *   [stored length | compressed flag (4)][plain length (4)][filler count (4)][stored bytes][filler bytes]
 *
 * The stored bytes are the LZ4 block of the plain bytes when that is shorter, else the plain bytes.  They fill the
 * unit's chunks from the front, and each chunk the unit then no longer needs holds one filler byte: a unit always
 * takes the chunks its plain length gives, so the chain's chunk count is known before its tail is written.
 * The header fields are big-endian.  The server writes and reads units through internal_lob_file.cpp; the HA applier
 * decodes a replicated chain for the SQL log (log_applier.c).
 */

#ifndef _INTERNAL_LOB_UNIT_HPP_
#define _INTERNAL_LOB_UNIT_HPP_

#include <cstdint>
#include <cstring>

#include "compressor.hpp"
#include "error_manager.h"

const int INTERNAL_LOB_UNIT_CHUNKS = 8;
const int INTERNAL_LOB_UNIT_HEADER_SIZE = 12;
const std::uint32_t INTERNAL_LOB_UNIT_COMPRESSED = 0x80000000u;

struct internal_lob_unit_header
{
  int stored_length;		/* bytes after the header, before the fillers */
  int plain_length;
  int fillers;
  bool compressed;
};

/* plain bytes of a full unit */
inline int
internal_lob_unit_span (int chunk_payload)
{
  return INTERNAL_LOB_UNIT_CHUNKS * chunk_payload - INTERNAL_LOB_UNIT_HEADER_SIZE;
}

/* chunks a unit of plain_length bytes takes */
inline int
internal_lob_unit_chunks (std::int64_t plain_length, int chunk_payload)
{
  return (int) ((plain_length + INTERNAL_LOB_UNIT_HEADER_SIZE + chunk_payload - 1) / chunk_payload);
}

/* chunks of a value of plain_total (> 0) bytes: full units, then the head unit */
inline std::int64_t
internal_lob_unit_chain_chunks (std::int64_t plain_total, int chunk_payload)
{
  const int span = internal_lob_unit_span (chunk_payload);
  const std::int64_t units = (plain_total + span - 1) / span;

  return (units - 1) * INTERNAL_LOB_UNIT_CHUNKS
	 + internal_lob_unit_chunks (plain_total - (units - 1) * span, chunk_payload);
}

inline void
internal_lob_unit_put_int (char *p, std::uint32_t v)
{
  p[0] = (char) (v >> 24);
  p[1] = (char) (v >> 16);
  p[2] = (char) (v >> 8);
  p[3] = (char) v;
}

inline std::uint32_t
internal_lob_unit_get_int (const char *p)
{
  return ((std::uint32_t) (unsigned char) p[0] << 24) | ((std::uint32_t) (unsigned char) p[1] << 16)
	 | ((std::uint32_t) (unsigned char) p[2] << 8) | (std::uint32_t) (unsigned char) p[3];
}

inline void
internal_lob_unit_put_header (char *p, const internal_lob_unit_header &header)
{
  internal_lob_unit_put_int (p, (std::uint32_t) header.stored_length
			     | (header.compressed ? INTERNAL_LOB_UNIT_COMPRESSED : 0u));
  internal_lob_unit_put_int (p + 4, (std::uint32_t) header.plain_length);
  internal_lob_unit_put_int (p + 8, (std::uint32_t) header.fillers);
}

/*
 * internal_lob_unit_get_header () - parse and check a unit header.
 *   max_plain(in): the most plain bytes the unit may hold (a full unit, or what is left of the value)
 *   return: false when the header cannot be one this layout writes
 */
inline bool
internal_lob_unit_get_header (const char *p, std::int64_t max_plain, internal_lob_unit_header &header)
{
  const std::uint32_t word = internal_lob_unit_get_int (p);

  header.compressed = (word & INTERNAL_LOB_UNIT_COMPRESSED) != 0;
  header.stored_length = (int) (word & ~INTERNAL_LOB_UNIT_COMPRESSED);
  header.plain_length = (int) internal_lob_unit_get_int (p + 4);
  header.fillers = (int) internal_lob_unit_get_int (p + 8);

  return header.plain_length > 0 && header.plain_length <= max_plain && header.stored_length > 0
	 && header.fillers >= 0 && header.fillers < INTERNAL_LOB_UNIT_CHUNKS
	 && (header.compressed ? header.stored_length < header.plain_length
	     : header.stored_length == header.plain_length);
}

/* restores the plain bytes of a unit whose stored bytes are at stored; plain has header.plain_length bytes */
inline int
internal_lob_unit_decode (const internal_lob_unit_header &header, const char *stored, char *plain)
{
  if (!header.compressed)
    {
      std::memcpy (plain, stored, (std::size_t) header.plain_length);
      return NO_ERROR;
    }

  const int restored = cubcompress::decompress<cubcompress::LZ4> (stored, header.stored_length, plain,
		       header.plain_length);
  if (restored < 0)
    {
      /* decompress () has set the error */
      return er_errid ();
    }
  if (restored != header.plain_length)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }
  return NO_ERROR;
}

#endif /* _INTERNAL_LOB_UNIT_HPP_ */
