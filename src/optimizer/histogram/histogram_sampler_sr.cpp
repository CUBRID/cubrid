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
 * histogram_sampler_sr.cpp - server-side histogram collection by full-scan reservoir sampling
 *
 *  One server request runs a single full heap scan of the class: it draws a fixed-size
 *  uniform reservoir sample of the target attribute's non-null values (Algorithm R),
 *  counts NULLs and total rows exactly, then builds the histogram blob from the sample.
 */

#include "config.h"


#include "histogram_sampler_sr.hpp"

#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#if !defined (WINDOWS)
#include <sys/mman.h>
#endif /* !WINDOWS */

#include "dbtype.h"
#include "error_manager.h"
#include "heap_file.h"
#include "histogram_bucketizer.hpp"
#if defined (SERVER_MODE)
#include "session.h"
#endif
#include "histogram_builder.hpp"
#include "log_impl.h"
#include "numeric_opfunc.h"
#include "object_representation.h"
#include "partition_sr.h"
#include "hyperloglog.hpp"
#include "reservoir_sampler.hpp"
#include "statistics.h"
#include "bit.h"
#include "error_code.h"
#include "file_manager.h"
#include "ftab_set.hpp"
#include "page_buffer.h"
#include "slotted_page.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "work_memory.h"
#include "memory_segment.h"
#include "memory_private_allocator.hpp"
#include <atomic>
#if defined (SERVER_MODE)
#include "px_parallel.hpp"
#include "px_worker_manager.hpp"
#include "thread_entry_task.hpp"
#include "thread_manager.hpp"
#endif /* SERVER_MODE */
#include "alloc_error.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* Row-based reservoir capacity, used when the caller does not specify a sample size.
 * Sized proportionally to the bucket count (300 rows per bucket,
 * from the Chaudhuri-Motwani-Narasayya equi-depth error bound) and clamped to a sane
 * row range. NOTE: this is a number of ROWS (values), not pages. */
#define HISTOGRAM_SAMPLE_ROWS_PER_BUCKET 300
#define HISTOGRAM_MIN_SAMPLE_ROWS 10000
#define HISTOGRAM_MAX_SAMPLE_ROWS 300000
#define HISTOGRAM_COLLECT_MEM_BUDGET (256LL * 1024 * 1024)	/* cap for HLLs + reservoirs across all workers */
#define HISTOGRAM_SAMPLE_ELEM_BYTES 32	/* reservoir bytes per kept numeric value (8B payload + bookkeeping) */
/* A kept string value costs its view (16B) plus its bytes; budgeting strings at the numeric rate understated a
 * 200B varchar column by 6x+ and let wide varchar tables blow through the memory budget. */
#define HISTOGRAM_SAMPLE_STR_ELEM_BYTES 160
/* A string (or bit string) value whose key is longer than this many bytes is not kept in the sample. A column
 * keeps up to the reservoir capacity of values (90,000 at the default 300 buckets), so an unbounded value size let
 * long text columns take hundreds of megabytes per UPDATE STATISTICS; this bounds a column's sample by the value
 * count. Such a value still counts as a non-null row and in the NDV, and the histogram is built from the other
 * values (CBRD-29137). */
#define HISTOGRAM_MAX_SAMPLE_VALUE_BYTES 1024

/* Per-class set of per-column HLL sketches (see histogram_sampler_sr.hpp). One entry per column
 * the NDV scan could measure; columns of unsupported types have no entry. */
struct stats_ndv_sketch_set
{
  struct column
  {
    ATTR_ID id;
    INT64 non_null_rows;	/* exact non-null row count behind the sketch */
    cubsampling::hyperloglog hll;

    column (cubmem::heap_id hid, ATTR_ID i, INT64 nn, const cubsampling::hyperloglog &src)
      : id (i)
      , non_null_rows (nn)
      , hll (hid, src)
    {
    }
  };

  HL_HEAPID m_heap_id;
  cubmem::vector<column> cols;

  explicit stats_ndv_sketch_set (HL_HEAPID hid)
    : m_heap_id (hid)
    , cols (cubmem::heap_id (hid))
  {
  }
};

namespace
{
  /*
   * attrinfo_value_at () - the value of the c-th requested attribute of the row heap_attrinfo_read_dbvalues () read
   *   return: the value, or what heap_attrinfo_access () returns for attrid
   *   attr_info(in): started with the requested attribute ids
   *   c(in): position of the attribute in the requested ids
   *   attrid(in): the c-th requested attribute id
   *
   * Note: heap_attrinfo_start () fills values[] in the order of the requested ids, and the recache that follows a
   *       class representation change keeps that order, so values[c] is the c-th attribute. heap_attrinfo_access ()
   *       looks the id up from the start of values[] for each column of each row, which is half the column count
   *       squared per row (CBRD-28750). Anything else (a position past the values, another id there, a value not
   *       read) takes heap_attrinfo_access () and its error.
   */
  DB_VALUE *
  attrinfo_value_at (HEAP_CACHE_ATTRINFO *attr_info, int c, ATTR_ID attrid)
  {
    if (c >= 0 && c < attr_info->num_values)
      {
	HEAP_ATTRVALUE *value = &attr_info->values[c];
	if (value->attrid == attrid && value->state != HEAP_UNINIT_ATTRVALUE)
	  {
	    return &value->dbvalue;
	  }
      }
    return heap_attrinfo_access (attrid, attr_info);
  }

  /* value category derived from the attribute domain type */
  enum class value_category
  {
    unsupported,
    integer,			/* -> std::int64_t */
    real,			/* -> double */
    string,			/* -> std::string  (char/varchar + bit/varbit raw bytes) */
    datetime			/* -> std::uint64_t (date/time family, client u64 key encoding) */
  };

  value_category
  category_of (DB_TYPE type)
  {
    switch (type)
      {
      case DB_TYPE_SHORT:
      case DB_TYPE_INTEGER:
      case DB_TYPE_BIGINT:
      case DB_TYPE_ENUMERATION:	/* sampled as its member index (SHORT) */
	return value_category::integer;
      case DB_TYPE_FLOAT:
      case DB_TYPE_DOUBLE:
      case DB_TYPE_MONETARY:	/* sampled as its amount; the currency unit is per-column in practice */
      case DB_TYPE_NUMERIC:
	/* NUMERIC histogram values (MCV/bucket endpoints) are collected as double, so precision
	 * beyond ~16 significant digits (2^53) is lost and adjacent NUMERIC values can merge into
	 * one endpoint. NDV is unaffected (it hashes the exact coefficient bytes + scale, see
	 * hll_hash_numeric_exact); only the histogram value approximation is double. */
	return value_category::real;
      case DB_TYPE_CHAR:
      case DB_TYPE_VARCHAR:	/* == DB_TYPE_STRING */
      case DB_TYPE_BIT:
      case DB_TYPE_VARBIT:
	return value_category::string;
      case DB_TYPE_TIME:
      case DB_TYPE_DATE:
      case DB_TYPE_TIMESTAMP:
      case DB_TYPE_TIMESTAMPLTZ:
      case DB_TYPE_TIMESTAMPTZ:
      case DB_TYPE_DATETIME:
      case DB_TYPE_DATETIMELTZ:
      case DB_TYPE_DATETIMETZ:
	return value_category::datetime;
      case DB_TYPE_OBJECT:	/* attribute declared type; the server-side value arrives as DB_TYPE_OID */
      case DB_TYPE_OID:
	/* an OID (volid, pageid, slotid) packs exactly into the category's u64 key, giving object
	 * columns (e.g. the catalog classes' *_of references) an exact NDV. NDV only: the client's
	 * is_histogrammable_type ()/histogram_key_kind_for_type () exclude object, so histograms
	 * are never requested nor probed for these columns. */
	return value_category::datetime;
      default:
	return value_category::unsupported;
      }
  }

#if defined (SERVER_MODE)
  template <typename T>
  using hist_vec = cubmem::vector<T>;
  using hist_blob_buf = hist_vec<char>;

  /* Scoped query context for histogram build/grouping buffers so sample-sized vectors never hit
   * cpp_runtime (>= 1 MiB abort) and stay exempt from work_memory_limit (matching sample_memory). */
  class hist_qctx_scope
  {
    public:
      explicit hist_qctx_scope (THREAD_ENTRY *thread_p)
	: m_qctx (create_qctx (thread_p))
      {
	if (m_qctx != NULL)
	  {
	    workmem_heap_set_no_abort (workmem_qctx_to_heap_id (m_qctx));
	    workmem_qctx_attach (m_qctx);
	  }
      }

      static workmem_query_ctx_t *create_qctx (THREAD_ENTRY *thread_p)
      {
	SESSION_ID sid = DB_EMPTY_SESSION;
	(void) session_get_session_id (thread_p, &sid);
	return (sid != DB_EMPTY_SESSION)
	       ? workmem_qctx_create_with_session_account (LOG_FIND_THREAD_TRAN_INDEX (thread_p), sid)
	       : workmem_qctx_create_with_account (LOG_FIND_THREAD_TRAN_INDEX (thread_p));
      }

      ~hist_qctx_scope ()
      {
	if (m_qctx != NULL)
	  {
	    workmem_qctx_detach (m_qctx);
	    workmem_qctx_destroy (m_qctx, false);
	  }
      }

      hist_qctx_scope (const hist_qctx_scope &) = delete;
      hist_qctx_scope &operator= (const hist_qctx_scope &) = delete;

      workmem_query_ctx_t *qctx () const noexcept
      {
	return m_qctx;
      }

      cubmem::heap_id heap_id () const noexcept
      {
	return (m_qctx != NULL) ? cubmem::heap_id (workmem_qctx_to_heap_id (m_qctx))
	       : shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR);
      }

    private:
      workmem_query_ctx_t *m_qctx;
  };
#else
  template <typename T>
  using hist_vec = cubmem::vector<T>;
  using hist_blob_buf = hist_vec<char>;

  class hist_qctx_scope
  {
    public:
      explicit hist_qctx_scope (THREAD_ENTRY *)
      {
      }

      workmem_query_ctx_t *qctx () const noexcept
      {
	return NULL;
      }

      cubmem::heap_id heap_id () const noexcept
      {
	return cubmem::heap_id ((UINTPTR) 0);
      }
  };
