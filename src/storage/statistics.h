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
 * STATISTICS.h -
 */

#ifndef _STATISTICS_H_
#define _STATISTICS_H_

#ident "$Id$"

#include <stdio.h>
#include "dbtype_def.h"
#include "storage_common.h"
#include "object_domain.h"

#define STATS_WITH_FULLSCAN  true
#define STATS_WITH_SAMPLING  false

/* progress of UPDATE STATISTICS ON ALL CLASSES reported to the server event log */
#define STATS_PROGRESS_STATISTICS 0	/* phase: class statistics */
#define STATS_PROGRESS_HISTOGRAM  1	/* phase: histograms */
#define STATS_PROGRESS_STARTED    0	/* state */
#define STATS_PROGRESS_FINISHED   1	/* state */

#define STATS_SAMPLING_THRESHOLD 5000	/* sampling trial count */
#define STATS_SAMPLING_LEAFS_MAX 5000	/* sampling leaf pages */

/* disk-resident elements of pkeys[] field */
#define BTREE_STATS_PKEYS_NUM      8
#define BTREE_STATS_RESERVED_NUM   4

#define STATS_MIN_MAX_SIZE    sizeof(DB_DATA)

#define STATS_MAX_PRECISION	4000	/* max precision of char for getting statistics */

/* Hand an INT64 statistic to a consumer that still speaks int (public API, page estimates):
 * saturate instead of wrapping. (CBRD-27140) */
#define STATS_CLAMP_TO_INT(x) \
  ((x) < 0 ? 0 : ((x) > (INT64) INT_MAX ? INT_MAX : (int) (x)))

/* free_and_init routine */
#define stats_free_statistics_and_init(stats) \
  do \
    { \
      stats_free_statistics ((stats)); \
      (stats) = NULL; \
    } \
  while (0)

#define stats_free_histogram_and_init_and_set_null(histogram) \
  do \
    { \
      stats_free_histogram_and_init (histogram); \
      (histogram) = NULL; \
    } \
  while (0)

/* B+tree statistical information */
typedef struct btree_stats BTREE_STATS;
struct btree_stats
{
  BTID btid;
  int leafs;			/* number of leaf pages including overflow pages */
  int pages;			/* number of total pages */
  int height;			/* the height of the B+tree */
  INT64 keys;			/* number of keys; INT64 so an index past 2^31 keys keeps a sane count (CBRD-27140) */
  int has_function;		/* is a function index */
  TP_DOMAIN *key_type;		/* The key type for the B+tree */
  int pkeys_size;		/* pkeys array size */
  INT64 *pkeys;			/* partial keys info for example: index (a, b, ..., x) pkeys[0] -> # of {a} pkeys[1] ->
				 * # of {a, b} ... pkeys[pkeys_size-1] -> # of {a, b, ..., x} */

#if 0				/* reserved for future use */
  int reserved[BTREE_STATS_RESERVED_NUM];
#endif
};

/* Statistical Information about the attribute */
typedef struct attr_stats ATTR_STATS;
struct attr_stats
{
  int id;
  DB_TYPE type;
  int n_btstats;		/* number of B+tree statistics information */
  BTREE_STATS *bt_stats;	/* pointer to array of BTREE_STATS[n_btstats] */
  INT64 ndv;			/* Number of Distinct Values of column */
};

/* Statistical Information about the class */
typedef struct class_stats CLASS_STATS;
struct class_stats
{
  unsigned int time_stamp;	/* the time stamped when the stat info updated; used to get up-to-date stat info */
  INT64 heap_num_objects;	/* cardinality of the class; number of instances the class has */
  int heap_num_pages;		/* number of pages the class occupy */
  int n_attrs;			/* number of attributes; size of the attr_stats[] */
  ATTR_STATS *attr_stats;	/* pointer to the array of attribute statistics */
};

typedef struct hist_stats HIST_STATS;
struct hist_stats
{
  int n_attrs;			/* number of attributes; size of the histogram[] */
  int *attr_ids;		/* column id per slot -- consumers must match by id, NOT by the
				 * position of the id in CLASS_STATS.attr_stats: that array is not
				 * kept in attribute order after schema updates */
  DB_VALUE **histogram;		/* column histogram , null if not exists */
  double *null_frequency;	/* column null frequency , 0 if not exists */
  unsigned int class_stats_time_stamp;	/* STATS_CLASS_TIME_STAMP () of the class statistics it was read with */
  bool from_catalog;		/* true if it may stay while the time stamp stays: read from the catalog
				 * (stats_get_histogram ()) and, under the time stamp 0, found no entry; false
				 * for the empty cache CREATE TABLE leaves and for a cache that found entries
				 * under the time stamp 0, which are read again with the statistics */
};

