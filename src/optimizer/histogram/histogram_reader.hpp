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
* histogram_reader.hpp - Histogram reader declaration
*/

#ifndef _HISTOGRAM_READER_HPP_
#define _HISTOGRAM_READER_HPP_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include <stdexcept>
#include <cstring>
#include <limits>
#include "error_manager.h"
#include <variant>
#include "dbtype.h"
namespace hist
{

// ---- Flat binary layout v2 (LE) ----
// [Header(56B)] [MCV area] [Buckets area] [String blob....]
//
// format: MCVs (most common values) live in their own section, separate from the
// equi-depth histogram buckets which now hold ONLY the non-MCV non-null distribution.
//
// Header (fixed, 56B; fields read/written little-endian via OR_*):
//   magic          : 'HST2' (4B) @0
//   version        : u32    (2) @4
//   nmcv           : u32       @8    number of MCV entries
//   nbuckets       : u32       @12   number of histogram buckets (non-MCV)
//   str_size       : u32       @16
//   type           : u32       @20   DB_TYPE
//   total_size     : u32       @24   total blob byte size
//   reserved       : u32       @28   (0, alignment)
//   total_rows     : int64     @32   population rows incl nulls
//   null_frequency : double    @40   nulls / total_rows
//   nonmcv_ndv_raw : int64     @48   sum of the bucket NDV estimates before they were scaled to the
//                                    column's NDV (the bucket records hold the scaled ones)
//
// MCV area (nmcv * MCV_RECORD_SIZE):
//   For each i in [0, nmcv):  (sorted by value ascending)
//     value : 8B      (same slot encoding as bucket data_hi)
//     freq  : f64     population fraction over ALL rows
//
// Buckets area (nbuckets * BUCKET_RECORD_SIZE):
//   For each i in [0, nbuckets):
//     data_hi    : 8B   (value)
//     cumulative : i64  (population non-MCV non-null running rows)
//     approx_ndv : i64  (population distinct values in bucket)
//
// String blob (trailing):
//   str_size bytes; MCV/bucket string values point to (len, off) inside this blob. MCV
//   strings are serialized before bucket strings (offsets follow that order).
  constexpr std::uint32_t MCV_RECORD_SIZE    = 8 + 8;     // value + freq
  constexpr std::uint32_t BUCKET_RECORD_SIZE = 8 + 8 + 8; // data + cumulative + approx_ndv

  /* Header v2 field byte offsets. */
  enum HeaderV2Offset : std::uint32_t
  {
    HV2_MAGIC      = 0,
    HV2_VERSION    = 4,
    HV2_NMCV       = 8,
    HV2_NBUCKETS   = 12,
    HV2_STR_SIZE   = 16,
    HV2_TYPE       = 20,
    HV2_TOTAL_SIZE = 24,
    /* declared CHAR precision in characters; 0 = unknown (blobs collected before CBRD-27251
     * wrote this field -- it was HV2_RESERVED, always written 0 -- or a column whose type
     * carries no padding). The reader folds anything outside [0, DB_MAX_CHAR_PRECISION] to 0. */
    HV2_PRECISION  = 28,
    HV2_TOTAL_ROWS = 32,
    HV2_NULL_FREQ  = 40,
    HV2_NONMCV_NDV_RAW = 48,
    HEADER_V2_SIZE = 56
  };

  class HistogramReader
  {
    public:
      HistogramReader() = default;
      int create (HistogramReader &reader, std::string_view blob)
      {
	int error = reader.reset (blob);
	return error;
      }
      int reset (std::string_view blob);
      /* column DB type the blob's value slots were encoded with (HST2 header 'type') */
      DB_TYPE value_type () const
      {
	return static_cast<DB_TYPE> (type_);
      }
      /* declared precision of that column, in characters (HST2 header 'precision').
       * 0 when the blob predates CBRD-27251 or the column needs no padding: callers that
       * re-pad CHAR values must treat 0 as "do not pad", never as a width. */
      int value_precision () const
      {
	return precision_;
      }