#endif

  /* group a sorted-able sample into distinct (value, count) pairs.
   * The sample is consumed: the first value of each group is moved into the result and `samples` is left empty.
   * A sampled string keeps its full length, so a copy of the values would double the memory of a wide string
   * column (CBRD-29129). */
  template <typename T>
  hist_vec<std::pair<T, std::int64_t>>
				    group_counts (cubsampling::sample_vector<T> &samples, cubmem::heap_id qctx_hid)
  {
    hist_vec<std::pair<T, std::int64_t>> vc (qctx_hid);
    if (samples.empty ())
      {
	return vc;
      }
    std::sort (samples.begin (), samples.end ());
    const std::size_t n = samples.size ();
    for (std::size_t first = 0, next; first < n; first = next)
      {
	/* find the end of the group before its first value is moved out */
	next = first + 1;
	while (next < n && samples[next] == samples[first])
	  {
	    next++;
	  }
	vc.emplace_back (std::move (samples[first]), (std::int64_t) (next - first));
      }
    cubsampling::sample_vector<T> (samples.get_allocator ()).swap (samples);
    return vc;
  }

  /* the sample rows that stand for the non-null values left out of the sample for their size
   * (HISTOGRAM_MAX_SAMPLE_VALUE_BYTES), at the scale of a sample of total_sample kept values.
   *   wide_frac : fraction of the scanned non-null values that were left out */
  static std::int64_t
  too_wide_sample_rows (std::int64_t total_sample, double wide_frac)
  {
    if (wide_frac <= 0.0 || wide_frac >= 1.0)
      {
	return 0;
      }
    return (std::int64_t) ((double) total_sample * wide_frac / (1.0 - wide_frac) + 0.5);
  }

  /* estimate population NDV (non-null) from a sample's grouped stats.
   *   total_sample : non-null values examined in the sample
   *   d_total      : distinct values in the sample
   *   f1_total     : distinct values that appear exactly once (singletons)
   *   n_nn         : exact population non-null rows (from the full reservoir scan)
   *   wide_frac    : fraction of the non-null values left out of the sample for their size; they are taken
   *                  as all distinct, each a value seen once */
  static INT64
  estimate_ndv_from_grouped (std::int64_t total_sample, std::int64_t d_total, std::int64_t f1_total,
			     std::int64_t n_nn, double wide_frac = 0.0)
  {
    if (wide_frac > 0.0)
      {
	if (total_sample <= 0)
	  {
	    return n_nn;	/* every non-null value was left out: all distinct */
	  }
	const std::int64_t wide_sample = too_wide_sample_rows (total_sample, wide_frac);
	total_sample += wide_sample;
	d_total += wide_sample;
	f1_total += wide_sample;
      }
    INT64 d_pop = d_total;
    if (total_sample > 0 && d_total > 0)
      {
	STATS_NDV_SAMPLE_INPUT in;
	in.sample_rows = total_sample;
	in.sample_nulls = 0;
	in.sample_distinct = d_total;
	in.sample_singleton = f1_total;
	in.sampling_weight = 1;
	in.total_nn_rows = n_nn;
	d_pop = stats_estimate_ndv_from_sample (&in);
      }
    return d_pop;
  }

  /* group a typed sample and estimate its population NDV (non-null). n_nn = exact population
   * non-null rows. Used by the NDV-only collection path. Consumes the sample (see group_counts ()). */
  template <typename T>
  static INT64
  estimate_ndv_from_samples (cubsampling::sample_vector<T> &samples, std::int64_t n_nn, double wide_frac,
			     cubmem::heap_id qctx_hid)
  {
    hist_vec<std::pair<T, std::int64_t>> vc = group_counts (samples, qctx_hid);
    std::int64_t total_sample = 0, f1_total = 0;
    for (const auto &p : vc)
      {
	total_sample += p.second;
	if (p.second == 1)
	  {
	    f1_total++;
	  }
      }
    return estimate_ndv_from_grouped (total_sample, (std::int64_t) vc.size (), f1_total, n_nn, wide_frac);
  }

  /* build the histogram blob (format v2) from a typed sample.
   *   n_total   : population rows incl nulls
   *   n_nn      : population non-null rows (exact, from the full reservoir scan)
   *   wide_frac : fraction of the non-null values left out of the sample for their size. They count in the MCV
   *               denominators (no MCV can be one of them) and are spread over the buckets with the other non-MCV
   *               values, so MCVs and buckets still sum to n_nn. When every sampled value is an MCV there is no
   *               bucket for them: their rows stay in the rest of the column outside the MCVs, which an equality
   *               shares over the non-MCV distinct values and a ">" or ">=" range counts as above every bucket
   * MCVs are selected by the analyze_mcv_list criterion and stored in their own blob
   * section with population frequencies; the remaining values form the equi-depth buckets.
   * Consumes the sample (see group_counts ()): the values are moved from one list to the next, never copied. */
  template <typename T>
  char *
  build_blob (THREAD_ENTRY *thread_p, cubsampling::sample_vector<T> &samples, DB_TYPE attr_type, int attr_precision,
	      int max_buckets, std::int64_t n_total, std::int64_t n_nn, double wide_frac, int *blob_length,
	      cubmem::heap_id qctx_hid, INT64 *out_ndv = NULL, INT64 ndv_hint = -1)
  {
    hist_vec<std::pair<T, std::int64_t>> vc = group_counts (samples, qctx_hid);
    std::int64_t total_sample = 0;
    std::int64_t f1_total = 0;
    for (const auto &p : vc)
      {
	total_sample += p.second;
	if (p.second == 1)
	  {
	    f1_total++;
	  }
      }
    const std::int64_t d_total = (std::int64_t) vc.size ();
    /* the sample with the left-out values put back at its scale: what the MCV frequencies are fractions of */
    const std::int64_t mcv_sample_rows = total_sample + too_wide_sample_rows (total_sample, wide_frac);

    /* population NDV: prefer the caller's HyperLogLog estimate (frequency-blind, skew-safe),
     * clamped to [sample distinct, non-null rows]; otherwise fall back to the sample estimator. */
    INT64 d_pop;
    if (ndv_hint >= 0)
      {
	d_pop = ndv_hint;
	if (d_pop < d_total)
	  {
	    d_pop = d_total;
	  }
	if (n_nn > 0 && d_pop > n_nn)
	  {
	    d_pop = n_nn;
	  }
      }
    else
      {
	d_pop = estimate_ndv_from_grouped (total_sample, d_total, f1_total, n_nn, wide_frac);
      }

    /* surface the population NDV so the histogram scan can feed it to update-statistics
     * (reuse the same scan instead of a second NDV full scan) */
    if (out_ndv != NULL)
      {
	*out_ndv = d_pop;
      }

    /* ---- MCV selection (analyze_mcv_list) ----
     * candidates = top-`mcv_cap` distinct values by sample count (ties: smaller value).
     * analyze_mcv_list decides how many of those leading candidates genuinely qualify. */
    const std::size_t ncand = vc.size ();
    hist_vec<std::size_t> order (qctx_hid, ncand);
    for (std::size_t i = 0; i < ncand; i++)
      {
	order[i] = i;
      }
    int mcv_cap = max_buckets;
    if (mcv_cap < 0)
      {
	mcv_cap = 0;
      }
    if (static_cast<std::size_t> (mcv_cap) > ncand)
      {
	mcv_cap = static_cast<int> (ncand);
      }
    std::partial_sort (order.begin (), order.begin () + mcv_cap, order.end (),
		       [&vc] (std::size_t a, std::size_t b)
    {
      if (vc[a].second != vc[b].second)
	{
	  return vc[a].second > vc[b].second;
	}
      return vc[a].first < vc[b].first;
    });

    int num_mcv = 0;
    if (mcv_cap > 0)
      {
	hist_vec<INT64> cand_counts (qctx_hid, mcv_cap);
	for (int i = 0; i < mcv_cap; i++)
	  {
	    cand_counts[i] = vc[order[i]].second;
	  }
	num_mcv = stats_analyze_mcv_list (cand_counts.data (), mcv_cap, (double) d_pop, 0.0, mcv_sample_rows,
					  (double) n_nn);
      }

    hist_vec<bool> is_mcv (qctx_hid, ncand, false);
    for (int i = 0; i < num_mcv; i++)
      {
	is_mcv[order[i]] = true;
      }

    /* MCVs sorted ascending by value (builder requires ascending for binary search) */
    hist_vec<std::pair<T, std::int64_t>> mcvs (qctx_hid);
    mcvs.reserve (num_mcv);
    for (int i = 0; i < num_mcv; i++)
      {
	mcvs.push_back (std::move (vc[order[i]]));
      }
    std::sort (mcvs.begin (), mcvs.end (),
	       [] (const std::pair<T, std::int64_t> &a, const std::pair<T, std::int64_t> &b)
    {
      return a.first < b.first;
    });

    /* non-MCV values -> equi-depth histogram */
    hist_vec<std::pair<T, std::int64_t>> nonmcv (qctx_hid);
    nonmcv.reserve (ncand - num_mcv);
    for (std::size_t i = 0; i < ncand; i++)
      {
	if (!is_mcv[i])
	  {
	    nonmcv.push_back (std::move (vc[i]));
	  }
      }
    auto buckets = hist::bucketize_sample (std::move (nonmcv), max_buckets);

    /* scaling sample -> population. The buckets also carry the values left out of the sample: what the MCVs
     * leave of n_nn is shared over the non-MCV sample rows */
    double scale_nn = (total_sample > 0) ? (double) n_nn / (double) total_sample : 1.0;
    if (mcv_sample_rows > total_sample)
      {
	std::int64_t mcv_rows = 0;
	for (const auto &m : mcvs)
	  {
	    mcv_rows += m.second;
	  }
	if (total_sample > mcv_rows)
	  {
	    const double mcv_pop = (double) n_nn * (double) mcv_rows / (double) mcv_sample_rows;
	    scale_nn = ((double) n_nn - mcv_pop) / (double) (total_sample - mcv_rows);
	  }
      }

    hist::HistogramBuilder builder (qctx_hid);

    /* MCV freq = (within-non-null sample fraction) * (population non-null fraction) */
    for (const auto &m : mcvs)
      {
	double freq = 0.0;
	if (total_sample > 0 && n_total > 0)
	  {
	    freq = ((double) m.second / (double) mcv_sample_rows) * ((double) n_nn / (double) n_total);
	  }
	builder.add_mcv (m.first, freq);
      }

    /* buckets: scale cumulative rows to the population; estimate each bucket's NDV independently
     * from its own sample (distinct d, singletons f1) and its population rows (DUj / f1-based
     * estimator), instead of scaling the sample distinct by a global ratio. */
    /* The estimate of one bucket comes from the few hundred sample rows that fell into it.  When the bucket holds far
     * more rows than that, a value with a handful of rows (a foreign key) is seldom drawn twice, every sample row
     * looks like a singleton, and the estimator returns the rows of the bucket: the sum over the buckets then
     * grows toward the row count as the table grows (CBRD-28765: l_orderkey, 4 rows a value, summed to 2.1 times
     * the column's NDV at 60 million rows and 3.7 times at 600 million).  The NDV of the whole column (d_pop) is
     * estimated from every row scanned (HLL) or from the whole sample, hundreds of times the rows a bucket has,
     * so the bucket estimates only share it out: each is scaled by the ratio of the distinct values left to the
     * buckets (d_pop less the MCVs) to their sum. */
    const std::size_t n_buckets = buckets.size ();
    hist_vec<std::int64_t> bucket_ndv (qctx_hid, n_buckets);
    hist_vec<double> bucket_lo (qctx_hid, n_buckets), bucket_hi (qctx_hid, n_buckets);
    double bucket_ndv_sum = 0.0;
    /* the bucket NDVs as estimated, each no more than its rows: an equality join divides by this sum when it is
     * smaller than the scaled one (HistogramReader::nonmcv_distinct_for_join ()) */
    std::int64_t bucket_ndv_raw_sum = 0;
    for (std::size_t i = 0; i < n_buckets; i++)
      {
	const hist::sample_bucket<T> &b = buckets[i];
	const std::int64_t bucket_pop_rows = (std::int64_t) ((double) b.rows_in_bucket * scale_nn + 0.5);

	bucket_ndv[i] = estimate_ndv_from_grouped (b.rows_in_bucket, b.approx_ndv, b.f1, bucket_pop_rows);
	if (bucket_ndv[i] < 1)
	  {
	    bucket_ndv[i] = 1;
	  }
	bucket_ndv_sum += (double) bucket_ndv[i];
	bucket_ndv_raw_sum += (bucket_pop_rows >= 1 && bucket_ndv[i] > bucket_pop_rows) ? bucket_pop_rows : bucket_ndv[i];
	/* a bucket has at least the distinct values its sample saw, and no more than its rows */
	bucket_lo[i] = (double) std::max<std::int64_t> (b.approx_ndv, 1);
	bucket_hi[i] = (bucket_pop_rows >= 1) ? (double) std::max<std::int64_t> (bucket_pop_rows, b.approx_ndv) : -1.0;
      }
    /* d_pop is itself an estimate: the HLL sketch has a relative standard error of 1.04 / sqrt (M), 0.81% with
     * its 16384 registers.  A sum within three times that of the target is not evidence of a wrong sum (a unique
     * column sums to its row count exactly while the sketch is off by a fraction of a percent), so the buckets
     * are left as they are. */
    const double bucket_ndv_tolerance = 3.0 * 1.04 / 128.0;	/* 128 = sqrt (cubsampling::hyperloglog::M) */
    static_assert (cubsampling::hyperloglog::M == (std::size_t) 128 * 128, "tolerance assumes 16384 registers");
    const double bucket_ndv_target = (double) d_pop - (double) num_mcv;
    double bucket_ndv_scale = 1.0;
    if (bucket_ndv_sum > 0.0 && bucket_ndv_target >= 1.0)
      {
	const double ratio = bucket_ndv_sum / bucket_ndv_target;

	if (ratio > 1.0 + bucket_ndv_tolerance || ratio < 1.0 - bucket_ndv_tolerance)
	  {
	    bucket_ndv_scale = bucket_ndv_target / bucket_ndv_sum;
	  }
      }

    /* share the target out: a bucket whose scaled estimate falls below its floor or above its rows takes that bound,
     * and what is left of the target goes to the other buckets in proportion to their estimates. Raising a bucket
     * to its floor after one common scale would bring the sum over the target again */
    hist_vec<double> bucket_share (qctx_hid, n_buckets);
    for (std::size_t i = 0; i < n_buckets; i++)
      {
	bucket_share[i] = (double) bucket_ndv[i];
      }
    if (bucket_ndv_scale != 1.0)
      {
	hist_vec<char> bound (qctx_hid, n_buckets, 0);

	for (std::size_t pass = 0; pass <= n_buckets; pass++)
	  {
	    double free_est = 0.0, bound_sum = 0.0;
	    for (std::size_t i = 0; i < n_buckets; i++)
	      {
		if (bound[i])
		  {
		    bound_sum += bucket_share[i];
		  }
		else
		  {
		    free_est += (double) bucket_ndv[i];
		  }
	      }
	    double scale = (free_est > 0.0) ? (bucket_ndv_target - bound_sum) / free_est : 0.0;
	    if (scale < 0.0)
	      {
		scale = 0.0;
	      }

	    bool newly_bound = false;
	    for (std::size_t i = 0; i < n_buckets; i++)
	      {
		if (bound[i])
		  {
		    continue;
		  }
		const double v = (double) bucket_ndv[i] * scale;
		if (v < bucket_lo[i])
		  {
		    bucket_share[i] = bucket_lo[i];
		    bound[i] = 1;
		    newly_bound = true;
		  }
		else if (bucket_hi[i] >= 1.0 && v > bucket_hi[i])
		  {
		    bucket_share[i] = bucket_hi[i];
		    bound[i] = 1;
		    newly_bound = true;
		  }
		else
		  {
		    bucket_share[i] = v;
		  }
	      }
	    if (!newly_bound)
	      {
		break;
	      }
	  }
      }

    for (std::size_t i = 0; i < n_buckets; i++)
      {
	const hist::sample_bucket<T> &b = buckets[i];
	std::int64_t pop_cum = (std::int64_t) ((double) b.cumulative * scale_nn + 0.5);
	std::int64_t bucket_pop_rows = (std::int64_t) ((double) b.rows_in_bucket * scale_nn + 0.5);
	std::int64_t ndv = (std::int64_t) (bucket_share[i] + 0.5);
	if (ndv < (std::int64_t) b.approx_ndv)
	  {
	    ndv = (std::int64_t) b.approx_ndv;	/* at least the distinct values the sample saw in the bucket */
	  }
	if (pop_cum < 0)
	  {
	    pop_cum = 0;
	  }
	if (ndv < 1)
	  {
	    ndv = 1;
	  }
	if (bucket_pop_rows >= 1 && ndv > bucket_pop_rows)
	  {
	    ndv = bucket_pop_rows;	/* distinct cannot exceed rows in the bucket */
	  }
	builder.add (b.endpoint, pop_cum, ndv);
      }

    if (n_buckets == 0 && mcv_sample_rows > total_sample)
      {
	/* every sampled value is an MCV and the rest of the column is the values left out of the sample: no bucket
	 * holds their distinct count, so the header carries it, or an equality to one of them would divide the rest
	 * by no value at all (HistogramReader::nonmcv_distinct ()) */
	bucket_ndv_raw_sum = std::max<std::int64_t> ((std::int64_t) d_pop - num_mcv, 1);
      }
    builder.set_nonmcv_ndv_raw (bucket_ndv_raw_sum);

    const double null_frequency = (n_total > 0) ? (double) (n_total - n_nn) / (double) n_total : 0.0;
    return builder.build (thread_p, attr_type, n_total, null_frequency, attr_precision, blob_length);
  }

  /* Exact, equality-preserving HLL hash of a NUMERIC value: raw coefficient bytes plus scale.
   * Coercing to double first would merge distinct high-precision values that are not separately
   * representable as double (adjacent integers above 2^53, scale-sensitive decimals) and
   * undercount NDV. Shared by the serial NDV scan and the parallel collectors so their sketches
   * stay merge-compatible. */
  bool
  hll_hash_numeric_exact (const DB_VALUE *v, std::uint64_t &h)
  {
    DB_C_NUMERIC nbuf = db_get_numeric (v);
    if (nbuf == NULL)
      {
	return false;
      }
    const int nscale = db_get_numeric_scale (v, NULL);
    char key[DB_NUMERIC_BUF_SIZE + sizeof (nscale)];
    std::memcpy (key, nbuf, DB_NUMERIC_BUF_SIZE);
    std::memcpy (key + DB_NUMERIC_BUF_SIZE, &nscale, sizeof (nscale));
    h = cubsampling::hll_hash_bytes (key, sizeof (key));
    return true;
  }

  /* The work memory of one collection. What is granted decides how many workers may sample (reserve_and_split ()), so a
   * server short of memory collects with fewer; one set of samples is always granted. The bytes belong to no account:
   * UPDATE STATISTICS is no query, and is never chosen to stop for its memory. */
  class sample_memory
  {
    public:
      sample_memory ()
	: m_area ()
      {
      }
      ~sample_memory ()
      {
	release ();
      }
      sample_memory (const sample_memory &) = delete;
      sample_memory &operator= (const sample_memory &) = delete;

      /* bytes granted, set_bytes at least; the caller tells the part it uses with keep () */
      std::int64_t reserve (std::int64_t set_bytes, std::int64_t max_bytes)
      {
	release ();
	return (std::int64_t) workmem_area_acquire (&m_area, false, true, (std::size_t) set_bytes,
	       (std::size_t) max_bytes, NULL);
      }
      void keep (std::int64_t bytes)
      {
	(void) workmem_area_set_used (&m_area, (std::size_t) bytes);
	workmem_area_finish_growth (&m_area);
      }
      void release ()
      {
	workmem_area_release (&m_area);
      }

    private:
      workmem_area_t m_area;
  };

  /* bytes of one set of samples: a HLL sketch of 16 KiB and a row reservoir per column */
  static std::int64_t
  sample_set_bytes (const DB_TYPE *attr_types, int attr_cnt, int sample_rows_target)
  {
    std::int64_t elem_bytes = 0;
    for (int a = 0; a < attr_cnt; a++)
      {
	const DB_TYPE t = attr_types[a];
	elem_bytes += ((t == DB_TYPE_STRING || t == DB_TYPE_CHAR || t == DB_TYPE_BIT || t == DB_TYPE_VARBIT)
		       ? HISTOGRAM_SAMPLE_STR_ELEM_BYTES : HISTOGRAM_SAMPLE_ELEM_BYTES);
      }
    return (std::int64_t) MAX (attr_cnt, 1) * (16 * 1024) + MAX (sample_rows_target, 0) * elem_bytes;
  }

  /* The reservoir of one column; the values of a string column are views of bytes kept here.
   *
   * The scan workers keep the values and another thread frees them. Allocated one by one they would stay in the malloc
   * arenas of the workers after every collection, so the bytes come in blocks mapped from the system, which are unmapped
   * with the sample. No block is refused for work_memory_limit: the sample of a wide table can be larger than the
   * limit, and UPDATE STATISTICS must not fail for it. sample_memory reserves what a collection is expected to hold. */
  template <typename T>
  class sample_reservoir : public cubsampling::reservoir_sampler<T>
  {
    public:
      using cubsampling::reservoir_sampler<T>::reservoir_sampler;

      void take_bytes (sample_reservoir &)
      {
      }
  };

  template <>
  class sample_reservoir<std::string_view> : public cubsampling::reservoir_sampler<std::string_view>
  {
    public:
      sample_reservoir (std::size_t capacity, cubmem::heap_id heap_id,
			std::uint64_t seed = cubsampling::RESERVOIR_DEFAULT_SEED)
	: cubsampling::reservoir_sampler<std::string_view> (capacity, heap_id, seed)
	, m_heap_id (heap_id)
	, m_blocks (heap_id)
      {
      }

      sample_reservoir (const sample_reservoir &) = delete;
      sample_reservoir &operator= (const sample_reservoir &) = delete;

      ~sample_reservoir ()
      {
	unmap_blocks (m_blocks, m_heap_id);
      }

      /* copy the value and write it to the slot returned by consider () */
      void store (int slot, std::string_view value)
      {
	if (static_cast<std::size_t> (slot) < size ())
	  {
	    m_live_bytes -= samples ()[slot].size ();
	    samples ()[slot] = std::string_view ();
	    if (m_kept_bytes > 2 * m_live_bytes + BLOCK_SIZE)
	      {
		drop_replaced ();
	      }
	  }
	reservoir_sampler::store (slot, keep (value));
	m_live_bytes += value.size ();
      }

      /* take over the bytes behind the values of another reservoir of the column */
      void take_bytes (sample_reservoir &other)
      {
	m_blocks.insert (m_blocks.end (), other.m_blocks.begin (), other.m_blocks.end ());
	other.m_blocks.clear ();
	other.m_free_bytes = 0;
	m_free_bytes = 0;	/* the last block is no longer the one being filled */
      }

    private:
      static constexpr std::size_t BLOCK_SIZE = 256 * 1024;

      cubmem::heap_id m_heap_id;
      cubmem::vector<std::pair<char *, std::size_t>> m_blocks;	/* address, size */
      char *m_free = NULL;		/* unused rest of the last block */
      std::size_t m_free_bytes = 0;
      std::size_t m_kept_bytes = 0;	/* bytes copied into the blocks */
      std::size_t m_live_bytes = 0;	/* bytes of the values still in the sample */

      static void unmap_blocks (cubmem::vector<std::pair<char *, std::size_t>> &blocks, cubmem::heap_id heap_id)
      {
	for (const auto &block : blocks)
	  {
#if !defined (WINDOWS)
	    (void) munmap (block.first, block.second);
#else
	    (void) memseg_free (heap_id, block.first);
#endif
	  }
#if defined (WINDOWS)
	(void) heap_id;
#else
	(void) heap_id;
#endif
	blocks.clear ();
      }

      std::string_view keep (std::string_view value)
      {
	if (value.size () > m_free_bytes)
	  {
	    const std::size_t size = std::max (value.size (), BLOCK_SIZE);
	    m_blocks.emplace_back ((char *) NULL, size);	/* first, so that no block is lost when the list cannot grow */
#if !defined (WINDOWS)
	    void *block = mmap (NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	    if (block == MAP_FAILED)
	      {
		m_blocks.pop_back ();
		throw std::bad_alloc ();
	      }
#else
	    void *block = memseg_alloc (m_heap_id, size);
	    if (block == NULL)
	      {
		m_blocks.pop_back ();
		throw std::bad_alloc ();
	      }
#endif
	    m_free = m_blocks.back ().first = (char *) block;
	    m_free_bytes = size;
	  }
	if (value.empty ())
	  {
	    return std::string_view ();
	  }
	std::memcpy (m_free, value.data (), value.size ());
	const std::string_view kept (m_free, value.size ());
	m_free += value.size ();
	m_free_bytes -= value.size ();
	m_kept_bytes += value.size ();
	return kept;
      }

      /* copy the values still in the sample to new blocks: a value replaced in the sample leaves its bytes behind */
      void drop_replaced ()
      {
	cubmem::vector<std::pair<char *, std::size_t>> old_blocks (m_heap_id);
	old_blocks.swap (m_blocks);
	m_free_bytes = 0;
	m_kept_bytes = 0;
	try
	  {
	    for (std::string_view &value : samples ())
	      {
		value = keep (value);
	      }
	  }
	catch (const std::bad_alloc &)
	  {
	    unmap_blocks (old_blocks, m_heap_id);	/* the caller gives the sample up */
	    throw;
	  }
	unmap_blocks (old_blocks, m_heap_id);
      }
  };

  /* Offer the target attribute's value to the matching reservoir. Returns false when the value
   * is not samplable (NULL / wrong type) so the caller counts it as null. Uses decide-then-extract:
   * the reservoir decides keep/drop from the running count alone (no value needed), so the value is
   * only materialized when it is actually kept -- this skips a per-row string copy for
   * the values dropped once the reservoir is full (the vast majority). When `hll` is given, every
   * non-null value is hashed into it (frequency-blind NDV; cheap, no allocation).
   *
   * HLL hashing here MUST stay in lockstep with ndv_hll_hash () (the serial NDV scan): partition
   * sketches from the serial and parallel paths are merged together by
   * stats_update_partitioned_statistics (), so the same value must set the same HLL register
   * regardless of which path scanned the partition. */
  /* A string value longer than HISTOGRAM_MAX_SAMPLE_VALUE_BYTES is hashed into `hll` like any other but not offered
   * to the reservoir: it is counted in *too_wide_rows instead, and extract () still returns true (non-null). */
  template <typename T>
  bool extract (const DB_VALUE *v, sample_reservoir<T> &rs, cubsampling::hyperloglog *hll,
		std::int64_t *too_wide_rows);

  template <>
  bool
  extract<std::int64_t> (const DB_VALUE *v, sample_reservoir<std::int64_t> &rs,
			 cubsampling::hyperloglog *hll, std::int64_t *)
  {
    std::int64_t out;
    switch (DB_VALUE_TYPE (v))
      {
      case DB_TYPE_SHORT:
	out = db_get_short (v);
	break;
      case DB_TYPE_INTEGER:
	out = db_get_int (v);
	break;
      case DB_TYPE_BIGINT:
	out = db_get_bigint (v);
	break;
      case DB_TYPE_ENUMERATION:
	out = db_get_enum_short (v);
	break;
      default:
	return false;
      }
    if (hll != NULL)
      {
	hll->add_hash (cubsampling::hll_mix64 ((std::uint64_t) out));
      }
    int slot = rs.consider ();
    if (slot != cubsampling::reservoir_selector::NOT_SELECTED)
      {
	rs.store (slot, out);
      }
    return true;
  }

  template <>
  bool
  extract<double> (const DB_VALUE *v, sample_reservoir<double> &rs, cubsampling::hyperloglog *hll,
		   std::int64_t *)
  {
    double d;
    bool is_numeric = false;
    switch (DB_VALUE_TYPE (v))
      {
      case DB_TYPE_FLOAT:
	d = static_cast<double> (db_get_float (v));
	break;
      case DB_TYPE_DOUBLE:
	d = db_get_double (v);
	break;
      case DB_TYPE_MONETARY:
	d = db_get_monetary (v)->amount;
	break;
      case DB_TYPE_NUMERIC:
	/* numeric is sampled as double, matching the client histogram key (histogram_cl.cpp) */
	numeric_coerce_num_to_double (v, db_get_numeric_scale (v, NULL), &d);
	is_numeric = true;
	break;
      default:
	return false;
      }
    if (hll != NULL)
      {
	std::uint64_t h;
	if (is_numeric)
	  {
	    /* NDV counts exact NUMERIC values (not their lossy double image); also keeps the
	     * sketch merge-compatible with the serial NDV scan (ndv_hll_hash ()) */
	    if (!hll_hash_numeric_exact (v, h))
	      {
		return false;
	      }
	  }
	else
	  {
	    h = cubsampling::hll_hash_double (d);
	  }
	hll->add_hash (h);
      }
    int slot = rs.consider ();
    if (slot != cubsampling::reservoir_selector::NOT_SELECTED)
      {
	rs.store (slot, d);
      }
    return true;
  }

  template <>
  bool
  extract<std::string_view> (const DB_VALUE *v, sample_reservoir<std::string_view> &rs,
			     cubsampling::hyperloglog *hll, std::int64_t *too_wide_rows)
  {
    const char *s;
    int len;
    const DB_TYPE t = DB_VALUE_TYPE (v);
    if (t == DB_TYPE_BIT || t == DB_TYPE_VARBIT)
      {
	/* raw bit bytes; byte length matches the client histogram key ((bitlen + 7) / 8) */
	int bitlen = 0;
	s = db_get_bit (v, &bitlen);
	len = (bitlen + 7) / 8;
      }
    else
      {
	if (!TP_IS_CHAR_TYPE (t))
	  {
	    /* the request names this column a string, but its value is not one (a request whose attr_types does
	     * not match the class): db_get_string () would read another member of the value as a pointer */
	    assert (false);
	    return false;
	  }
	s = db_get_string (v);
	/* a heap value's type is the column type; the client probe normalizes its constant by the
	 * same column-type rule, so MCV equality and range order agree (see the helper) */
	len = hist::string_key_size_for_column (t, s, db_get_string_size (v));
      }
    if (s == NULL || len < 0)
      {
	return false;
      }
    if (hll != NULL)
      {
	hll->add_hash (cubsampling::hll_hash_bytes (s, static_cast<std::size_t> (len)));
      }
    if (len > HISTOGRAM_MAX_SAMPLE_VALUE_BYTES)
      {
	/* not offered to the reservoir, so the sample stays uniform over the values it can hold */
	if (too_wide_rows != NULL)
	  {
	    (*too_wide_rows)++;
	  }
	return true;
      }
    int slot = rs.consider ();
    if (slot != cubsampling::reservoir_selector::NOT_SELECTED)
      {
	/* copied only when the value is actually kept */
	rs.store (slot, std::string_view (s, static_cast<std::size_t> (len)));
      }
    return true;
  }

  /* date/time family sampled as u64, matching the client histogram key (histogram_cl.cpp) */
  template <>
  bool
  extract<std::uint64_t> (const DB_VALUE *v, sample_reservoir<std::uint64_t> &rs,
			  cubsampling::hyperloglog *hll, std::int64_t *)
  {
    std::uint64_t out;
    switch (DB_VALUE_TYPE (v))
      {
      case DB_TYPE_TIME:
	out = (std::uint64_t) (*db_get_time (v));
	break;
      case DB_TYPE_DATE:
	out = (std::uint64_t) (*db_get_date (v));
	break;
      case DB_TYPE_TIMESTAMP:
      case DB_TYPE_TIMESTAMPLTZ:
	out = (std::uint64_t) (*db_get_timestamp (v));
	break;
      case DB_TYPE_TIMESTAMPTZ:
	out = (std::uint64_t) (db_get_timestamptz (v)->timestamp);
	break;
      case DB_TYPE_DATETIME:
      case DB_TYPE_DATETIMELTZ:
      {
	DB_DATETIME *dt = db_get_datetime (v);
	out = ((std::uint64_t) dt->date << 32) | (std::uint64_t) dt->time;
	break;
      }
      case DB_TYPE_DATETIMETZ:
      {
	DB_DATETIMETZ *dtz = db_get_datetimetz (v);
	out = ((std::uint64_t) dtz->datetime.date << 32) | (std::uint64_t) dtz->datetime.time;
	break;
      }
      case DB_TYPE_OID:		/* object column; must pack exactly like ndv_hll_hash () */
      {
	const OID *oid = db_get_oid (v);
	if (oid == NULL)
	  {
	    return false;
	  }
	out = ((std::uint64_t) (std::uint32_t) oid->pageid << 32)
	      | ((std::uint64_t) (std::uint16_t) oid->slotid << 16) | (std::uint64_t) (std::uint16_t) oid->volid;
	break;
      }
      default:
	return false;
      }
    if (hll != NULL)
      {
	hll->add_hash (cubsampling::hll_mix64 (out));
      }
    int slot = rs.consider ();
    if (slot != cubsampling::reservoir_selector::NOT_SELECTED)
      {
	rs.store (slot, out);
      }
    return true;
  }

  /* deterministic page-sampling predicate: keep a page iff hash (vpid) < threshold. Shared by the
   * parallel walker and the serial scans so every path keeps the same reproducible page set. */
  static inline bool
  histogram_sample_accepts_page (std::uint64_t threshold, std::uint64_t seed, short volid, int pageid)
  {
    return threshold == UINT64_MAX
	   || (cubsampling::hll_mix64 ((((std::uint64_t) (std::uint16_t) volid << 32) | (std::uint32_t) pageid) ^ seed)
	       < threshold);
  }

  /* PostgreSQL-style sampling fraction: visit about statistics_sample_pages PAGES of the heap
   * once it exceeds the sampling threshold; WITH FULLSCAN always visits everything. One formula
   * for the parallel and serial collection paths. When the parameter is 0 the reservoir's row
   * target doubles as the page target (>= one sampled row per page on average). */
  static double
  histogram_compute_sample_fraction (int npages, int fallback_target_pages, bool with_fullscan)
  {
    int sampling_threshold = prm_get_integer_value (PRM_ID_STATISTICS_SAMPLING_THRESHOLD_PAGES);
    int target_pages = prm_get_integer_value (PRM_ID_STATISTICS_SAMPLE_PAGES);

    if (target_pages <= 0)
      {
	target_pages = fallback_target_pages;
      }
    if (target_pages <= 0)
      {
	/* no usable page target (parameter 0 and no reservoir-derived fallback): collect
	 * everything rather than sample zero pages -- a 0.0 fraction would keep no page at
	 * all and store an empty histogram with total_rows = 0 over the real statistics. */
	return 1.0;
      }
    if (!with_fullscan && sampling_threshold > 0 && npages > sampling_threshold && npages > target_pages)
      {
	return (double) target_pages / (double) npages;
      }
    return 1.0;
  }

  /* The scan demotes each page it read from disk to the LRU bottom (pgbuf_mark_new_page_for_lru_bottom),
   * but only when the heap is large enough that its pages are not worth keeping resident: a
   * small hot table (a code table an OLTP load keeps reading) fits in the buffer pool, and
   * demoting its pages during UPDATE STATISTICS would turn the next lookups into disk re-reads.
   * Gate on a fraction of the data buffer, like PostgreSQL's BAS_BULKREAD ring (only for scans
   * over more than shared_buffers/4) and Oracle's small-table threshold. */
  static bool
  histogram_scan_should_demote_pages (int npages)
  {
    if (npages <= 0)
      {
	return false;
      }
    /* data_buffer_pages is the pool size in pages; demote only when the heap exceeds a quarter
     * of it, so a table that comfortably fits stays cached */
    int buffer_pages = prm_get_integer_value (PRM_ID_PB_NBUFFERS);
    return buffer_pages <= 0 || npages > buffer_pages / 4;
  }

  /* Page-level iterator over an ftab_set. Kept out of the shared ftab_set (which is a plain sector
   * container used by parallel scan / index load / external sort) so only this histogram consumer
   * carries the per-walk cursor. Built by moving a split ftab partition into it. */
  class ftab_page_walker : public ftab_set
  {
    public:
      ftab_page_walker () = default;
      explicit ftab_page_walker (ftab_set &&base)
	: ftab_set (std::move (base))
      {
      }

      /* iterate the allocated data-page VPIDs of this partition, one per call, skipping the heap
       * file header page (hfid->vfid). Returns false when exhausted. */
      bool next_data_vpid (const HFID *hfid, VPID *out)
      {
	for (;;)
	  {
	    if (!m_walk_in_sector)
	      {
		m_walk_sector = get_next ();
		if (VSID_IS_NULL (&m_walk_sector.vsid))
		  {
		    return false;
		  }
		m_walk_pgoff = 0;
		m_walk_in_sector = true;
	      }

	    while (m_walk_pgoff < DISK_SECTOR_NPAGES)
	      {
		size_t off = m_walk_pgoff++;
		if (bit64_is_set (m_walk_sector.page_bitmap, (int) off))
		  {
		    out->volid = m_walk_sector.vsid.volid;
		    out->pageid = SECTOR_FIRST_PAGEID (m_walk_sector.vsid.sectid) + (PAGEID) off;
		    if (out->volid == hfid->vfid.volid && out->pageid == hfid->vfid.fileid)
		      {
			continue;	/* heap file header page, no user records */
		      }
		    m_pages_seen++;
		    if (!histogram_sample_accepts_page (m_sample_threshold, m_sample_seed, out->volid, out->pageid))
		      {
			continue;	/* page not chosen by the sampling filter */
		      }
		    m_pages_kept++;
		    return true;
		  }
	      }
	    m_walk_in_sector = false;
	  }
      }

      /* page-sampling filter: keep a page iff hash (vpid) < fraction * 2^64. The hash is
       * deterministic per page -- independent of worker partitioning and scan order -- so the kept
       * page set is stable and reproducible for a given fraction. fraction >= 1.0 disables it. */
      void set_page_sample (double fraction, std::uint64_t seed, bool demote_on_leave)
      {
	if (fraction < 1.0)
	  {
	    m_sample_threshold = (std::uint64_t) (fraction * (double) UINT64_MAX);
	    m_sample_seed = seed;
	  }
	m_demote_on_leave = demote_on_leave;
      }

      /* whether the scan should demote each page it read from disk to the LRU bottom: true only for a heap
       * large enough that keeping its pages resident is not worthwhile (see
       * histogram_scan_should_demote_pages) */
      bool should_demote () const
      {
	return m_demote_on_leave;
      }

      /* data pages enumerated / accepted by the filter: the walker visits the WHOLE ftab, so the
       * ratio is the EXACT realized sampling fraction -- the population expansion uses it instead
       * of the metadata page-count estimate the fraction was derived from */
      std::int64_t pages_seen () const
      {
	return m_pages_seen;
      }
      std::int64_t pages_kept () const
      {
	return m_pages_kept;
      }

    private:
      FILE_PARTIAL_SECTOR m_walk_sector = FILE_PARTIAL_SECTOR_INITIALIZER;
      size_t m_walk_pgoff = 0;
      bool m_walk_in_sector = false;
      std::uint64_t m_sample_threshold = UINT64_MAX;
      std::uint64_t m_sample_seed = 0;
      std::int64_t m_pages_seen = 0;
      std::int64_t m_pages_kept = 0;
      bool m_demote_on_leave = false;
  };

#if defined (SERVER_MODE)

  /* Reserve workers from the global parallel pool and split the heap's data pages for a parallel
   * full scan. Returns the number of partitions to run (== reserved workers, capped to the sector
   * count), or 0 to fall back to the serial scan. On a positive return, *out_wm holds the
   * reservation (release with release_workers ()) and `parts` holds that many ftab partitions. */
  static int
  reserve_and_split (THREAD_ENTRY *thread_p, const HFID *hfid, int sample_rows_target, int attr_cnt,
		     std::int64_t per_worker_bytes, sample_memory &memory, bool with_fullscan,
		     ftab_set::ftab_vector &parts,
		     parallel_query::worker_manager **out_wm, double *out_sample_fraction, bool *out_demote)
  {
    *out_wm = NULL;
    *out_sample_fraction = 1.0;
    if (out_demote != NULL)
      {
	*out_demote = false;
      }

    /* page count from the file allocation metadata only: heap_get_num_objects () syncs the
     * best-space statistics by walking EVERY heap page, which alone costs a full-scan's worth
     * of page fixes and would cancel the sampling's I/O savings. The user page count is also
     * what the ftab walker actually enumerates, so the fraction matches the sampled universe. */
    int npages = 0;
    if (file_get_num_user_pages (thread_p, &hfid->vfid, &npages) != NO_ERROR)
      {
	er_clear ();
	npages = 0;
      }
    if (npages > 0)
      {
	/* the walker skips the heap file header page, so exclude it from the page universe the
	 * sampling gate and fraction are computed over -- otherwise a heap with exactly
	 * threshold data pages is gated into sampling by its header page */
	npages--;
      }

    *out_sample_fraction = histogram_compute_sample_fraction (npages, sample_rows_target, with_fullscan);
    if (out_demote != NULL)
      {
	/* demote scanned pages only for a heap large enough that keeping them resident is not
	 * worthwhile (same page count the sampling gate/fraction use) */
	*out_demote = histogram_scan_should_demote_pages (npages);
      }

    /* This dedicated UPDATE STATISTICS / histogram full scan requests up to 2x the configured
     * 'parallelism' cap (without changing the global parameter). Passing an explicit hint_degree
     * makes compute_parallel_degree bypass the 'parallelism' cap; it still clamps the result to the
     * CPU core count (system_core_count) and to the table's page count, so the degree never exceeds
     * the number of cores. Bound the hint by PRM_MAX_PARALLELISM to satisfy its assert. */
    int scan_hint = 2 * prm_get_integer_value (PRM_ID_PARALLELISM);
    if (scan_hint > PRM_MAX_PARALLELISM)
      {
	scan_hint = PRM_MAX_PARALLELISM;
      }

    /* pre-scan memory bound: every worker holds one 16 KiB HLL sketch plus a row reservoir per
     * column. Cap the worker count so the whole collection stays inside the work memory it is granted
     * instead of scaling with columns x cores (a wide table on a large box could otherwise claim
     * hundreds of MB). One worker set is the floor; the serial fallback allocates exactly one set. */
    const std::int64_t granted = memory.reserve (per_worker_bytes, MAX (per_worker_bytes,
				 MIN (per_worker_bytes * scan_hint, HISTOGRAM_COLLECT_MEM_BUDGET)));
    int mem_max_degree = (int) (granted / MAX (per_worker_bytes, 1));
    if (mem_max_degree < 1)
      {
	mem_max_degree = 1;
      }
    if (scan_hint > mem_max_degree)
      {
	/* leave a diagnosable trace: a wide table silently losing collection parallelism to
	 * the memory budget is otherwise indistinguishable from "the table was too small" */
	er_log_debug (ARG_FILE_LINE,
		      "histogram collection: parallel degree capped by memory budget: "
		      "attrs=%d, per_worker_bytes=%lld, budget=%lld, hint %d -> %d\n",
		      attr_cnt, (long long) per_worker_bytes, (long long) granted,
		      scan_hint, mem_max_degree);
	scan_hint = mem_max_degree;
      }
    int degree =
	    (int) parallel_query::compute_parallel_degree (parallel_query::parallel_type::SCAN, (UINT64) npages,
		scan_hint);
    if (degree < 2)
      {
	if (mem_max_degree < 2)
	  {
	    er_log_debug (ARG_FILE_LINE,
			  "histogram collection: serial fallback forced by memory budget (attrs=%d)\n", attr_cnt);
	  }
	return 0;		/* not worth it / parallelism disabled -> serial */
      }

    parallel_query::worker_manager *wm = parallel_query::worker_manager::try_reserve_workers (degree);
    if (wm == NULL)
      {
	return 0;		/* no free workers -> serial */
      }
    degree = wm->get_reserved_workers ();

    /* on failure file_get_all_data_sectors () frees what it allocated and leaves the collector empty */
    FILE_FTAB_COLLECTOR collector = FILE_FTAB_COLLECTOR_INITIALIZER;
    struct reserve_guard
    {
      THREAD_ENTRY *thr;
      parallel_query::worker_manager *wm;
      FILE_FTAB_COLLECTOR *collector;
      ~reserve_guard ()
      {
	if (collector->partsect_ftab != NULL)
	  {
	    db_private_free_and_init (thr, collector->partsect_ftab);
	  }
	if (wm != NULL)
	  {
	    wm->release_workers ();
	  }
      }
    } rguard { thread_p, wm, &collector };
    if (file_get_all_data_sectors (thread_p, &hfid->vfid, &collector) != NO_ERROR)
      {
	er_clear ();
	return 0;		/* metadata read failed -> serial */
      }
    ftab_set full;
    full.convert (&collector);
    if (collector.partsect_ftab != NULL)
      {
	db_private_free_and_init (thread_p, collector.partsect_ftab);
      }
    if ((int) full.size () < degree)
      {
	degree = (int) full.size ();
      }
    if (degree <= 1)
      {
	return 0;
      }

    parts = full.split (degree);
    full.clear ();
    memory.keep (degree * per_worker_bytes);
    rguard.wm = NULL;
    *out_wm = wm;
    return degree;
  }

#endif /* SERVER_MODE */

  /* Per-column histogram collector used by the single-scan multi-column build: holds one
   * reservoir of the column's typed values plus an exact NULL count. One scan of the heap
   * feeds every column's collector, so the table is read once instead of once per column. */
  class col_collector
  {
    public:
      cubmem::heap_id m_heap_id;
      ATTR_ID attr_id;
      DB_TYPE attr_type;
      value_category cat;
      std::int64_t null_rows;
      std::int64_t too_wide_rows;	/* non-null values scanned but not sampled for their size (extract ()) */
      INT64 ndv;		/* population NDV (from the HyperLogLog sketch; set by build ()/compute_ndv ()) */
      cubsampling::hyperloglog m_hll;	/* distinct-value sketch fed by every non-null value */
      bool unique;		/* single-column UNIQUE/PK: NDV == non-null rows, so skip the HLL */

      bool sampled;		/* true when the scan visited only a page sample: counts are expanded
				   estimates and the HLL saw the sample only */

      /* the column's declared width in characters, picked up from the first non-null heap value
       * (its domain carries the column precision); 0 until seen, and for columns that have no
       * padding. Stored in the blob so the planner can re-pad CHAR values (CBRD-27251). */
      int attr_precision;

      col_collector (cubmem::heap_id hid, ATTR_ID id, DB_TYPE t, value_category c)
	: m_heap_id (hid), attr_id (id), attr_type (t), cat (c), null_rows (0), too_wide_rows (0), ndv (-1),
	  m_hll (hid), unique (false), sampled (false), attr_precision (0)
      {
      }

      /* page-sampling -> population expansion: counts collected from the sampled pages scale by
       * 1/fraction. After this the HLL sketch can no longer hint the population NDV (it only saw
       * the sampled pages), so build ()/build_blob () fall back to the Duj1 sample estimator
       * (stats_estimate_ndv_from_sample), fed with the expanded non-null row count. */
      void apply_sample_expansion (double inv_fraction)
      {
	null_rows = (std::int64_t) ((double) null_rows * inv_fraction + 0.5);
	sampled = true;
      }

      /* mark the scan as page-sampled BEFORE feeding: the HLL cannot be extrapolated from a
       * sample (Duj1 takes over), so skipping its per-row hashing saves the dominant CPU cost */
      void begin_sampled_scan ()
      {
	sampled = true;
      }
      virtual ~col_collector () {}
      virtual void feed (const DB_VALUE *v) = 0;
      virtual char *build (THREAD_ENTRY *thread_p, int max_buckets, std::int64_t total_rows, int *blob_length,
			   cubmem::heap_id qctx_hid) = 0;
      /* merge the (same-column, same dynamic type) per-worker collectors `peers` into this one's
       * final sample (population-weighted) and HLL sketch (register-wise). Used by the parallel path. */
      virtual void merge_peers (const cubmem::vector<col_collector *> &peers, std::size_t capacity) = 0;

      /* estimated population NDV (non-null) from the HyperLogLog sketch -- frequency-blind, so it is
       * accurate on skewed/long-tail columns where a sample's distinct count collapses. Capped at the
       * column's non-null row count. */
      INT64 estimate_ndv (std::int64_t total_rows) const
      {
	return estimate_ndv_of_non_null (total_rows - null_rows);
      }

      INT64 estimate_ndv_of_non_null (std::int64_t n_nn) const
      {
	if (n_nn <= 0)
	  {
	    return 0;
	  }
	if (unique)
	  {
	    return n_nn;	/* single-column UNIQUE/PK: every non-null value is distinct */
	  }
	INT64 v = (INT64) (m_hll.estimate () + 0.5);
	if (v < 1)
	  {
	    v = 1;
	  }
	if (v > n_nn)
	  {
	    v = n_nn;
	  }
	return v;
      }

      /* population NDV from the merged row sample via the Duj1 estimator; only meaningful after
       * merge_peers () on a page-sampled scan (the HLL saw the sample only). n_nn = expanded
       * population non-null rows. */
      virtual INT64 estimate_ndv_sampled (std::int64_t n_nn, cubmem::heap_id qctx_hid) = 0;

      /* same as estimate_ndv (), also storing into `ndv`. Used by the NDV-only path. On a
       * page-sampled scan the HLL cannot be extrapolated, so the Duj1 sample estimator takes
       * over (unique columns keep NDV = expanded non-null rows). */
      INT64 compute_ndv (std::int64_t total_rows, cubmem::heap_id qctx_hid)
      {
	if (sampled && !unique)
	  {
	    ndv = estimate_ndv_sampled (total_rows - null_rows, qctx_hid);
	  }
	else
	  {
	    ndv = estimate_ndv (total_rows);
	  }
	return ndv;
      }
  };

  template <typename T>
  class col_collector_t : public col_collector
  {
    public:
      sample_reservoir<T> rs;
      cubsampling::sample_vector<T> m_merged;
      bool m_has_merged;
      std::uint64_t m_merged_seen;	/* values the merged peers offered to their reservoirs */
      std::uint64_t m_sample_seed;

      col_collector_t (cubmem::heap_id hid, ATTR_ID id, DB_TYPE t, value_category c, std::size_t cap,
		       std::uint64_t sample_seed)
	: col_collector (hid, id, t, c), rs (cap, hid, cubsampling::RESERVOIR_DEFAULT_SEED ^ sample_seed),
	  m_merged (cubsampling::mapped_allocator<T> (hid)), m_has_merged (false), m_merged_seen (0),
	  m_sample_seed (sample_seed)
      {
      }

      /* fraction of the scanned non-null values that were left out of the sample for their size */
      double too_wide_fraction () const
      {
	if (too_wide_rows <= 0)
	  {
	    return 0.0;
	  }
	const double offered = (double) (m_has_merged ? m_merged_seen : rs.seen ());
	return (double) too_wide_rows / ((double) too_wide_rows + offered);
      }

      void feed (const DB_VALUE *v) override
      {
	if (v == NULL || DB_IS_NULL (v))
	  {
	    null_rows++;
	    return;
	  }
	if (attr_precision == 0 && attr_type == DB_TYPE_CHAR)
	  {
	    /* a heap CHAR value is read through its domain (mr_readval_char_internal () inits the
	     * DB_VALUE with domain->precision), so any non-null row carries the column width. Read it
	     * once: every row of this column reports the same number. */
	    attr_precision = db_value_precision (v);
	  }
	if (!extract<T> (v, rs, (unique || sampled) ? NULL : &m_hll, &too_wide_rows))
	  {
	    null_rows++;
	  }
      }

      void merge_peers (const cubmem::vector<col_collector *> &peers, std::size_t capacity) override
      {
	const cubmem::heap_id hid = m_heap_id;
	cubmem::vector<cubsampling::sample_vector<T>> parts (hid);
	cubmem::vector<std::uint64_t> seens (hid);
	parts.reserve (peers.size ());
	seens.reserve (peers.size ());
	for (col_collector *p : peers)
	  {
	    col_collector_t<T> *pt = static_cast<col_collector_t<T> *> (p);
	    parts.push_back (std::move (pt->rs.samples ()));
	    rs.take_bytes (pt->rs);
	    seens.push_back (pt->rs.seen ());
	    m_merged_seen += pt->rs.seen ();
	    too_wide_rows += pt->too_wide_rows;
	    m_hll.merge (pt->m_hll);	/* register-wise max == one sketch over all partitions */
	  }
	m_merged = cubsampling::merge_partition_samples<T> (parts, seens, capacity, hid,
		   cubsampling::RESERVOIR_DEFAULT_SEED ^ m_sample_seed);
	m_has_merged = true;
	if (attr_precision == 0)
	  {
	    /* the merged collector never feeds a row of its own (parallel_scan_merge_multi () builds it
	     * fresh and only merges), so take the width the workers saw -- same column, same number */
	    for (const col_collector *p : peers)
	      {
		if (p->attr_precision > 0)
		  {
		    attr_precision = p->attr_precision;
		    break;
		  }
	      }
	  }
      }

      INT64 estimate_ndv_sampled (std::int64_t n_nn, cubmem::heap_id qctx_hid) override
      {
	cubsampling::sample_vector<T> &samples = m_has_merged ? m_merged : rs.samples ();
	return estimate_ndv_from_samples<T> (samples, n_nn, too_wide_fraction (), qctx_hid);
      }

      char *build (THREAD_ENTRY *thread_p, int max_buckets, std::int64_t total_rows, int *blob_length,
		   cubmem::heap_id qctx_hid) override
      {
	cubsampling::sample_vector<T> &s = m_has_merged ? m_merged : rs.samples ();
	return build_blob<T> (thread_p, s, attr_type, attr_precision, max_buckets, total_rows,
			      total_rows - null_rows, too_wide_fraction (), blob_length, qctx_hid, &ndv,
			      (sampled && !unique) ? -1 : estimate_ndv (total_rows));
      }
  };

  static col_collector *
  make_col_collector (cubmem::heap_id hid, ATTR_ID id, DB_TYPE t, std::size_t cap, std::uint64_t sample_seed)
  {
    /* the engine's operator new is non-throwing, but the constructors allocate through STL
     * (the 16 KiB HLL register vector, the reservoir's reserve) whose failures arrive as
     * std::bad_alloc; convert them to the NULL the callers already treat as OOM instead of
     * letting the exception terminate the server */
    try
      {
#if defined (SERVER_MODE)
	switch (category_of (t))
	  {
	  case value_category::integer:
	    return cubmem::alloc_new<col_collector_t<std::int64_t>> (hid, hid, id, t, value_category::integer, cap,
		   sample_seed);
	  case value_category::real:
	    return cubmem::alloc_new<col_collector_t<double>> (hid, hid, id, t, value_category::real, cap, sample_seed);
	  case value_category::string:
	    return cubmem::alloc_new<col_collector_t<std::string_view>> (hid, hid, id, t, value_category::string, cap,
		   sample_seed);
	  case value_category::datetime:
	    return cubmem::alloc_new<col_collector_t<std::uint64_t>> (hid, hid, id, t, value_category::datetime, cap,
		   sample_seed);
	  default:
	    return NULL;
	  }
#else
	switch (category_of (t))
	  {
	  case value_category::integer:
	    return new col_collector_t<std::int64_t> (hid, id, t, value_category::integer, cap, sample_seed);
	  case value_category::real:
	    return new col_collector_t<double> (hid, id, t, value_category::real, cap, sample_seed);
	  case value_category::string:
	    return new col_collector_t<std::string_view> (hid, id, t, value_category::string, cap, sample_seed);
	  case value_category::datetime:
	    return new col_collector_t<std::uint64_t> (hid, id, t, value_category::datetime, cap, sample_seed);
	  default:
	    return NULL;
	  }
#endif
      }
    catch (const std::bad_alloc &)
      {
	return NULL;
      }
  }

  static void
  delete_col_collector (col_collector *c) noexcept
  {
    if (c == NULL)
      {
	return;
      }
#if defined (SERVER_MODE)
    cubmem::heap_id hid = c->m_heap_id;
    cubmem::alloc_delete (hid, c);
#else
    delete c;
#endif
  }

  /* Does the page hold rows that were moved to it (REC_NEWHOME)? The scan may have read such a page already, through the
   * home slot of a moved row, and left it in an LRU list: the zone of the page does not tell who brought it in. */
  static bool
  page_has_moved_rows (PAGE_PTR page)
  {
    PGSLOTID slotid = HEAP_HEADER_AND_CHAIN_SLOTID;
    RECDES recdes;

    while (spage_next_record (page, &slotid, &recdes, PEEK) == S_SUCCESS)
      {
	if (spage_get_record_type (page, slotid) == REC_NEWHOME)
	  {
	    return true;
	  }
      }
    return false;
  }

  /* Scan one ftab page partition with heap_next_1page under the shared snapshot, feeding
   * every column's collector. Used by the parallel workers AND by the serial fallback
   * (partitioned classes, SA mode, no free workers), so only the sampled pages are ever
   * fixed -- the sampling saves page I/O on every path. */
  static int
  scan_ftab_partition_multi (THREAD_ENTRY *thread_p, const OID *class_oid, const HFID *hfid, const ATTR_ID *attr_ids,
			     int attr_cnt, MVCC_SNAPSHOT *snapshot, ftab_page_walker &part,
			     cubmem::vector<col_collector *> &cols, std::int64_t *total_rows,
			     const std::atomic<bool> *abort_flag)
  {
    HEAP_SCANCACHE scan_cache;
    HEAP_CACHE_ATTRINFO attr_info;
    RECDES recdes;
    OID cur_oid;
    OID local_class_oid = *class_oid;
    int error = NO_ERROR;
    int c;
    bool scancache_inited = false;
    bool attrinfo_inited = false;
    VPID vpid;
    bool is_data_page = false;	/* of the page in scan_cache.page_watcher */

    *total_rows = 0;

    error = heap_scancache_start (thread_p, &scan_cache, hfid, class_oid, true /* cache_last_fix_page */, snapshot);
    if (error != NO_ERROR)
      {
	ASSERT_ERROR ();
	goto cleanup;
      }
    scancache_inited = true;

    error = heap_attrinfo_start (thread_p, class_oid, attr_cnt, attr_ids, &attr_info);
    if (error != NO_ERROR)
      {
	ASSERT_ERROR ();
	goto cleanup;
      }
    attrinfo_inited = true;

    recdes.data = NULL;

    while (part.next_data_vpid (hfid, &vpid))
      {
	SCAN_CODE sc;
	int fix_err;
	bool interrupt_dummy = true;
	if (logtb_is_interrupted (thread_p, true, &interrupt_dummy))
	  {
	    /* leave through cleanup: falling out of the loop would reach the NO_ERROR below and report an
	     * interrupted scan as a finished one, storing statistics of the rows read so far */
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	    error = ER_INTERRUPTED;
	    goto cleanup;
	  }
	if (abort_flag != NULL && abort_flag->load (std::memory_order_relaxed))
	  {
	    /* a sibling worker failed; its error aborts the whole request, so the pages this
	     * worker has not scanned yet would be wasted work -- stop early (partial results
	     * are discarded by the coordinator's error path) */
	    break;
	  }

	/* Fix the page safely and confirm it is a heap data page before scanning it: a page in the
	 * ftab bitmap may have been deallocated since the snapshot, or not be a heap page. Feeding
	 * such a page to heap_next_1page trips an spage assertion. Mirrors input_handler_heap. */
	/* release the current page first, as input_handler_heap::get_next_vpid_with_fix () does: holding it while
	 * waiting for the next bitmap page deadlocks with vacuum deallocating an empty page */
	if (scan_cache.page_watcher.pgptr != NULL)
	  {
	    if (part.should_demote ())
	      {
		if (is_data_page && page_has_moved_rows (scan_cache.page_watcher.pgptr))
		  {
		    pgbuf_mark_page_for_lru_bottom (thread_p, scan_cache.page_watcher.pgptr);
		  }
		else
		  {
		    pgbuf_mark_new_page_for_lru_bottom (thread_p, scan_cache.page_watcher.pgptr);
		  }
	      }
	    pgbuf_ordered_unfix (thread_p, &scan_cache.page_watcher);
	  }
	is_data_page = false;
	fix_err = pgbuf_ordered_fix (thread_p, &vpid, OLD_PAGE_MAYBE_DEALLOCATED, PGBUF_LATCH_READ,
				     &scan_cache.page_watcher);
	if (fix_err != NO_ERROR && scan_cache.page_watcher.pgptr != NULL)
	  {
	    /* fixed, but with a pending error (e.g. ER_INTERRUPTED): treat as a hard error like
	     * the px scan does instead of silently scanning on with the error state set */
	    error = fix_err;
	    goto cleanup;
	  }
	if (scan_cache.page_watcher.pgptr == NULL)
	  {
	    if (fix_err != NO_ERROR && fix_err != ER_PB_BAD_PAGEID)
	      {
		error = fix_err;
		goto cleanup;
	      }
	    er_clear ();
	    continue;		/* deallocated since the ftab snapshot; skip */
	  }
	if (pgbuf_get_page_ptype (thread_p, scan_cache.page_watcher.pgptr) != PAGE_HEAP)
	  {
	    continue;		/* not a heap data page; skip */
	  }
	if (heap_page_is_bestspace (thread_p, scan_cache.page_watcher.pgptr))
	  {
	    continue;		/* heap-internal metadata page; skip */
	  }
	is_data_page = true;

	OID_SET_NULL (&cur_oid);
	while (true)
	  {
	    /* reset recdes before every fetch (mirrors the executor's heap scan): a stale PEEK
	     * pointer left by the previous row makes heap_get_visible_version_from_log () treat
	     * recdes as a caller-supplied buffer and fail with S_DOESNT_FIT when a concurrently
	     * updated row's visible version must be read from the undo log */
	    recdes.data = NULL;
	    sc = heap_next_1page (thread_p, hfid, &vpid, &local_class_oid, &cur_oid, &recdes, &scan_cache, PEEK);
	    if (sc != S_SUCCESS)
	      {
		break;
	      }
	    (*total_rows)++;
	    error = heap_attrinfo_read_dbvalues (thread_p, &cur_oid, &recdes, &attr_info);
	    if (error != NO_ERROR)
	      {
		ASSERT_ERROR ();
		goto cleanup;
	      }
	    try
	      {
		for (c = 0; c < attr_cnt; c++)
		  {
		    if (cols[c] != NULL)
		      {
			cols[c]->feed (attrinfo_value_at (&attr_info, c, attr_ids[c]));
		      }
		  }
	      }
	    catch (const std::bad_alloc &)
	      {
		/* sampled string copies allocate through STL; fail the scan cleanly */
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 0);
		error = ER_OUT_OF_VIRTUAL_MEMORY;
		goto cleanup;
	      }
	  }
	if (sc != S_END)
	  {
	    /* make sure an er message exists: ER_FAILED alone reaches the client as "(null)" */
	    if (er_errid () == NO_ERROR)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	      }
	    ASSERT_ERROR_AND_SET (error);
	    goto cleanup;
	  }
      }
    /* only a scan that reached the end of its pages, or stopped for a sibling's failure, gets here */
    error = NO_ERROR;

