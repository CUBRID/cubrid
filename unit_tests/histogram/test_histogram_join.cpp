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
 * test_histogram_join.cpp - the non-MCV distinct count an equality join divides by (histogram_cl.cpp)
 *
 * histogram_get_join_selectivity () divides the non-MCV part of each side by the bucket NDV sum before it was scaled
 * up to the column's NDV; a sum scaled down is kept. An equality to a constant and the column NDV keep the scaled
 * sum. With no MCVs, the estimate is (1 - nullfrac1) * (1 - nullfrac2) / max (nd1, nd2), and the caller applies
 * the null fractions, so the function returns 1 / max (nd1, nd2).
 */

#include "histogram_test_blob.hpp"
#include "histogram_cl.hpp"

#include <algorithm>

using namespace histogram_test;

static double
join_selectivity (column &a, column &b, bool *success)
{
  double selectivity = -1.0;

  *success = false;
  histogram_get_join_selectivity (a.node (), b.node (), &selectivity, success);
  return selectivity;
}

TEST_CASE ("bucket NDVs scaled up: a join divides by their sum before the scaling", "[histogram][join]")
{
  /* 10 buckets of 100 values (1000) after the scaling, 40 a bucket (400) before: a foreign key */
  blob_spec fk = uniform (1000000, 10, 100);
  fk.ndv_raw = 400;
  column a (build_blob (fk));
  column b (build_blob (uniform (1000000, 10, 30)));
  bool success;

  const double selectivity = join_selectivity (a, b, &success);
  REQUIRE (success);
  REQUIRE (selectivity == Approx (1.0 / 400.0).epsilon (1e-12));
}

TEST_CASE ("bucket NDVs scaled down: a join divides by the scaled sum", "[histogram][join]")
{
  /* 1000 after the scaling, 3000 before */
  blob_spec s = uniform (1000000, 10, 100);
  s.ndv_raw = 3000;
  column a (build_blob (s));
  column b (build_blob (uniform (1000000, 10, 30)));
  bool success;

  const double selectivity = join_selectivity (a, b, &success);
  REQUIRE (success);
  REQUIRE (selectivity == Approx (1.0 / 1000.0).epsilon (1e-12));
}

TEST_CASE ("bucket NDVs not scaled, or no sum before the scaling: a join divides by the bucket NDV sum",
	   "[histogram][join]")
{
  blob_spec zero = uniform (1000000, 10, 100);
  zero.ndv_raw = 0;
  column same (build_blob (uniform (1000000, 10, 100)));
  column no_raw (build_blob (zero));
  column other (build_blob (uniform (1000000, 10, 20)));
  bool success;

  REQUIRE (join_selectivity (same, other, &success) == Approx (1.0 / 1000.0).epsilon (1e-12));
  REQUIRE (success);
  REQUIRE (join_selectivity (no_raw, other, &success) == Approx (1.0 / 1000.0).epsilon (1e-12));
  REQUIRE (success);
}

TEST_CASE ("both sides scaled up: the larger of the two sums before the scaling, in either order",
	   "[histogram][join]")
{
  blob_spec sa = uniform (2000000, 10, 500);	/* 5000 after, 800 before */
  sa.ndv_raw = 800;
  blob_spec sb = uniform (1000000, 10, 300);	/* 3000 after, 1200 before */
  sb.ndv_raw = 1200;
  column a (build_blob (sa));
  column b (build_blob (sb));
  bool success_ab, success_ba;

  const double ab = join_selectivity (a, b, &success_ab);
  const double ba = join_selectivity (b, a, &success_ba);
  REQUIRE (success_ab);
  REQUIRE (success_ba);
  REQUIRE (ab == Approx (1.0 / 1200.0).epsilon (1e-12));
  REQUIRE (ba == Approx (ab).epsilon (1e-15));
}

TEST_CASE ("MCVs and NULLs: the non-MCV part divides by the sum before the scaling plus the MCVs",
	   "[histogram][join]")
{
  /* a: MCVs 1 (0.2) and 2 (0.1), NULLs 0.1, buckets 1000 after the scaling and 250 before;
   * b: MCV 1 (0.3), buckets 500 not scaled */
  blob_spec sa = uniform (60000, 10, 100);
  sa.total_rows = 100000;
  sa.mcvs = { { 1, 0.2 }, { 2, 0.1 } };
  sa.null_freq = 0.1;
  sa.ndv_raw = 250;
  blob_spec sb = uniform (70000, 10, 50);
  sb.total_rows = 100000;
  sb.mcvs = { { 1, 0.3 } };
  column a (build_blob (sa));
  column b (build_blob (sb));

  /* the formula of histogram_get_join_selectivity () with nd1 = 250 + 2, nd2 = 500 + 1 */
  const double nd1 = 252.0, nd2 = 501.0;
  const double match = 0.2 * 0.3, matchfreq1 = 0.2, matchfreq2 = 0.3;
  const double unmatchfreq1 = 0.1, unmatchfreq2 = 0.0;
  const double otherfreq1 = 1.0 - 0.1 - matchfreq1 - unmatchfreq1;
  const double otherfreq2 = 1.0 - matchfreq2 - unmatchfreq2;
  const double totalsel1 = match + unmatchfreq1 * otherfreq2 / (nd2 - 1)
			   + otherfreq1 * (otherfreq2 + unmatchfreq2) / (nd2 - 1);
  const double totalsel2 = match + unmatchfreq2 * otherfreq1 / (nd1 - 2)
			   + otherfreq2 * (otherfreq1 + unmatchfreq1) / (nd1 - 1);
  const double expected = std::min (totalsel1, totalsel2) / (1.0 - 0.1);
  bool success;

  const double selectivity = join_selectivity (a, b, &success);
  REQUIRE (success);
  REQUIRE (selectivity == Approx (expected).epsilon (1e-12));
}

TEST_CASE ("an equality to a constant and the column NDV keep the scaled bucket NDVs", "[histogram][join]")
{
  blob_spec fk = uniform (1000000, 10, 100);
  fk.ndv_raw = 400;
  column c (build_blob (fk));
  DB_VALUE value;
  double selectivity = -1.0, ndv = -1.0;
  bool success = false;

  db_make_bigint (&value, 12345);	/* in a bucket, not an MCV */
  histogram_get_equal_selectivity (c.node (), &value, &selectivity, &success);
  REQUIRE (success);
  REQUIRE (selectivity == Approx (1.0 / 1000.0).epsilon (1e-12));

  success = false;
  histogram_get_column_ndv (c.node (), &ndv, &success);
  REQUIRE (success);
  REQUIRE (ndv == Approx (1000.0));
}

TEST_CASE ("a histogram with the 48-byte header of the previous layout gives no join estimate",
	   "[histogram][join]")
{
  column old (to_48_byte_header (build_blob (uniform (1000000, 10, 100))));
  column other (build_blob (uniform (1000000, 10, 100)));
  bool success = true;

  join_selectivity (old, other, &success);
  REQUIRE_FALSE (success);
}