      std::uint64_t bucket_count() const noexcept
      {
	return nb_;
      }
      std::uint64_t mcv_count() const noexcept
      {
	return nmcv_;
      }
      /* population rows incl nulls (from header) */
      std::int64_t total_rows()   const noexcept
      {
	return total_rows_hdr_;
      }
      /* nulls / total_rows (from header) */
      double null_frequency() const noexcept
      {
	return null_freq_;
      }
      /* population non-MCV non-null rows == cumulative of the last bucket */
      std::int64_t nonmcv_total_rows() const
      {
	return nb_ ? bucket_cumulative (nb_ - 1) : 0;
      }
      /* sum of bucket approx_ndv == population distinct non-MCV values == ndistinct - nmcv */
      std::int64_t nonmcv_distinct() const noexcept
      {
	compute_aggregates ();
	return nonmcv_distinct_;
      }
      /* the non-MCV distinct count an equality join divides by: the bucket NDVs as they were estimated, before
       * they were scaled to the column's NDV, when that sum is the smaller one.  Scaling a sum down undoes the
       * bucket estimates growing toward the row count for a column with a few rows a value in a large table
       * (CBRD-28765), and the join keeps it.  Scaling a sum up makes the NDV closer to the truth, but for a
       * foreign key whose rows crowd on the same parents in the tables it joins, the uniform estimate then
       * falls far below the rows the join returns (CBRD-29028), so the join keeps the estimate it had before.
       * An equality to a constant uses nonmcv_distinct (). */
      std::int64_t nonmcv_distinct_for_join () const noexcept
      {
	const std::int64_t scaled = nonmcv_distinct ();
	return (nonmcv_ndv_raw_ >= 1 && nonmcv_ndv_raw_ < scaled) ? nonmcv_ndv_raw_ : scaled;
      }
      /* the non-MCV distinct count weighted by frequency, for the row count of an equality join: R^2 / sum f(v)^2
       * over the non-MCV values (R = non-MCV rows), each bucket taken as uniform inside (its rows spread evenly
       * over its NDV).  A join of two columns whose rows crowd on the same values returns about sum f1(v) * f2(v)
       * rows, which the uniform count above puts far too low (CBRD-29029); this count keeps that weight.  When
       * every bucket holds the same rows a value it equals nonmcv_distinct_for_join () (Cauchy-Schwarz), and it is
       * never larger, so the selectivity only grows where the values are skewed.  The bucket NDVs are scaled by
       * the same ratio nonmcv_distinct_for_join () takes the sum down by. */
      double nonmcv_effective_distinct_for_join () const noexcept
      {
	const std::int64_t for_join = nonmcv_distinct_for_join ();
	const std::int64_t scaled = nonmcv_distinct ();
	const double rows = static_cast<double> (nonmcv_total_rows ());
	if (for_join <= 0 || scaled <= 0 || rows <= 0.0 || nonmcv_rows_sq_per_ndv_ <= 0.0)
	  {
	    return static_cast<double> (for_join);
	  }
	/* sum rows_b^2 / (ndv_b * ratio) == (sum rows_b^2 / ndv_b) / ratio */
	const double ratio = static_cast<double> (for_join) / static_cast<double> (scaled);
	const double effective = rows * rows * ratio / nonmcv_rows_sq_per_ndv_;
	if (effective < 1.0)
	  {
	    return 1.0;
	  }
	return effective < static_cast<double> (for_join) ? effective : static_cast<double> (for_join);
      }
      /* sum of MCV population frequencies (fraction of all rows) */
      double mcv_total_frequency() const noexcept
      {
	compute_aggregates ();
	return mcv_total_freq_;
      }

      std::int64_t bucket_cumulative (std::int32_t i) const;
      std::int64_t bucket_approx_ndv (std::uint32_t i) const;

      template<typename T>
      T bucket_hi (std::int32_t i) const;
      template<typename T>
      std::string bucket_hi_dump (std::uint32_t i) const;
      std::string bucket_hi_dump_with_type (std::uint32_t i, DB_TYPE attr_type) const;
      std::string mcv_hi_dump_with_type (std::uint32_t i, DB_TYPE attr_type) const;
      std::int64_t bucket_rows (std::uint32_t i) const;