cleanup:
    if (attrinfo_inited)
      {
	heap_attrinfo_end (thread_p, &attr_info);
      }
    if (scancache_inited)
      {
	(void) heap_scancache_end (thread_p, &scan_cache);
      }
    return error;
  }

#if defined (SERVER_MODE)
  struct multi_worker_result
  {
    cubmem::vector<col_collector *> collectors;	/* one per column, owned by the driver */
    std::int64_t total_rows;
    std::int64_t pages_seen;	/* data pages enumerated / accepted by this worker's walker; their */
    std::int64_t pages_kept;	/* global ratio is the exact realized sampling fraction */
    int error;
    int er_area_len;		/* > 0: er_area holds the failed worker's flattened er context */
    alignas (sizeof (int)) char er_area[1024];
    explicit multi_worker_result (cubmem::heap_id hid)
      : collectors (hid), total_rows (0), pages_seen (0), pages_kept (0), error (NO_ERROR), er_area_len (0) {}
  };

  class multi_scan_task : public cubthread::entry_task
  {
    public:
      multi_scan_task (const OID *class_oid, const HFID *hfid, const ATTR_ID *attr_ids, int attr_cnt,
		       MVCC_SNAPSHOT *snapshot, ftab_set part, double sample_fraction, std::uint64_t sample_seed,
		       bool demote, multi_worker_result *result, THREAD_ENTRY *parent,
		       parallel_query::worker_manager *wm, workmem_query_ctx_t *qctx, cubmem::heap_id qctx_hid,
		       std::atomic<int> *active_workers, std::atomic<bool> *abort_flag)
	: m_class_oid (*class_oid)
	, m_hfid (*hfid)
	, m_attr_ids (attr_ids)
	, m_attr_cnt (attr_cnt)
	, m_snapshot (snapshot)
	, m_part (std::move (part))
	, m_result (result)
	, m_parent (parent)
	, m_wm (wm)
	, m_qctx (qctx)
	, m_qctx_hid (qctx_hid)
	, m_active_workers (active_workers)
	, m_abort (abort_flag)
      {
	m_part.set_page_sample (sample_fraction, sample_seed, demote);
      }

      void execute (cubthread::entry &thread_ref) override
      {
	/* borrow the coordinator's transaction/connection (mirrors parallel_scan::task) */
	thread_ref.m_px_orig_thread_entry = m_parent;
	thread_ref.conn_entry = m_parent->conn_entry;
	thread_ref.tran_index = m_parent->tran_index;
	thread_ref.on_trace = false;
	struct qctx_active_guard
	{
	  workmem_query_ctx_t *ctx;
	  std::atomic<int> *active;
	  qctx_active_guard (workmem_query_ctx_t *c, std::atomic<int> *a) : ctx (c), active (a)
	  {
	    active->fetch_add (1, std::memory_order_relaxed);
	    if (ctx != NULL)
	      {
		workmem_qctx_attach (ctx);
	      }
	  }
	  ~qctx_active_guard ()
	  {
	    if (ctx != NULL)
	      {
		workmem_qctx_detach (ctx);
	      }
	    active->fetch_sub (1, std::memory_order_release);
	  }
	} qctx_guard (m_qctx, m_active_workers);

	try
	  {
	    m_result->error = scan_ftab_partition_multi (&thread_ref, &m_class_oid, &m_hfid, m_attr_ids, m_attr_cnt,
			      m_snapshot, m_part, m_result->collectors, &m_result->total_rows, m_abort);
	  }
	catch (const std::bad_alloc &)
	  {
	    m_result->error = cubmem::ensure_out_of_memory_error ();
	    pgbuf_unfix_all (&thread_ref);
	  }
	m_result->pages_seen = m_part.pages_seen ();
	m_result->pages_kept = m_part.pages_kept ();
	if (m_result->error != NO_ERROR)
	  {
	    /* this worker's er context is thread-local and gone once the pooled thread moves on;
	     * flatten it so the coordinator can re-raise the actual error for the client */
	    m_result->er_area_len = (int) sizeof (m_result->er_area);
	    er_get_area_error (m_result->er_area, &m_result->er_area_len);
	    if (m_abort != NULL)
	      {
		/* tell sibling workers to stop scanning: the whole request fails anyway */
		m_abort->store (true, std::memory_order_relaxed);
	      }
	  }

	/* detach from the coordinator's transaction/connection before the pooled thread goes idle
	 * (see the borrow at the top of execute ()) */
	thread_ref.conn_entry = NULL;
	thread_ref.tran_index = NULL_TRAN_INDEX;
	thread_ref.m_px_orig_thread_entry = NULL;
      }

      void retire () override
      {
	parallel_query::worker_manager *wm = m_wm;
	cubmem::heap_id hid = m_qctx_hid;
	cubmem::alloc_delete (hid, this);
	wm->pop_task ();
      }

    private:
      OID m_class_oid;
      HFID m_hfid;
      const ATTR_ID *m_attr_ids;
      int m_attr_cnt;
      MVCC_SNAPSHOT *m_snapshot;
      ftab_page_walker m_part;
      multi_worker_result *m_result;
      THREAD_ENTRY *m_parent;
      parallel_query::worker_manager *m_wm;
      workmem_query_ctx_t *m_qctx;
      cubmem::heap_id m_qctx_hid;
      std::atomic<int> *m_active_workers;
      std::atomic<bool> *m_abort;
  };

  /* Parallel multi-column scan + per-column merge. The reusable core shared by the histogram
   * build and the NDV-only collection: distribute the heap's pages across workers (each with its
   * own per-column collectors and the shared snapshot), then merge each column's per-worker
   * reservoirs (population-weighted). On success with parallelism actually used, fills `merged`
   * with one merged col_collector per column (NULL for unsupported types; caller owns and deletes
   * them), sets *out_total_rows and *did_parallel = true. When parallelism is not applicable
   * (small heap, no workers reserved) returns NO_ERROR with *did_parallel = false and
   * `merged` empty, so the caller runs its serial scan. A worker error is returned with
   * *did_parallel = false. */
  static int
  parallel_scan_merge_multi (THREAD_ENTRY *thread_p, const OID *class_oid, const HFID *hfid,
			     const ATTR_ID *attr_ids, const DB_TYPE *attr_types, const int *attr_unique, int attr_cnt,
			     int sample_size, bool with_fullscan, std::uint64_t sample_seed, sample_memory &memory,
			     hist_qctx_scope &qctx_scope, cubmem::vector<col_collector *> &merged,
			     std::int64_t *out_total_rows, double *out_sample_fraction, bool *did_parallel,
			     std::int64_t *out_pages_seen = NULL, std::int64_t *out_pages_kept = NULL)
  {
    int w, c;
    const cubmem::heap_id qhid = qctx_scope.heap_id ();
    std::int64_t pages_seen = 0, pages_kept = 0;
    *did_parallel = false;
    *out_total_rows = 0;
    *out_sample_fraction = 1.0;
    if (out_pages_seen != NULL)
      {
	*out_pages_seen = 0;
      }
    if (out_pages_kept != NULL)
      {
	*out_pages_kept = 0;
      }

    ftab_set::ftab_vector parts (qhid);
    parallel_query::worker_manager *wm = NULL;
    bool demote = false;
    int degree = reserve_and_split (thread_p, hfid, sample_size, attr_cnt,
				    sample_set_bytes (attr_types, attr_cnt, sample_size), memory, with_fullscan, parts,
				    &wm, out_sample_fraction, &demote);
    if (degree < 2)
      {
	memory.release ();
	return NO_ERROR;	/* caller runs the serial single scan */
      }
    struct wm_guard_t
    {
      parallel_query::worker_manager *&wm;
      ~wm_guard_t ()
      {
	if (wm != NULL)
	  {
	    wm->release_workers ();	/* also frees wm */
	    wm = NULL;
	  }
      }
    } wm_guard { wm };

    MVCC_SNAPSHOT *snapshot = logtb_get_mvcc_snapshot (thread_p);
    if (snapshot == NULL)
      {
	ASSERT_ERROR ();
	return er_errid ();
      }
    bool oom = false;
    cubmem::vector<multi_worker_result> results (qhid);
    struct collectors_guard_t
    {
      cubmem::vector<multi_worker_result> &results;
      ~collectors_guard_t ()
      {
	for (std::size_t wi = 0; wi < results.size (); wi++)
	  {
	    for (std::size_t ci = 0; ci < results[wi].collectors.size (); ci++)
	      {
		delete_col_collector (results[wi].collectors[ci]);
		results[wi].collectors[ci] = NULL;
	      }
	  }
      }
    } collectors_guard { results };
    results.reserve (degree);
    for (w = 0; w < degree; w++)
      {
	results.emplace_back (qhid);
	results[w].collectors.resize (attr_cnt, (col_collector *) NULL);
	for (c = 0; c < attr_cnt; c++)
	  {
	    results[w].collectors[c] =
		    make_col_collector (qhid, attr_ids[c], attr_types[c], (std::size_t) sample_size, sample_seed);
	    if (results[w].collectors[c] != NULL && *out_sample_fraction < 1.0)
	      {
		results[w].collectors[c]->begin_sampled_scan ();
	      }
	    if (results[w].collectors[c] == NULL && category_of (attr_types[c]) != value_category::unsupported)
	      {
		/* OOM (non-throwing new): failing loudly beats silently dropping this worker's
		 * share of the column from the merged sample */
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			sizeof (col_collector_t<double>));
		oom = true;
	      }
	    if (results[w].collectors[c] != NULL && attr_unique != NULL && attr_unique[c])
	      {
		results[w].collectors[c]->unique = true;
	      }
	  }
      }

    if (oom)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }

    std::atomic<int> active_workers (0);
    std::atomic<bool> abort_flag (false);
    bool push_oom = false;
    for (w = 0; w < degree; w++)
      {
	multi_scan_task *task =
		cubmem::alloc_new<multi_scan_task> (qhid, class_oid, hfid, attr_ids, attr_cnt, snapshot,
		    std::move (parts[w]), *out_sample_fraction, sample_seed, demote,
		    &results[w], thread_p, wm, qctx_scope.qctx (), qhid,
		    &active_workers, &abort_flag);
	if (task == NULL)
	  {
	    /* non-throwing operator new: OOM. The partitions of the unpushed workers would go
	     * unscanned, so the request must fail; flag the pushed siblings to stop early. */
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (multi_scan_task));
	    abort_flag.store (true, std::memory_order_relaxed);
	    push_oom = true;
	    break;
	  }
	wm->push_task (task);
      }
    wm->wait_workers ();
    assert (active_workers.load (std::memory_order_acquire) == 0);

    int error = NO_ERROR;
    int failed_w = -1;
    std::int64_t total_rows = 0;
    for (w = 0; w < degree; w++)
      {
	if (results[w].error != NO_ERROR)
	  {
	    error = results[w].error;
	    failed_w = w;
	  }
	total_rows += results[w].total_rows;
	pages_seen += results[w].pages_seen;
	pages_kept += results[w].pages_kept;
      }
    if (out_pages_seen != NULL)
      {
	*out_pages_seen = pages_seen;
      }
    if (out_pages_kept != NULL)
      {
	*out_pages_kept = pages_kept;
      }
    if (*out_sample_fraction < 1.0 && pages_seen > 0 && pages_kept > 0)
      {
	/* the walkers enumerated the whole ftab, so kept/seen is the EXACT realized fraction --
	 * use it for the population expansion instead of the metadata page-count estimate the
	 * requested fraction was derived from (heap_get_num_objects can be stale) */
	*out_sample_fraction = (double) pages_kept / (double) pages_seen;
      }
    else if (*out_sample_fraction < 1.0 && pages_seen > 0 && pages_kept == 0 && error == NO_ERROR && !push_oom)
      {
	/* The deterministic page filter kept no page at all (a tiny statistics_sample_pages
	 * against a larger heap can realize an empty pick). Expanding an empty sample would
	 * overwrite the real statistics with "empty table" values (rows = 0, every NDV = 0),
	 * and retrying with the same seed is a no-op since the filter is deterministic per
	 * VPID -- so retry once as a full scan. The zero-kept pass fixed no data page, so the
	 * wasted work is the ftab walk only. */
	er_log_debug (ARG_FILE_LINE,
		      "histogram parallel scan: page filter kept 0 of %lld data pages; retrying as a full scan\n",
		      (long long) pages_seen);
	for (w = 0; w < degree; w++)
	  {
	    for (c = 0; c < attr_cnt; c++)
	      {
		delete_col_collector (results[w].collectors[c]);
		results[w].collectors[c] = NULL;
	      }
	  }
	wm->release_workers ();	/* the full scan reserves its own */
	wm = NULL;
	return parallel_scan_merge_multi (thread_p, class_oid, hfid, attr_ids, attr_types, attr_unique, attr_cnt,
					  sample_size, true /* with_fullscan */, sample_seed, memory, qctx_scope,
					  merged, out_total_rows, out_sample_fraction, did_parallel, out_pages_seen,
					  out_pages_kept);
      }
    if (push_oom && error == NO_ERROR)
      {
	error = ER_OUT_OF_VIRTUAL_MEMORY;
      }
    if (error != NO_ERROR && er_errid () == NO_ERROR)
      {
	if (failed_w >= 0 && results[failed_w].er_area_len > 0)
	  {
	    /* re-raise the failed worker's captured error (code + message) in this thread's
	     * er context, so the client sees the actual cause instead of a generic error */
	    (void) er_set_area_error (results[failed_w].er_area);
	  }
	else
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  }
      }
    /* once the error is this thread's: the section's end clears an interrupt that has been answered by one */
    wm->release_workers ();
    wm = NULL;

    if (error == NO_ERROR)
      {
	merged.assign (attr_cnt, (col_collector *) NULL);
	for (c = 0; c < attr_cnt; c++)
	  {
	    col_collector *fin =
		    make_col_collector (qhid, attr_ids[c], attr_types[c], (std::size_t) sample_size, sample_seed);
	    if (fin == NULL && category_of (attr_types[c]) != value_category::unsupported)
	      {
		/* OOM (non-throwing new): a supported column losing its merged collector must fail
		 * the request, not report success with that column's statistics silently missing */
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			sizeof (col_collector_t<double>));
		error = ER_OUT_OF_VIRTUAL_MEMORY;
	      }
	    if (fin == NULL)
	      {
		continue;       /* unsupported type */
	      }
	    if (attr_unique != NULL && attr_unique[c])
	      {
		fin->unique = true;
	      }
	    try
	      {
		cubmem::vector<col_collector *> peers (qhid);
		std::int64_t nulls = 0;
		peers.reserve (degree);
		for (w = 0; w < degree; w++)
		  {
		    if (results[w].collectors[c] != NULL)
		      {
			peers.push_back (results[w].collectors[c]);
			nulls += results[w].collectors[c]->null_rows;
		      }
		  }
		fin->null_rows = nulls;
		fin->merge_peers (peers, (std::size_t) sample_size);
		merged[c] = fin;
	      }
	    catch (const std::bad_alloc &)
	      {
		/* merge buffers allocate through STL; fail the request instead of terminating */
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 0);
		error = ER_OUT_OF_VIRTUAL_MEMORY;
		delete_col_collector (fin);
	      }
	  }
      }

    for (w = 0; w < degree; w++)
      {
	for (c = 0; c < attr_cnt; c++)
	  {
	    delete_col_collector (results[w].collectors[c]);
	    results[w].collectors[c] = NULL;
	  }
      }

    if (error != NO_ERROR)
      {
	/* on a worker error `merged` was never assigned (still empty); on a merge-phase error it
	 * holds attr_cnt slots -- iterate its actual size, not attr_cnt */
	for (c = 0; c < (int) merged.size (); c++)
	  {
	    delete_col_collector (merged[c]);
	    merged[c] = NULL;
	  }
	return error;
      }

    *out_total_rows = total_rows;
    *did_parallel = true;
    return NO_ERROR;
  }

  /* build one column's histogram blob into a thread-agnostic std::string. The db_private_alloc'd
   * buffer is allocated AND freed on the building thread (thread_p); only the std::string is handed
   * back, so a worker can build a blob that the coordinator later copies into its own private heap
   * (private memory is per-thread, so cross-thread alloc/free is not allowed). */
  static void
  build_column_blob (THREAD_ENTRY *thread_p, col_collector *fin, int max_buckets, std::int64_t total_rows,
		     cubmem::heap_id qctx_hid, hist_blob_buf &out_blob, INT64 &out_ndv, std::int64_t &out_null_rows)
  {
    out_ndv = -1;
    out_null_rows = 0;
    out_blob.clear ();
    if (fin == NULL)
      {
	return;			/* unsupported type */
      }
    int blen = 0;
    char *b = fin->build (thread_p, max_buckets, total_rows, &blen, qctx_hid);
    if (b != NULL)
      {
	if (blen > 0)
	  {
	    out_blob.assign (b, b + (std::size_t) blen);
	  }
	db_private_free_and_init (thread_p, b);
      }
    out_ndv = fin->ndv;
    out_null_rows = fin->null_rows;
  }

  struct build_out
  {
    hist_blob_buf blob;
    INT64 ndv;
    std::int64_t null_rows;
    explicit build_out (cubmem::heap_id qctx_hid) : blob (qctx_hid), ndv (-1), null_rows (0) {}
  };

  /* worker side of the 2nd-level parallel build. Work is distributed per column: each worker claims
   * the next column index from a shared atomic counter and builds it, until all columns are done
   * (dynamic, so uneven per-column build cost is balanced across the workers). */
  class build_task : public cubthread::entry_task
  {
    public:
      build_task (THREAD_ENTRY *parent, parallel_query::worker_manager *wm, workmem_query_ctx_t *qctx,
		  cubmem::heap_id qctx_hid, std::atomic<int> *active_workers, cubmem::vector<col_collector *> *merged,
		  cubmem::vector<build_out> *outs, std::atomic<int> *next_col, int attr_cnt, int max_buckets,
		  std::int64_t total_rows)
	: m_parent (parent)
	, m_wm (wm)
	, m_qctx (qctx)
	, m_qctx_hid (qctx_hid)
	, m_active_workers (active_workers)
	, m_merged (merged)
	, m_outs (outs)
	, m_next_col (next_col)
	, m_attr_cnt (attr_cnt)
	, m_max_buckets (max_buckets)
	, m_total_rows (total_rows)
      {
      }

      void execute (cubthread::entry &thread_ref) override
      {
	/* borrow the coordinator's transaction/connection (mirrors the scan tasks) */
	thread_ref.m_px_orig_thread_entry = m_parent;
	thread_ref.conn_entry = m_parent->conn_entry;
	thread_ref.tran_index = m_parent->tran_index;
	thread_ref.on_trace = false;
#if defined (SERVER_MODE)
	struct qctx_detach_guard
	{
	  workmem_query_ctx_t *ctx;
	  std::atomic<int> *active;
	  qctx_detach_guard (workmem_query_ctx_t *c, std::atomic<int> *a) : ctx (c), active (a)
	  {
	    active->fetch_add (1, std::memory_order_relaxed);
	    if (ctx != NULL)
	      {
		workmem_qctx_attach (ctx);
	      }
	  }
	  ~qctx_detach_guard ()
	  {
	    if (ctx != NULL)
	      {
		workmem_qctx_detach (ctx);
	      }
	    active->fetch_sub (1, std::memory_order_release);
	  }
	} qctx_guard (m_qctx, m_active_workers);
#endif
	int c;
	while ((c = m_next_col->fetch_add (1)) < m_attr_cnt)
	  {
	    build_out &o = (*m_outs)[c];
	    try
	      {
		build_column_blob (&thread_ref, (*m_merged)[c], m_max_buckets, m_total_rows, m_qctx_hid, o.blob,
				   o.ndv, o.null_rows);
	      }
	    catch (const std::bad_alloc &)
	      {
		/* leave the blob empty: the coordinator reports a supported column with an empty
		 * blob as ER_OUT_OF_VIRTUAL_MEMORY, failing the request cleanly */
		o.blob.clear ();
	      }
	  }

	/* detach from the coordinator's transaction/connection before the pooled thread goes idle
	 * (see the borrow at the top of execute ()) */
	thread_ref.conn_entry = NULL;
	thread_ref.tran_index = NULL_TRAN_INDEX;
	thread_ref.m_px_orig_thread_entry = NULL;
      }

      void retire () override
      {
	parallel_query::worker_manager *wm = m_wm;
	cubmem::heap_id hid = m_qctx_hid;
	cubmem::alloc_delete (hid, this);
	wm->pop_task ();
      }

    private:
      THREAD_ENTRY *m_parent;
      parallel_query::worker_manager *m_wm;
      workmem_query_ctx_t *m_qctx;
      cubmem::heap_id m_qctx_hid;
      std::atomic<int> *m_active_workers;
      cubmem::vector<col_collector *> *m_merged;
      cubmem::vector<build_out> *m_outs;
      std::atomic<int> *m_next_col;
      int m_attr_cnt;
      int m_max_buckets;
      std::int64_t m_total_rows;
  };

  /* Parallel single-scan multi-column histogram build: scan + merge via parallel_scan_merge_multi,
   * then build each column's blob (2nd-level parallel) and surface its population NDV. *did_parallel
   * is set true iff the parallel path actually ran; otherwise the caller falls back to serial. */
  static int
  parallel_build_multi (THREAD_ENTRY *thread_p, const OID *class_oid, const HFID *hfid, const ATTR_ID *attr_ids,
			const DB_TYPE *attr_types, const int *attr_unique, int attr_cnt, int max_buckets,
			int sample_size, bool with_fullscan, std::uint64_t sample_seed, hist_qctx_scope &qctx_scope,
			double *null_frequency, char **histogram_blob, int *blob_length, INT64 *out_ndv,
			INT64 *out_total_rows, bool *did_parallel, std::int64_t *out_pages_seen = NULL,
			std::int64_t *out_pages_kept = NULL)
  {
    sample_memory memory;
    const cubmem::heap_id qhid = qctx_scope.heap_id ();
    cubmem::vector<col_collector *> merged (qhid);
    struct merged_guard
    {
      cubmem::vector<col_collector *> &vec;
      ~merged_guard ()
      {
	for (col_collector *&col : vec)
	  {
	    delete_col_collector (col);
	    col = NULL;
	  }
      }
    } mguard { merged };
    std::int64_t total_rows = 0;
    double sample_fraction = 1.0;
    int error = parallel_scan_merge_multi (thread_p, class_oid, hfid, attr_ids, attr_types, attr_unique, attr_cnt,
					   sample_size, with_fullscan, sample_seed, memory, qctx_scope, merged,
					   &total_rows, &sample_fraction, did_parallel, out_pages_seen, out_pages_kept);
    if (error != NO_ERROR || !*did_parallel)
      {
	return error;
      }

    if (sample_fraction < 1.0)
      {
	/* the scan visited only sample_fraction of the pages: expand the observed row counts to
	 * population estimates. Ratios (null fraction, MCV shares) are unaffected by the uniform
	 * scale; the per-column NDV switches from the HLL sketch to the Duj1 sample estimator
	 * (see apply_sample_expansion ()). */
	const double inv_fraction = 1.0 / sample_fraction;
	total_rows = (std::int64_t) ((double) total_rows * inv_fraction + 0.5);
	for (int c = 0; c < attr_cnt; c++)
	  {
	    if (merged[c] != NULL)
	      {
		merged[c]->apply_sample_expansion (inv_fraction);
	      }
	  }
      }

    *out_total_rows = total_rows;

    /* 2nd-level parallelism: build each column's blob (group/sort + MCV + bucketize + serialize) on
     * a worker, distributed per column. The scan workers are already released, so reserve a fresh
     * set; each worker builds into a query-context string that the coordinator copies into private
     * memory below. Falls back to a serial build when workers are unavailable. */
    cubmem::vector<build_out> outs (qhid);
    outs.reserve (attr_cnt);
    for (int c = 0; c < attr_cnt; c++)
      {
	outs.emplace_back (qhid);
      }
    bool built_parallel = false;

    if (attr_cnt > 1)
      {
	int bdeg = (attr_cnt < 16) ? attr_cnt : 16;
	parallel_query::worker_manager *bwm = parallel_query::worker_manager::try_reserve_workers (bdeg);
	if (bwm != NULL)
	  {
	    struct bwm_guard_t
	    {
	      parallel_query::worker_manager *&wm;
	      ~bwm_guard_t ()
	      {
		if (wm != NULL)
		  {
		    wm->release_workers ();
		    wm = NULL;
		  }
	      }
	    } bwm_guard { bwm };
	    bdeg = bwm->get_reserved_workers ();
	    if (bdeg >= 2)
	      {
		std::atomic<int> active_workers (0);
		std::atomic<int> next_col (0);
		int pushed = 0;
		for (int t = 0; t < bdeg; t++)
		  {
		    build_task *btask =
			    cubmem::alloc_new<build_task> (qhid, thread_p, bwm, qctx_scope.qctx (), qhid,
							   &active_workers, &merged, &outs, &next_col, attr_cnt,
							   max_buckets, total_rows);
		    if (btask == NULL)
		      {
			/* OOM under the non-throwing operator new: the tasks already pushed still
			 * drain every column via next_col, so a partial push is complete; with
			 * zero pushed, fall through to the serial build below. */
			break;
		      }
		    bwm->push_task (btask);
		    pushed++;
		  }
		bwm->wait_workers ();
		assert (active_workers.load (std::memory_order_acquire) == 0);
		built_parallel = (pushed > 0);
	      }
	  }
      }

    if (!built_parallel)
      {
	for (int c = 0; c < attr_cnt; c++)
	  {
	    try
	      {
		build_column_blob (thread_p, merged[c], max_buckets, total_rows, qctx_scope.heap_id (), outs[c].blob,
				   outs[c].ndv, outs[c].null_rows);
	      }
	    catch (const std::bad_alloc &)
	      {
		/* an empty blob on a supported column is reported as OOM just below */
		outs[c].blob.clear ();
	      }
	  }
      }

    /* coordinator: copy each column's blob into private memory and publish stats. Two failures must
     * abort the whole request rather than report success: (a) a supported column (merged[c] != NULL)
     * whose worker produced an empty blob failed to build it, and (b) a failed private-memory copy
     * below. In either case a "success" return would let the caller persist the column's new
     * NDV/null_frequency over a stale histogram_values blob, mixing old and new stats in one catalog
     * row. Keep looping to delete every merged collector; leftover histogram_blob[] entries are
     * freed by the request handler on the error return. */
    int cerr = NO_ERROR;
    for (int c = 0; c < attr_cnt; c++)
      {
	build_out &o = outs[c];
	if (cerr == NO_ERROR)
	  {
	    if (merged[c] != NULL && o.blob.size () == 0)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 0);
		cerr = ER_OUT_OF_VIRTUAL_MEMORY;
	      }
	    else if (o.blob.size () > 0)
	      {
		histogram_blob[c] = (char *) db_private_alloc (thread_p, o.blob.size ());
		if (histogram_blob[c] == NULL)
		  {
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, o.blob.size ());
		    cerr = ER_OUT_OF_VIRTUAL_MEMORY;
		  }
		else
		  {
		    std::memcpy (histogram_blob[c], o.blob.data (), o.blob.size ());
		    blob_length[c] = (int) o.blob.size ();
		    out_ndv[c] = o.ndv;
		    null_frequency[c] = (total_rows > 0) ? (double) o.null_rows / (double) total_rows : 0.0;
		  }
	      }
	    else
	      {
		/* unsupported column (merged[c] == NULL): no histogram, NDV stays -1 */
		out_ndv[c] = o.ndv;
		null_frequency[c] = (total_rows > 0) ? (double) o.null_rows / (double) total_rows : 0.0;
	      }
	  }
	delete_col_collector (merged[c]);
	merged[c] = NULL;
      }
    return cerr;
  }

  /* Parallel multi-column NDV-only collection: same page-parallel scan + merge as the histogram
   * build, but computes only the population NDV per column (no histogram blob). */
  static int
  parallel_collect_ndv_multi (THREAD_ENTRY *thread_p, const OID *class_oid, const HFID *hfid,
			      const ATTR_ID *attr_ids, const DB_TYPE *attr_types, const int *attr_unique, int attr_cnt,
			      int sample_size, bool with_fullscan, hist_qctx_scope &qctx_scope, INT64 *out_ndv,
			      INT64 *out_total_rows, bool *did_parallel, STATS_NDV_SKETCH_SET **out_sketches)
  {
    sample_memory memory;
    const cubmem::heap_id qhid = qctx_scope.heap_id ();
    cubmem::vector<col_collector *> merged (qhid);
    struct merged_guard
    {
      cubmem::vector<col_collector *> &vec;
      ~merged_guard ()
      {
	for (col_collector *&col : vec)
	  {
	    delete_col_collector (col);
	    col = NULL;
	  }
      }
    } mguard { merged };
    bool sketches_committed = false;
    struct sketch_guard
    {
      STATS_NDV_SKETCH_SET **pp;
      bool *committed;
      ~sketch_guard ()
      {
	if (pp != NULL && !*committed && *pp != NULL)
	  {
	    stats_ndv_sketch_set_free (*pp);
	    *pp = NULL;
	  }
      }
    } sguard { out_sketches, &sketches_committed };
    std::int64_t total_rows = 0;
    double sample_fraction = 1.0;
    /* when the caller wants the HLL sketches (partitioned-class NDV merging), they must cover the
     * whole population -- a sampled sketch would understate the merged NDV -- so sampling is only
     * allowed when no sketches are requested */
    bool force_full = with_fullscan || (out_sketches != NULL);
    int error = parallel_scan_merge_multi (thread_p, class_oid, hfid, attr_ids, attr_types, attr_unique, attr_cnt,
					   sample_size, force_full, 0 /* fixed seed */, memory, qctx_scope, merged,
					   &total_rows, &sample_fraction, did_parallel);
    if (error != NO_ERROR || !*did_parallel)
      {
	return error;
      }

    if (sample_fraction < 1.0)
      {
	/* expand sampled counts to population estimates (see parallel_build_multi) */
	const double inv_fraction = 1.0 / sample_fraction;
	total_rows = (std::int64_t) ((double) total_rows * inv_fraction + 0.5);
	for (int c = 0; c < attr_cnt; c++)
	  {
	    if (merged[c] != NULL)
	      {
		merged[c]->apply_sample_expansion (inv_fraction);
	      }
	  }
      }

    if (out_sketches != NULL)
      {
	cubmem::heap_id skid = cubmem::req_heap_id (SHMEM_ID_CATALOG_REPR);
	*out_sketches = cubmem::alloc_new<stats_ndv_sketch_set> (skid, skid);
	if (*out_sketches == NULL)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (stats_ndv_sketch_set));
	    for (int c2 = 0; c2 < attr_cnt; c2++)
	      {
		delete_col_collector (merged[c2]);
		merged[c2] = NULL;
	      }
	    return ER_OUT_OF_VIRTUAL_MEMORY;
	  }
      }
    *out_total_rows = total_rows;
    for (int c = 0; c < attr_cnt; c++)
      {
	if (merged[c] == NULL)
	  {
	    out_ndv[c] = -1;    /* unsupported type */
	    continue;
	  }
	out_ndv[c] = merged[c]->compute_ndv (total_rows, qhid);
	if (out_sketches != NULL)
	  {
	    try
	      {
		/* the column's hyperloglog and the vector growth allocate through STL, whose
		 * failures arrive as std::bad_alloc: catch them here so OOM fails this request
		 * with an error instead of terminating the server, and so the collectors of the
		 * remaining columns (16 KiB sketch + row reservoir each) are still released.
		 * Copy the HLL onto out_sketches' heap so it outlives qctx_scope. */
		(*out_sketches)->cols.emplace_back (cubmem::heap_id ((*out_sketches)->m_heap_id), attr_ids[c],
						    total_rows - merged[c]->null_rows, merged[c]->m_hll);
	      }
	    catch (const std::bad_alloc &)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 0);
		return ER_OUT_OF_VIRTUAL_MEMORY;
	      }
	  }
	delete_col_collector (merged[c]);
	merged[c] = NULL;
      }
    sketches_committed = true;
    return NO_ERROR;
  }