#define STATS_CLASS_TIME_STAMP(stats) ((stats) != NULL ? (stats)->time_stamp : 0)

/* the columns of _db_histogram one QST_GET_HISTOGRAMS request reads of each row, in this order */
enum
{
  STATS_HISTOGRAM_NULL_FREQUENCY,
  STATS_HISTOGRAM_VALUES,
  STATS_HISTOGRAM_N_VALUES
};

/* Statistical Information about the attribute NDV */
typedef struct attr_ndv ATTR_NDV;
struct attr_ndv
{
  int id;			/* column id */
  INT64 ndv;			/* Number of Distinct Values of column */
};

typedef struct class_attr_ndv CLASS_ATTR_NDV;
struct class_attr_ndv
{
  int attr_cnt;			/* column id */
  ATTR_NDV *attr_ndv;		/* Number of Distinct Values of column */
  INT64 total_rows;		/* row count of the scan attr_ndv comes from (unused when attr_cnt is 0); on the
				 * wire it rides in the trailing sentinel ATTR_NDV entry's ndv field */

  /* what the same scan counted in each partition, for a partitioned class; none (0, NULL, NULL) when the scan did not
   * count them (a page sample). Both arrays are malloc'ed: stats_free_partition_ndv () */
  int part_cnt;
  OID *part_oids;		/* [part_cnt] */
  INT64 *part_ndv;		/* STATS_PARTITION_NDV_SIZE () values for each partition: its row count, then the NDV of
				 * each column in the order of attr_ndv */
};
#define CLASS_ATTR_NDV_INITIALIZER	{0, NULL, 0, 0, NULL, NULL}

/* number of values part_ndv holds for one partition */
#define STATS_PARTITION_NDV_SIZE(attr_cnt)	(1 + (attr_cnt))

extern int stats_alloc_partition_ndv (CLASS_ATTR_NDV * class_attr_ndv, int part_cnt, int attr_cnt);
extern void stats_free_partition_ndv (CLASS_ATTR_NDV * class_attr_ndv);

/* Sample statistics fed to the NDV estimator (CBRD-26667). Population NDV is
 * extrapolated from a uniform sample's distinct/singleton counts. */
typedef struct stats_ndv_sample_input STATS_NDV_SAMPLE_INPUT;
struct stats_ndv_sample_input
{
  INT64 sample_rows;		/* rows in sample; includes null rows; weight not applied */
  INT64 sample_nulls;		/* null rows in sample for this column */
  INT64 sample_distinct;	/* d: distinct non-null values in the sample */
  INT64 sample_singleton;	/* f1: distinct values that appear exactly once in the sample */
  int sampling_weight;		/* expansion factor: estimated population non-null rows / sample non-null rows */
  INT64 total_nn_rows;		/* exact population non-null rows; when > 0 it is used directly as N_nn
				 * (full reservoir scan knows it exactly), bypassing the lossy integer-weight
				 * reconstruction. 0 => fall back to sample_rows * sampling_weight. */
};

/* NDV (number of distinct values) estimator from a sample (statistics_ndv.c). Pure
 * math; usable on client and server. Deliberately NOT tied to the query path. */
extern INT64 stats_estimate_ndv_from_sample (const STATS_NDV_SAMPLE_INPUT * in);

/* MCV selection. Decides how many of the
 * top-frequency candidate values (sorted by descending count) genuinely qualify as MCVs.
 * Pure math; usable on client and server. Returns the number of leading candidates to keep.
 *   mcv_counts  : per-candidate sample counts, sorted descending; length num_candidates
 *   stadistinct : estimated population NDV (non-null), > 0
 *   stanullfrac : null fraction of the population (0 when analyzing in non-null space)
 *   samplerows  : non-null rows examined in the sample (reservoir non-null size)
 *   totalrows   : population non-null rows */
extern int stats_analyze_mcv_list (const INT64 * mcv_counts, int num_candidates, double stadistinct,
				   double stanullfrac, INT64 samplerows, double totalrows);

#if !defined(SERVER_MODE)
extern int stats_get_statistics (OID * classoid, unsigned int timestamp, CLASS_STATS ** stats_p);
extern int stats_get_statistics_or_error (OID * classoid, unsigned int timestamp, CLASS_STATS ** stats_p);
extern void stats_free_statistics (CLASS_STATS * stats);
extern void stats_dump (const char *classname, FILE * fp);
extern void stats_ndv_dump (const char *classname, FILE * fp);
#endif /* !SERVER_MODE */

#endif /* _STATISTICS_H_ */
