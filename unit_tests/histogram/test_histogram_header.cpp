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
 * test_histogram_header.cpp - the header field nonmcv_ndv_raw (@48) from HistogramBuilder to HistogramReader
 *
 * The sampler scales the bucket NDVs to the column's NDV and also gives the builder their sum before the scaling
 * (set_nonmcv_ndv_raw ()). The reader returns the smaller of the two sums as the NDV an equality join divides by
 * (nonmcv_distinct_for_join ()), and the scaled sum everywhere else (nonmcv_distinct ()).
 */

#include "histogram_test_blob.hpp"

#include <string_view>

using namespace histogram_test;

/* 3 MCVs, 4 buckets of NDV 10, 20, 30 and 40 (sum 100) over 1000 rows */
static blob_spec
four_buckets ()
{
  blob_spec s;

  s.total_rows = 1000;
  s.mcvs = { { 5, 0.1 }, { 50, 0.1 }, { 500, 0.1 } };
  s.buckets = { { 100, 100, 10 }, { 200, 300, 20 }, { 300, 500, 30 }, { 400, 700, 40 } };
  return s;
}

TEST_CASE ("the header and the areas round trip", "[histogram][header]")
{
  const std::string blob = build_blob (four_buckets ());
  hist::HistogramReader reader;

  REQUIRE (reader.reset (std::string_view (blob)) == NO_ERROR);
  REQUIRE (reader.value_type () == DB_TYPE_BIGINT);
  REQUIRE (reader.mcv_count () == 3);
  REQUIRE (reader.bucket_count () == 4);
  REQUIRE (reader.total_rows () == 1000);
  REQUIRE (reader.bucket_cumulative (3) == 700);
  REQUIRE (reader.nonmcv_distinct () == 100);
}

TEST_CASE ("nonmcv_ndv_raw not set: the header holds the bucket NDV sum", "[histogram][header]")
{
  const std::string blob = build_blob (four_buckets ());

  REQUIRE (hist::HEADER_V2_SIZE == 56);
  REQUIRE (blob.size () == hist::HEADER_V2_SIZE + 3 * hist::MCV_RECORD_SIZE + 4 * hist::BUCKET_RECORD_SIZE);

  std::int64_t raw = 0;
  OR_GET_INT64 (blob.data () + hist::HV2_NONMCV_NDV_RAW, &raw);
  REQUIRE (raw == 100);

  hist::HistogramReader reader;
  REQUIRE (reader.reset (std::string_view (blob)) == NO_ERROR);
  REQUIRE (reader.nonmcv_distinct_for_join () == 100);
}

TEST_CASE ("a join takes nonmcv_ndv_raw only when it is at least 1 and under the bucket NDV sum",
	   "[histogram][header]")
{
  struct
  {
    std::int64_t raw;
    std::int64_t join_ndv;
  } cases[] =
  {
    { 40, 40 },			/* the bucket NDVs were scaled up: undone for a join */
    { 250, 100 },		/* scaled down: kept */
    { 100, 100 },		/* not scaled */
    { 0, 100 },			/* no estimate */
  };

  for (const auto &c : cases)
    {
      blob_spec s = four_buckets ();
      s.ndv_raw = c.raw;
      const std::string blob = build_blob (s);

      std::int64_t raw = -1;
      OR_GET_INT64 (blob.data () + hist::HV2_NONMCV_NDV_RAW, &raw);

      hist::HistogramReader reader;
      INFO ("nonmcv_ndv_raw " << c.raw);
      REQUIRE (raw == c.raw);
      REQUIRE (reader.reset (std::string_view (blob)) == NO_ERROR);
      REQUIRE (reader.nonmcv_distinct () == 100);
      REQUIRE (reader.nonmcv_distinct_for_join () == c.join_ndv);
    }
}

TEST_CASE ("a blob with the 48-byte header of the previous layout is refused", "[histogram][header]")
{
  const std::string old = to_48_byte_header (build_blob (four_buckets ()));
  hist::HistogramReader reader;

  REQUIRE (reader.reset (std::string_view (old)) != NO_ERROR);
}