#endif /* SERVER_MODE */

} // anonymous namespace

/* Heaps one class's histogram scan must read: the class's own heap or -- for a partitioned
 * class, whose own heap holds no rows -- every partition's heap. Feeding the SAME reservoirs
 * from the partition heaps back-to-back is statistically identical to sampling the union. */
static int
histogram_scan_targets (THREAD_ENTRY *thread_p, const OID *class_oid, const HFID *hfid,
			cubmem::vector<std::pair<OID, HFID>> &targets)
{
  OID *parts = NULL;
  int cnt = 0;
  int error = partition_get_partition_oids (thread_p, class_oid, &parts, &cnt);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error;
    }
  if (cnt == 0 || parts == NULL)
    {
      targets.emplace_back (*class_oid, *hfid);
    }
  else
    {
      for (int i = 0; i < cnt; i++)
	{
	  HFID part_hfid;
	  bool part_hfid_found = false;
	  HFID_SET_NULL (&part_hfid);
	  error = heap_get_class_info (thread_p, &parts[i], &part_hfid, NULL, &part_hfid_found);
	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      break;
	    }
	  if (!part_hfid_found)
	    {
	      continue;		/* partition without a heap: nothing to sample */
	    }
	  targets.emplace_back (parts[i], part_hfid);
	}
    }
  if (parts != NULL)
    {
      db_private_free (thread_p, parts);
    }
  return error;
}

