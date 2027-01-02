/*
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
 * histogram_test_blob.hpp - histogram blobs of a BIGINT column written by hist::HistogramBuilder, and the PT_NAME
 *                           node the client-side estimates read them from
 */

#ifndef _HISTOGRAM_TEST_BLOB_HPP_
#define _HISTOGRAM_TEST_BLOB_HPP_

#include "catch2/catch.hpp"

#include "dbtype.h"
#include "histogram_builder.hpp"
#include "memory_alloc.h"
#include "parse_tree.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace histogram_test
{
  struct mcv_spec
  {
    std::int64_t value;
    double freq;			/* fraction of all rows */
  };

  struct bucket_spec
  {
    std::int64_t hi;
    std::int64_t cumulative;		/* non-MCV non-null rows up to this bucket */
    std::int64_t ndv;			/* the bucket NDV, as scaled to the column's NDV */
  };

  struct blob_spec
  {
    std::vector<mcv_spec> mcvs;		/* ascending values */
    std::vector<bucket_spec> buckets;
    std::int64_t total_rows = 1000000;
    double null_freq = 0.0;
    std::int64_t ndv_raw = -1;		/* the bucket NDV sum before the scaling; -1: not set */
  };

  /* n equal buckets over [1, nonmcv_rows] of ndv_each distinct values each, no MCV and no NULL */
  inline blob_spec
  uniform (std::int64_t nonmcv_rows, int n, std::int64_t ndv_each)
  {
    blob_spec s;

    s.total_rows = nonmcv_rows;
    for (int j = 1; j <= n; j++)
      {
	s.buckets.push_back ({ nonmcv_rows / n * j, nonmcv_rows / n * j, ndv_each });
      }
    return s;
  }

  inline std::string
  build_blob (const blob_spec &s)
  {
    hist::HistogramBuilder builder (shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR));

    for (const mcv_spec &m : s.mcvs)
      {
	builder.add_mcv (m.value, m.freq);
      }
    for (const bucket_spec &b : s.buckets)
      {
	builder.add (b.hi, b.cumulative, b.ndv);
      }
    if (s.ndv_raw >= 0)
      {
	builder.set_nonmcv_ndv_raw (s.ndv_raw);
      }

    int length = 0;
    char *p = builder.build (NULL, DB_TYPE_BIGINT, s.total_rows, s.null_freq, 0, &length);
    REQUIRE (p != NULL);
    std::string bytes (p, static_cast<std::size_t> (length));
    db_private_free (NULL, p);
    return bytes;
  }

  /* the same blob in the layout before CBRD-29028: no nonmcv_ndv_raw, a 48-byte header */
  inline std::string
  to_48_byte_header (const std::string &blob)
  {
    REQUIRE (blob.size () > 56);
    std::string old = blob.substr (0, 48) + blob.substr (56);
    OR_PUT_INT (&old[hist::HV2_TOTAL_SIZE], static_cast<int> (old.size ()));
    return old;
  }

  /* a column of a join or a predicate, annotated with its histogram as the optimizer annotates it */
  class column
  {
    public:
      explicit column (const std::string &blob)
	: bytes_ (blob)
      {
	std::memset (&node_, 0, sizeof (node_));
	node_.node_type = PT_NAME;
	node_.info.name.original = "c";
	node_.info.name.resolved = "t";
	node_.info.name.meta_class = PT_NORMAL;
	const int bits = static_cast<int> (bytes_.size () * 8);
	REQUIRE (db_make_varbit (&value_, bits, bytes_.data (), bits) == NO_ERROR);
	node_.info.name.histogram = &value_;
      }
      column (const column &) = delete;
      column &operator= (const column &) = delete;

      PT_NODE *node ()
      {
	return &node_;
      }

    private:
      std::string bytes_;
      DB_VALUE value_;
      PT_NODE node_;
  };
}

#endif /* _HISTOGRAM_TEST_BLOB_HPP_ */