      /* ---- MCV access ---- */
      double mcv_freq (std::uint32_t i) const;
      template<typename T>
      T mcv_hi (std::uint32_t i) const;
      /* binary search MCV (sorted ascending) for value; -1 if not present */
      template <typename T>
      int find_mcv (const T &value) const
      {
	int lo = 0;
	int hi = static_cast<int> (nmcv_) - 1;
	while (lo <= hi)
	  {
	    int mid = lo + (hi - lo) / 2;
	    T mid_val = mcv_hi<T> (static_cast<std::uint32_t> (mid));
	    if (mid_val == value)
	      {
		return mid;
	      }
	    if (mid_val < value)
	      {
		lo = mid + 1;
	      }
	    else
	      {
		hi = mid - 1;
	      }
	  }
	return -1;
      }

      template <typename T>
      int find_bucket (const T &value) const
      {
	if (nb_ == 0)
	  {
	    return -1;
	  }

	T max_val = bucket_hi<T> (nb_ - 1);
	if (value > max_val)
	  {
	    return nb_ - 1;
	  }

	int lo = 0;
	int hi = nb_ - 1;

	while (lo < hi)
	  {
	    int mid = lo + (hi - lo) / 2;
	    T hi_val = bucket_hi<T> (mid);

	    if (value <= hi_val)
	      {
		hi = mid;
	      }
	    else
	      {
		lo = mid + 1;
	      }
	  }

	return lo;

      }
    private:
      template<typename T>
      T get_value (const void *ptr) const;

      /* decode a value slot (numeric or string [len,off]) at an arbitrary record pointer */
      template<typename T>
      T value_from_ptr (const char *p) const;

      const char *bucket_rec (std::uint32_t i) const;
      const char *bucket_hi_value_ptr (std::uint32_t i) const;
      const char *mcv_rec (std::uint32_t i) const;

    private:
      std::string_view blob_{};
      std::string_view str_blob_{};
      const char *mcv_area_begin_    = nullptr;
      const char *bucket_area_begin_ = nullptr;
      const char *buckets_end_       = nullptr;

      std::uint32_t nmcv_ = 0;
      std::uint32_t nb_ = 0;
      std::uint32_t str_size_ = 0;
      std::uint32_t total_size_ = 0;

      std::uint32_t type_ = DB_TYPE_UNKNOWN;

      std::int32_t precision_ = 0;

      std::int64_t total_rows_hdr_   = 0;
      double       null_freq_        = 0.0;
      std::int64_t nonmcv_ndv_raw_   = 0;	/* header nonmcv_ndv_raw */
      /* computed on first use, not by reset (): a probe that needs neither (an equality that hits
       * an MCV, a range bound) does not pay a pass over every bucket and MCV */
      void compute_aggregates () const noexcept;
      mutable bool         aggregates_ready_ = false;
      mutable std::int64_t nonmcv_distinct_  = 0;   /* cached Σ bucket approx_ndv */
      mutable double       nonmcv_rows_sq_per_ndv_ = 0.0; /* cached Σ bucket rows^2 / approx_ndv */
      mutable double       mcv_total_freq_   = 0.0; /* cached Σ mcv freq */

  };

  /*
   * string_key_size_for_column () - trailing-space normalization contract for string histogram keys
   *   column_type(in) : DB_TYPE of the COLUMN the histogram describes (not the value's own type)
   *   s(in)           : value bytes (may be NULL)
   *   size(in)        : byte size of s
   *   return          : byte size to key on
   *
   * Shared by the sampler (server side: stored MCV/bucket values and HLL hashes) and the planner
   * probe (client side: constant keys), so both sides can only ever agree. Keyed on the column
   * type because heap CHAR values are padded to the column precision and SQL CHAR comparison
   * ignores trailing spaces -- the padding carries no information and is dropped. VARCHAR bytes
   * are kept verbatim: under the default ignore_trailing_space=no the executor compares them
   * exactly, so 'a' and 'a ' are distinct values and must stay distinct MCVs. The value's own
   * type must NOT decide this: the type checker leaves a CHAR literal compared to a VARCHAR
   * column as CHAR, so a probe keyed on the literal's type would strip what the sampler kept
   * (CBRD-27251).
   */
  inline int
  string_key_size_for_column (DB_TYPE column_type, const char *s, int size)
  {
    if (column_type == DB_TYPE_CHAR && s != NULL)
      {
	while (size > 0 && s[size - 1] == ' ')
	  {
	    size--;
	  }
      }
    return size;
  }

} // namespace hist

#endif // _HISTOGRAM_READER_HPP_