int
xhistogram_build_multi_by_fullscan_reservoir (THREAD_ENTRY *thread_p, const OID *class_oid, const HFID *hfid,
    const ATTR_ID *attr_ids, const DB_TYPE *attr_types, const int *attr_unique, int attr_cnt, int max_buckets,
    int sample_size, bool with_fullscan, UINT64 sample_seed, double *null_frequency, char **histogram_blob,
    int *blob_length, INT64 *out_ndv, INT64 *out_total_rows, INT64 *out_pages_seen, INT64 *out_pages_kept,
    CLASS_ATTR_NDV *out_parts)
{
  int error = NO_ERROR;
  int i;
  std::int64_t serial_pages_seen = 0;
  std::int64_t serial_pages_kept = 0;
  std::int64_t total_rows = 0;
  MVCC_SNAPSHOT *snapshot = logtb_get_mvcc_snapshot (thread_p);
  if (snapshot == NULL)
    {
      ASSERT_ERROR ();
      return er_errid ();
    }
  hist_qctx_scope qctx_scope (thread_p);
  const cubmem::heap_id qhid = qctx_scope.heap_id ();

  *out_total_rows = 0;
  if (out_pages_seen != NULL)
    {
      *out_pages_seen = 0;
    }
  if (out_pages_kept != NULL)
    {
      *out_pages_kept = 0;
    }
  for (i = 0; i < attr_cnt; i++)
    {
      histogram_blob[i] = NULL;
      blob_length[i] = 0;
      null_frequency[i] = 0.0;
      out_ndv[i] = -1;		/* -1 = not computed (unsupported type) */
    }

  try
    {
      sample_memory memory;
      cubmem::vector<col_collector *> collectors (qhid, attr_cnt, (col_collector *) NULL);
      struct collectors_guard
      {
	cubmem::vector<col_collector *> &vec;
	~collectors_guard ()
	{
	  for (col_collector *&col : vec)
	    {
	      delete_col_collector (col);
	      col = NULL;
	    }
	}
      } cguard { collectors };
      cubmem::vector<std::pair<OID, HFID>> targets (qhid);
      bool count_partitions = false;
      /* the sketch and the NULL count of each column over the partitions already scanned */
      cubmem::vector<cubsampling::hyperloglog> hll_before (qhid);
      cubmem::vector<std::int64_t> null_rows_before (qhid);

      if (max_buckets < 1)
	{
	  max_buckets = 1;
	}
      if (sample_size <= 0)
	{
	  std::int64_t s = (std::int64_t) HISTOGRAM_SAMPLE_ROWS_PER_BUCKET * max_buckets;
	  if (s < HISTOGRAM_MIN_SAMPLE_ROWS)
	    {
	      s = HISTOGRAM_MIN_SAMPLE_ROWS;
	    }
	  if (s > HISTOGRAM_MAX_SAMPLE_ROWS)
	    {
	      s = HISTOGRAM_MAX_SAMPLE_ROWS;
	    }
	  sample_size = (int) s;
	}

      /* a partitioned class's rows live in the partition heaps; scan those instead of the
       * (row-less) parent heap. One shared reservoir over the partition heaps back-to-back is a
       * uniform sample of the whole table. */
      error = histogram_scan_targets (thread_p, class_oid, hfid, targets);
      if (error != NO_ERROR)
	{
	  return error;
	}

#if defined (SERVER_MODE)
      /* try the page-parallel single scan first; falls through to serial when not applicable.
       * Partitioned classes (several target heaps) take the serial multi-heap loop below. */
      if (targets.size () == 1 && OID_EQ (&targets[0].first, class_oid))
	{
	  bool did_parallel = false;
	  int perr = parallel_build_multi (thread_p, class_oid, hfid, attr_ids, attr_types, attr_unique, attr_cnt,
					   max_buckets, sample_size, with_fullscan, (std::uint64_t) sample_seed,
					   qctx_scope, null_frequency, histogram_blob, blob_length, out_ndv,
					   out_total_rows, &did_parallel, out_pages_seen, out_pages_kept);
	  if (perr != NO_ERROR)
	    {
	      return perr;
	    }
	  if (did_parallel)
	    {
	      return NO_ERROR;
	    }
	}
#endif /* SERVER_MODE */

      /* serial fallback (partitioned classes, SA mode, no free workers): page-sample here too.
       * The fraction is computed over the summed page count of every target heap and the same
       * deterministic per-VPID predicate is applied, so a partitioned table is sampled uniformly
       * across its partitions. The pages are pre-picked from each heap's file allocation bitmap
       * (ftab) and only the picked pages are fixed, so the sampling saves page I/O here exactly
       * like on the parallel path. */
      int serial_npages = 0;
      for (const std::pair<OID, HFID> &tgt : targets)
	{
	  /* allocation metadata only -- see reserve_and_split (): heap_get_num_objects () would
	   * walk every page of every target heap just to refresh best-space statistics */
	  int np = 0;
	  if (file_get_num_user_pages (thread_p, &tgt.second.vfid, &np) == NO_ERROR && np > 0)
	    {
	      /* minus each heap's header page, which the walker skips (see reserve_and_split) */
	      serial_npages += np - 1;
	    }
	  else
	    {
	      er_clear ();
	    }
	}
      const double serial_fraction = histogram_compute_sample_fraction (serial_npages, sample_size, with_fullscan);
      const std::uint64_t serial_threshold =
	      (serial_fraction < 1.0) ? (std::uint64_t) (serial_fraction * (double) UINT64_MAX) : UINT64_MAX;

      /* one collector per column; NULL for unsupported types (their blob stays NULL). Under the
       * engine's non-throwing operator new a failed allocation also yields NULL -- for a SUPPORTED
       * type that is an OOM and must fail the request, not silently drop the column's statistics. */
      memory.keep (memory.reserve (sample_set_bytes (attr_types, attr_cnt, sample_size),
				   sample_set_bytes (attr_types, attr_cnt, sample_size)));
      for (i = 0; i < attr_cnt; i++)
	{
	  collectors[i] = make_col_collector (qhid, attr_ids[i], attr_types[i], (std::size_t) sample_size,
					      (std::uint64_t) sample_seed);
	  if (collectors[i] == NULL && category_of (attr_types[i]) != value_category::unsupported)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (col_collector_t<double>));
	      error = ER_OUT_OF_VIRTUAL_MEMORY;
	      goto cleanup;
	    }
	  if (collectors[i] != NULL && attr_unique != NULL && attr_unique[i])
	    {
	      collectors[i]->unique = true;
	    }
	  if (collectors[i] != NULL && serial_threshold != UINT64_MAX)
	    {
	      collectors[i]->begin_sampled_scan ();
	    }
	}

      /* the caller stores statistics for every partition too: count them here, or it would have to read every partition
       * again. A page sample cannot tell the NDV of one partition. */
      count_partitions = (out_parts != NULL && serial_threshold == UINT64_MAX && !targets.empty ()
			  && !OID_EQ (&targets[0].first, class_oid));
      if (count_partitions)
	{
	  error = stats_alloc_partition_ndv (out_parts, (int) targets.size (), attr_cnt);
	  if (error != NO_ERROR)
	    {
	      goto cleanup;
	    }
	  try
	    {
	      hll_before.resize (attr_cnt);
	      null_rows_before.resize (attr_cnt, 0);
	    }
	  catch (const std::bad_alloc &)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		      (size_t) attr_cnt * cubsampling::hyperloglog::M);
	      error = ER_OUT_OF_VIRTUAL_MEMORY;
	      goto cleanup;
	    }
	}

      /* shared scan over every target heap: each row of the picked pages feeds every column's
       * reservoir. The page set of each heap comes from its ftab, so unpicked pages are never
       * fixed. */
      for (const std::pair<OID, HFID> &tgt : targets)
	{
	  const OID *tgt_oid = &tgt.first;
	  const HFID *tgt_hfid = &tgt.second;
	  std::int64_t tgt_rows = 0;

	  if (count_partitions)
	    {
	      /* feed an empty sketch, to be merged with the one of the partitions before when this one is done */
	      for (i = 0; i < attr_cnt; i++)
		{
		  if (collectors[i] != NULL)
		    {
		      std::swap (hll_before[i], collectors[i]->m_hll);
		      collectors[i]->m_hll.clear ();
		      null_rows_before[i] = collectors[i]->null_rows;
		    }
		}
	    }

	  /* on failure file_get_all_data_sectors () frees what it allocated and leaves the collector empty */
	  FILE_FTAB_COLLECTOR ftab_collector = FILE_FTAB_COLLECTOR_INITIALIZER;
	  if (file_get_all_data_sectors (thread_p, &tgt_hfid->vfid, &ftab_collector) != NO_ERROR)
	    {
	      ASSERT_ERROR_AND_SET (error);
	      goto cleanup;
	    }

	  {
	    struct ftab_guard
	    {
	      THREAD_ENTRY *thr;
	      FILE_FTAB_COLLECTOR *collector;
	      ~ftab_guard ()
	      {
		if (collector->partsect_ftab != NULL)
		  {
		    db_private_free_and_init (thr, collector->partsect_ftab);
		  }
	      }
	    } fguard { thread_p, &ftab_collector };
	    ftab_set tgt_ftab;
	    tgt_ftab.convert (&ftab_collector);
	    if (ftab_collector.partsect_ftab != NULL)
	      {
		db_private_free_and_init (thread_p, ftab_collector.partsect_ftab);
	      }

	    ftab_page_walker walker (std::move (tgt_ftab));
	    walker.set_page_sample (serial_fraction, (std::uint64_t) sample_seed,
				    histogram_scan_should_demote_pages (serial_npages));

	    error = scan_ftab_partition_multi (thread_p, tgt_oid, tgt_hfid, attr_ids, attr_cnt, snapshot, walker,
					       collectors, &tgt_rows, NULL /* abort_flag */);
	    serial_pages_seen += walker.pages_seen ();
	    serial_pages_kept += walker.pages_kept ();
	  }
	  if (error != NO_ERROR)
	    {
	      goto cleanup;
	    }
	  total_rows += tgt_rows;

	  if (count_partitions)
	    {
	      const std::size_t part = &tgt - targets.data ();
	      INT64 *part_values = out_parts->part_ndv + part * STATS_PARTITION_NDV_SIZE (attr_cnt);

	      out_parts->part_oids[part] = *tgt_oid;
	      part_values[0] = tgt_rows;
	      for (i = 0; i < attr_cnt; i++)
		{
		  if (collectors[i] == NULL)
		    {
		      part_values[1 + i] = -1;	/* unsupported type */
		      continue;
		    }
		  const std::int64_t part_nulls = collectors[i]->null_rows - null_rows_before[i];
		  part_values[1 + i] = collectors[i]->estimate_ndv_of_non_null (tgt_rows - part_nulls);
		  collectors[i]->m_hll.merge (hll_before[i]);
		}
	    }
	}

      if (serial_fraction < 1.0 && serial_pages_seen > 0 && serial_pages_kept == 0)
	{
	  /* the deterministic page filter kept no page at all: expanding an empty sample would
	   * overwrite the real statistics with "empty table" values (rows = 0, every NDV = 0), and
	   * retrying with the same seed is a no-op since the filter is deterministic per VPID --
	   * so retry once as a full scan (see parallel_scan_merge_multi for the parallel twin).
	   * The zero-kept pass fixed no data page, so the wasted work is the ftab walk only. */
	  er_log_debug (ARG_FILE_LINE,
			"histogram serial scan: page filter kept 0 of %lld data pages; retrying as a full scan\n",
			(long long) serial_pages_seen);
	  for (i = 0; i < attr_cnt; i++)
	    {
	      delete_col_collector (collectors[i]);
	      collectors[i] = NULL;
	    }
	  memory.release ();
	  return xhistogram_build_multi_by_fullscan_reservoir (thread_p, class_oid, hfid, attr_ids, attr_types,
		 attr_unique, attr_cnt, max_buckets, sample_size,
		 true /* with_fullscan */, sample_seed, null_frequency,
		 histogram_blob, blob_length, out_ndv, out_total_rows,
		 out_pages_seen, out_pages_kept, out_parts);
	}

      if (out_pages_seen != NULL)
	{
	  *out_pages_seen = serial_pages_seen;
	}
      if (out_pages_kept != NULL)
	{
	  *out_pages_kept = serial_pages_kept;
	}

      if (serial_fraction < 1.0 && serial_pages_kept > 0)
	{
	  /* expand the sampled counts to population estimates -- by the fraction the scan actually
	   * realized (kept/seen pages), not the metadata estimate (see parallel_scan_merge_multi) */
	  const double inv_fraction = (double) serial_pages_seen / (double) serial_pages_kept;
	  total_rows = (std::int64_t) ((double) total_rows * inv_fraction + 0.5);
	  for (i = 0; i < attr_cnt; i++)
	    {
	      if (collectors[i] != NULL)
		{
		  collectors[i]->apply_sample_expansion (inv_fraction);
		}
	    }
	}

      *out_total_rows = total_rows;
      for (i = 0; i < attr_cnt; i++)
	{
	  if (collectors[i] == NULL)
	    {
	      continue;
	    }
	  histogram_blob[i] = collectors[i]->build (thread_p, max_buckets, total_rows, &blob_length[i], qhid);
	  if (histogram_blob[i] == NULL)
	    {
	      /* A supported column whose histogram blob failed to build (OOM / serialization). Fail the
	       * whole request: reporting success here lets the caller persist this column's new NDV and
	       * null_frequency while the stale histogram_values blob remains, mixing old and new stats in
	       * one catalog row. (An all-null column still yields a valid header-only blob, not NULL.) */
	      error = er_errid ();
	      if (error == NO_ERROR)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
		  error = ER_GENERIC_ERROR;
		}
	      goto cleanup;
	    }
	  out_ndv[i] = collectors[i]->ndv;
	  if (total_rows > 0)
	    {
	      null_frequency[i] = (double) collectors[i]->null_rows / (double) total_rows;
	    }
	  if (blob_length[i] <= 0)
	    {
	      db_private_free_and_init (thread_p, histogram_blob[i]);
	      histogram_blob[i] = NULL;
	    }
	}
      error = NO_ERROR;

cleanup:
      for (i = 0; i < attr_cnt; i++)
	{
	  delete_col_collector (collectors[i]);
	  collectors[i] = NULL;
	}
      if (error != NO_ERROR && out_parts != NULL)
	{
	  stats_free_partition_ndv (out_parts);
	}
      return error;
    }
  catch (const std::bad_alloc &)
    {
      for (i = 0; i < attr_cnt; i++)
	{
	  if (histogram_blob[i] != NULL)
	    {
	      db_private_free_and_init (thread_p, histogram_blob[i]);
	      blob_length[i] = 0;
	    }
	}
      if (out_parts != NULL)
	{
	  stats_free_partition_ndv (out_parts);
	}
      return cubmem::ensure_out_of_memory_error ();
    }
}

/* target rows per column for the NDV reservoir (cf. PR #7228 STATS_NDV_TARGET_SAMPLE_ROWS) */
#define STATS_NDV_RESERVOIR_ROWS 30000

namespace
{
  /* Unified 64-bit HLL hash of a DB_VALUE for distinct counting; false on unsupported/NULL.
   * MUST hash exactly like the parallel collectors' extract<T> () (integer/datetime: hll_mix64,
   * float/double: hll_hash_double, string/bit: hll_hash_bytes, NUMERIC: exact coefficient bytes
   * + scale) -- partition sketches from the serial and parallel paths are merged together by
   * stats_update_partitioned_statistics (), so the same value must set the same HLL register
   * regardless of which path scanned the partition. */
  bool
  ndv_hll_hash (const DB_VALUE *v, value_category cat, std::uint64_t &h)
  {
    switch (cat)
      {
      case value_category::integer:
      {
	std::int64_t out;
	switch (DB_VALUE_TYPE (v))
	  {
	  case DB_TYPE_SHORT:
	    out = db_get_short (v);
	    break;
	  case DB_TYPE_INTEGER:
	    out = db_get_int (v);
	    break;
	  case DB_TYPE_BIGINT:
	    out = db_get_bigint (v);
	    break;
	  case DB_TYPE_ENUMERATION:
	    out = db_get_enum_short (v);
	    break;
	  default:
	    return false;
	  }
	h = cubsampling::hll_mix64 ((std::uint64_t) out);
	return true;
      }
      case value_category::real:
      {
	if (DB_VALUE_TYPE (v) == DB_TYPE_NUMERIC)
	  {
	    /* exact coefficient bytes + scale; see hll_hash_numeric_exact () */
	    return hll_hash_numeric_exact (v, h);
	  }

	double out;
	switch (DB_VALUE_TYPE (v))
	  {
	  case DB_TYPE_FLOAT:
	    out = static_cast<double> (db_get_float (v));
	    break;
	  case DB_TYPE_DOUBLE:
	    out = db_get_double (v);
	    break;
	  case DB_TYPE_MONETARY:
	    out = db_get_monetary (v)->amount;
	    break;
	  default:
	    return false;
	  }
	h = cubsampling::hll_hash_double (out);
	return true;
      }
      case value_category::string:
      {
	const char *s;
	int len;
	const DB_TYPE t = DB_VALUE_TYPE (v);
	if (t == DB_TYPE_BIT || t == DB_TYPE_VARBIT)
	  {
	    int bitlen = 0;
	    s = db_get_bit (v, &bitlen);
	    len = (bitlen + 7) / 8;
	  }
	else
	  {
	    if (!TP_IS_CHAR_TYPE (t))
	      {
		/* as extract<std::string_view> (): not a string value, whatever the request says */
		assert (false);
		return false;
	      }
	    s = db_get_string (v);
	    /* must hash exactly the bytes extract<std::string_view> () keys on: same helper */
	    len = hist::string_key_size_for_column (t, s, db_get_string_size (v));
	  }
	if (s == NULL || len < 0)
	  {
	    return false;
	  }
	h = cubsampling::hll_hash_bytes (s, static_cast<std::size_t> (len));
	return true;
      }
      case value_category::datetime:
      {
	std::uint64_t out;
	switch (DB_VALUE_TYPE (v))
	  {
	  case DB_TYPE_TIME:
	    out = (std::uint64_t) (*db_get_time (v));
	    break;
	  case DB_TYPE_DATE:
	    out = (std::uint64_t) (*db_get_date (v));
	    break;
	  case DB_TYPE_TIMESTAMP:
	  case DB_TYPE_TIMESTAMPLTZ:
	    out = (std::uint64_t) (*db_get_timestamp (v));
	    break;
	  case DB_TYPE_TIMESTAMPTZ:
	    out = (std::uint64_t) (db_get_timestamptz (v)->timestamp);
	    break;
	  case DB_TYPE_DATETIME:
	  case DB_TYPE_DATETIMELTZ:
	  {
	    DB_DATETIME *dt = db_get_datetime (v);
	    out = ((std::uint64_t) dt->date << 32) | (std::uint64_t) dt->time;
	    break;
	  }
	  case DB_TYPE_DATETIMETZ:
	  {
	    DB_DATETIMETZ *dtz = db_get_datetimetz (v);
	    out = ((std::uint64_t) dtz->datetime.date << 32) | (std::uint64_t) dtz->datetime.time;
	    break;
	  }
	  case DB_TYPE_OID:	/* object column; must pack exactly like extract<std::uint64_t> () */
	  {
	    const OID *oid = db_get_oid (v);
	    if (oid == NULL)
	      {
		return false;
	      }
	    out = ((std::uint64_t) (std::uint32_t) oid->pageid << 32)
		  | ((std::uint64_t) (std::uint16_t) oid->slotid << 16) | (std::uint64_t) (std::uint16_t) oid->volid;
	    break;
	  }
	  default:
	    return false;
	  }
	h = cubsampling::hll_mix64 (out);
	return true;
      }
      default:
	return false;
      }
  }
} // anonymous namespace

int
xstats_collect_ndv_by_fullscan_reservoir (THREAD_ENTRY *thread_p, const OID *class_oid, const HFID *hfid,
    const ATTR_ID *attr_ids, const DB_TYPE *attr_types, int attr_cnt, bool with_fullscan,
    INT64 *out_ndv, INT64 *out_total_rows, STATS_NDV_SKETCH_SET **out_sketches)
{

  HEAP_SCANCACHE scan_cache;
  HEAP_CACHE_ATTRINFO attr_info;
  RECDES recdes;
  OID inst_oid;
  OID scan_class_oid;
  SCAN_CODE sc;
  int error = NO_ERROR;
  int i;
  bool scancache_inited = false;
  bool attrinfo_inited = false;
  MVCC_SNAPSHOT *snapshot = logtb_get_mvcc_snapshot (thread_p);

  *out_total_rows = 0;
  if (out_sketches != NULL)
    {
      *out_sketches = NULL;
    }
  if (snapshot == NULL)
    {
      ASSERT_ERROR ();
      return er_errid ();
    }

  hist_qctx_scope qctx_scope (thread_p);
  const cubmem::heap_id qhid = qctx_scope.heap_id ();
  try
    {
#if defined (SERVER_MODE)
      /* try the page-parallel scan first; falls through to the serial scan when not applicable */
      {
	bool did_parallel = false;
	/* full scans need only the HLL sketches (a per-worker row reservoir would be waste), but a
	 * page-sampled scan estimates NDV with Duj1 from the merged row sample -- give it a reservoir.
	 * Sketch requests force a full scan inside, so they never need one. */
	int ndv_sample_cap = (out_sketches == NULL && !with_fullscan) ? STATS_NDV_RESERVOIR_ROWS : 0;
	int perr = parallel_collect_ndv_multi (thread_p, class_oid, hfid, attr_ids, attr_types, NULL /* attr_unique */,
					       attr_cnt, ndv_sample_cap, with_fullscan, qctx_scope, out_ndv,
					       out_total_rows, &did_parallel, out_sketches);
	if (perr != NO_ERROR)
	  {
	    return perr;
	  }
	if (did_parallel)
	  {
	    return NO_ERROR;
	  }
      }
#endif /* SERVER_MODE */

      cubmem::vector<value_category> cats (qhid, attr_cnt);
      cubmem::vector<cubsampling::hyperloglog> hlls (qhid, attr_cnt);
      cubmem::vector<INT64> nn (qhid, attr_cnt, 0);	/* exact non-null rows per column */
      for (i = 0; i < attr_cnt; i++)
	{
	  cats[i] = category_of (attr_types[i]);
	  out_ndv[i] = -1;		/* unsupported / not computed by default */
	}

      PAGEID ndv_cur_pageid = NULL_PAGEID;
      short ndv_cur_volid = -1;

      error = heap_scancache_start (thread_p, &scan_cache, hfid, class_oid, true /* cache_last_fix_page */, snapshot);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return error;
	}
      scancache_inited = true;

      error = heap_attrinfo_start (thread_p, class_oid, attr_cnt, attr_ids, &attr_info);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto cleanup;
	}
      attrinfo_inited = true;

      OID_SET_NULL (&inst_oid);
      scan_class_oid = *class_oid;

      while (true)
	{
	  /* reset recdes before every fetch (mirrors the executor's heap scan): a stale PEEK
	   * pointer left by the previous row makes heap_get_visible_version_from_log () treat
	   * recdes as a caller-supplied buffer and fail with S_DOESNT_FIT when a concurrently
	   * updated row's visible version must be read from the undo log */
	  recdes.data = NULL;
	  sc =
		  heap_next (thread_p, hfid, &scan_class_oid, &inst_oid, &recdes, &scan_cache, PEEK,
			     HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	  if (sc != S_SUCCESS)
	    {
	      break;
	    }
	  if (inst_oid.pageid != ndv_cur_pageid || inst_oid.volid != ndv_cur_volid)
	    {
	      bool ndv_continue_checking = true;

	      ndv_cur_pageid = inst_oid.pageid;
	      ndv_cur_volid = inst_oid.volid;
	      if (logtb_is_interrupted (thread_p, true, &ndv_continue_checking))
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
		  error = ER_INTERRUPTED;
		  goto cleanup;
		}
	    }
	  (*out_total_rows)++;

	  error = heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &recdes, &attr_info);
	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      goto cleanup;
	    }

	  for (i = 0; i < attr_cnt; i++)
	    {
	      if (cats[i] == value_category::unsupported)
		{
		  continue;
		}
	      DB_VALUE *v = attrinfo_value_at (&attr_info, i, attr_ids[i]);
	      if (v == NULL || DB_IS_NULL (v))
		{
		  continue;		/* NULLs do not feed the NDV reservoir */
		}
	      std::uint64_t h;
	      if (ndv_hll_hash (v, cats[i], h))
		{
		  hlls[i].add_hash (h);
		  nn[i]++;
		}
	    }
	}

      if (sc != S_END)
	{
	  /* make sure an er message exists: ER_FAILED alone reaches the client as "(null)" */
	  if (er_errid () == NO_ERROR)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	    }
	  ASSERT_ERROR_AND_SET (error);
	  goto cleanup;
	}

      /* per-column NDV from the HyperLogLog sketch (frequency-blind; matches the parallel path) */
      if (out_sketches != NULL)
	{
	  cubmem::heap_id skid = cubmem::req_heap_id (SHMEM_ID_CATALOG_REPR);
#if defined (SERVER_MODE)
	  *out_sketches = cubmem::alloc_new<stats_ndv_sketch_set> (skid, skid);
#else
	  *out_sketches = new stats_ndv_sketch_set (skid);
#endif
	  if (*out_sketches == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (stats_ndv_sketch_set));
	      error = ER_OUT_OF_VIRTUAL_MEMORY;
	      goto cleanup;
	    }
	}
      for (i = 0; i < attr_cnt; i++)
	{
	  if (cats[i] == value_category::unsupported)
	    {
	      continue;
	    }
	  INT64 n_nn = nn[i];
	  if (n_nn == 0)
	    {
	      out_ndv[i] = 0;       /* all-NULL column */
	    }
	  else
	    {
	      INT64 v = (INT64) (hlls[i].estimate () + 0.5);
	      if (v < 1)
		{
		  v = 1;
		}
	      if (v > n_nn)
		{
		  v = n_nn;
		}
	      out_ndv[i] = v;
	    }
	  if (out_sketches != NULL)
	    {
	      try
		{
		  /* same STL-allocation exposure as the parallel path: fail this request with an
		   * error instead of letting std::bad_alloc terminate the server */
		  (*out_sketches)->cols.emplace_back (cubmem::heap_id ((*out_sketches)->m_heap_id), attr_ids[i], n_nn,
						      hlls[i]);
		}
	      catch (const std::bad_alloc &)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 0);
		  stats_ndv_sketch_set_free (*out_sketches);
		  *out_sketches = NULL;
		  error = ER_OUT_OF_VIRTUAL_MEMORY;
		  goto cleanup;
		}
	    }
	}

      error = NO_ERROR;
    }
  catch (const std::bad_alloc &)
    {
      if (out_sketches != NULL && *out_sketches != NULL)
	{
	  stats_ndv_sketch_set_free (*out_sketches);
	  *out_sketches = NULL;
	}
      error = cubmem::ensure_out_of_memory_error ();
    }

cleanup:
  if (attrinfo_inited)
    {
      heap_attrinfo_end (thread_p, &attr_info);
    }
  if (scancache_inited)
    {
      (void) heap_scancache_end (thread_p, &scan_cache);
    }
  return error;
}


bool
xstats_ndv_type_is_supported (DB_TYPE type)
{
  return category_of (type) != value_category::unsupported;
}

int
stats_ndv_sketch_set_merge (STATS_NDV_SKETCH_SET **dst_p, const STATS_NDV_SKETCH_SET *src)
{
  if (src == NULL)
    {
      return NO_ERROR;
    }
  bool created_dst = (*dst_p == NULL);
  try
    {
      if (created_dst)
	{
	  cubmem::heap_id skid = cubmem::req_heap_id (SHMEM_ID_CATALOG_REPR);
#if defined (SERVER_MODE)
	  *dst_p = cubmem::alloc_new<stats_ndv_sketch_set> (skid, skid);
#else
	  *dst_p = new stats_ndv_sketch_set (skid);
#endif
	  if (*dst_p == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (stats_ndv_sketch_set));
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	}
      for (const stats_ndv_sketch_set::column &sc : src->cols)
	{
	  stats_ndv_sketch_set::column *dc = NULL;
	  for (stats_ndv_sketch_set::column &c : (*dst_p)->cols)
	    {
	      if (c.id == sc.id)
		{
		  dc = &c;
		  break;
		}
	    }
	  if (dc == NULL)
	    {
	      (*dst_p)->cols.emplace_back (cubmem::heap_id ((*dst_p)->m_heap_id), sc.id, sc.non_null_rows, sc.hll);
	    }
	  else
	    {
	      dc->hll.merge (sc.hll);	/* register-wise max == one sketch over both partitions */
	      dc->non_null_rows += sc.non_null_rows;
	    }
	}
    }
  catch (const std::bad_alloc &)
    {
      if (created_dst && *dst_p != NULL)
	{
	  stats_ndv_sketch_set_free (*dst_p);
	  *dst_p = NULL;
	}
      return cubmem::ensure_out_of_memory_error ();
    }
  return NO_ERROR;
}

INT64
stats_ndv_sketch_set_estimate (const STATS_NDV_SKETCH_SET *set, ATTR_ID attr_id)
{
  if (set == NULL)
    {
      return -1;
    }
  for (const stats_ndv_sketch_set::column &c : set->cols)
    {
      if (c.id == attr_id)
	{
	  if (c.non_null_rows <= 0)
	    {
	      return 0;		/* all-NULL column */
	    }
	  INT64 v = (INT64) (c.hll.estimate () + 0.5);
	  if (v < 1)
	    {
	      v = 1;
	    }
	  if (v > c.non_null_rows)
	    {
	      v = c.non_null_rows;
	    }
	  return v;
	}
    }
  return -1;			/* no sketch for this column (unsupported type) */
}

void
stats_ndv_sketch_set_free (STATS_NDV_SKETCH_SET *set)
{
  if (set == NULL)
    {
      return;
    }
#if defined (SERVER_MODE)
  HL_HEAPID hid = set->m_heap_id;
  cubmem::alloc_delete (hid, set);
#else
  delete set;
#endif
}
