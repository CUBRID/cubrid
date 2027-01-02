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
 * histogram_cl.cpp - Histogram Client Library implementation
 */


#include "dbtype_def.h"
#include "histogram_cl.hpp"
#include "db.h"
#include "histogram_builder.hpp"
#include "network_interface_cl.h"
#include "work_space.h"
#include "thread_compat.hpp"
#include "db_query.h"
#include "locator_cl.h"
#include "schema_manager.h"
#include "schema_system_catalog_constants.h"
#include <stdio.h>
#include <stdbool.h>
#include <cmath>
#include <chrono>
#include <new>
#include <random>
#include <string>
#include <vector>
#include <algorithm>
#include <new>
#include <utility>
#include "parser.h"
#include "class_object.h"
#include "object_accessor.h"
#include "authenticate.h"
#include "query_planner.h"
#include "string_regex.hpp"
#include "language_support.h"
#include "error_manager.h"
#include "system_parameter.h"
#include "memory_hash.h"
#include "object_representation.h"
#include "intl_support.h"
#include <cstring>

static bool histogram_extract_key (const DB_VALUE *db_val, DB_TYPE column_type, hist::histogram_key &key);
static int store_one_histogram (MOP classop, const char *attr_name, char *blob, int blob_length, double null_freq,
				bool with_fullscan);
static bool string_values_equal_under_collation_unshielded (std::string_view v1, std::string_view v2, int codeset,
    int collation);
static int string_values_compare_under_collation_unshielded (std::string_view v1, std::string_view v2, int codeset,
    int collation, bool *failed);
static void histogram_lhs_string_domain (PT_NODE *lhs, int fallback_codeset, int fallback_collation,
    int *codeset, int *collation);
static bool mcv_join_parts_str (const hist::HistogramReader &r1, const hist::HistogramReader &r2,
				PT_NODE *lhs, PT_NODE *rhs,
				double &matchprodfreq, double &matchfreq1, double &matchfreq2,
				int &nmatches1, int &nmatches2);

/*
 * analyze_classes ()
 *
 * return: NO_ERROR if successful, otherwise an error code
 *   thread_p(in): thread pointer
 *   tbl_name(in): table name
 *   attr_name(in): attribute name
 *   max_number_of_buckets(in): maximum number of buckets
 *   with_fullscan(in): true iff WITH FULLSCAN
 *   classop(in): class object pointer
 */
int
analyze_classes (THREAD_ENTRY *thread_p, const char *tbl_name, const char *attr_name, int max_number_of_buckets,
		 bool with_fullscan, MOP classop)
{
  /* New path: a single server request performs a full heap scan, draws a fixed-size
   * reservoir sample, builds the histogram (and exact null frequency) server-side, and
   * returns the blob. No client SQL query is executed. with_fullscan forces a full heap
   * scan; without it a large heap may be page-sampled server-side. (see histogram_sampler_sr) */
  return analyze_classes_by_reservoir (thread_p, tbl_name, attr_name, max_number_of_buckets,
				       with_fullscan ? 1 : 0, classop);
}

/* true iff `attr_id` is the sole column of a UNIQUE or PRIMARY KEY constraint on `classop`. Such a
 * column's non-null values are all distinct, so its NDV equals its non-null row count and the server
 * can skip the HyperLogLog sketch. (db_attribute_is_unique () is unsuitable here: it is also true
 * for members of a composite key, whose individual column is not distinct.) */
static bool
attr_is_single_col_unique (MOP classop, int attr_id)
{
  for (DB_CONSTRAINT *con = db_get_constraints (classop); con != NULL; con = db_constraint_next (con))
    {
      DB_CONSTRAINT_TYPE ct = db_constraint_type (con);
      if (ct != DB_CONSTRAINT_UNIQUE && ct != DB_CONSTRAINT_PRIMARY_KEY)
	{
	  continue;
	}
      DB_ATTRIBUTE **cattrs = db_constraint_attributes (con);
      if (cattrs != NULL && cattrs[0] != NULL && cattrs[1] == NULL && db_attribute_id (cattrs[0]) == attr_id)
	{
	  return true;
	}
    }
  return false;
}

/*
 * analyze_classes_by_reservoir () - server-side full-scan reservoir histogram collection.
 *   Sends one server request that scans the heap, reservoir-samples the attribute, builds
 *   the histogram blob and computes the exact null frequency; stores both in _db_histogram.
 */
int
analyze_classes_by_reservoir (THREAD_ENTRY *thread_p, const char *tbl_name, const char *attr_name,
			      int max_number_of_buckets, int with_fullscan, MOP classop)
{
  int error = NO_ERROR;
  OID *class_oid;
  DB_ATTRIBUTE *att;
  int attr_id;
  DB_TYPE attr_type;
  double null_frequency = 0.0;
  char *histogram_blob = NULL;
  int histogram_total_length = 0;

  att = db_get_attribute (classop, attr_name);
  if (att == NULL)
    {
      ASSERT_ERROR ();
      return er_errid ();
    }
  attr_id = db_attribute_id (att);
  attr_type = db_attribute_type (att);

  class_oid = ws_oid (classop);
  if (class_oid == NULL || OID_ISNULL (class_oid))
    {
      return ER_FAILED;
    }

  /* server builds the histogram by full-scan reservoir sampling; sample_size 0 -> default */
  int attr_unique = attr_is_single_col_unique (classop, attr_id) ? 1 : 0;
  error = histogram_build_by_reservoir_request (class_oid, attr_id, (int) attr_type, attr_unique, max_number_of_buckets,
	  0, with_fullscan, 0 /* fixed seed */, &null_frequency, &histogram_blob, &histogram_total_length);
  if (error != NO_ERROR)
    {
      if (histogram_blob != NULL)
	{
	  free (histogram_blob);
	}
      return error;
    }

  /* Store the exact null frequency AND the histogram blob together in a single object template
   * (one dbt_edit + one flush) so a failure never leaves a mixed catalog row -- a new
   * null_frequency alongside the previous histogram blob. Mirrors the multi-column path. */
  error = store_one_histogram (classop, attr_name, histogram_blob, histogram_total_length, null_frequency,
			       with_fullscan != 0);

  if (histogram_blob != NULL)
    {
      free (histogram_blob);
    }
  return error;
}


/*
 * get_histogram_for_write () - locate a column's _db_histogram entry for updating, taking the X
 *   lock on the row right at the index lookup instead of the S-then-X of db_get_histogram ().
 *
 * Note (CBRD-27369): store_one_histogram () read the row with db_get_histogram () (an S lock held
 *   to commit) and then wrote it (X) -- concurrent collectors on the same table deadlocked on
 *   that S -> X upgrade.  A plain DB_FETCH_WRITE would not do: btree_find_unique () is fixed to
 *   S_SELECT_WITH_LOCK, so it still S-locks first and upgrades in the fetch (seen as S holders on
 *   _db_histogram rows with concurrent UPDATE STATISTICS ON ALL CLASSES).  The for-update lookup
 *   asks the index for X (S_UPDATE), so two collectors contend X vs X on the row, which just
 *   serializes (no upgrade cycle).
 */
static int
get_histogram_for_write (MOP classop, const char *attr_name, DB_OBJECT **histogram_obj)
{
  int au_save;
  DB_OBJECT *histogram_class;
  DB_VALUE value[2];
  DB_VALUE *value_ptrs[2] = { &value[0], &value[1] };
  const char *search_attrs[2] = { "class_of", "key_attr" };

  *histogram_obj = NULL;

  histogram_class = sm_find_class (CT_HISTOGRAM_NAME);
  if (histogram_class == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_MISSING_OR_INVALID_CATALOG, 0);
      return ER_BO_MISSING_OR_INVALID_CATALOG;
    }

  db_make_object (&value[0], classop);
  db_make_string (&value[1], attr_name);

  /* internal catalog write; bypass user authorization as db_get_histogram () does (CBRD-26667) */
  AU_SAVE_AND_DISABLE (au_save);
  *histogram_obj = db_find_multi_unique_for_update (histogram_class, 2, (char **) search_attrs, value_ptrs);
  AU_RESTORE (au_save);

  db_value_clear (value_ptrs[0]);
  db_value_clear (value_ptrs[1]);

  if (*histogram_obj == NULL && er_errid () != NO_ERROR)
    {
      return er_errid ();
    }

  return NO_ERROR;
}

/*
 * store_one_histogram () - write one column's blob + exact null frequency into its
 *   _db_histogram catalog entry, creating the entry again if it went missing
 *   with_fullscan(in): the collection mode of this blob, recorded in the entry
 */
static int
store_one_histogram (MOP classop, const char *attr_name, char *blob, int blob_length, double null_freq,
		     bool with_fullscan)
{
  int error = NO_ERROR;
  DB_OBJECT *histogram_obj = NULL, *fin = NULL;
  DB_OTMPL *obj_tmpl = NULL;
  DB_VALUE nfv, fsv, hv;

  db_make_null (&hv);

  error = get_histogram_for_write (classop, attr_name, &histogram_obj);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (histogram_obj == NULL)
    {
      /* The entry existed when the statement checked it (sm_add_histogram ()), and the scan has
       * already produced this column's histogram -- a concurrent DROP HISTOGRAM committed in
       * between and removed the row.  The existence check takes no lock (CBRD-27369) and reads under
       * a catalog read snapshot, so it could not see that DROP while it was uncommitted.  Returning success
       * here would leave the statement reporting a collection it never stored, so put the entry
       * back and write into it.  The bucket count is not part of the row (smt_add_histogram ()
       * stores class_of, key_attr, with_fullscan, null_frequency and the blob), hence -1. */
      error = sm_add_histogram (classop, attr_name, -1, with_fullscan);
      if (error != NO_ERROR && error != ER_LC_CLASSNAME_EXIST)
	{
	  return error;
	}

      error = get_histogram_for_write (classop, attr_name, &histogram_obj);
      if (error != NO_ERROR)
	{
	  return error;
	}
      if (histogram_obj == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_OBJECT_NOT_FOUND, 0);
	  return ER_OBJ_OBJECT_NOT_FOUND;
	}
    }

  obj_tmpl = dbt_edit_object (histogram_obj);
  if (obj_tmpl == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  db_make_double (&nfv, null_freq);
  error = dbt_put (obj_tmpl, "null_frequency", &nfv);
  if (error == NO_ERROR)
    {
      /* smt_add_histogram () records the mode only when it creates the entry; a later collection in the other
       * mode would leave db_histogram.scan_type telling the first one */
      db_make_int (&fsv, with_fullscan);
      error = dbt_put (obj_tmpl, "with_fullscan", &fsv);
    }
  if (error == NO_ERROR && blob != NULL && blob_length > 0)
    {
      /*  SM_MAX_STRING_LENGTH = 1073741823 */
      db_make_varbit (&hv, 1073741823, blob, blob_length * 8);
      error = dbt_put (obj_tmpl, "histogram_values", &hv);
    }
  if (error != NO_ERROR)
    {
      dbt_abort_object (obj_tmpl);
      db_value_clear (&hv);
      return error;
    }

  fin = dbt_finish_object (obj_tmpl);
  if (fin == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      dbt_abort_object (obj_tmpl);
      db_value_clear (&hv);
      return error;
    }

  error = locator_flush_instance (fin);
  db_value_clear (&hv);
  return error;
}

/*
 * analyze_classes_multi_by_reservoir () - single-scan histogram collection for every
 *   histogrammable column of the class. Sends all columns in one server request (one full
 *   heap scan) and stores each returned blob, instead of one scan per column.
 */
int
analyze_classes_multi_by_reservoir (THREAD_ENTRY *thread_p, const char *tbl_name, int max_number_of_buckets,
				    int with_fullscan, int random_seed, MOP classop, CLASS_ATTR_NDV *out_ndv_info,
				    INT64 *out_total_rows, HISTOGRAM_COLLECT *out_collect,
				    INT64 *out_pages_seen, INT64 *out_pages_kept)
{
  OID *class_oid = ws_oid (classop);
  if (class_oid == NULL || OID_ISNULL (class_oid))
    {
      return ER_FAILED;
    }

  /* WITH RANDOM SEED: draw a fresh sampling seed for this collection so every run picks a
   * different page sample / reservoir stream. The default (0) keeps the fixed seed, so
   * repeated collections of an unchanged table reproduce the same statistics. */
  UINT64 sample_seed = 0;
  if (random_seed)
    {
      /* std::random_device may be a deterministic PRNG on some toolchains (every process
       * gets the same first draws), so mix in the wall clock -- WITH RANDOM SEED must
       * observe a different sample on every run */
      std::random_device rd;
      sample_seed = (((UINT64) rd ()) << 32) | (UINT64) rd ();
      sample_seed ^= (UINT64) std::chrono::high_resolution_clock::now ().time_since_epoch ().count ();
      sample_seed ^= sample_seed >> 33;
      if (sample_seed == 0)
	{
	  sample_seed = 1;
	}
    }

  std::vector<int> attr_ids;
  std::vector<int> attr_types;
  std::vector<int> attr_unique;
  std::vector<std::string> attr_names;
  for (DB_ATTRIBUTE *att = db_get_attributes (classop); att != NULL; att = db_attribute_next (att))
    {
      DB_TYPE t = db_attribute_type (att);
      if (!is_histogrammable_type (t))
	{
	  continue;
	}
      const int aid = db_attribute_id (att);
      attr_ids.push_back (aid);
      attr_types.push_back ((int) t);
      attr_unique.push_back (attr_is_single_col_unique (classop, aid) ? 1 : 0);
      attr_names.push_back (db_attribute_name (att));
    }

  int n = (int) attr_ids.size ();
  if (n == 0)
    {
      return NO_ERROR;
    }

  std::vector<double> null_freqs (n, 0.0);
  std::vector<char *> blobs (n, (char *) NULL);
  std::vector<int> blob_lens (n, 0);
  std::vector<INT64> ndvs (n, (INT64) -1);
  INT64 total_rows = 0;

  int error =
	  histogram_build_multi_by_reservoir_request (class_oid, n, attr_ids.data (), attr_types.data (),
	      attr_unique.data (), max_number_of_buckets, 0, with_fullscan, sample_seed, null_freqs.data (),
	      blobs.data (), blob_lens.data (), ndvs.data (), &total_rows, out_pages_seen, out_pages_kept,
	      out_ndv_info);
  if (error != NO_ERROR)
    {
      for (int i = 0; i < n; i++)
	{
	  if (blobs[i] != NULL)
	    {
	      free (blobs[i]);
	    }
	}
      return error;
    }

  if (out_collect != NULL)
    {
      /* Defer catalog storage: hand the per-column blobs to the caller (transfer of ownership) so
       * they are written only after UPDATE STATISTICS succeeds. Otherwise a failed statistics update
       * would leave new HST2 histograms in _db_histogram beside stale class statistics. */
      out_collect->count = n;
      out_collect->names = (char **) calloc ((size_t) n, sizeof (char *));
      out_collect->blobs = (char **) calloc ((size_t) n, sizeof (char *));
      out_collect->lens = (int *) calloc ((size_t) n, sizeof (int));
      out_collect->null_freqs = (double *) calloc ((size_t) n, sizeof (double));
      if (out_collect->names == NULL || out_collect->blobs == NULL || out_collect->lens == NULL
	  || out_collect->null_freqs == NULL)
	{
	  for (int i = 0; i < n; i++)
	    {
	      if (blobs[i] != NULL)
		{
		  free (blobs[i]);
		}
	    }
	  histogram_collect_clear (out_collect);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      for (int i = 0; i < n; i++)
	{
	  const std::string &nm = attr_names[i];
	  out_collect->names[i] = (char *) malloc (nm.size () + 1);
	  if (out_collect->names[i] == NULL)
	    {
	      /* A NULL name would make store_collected_histograms () silently skip this column, so
	       * ANALYZE would report success while its histogram row keeps the stale blob beside new
	       * class stats. Fail the whole request instead. Blobs already transferred (0..i-1) are
	       * released by histogram_collect_clear (); the rest (i..n-1) are still owned here. */
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, nm.size () + 1);
	      for (int j = i; j < n; j++)
		{
		  if (blobs[j] != NULL)
		    {
		      free (blobs[j]);
		    }
		}
	      histogram_collect_clear (out_collect);
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  memcpy (out_collect->names[i], nm.c_str (), nm.size () + 1);
	  out_collect->blobs[i] = blobs[i];	/* transfer ownership */
	  out_collect->lens[i] = blob_lens[i];
	  out_collect->null_freqs[i] = null_freqs[i];
	  blobs[i] = NULL;
	}
    }
  else
    {
      for (int i = 0; i < n; i++)
	{
	  int e =
		  store_one_histogram (classop, attr_names[i].c_str (), blobs[i], blob_lens[i], null_freqs[i],
				       with_fullscan != 0);
	  if (e != NO_ERROR && error == NO_ERROR)
	    {
	      error = e;
	    }
	  if (blobs[i] != NULL)
	    {
	      free (blobs[i]);
	    }
	}
    }

  /* surface NDV + exact row count so the caller can feed them to UPDATE STATISTICS and skip its
   * own (redundant) NDV full scan -- the histogram scan already produced both. */
  if (out_total_rows != NULL)
    {
      *out_total_rows = total_rows;
    }
  if (out_ndv_info != NULL && error == NO_ERROR)
    {
      out_ndv_info->attr_ndv = (ATTR_NDV *) malloc (sizeof (ATTR_NDV) * n);
      if (out_ndv_info->attr_ndv == NULL)
	{
	  /* Failing silently here would make the caller run its own NDV full scan: the stored
	   * histogram blobs would then come from THIS scan but the class row count/NDV from a
	   * later one -- one ANALYZE persisting two different epochs. Fail instead; the caller's
	   * error path also discards the collected blobs. */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (ATTR_NDV) * n);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      out_ndv_info->attr_cnt = n;
      out_ndv_info->total_rows = total_rows;
      for (int i = 0; i < n; i++)
	{
	  out_ndv_info->attr_ndv[i].id = attr_ids[i];
	  out_ndv_info->attr_ndv[i].ndv = ndvs[i];
	}
    }

  return error;
}

/*
 * store_collected_histograms () - write every collected per-column blob into its _db_histogram
 *   catalog entry. Called after UPDATE STATISTICS succeeds so histograms and class statistics are
 *   not left inconsistent on a stats failure. Returns the first error, if any.
 */
int
store_collected_histograms (MOP classop, HISTOGRAM_COLLECT *hc, bool with_fullscan)
{
  int error = NO_ERROR;

  if (hc == NULL || hc->names == NULL)
    {
      return NO_ERROR;
    }
  for (int i = 0; i < hc->count; i++)
    {
      if (hc->names[i] == NULL)
	{
	  continue;
	}
      int e = store_one_histogram (classop, hc->names[i], hc->blobs[i], hc->lens[i], hc->null_freqs[i],
				   with_fullscan);
      if (e != NO_ERROR && error == NO_ERROR)
	{
	  error = e;
	}
    }
  return error;
}

/*
 * histogram_collect_clear () - free everything owned by a HISTOGRAM_COLLECT and reset it.
 */
void
histogram_collect_clear (HISTOGRAM_COLLECT *hc)
{
  if (hc == NULL)
    {
      return;
    }
  if (hc->names != NULL)
    {
      for (int i = 0; i < hc->count; i++)
	{
	  if (hc->names[i] != NULL)
	    {
	      free (hc->names[i]);
	    }
	}
      free (hc->names);
    }
  if (hc->blobs != NULL)
    {
      for (int i = 0; i < hc->count; i++)
	{
	  if (hc->blobs[i] != NULL)
	    {
	      free (hc->blobs[i]);
	    }
	}
      free (hc->blobs);
    }
  if (hc->lens != NULL)
    {
      free (hc->lens);
    }
  if (hc->null_freqs != NULL)
    {
      free (hc->null_freqs);
    }
  hc->count = 0;
  hc->names = NULL;
  hc->blobs = NULL;
  hc->lens = NULL;
  hc->null_freqs = NULL;
}

/* histogram blob of a resolved column name, from the class statistics cache. The name-node
 * annotation (query_graph.c) exists only while an optimization pass has run over this tree;
 * the bind-fingerprint walk runs at EXECUTE time on a tree that may not have been optimized
 * yet (e.g. the freshly compiled statement of a SQL-level EXECUTE), where the annotation is
 * absent. The blob itself lives on the class object (smclass->histogram, loaded by
 * sm_get_class_with_statistics () during any earlier optimization of the class), so look it
 * up there. When the histogram is not loaded yet (a first EXECUTE fingerprints BEFORE this
 * process ever optimizes the class), fetch it once into the same cache slot the optimizer
 * uses -- later fingerprints and optimizations then hit the cache. */
/* fingerprint-walk ambient context: lets the histogram probes reach the statement for
 * spec resolution without changing their public signatures (QO calls them too, where the
 * name-node annotation makes the statement unnecessary). Client-side single-threaded. */
static CUB_THREAD_LOCAL_PSR PARSER_CONTEXT *bind_fp_active_parser = NULL;
static CUB_THREAD_LOCAL_PSR PT_NODE *bind_fp_active_statement = NULL;

struct spec_class_name_ctx
{
  UINTPTR spec_id;
  const char *class_name;
};

static PT_NODE *
spec_class_name_walk (PARSER_CONTEXT *parser, PT_NODE *node, void *arg, int *continue_walk)
{
  spec_class_name_ctx *ctx = (spec_class_name_ctx *) arg;

  if (node != NULL && node->node_type == PT_SPEC && node->info.spec.id == ctx->spec_id
      && node->info.spec.entity_name != NULL && node->info.spec.entity_name->node_type == PT_NAME)
    {
      ctx->class_name = node->info.spec.entity_name->info.name.original;
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/* class name of the spec a resolved column belongs to. name.resolved is the EXPOSED spec
 * name -- for an aliased spec that is the alias, which is not a class the catalog knows
 * (review report: `t1 a` broke the fingerprint, so the first-execution peek silently
 * stopped for aliased tables). Walk the statement for the spec instead. */
static const char *
histogram_spec_class_name (PARSER_CONTEXT *parser, PT_NODE *statement, PT_NODE *name)
{
  spec_class_name_ctx ctx;

  ctx.spec_id = name->info.name.spec_id;
  ctx.class_name = NULL;
  if (statement != NULL && ctx.spec_id != 0)
    {
      (void) parser_walk_tree (parser, statement, spec_class_name_walk, &ctx, NULL, NULL);
    }
  return ctx.class_name;
}

/* parser-arena copy of a cached histogram blob (same as qo_copy_histogram_value ()) */
static DB_VALUE *
bind_copy_histogram_value (PARSER_CONTEXT *parser, DB_VALUE *src)
{
  DB_VALUE *copy;
  const char *src_buf;
  char *buf;
  int bit_len = 0, size;
  DB_TYPE src_type;

  if (src == NULL || DB_IS_NULL (src))
    {
      return NULL;
    }
  src_type = DB_VALUE_DOMAIN_TYPE (src);
  if (src_type != DB_TYPE_BIT && src_type != DB_TYPE_VARBIT)
    {
      return NULL;
    }
  src_buf = db_get_bit (src, &bit_len);
  if (src_buf == NULL || bit_len <= 0)
    {
      return NULL;
    }
  size = (bit_len + 7) / 8;

  copy = (DB_VALUE *) parser_alloc (parser, (int) sizeof (DB_VALUE));
  buf = (char *) parser_alloc (parser, size);
  if (copy == NULL || buf == NULL)
    {
      return NULL;
    }
  memcpy (buf, src_buf, size);
  if (src_type == DB_TYPE_BIT)
    {
      db_make_bit (copy, DB_VALUE_PRECISION (src), buf, bit_len);
    }
  else
    {
      db_make_varbit (copy, DB_VALUE_PRECISION (src), buf, bit_len);
    }
  return copy;
}

static DB_VALUE *
histogram_blob_from_class_cache (PARSER_CONTEXT *parser, PT_NODE *statement, PT_NODE *name)
{
  const char *class_name = histogram_spec_class_name (parser, statement, name);
  const char *attr_name = name->info.name.original;

  if (class_name == NULL || attr_name == NULL)
    {
      return NULL;
    }

  DB_OBJECT *classop = db_find_class (class_name);
  if (classop == NULL)
    {
      er_clear ();
      return NULL;
    }

  SM_CLASS *class_ = NULL;
  if (au_fetch_class (classop, &class_, AU_FETCH_READ, AU_SELECT) != NO_ERROR || class_ == NULL)
    {
      er_clear ();
      return NULL;
    }
  if (class_->histogram == NULL)
    {
      int err = stats_get_histogram (classop, &class_->histogram);
      if (err != NO_ERROR)
	{
	  /* same contract as sm_get_class_with_statistics (): the histogram is optional and a
	   * transient fetch failure must not fail the statement, but an aborted transaction must, and the abort
	   * freed class_ (CBRD-28653). stats_get_histogram () left class_->histogram NULL */
	  if (!ER_IS_ABORTED_DUE_TO_DEADLOCK (err) && !ER_IS_ABORTED_DUE_TO_DEADLOCK (er_errid ()))
	    {
	      er_clear ();
	    }
	  return NULL;
	}
    }
  if (class_->histogram == NULL || class_->histogram->attr_ids == NULL)
    {
      return NULL;
    }

  int attr_id = sm_att_id (classop, attr_name);
  if (attr_id < 0)
    {
      er_clear ();
      return NULL;
    }

  for (int h = 0; h < class_->histogram->n_attrs; h++)
    {
      if (class_->histogram->attr_ids[h] == attr_id)
	{
	  return class_->histogram->histogram[h];
	}
    }
  return NULL;
}

/* do two histogram blobs hold the same bytes? */
static bool
bind_same_histogram_blob (DB_VALUE *a, DB_VALUE *b)
{
  int len_a = 0, len_b = 0;
  const char *bytes_a = db_get_bit (a, &len_a);
  const char *bytes_b = db_get_bit (b, &len_b);

  return (bytes_a != NULL && bytes_b != NULL && len_a == len_b
	  && memcmp (bytes_a, bytes_b, static_cast<std::size_t> ((len_a + 7) / 8)) == 0);
}

static bool histogram_split_hv_range (PARSER_CONTEXT *parser, PT_NODE *node, PT_NODE **out_name);
static bool histogram_split_hv_predicate (PARSER_CONTEXT *parser, PT_NODE *node, PT_NODE **out_name, PT_NODE **out_hv,
    bool *out_reversed);

struct bind_refresh_spec
{
  UINTPTR spec_id;
  PT_NODE *classes;		/* the spec's flat_entity_list: the class, and its subclasses under ALL */
  bool refreshed;		/* the statistics of every one of them were checked against the server */
};

struct bind_refresh_ctx
{
  std::vector<bind_refresh_spec> specs;
  std::vector<std::pair<DB_OBJECT *, bool>> checked;	/* class, and whether its check succeeded */
  bool failed;			/* a scratch allocation failed: refresh nothing */
  bool aborted;			/* a check ended the transaction (a deadlock victim, the server down): price nothing */
};

/* whether the last fingerprint of this thread stopped on a check that ended the transaction
 * (histogram_bind_check_aborted ()) */
static CUB_THREAD_LOCAL_PSR bool bind_refresh_last_aborted = false;

/* counts the checks of this client that asked the server: a class cache may have changed at each. A statement
 * remembers the count its histogram copies were last compared at (BIND_TERM_MEMO), so the copies are compared
 * with the class cache once after a check, by whichever statement made it, and not at every fingerprint */
static UINT64 bind_refresh_generation = 1;

/* when this client last checked the statistics of a class against the server, for
 * plan_cache_bind_stats_check_interval. A client process runs one session at a time (the class cache
 * and the workspace are not shared between threads either), so this needs no lock. */
struct bind_refresh_stamp
{
  OID class_oid;
  std::chrono::steady_clock::time_point at;
  bool has_stats;		/* the check left statistics on the workspace copy of the class */
};
static std::vector<bind_refresh_stamp> bind_refresh_stamps;

/* does the workspace copy of the class hold statistics? Read without fetching the class, so it costs no
 * request */
static bool
bind_refresh_class_has_stats (DB_OBJECT *classop)
{
  MOBJ obj = NULL;

  return (ws_find (classop, &obj) == WS_FIND_MOP_NOTDELETED && obj != NULL && ((SM_CLASS *) obj)->stats != NULL);
}

/* check one class against the server once per refresh: sm_get_class_with_statistics () compares the
 * statistics time stamp and refetches the statistics and the histogram when they moved -- the same check
 * the optimizer makes when it compiles (grok_classes ()) */
static bool
bind_refresh_check_class (bind_refresh_ctx *ctx, DB_OBJECT *classop)
{
  bool ok, has_stats;
  const int interval = prm_get_integer_value (PRM_ID_PLAN_CACHE_BIND_STATS_CHECK_INTERVAL);
  const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now ();
  const OID *class_oid = ws_oid (classop);
  bind_refresh_stamp *stamp = NULL;

  for (const std::pair<DB_OBJECT *, bool> &c : ctx->checked)
    {
      if (c.first == classop)
	{
	  return c.second;
	}
    }

  if (interval > 0 && class_oid != NULL && !OID_ISNULL (class_oid))
    {
      for (bind_refresh_stamp &s : bind_refresh_stamps)
	{
	  if (OID_EQ (&s.class_oid, class_oid))
	    {
	      stamp = &s;
	      break;
	    }
	}
      if (stamp != NULL && now - stamp->at < std::chrono::seconds (interval))
	{
	  /* checked a moment ago: statistics gathered since then reach the fingerprint at the next check,
	   * at most interval seconds later. The class cache is taken as it is -- a compile in between may
	   * have brought it up to date already.
	   * That holds only while the workspace copy of the class still has the statistics the check left.
	   * The stamps outlive the copy: the class is read again without statistics after a decache or when
	   * the client connects again, and a plan taken from the plan cache compiles nothing that would
	   * fetch them. Reading such a copy as "no histogram" would drop the histogram the column has, so
	   * check it now whatever the stamp says. Only a class whose last check left no statistics either
	   * waits for the interval, and is left unchecked (its columns keep what they have) */
	  has_stats = bind_refresh_class_has_stats (classop);
	  if (has_stats || !stamp->has_stats)
	    {
	      ctx->checked.push_back (std::make_pair (classop, has_stats));
	      return has_stats;
	    }
	}
    }

  ok = (sm_get_class_with_statistics (classop) != NULL);
  bind_refresh_generation++;
  if (!ok)
    {
      if (ER_IS_ABORTED_DUE_TO_DEADLOCK (er_errid ()) || ER_IS_SERVER_DOWN_ERROR (er_errid ()))
	{
	  /* the request ended the transaction, and the abort emptied the workspace: the statement must fail with
	   * this error, not go on in the next transaction (CBRD-28653). Keep the error and price nothing */
	  ctx->aborted = true;
	  return false;
	}
      /* the statistics are optional here as they are to the optimizer: price with what the copies hold */
      er_clear ();
    }
  if (interval > 0 && class_oid != NULL && !OID_ISNULL (class_oid))
    {
      /* a class without statistics is stamped too, so it is not asked for again at every execution */
      has_stats = bind_refresh_class_has_stats (classop);
      if (stamp != NULL)
	{
	  stamp->at = now;
	  stamp->has_stats = has_stats;
	}
      else
	{
	  bind_refresh_stamps.push_back (bind_refresh_stamp { *class_oid, now, has_stats });
	}
    }
  ctx->checked.push_back (std::make_pair (classop, ok));
  return ok;
}

/* the predicates of a statement that a fingerprint prices with a value, and the specs of their columns, both in
 * tree order */
struct bind_priced_nodes
{
  std::vector<PT_NODE *> terms;	/* what histogram_split_hv_range () or histogram_split_hv_predicate () takes */
  std::vector<PT_NODE *> specs;	/* with a class list; only those of a priced column once the walk is over */
  bool failed;			/* a scratch allocation failed: the lists are not complete */
};

static PT_NODE *
bind_priced_nodes_walk (PARSER_CONTEXT *parser, PT_NODE *node, void *arg, int *continue_walk)
{
  bind_priced_nodes *found = (bind_priced_nodes *) arg;

  try
    {
      if (node->node_type == PT_SPEC)
	{
	  if (node->info.spec.flat_entity_list != NULL)
	    {
	      found->specs.push_back (node);
	    }
	}
      else if (histogram_split_hv_range (parser, node, NULL)
	       || histogram_split_hv_predicate (parser, node, NULL, NULL, NULL))
	{
	  found->terms.push_back (node);
	}
    }
  catch (const std::bad_alloc &)
    {
      found->failed = true;
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/* find the predicates and the specs in one walk. Only the classes of these specs are checked by the refresh; a
 * statement without a priced predicate is not checked at all */
static void
bind_find_priced_nodes (PARSER_CONTEXT *parser, PT_NODE *statement, bind_priced_nodes &found)
{
  found.failed = false;
  (void) parser_walk_tree (parser, statement, bind_priced_nodes_walk, &found, NULL, NULL);
  if (found.failed)
    {
      return;
    }

  std::size_t kept = 0;
  for (PT_NODE *spec : found.specs)
    {
      for (PT_NODE *term : found.terms)
	{
	  PT_NODE *name = NULL;

	  if (!histogram_split_hv_range (parser, term, &name))
	    {
	      (void) histogram_split_hv_predicate (parser, term, &name, NULL, NULL);
	    }
	  if (name != NULL && name->info.name.spec_id == spec->info.spec.id)
	    {
	      found.specs[kept++] = spec;
	      break;
	    }
	}
    }
  found.specs.resize (kept);
}

/* bring the class cache of every class of a priced spec up to the statistics on the server, and remember for
 * each spec its class list for the name walk */
static void
bind_refresh_classes (bind_refresh_ctx *ctx, PT_NODE *const *spec_nodes, int n_specs)
{
  try
    {
      for (int i = 0; i < n_specs; i++)
	{
	  bind_refresh_spec spec;

	  spec.spec_id = spec_nodes[i]->info.spec.id;
	  spec.classes = spec_nodes[i]->info.spec.flat_entity_list;
	  spec.refreshed = true;
	  for (PT_NODE *c = spec.classes; c != NULL; c = c->next)
	    {
	      if (c->node_type != PT_NAME || c->info.name.db_object == NULL
		  || !bind_refresh_check_class (ctx, c->info.name.db_object))
		{
		  spec.refreshed = false;
		}
	      if (ctx->aborted)
		{
		  return;
		}
	    }
	  ctx->specs.push_back (spec);
	}
    }
  catch (const std::bad_alloc &)
    {
      /* the check is optional: without memory for its bookkeeping, price with the copies as they are */
      ctx->failed = true;
    }
}

/* the histogram the optimizer would attach to the column now: qo_get_attr_info () goes over the spec's
 * classes in order and, for each class whose statistics hold the column, sets the annotation to that
 * class's histogram of the column (or none) -- the last such class wins.
 * return: false when a class cannot be read, which leaves the column as it is */
static bool
bind_refresh_spec_histogram (PT_NODE *classes, const char *attr_name, DB_VALUE **histogram)
{
  *histogram = NULL;
  for (PT_NODE *c = classes; c != NULL; c = c->next)
    {
      DB_OBJECT *classop = c->info.name.db_object;
      MOBJ obj = NULL;
      SM_CLASS *class_ = NULL;
      SM_ATTRIBUTE *att = NULL;
      int attr_id, j;

      /* read the class as the workspace holds it, without fetching it: a fetch locks the class, which is a
       * request in every transaction, and this runs at every fingerprint. The class walk has brought the
       * class cache up to date when its check was due; between two checks the cache is taken as it is */
      if (ws_find (classop, &obj) != WS_FIND_MOP_NOTDELETED || obj == NULL)
	{
	  return false;
	}
      class_ = (SM_CLASS *) obj;
      if (class_->stats == NULL || class_->stats->attr_stats == NULL)
	{
	  continue;
	}
      att = classobj_find_attribute (class_, attr_name, 0);
      if (att == NULL)
	{
	  continue;
	}
      attr_id = att->id;
      for (j = 0; j < class_->stats->n_attrs; j++)
	{
	  if (class_->stats->attr_stats[j].id == attr_id)
	    {
	      break;
	    }
	}
      if (j == class_->stats->n_attrs)
	{
	  continue;
	}

      *histogram = NULL;
      if (class_->histogram != NULL && class_->histogram->attr_ids != NULL)
	{
	  for (int h = 0; h < class_->histogram->n_attrs; h++)
	    {
	      if (class_->histogram->attr_ids[h] == attr_id)
		{
		  *histogram = class_->histogram->histogram[h];
		  break;
		}
	    }
	}
    }
  return true;
}

/* a histogram copy the last compile (qo_get_attr_info ()) or an earlier fingerprint attached to a
 * column name is the histogram of that time. Once the class cache is up to date, replace a copy that
 * is no longer the one the optimizer would attach, and drop it when there is none any more. A new copy
 * is a new annotation, so the memo of the fingerprint prices the column again. A name whose classes
 * could not all be checked keeps its copy. */
static PT_NODE *
bind_refresh_name_walk (PARSER_CONTEXT *parser, PT_NODE *node, void *arg, int *continue_walk)
{
  bind_refresh_ctx *ctx = (bind_refresh_ctx *) arg;
  const bind_refresh_spec *spec = NULL;
  DB_VALUE *now = NULL;

  if (node == NULL || node->node_type != PT_NAME || node->info.name.histogram == NULL
      || node->info.name.original == NULL)
    {
      return node;
    }

  for (const bind_refresh_spec &s : ctx->specs)
    {
      if (s.spec_id == node->info.name.spec_id)
	{
	  spec = &s;
	  break;
	}
    }
  if (spec == NULL || !spec->refreshed || !bind_refresh_spec_histogram (spec->classes, node->info.name.original, &now))
    {
      return node;
    }

  if (now == NULL)
    {
      node->info.name.histogram = NULL;
    }
  else if (!bind_same_histogram_blob (now, node->info.name.histogram))
    {
      /* NULL when the copy cannot be made: the fingerprint then reads the class cache itself */
      node->info.name.histogram = bind_copy_histogram_value (parser, now);
    }
  return node;
}

/*
 * bind_refresh_histograms () - make the histograms a fingerprint reads the ones of the current statistics
 *
 * The fingerprint prices a predicate with the histogram copy on its column name, else with the class
 * cache. Neither is checked against the statistics on the server, and UPDATE STATISTICS does not drop
 * the cached plan: a long-lived client kept pricing the bound values with the histogram of before the
 * statistics were gathered again and kept the plan that no longer suits them (CBRD-28311). A check costs
 * one request per class, which the server answers without statistics when they have not moved -- the same
 * request each compile makes. It is made only for the classes of a spec whose column is priced with a value,
 * and at most once every plan_cache_bind_stats_check_interval seconds per class: statistics gathered again
 * reach the fingerprint within that time (0 checks at every fingerprint).
 */
static void
bind_refresh_histograms (PARSER_CONTEXT *parser, PT_NODE *statement, PT_NODE *const *spec_nodes, int n_specs,
			 bind_refresh_ctx &ctx, BIND_TERM_MEMO *memo)
{
  ctx.failed = false;
  ctx.aborted = false;
  bind_refresh_classes (&ctx, spec_nodes, n_specs);
  if (ctx.failed || ctx.aborted || ctx.specs.empty ())
    {
      return;
    }
  if (memo != NULL && memo->refresh_generation == bind_refresh_generation)
    {
      /* no check has asked the server since this statement compared its copies: the class cache is the one
       * they were compared with. The walk and its byte comparisons are for the execution after a check */
      return;
    }
  (void) parser_walk_tree (parser, statement, bind_refresh_name_walk, &ctx, NULL, NULL);
  if (memo != NULL)
    {
      memo->refresh_generation = bind_refresh_generation;
    }
}

/* the checked specs of the statement being fingerprinted, for the probes of a column the compile did
 * not annotate (histogram_init_reader_from_lhs ()); NULL outside bind_term_vector () */
static CUB_THREAD_LOCAL_PSR const bind_refresh_ctx *bind_fp_active_refresh = NULL;

/* what the statement being fingerprinted remembers of its last fingerprint; NULL outside bind_term_vector () */
static CUB_THREAD_LOCAL_PSR BIND_TERM_MEMO *bind_fp_active_memo = NULL;

/* the sums of a histogram do not move with the values: give the reader those of the last execution, or compute
 * them now and remember them.
 * histogram (in): the copy on the statement's column. It is never freed nor written while the statement lives, so
 * its address tells it apart; the class cache's own blob is not such a copy */
static void
bind_reuse_histogram_sums (const DB_VALUE *histogram, hist::HistogramReader &reader)
{
  BIND_TERM_MEMO *memo = bind_fp_active_memo;
  int i;

  for (i = 0; i < BIND_WATCH_MAX_TERMS && memo->sum_histogram[i] != NULL; i++)
    {
      if (memo->sum_histogram[i] == histogram)
	{
	  reader.set_aggregates (memo->sum_nonmcv_distinct[i], memo->sum_mcv_freq[i]);
	  return;
	}
    }
  i = memo->next_sum;
  memo->sum_histogram[i] = const_cast<DB_VALUE *> (histogram);
  memo->sum_nonmcv_distinct[i] = reader.nonmcv_distinct ();
  memo->sum_mcv_freq[i] = reader.mcv_total_frequency ();
  memo->next_sum = (i + 1) % BIND_WATCH_MAX_TERMS;
}

/* the histogram of a column without an annotation, chosen as the optimizer chooses it among the classes
 * of its spec. false when the spec is not one the refresh checked: the caller then reads the class cache
 * of the spec's own class as before */
static bool
bind_refresh_unannotated_histogram (PT_NODE *name, DB_VALUE **histogram)
{
  if (bind_fp_active_refresh == NULL || bind_fp_active_refresh->failed || name->info.name.original == NULL)
    {
      return false;
    }
  for (const bind_refresh_spec &s : bind_fp_active_refresh->specs)
    {
      if (s.spec_id == name->info.name.spec_id)
	{
	  return s.refreshed && bind_refresh_spec_histogram (s.classes, name->info.name.original, histogram);
	}
    }
  return false;
}

static bool
histogram_init_reader_from_lhs (PT_NODE *lhs, hist::HistogramReader &reader)
{
  if (lhs != NULL && lhs->node_type == PT_DOT_)
    {
      /* qualified reference kept as a path chain (t.a): the terminal name node is the resolved
       * attribute and carries the histogram */
      lhs = pt_get_end_path_node (lhs);
    }
  if (lhs == NULL || lhs->node_type != PT_NAME)
    {
      return false;
    }

  DB_VALUE *histogram_value = lhs->info.name.histogram;
  if (histogram_value == NULL && bind_fp_active_statement != NULL)
    {
      /* under ALL the optimizer picks the column's histogram among the subclasses too: pick it the same
       * way, so a statement the compile did not annotate (its plan came from the XASL cache) is priced
       * with the histogram its plan was chosen with.
       * optional: a lock timeout or an interrupt while fetching it must not fail the statement */
      er_stack_push ();
      if (!bind_refresh_unannotated_histogram (lhs, &histogram_value))
	{
	  histogram_value = histogram_blob_from_class_cache (bind_fp_active_parser, bind_fp_active_statement, lhs);
	}
      er_stack_pop ();
      if (histogram_value != NULL && bind_fp_active_parser != NULL)
	{
	  /* annotate the name the way the optimizer does, with a parser-arena copy (the class
	   * cache may free its blob): the next fingerprint of this statement finds it here
	   * instead of searching the tree and the class cache again for every predicate */
	  DB_VALUE *copy = bind_copy_histogram_value (bind_fp_active_parser, histogram_value);

	  if (copy != NULL)
	    {
	      lhs->info.name.histogram = copy;
	      histogram_value = copy;
	    }
	}
    }
  if (histogram_value == NULL)
    {
      return false;
    }

  int histogram_total_length = 0;
  const char *histogram_blob_ptr = db_get_bit (histogram_value, &histogram_total_length);
  if (histogram_blob_ptr == NULL || histogram_total_length <= 0)
    {
      return false;
    }

  std::string_view histogram_blob (histogram_blob_ptr,
				   static_cast<std::size_t> (histogram_total_length / 8));

  int error = reader.reset (histogram_blob);
  if (error != NO_ERROR)
    {
      return false;
    }

  if (reader.total_rows () > 0 && reader.null_frequency () < 1.0 && reader.mcv_count () == 0
      && reader.bucket_count () == 0)
    {
      /* the column has non-null rows but the blob holds no value of them: every one was too long to be sampled
       * (HISTOGRAM_MAX_SAMPLE_VALUE_BYTES). It tells nothing about the values, so the caller takes the estimate it
       * takes for a column without a histogram. */
      return false;
    }

  if (bind_fp_active_memo != NULL && histogram_value == lhs->info.name.histogram)
    {
      bind_reuse_histogram_sums (histogram_value, reader);
    }
  return true;
}

/*
 * histogram_extract_key () - probe key for a constant, in the histogram's slot encoding
 *   db_val(in)      : the constant (literal or host variable)
 *   column_type(in) : DB_TYPE of the histogram's column; decides string normalization
 *   key(out)        : extracted key
 */
static bool
histogram_extract_key (const DB_VALUE *db_val, DB_TYPE column_type, hist::histogram_key &key)
{
  const DB_TYPE type = static_cast<DB_TYPE> (db_val->domain.general_info.type);

  if (DB_IS_NULL (db_val))
    {
      /* a NULL has no key. A host variable a compilation has no value of is a NULL that carries the type of
       * the value to come (db_bind_value_types ()): its payload read as a value probed the histogram with 0,
       * and "col = ?" was estimated by the frequency of 0. The caller takes its estimate without a value. */
      return false;
    }

  switch (type)
    {
    case DB_TYPE_INTEGER:
      key.kind = hist::histogram_key_kind::i64;
      key.i64 = db_get_int (db_val);
      return true;

    case DB_TYPE_SHORT:
      key.kind = hist::histogram_key_kind::i64;
      key.i64 = static_cast<std::int32_t> (db_get_short (db_val));
      return true;

    case DB_TYPE_BIGINT:
      key.kind = hist::histogram_key_kind::i64;
      key.i64 = db_get_bigint (db_val);
      break;

    case DB_TYPE_ENUMERATION:
      key.kind = hist::histogram_key_kind::i64;
      key.i64 = db_get_enum_short (db_val);
      return true;

    case DB_TYPE_FLOAT:
      key.kind = hist::histogram_key_kind::dbl;
      key.dbl = static_cast<double> (db_get_float (db_val));
      break;

    case DB_TYPE_DOUBLE:
      key.kind = hist::histogram_key_kind::dbl;
      key.dbl = db_get_double (db_val);
      break;

    case DB_TYPE_MONETARY:
      key.kind = hist::histogram_key_kind::dbl;
      key.dbl = db_get_monetary (db_val)->amount;
      break;

    case DB_TYPE_NUMERIC:
      key.kind = hist::histogram_key_kind::dbl;
      numeric_coerce_num_to_double (db_val, db_get_numeric_scale (db_val, NULL), &key.dbl);
      return true;

    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
    {
      int length = 0;
      const char *str = db_get_bit (db_val, &length);
      if (str == NULL)
	{
	  return false;
	}
      key.kind = hist::histogram_key_kind::str;
      key.str.assign (str, static_cast<std::size_t> ((length + 7) / 8));
      return true;
    }

    case DB_TYPE_CHAR:
    case DB_TYPE_STRING:
    {
      const char *str = db_get_string (db_val);
      int len = db_get_string_size (db_val);
      if (str == NULL || len < 0)
	{
	  return false;
	}
      /* Normalize by the COLUMN's type, not the constant's. The type checker leaves a CHAR
       * literal compared to a VARCHAR column as CHAR (comparable char types are not coerced),
       * so the constant's type says nothing about how the sampler stored the column: it strips
       * CHAR columns and keeps VARCHAR bytes. Keying on the constant's type stripped 'abcd '
       * against a VARCHAR column and matched the 'abcd' MCV instead (CBRD-27251). */
      len = hist::string_key_size_for_column (column_type, str, len);
      key.kind = hist::histogram_key_kind::str;
      /* length-based (not strlen): embedded NULs must not truncate the key */
      key.str.assign (str, static_cast<std::size_t> (len));
      return true;
    }

    case DB_TYPE_TIME:
    {
      DB_TIME *timep = db_get_time (db_val);
      key.kind = hist::histogram_key_kind::u64;
      key.u64 = static_cast<std::uint64_t> (*timep);
      return true;
    }
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPLTZ:
    {
      DB_TIMESTAMP *tsp = db_get_timestamp (db_val);
      key.kind = hist::histogram_key_kind::u64;
      key.u64 = static_cast<std::uint64_t> (*tsp);
      return true;
    }

    case DB_TYPE_DATE:
    {
      DB_DATE *datep = db_get_date (db_val);
      key.kind = hist::histogram_key_kind::u64;
      key.u64 = static_cast<std::uint64_t> (*datep);
      return true;
    }

    case DB_TYPE_TIMESTAMPTZ:
    {
      DB_TIMESTAMPTZ *timestamptz = db_get_timestamptz (db_val);
      key.kind = hist::histogram_key_kind::u64;
      key.u64 = static_cast<std::uint64_t> (timestamptz->timestamp);
      return true;
    }
    case DB_TYPE_DATETIME:
    case DB_TYPE_DATETIMELTZ:
    {
      DB_DATETIME *datetime = db_get_datetime (db_val);
      key.kind = hist::histogram_key_kind::u64;
      key.u64 = (static_cast<std::uint64_t> (datetime->date) << 32) | static_cast<std::uint64_t> (datetime->time);
      return true;
    }
    case DB_TYPE_DATETIMETZ:
    {
      DB_DATETIMETZ *datetimetz = db_get_datetimetz (db_val);
      key.kind = hist::histogram_key_kind::u64;
      key.u64 = (static_cast<std::uint64_t> (datetimetz->datetime.date) << 32)
		| static_cast<std::uint64_t> (datetimetz->datetime.time);
      return true;
    }

    default:
      return false;
    }

  if (key.kind == hist::histogram_key_kind::dbl && std::isnan (key.dbl))
    {
      /* NaN has no place on the histogram's ordered axis: a probe with it interpolates to a NaN selectivity,
       * which every caller -- a comparison, a range, NOT BETWEEN, an equality, a bind fingerprint -- would have to
       * catch on its own. No key: the caller takes its estimate without a value. */
      return false;
    }

  return true;
}

/* numeric domain fraction less than function for int64_t and uint64_t and double and string */

static double
numeric_domain_frac_i64_lt (std::int64_t lo, std::int64_t hi, std::int64_t v)
{
  if (lo >= v)
    {
      return 0.0;
    }
  if (hi <= v)
    {
      return 1.0;
    }
  return (static_cast<double> (v) - static_cast<double> (lo)) / (static_cast<double> (hi) - static_cast<double> (lo));
}

double numeric_domain_frac_u64_lt (std::uint64_t lo, std::uint64_t hi, std::uint64_t v)
{
  if (lo >= v)
    {
      return 0.0;
    }
  if (hi <= v)
    {
      return 1.0;
    }
  const long double dlo = static_cast<long double> (lo);
  const long double dhi = static_cast<long double> (hi);
  const long double dv  = static_cast<long double> (v);
  const long double den = dhi - dlo;

  long double t = (dv - dlo) / den;
  return static_cast<double> (t);
}

double numeric_domain_frac_dbl_lt (double lo, double hi, double v)
{
  if (lo >= v)
    {
      return 0.0;
    }
  if (hi <= v)
    {
      return 1.0;
    }
  const long double dlo = static_cast<long double> (lo);
  const long double dhi = static_cast<long double> (hi);
  const long double dv  = static_cast<long double> (v);
  const long double den = dhi - dlo;

  long double t = (dv - dlo) / den;
  return static_cast<double> (t);
}

static double
clamp01 (double x)
{
  if (x < 0.0)
    {
      return 0.0;
    }
  if (x > 1.0)
    {
      return 1.0;
    }
  return x;
}

static double
string_pos (const unsigned char *s, std::size_t len, std::size_t max_len = 16)
{
  const long double base = 257.0L;

  long double acc = 0.0L;
  long double factor = 1.0L;

  const std::size_t use_len = (len < max_len) ? len : max_len;

  for (std::size_t i = 0; i < use_len; ++i)
    {
      factor /= base;
      const unsigned char ch = s[i];
      acc += static_cast<long double> (ch) * factor;
    }

  return static_cast<double> (acc);
}

static double
string_domain_frac_lt (std::string_view lo, std::string_view hi, std::string_view v)
{
  if (hi <= v)
    {
      return 1.0;
    }

  auto to_bytes = [] (std::string_view s) -> const unsigned char *
  {
    return reinterpret_cast<const unsigned char *> (s.data ());
  };

  const double plo = string_pos (to_bytes (lo), lo.size ());
  const double phi = string_pos (to_bytes (hi), hi.size ());
  const double pv  = string_pos (to_bytes (v),  v.size ());

  const double den = phi - plo;

  if (den <= 0.0)
    {
      /* phi == plo: two bucket boundaries map to the same position. clamp01 is applied conservatively */
      return clamp01 ((pv - plo));
    }

  double t = (pv - plo) / den;
  return clamp01 (t);
}

/* histogram get selectivity functions */

/*
 * comp_parts () - pieces for a range comparison against value `v`.
 *   nonmcv_lt_frac (out)   : fraction of ALL rows that are non-MCV non-null and < v
 *   nonmcv_le_frac (out)   : the same for <= v
 *                            (equi-depth histogram interpolation / total_rows)
 *   mcv_lt (out)           : Σ MCV freq for values strictly < v
 *   mcv_le (out)           : Σ MCV freq for values <= v
 * FracFn maps (lo, hi, v) -> position of v within (lo, hi] in [0,1].
 *
 * The bucket part needs those two apart for the same reason the MCV part does. A bucket's stored
 * endpoint is a value that occurs in the data, so a probe landing on it has the endpoint's own
 * rows on the <= side and not on the < side. Interpolation prices a continuum and cannot separate
 * them, so the endpoint's rows are approximated from the bucket's distinct count.
 */
template <typename T, typename FracFn>
static void
comp_parts (const hist::HistogramReader &r, const T &v, FracFn frac,
	    double &nonmcv_lt_frac, double &nonmcv_le_frac, double &mcv_lt, double &mcv_le)
{
  const double total_rows = static_cast<double> (r.total_rows ());
  const int nb = static_cast<int> (r.bucket_count ());

  double nonmcv_lt_rows = 0.0;
  double nonmcv_le_rows = 0.0;
  if (nb > 0)
    {
      int b = r.find_bucket<T> (v);
      if (b < 0)
	{
	  b = 0;
	}
      /* The first bucket has no previous endpoint stored (its lower bound is unknown), so
       * bucket_hi (b - 1) would read bucket record (uint) -1 -> assert in debug / out-of-bounds in
       * release. At (or above) its endpoint the whole bucket lies below-or-equal v. For a value
       * inside it, mirror the second bucket's width below `hi` to approximate the missing lower
       * bound: with q = dist(v,hi) / dist(v,hi2) (via the kind's frac), the mirrored in-bucket
       * fraction is 1 - q/(1-q) -- ~1 just below the endpoint, 0 at one bucket-width below and
       * beyond. A probe far below the histogram's actual minimum thus contributes ~nothing (the
       * caller's 1/total_rows floor takes over) instead of half the first bucket's mass. */
      const T hi = r.bucket_hi<T> (b);
      double f;
      if (b == 0)
	{
	  if (v >= hi)
	    {
	      f = 1.0;
	    }
	  else if (nb > 1)
	    {
	      const T hi2 = r.bucket_hi<T> (1);
	      const double q = frac (v, hi2, hi);
	      /* a probe at -inf measures infinity against infinity (q is NaN): it is as far below as a value can be,
	       * so it takes nothing from the bucket, like any q past one bucket-width */
	      f = ! (q < 0.5) ? 0.0 : clamp01 (1.0 - q / (1.0 - q));
	    }
	  else
	    {
	      f = 0.5;		/* single bucket: no width information to extrapolate from */
	    }
	}
      else
	{
	  const T lo = r.bucket_hi<T> (b - 1);
	  f = frac (lo, hi, v);
	}
      const double bucket_rows = static_cast<double> (r.bucket_rows (b));
      nonmcv_le_rows = static_cast<double> (r.bucket_cumulative (b - 1)) + bucket_rows * f;

      /* Rows equal to v belong on the <= side only. They are identifiable just when the probe is
       * the bucket's stored endpoint: the bucket then contributes all of its rows (f == 1.0), so
       * the endpoint's own rows come back off to leave the strictly-less mass. The bucket's
       * distinct count spreads them evenly, the same uniformity the interpolation above assumes.
       * A bucket holding a single distinct value -- a column whose rows all carry the same value
       * is the extreme -- returns its whole mass, so "< v" correctly falls to zero there. */
      double eq_rows = 0.0;
      if (v == hi)
	{
	  const double bucket_ndv = static_cast<double> (r.bucket_approx_ndv (b));
	  eq_rows = (bucket_ndv >= 1.0) ? (bucket_rows / bucket_ndv) : bucket_rows;
	}
      nonmcv_lt_rows = (nonmcv_le_rows > eq_rows) ? (nonmcv_le_rows - eq_rows) : 0.0;
    }
  nonmcv_lt_frac = (total_rows > 0.0) ? nonmcv_lt_rows / total_rows : 0.0;
  nonmcv_le_frac = (total_rows > 0.0) ? nonmcv_le_rows / total_rows : 0.0;

  mcv_lt = 0.0;
  mcv_le = 0.0;
  const int nmcv = static_cast<int> (r.mcv_count ());
  for (int i = 0; i < nmcv; i++)
    {
      const T mv = r.mcv_hi<T> (i);
      const double f = r.mcv_freq (i);
      if (mv < v)
	{
	  mcv_lt += f;
	  mcv_le += f;
	}
      else if (mv == v)
	{
	  mcv_le += f;
	}
    }
}

/* histogram_key_kind the blob's 8B value slots decode as, per the builder's write_value_slot ().
 * Probing with a different kind would decode the slots with the wrong template: garbage estimates
 * for numerics, and for the string template an out-of-range string_view in a release build. */
static hist::histogram_key_kind
histogram_key_kind_for_type (DB_TYPE type)
{
  switch (type)
    {
    case DB_TYPE_INTEGER:
    case DB_TYPE_SHORT:
    case DB_TYPE_BIGINT:
    case DB_TYPE_ENUMERATION:
      return hist::histogram_key_kind::i64;
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_MONETARY:
    case DB_TYPE_NUMERIC:
      return hist::histogram_key_kind::dbl;
    case DB_TYPE_STRING:
    case DB_TYPE_CHAR:
    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
      return hist::histogram_key_kind::str;
    case DB_TYPE_TIME:
    case DB_TYPE_DATE:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPLTZ:
    case DB_TYPE_TIMESTAMPTZ:
    case DB_TYPE_DATETIME:
    case DB_TYPE_DATETIMELTZ:
    case DB_TYPE_DATETIMETZ:
      return hist::histogram_key_kind::u64;
    default:
      return hist::histogram_key_kind::invalid;
    }
}

/* the equality estimate of one constant against a column whose histogram is already open in
 * histogram_reader: histogram_get_equal_selectivity () past the blob parse, which is most of a
 * probe's cost and is the same for every constant of the column */
static void
histogram_equal_selectivity_with_reader (hist::HistogramReader &histogram_reader, PT_NODE *lhs,
    DB_VALUE *rhs_db_value, double *selectivity, bool *success)
{
  hist::histogram_key key;
  if (!histogram_extract_key (rhs_db_value, histogram_reader.value_type (), key))
    {
      *success = false;
      return;
    }

  {
    const hist::histogram_key_kind col_kind = histogram_key_kind_for_type (histogram_reader.value_type ());
    if (key.kind != col_kind)
      {
	/* Equality probes carry cross-kind numeric constants just as range probes do: `m = 1` on a
	 * MONETARY/DOUBLE/NUMERIC/FLOAT column extracts an i64 key (integer literals are the common
	 * way such predicates are written), and rejecting it here would silently disable the
	 * histogram for the most common equality form on those columns. Promote the same safe
	 * numeric cases as histogram_get_comp_selectivity; anything else (string vs numeric,
	 * datetime vs numeric, a blob/column kind disagreement -- no known producing path today,
	 * since ALTER drops the histogram outright) still falls back to the default estimate,
	 * since decoding the slots with the wrong template would produce garbage. */
	if (col_kind == hist::histogram_key_kind::dbl && key.kind == hist::histogram_key_kind::i64)
	  {
	    key.dbl = static_cast<double> (key.i64);
	    key.kind = hist::histogram_key_kind::dbl;
	  }
	else if (col_kind == hist::histogram_key_kind::i64 && key.kind == hist::histogram_key_kind::dbl
		 && key.dbl >= -9.0e18 && key.dbl <= 9.0e18 && key.dbl == std::floor (key.dbl))
	  {
	    /* a fractional constant can equal no integer value; leave that case to the default
	     * estimate rather than claiming a zero-selectivity fact the optimizer would trust. */
	    key.i64 = static_cast<std::int64_t> (key.dbl);
	    key.kind = hist::histogram_key_kind::i64;
	  }
	else
	  {
	    *success = false;
	    return;
	  }
      }
  }

  const double total_rows = static_cast<double> (histogram_reader.total_rows ());
  if (total_rows <= 0.0)
    {
      *success = false;
      return;
    }

  int mcv_index = -1;
  double mcv_matched_freq = 0.0;
  switch (key.kind)
    {
    case hist::histogram_key_kind::i64:
      mcv_index = histogram_reader.find_mcv<std::int64_t> (key.i64);
      break;
    case hist::histogram_key_kind::dbl:
      mcv_index = histogram_reader.find_mcv<double> (key.dbl);
      break;
    case hist::histogram_key_kind::str:
    {
      const DB_TYPE probe_type = DB_VALUE_TYPE (rhs_db_value);

      if (probe_type == DB_TYPE_BIT || probe_type == DB_TYPE_VARBIT)
	{
	  /* bit strings have no collation: db_string_compare () rejects the CHAR-vs-BIT
	   * category mix outright, and plain byte equality is already exact for them */
	  mcv_index = histogram_reader.find_mcv<std::string_view> (std::string_view (key.str));
	  break;
	}

      /* Runtime equality resolves the common collation of the column and the probe, so a
       * whole equivalence class can match (case variants under a _ci collation) even though
       * the byte-sorted MCV list stores them as distinct entries. Sweep the list with the
       * runtime comparator and sum every matching MCV's mass; under a binary collation this
       * reproduces the plain byte lookup. The probe bytes are key.str, NOT the raw constant:
       * histogram_extract_key normalized them by the column's rule (CHAR stripped, VARCHAR kept
       * -- hist::string_key_size_for_column), the same rule the sampler stored them under.
       * Both sides are built under the resolved common collation, which db_string_compare ()
       * requires as a precondition. */
      int column_codeset, column_collation;
      int common_coll_id = -1;

      histogram_lhs_string_domain (lhs, db_get_string_codeset (rhs_db_value),
				   db_get_string_collation (rhs_db_value), &column_codeset, &column_collation);
      LANG_RT_COMMON_COLL (column_collation, db_get_string_collation (rhs_db_value), common_coll_id);
      if (common_coll_id == -1)
	{
	  *success = false;
	  return;
	}

      if ((LANG_IS_COERCIBLE_COLL (common_coll_id) || common_coll_id == LANG_COLL_BINARY)
	  && !prm_get_bool_value (PRM_ID_IGNORE_TRAILING_SPACE))
	{
	  /* a binary collation that keeps trailing spaces significant equates exactly the equal
	   * byte strings: at most one MCV can match, and the byte-sorted list finds it by binary
	   * search -- the sweep below would reach the same answer comparing every MCV */
	  mcv_index = histogram_reader.find_mcv<std::string_view> (std::string_view (key.str));
	  break;
	}

      er_stack_push ();
      for (int i = 0; i < static_cast<int> (histogram_reader.mcv_count ()); i++)
	{
	  if (string_values_equal_under_collation_unshielded (histogram_reader.mcv_hi<std::string_view> (i),
	      std::string_view (key.str), column_codeset, common_coll_id))
	    {
	      mcv_matched_freq += histogram_reader.mcv_freq (i);
	    }
	}
      er_stack_pop ();
      break;
    }
    case hist::histogram_key_kind::u64:
      mcv_index = histogram_reader.find_mcv<std::uint64_t> (key.u64);
      break;
    case hist::histogram_key_kind::invalid:
    default:
      assert (false);
      *success = false;
      return;
    }

  if (mcv_index >= 0)
    {
      /* an MCV's population frequency is its stored frequency. */
      *selectivity = histogram_reader.mcv_freq (mcv_index);
    }
  else if (mcv_matched_freq > 0.0)
    {
      /* the collation-aware sweep above: total mass of the probe's equivalence class */
      *selectivity = mcv_matched_freq;
    }
  else
    {
      /* equality selectivity for a non-MCV value: residual mass spread over the non-MCV distinct
       * values -> (1 - Σmcv_freq - nullfrac) / (ndistinct - nmcv). */
      const double nonmcv_distinct = static_cast<double> (histogram_reader.nonmcv_distinct ());
      double rest = 1.0 - histogram_reader.mcv_total_frequency () - histogram_reader.null_frequency ();
      if (rest < 0.0)
	{
	  rest = 0.0;
	}
      if (nonmcv_distinct >= 1.0)
	{
	  *selectivity = rest / nonmcv_distinct;
	}
      else
	{
	  *selectivity = 1.0 / total_rows;
	}
    }

  /* The caller (qo_expr_selectivity) multiplies the returned selectivity by
   * (1 - null_frequency). Our values above are fractions of ALL rows, so divide the
   * null mass back out here to return a non-null-conditional selectivity; the caller's
   * multiply then restores the correct all-rows fraction (avoids double-counting nulls). */
  const double nonnull_frac = 1.0 - histogram_reader.null_frequency ();
  if (nonnull_frac > 1e-9)
    {
      *selectivity /= nonnull_frac;
    }

  if (*selectivity < 0.0)
    {
      *selectivity = 0.0;
    }
  if (*selectivity > 1.0)
    {
      *selectivity = 1.0;
    }
  if (*selectivity <= 0.0)
    {
      *selectivity = 1.0 / total_rows;	/* avoid a zero-cardinality estimate */
    }
  *success = true;
  return;
}

void
histogram_get_equal_selectivity (PT_NODE *lhs, DB_VALUE *rhs_db_value, double *selectivity, bool *success)
{
  assert (selectivity != NULL);

  if (rhs_db_value == NULL)
    {
      *success = false;
      return;
    }

  hist::HistogramReader histogram_reader;
  if (!histogram_init_reader_from_lhs (lhs, histogram_reader))
    {
      *success = false;
      return;
    }

  histogram_equal_selectivity_with_reader (histogram_reader, lhs, rhs_db_value, selectivity, success);
}

/*
 * histogram_get_equal_selectivity_sum () - the sum of the equality estimates of many constants
 *   against one column, each exactly as histogram_get_equal_selectivity () prices it
 *   lhs (in)    : column node
 *   values (in) : the constants; a NULL entry or a NULL value adds nothing
 *   n (in)      : number of constants
 *   sum (out)   : the sum
 *   success (out): false when the column has no usable histogram or a constant cannot be priced
 *
 * The histogram is opened once for all of them: a row snapshot prices hundreds of keys of one
 * join at a time (CBRD-27478), and a per-key probe would parse the blob again for each.
 */
void
histogram_get_equal_selectivity_sum (PT_NODE *lhs, DB_VALUE **values, int n, double *sum, bool *success)
{
  hist::HistogramReader histogram_reader;
  double one;

  assert (sum != NULL && success != NULL);
  *sum = 0.0;
  *success = false;

  if (!histogram_init_reader_from_lhs (lhs, histogram_reader))
    {
      return;
    }

  for (int i = 0; i < n; i++)
    {
      if (values[i] == NULL || DB_IS_NULL (values[i]))
	{
	  continue;
	}
      one = 0.0;
      histogram_equal_selectivity_with_reader (histogram_reader, lhs, values[i], &one, success);
      if (!*success)
	{
	  return;
	}
      *sum += one;
    }
  *success = true;
}

void
histogram_get_comp_selectivity (PT_NODE *lhs, DB_VALUE *rhs_db_value, bool is_ge, bool include_equal,
				double *selectivity,
				bool *success)
{
  assert (selectivity != NULL);

  if (rhs_db_value == NULL)
    {
      *success = false;
      return;
    }

  hist::HistogramReader histogram_reader;
  if (!histogram_init_reader_from_lhs (lhs, histogram_reader))
    {
      *success = false;
      return;
    }
  hist::histogram_key key;
  if (!histogram_extract_key (rhs_db_value, histogram_reader.value_type (), key))
    {
      *success = false;
      return;
    }

  {
    const hist::histogram_key_kind col_kind = histogram_key_kind_for_type (histogram_reader.value_type ());
    if (key.kind != col_kind)
      {
	/* Range probes commonly carry a cross-kind numeric constant -- price < 100 on a
	 * DOUBLE/NUMERIC column, c_int < 5000.0 -- and rejecting them here would discard the
	 * histogram for the most common range predicates. (Equality probes arrive the same way;
	 * histogram_get_equal_selectivity applies the same promotion.) Promote safe numeric cases
	 * to the column's stored kind; anything else (string vs numeric, datetime vs numeric, a
	 * blob/column kind disagreement -- no known producing path today, since ALTER drops the
	 * histogram outright) still falls back to the default estimate, since decoding the slots
	 * with the wrong template would produce garbage. */
	if (col_kind == hist::histogram_key_kind::dbl && key.kind == hist::histogram_key_kind::i64)
	  {
	    key.dbl = static_cast<double> (key.i64);
	    key.kind = hist::histogram_key_kind::dbl;
	  }
	else if (col_kind == hist::histogram_key_kind::i64 && key.kind == hist::histogram_key_kind::dbl
		 && key.dbl >= -9.0e18 && key.dbl <= 9.0e18)
	  {
	    const double fl = std::floor (key.dbl);
	    if (key.dbl == fl)
	      {
		key.i64 = static_cast<std::int64_t> (fl);
	      }
	    else
	      {
		/* over integers, x < c and x <= c are both x < floor(c)+1;
		 * x > c and x >= c are both x >= floor(c)+1 */
		key.i64 = static_cast<std::int64_t> (fl) + 1;
		include_equal = is_ge;
	      }
	    key.kind = hist::histogram_key_kind::i64;
	  }
	else
	  {
	    *success = false;
	    return;
	  }
      }
  }

  const double total_rows = static_cast<double> (histogram_reader.total_rows ());
  if (total_rows <= 0.0)
    {
      *success = true;
      *selectivity = 0.0;
      return;
    }

  double nonmcv_lt_frac = 0.0;
  double nonmcv_le_frac = 0.0;
  double mcv_lt = 0.0;
  double mcv_le = 0.0;

  switch (key.kind)
    {
    case hist::histogram_key_kind::i64:
      comp_parts<std::int64_t> (histogram_reader, key.i64, numeric_domain_frac_i64_lt,
				nonmcv_lt_frac, nonmcv_le_frac, mcv_lt, mcv_le);
      break;
    case hist::histogram_key_kind::dbl:
      comp_parts<double> (histogram_reader, key.dbl, numeric_domain_frac_dbl_lt,
			  nonmcv_lt_frac, nonmcv_le_frac, mcv_lt, mcv_le);
      break;
    case hist::histogram_key_kind::str:
      comp_parts<std::string_view> (histogram_reader, std::string_view (key.str), string_domain_frac_lt,
				    nonmcv_lt_frac, nonmcv_le_frac, mcv_lt, mcv_le);
      break;
    case hist::histogram_key_kind::u64:
      comp_parts<std::uint64_t> (histogram_reader, key.u64, numeric_domain_frac_u64_lt,
				 nonmcv_lt_frac, nonmcv_le_frac, mcv_lt, mcv_le);
      break;
    case hist::histogram_key_kind::invalid:
    default:
      assert (false);
      *success = false;
      return;
    }

  /* P(col < v) and P(col <= v) as fractions of ALL rows */
  const double f_lt = nonmcv_lt_frac + mcv_lt;
  const double f_le = nonmcv_le_frac + mcv_le;
  const double nullfrac = histogram_reader.null_frequency ();

  double sel;
  if (is_ge)
    {
      /* ">=" excludes strictly-less rows and nulls; ">" excludes <= rows and nulls */
      sel = include_equal ? (1.0 - nullfrac - f_lt) : (1.0 - nullfrac - f_le);
    }
  else
    {
      sel = include_equal ? f_le : f_lt;
    }

  /* return a non-null-conditional selectivity; the caller multiplies by (1 - nullfrac).
   * (see histogram_get_equal_selectivity for the rationale) */
  const double nonnull_frac = 1.0 - nullfrac;
  if (nonnull_frac > 1e-9)
    {
      sel /= nonnull_frac;
    }

  if (sel < 0.0)
    {
      sel = 0.0;
    }
  if (sel > 1.0)
    {
      sel = 1.0;
    }

  /* Out-of-range hedge, symmetric with the equal/LIKE paths: a probe value past the histogram's
   * upper bound (e.g. col > stored_max on an append-only key/date column whose statistics have
   * gone stale) otherwise collapses to exactly 0. Floor it at 1/total_rows so a slightly stale
   * histogram never estimates a genuinely-populated range at zero rows. The lower out-of-range
   * side is already hedged by the first bucket's half-mass in comp_parts (). */
  if (sel <= 0.0)
    {
      sel = 1.0 / total_rows;
    }

  *selectivity = sel;
  *success = true;
  return;
}

/* a numeric or temporal probe value as a position on the column's key scale (the scale the
 * histogram interpolates on); false for a kind that has no such scale or a value it cannot place.
 * long double: a double holds the integers only up to 2^53, and BIGINT keys past it -- an identifier made
 * of a time and a sequence -- would fold distinct values together, so that a span of keys reads as none
 * and the estimate falls back to one row; the x86-64 long double holds every 64-bit integer */
static bool
histogram_key_position (const hist::HistogramReader &reader, const DB_VALUE *value, long double *pos)
{
  hist::histogram_key key;
  const hist::histogram_key_kind col_kind = histogram_key_kind_for_type (reader.value_type ());

  if (value == NULL || DB_IS_NULL (value) || !histogram_extract_key (value, reader.value_type (), key))
    {
      return false;
    }
  switch (col_kind)
    {
    case hist::histogram_key_kind::i64:
      if (key.kind == hist::histogram_key_kind::i64)
	{
	  *pos = static_cast<long double> (key.i64);
	  return true;
	}
      if (key.kind == hist::histogram_key_kind::dbl)
	{
	  *pos = key.dbl;
	  return true;
	}
      return false;
    case hist::histogram_key_kind::dbl:
      if (key.kind == hist::histogram_key_kind::dbl)
	{
	  *pos = key.dbl;
	  return true;
	}
      if (key.kind == hist::histogram_key_kind::i64)
	{
	  *pos = static_cast<long double> (key.i64);
	  return true;
	}
      return false;
    case hist::histogram_key_kind::u64:
      if (key.kind == hist::histogram_key_kind::u64)
	{
	  *pos = static_cast<long double> (key.u64);
	  return true;
	}
      return false;
    default:
      return false;
    }
}

/* the largest value the histogram saw and the values one row spans above its first bucket, on the
 * key scale. The first bucket's lower bound is not stored, so the span is measured from its endpoint
 * over the rows above it. A column of few values -- one day per value -- has them all as most common
 * values and no bucket, or one: the span is then measured from the smallest of those values. */
template <typename T>
static bool
histogram_upper_scale (const hist::HistogramReader &reader, long double *max_pos, long double *span_per_row)
{
  const int nb = static_cast<int> (reader.bucket_count ());
  const int nmcv = static_cast<int> (reader.mcv_count ());
  const double total_rows = static_cast<double> (reader.total_rows ());
  long double low, high, rows_above_low;

  if (total_rows <= 0.0)
    {
      return false;
    }
  if (nb >= 2)
    {
      low = static_cast<long double> (reader.bucket_hi<T> (0));
      high = static_cast<long double> (reader.bucket_hi<T> (nb - 1));
      rows_above_low = static_cast<long double> (reader.bucket_cumulative (nb - 1));
      rows_above_low -= static_cast<long double> (reader.bucket_cumulative (0));
    }
  else if (nmcv >= 2)
    {
      low = static_cast<long double> (reader.mcv_hi<T> (0));
      for (int i = 1; i < nmcv; i++)
	{
	  const long double v = static_cast<long double> (reader.mcv_hi<T> (i));

	  if (v < low)
	    {
	      low = v;
	    }
	}
      high = low;
      rows_above_low = 0.0L;
      if (nb == 1 && static_cast<long double> (reader.bucket_hi<T> (0)) > low)
	{
	  /* the one bucket: its rows are counted as above the smallest common value */
	  high = static_cast<long double> (reader.bucket_hi<T> (0));
	  rows_above_low = static_cast<long double> (reader.bucket_cumulative (0));
	}
    }
  else
    {
      return false;
    }
  for (int i = 0; i < nmcv; i++)
    {
      const long double v = static_cast<long double> (reader.mcv_hi<T> (i));

      if (v > high)
	{
	  high = v;
	}
      if (v > low)
	{
	  rows_above_low += reader.mcv_freq (i) * total_rows;
	}
    }
  if (high <= low || rows_above_low < 1.0)
    {
      return false;
    }
  *max_pos = high;
  *span_per_row = (high - low) / rows_above_low;
  return true;
}

/* how the bytes after the shared prefix are read as digits of a position: where the three reference strings all hold
 * a decimal digit the byte counts in base 10 (an order number, a date written in digits, are then placed as the
 * numbers they are), where they hold one same byte it is a separator and is skipped, and anywhere else the byte
 * counts in base 257 as string_pos () reads it */
struct histogram_string_scale
{
  static const std::size_t MAX_BYTES = 16;	/* the bytes string_pos () reads */
  std::size_t prefix;
  int radix[MAX_BYTES];		/* 10, 1 (skipped) or 257 */
};

static void
histogram_string_scale_init (histogram_string_scale &scale, std::size_t prefix, std::string_view a, std::string_view b,
			     std::string_view c)
{
  scale.prefix = prefix;
  for (std::size_t i = 0; i < histogram_string_scale::MAX_BYTES; i++)
    {
      const std::size_t at = prefix + i;

      scale.radix[i] = 257;
      if (at < a.size () && at < b.size () && at < c.size ())
	{
	  const unsigned char x = a[at], y = b[at], z = c[at];

	  if (x >= '0' && x <= '9' && y >= '0' && y <= '9' && z >= '0' && z <= '9')
	    {
	      scale.radix[i] = 10;
	    }
	  else if (x == y && y == z)
	    {
	      scale.radix[i] = 1;
	    }
	}
    }
}

/* the bytes of a string after the shared prefix as a position on the scale, in long double */
static long double
histogram_string_pos (const histogram_string_scale &scale, std::string_view s)
{
  long double acc = 0.0L, factor = 1.0L;

  for (std::size_t i = 0; i < histogram_string_scale::MAX_BYTES && scale.prefix + i < s.size (); i++)
    {
      const unsigned char ch = s[scale.prefix + i];
      long double digit;

      if (scale.radix[i] == 1)
	{
	  continue;
	}
      if (scale.radix[i] == 10)
	{
	  digit = (ch < '0') ? 0.0L : (ch > '9') ? 9.0L : static_cast<long double> (ch - '0');
	}
      else
	{
	  digit = static_cast<long double> (ch) + 1.0L;
	}
      factor /= static_cast<long double> (scale.radix[i]);
      acc += digit * factor;
    }
  return acc;
}

/* the number of leading bytes three strings share */
static std::size_t
histogram_common_prefix (std::string_view a, std::string_view b, std::string_view c)
{
  std::size_t n = 0;

  while (n < a.size () && n < b.size () && n < c.size () && a[n] == b[n] && b[n] == c[n])
    {
      n++;
    }
  return n;
}

/* the string counterpart of histogram_upper_scale (): the endpoint of the first bucket, the largest value the
 * histogram saw, and the rows above that endpoint */
static bool
histogram_upper_strings (const hist::HistogramReader &reader, std::string_view *low, std::string_view *high,
			 double *rows_above_low)
{
  const int nb = static_cast<int> (reader.bucket_count ());
  const int nmcv = static_cast<int> (reader.mcv_count ());
  const double total_rows = static_cast<double> (reader.total_rows ());

  if (total_rows <= 0.0)
    {
      return false;
    }
  if (nb >= 2)
    {
      *low = reader.bucket_hi<std::string_view> (0);
      *high = reader.bucket_hi<std::string_view> (nb - 1);
      *rows_above_low = static_cast<double> (reader.bucket_cumulative (nb - 1));
      *rows_above_low -= static_cast<double> (reader.bucket_cumulative (0));
    }
  else if (nmcv >= 2)
    {
      /* few values, all of them most common values: measured from the smallest of them (histogram_upper_scale ()) */
      *low = reader.mcv_hi<std::string_view> (0);
      for (int i = 1; i < nmcv; i++)
	{
	  const std::string_view v = reader.mcv_hi<std::string_view> (i);

	  if (v < *low)
	    {
	      *low = v;
	    }
	}
      *high = *low;
      *rows_above_low = 0.0;
      if (nb == 1 && reader.bucket_hi<std::string_view> (0) > *low)
	{
	  *high = reader.bucket_hi<std::string_view> (0);
	  *rows_above_low = static_cast<double> (reader.bucket_cumulative (0));
	}
    }
  else
    {
      return false;
    }
  for (int i = 0; i < nmcv; i++)
    {
      const std::string_view v = reader.mcv_hi<std::string_view> (i);

      if (v > *high)
	{
	  *high = v;
	}
      if (v > *low)
	{
	  *rows_above_low += reader.mcv_freq (i) * total_rows;
	}
    }
  return *high > *low && *rows_above_low >= 1.0;
}

/*
 * histogram_get_stale_upper_selectivity () - the part of a range above the histogram's largest value,
 *   when rows were added there after the statistics were gathered
 *   return           : true when sel was estimated; false leaves the caller's estimate as it is
 *   lhs (in)         : column node
 *   lo (in)          : lower bound of the range (NULL: none)
 *   hi (in)          : upper bound of the range, unless hi_unbounded
 *   hi_unbounded (in): the range has no upper bound (col > lo, col >= lo)
 *   live_extent (in) : the rows the column's class holds now and the column's largest value now (from an
 *                      index on it); asked only when the range reaches above the histogram. false: unknown
 *   selectivity (in/out): in, the histogram's estimate of the range; out, the range's rows now -- its part
 *                      among the values the histogram saw plus its part above them -- as a fraction of the
 *                      column's non-NULL rows now. Both are on the scale of the histogram estimators, which
 *                      qo_expr_selectivity () multiplies by 1 - null_frequency once
 *
 * A probe past the histogram's upper bound reads as one row (see histogram_get_comp_selectivity ()),
 * and so does a range between two such bounds. On a column whose values only grow -- a creation time,
 * a sequence number -- every row added after UPDATE STATISTICS lies up there: a "latest" range that
 * holds a tenth of the table was priced at one row and won over a far more selective index
 * (CBRD-28110). So when the range reaches above the histogram, ask how far the column's values reach
 * now (the largest key of an index on it) and how many rows the class holds now. Values above the
 * histogram's largest one are counted at the density the histogram measured, at most as many as the
 * rows added, and the range is priced by its overlap with them, added to its part among the old values:
 * the histogram's fraction of the old rows and of the added rows that did not go above. When nothing lies
 * above the histogram -- no rows added, or added among the old values, as on a column of random values --
 * nothing changes.
 */
bool
histogram_get_stale_upper_selectivity (PT_NODE *lhs, DB_VALUE *lo, DB_VALUE *hi, bool hi_unbounded,
				       bool (*live_extent) (void *arg, double *current_rows, DB_VALUE *max_value),
				       void *arg, double *selectivity)
{
  hist::HistogramReader reader;
  DB_VALUE live_max;
  long double max_pos = 0.0, span_per_row = 0.0, lo_pos = 0.0, hi_pos = 0.0, live_max_pos = 0.0, from, to;
  long double tail_pos;
  double total_rows, now_rows = 0.0, non_null, old_rows, now_non_null, added_rows, rows_above, tail_rows;
  bool has_lo, scaled = false, placed;

  assert (selectivity != NULL);

  if (!histogram_init_reader_from_lhs (lhs, reader))
    {
      return false;
    }
  if (histogram_key_kind_for_type (reader.value_type ()) == hist::histogram_key_kind::str)
    {
      /* a string column: its values are placed by their bytes after the prefix they share (histogram_string_scale) */
      hist::histogram_key lo_key, hi_key, live_key;
      std::string_view low_str, high_str, lo_str, hi_str, live_str;
      double rows_above_low = 0.0;
      int codeset = 0, collation = 0;
      histogram_string_scale scale;

      /* The largest key of the index follows the collation and the positions follow the bytes: only under a
       * binary collation are the two the same order. */
      histogram_lhs_string_domain (lhs, LANG_SYS_CODESET, LANG_SYS_COLLATION, &codeset, &collation);
      if (!LANG_IS_COERCIBLE_COLL (collation) || !histogram_upper_strings (reader, &low_str, &high_str, &rows_above_low))
	{
	  return false;
	}
      has_lo = (lo != NULL && !DB_IS_NULL (lo));
      if (has_lo)
	{
	  if (!histogram_extract_key (lo, reader.value_type (), lo_key) || lo_key.kind != hist::histogram_key_kind::str)
	    {
	      return false;
	    }
	  lo_str = lo_key.str;
	}
      if (!hi_unbounded)
	{
	  if (hi == NULL || DB_IS_NULL (hi) || !histogram_extract_key (hi, reader.value_type (), hi_key)
	      || hi_key.kind != hist::histogram_key_kind::str)
	    {
	      return false;
	    }
	  hi_str = hi_key.str;
	  if (hi_str <= high_str)
	    {
	      /* the range ends inside the histogram: nothing to add, and no reason to ask the server */
	      return false;
	    }
	}

      db_make_null (&live_max);
      if (!live_extent (arg, &now_rows, &live_max))
	{
	  db_value_clear (&live_max);
	  return false;
	}
      placed = (histogram_extract_key (&live_max, reader.value_type (), live_key)
		&& live_key.kind == hist::histogram_key_kind::str);
      db_value_clear (&live_max);
      live_str = live_key.str;
      if (!placed || live_str <= high_str)
	{
	  return false;
	}

      /* Values between two strings that share a prefix share it too, so the bounds, once cut to the part above the
       * histogram, are placed after the prefix of its first endpoint, its largest value and the largest value now:
       * the bytes that tell them apart are then within the precision of the position (a key like 'ORD-000123'
       * differs from its neighbours only past the eighth byte). */
      histogram_string_scale_init (scale, histogram_common_prefix (low_str, high_str, live_str), low_str, high_str,
				   live_str);
      max_pos = histogram_string_pos (scale, high_str);
      live_max_pos = histogram_string_pos (scale, live_str);
      span_per_row = (max_pos - histogram_string_pos (scale, low_str)) / rows_above_low;
      if (span_per_row <= 0.0L || live_max_pos <= max_pos)
	{
	  return false;
	}
      lo_pos = (has_lo
		&& lo_str > high_str) ? histogram_string_pos (scale, (lo_str < live_str) ? lo_str : live_str) : max_pos;
      has_lo = true;
      hi_pos = (hi_unbounded || hi_str > live_str) ? live_max_pos : histogram_string_pos (scale, hi_str);
    }
  else
    {
      switch (histogram_key_kind_for_type (reader.value_type ()))
	{
	case hist::histogram_key_kind::i64:
	  scaled = histogram_upper_scale<std::int64_t> (reader, &max_pos, &span_per_row);
	  break;
	case hist::histogram_key_kind::dbl:
	  scaled = histogram_upper_scale<double> (reader, &max_pos, &span_per_row);
	  break;
	case hist::histogram_key_kind::u64:
	  scaled = histogram_upper_scale<std::uint64_t> (reader, &max_pos, &span_per_row);
	  break;
	default:
	  return false;
	}
      if (!scaled)
	{
	  return false;
	}

      has_lo = histogram_key_position (reader, lo, &lo_pos);
      if (lo != NULL && !has_lo)
	{
	  return false;
	}
      if (!hi_unbounded)
	{
	  if (!histogram_key_position (reader, hi, &hi_pos))
	    {
	      return false;
	    }
	  if (hi_pos <= max_pos)
	    {
	      /* the range ends inside the histogram: nothing to add, and no reason to ask the server */
	      return false;
	    }
	}

      db_make_null (&live_max);
      if (!live_extent (arg, &now_rows, &live_max))
	{
	  db_value_clear (&live_max);
	  return false;
	}
      placed = histogram_key_position (reader, &live_max, &live_max_pos);
      db_value_clear (&live_max);
    }

  total_rows = static_cast<double> (reader.total_rows ());
  non_null = 1.0 - reader.null_frequency ();
  if (!placed || now_rows <= total_rows || live_max_pos <= max_pos || non_null <= 0.0)
    {
      return false;
    }

  /* the added rows hold NULLs in the same proportion as the counted ones */
  old_rows = total_rows * non_null;
  now_non_null = now_rows * non_null;
  added_rows = now_non_null - old_rows;
  rows_above = static_cast<double> ((live_max_pos - max_pos) / span_per_row);
  if (rows_above <= 0.0)
    {
      return false;
    }
  to = (hi_unbounded || hi_pos > live_max_pos) ? live_max_pos : hi_pos;
  if (rows_above <= added_rows)
    {
      /* the values above the histogram hold rows at the measured density up to the largest value now */
      from = (has_lo && lo_pos > max_pos) ? lo_pos : max_pos;
      tail_rows = (to > from) ? rows_above * static_cast<double> ((to - from) / (live_max_pos - max_pos)) : 0.0;
    }
  else
    {
      /* more values lie above than the added rows fill at the measured density, so some of them hold no row.
       * Either the values jumped and went on from there (a new year in a date written as digits, a sequence
       * restarted higher): the added rows end at the largest value now. Or the largest value is one row far
       * away (9999-12-31 for a date not known yet): the added rows start at the histogram's largest value.
       * The largest key alone does not tell which, and pricing a range of the added rows at one row is the
       * costly mistake, so the range takes the larger of its two overlaps. */
      const long double width = static_cast<long double> (added_rows) * span_per_row;
      long double part;

      rows_above = added_rows;
      tail_pos = live_max_pos - width;
      from = (has_lo && lo_pos > tail_pos) ? lo_pos : tail_pos;
      tail_rows = (to > from) ? added_rows * static_cast<double> ((to - from) / width) : 0.0;

      from = (has_lo && lo_pos > max_pos) ? lo_pos : max_pos;
      part = ((to < max_pos + width) ? to : max_pos + width) - from;
      if (part > 0.0L && added_rows * static_cast<double> (part / width) > tail_rows)
	{
	  tail_rows = added_rows * static_cast<double> (part / width);
	}
    }
  if (tail_rows <= 0.0)
    {
      return false;
    }

  /* the range's rows now: the histogram's fraction of the values it saw, over the old rows and the added
   * rows that went among them, and its overlap with the rows above. Keeping only the larger of the two
   * dropped one of them when the range starts inside the histogram and reaches above it. */
  *selectivity = clamp01 ((*selectivity * (old_rows + added_rows - rows_above) + tail_rows) / now_non_null);
  return true;
}

/*
 * histogram_get_total_rows () - the row count the column's histogram was built from
 *   return               : true when the column has a usable histogram (total_rows is then set)
 *   lhs (in)             : column node
 *   total_rows (out)     : rows the histogram summarizes
 *
 * A caller that builds a range selectivity out of two single probes cannot apply the one-row
 * floor those probes apply individually (the floor is inside them, and their difference is not),
 * so it needs the same denominator to hedge the combined estimate with.
 */
bool
histogram_get_total_rows (PT_NODE *lhs, double *total_rows)
{
  hist::HistogramReader histogram_reader;

  assert (total_rows != NULL);

  if (!histogram_init_reader_from_lhs (lhs, histogram_reader))
    {
      return false;
    }

  *total_rows = static_cast<double> (histogram_reader.total_rows ());
  return *total_rows > 0.0;
}

/*
 * mcv_join_parts () - match up the two sorted MCV lists for an equijoin.
 *   matchprodfreq (out): Σ freq1 * freq2 over MCV values present on BOTH sides
 *   matchfreq1/2 (out) : Σ freq of the matched MCVs on each side
 *   nmatches (out)     : number of matched MCV values
 * Both lists are sorted ascending with unique values, so a two-pointer merge finds
 * every match in O(n1 + n2) (instead of comparing every pair with
 * a nested loop).
 */
template <typename T>
static void
mcv_join_parts (const hist::HistogramReader &r1, const hist::HistogramReader &r2,
		double &matchprodfreq, double &matchfreq1, double &matchfreq2, int &nmatches)
{
  const std::uint32_t n1 = static_cast<std::uint32_t> (r1.mcv_count ());
  const std::uint32_t n2 = static_cast<std::uint32_t> (r2.mcv_count ());
  std::uint32_t i = 0, j = 0;

  matchprodfreq = 0.0;
  matchfreq1 = 0.0;
  matchfreq2 = 0.0;
  nmatches = 0;

  while (i < n1 && j < n2)
    {
      const T v1 = r1.mcv_hi<T> (i);
      const T v2 = r2.mcv_hi<T> (j);
      if (v1 == v2)
	{
	  const double f1 = r1.mcv_freq (i);
	  const double f2 = r2.mcv_freq (j);
	  matchprodfreq += f1 * f2;
	  matchfreq1 += f1;
	  matchfreq2 += f2;
	  nmatches++;
	  i++;
	  j++;
	}
      else if (v1 < v2)
	{
	  i++;
	}
      else
	{
	  j++;
	}
    }
}

/*
 * mcv_join_parts_str () - collation-aware variant of mcv_join_parts () for string columns.
 * The MCV lists are byte-sorted, but runtime join equality resolves the common collation of
 * the two columns, under which byte-distant values can be equal (case variants under a _ci
 * collation) -- a two-pointer merge over byte order would miss them.
 *
 * Every pair used to be compared, which costs n1 * n2 comparisons per join term: 90,000 with the
 * default 300 buckets, and the term is priced again on every compile. Instead the shorter list is
 * sorted once under the same runtime comparator and each value of the longer one binary-searches its
 * run of equal values, about (n1 + n2) * log2 (the shorter) comparisons. When one list is so short
 * that this would cost more than comparing every pair (one MCV against 300), every pair is compared
 * as before. The comparator is the one the executor's join uses (a total order -- the B-tree order of
 * the collation), so a value finds exactly the values it used to match. The matched pairs are summed
 * in the order the pairwise loop met them (side 1's order, then side 2's): the estimate does not
 * change by a bit, whichever way the pairs were found.
 *
 * return: false when the scratch arrays cannot be allocated -- the caller then has no estimate and falls
 *         back to its default, as for a column without a histogram (no exception leaves the planner)
 */
static bool
mcv_join_parts_str (const hist::HistogramReader &r1, const hist::HistogramReader &r2,
		    PT_NODE *lhs, PT_NODE *rhs,
		    double &matchprodfreq, double &matchfreq1, double &matchfreq2,
		    int &nmatches1, int &nmatches2)
{
  const int n1 = static_cast<int> (r1.mcv_count ());
  const int n2 = static_cast<int> (r2.mcv_count ());
  int codeset1, collation1, codeset2, collation2;
  int common_coll_id = -1;
  bool failed = false;

  matchprodfreq = 0.0;
  matchfreq1 = 0.0;
  matchfreq2 = 0.0;
  nmatches1 = 0;
  nmatches2 = 0;

  histogram_lhs_string_domain (lhs, LANG_SYS_CODESET, LANG_SYS_COLLATION, &codeset1, &collation1);
  histogram_lhs_string_domain (rhs, codeset1, collation1, &codeset2, &collation2);

  /* db_string_compare () requires pre-aligned collations; resolve the two columns' common
   * collation once, exactly like the executor does for the join predicate */
  LANG_RT_COMMON_COLL (collation1, collation2, common_coll_id);
  if (common_coll_id == -1)
    {
      return true;		/* incompatible collations: execution would error out too */
    }

  if (n1 <= 0 || n2 <= 0)
    {
      return true;
    }

  auto compare = [&] (std::string_view a, std::string_view b)
  {
    return string_values_compare_under_collation_unshielded (a, b, codeset1, common_coll_id, &failed);
  };

  /* the shorter list is the one sorted; the longer one probes it */
  const bool sort2 = (n2 <= n1);
  const int n_short = sort2 ? n2 : n1;
  const int n_long = sort2 ? n1 : n2;
  auto short_value = [&] (int k)
  {
    return sort2 ? r2.mcv_hi<std::string_view> (k) : r1.mcv_hi<std::string_view> (k);
  };
  auto long_value = [&] (int k)
  {
    return sort2 ? r1.mcv_hi<std::string_view> (k) : r2.mcv_hi<std::string_view> (k);
  };

  /* comparisons of each way: every pair, or a sort of the shorter list and, per value of the longer one,
   * a binary search plus the test that ends its run */
  int log2_short = 0;
  for (int k = n_short; k > 1; k >>= 1)
    {
      log2_short++;
    }
  const long pairwise_cost = static_cast<long> (n1) * n2;
  const long sorted_cost = static_cast<long> (n_short) * log2_short + static_cast<long> (n_long) * (log2_short + 2);

  std::vector<std::pair<int, int>> pairs;	/* (side 1, side 2) positions of equal values */
  std::vector<int> order;
  std::vector<bool> matched1, matched2;

  /* one shield around the whole sweep: a push and a pop per comparison cost more than the
   * comparison itself (see string_values_equal_under_collation_unshielded) */
  er_stack_push ();

  try
    {
      matched1.resize (static_cast<std::size_t> (n1), false);
      matched2.resize (static_cast<std::size_t> (n2), false);

      if (pairwise_cost <= sorted_cost)
	{
	  for (int i = 0; i < n1 && !failed; i++)
	    {
	      const std::string_view v1 = r1.mcv_hi<std::string_view> (i);

	      for (int j = 0; j < n2 && !failed; j++)
		{
		  if (compare (v1, r2.mcv_hi<std::string_view> (j)) == 0)
		    {
		      pairs.emplace_back (i, j);
		    }
		}
	    }
	}
      else
	{
	  order.resize (static_cast<std::size_t> (n_short));
	  for (int k = 0; k < n_short; k++)
	    {
	      order[static_cast<std::size_t> (k)] = k;
	    }
	  std::stable_sort (order.begin (), order.end (), [&] (int a, int b)
	  {
	    return compare (short_value (a), short_value (b)) < 0;
	  });

	  for (int l = 0; l < n_long && !failed; l++)
	    {
	      const std::string_view v = long_value (l);

	      auto it = std::lower_bound (order.begin (), order.end (), v, [&] (int k, std::string_view value)
	      {
		return compare (short_value (k), value) < 0;
	      });

	      for (; it != order.end () && compare (short_value (*it), v) == 0; ++it)
		{
		  if (sort2)
		    {
		      pairs.emplace_back (l, *it);
		    }
		  else
		    {
		      pairs.emplace_back (*it, l);
		    }
		}
	    }

	  if (!sort2)
	    {
	      /* found by side 2's order: back to the order the pairwise loop sums in */
	      std::sort (pairs.begin (), pairs.end ());
	    }
	}
    }
  catch (const std::bad_alloc &)
    {
      er_stack_pop ();
      return false;
    }

  er_stack_pop ();

  if (failed)
    {
      /* both operands are built with one codeset and one collation, so the comparator does not
       * fail; if it ever does, the order above is not to be trusted -- count no MCV match, as for
       * incompatible collations, rather than a partial one */
      return true;
    }

  for (const std::pair<int, int> &pair : pairs)
    {
      matchprodfreq += r1.mcv_freq (pair.first) * r2.mcv_freq (pair.second);
      matched1[static_cast<std::size_t> (pair.first)] = true;
      matched2[static_cast<std::size_t> (pair.second)] = true;
    }
  for (int i = 0; i < n1; i++)
    {
      if (matched1[static_cast<std::size_t> (i)])
	{
	  matchfreq1 += r1.mcv_freq (i);
	  nmatches1++;
	}
    }
  for (int j = 0; j < n2; j++)
    {
      if (matched2[static_cast<std::size_t> (j)])
	{
	  matchfreq2 += r2.mcv_freq (j);
	  nmatches2++;
	}
    }
  return true;
}

/*
 * histogram_get_join_selectivity () - equijoin (attr = attr) selectivity from both sides'
 *   histograms: instead of assuming uniform, fully-overlapping value sets (1/max NDV), the
 *   estimate is built from the two columns' actual value distributions.
 *
 *   Matched MCV pairs contribute their exact frequency product. Unmatched MCVs and the
 *   non-MCV remainder are assumed to match random members of the other side's non-MCV
 *   population, spread over its distinct values. The estimate is computed from each
 *   relation's point of view and the smaller one is used. With no MCVs on either side the
 *   formula degenerates to the NDV-based estimate:
 *   (1 - nullfrac1) * (1 - nullfrac2) / max(nd1, nd2).
 */
void
histogram_get_join_selectivity (PT_NODE *lhs, PT_NODE *rhs, double *selectivity, bool *success)
{
  assert (selectivity != NULL);

  *success = false;

  hist::HistogramReader reader1, reader2;
  if (!histogram_init_reader_from_lhs (lhs, reader1) || !histogram_init_reader_from_lhs (rhs, reader2))
    {
      return;
    }

  const hist::histogram_key_kind kind = histogram_key_kind_for_type (reader1.value_type ());
  if (kind == hist::histogram_key_kind::invalid
      || kind != histogram_key_kind_for_type (reader2.value_type ()))
    {
      /* the two blobs encode their 8B value slots differently (e.g. an INTEGER column joined
       * to a DOUBLE column); comparing MCVs across kinds would decode one side with the wrong
       * template. Use default estimates. */
      return;
    }

  const double total_rows1 = static_cast<double> (reader1.total_rows ());
  const double total_rows2 = static_cast<double> (reader2.total_rows ());
  if (total_rows1 <= 0.0 || total_rows2 <= 0.0)
    {
      return;
    }

  double matchprodfreq = 0.0;
  double matchfreq1 = 0.0;
  double matchfreq2 = 0.0;
  int nmatches1 = 0;
  int nmatches2 = 0;

  switch (kind)
    {
    case hist::histogram_key_kind::i64:
      mcv_join_parts<std::int64_t> (reader1, reader2, matchprodfreq, matchfreq1, matchfreq2, nmatches1);
      nmatches2 = nmatches1;
      break;
    case hist::histogram_key_kind::dbl:
      mcv_join_parts<double> (reader1, reader2, matchprodfreq, matchfreq1, matchfreq2, nmatches1);
      nmatches2 = nmatches1;
      break;
    case hist::histogram_key_kind::str:
      if (reader1.value_type () == DB_TYPE_BIT || reader1.value_type () == DB_TYPE_VARBIT)
	{
	  /* bit strings have no collation; the byte two-pointer merge is already exact */
	  mcv_join_parts<std::string_view> (reader1, reader2, matchprodfreq, matchfreq1, matchfreq2, nmatches1);
	  nmatches2 = nmatches1;
	}
      else
	{
	  if (!mcv_join_parts_str (reader1, reader2, lhs, rhs, matchprodfreq, matchfreq1, matchfreq2,
				   nmatches1, nmatches2))
	    {
	      return;		/* *success stays false: the caller uses its default estimate */
	    }
	}
      break;
    case hist::histogram_key_kind::u64:
      mcv_join_parts<std::uint64_t> (reader1, reader2, matchprodfreq, matchfreq1, matchfreq2, nmatches1);
      nmatches2 = nmatches1;
      break;
    case hist::histogram_key_kind::invalid:
    default:
      assert (false);
      return;
    }

  const double nullfrac1 = reader1.null_frequency ();
  const double nullfrac2 = reader2.null_frequency ();
  const int nmcv1 = static_cast<int> (reader1.mcv_count ());
  const int nmcv2 = static_cast<int> (reader2.mcv_count ());
  /* per-side distinct count from the same blob the MCV masses came from, so the
   * (nd - nmcv) and (nd - nmatches) denominators below can never go negative. The non-MCV part is the one a
   * join divides by (nonmcv_distinct_for_join ()): bucket NDVs scaled up to the column's NDV are left out */
  const double nd1 = static_cast<double> (reader1.nonmcv_distinct_for_join ()) + nmcv1;
  const double nd2 = static_cast<double> (reader2.nonmcv_distinct_for_join ()) + nmcv2;

  matchprodfreq = clamp01 (matchprodfreq);
  matchfreq1 = clamp01 (matchfreq1);
  matchfreq2 = clamp01 (matchfreq2);

  /* all frequencies are fractions of ALL rows on their own side */
  const double unmatchfreq1 = clamp01 (reader1.mcv_total_frequency () - matchfreq1);
  const double unmatchfreq2 = clamp01 (reader2.mcv_total_frequency () - matchfreq2);
  const double otherfreq1 = clamp01 (1.0 - nullfrac1 - matchfreq1 - unmatchfreq1);
  const double otherfreq2 = clamp01 (1.0 - nullfrac2 - matchfreq2 - unmatchfreq2);

  /* seen from relation 1: matched MCVs contribute matchprodfreq; side 1's unmatched MCVs
   * match random members of side 2's non-MCV population; side 1's non-MCV values match
   * random members of side 2's unmatched-MCV plus non-MCV population */
  double totalsel1 = matchprodfreq;
  if (nd2 > nmcv2)
    {
      totalsel1 += unmatchfreq1 * otherfreq2 / (nd2 - nmcv2);
    }
  if (nd2 > nmatches2)
    {
      /* the many-to-many collation-aware match can count matched MCVs differently per side;
       * each viewpoint's denominator must exclude ITS OWN side's matched distinct values */
      totalsel1 += otherfreq1 * (otherfreq2 + unmatchfreq2) / (nd2 - nmatches2);
    }

  double totalsel2 = matchprodfreq;
  if (nd1 > nmcv1)
    {
      totalsel2 += unmatchfreq2 * otherfreq1 / (nd1 - nmcv1);
    }
  if (nd1 > nmatches1)
    {
      totalsel2 += otherfreq2 * (otherfreq1 + unmatchfreq1) / (nd1 - nmatches1);
    }

  /* the smaller estimate is the view from the larger-NDV side */
  double sel = (totalsel1 < totalsel2) ? totalsel1 : totalsel2;

  /* the caller (qo_expr_selectivity) multiplies the returned selectivity by
   * (1 - null_frequency) of BOTH name arguments; the null masses are already excluded
   * above, so divide both back out (see histogram_get_equal_selectivity) */
  const double nonnull_frac1 = 1.0 - nullfrac1;
  const double nonnull_frac2 = 1.0 - nullfrac2;
  if (nonnull_frac1 > 1e-9)
    {
      sel /= nonnull_frac1;
    }
  if (nonnull_frac2 > 1e-9)
    {
      sel /= nonnull_frac2;
    }

  sel = clamp01 (sel);
  if (sel <= 0.0)
    {
      /* avoid a zero-cardinality estimate: at least one pair out of the cross product */
      sel = 1.0 / (total_rows1 * total_rows2);
    }

  *selectivity = sel;
  *success = true;
  return;
}

static double
pattern_heuristic_selectivity (const std::string &pattern, char escape_char)
{
  const double FIXED_CHAR_SEL = 0.20;   /* normal character */
  const double ANY_CHAR_SEL = 0.90;     /* _ */
  const double FULL_WILDCARD_SEL = 5.0; /* % */

  if (pattern.empty())
    {
      return 1.0;
    }

  /* Find the position of the first wildcard (% or _).
   * The fixed prefix before it is assumed to be already handled
   * by a range predicate, so it is excluded from heuristic calculation.
   */
  size_t pos = 0;
  while (pos < pattern.size()
	 && pattern[pos] != '%'
	 && pattern[pos] != '_')
    {
      /* Treat escaped literal characters as part of the fixed prefix. */
      if (pattern[pos] == escape_char && pos + 1 < pattern.size())
	{
	  pos += 2;
	}
      else
	{
	  pos++;
	}
    }

  /* If there is no wildcard, there is no remaining pattern part
   * to estimate heuristically.
   */
  if (pos >= pattern.size())
    {
      return 1.0;
    }

  double sel = 1.0;

  for (; pos < pattern.size(); pos++)
    {
      if (pattern[pos] == escape_char && pos + 1 < pattern.size())
	{
	  /* Escaped character is treated as a normal literal character. */
	  sel *= FIXED_CHAR_SEL;
	  pos++; /* consume next character */
	}
      else if (pattern[pos] == '%')
	{
	  sel *= FULL_WILDCARD_SEL;
	}
      else if (pattern[pos] == '_')
	{
	  sel *= ANY_CHAR_SEL;
	}
      else
	{
	  sel *= FIXED_CHAR_SEL;
	}

      if (sel > 1.0)
	{
	  sel = 1.0;
	}
    }

  return sel;
}

/*
 * histogram_repad_char_value () - undo the sampler's CHAR normalization for pattern matchers
 *   value(in)            : stored MCV/bucket value (view into the histogram blob)
 *   column_type(in)      : DB_TYPE of the histogram's column
 *   repad(in) : column type, declared CHAR length in characters (<= 0 disables re-padding) and charset
 *   column_codeset(in)   : column charset (decides bytes per character)
 *   buf(in/out)          : storage for the padded copy; reused across calls by the caller
 *   return               : value itself when nothing is padded, else a view into buf
 *
 * Stored CHAR values are stripped of trailing spaces (hist::string_key_size_for_column) but the
 * executor runs LIKE/REGEXP on the heap value, which is padded to the column precision:
 * 'abcd    ' LIKE 'abcd %' is TRUE at runtime and FALSE against the stripped 'abcd'. Re-pad to
 * the declared width so the estimate matches what execution sees. Width is in characters, so
 * count them under the column codeset (the pad character ' ' is one byte in every supported
 * codeset). A column node without data_type gives no precision -> no re-padding: the estimate
 * then degrades to the stripped comparison instead of guessing a width.
 */
/* What CHAR re-padding needs to know about the histogram's column: its type and declared width
 * from the blob header (what the sampler saw), and the charset of the collation the predicate
 * was resolved under (what the executor compares in). Built once per predicate by
 * histogram_repad_ctx () and threaded through the match helpers unchanged. */
struct hist_repad_ctx
{
  DB_TYPE type;
  int precision;
  INTL_CODESET codeset;
};

static hist_repad_ctx
histogram_repad_ctx (const hist::HistogramReader &reader, int collation_id)
{
  const LANG_COLLATION *collation = lang_get_collation (collation_id);

  /* a collation id the runtime does not know falls back to the system charset, as the string
   * layer itself does; the type/width come from the blob, never from the query text */
  return hist_repad_ctx { reader.value_type (), reader.value_precision (),
			  (collation != NULL) ? collation->codeset : LANG_SYS_CODESET };
}

static std::string_view
histogram_repad_char_value (std::string_view value, const hist_repad_ctx &repad, std::string &buf)
{
  int char_count = 0;
  const int column_precision = repad.precision;

  if (repad.type != DB_TYPE_CHAR || column_precision <= 0 || column_precision > DB_MAX_CHAR_PRECISION)
    {
      return value;
    }

  switch (repad.codeset)
    {
    case INTL_CODESET_ISO88591:
    case INTL_CODESET_RAW_BYTES:
    case INTL_CODESET_KSC5601_EUC:
    case INTL_CODESET_UTF8:
      /* the codesets intl_char_count () handles; anything else would assert there */
      break;
    default:
      return value;
    }

  intl_char_count (reinterpret_cast<const unsigned char *> (value.data ()), static_cast<int> (value.size ()),
		   repad.codeset, &char_count);
  if (char_count >= column_precision)
    {
      return value;
    }

  buf.assign (value.data (), value.size ());
  buf.append (static_cast<std::size_t> (column_precision - char_count), ' ');
  return std::string_view (buf);
}

static bool
like_match_value (const DB_VALUE *pattern_db_value, int src_collation_id, std::string_view value,
		  const hist_repad_ctx &repad, std::string &pad_buf)
{
  DB_VALUE src, pattern;
  int res = V_FALSE;
  int err;
  int common_coll_id = -1;

  /* the executor matches the padded heap value, not the stripped stored one */
  value = histogram_repad_char_value (value, repad, pad_buf);

  /* Match through the runtime evaluator (db_string_like) so the estimate cannot diverge from
   * execution: it matches '_' per character (not per byte) and folds case under the common
   * collation of the column and the pattern, neither of which a byte-wise matcher can do.
   * The string comparison layer requires pre-aligned collations, so both transient operands
   * are built under the resolved common collation of the column and the pattern -- the same
   * alignment the executor guarantees. value is a string_view into the histogram blob or, once
   * re-padded, into pad_buf: NOT NUL-terminated and not owned. db_make_varchar () borrows the
   * pointer instead of copying, so src stays valid only as long as pad_buf holds those bytes --
   * db_string_like () consumes it synchronously below, before the caller's next iteration can
   * re-pad into the same buffer. */
  LANG_RT_COMMON_COLL (src_collation_id, db_get_string_collation (pattern_db_value), common_coll_id);
  if (common_coll_id == -1)
    {
      return false;
    }

  db_make_varchar (&src, DB_MAX_VARCHAR_PRECISION, value.data (), static_cast<int> (value.size ()),
		   db_get_string_codeset (pattern_db_value), common_coll_id);
  db_make_varchar (&pattern, DB_MAX_VARCHAR_PRECISION, db_get_string (pattern_db_value),
		   db_get_string_size (pattern_db_value), db_get_string_codeset (pattern_db_value),
		   common_coll_id);

  /* db_string_like () er_set()s on type/codeset failures; a planning probe must not leave that
   * in the global error state -- shield it and treat the value as unmatched */
  er_stack_push ();
  err = db_string_like (&src, &pattern, NULL, &res);
  er_stack_pop ();

  return (err == NO_ERROR && res == V_TRUE);
}

/* runtime-equivalent equality between two raw string values (histogram-blob slots or an
 * extracted probe key). db_string_compare () REQUIRES its operands' collations to be already
 * aligned (it asserts equality after the coercibility check), so both transient DB_VALUEs are
 * built under the caller-resolved COMMON collation -- the same alignment the executor
 * guarantees before comparing. Collation-equal values (e.g. case variants under a _ci
 * collation) then compare equal even though their bytes differ.
 *
 * db_string_compare () er_set()s on codeset failures: the caller shields the planning probe
 * with er_stack_push () / er_stack_pop () -- once around a whole sweep, since a push and a pop
 * per comparison cost more than the comparison itself. */
static bool
string_values_equal_under_collation_unshielded (std::string_view v1, std::string_view v2, int codeset,
    int collation)
{
  bool failed = false;

  return (string_values_compare_under_collation_unshielded (v1, v2, codeset, collation, &failed) == 0 && !failed);
}

/* the order behind string_values_equal_under_collation_unshielded (): -1, 0 or 1 as db_string_compare ()
 * orders v1 and v2 under the common collation. Equality and order come from this one function, so a
 * sorted search over it finds exactly the values the equality matched. On a comparator error *failed is
 * set and 0 is no answer -- the caller discards whatever it ordered with it. Unshielded: see above. */
static int
string_values_compare_under_collation_unshielded (std::string_view v1, std::string_view v2, int codeset,
    int collation, bool *failed)
{
  DB_VALUE dbval1, dbval2, cmp_result;
  int err;

  db_make_varchar (&dbval1, DB_MAX_VARCHAR_PRECISION, v1.data (), static_cast<int> (v1.size ()),
		   codeset, collation);
  db_make_varchar (&dbval2, DB_MAX_VARCHAR_PRECISION, v2.data (), static_cast<int> (v2.size ()),
		   codeset, collation);
  db_make_null (&cmp_result);

  err = db_string_compare (&dbval1, &dbval2, &cmp_result);
  if (err != NO_ERROR || DB_VALUE_TYPE (&cmp_result) != DB_TYPE_INTEGER)
    {
      *failed = true;
      return 0;
    }

  return db_get_int (&cmp_result);
}

/* column collation/codeset for a histogram-carrying operand; falls back to the given values
 * when the resolved name carries no data_type node */
static void
histogram_lhs_string_domain (PT_NODE *lhs, int fallback_codeset, int fallback_collation,
			     int *codeset, int *collation)
{
  PT_NODE *name = pt_get_end_path_node (lhs);

  if (name != NULL && name->data_type != NULL)
    {
      *codeset = name->data_type->info.data_type.units;
      *collation = name->data_type->info.data_type.collation_id;
    }
  else
    {
      *codeset = fallback_codeset;
      *collation = fallback_collation;
    }
}

/*
 * histogram_get_column_ndv () - distinct value count of the column a node resolves to
 *   attr(in)     : PT_NAME (or a path chain ending in one)
 *   ndv(out)     : MCV entries + non-MCV distinct values
 *   success(out) : false when the node is not a column or carries no histogram
 */
void
histogram_get_column_ndv (PT_NODE *attr, double *ndv, bool *success)
{
  assert (ndv != NULL);

  *success = false;

  hist::HistogramReader reader;
  if (!histogram_init_reader_from_lhs (attr, reader))
    {
      return;
    }

  /* ndistinct == nmcv + Σ bucket approx_ndv */
  const double distinct = static_cast<double> (reader.mcv_count ()) + static_cast<double> (reader.nonmcv_distinct ());
  if (distinct <= 0.0)
    {
      return;
    }

  *ndv = distinct;
  *success = true;
}

/*
 * histogram_get_group_size_selectivity () - fraction of the groups of GROUP BY attr with at least min_rows rows
 *   attr(in)        : the GROUP BY column (PT_NAME or a path chain ending in one)
 *   min_rows(in)    : the least group size counted
 *   scale(in)       : how much smaller (< 1) or larger the groups are than the column's value counts, for the rows
 *                     the filters and joins keep
 *   selectivity(out): the fraction of the distinct values whose group has min_rows rows or more
 *   success(out)    : false when the node is not a column or carries no histogram
 *
 * Note: A group of GROUP BY attr is the rows of one value. An MCV knows its count. A bucket knows only the
 *   average count of its values, and its counts are taken as geometric with that average, the same model the
 *   caller uses without a histogram.
 */
void
histogram_get_group_size_selectivity (PT_NODE *attr, double min_rows, double scale, double *selectivity,
				      bool *success)
{
  assert (selectivity != NULL);

  *success = false;

  hist::HistogramReader reader;
  if (!histogram_init_reader_from_lhs (attr, reader))
    {
      return;
    }

  const double total_rows = static_cast<double> (reader.total_rows ());
  const double distinct = static_cast<double> (reader.mcv_count ()) + static_cast<double> (reader.nonmcv_distinct ());
  if (total_rows <= 0.0 || distinct <= 0.0 || scale <= 0.0)
    {
      return;
    }

  double groups = 0.0;
  for (std::uint32_t i = 0; i < reader.mcv_count (); i++)
    {
      /* the count is the frequency times the rows, an integer up to the rounding of the frequency */
      if (reader.mcv_freq (i) * total_rows * scale + 0.5 >= min_rows)
	{
	  groups += 1.0;
	}
    }

  for (std::uint32_t i = 0; i < reader.bucket_count (); i++)
    {
      const double ndv = static_cast<double> (reader.bucket_approx_ndv (i));
      if (ndv <= 0.0)
	{
	  continue;
	}
      const double mean = static_cast<double> (reader.bucket_rows (i)) * scale / ndv;
      const double r = 1.0 - 1.0 / std::max (mean, 1.0);
      groups += ndv * ((min_rows <= 1.0) ? 1.0 : std::pow (r, std::ceil (min_rows) - 1.0));
    }

  *selectivity = std::min (std::max (groups / distinct, 0.0), 1.0);
  *success = true;
}

void
histogram_get_like_selectivity (PT_NODE *lhs, DB_VALUE *rhs_db_value, double *selectivity, bool *success)
{
  assert (selectivity != NULL);

  if (rhs_db_value == NULL)
    {
      *success = false;
      return;
    }

  hist::HistogramReader histogram_reader;
  if (!histogram_init_reader_from_lhs (lhs, histogram_reader))
    {
      *success = false;
      return;
    }

  const double total_rows = histogram_reader.total_rows ();
  if (total_rows <= 0.0)
    {
      /* stale/empty statistics: fall back to the caller's guess instead of returning a
       * zero-row estimate (matches histogram_get_equal_selectivity's convention) */
      *success = false;
      return;
    }

  if (DB_VALUE_TYPE (rhs_db_value) != DB_TYPE_STRING
      && DB_VALUE_TYPE (rhs_db_value) != DB_TYPE_CHAR)
    {
      *success = false;
      return;
    }

  if (histogram_key_kind_for_type (histogram_reader.value_type ()) != hist::histogram_key_kind::str)
    {
      /* defense against a blob whose value kind disagrees with the column: no known path
       * produces one today (ALTER drops the histogram outright), but decoding a non-string
       * blob as strings would yield out-of-range reads, so keep the guard as a safety net */
      *success = false;
      return;
    }

  if (histogram_reader.value_type () == DB_TYPE_BIT || histogram_reader.value_type () == DB_TYPE_VARBIT)
    {
      /* bit strings share the str storage kind but have no collation; the runtime string
       * matcher rejects the CHAR-vs-BIT category mix, so every probe would silently miss */
      *success = false;
      return;
    }

  /* extract by the stored size, not strlen: a constant-folded pattern can carry an embedded
   * NUL (e.g. 'ab' || CHR(0) || 'cd') and truncating it would match a different pattern than
   * execution does (same convention as histogram_get_rlike_selectivity) */
  const char *pattern_p = db_get_string (rhs_db_value);
  const int pattern_size = db_get_string_size (rhs_db_value);
  if (pattern_p == NULL || pattern_size <= 0)
    {
      *success = false;
      return;
    }
  const std::string pattern (pattern_p, pattern_size);

  /* the runtime source operand carries the COLUMN's collation; mirror it (fall back to the
   * pattern's collation when the column node carries no data_type) */
  PT_NODE *lhs_name = pt_get_end_path_node (lhs);
  int src_coll_id = (lhs_name != NULL && lhs_name->data_type != NULL)
		    ? lhs_name->data_type->info.data_type.collation_id : db_get_string_collation (rhs_db_value);

  /* CHAR re-padding context: width from the blob, charset from the collation resolved just
   * above. A blob collected before CBRD-27251 carries width 0, which disables re-padding until
   * the statistics are collected again. */
  const hist_repad_ctx repad = histogram_repad_ctx (histogram_reader, src_coll_id);
  std::string pad_buf;

  /* MCVs: exact LIKE test against each MCV value, weighted by its population frequency. */
  double matched_mcv_freq = 0.0;
  const double mcvsum = histogram_reader.mcv_total_frequency ();
  const double nullfrac = histogram_reader.null_frequency ();

  for (int i = 0; i < static_cast<int> (histogram_reader.mcv_count ()); i++)
    {
      const std::string_view mcv_val = histogram_reader.mcv_hi<std::string_view> (i);
      if (like_match_value (rhs_db_value, src_coll_id, mcv_val, repad, pad_buf))
	{
	  matched_mcv_freq += histogram_reader.mcv_freq (i);
	}
    }

  /* Non-MCV buckets: fraction of bucket boundary values (bucket_hi) matching the pattern.
   * Applies the operator to each
   * histogram entry and counts matches. */
  double matched_non_mcv_buckets = 0.0;
  double non_mcv_buckets = 0.0;

  for (int i = 0; i < static_cast<int> (histogram_reader.bucket_count ()); i++)
    {
      non_mcv_buckets += 1.0;
      if (like_match_value (rhs_db_value, src_coll_id, histogram_reader.bucket_hi<std::string_view> (i), repad,
			    pad_buf))
	{
	  matched_non_mcv_buckets += 1.0;
	}
    }

  /* char-count heuristic; used only as a fallback for small histograms */
  const double pattern_sel = pattern_heuristic_selectivity (pattern, '\0');
  assert_release (pattern_sel >= 0.0 && pattern_sel <= 1.0);

  /* the histogram value-match fraction is the primary
   * non-MCV estimate. Trust it fully once the histogram is large enough (>=100 entries);
   * blend with the heuristic for 10..99 entries (weight = size/100); below 10 use the
   * heuristic alone. */
  double total_non_mcv_sel;
  const int hist_size = static_cast<int> (non_mcv_buckets);
  if (hist_size >= 100)
    {
      total_non_mcv_sel = matched_non_mcv_buckets / non_mcv_buckets;
    }
  else if (hist_size >= 10)
    {
      const double matched_buckets_sel = matched_non_mcv_buckets / non_mcv_buckets;
      const double w = static_cast<double> (hist_size) / 100.0;
      total_non_mcv_sel = matched_buckets_sel * w + pattern_sel * (1.0 - w);
    }
  else
    {
      total_non_mcv_sel = pattern_sel;
    }

  /* don't believe extremely small or large estimates for the histogram part. */
  if (total_non_mcv_sel < 0.0001)
    {
      total_non_mcv_sel = 0.0001;
    }
  else if (total_non_mcv_sel > 0.9999)
    {
      total_non_mcv_sel = 0.9999;
    }

  /* total = Σ matching-MCV freq + (non-null non-MCV mass) * non-MCV match fraction. */
  double nonmcv_mass = 1.0 - nullfrac - mcvsum;
  if (nonmcv_mass < 0.0)
    {
      nonmcv_mass = 0.0;
    }

  *selectivity = matched_mcv_freq + nonmcv_mass * total_non_mcv_sel;

  /* return a non-null-conditional selectivity; the caller multiplies by (1 - nullfrac).
   * (see histogram_get_equal_selectivity for the rationale) */
  const double nonnull_frac = 1.0 - nullfrac;
  if (nonnull_frac > 1e-9)
    {
      *selectivity /= nonnull_frac;
    }

  *selectivity = std::max (1.0 / total_rows, *selectivity);

  *success = true;
  return;
}

static bool
rlike_match_string (const cubregex::compiled_regex &reg, std::string_view value, const hist_repad_ctx &repad,
		    std::string &pad_buf)
{
  int res = V_FALSE;
  int err;

  /* the executor matches the padded heap value, not the stripped stored one (same as LIKE) */
  value = histogram_repad_char_value (value, repad, pad_buf);

  /* cubregex::search () er_set()s on an execution failure (bad codeset, regex_error); like the
   * compile above, a planning probe must not leave that in the global error state -- shield it
   * and treat the value as unmatched. value is a string_view into the histogram blob or, once
   * re-padded, into pad_buf: NOT NUL-terminated, so copy by length (std::string below). */
  er_stack_push ();
  err = cubregex::search (res, reg, std::string (value));
  er_stack_pop ();

  return (err == NO_ERROR && res == V_TRUE);
}

void
histogram_get_rlike_selectivity (PT_NODE *lhs, DB_VALUE *rhs_db_value, bool case_sensitive,
				 double fallback_sel, double *selectivity, bool *success)
{
  assert (selectivity != NULL);

  *success = false;

  if (rhs_db_value == NULL || DB_IS_NULL (rhs_db_value))
    {
      return;
    }

  hist::HistogramReader histogram_reader;
  if (!histogram_init_reader_from_lhs (lhs, histogram_reader))
    {
      return;
    }

  const double total_rows = histogram_reader.total_rows ();
  if (total_rows <= 0.0)
    {
      /* stale/empty statistics: fall back to the caller's guess instead of returning a
       * zero-row estimate (matches histogram_get_equal_selectivity's convention) */
      *success = false;
      return;
    }

  if (DB_VALUE_TYPE (rhs_db_value) != DB_TYPE_STRING
      && DB_VALUE_TYPE (rhs_db_value) != DB_TYPE_CHAR)
    {
      return;
    }

  if (histogram_key_kind_for_type (histogram_reader.value_type ()) != hist::histogram_key_kind::str)
    {
      /* defense against a blob whose value kind disagrees with the column: no known path
       * produces one today (ALTER drops the histogram outright); kept as a safety net
       * against out-of-range string reads */
      return;
    }

  if (histogram_reader.value_type () == DB_TYPE_BIT || histogram_reader.value_type () == DB_TYPE_VARBIT)
    {
      /* bit strings have no collation and no regex semantics at the storage level */
      return;
    }

  const char *pattern_p = db_get_string (rhs_db_value);
  const int pattern_size = db_get_string_size (rhs_db_value);
  if (pattern_p == NULL || pattern_size <= 0)
    {
      return;
    }
  const std::string pattern (pattern_p, pattern_size);

  /* Runtime matching (db_string_rlike) compiles under the COMMON collation of the column and
   * the pattern (LANG_RT_COMMON_COLL); mirror it so locale-driven case folding in the estimate
   * cannot diverge from execution. Fall back to the pattern's collation when the column node
   * carries no data_type. */
  PT_NODE *lhs_name = pt_get_end_path_node (lhs);
  int lhs_coll_id = (lhs_name != NULL && lhs_name->data_type != NULL)
		    ? lhs_name->data_type->info.data_type.collation_id : db_get_string_collation (rhs_db_value);
  int common_coll_id = -1;
  LANG_RT_COMMON_COLL (lhs_coll_id, db_get_string_collation (rhs_db_value), common_coll_id);
  if (common_coll_id == -1)
    {
      return;
    }

  LANG_COLLATION *collation = lang_get_collation (common_coll_id);
  if (collation == NULL)
    {
      return;
    }

  /* CHAR re-padding context: width from the blob, charset from the collation the regex is
   * compiled under (common_coll_id, resolved above). */
  const hist_repad_ctx repad = histogram_repad_ctx (histogram_reader, common_coll_id);
  std::string pad_buf;

  /* An invalid pattern must keep raising its error at execution time, not at planning time:
   * shield the global error state and fall back to the caller's guess on compile failure. */
  cubregex::compiled_regex *compiled = NULL;
  er_stack_push ();
  const int comp_err = cubregex::compile (compiled, pattern, case_sensitive ? "c" : "i", collation);
  er_stack_pop ();
  if (comp_err != NO_ERROR || compiled == NULL)
    {
      delete compiled;
      return;
    }

  /* MCVs: exact regex test against each MCV value, weighted by its population frequency. */
  double matched_mcv_freq = 0.0;
  const double mcvsum = histogram_reader.mcv_total_frequency ();
  const double nullfrac = histogram_reader.null_frequency ();

  for (int i = 0; i < static_cast<int> (histogram_reader.mcv_count ()); i++)
    {
      if (rlike_match_string (*compiled, histogram_reader.mcv_hi<std::string_view> (i), repad, pad_buf))
	{
	  matched_mcv_freq += histogram_reader.mcv_freq (i);
	}
    }

  /* Non-MCV buckets: fraction of bucket boundary values matching the regex, treating the
   * boundaries as a sample of the column population. */
  double matched_non_mcv_buckets = 0.0;
  double non_mcv_buckets = 0.0;

  for (int i = 0; i < static_cast<int> (histogram_reader.bucket_count ()); i++)
    {
      non_mcv_buckets += 1.0;
      if (rlike_match_string (*compiled, histogram_reader.bucket_hi<std::string_view> (i), repad, pad_buf))
	{
	  matched_non_mcv_buckets += 1.0;
	}
    }

  delete compiled;

  /* Unlike LIKE there is no per-character heuristic for a regex, so the caller's fallback
   * guess takes that role: trust the boundary-match fraction fully once the histogram is
   * large enough (>=100 entries); blend for 10..99 entries; below 10 keep the fallback. */
  double total_non_mcv_sel;
  const int hist_size = static_cast<int> (non_mcv_buckets);
  if (hist_size >= 100)
    {
      total_non_mcv_sel = matched_non_mcv_buckets / non_mcv_buckets;
    }
  else if (hist_size >= 10)
    {
      const double matched_buckets_sel = matched_non_mcv_buckets / non_mcv_buckets;
      const double w = static_cast<double> (hist_size) / 100.0;
      total_non_mcv_sel = matched_buckets_sel * w + fallback_sel * (1.0 - w);
    }
  else
    {
      total_non_mcv_sel = fallback_sel;
    }

  /* don't believe extremely small or large estimates for the histogram part. */
  if (total_non_mcv_sel < 0.0001)
    {
      total_non_mcv_sel = 0.0001;
    }
  else if (total_non_mcv_sel > 0.9999)
    {
      total_non_mcv_sel = 0.9999;
    }

  /* total = Σ matching-MCV freq + (non-null non-MCV mass) * non-MCV match fraction. */
  double nonmcv_mass = 1.0 - nullfrac - mcvsum;
  if (nonmcv_mass < 0.0)
    {
      nonmcv_mass = 0.0;
    }

  *selectivity = matched_mcv_freq + nonmcv_mass * total_non_mcv_sel;

  /* return a non-null-conditional selectivity; the caller multiplies by (1 - nullfrac).
   * (see histogram_get_equal_selectivity for the rationale) */
  const double nonnull_frac = 1.0 - nullfrac;
  if (nonnull_frac > 1e-9)
    {
      *selectivity /= nonnull_frac;
    }

  *selectivity = std::max (1.0 / total_rows, *selectivity);

  *success = true;
  return;
}

int
db_get_histogram (MOP classop, const char *attr_name, DB_OBJECT **histogram_obj)
{
  int error = NO_ERROR;
  int au_save;
  DB_OBJECT *histogram_class;
  DB_VALUE value[2];
  DB_VALUE *value_ptrs[2] = { &value[0], &value[1] };
  const char *search_attrs[2] = { "class_of", "key_attr" };

  histogram_class = sm_find_class (CT_HISTOGRAM_NAME);
  if (histogram_class == NULL)
    {
      error = ER_BO_MISSING_OR_INVALID_CATALOG;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
      return error;
    }

  db_make_object (&value[0], classop);
  db_make_string (&value[1], attr_name);

  /* _db_histogram is an internal catalog read during optimizer stat collection; bypass user
   * authorization (otherwise a non-DBA query raises ER_AU_SELECT_FAILURE on it). (CBRD-26667) */
  AU_SAVE_AND_DISABLE (au_save);
  *histogram_obj = db_find_multi_unique (histogram_class, 2, (char **) search_attrs, value_ptrs, DB_FETCH_READ);
  AU_RESTORE (au_save);

  db_value_clear (value_ptrs[0]);
  db_value_clear (value_ptrs[1]);

  if (*histogram_obj == NULL && er_errid () != NO_ERROR)
    {
      return er_errid ();
    }

  return NO_ERROR;
}

/*
 * db_get_histogram_for_optimizer () - locate a column's _db_histogram entry for the optimizer, without a lock
 *   return: NO_ERROR, or an error code
 *   classop(in): class
 *   attr_name(in): column name
 *   histogram_obj(out): the entry, NULL when the column has none
 *
 * Note: db_get_histogram () S-locks the row it finds, so while an UPDATE STATISTICS holds the class's _db_histogram
 *   rows X-locked until it commits, every query compile on that class would wait behind it. This reads the row
 *   without a lock, under a catalog read snapshot (obj_find_multi_attr_catalog ()). Writers take the row X right at
 *   the lookup (db_find_multi_unique_for_update ()), and the existence check reads unlocked
 *   (db_find_multi_unique_catalog ()); db_get_histogram () is left to ;info histogram and the DDL paths.
 */
int
db_get_histogram_for_optimizer (MOP classop, const char *attr_name, DB_OBJECT **histogram_obj)
{
  int error = NO_ERROR;
  int au_save;
  DB_OBJECT *histogram_class;
  DB_VALUE value[2];
  const DB_VALUE *value_ptrs[2] = { &value[0], &value[1] };
  const char *search_attrs[2] = { "class_of", "key_attr" };

  histogram_class = sm_find_class (CT_HISTOGRAM_NAME);
  if (histogram_class == NULL)
    {
      error = ER_BO_MISSING_OR_INVALID_CATALOG;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
      return error;
    }

  db_make_object (&value[0], classop);
  db_make_string (&value[1], attr_name);

  /* internal catalog read; bypass user authorization as db_get_histogram () does (CBRD-26667) */
  AU_SAVE_AND_DISABLE (au_save);
  *histogram_obj = obj_find_multi_attr_catalog (histogram_class, 2, search_attrs, value_ptrs);
  AU_RESTORE (au_save);

  db_value_clear (&value[0]);
  db_value_clear (&value[1]);

  if (*histogram_obj == NULL)
    {
      /* a missing entry is reported as a benign ER_OBJ_OBJECT_NOT_FOUND warning; only real errors propagate */
      if (er_errid () == ER_OBJ_OBJECT_NOT_FOUND)
	{
	  er_clear ();
	}
      else if (er_errid () != NO_ERROR)
	{
	  return er_errid ();
	}
    }

  return NO_ERROR;
}

/*
 * stats_count_histograms_of_class () - count the columns of a class that have a _db_histogram entry, with one lookup
 *   return: error code
 *   classop(in):
 *   class_(in): the class structure of classop
 *   attr_count(in): the number of columns to look up, from the head of class_->attributes
 *   n_found(out): the number of columns that have an entry
 *
 * Note: a class whose statistics were never updated has no entry, and looking each column up with a request of
 *   its own (db_get_histogram_for_optimizer ()) sends the server 1,000 requests for 1,000 columns to learn that
 *   (CBRD-28113). When the count is not 0, the caller looks the columns up one by one as before.
 */
static int
stats_count_histograms_of_class (MOP classop, SM_CLASS *class_, int attr_count, int *n_found)
{
  int error = NO_ERROR;
  int au_save;
  DB_OBJECT *histogram_class;
  const char *search_attrs[2] = { "class_of", "key_attr" };
  std::vector<DB_VALUE> values;
  std::vector<const DB_VALUE *> value_ptrs;
  std::vector<const char *> names;

  *n_found = 0;

  histogram_class = sm_find_class (CT_HISTOGRAM_NAME);
  if (histogram_class == NULL)
    {
      error = ER_BO_MISSING_OR_INVALID_CATALOG;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
      return error;
    }

  /* the vectors throw when memory runs out; the callers of this file take an error code */
  try
    {
      for (SM_ATTRIBUTE *att = class_->attributes; att != NULL && (int) names.size () < attr_count;
	   att = (SM_ATTRIBUTE *) att->header.next)
	{
	  names.push_back (att->header.name);
	}
      if (names.empty ())
	{
	  return NO_ERROR;
	}

      values.resize (names.size () * 2);
      value_ptrs.resize (names.size () * 2);
    }
  catch (const std::bad_alloc &)
    {
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1,
	      (size_t) attr_count * (sizeof (const char *) + 2 * (sizeof (DB_VALUE) + sizeof (const DB_VALUE *))));
      return error;
    }
  for (size_t k = 0; k < names.size (); k++)
    {
      db_make_object (&values[2 * k], classop);
      db_make_string (&values[2 * k + 1], names[k]);
      value_ptrs[2 * k] = &values[2 * k];
      value_ptrs[2 * k + 1] = &values[2 * k + 1];
    }

  /* internal catalog read; bypass user authorization as db_get_histogram () does (CBRD-26667) */
  AU_SAVE_AND_DISABLE (au_save);
  error = obj_count_catalog_keys (histogram_class, 2, search_attrs, value_ptrs.data (), (int) names.size (),
				  n_found);
  AU_RESTORE (au_save);

  return error;
}

int
stats_get_histogram (MOP classop, HIST_STATS **histogram_out)
{
  int error = NO_ERROR;
  HIST_STATS *hist = NULL;
  DB_OBJECT *histogram_obj = NULL;
  SM_ATTRIBUTE *att;
  SM_CLASS *class_ = NULL;
  int attr_count = 0;
  int au_save;

  error = au_fetch_class (classop, &class_, AU_FETCH_READ, AU_SELECT);
  if (error != NO_ERROR)
    {
      return error;
    }

  attr_count = class_->att_count;
  hist = (HIST_STATS *) db_ws_alloc (sizeof (HIST_STATS));
  if (hist == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (hist, 0, sizeof (HIST_STATS));

  hist->n_attrs = attr_count;
  hist->class_stats_time_stamp = STATS_CLASS_TIME_STAMP (class_->stats);
  hist->from_catalog = true;
  if (attr_count == 0)
    {
      hist->histogram = NULL;
      hist->null_frequency = NULL;
      *histogram_out = hist;
      return NO_ERROR;
    }

  hist->histogram = (DB_VALUE **) db_ws_alloc (sizeof (DB_VALUE *) * attr_count);
  if (hist->histogram == NULL)
    {
      db_ws_free (hist);
      hist = NULL;
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (hist->histogram, 0, sizeof (DB_VALUE *) * attr_count);

  hist->null_frequency = (double *) db_ws_alloc (sizeof (double) * attr_count);
  if (hist->null_frequency == NULL)
    {
      db_ws_free (hist->histogram);
      db_ws_free (hist);
      hist = NULL;
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (hist->null_frequency, 0, sizeof (double) * attr_count);

  hist->attr_ids = (int *) db_ws_alloc (sizeof (int) * attr_count);
  if (hist->attr_ids == NULL)
    {
      db_ws_free (hist->null_frequency);
      db_ws_free (hist->histogram);
      db_ws_free (hist);
      hist = NULL;
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int k = 0; k < attr_count; k++)
    {
      hist->attr_ids[k] = -1;
    }


  int n_entries = 0;

  int i = 0;

  if (hist == NULL || hist->histogram == NULL || hist->null_frequency == NULL
      || class_->attributes == NULL)
    {
      goto error_end;
    }

  /* Statistics with a time stamp were written by UPDATE STATISTICS, which is what writes the histograms: look
   * each column up as before. Under the time stamp 0 (a class never analyzed, or one analyzed while it was empty)
   * the columns have no entry as a rule, so count them with one lookup first and skip the columns when there
   * is none. Counting the first kind as well would add a lookup per column to the ones that follow. */
  n_entries = -1;
  if (STATS_CLASS_TIME_STAMP (class_->stats) == 0)
    {
      error = stats_count_histograms_of_class (classop, class_, attr_count, &n_entries);
      if (error != NO_ERROR)
	{
	  goto error_end;
	}
    }
  /* Only a cache that found no entry may stay under the time stamp 0 (sm_get_class_with_statistics ()). A class
   * analyzed while it was empty keeps the histograms written before, and another session can drop or write them
   * without changing the time stamp 0: a cache holding them is read again whenever the statistics are */
  hist->from_catalog = (n_entries <= 0);

  for (att = class_->attributes; att != NULL && class_->attributes != NULL
       && i < attr_count; att = (SM_ATTRIBUTE *) att->header.next)
    {
      const char *attname = (char *) att->header.name;
      DB_VALUE *histogram_value = NULL;
      DB_VALUE null_frequency_value;
      /* no column of the class has an entry: nothing to look up */
      histogram_obj = NULL;
      error = (n_entries != 0) ? db_get_histogram_for_optimizer (classop, attname, &histogram_obj) : NO_ERROR;
      if (error != NO_ERROR)
	{
	  /* do not read att: an aborted transaction has freed the class structure (CBRD-28653) */
	  goto error_end;
	}

      if (hist == NULL || hist->histogram == NULL || hist->null_frequency == NULL)
	{
	  goto error_end;
	}

      hist->histogram[i] = NULL;
      hist->null_frequency[i] = -1.0; // -1.0 means not set
      hist->attr_ids[i] = att->id;

      if (histogram_obj == NULL)
	{
	  i++;
	  continue;
	}

      histogram_value = (DB_VALUE *) db_ws_alloc (sizeof (DB_VALUE));
      if (histogram_value == NULL)
	{
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto error_end;
	}
      /* the values of the row come out of _db_histogram, which only DBA may read, so they are read without the
       * user's authorization like the lookup that found the row (db_get_histogram_for_optimizer ()); the user's
       * right to the class itself was checked above (au_fetch_class (AU_SELECT)). A compile reads here with
       * authorization already off while it generates XASL, but a bind value check at execution does not, and for a
       * user other than DBA it failed here and went on without the histogram (CBRD-28192) */
      AU_SAVE_AND_DISABLE (au_save);
      error = db_get (histogram_obj, "histogram_values", histogram_value);
      if (error == NO_ERROR)
	{
	  error = db_get (histogram_obj, "null_frequency", &null_frequency_value);
	  if (error != NO_ERROR)
	    {
	      db_value_clear (histogram_value);
	    }
	}
      AU_RESTORE (au_save);
      if (error != NO_ERROR)
	{
	  db_ws_free (histogram_value);
	  goto error_end;
	}

      hist->histogram[i] = histogram_value; /* should clear histogram_value */
      if (db_value_is_null (&null_frequency_value))
	{
	  hist->null_frequency[i] = 0.0;
	}
      else
	{
	  hist->null_frequency[i] = db_get_double (&null_frequency_value);
	}
      i++;
    }
  *histogram_out = hist;
  return NO_ERROR;

error_end:
  /* Free all allocated memory */
  if (hist != NULL)
    {
      if (hist->histogram != NULL)
	{
	  for (int j = 0; j < i; j++)
	    {
	      if (hist->histogram[j] != NULL)
		{
		  db_value_clear (hist->histogram[j]);
		  db_ws_free (hist->histogram[j]);
		  hist->histogram[j] = NULL;
		}
	    }
	  db_ws_free (hist->histogram);
	  hist->histogram = NULL;
	}
      if (hist->attr_ids != NULL)
	{
	  db_ws_free (hist->attr_ids);
	  hist->attr_ids = NULL;
	}
      if (hist->null_frequency != NULL)
	{
	  db_ws_free (hist->null_frequency);
	  hist->null_frequency = NULL;
	}
      db_ws_free (hist);
      hist = NULL;
    }
  return error;
}

int stats_free_histogram_and_init (HIST_STATS *histogram)
{
  if (histogram == NULL)
    {
      return NO_ERROR;
    }
  if (histogram->histogram != NULL && histogram->n_attrs > 0)
    {
      for (int i = 0; i < histogram->n_attrs; i++)
	{
	  if (histogram->histogram[i] == NULL)
	    {
	      continue;
	    }
	  db_value_clear (histogram->histogram[i]);
	  db_ws_free (histogram->histogram[i]);
	}
      db_ws_free (histogram->histogram);
    }

  if (histogram->null_frequency != NULL)
    {
      db_ws_free (histogram->null_frequency);
    }

  if (histogram->attr_ids != NULL)
    {
      db_ws_free (histogram->attr_ids);
    }

  db_ws_free (histogram);
  return NO_ERROR;
}

bool
is_histogrammable_type (DB_TYPE type)
{
  switch (type)
    {
    /* numeric */
    case DB_TYPE_INTEGER:
    case DB_TYPE_SHORT:
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_NUMERIC:
    case DB_TYPE_BIGINT:
    case DB_TYPE_ENUMERATION:	/* member index */
    case DB_TYPE_MONETARY:	/* amount */
      return true;

    /* bit string */
    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
      return true;

    /* character string */
    case DB_TYPE_CHAR:
    case DB_TYPE_STRING:
      return true;

    /* date / time */
    case DB_TYPE_TIME:
    case DB_TYPE_DATE:
    case DB_TYPE_DATETIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPLTZ:
    case DB_TYPE_TIMESTAMPTZ:
    case DB_TYPE_DATETIMELTZ:
    case DB_TYPE_DATETIMETZ:
      return true;

    default:
      return false;
    }
}

/*===========================================================================*/
/* bind-value plan watch: shared predicate recognizers */

/* splitmix64-style mixing step: order-sensitive, well distributed */
static std::uint64_t
bind_fp_mix (std::uint64_t h, std::uint64_t v)
{
  h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
  return h;
}

/* mix every byte of a value's packed image into h; false when the value cannot be packed.
 *
 * mht_valhash () is not used: its 32 bits suit hash table buckets, where a collision costs one comparison, while two
 * distinct values hashed alike here would reuse the first value's estimate or plan from then on. */
static bool
bind_value_image_mix (std::uint64_t *h, DB_VALUE *v)
{
  alignas (8) char local_buf[256];
  char *buf, *end, *p;
  int size;

  if (DB_IS_NULL (v))
    {
      *h = bind_fp_mix (*h, 0x4e554c4cULL);
      return true;
    }
  /* the same options or_pack_value () packs with (no null collapsing, the domain and its class
   * OIDs): a size taken with fewer would fall short for a set of objects and overrun the buffer */
  size = or_packed_value_size (v, 0, 1, 1);
  if (size <= 0)
    {
      return false;
    }
  buf = (size <= (int) sizeof (local_buf)) ? local_buf : (char *) malloc (size);
  if (buf == NULL)
    {
      return false;
    }
  /* alignment padding is not written by the packer: clear it so equal values hash alike */
  memset (buf, 0, size);
  end = or_pack_value (buf, v);
  *h = bind_fp_mix (*h, (std::uint64_t) size);
  for (p = buf; end != NULL && p < end; p++)
    {
      /* FNV-1a over the image */
      *h = (*h ^ (unsigned char) *p) * 1099511628211ULL;
    }
  if (buf != local_buf)
    {
      free_and_init (buf);
    }
  return end != NULL;
}

/*
 * histogram_split_hv_predicate () - recognize a histogram-priceable host-variable predicate
 *   (column op ?) in either argument order, and hand back its column and host-variable nodes.
 *   Both the fingerprint walk and the predicate-candidate walk must agree on what counts as
 *   such a predicate; keeping the test here prevents the two from drifting apart.
 * return         : true when node is (column op host-variable) with op in {=, >, >=, <, <=}; the column may
 *                  be the argument of an AVG, MIN or MAX in HAVING
 * node (in)      : expression node to test
 * out_name (out) : the column node (end of a path expression), NULL if not matched
 * out_hv (out)   : the host-variable node, NULL if not matched
 * out_reversed (out) : true when the host variable is on the left ('? op col')
 */
/* only USER host variables count: their value is unknown until EXECUTE, which is what the
 * unpeeked-plan flag and the bind fingerprint are about. Auto-parameterized literals
 * (index >= host_var_count; see pt_rewrite_to_auto_param) are constants the compiler
 * already saw -- treating them as bind variables made every catalog-vclass query (whose
 * view spec is full of literals) replan on its first EXECUTE. CBRD-27583: a derived position
 * (pt_assign_host_var_positions: a rule cast, int_col = ? bound with a string) holds the user's
 * value the client converted, so it moves with the binds as its user position does. */
static bool
histogram_is_user_host_var (const PARSER_CONTEXT *parser, const PT_NODE *hv)
{
  return hv != NULL && hv->node_type == PT_HOST_VAR
	 && (hv->info.host_var.index < parser->host_var_count || pt_is_derived_host_var (parser, hv->info.host_var.index));
}

/*
 * histogram_split_hv_range () - is this a (column RANGE {... ?, ...}) predicate?
 * return         : true when node is PT_RANGE on a column with a host variable in a bound
 * node (in)      : expression node to test
 * out_name (out) : the column node (end of a path expression), NULL if not matched
 *
 * Note: the rewriter turns a comparison against a host variable into a range term
 *       (qo_convert_to_range: `col > ?` becomes `col range (? gt_inf max)`), and the
 *       bind-sensitive paths run on the rewritten tree. Without this the whole range
 *       family -- every `col > ?` / `col BETWEEN ? AND ?` -- was invisible to them, so
 *       such a statement was never peeked and kept the plan chosen under unbound markers.
 */
static bool
histogram_split_hv_range (PARSER_CONTEXT *parser, PT_NODE *node, PT_NODE **out_name)
{
  PT_NODE *lhs, *range_node;

  if (out_name != NULL)
    {
      *out_name = NULL;
    }

  if (node == NULL || node->node_type != PT_EXPR || node->info.expr.op != PT_RANGE)
    {
      return false;
    }

  lhs = pt_get_end_path_node (node->info.expr.arg1);
  if (lhs == NULL || lhs->node_type != PT_NAME)
    {
      /* (attr, attr) RANGE {...} over a function node: no single column to probe */
      return false;
    }

  /* range items are OR-ed alternatives chained through or_next (the list qo_range_selectivity
   * walks); walking `next` here saw only the first item of an IN-list */
  for (range_node = node->info.expr.arg2; range_node != NULL; range_node = range_node->or_next)
    {
      if (range_node->node_type != PT_EXPR)
	{
	  continue;
	}
      if (histogram_is_user_host_var (parser, range_node->info.expr.arg1)
	  || histogram_is_user_host_var (parser, range_node->info.expr.arg2))
	{
	  if (out_name != NULL)
	    {
	      *out_name = lhs;
	    }
	  return true;
	}
    }

  return false;
}

/* is this a HAVING aggregate the planner prices with a value (CBRD-27811): COUNT (*), MIN, MAX, or SUM and AVG
 * without DISTINCT, the others over a single column */
static bool
histogram_is_priced_aggregate (const PT_NODE *operand)
{
  if (operand == NULL || operand->node_type != PT_FUNCTION)
    {
      return false;
    }

  const FUNC_CODE func = operand->info.function.function_type;
  if (func == PT_COUNT_STAR)
    {
      return true;
    }
  if (func != PT_SUM && func != PT_AVG && func != PT_MIN && func != PT_MAX)
    {
      return false;
    }
  if ((func == PT_SUM || func == PT_AVG) && operand->info.function.all_or_distinct == PT_DISTINCT)
    {
      return false;
    }

  const PT_NODE *arg = operand->info.function.arg_list;
  return arg != NULL && arg->next == NULL && pt_get_end_path_node ((PT_NODE *) arg) != NULL
	 && pt_get_end_path_node ((PT_NODE *) arg)->node_type == PT_NAME;
}

/* the column a host variable is compared with through this operand: the column itself, or the column that an
 * AVG, MIN or MAX of HAVING aggregates, which the planner prices as the column compared with the value. SUM is
 * priced as the column compared with the value over the group size, which the fingerprint cannot see, and
 * COUNT (*) has no column: they get the first-execution replan only (histogram_is_having_hv_predicate ()). */
static PT_NODE *
histogram_hv_operand_column (PT_NODE *operand)
{
  if (operand != NULL && operand->node_type == PT_FUNCTION)
    {
      const FUNC_CODE func = operand->info.function.function_type;

      if ((func != PT_AVG && func != PT_MIN && func != PT_MAX) || !histogram_is_priced_aggregate (operand))
	{
	  return NULL;
	}
      operand = operand->info.function.arg_list;
    }

  operand = pt_get_end_path_node (operand);
  return (operand != NULL && operand->node_type == PT_NAME) ? operand : NULL;
}

static bool
histogram_split_hv_predicate (PARSER_CONTEXT *parser, PT_NODE *node, PT_NODE **out_name, PT_NODE **out_hv,
			      bool *out_reversed)
{
  if (out_name != NULL)
    {
      *out_name = NULL;
    }
  if (out_hv != NULL)
    {
      *out_hv = NULL;
    }
  if (out_reversed != NULL)
    {
      *out_reversed = false;
    }

  if (node == NULL || node->node_type != PT_EXPR)
    {
      return false;
    }

  PT_OP_TYPE op = node->info.expr.op;
  if (op != PT_EQ && op != PT_GT && op != PT_GE && op != PT_LT && op != PT_LE)
    {
      return false;
    }

  PT_NODE *a1 = node->info.expr.arg1;
  PT_NODE *a2 = node->info.expr.arg2;

  if (a2 != NULL && a2->node_type == PT_HOST_VAR && histogram_is_user_host_var (parser, a2)
      && (a1 = histogram_hv_operand_column (a1)) != NULL)
    {
      if (out_name != NULL)
	{
	  *out_name = a1;
	}
      if (out_hv != NULL)
	{
	  *out_hv = a2;
	}
      return true;
    }

  if (a1 != NULL && a1->node_type == PT_HOST_VAR && histogram_is_user_host_var (parser, a1)
      && (a2 = histogram_hv_operand_column (a2)) != NULL)
    {
      if (out_name != NULL)
	{
	  *out_name = a2;
	}
      if (out_hv != NULL)
	{
	  *out_hv = a1;
	}
      if (out_reversed != NULL)
	{
	  *out_reversed = true;	/* ? op col  ==  col op' ? */
	}
      return true;
    }

  return false;
}

struct hv_pred_ctx
{
  bool found;
};

/* a HAVING aggregate the planner prices with a value, compared with a user host variable: COUNT (*) > ?,
 * SUM (x) <= ?, MAX (x) BETWEEN ? AND ? and the like (CBRD-27811). Planned with unbound markers, the planner
 * takes a default for it, so the first execution must replan under the values. The walks look at the whole
 * statement, not at the clause: the same comparison in a select list is taken too, which costs a replan
 * that does not change the plan. */
static bool
histogram_is_having_hv_predicate (PARSER_CONTEXT *parser, PT_NODE *node)
{
  if (node == NULL || node->node_type != PT_EXPR)
    {
      return false;
    }

  PT_NODE *a1 = node->info.expr.arg1;
  PT_NODE *a2 = node->info.expr.arg2;

  switch (node->info.expr.op)
    {
    case PT_EQ:
    case PT_NE:
    case PT_GT:
    case PT_GE:
    case PT_LT:
    case PT_LE:
      return (histogram_is_priced_aggregate (a1) && histogram_is_user_host_var (parser, a2))
	     || (histogram_is_priced_aggregate (a2) && histogram_is_user_host_var (parser, a1));

    case PT_BETWEEN:
    case PT_NOT_BETWEEN:
      return histogram_is_priced_aggregate (a1) && a2 != NULL && a2->node_type == PT_EXPR
	     && a2->info.expr.op == PT_BETWEEN_AND
	     && (histogram_is_user_host_var (parser, a2->info.expr.arg1)
		 || histogram_is_user_host_var (parser, a2->info.expr.arg2));

    default:
      return false;
    }
}

/* structural check only (no value fetch): is there a (column op ?) predicate that the
 * bind-sensitive planner could price? Used at plan generation, where host variables carry
 * no execution values, to mark a plan as chosen under unbound markers. */
static PT_NODE *
hv_pred_walk (PARSER_CONTEXT *parser, PT_NODE *node, void *arg, int *continue_walk)
{
  hv_pred_ctx *ctx = (hv_pred_ctx *) arg;

  if (histogram_split_hv_predicate (parser, node, NULL, NULL, NULL)
      || histogram_split_hv_range (parser, node, NULL) || histogram_is_having_hv_predicate (parser, node))
    {
      ctx->found = true;
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

static PT_NODE *
having_hv_pred_walk (PARSER_CONTEXT *parser, PT_NODE *node, void *arg, int *continue_walk)
{
  hv_pred_ctx *ctx = (hv_pred_ctx *) arg;

  if (histogram_is_having_hv_predicate (parser, node))
    {
      ctx->found = true;
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

bool
histogram_stmt_has_having_hv_predicate (PARSER_CONTEXT *parser, PT_NODE *statement)
{
  hv_pred_ctx ctx;
  ctx.found = false;
  (void) parser_walk_tree (parser, statement, having_hv_pred_walk, &ctx, NULL, NULL);
  return ctx.found;
}

bool
histogram_stmt_has_hv_predicate (PARSER_CONTEXT *parser, PT_NODE *statement)
{
  hv_pred_ctx ctx;
  ctx.found = false;
  (void) parser_walk_tree (parser, statement, hv_pred_walk, &ctx, NULL, NULL);
  return ctx.found;
}

/* a (column op ?) predicate the fingerprint prices (bind_term_walk ()) whose column has a histogram */
static PT_NODE *
hv_histogram_pred_walk (PARSER_CONTEXT *parser, PT_NODE *node, void *arg, int *continue_walk)
{
  hv_pred_ctx *ctx = (hv_pred_ctx *) arg;
  PT_NODE *name = NULL;
  hist::HistogramReader reader;

  if ((histogram_split_hv_range (parser, node, &name) || histogram_split_hv_predicate (parser, node, &name, NULL, NULL))
      && histogram_init_reader_from_lhs (name, reader))
    {
      ctx->found = true;
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/*
 * histogram_stmt_has_histogram_hv_predicate () - CBRD-28656: does a histogram price one of the statement's host
 *   variable predicates?
 *
 * The question the first fingerprint of a plan made without values answers with the values (bind_term_vector ()),
 * asked before there are values: the predicates are the same ones, and a column has a histogram or not whatever
 * the value is. A value the histogram cannot price (a NULL, a type its keys do not hold) is the one case the two
 * differ in, and the caller must not depend on them agreeing.
 * The statistics are checked as a fingerprint checks them (bind_refresh_histograms ()): the statement was not
 * compiled, so nothing else has brought the class cache up to date.
 */
bool
histogram_stmt_has_histogram_hv_predicate (PARSER_CONTEXT *parser, PT_NODE *statement)
{
  hv_pred_ctx ctx;
  bind_refresh_ctx refresh;

  ctx.found = false;
  bind_refresh_last_aborted = false;
  if (parser == NULL || statement == NULL || parser->host_var_count <= 0)
    {
      return false;
    }

  bind_priced_nodes found;

  bind_find_priced_nodes (parser, statement, found);
  bind_refresh_histograms (parser, statement, found.specs.data (), found.failed ? 0 : (int) found.specs.size (),
			   refresh, NULL);
  bind_refresh_last_aborted = refresh.aborted;
  if (refresh.aborted)
    {
      /* the error of the abort is left set for the caller's statement to fail with */
      return false;
    }

  bind_fp_active_parser = parser;
  bind_fp_active_statement = statement;
  bind_fp_active_refresh = &refresh;

  (void) parser_walk_tree (parser, statement, hv_histogram_pred_walk, &ctx, NULL, NULL);

  bind_fp_active_parser = NULL;
  bind_fp_active_statement = NULL;
  bind_fp_active_refresh = NULL;

  return ctx.found;
}

/*===========================================================================*/
/* bind-value plans: per-predicate fingerprint, the hint check, target selection */

/* The band and the floor are constants (histogram_cl.hpp), deliberately not system parameters:
 * the one thing a DBA decides is how many plans a query may keep (plan_cache_bind_variants);
 * nobody has a basis to pick a band or a floor per installation. */

/* the predicates of one fingerprint walk, in tree order */
struct bind_term_ctx
{
  PARSER_CONTEXT *parser;
  bool want_names;		/* build the log labels (only when something will be logged) */
  BIND_TERM_MEMO *memo;		/* the statement's last pricing per predicate; NULL = price everything */
  int count;
  double rows[BIND_WATCH_MAX_TERMS];
  char name[BIND_WATCH_MAX_TERMS][BIND_WATCH_NAME_LEN];
};

/* the label of a predicate for the log */
static void
bind_term_label (bind_term_ctx *ctx, int i, PT_NODE *name, const char *opstr)
{
  if (ctx->want_names)
    {
      snprintf (ctx->name[i], BIND_WATCH_NAME_LEN, "%s.%s%s",
		(name->info.name.resolved != NULL) ? name->info.name.resolved : "?",
		(name->info.name.original != NULL) ? name->info.name.original : "?", opstr);
    }
  else
    {
      ctx->name[i][0] = '\0';
    }
}

/* the predicate about to take the next slot was priced under these very values last time: take
 * the rows from the memo instead of probing the histogram again. key = 0 never matches. */
static bool
bind_term_memo_hit (bind_term_ctx *ctx, PT_NODE *name, const char *opstr, std::uint64_t key)
{
  int i = ctx->count;

  if (ctx->memo == NULL || key == 0 || i >= BIND_WATCH_MAX_TERMS || ctx->memo->key[i] != key)
    {
      return false;
    }
  ctx->count++;
  ctx->rows[i] = ctx->memo->rows[i];
  bind_term_label (ctx, i, name, opstr);
  return true;
}

/* record one priced predicate: the rows it is expected to scan, and a label for the log.
 * key (in): what the pricing depended on (bind_term_key), remembered with the rows; 0 = none */
static void
bind_term_add (bind_term_ctx *ctx, PT_NODE *name, const char *opstr, double sel, std::uint64_t key)
{
  double total_rows;
  int i;

  if (ctx->count >= BIND_WATCH_MAX_TERMS)
    {
      return;			/* the first BIND_WATCH_MAX_TERMS are watched, the rest are not */
    }
  i = ctx->count;
  if (ctx->memo != NULL && ctx->memo->total_rows[i] > 0.0 && ctx->memo->name[i] == name
      && ctx->memo->histogram[i] == name->info.name.histogram)
    {
      /* the column's row count does not move with the values, and its histogram stays the one
       * the statement fetched: read it once */
      total_rows = ctx->memo->total_rows[i];
    }
  else if (!histogram_get_total_rows (name, &total_rows))
    {
      return;
    }

  ctx->count++;
  /* a predicate the current value rules out entirely still costs one row's worth of work, and
   * a ratio needs a non-zero base */
  ctx->rows[i] = (sel < 0.0) ? BIND_TERM_UNKNOWN : MAX (1.0, sel * total_rows);
  bind_term_label (ctx, i, name, opstr);
  if (ctx->memo != NULL)
    {
      ctx->memo->name[i] = name;
      ctx->memo->histogram[i] = name->info.name.histogram;
      ctx->memo->total_rows[i] = total_rows;
      ctx->memo->key[i] = key;
      ctx->memo->rows[i] = ctx->rows[i];
    }
}

/* what one predicate's pricing depends on: the predicate itself (its column node, which keeps
 * its place in the tree for the statement's life), the histogram the node carries (a recompile
 * can annotate a newer one), its operator, and every byte of its values.
 * 0 = a value could not be read: never matches a memo entry. */
static std::uint64_t
bind_term_key (PT_NODE *name, int op, DB_VALUE *v1, DB_VALUE *v2)
{
  std::uint64_t h = 1469598103934665603ULL;

  h = bind_fp_mix (h, (std::uint64_t) (UINTPTR) name);
  h = bind_fp_mix (h, (std::uint64_t) (UINTPTR) name->info.name.histogram);
  h = bind_fp_mix (h, (std::uint64_t) op);
  if ((v1 != NULL && !bind_value_image_mix (&h, v1)) || (v2 != NULL && !bind_value_image_mix (&h, v2)))
    {
      return 0;
    }
  return (h == 0) ? 1 : h;
}

/* value behind a comparison operand: a bound host variable, or a constant the rewriter left in
 * place. Auto-parameterized literals arrive as host variables too and are resolved here -- for
 * a range term they are part of the term's selectivity even though they are not what makes the
 * term value-dependent (that test stays histogram_is_user_host_var).
 * The optimizer prices these operands with the same function (qo_operand_value), so the
 * cardinality this walk derives tracks the one the plan was costed with -- a cast of a constant
 * included. It computes that cast without raising a parser error (pt_value_to_db could, on a
 * tree that is only being measured, and the statement itself would fail). The caller clears
 * buf with db_value_clear () when done with the value. */
static DB_VALUE *
bind_card_arg_value (PARSER_CONTEXT *parser, PT_NODE *arg, PT_NODE *column, DB_VALUE *buf)
{
  if (arg == NULL)
    {
      return NULL;
    }
  return qo_operand_value (parser, arg, column, buf);
}

/* does a (column RANGE {...}) term move with the bound values? A property of the statement. */
static bool
bind_range_value_dependent (PARSER_CONTEXT *parser, PT_NODE *node)
{
  PT_NODE *range_node;

  for (range_node = node->info.expr.arg2; range_node != NULL; range_node = range_node->or_next)
    {
      if (range_node->node_type == PT_EXPR
	  && (histogram_is_user_host_var (parser, range_node->info.expr.arg1)
	      || histogram_is_user_host_var (parser, range_node->info.expr.arg2)))
	{
	  return true;
	}
    }
  return false;
}

/* bind_term_key of a (column RANGE {...}) term: every item's operator and bounds */
static std::uint64_t
bind_range_key (PARSER_CONTEXT *parser, PT_NODE *node, PT_NODE *name)
{
  std::uint64_t h = bind_term_key (name, (int) PT_RANGE, NULL, NULL);
  PT_NODE *range_node;

  for (range_node = node->info.expr.arg2; range_node != NULL; range_node = range_node->or_next)
    {
      DB_VALUE *v1, *v2;
      DB_VALUE b1, b2;
      bool mixed;

      if (range_node->node_type != PT_EXPR)
	{
	  return 0;
	}
      db_make_null (&b1);
      db_make_null (&b2);
      v1 = bind_card_arg_value (parser, range_node->info.expr.arg1, name, &b1);
      v2 = bind_card_arg_value (parser, range_node->info.expr.arg2, name, &b2);
      h = bind_fp_mix (h, (std::uint64_t) range_node->info.expr.op);
      mixed = (v1 == NULL || bind_value_image_mix (&h, v1)) && (v2 == NULL || bind_value_image_mix (&h, v2));
      db_value_clear (&b1);
      db_value_clear (&b2);
      if (!mixed)
	{
	  return 0;
	}
      h = bind_fp_mix (h, (v1 == NULL ? 1 : 0) + (v2 == NULL ? 2 : 0));
    }
  return (h == 0) ? 1 : h;
}

/* selectivity of a (column RANGE {...}) term, or false when any of its items cannot be priced.
 * The items are OR-ed alternatives chained through or_next (the same list qo_range_selectivity
 * walks), so their selectivities add; an unpriceable item would silently shrink that sum, so
 * the whole term is dropped instead. */
static bool
bind_card_range_selectivity (PARSER_CONTEXT *parser, PT_NODE *node, PT_NODE *name, double *out_sel,
			     bool *out_value_dependent)
{
  PT_NODE *range_node;
  double total = 0.0;
  bool priced = true;

  /* whether the term moves with the bound values is a property of the statement: decide it over
   * every item before any of them fails to price */
  *out_value_dependent = false;
  for (range_node = node->info.expr.arg2; range_node != NULL; range_node = range_node->or_next)
    {
      if (range_node->node_type != PT_EXPR)
	{
	  return false;
	}
      if (histogram_is_user_host_var (parser, range_node->info.expr.arg1)
	  || histogram_is_user_host_var (parser, range_node->info.expr.arg2))
	{
	  *out_value_dependent = true;
	}
    }

  for (range_node = node->info.expr.arg2; range_node != NULL && priced; range_node = range_node->or_next)
    {
      DB_VALUE *v1, *v2;
      DB_VALUE b1, b2;
      double item_sel = 0.0;

      db_make_null (&b1);
      db_make_null (&b2);
      v1 = bind_card_arg_value (parser, range_node->info.expr.arg1, name, &b1);
      v2 = bind_card_arg_value (parser, range_node->info.expr.arg2, name, &b2);
      if (v1 == NULL)
	{
	  priced = false;
	}
      else if (DB_IS_NULL (v1) || (v2 != NULL && DB_IS_NULL (v2) && range_node->info.expr.op != PT_BETWEEN_EQ_NA))
	{
	  /* a NULL bound matches no row */
	  item_sel = 0.0;
	}
      else if (range_node->info.expr.op == PT_BETWEEN_EQ_NA)
	{
	  bool ok = false;

	  histogram_get_equal_selectivity (name, v1, &item_sel, &ok);
	  priced = ok;
	}
      else
	{
	  priced = qo_between_range_histogram_selectivity (name, range_node->info.expr.op, v1, v2, &item_sel);
	}
      db_value_clear (&b1);
      db_value_clear (&b2);
      total += item_sel;
    }

  *out_sel = MIN (1.0, MAX (0.0, total));
  return priced;
}

static PT_NODE *
bind_term_walk (PARSER_CONTEXT *parser, PT_NODE *node, void *arg, int *continue_walk)
{
  bind_term_ctx *ctx = (bind_term_ctx *) arg;
  PT_NODE *name, *hv;
  bool reversed = false;
  double sel = 0.0;
  bool ok = false;
  const char *opstr;
  std::uint64_t key;

  if (histogram_split_hv_range (parser, node, &name))
    {
      bool value_dependent = false;
      std::uint64_t key = 0;

      if (bind_range_value_dependent (parser, node))
	{
	  key = bind_range_key (parser, node, name);
	  if (bind_term_memo_hit (ctx, name, " RANGE", key))
	    {
	      return node;
	    }
	}
      if (bind_card_range_selectivity (parser, node, name, &sel, &value_dependent))
	{
	  if (value_dependent)
	    {
	      bind_term_add (ctx, name, " RANGE", sel, key);
	    }
	}
      else if (value_dependent)
	{
	  bind_term_add (ctx, name, " RANGE", BIND_TERM_UNKNOWN, key);
	}
      return node;
    }

  if (!histogram_split_hv_predicate (parser, node, &name, &hv, &reversed))
    {
      return node;
    }

  {
    /* hv is a host variable (histogram_split_hv_predicate): with no column, nothing is computed into the buffer */
    DB_VALUE unused;
    db_make_null (&unused);
    DB_VALUE *val = bind_card_arg_value (parser, hv, NULL, &unused);

    if (val == NULL)
      {
	return node;
      }

    if (DB_IS_NULL (val))
      {
	/* a comparison with NULL matches no row: priced, not dropped -- dropping it would shift
	 * every later predicate out of its slot */
	switch (node->info.expr.op)
	  {
	  case PT_EQ:
	  case PT_GT:
	  case PT_GE:
	  case PT_LT:
	  case PT_LE:
	    bind_term_add (ctx, name, " NULL", 0.0, 0);
	    break;
	  default:
	    break;
	  }
	return node;
      }

    switch (node->info.expr.op)
      {
      case PT_EQ:
	opstr = "=?";
	break;
      case PT_GT:
	opstr = reversed ? "<?" : ">?";
	break;
      case PT_GE:
	opstr = reversed ? "<=?" : ">=?";
	break;
      case PT_LT:
	opstr = reversed ? ">?" : "<?";
	break;
      case PT_LE:
	opstr = reversed ? ">=?" : "<=?";
	break;
      default:
	return node;
      }
    key = bind_term_key (name, (int) node->info.expr.op * 2 + (reversed ? 1 : 0), val, NULL);
    if (bind_term_memo_hit (ctx, name, opstr, key))
      {
	return node;
      }

    switch (node->info.expr.op)
      {
      case PT_EQ:
	histogram_get_equal_selectivity (name, val, &sel, &ok);
	break;
      case PT_GT:
	histogram_get_comp_selectivity (name, val, !reversed, false, &sel, &ok);
	break;
      case PT_GE:
	histogram_get_comp_selectivity (name, val, !reversed, true, &sel, &ok);
	break;
      case PT_LT:
	histogram_get_comp_selectivity (name, val, reversed, false, &sel, &ok);
	break;
      case PT_LE:
	histogram_get_comp_selectivity (name, val, reversed, true, &sel, &ok);
	break;
      default:
	return node;
      }
  }

  /* a value the histogram cannot price (a type its keys do not hold) keeps its slot, marked
   * unknown: the comparison skips it, and the predicates after it stay where they belong */
  bind_term_add (ctx, name, opstr, ok ? sel : BIND_TERM_UNKNOWN, key);
  return node;
}

#if !defined (NDEBUG)
/* are the kept predicates and specs those a walk finds now? */
static bool
bind_kept_nodes_hold (PARSER_CONTEXT *parser, PT_NODE *statement, const BIND_TERM_MEMO *memo)
{
  bind_priced_nodes found;

  bind_find_priced_nodes (parser, statement, found);
  return found.failed
	 || (found.terms.size () == (std::size_t) memo->n_term_nodes
	     && found.specs.size () == (std::size_t) memo->n_spec_nodes
	     && std::equal (found.terms.begin (), found.terms.end (), memo->term_node)
	     && std::equal (found.specs.begin (), found.specs.end (), memo->spec_node));
}
#endif

/* price every predicate under the current values, in tree order. false = nothing priceable,
 * which the caller reads as "stop watching". */
static bool
bind_term_vector (PARSER_CONTEXT *parser, PT_NODE *statement, bind_term_ctx *ctx, bool want_names,
		  BIND_TERM_MEMO *memo)
{
  ctx->parser = parser;
  ctx->want_names = want_names;
  ctx->memo = memo;
  ctx->count = 0;

  bind_refresh_ctx refresh;
  bind_priced_nodes found;
  PT_NODE *const *terms, *const *specs;
  int n_terms, n_specs;

  found.failed = false;
  if (memo != NULL && memo->tree_changes != 0 && memo->tree_changes == parser_tree_change_count (parser))
    {
      /* the tree is the one of the last execution */
      terms = memo->term_node;
      n_terms = memo->n_term_nodes;
      specs = memo->spec_node;
      n_specs = memo->n_spec_nodes;
      assert (bind_kept_nodes_hold (parser, statement, memo));
    }
  else
    {
      bind_find_priced_nodes (parser, statement, found);
      terms = found.terms.data ();
      n_terms = (int) found.terms.size ();
      specs = found.specs.data ();
      n_specs = found.failed ? 0 : (int) found.specs.size ();
      if (memo != NULL)
	{
	  memo->tree_changes = 0;
	  if (!found.failed && n_terms <= BIND_WATCH_MAX_TERMS && n_specs <= BIND_WATCH_MAX_TERMS)
	    {
	      std::copy (terms, terms + n_terms, memo->term_node);
	      std::copy (specs, specs + n_specs, memo->spec_node);
	      memo->n_term_nodes = n_terms;
	      memo->n_spec_nodes = n_specs;
	      memo->tree_changes = parser_tree_change_count (parser);
	    }
	}
    }

  bind_refresh_histograms (parser, statement, specs, n_specs, refresh, memo);
  bind_refresh_last_aborted = refresh.aborted;
  if (refresh.aborted)
    {
      /* the error of the abort is left set for the caller's statement to fail with
       * (histogram_bind_check_aborted ()) */
      return false;
    }

  bind_fp_active_parser = parser;
  bind_fp_active_statement = statement;
  bind_fp_active_refresh = &refresh;
  bind_fp_active_memo = memo;

  if (found.failed)
    {
      /* no memory for the lists: price from the tree */
      (void) parser_walk_tree (parser, statement, bind_term_walk, ctx, NULL, NULL);
    }
  else
    {
      for (int i = 0; i < n_terms; i++)
	{
	  int unused = PT_CONTINUE_WALK;

	  (void) bind_term_walk (parser, terms[i], ctx, &unused);
	}
    }

  bind_fp_active_parser = NULL;
  bind_fp_active_statement = NULL;
  bind_fp_active_refresh = NULL;
  bind_fp_active_memo = NULL;

  return ctx->count > 0;
}

bool
histogram_bind_fingerprint (PARSER_CONTEXT *parser, PT_NODE *statement, BIND_FINGERPRINT *fp,
			    char (*names)[BIND_WATCH_NAME_LEN], BIND_TERM_MEMO *memo)
{
  bind_term_ctx cur;
  int i;

  assert (fp != NULL);
  fp->terms = 0;
  if (!bind_term_vector (parser, statement, &cur, names != NULL, memo))
    {
      return false;
    }
  fp->terms = cur.count;
  for (i = 0; i < cur.count; i++)
    {
      fp->rows[i] = cur.rows[i];
      if (names != NULL)
	{
	  memcpy (names[i], cur.name[i], BIND_WATCH_NAME_LEN);
	}
    }
  return true;
}

void
histogram_bind_describe (char *buf, size_t size, const BIND_FINGERPRINT *now, char (*names)[BIND_WATCH_NAME_LEN],
			 const BIND_FINGERPRINT *ref)
{
  size_t used = 0;
  int i;

  if (size == 0)
    {
      return;
    }
  buf[0] = '\0';
  for (i = 0; i < now->terms && used < size; i++)
    {
      int n;

      if (ref != NULL && ref->terms == now->terms)
	{
	  n = snprintf (buf + used, size - used, "%s%s %.0f->%.0f", (i > 0) ? ", " : "",
			(names != NULL) ? names[i] : "?", ref->rows[i], now->rows[i]);
	}
      else
	{
	  n = snprintf (buf + used, size - used, "%s%s %.0f", (i > 0) ? ", " : "", (names != NULL) ? names[i] : "?",
			now->rows[i]);
	}
      if (n < 0)
	{
	  break;
	}
      used += (size_t) n;
    }
}

/*
 * histogram_bind_value_hash () - hash of the bound values, to tell "the same values as the last
 *   execution" without fingerprinting them again
 * return : the hash; 0 = no values, or one could not be read (never taken as "the same")
 *
 * Every byte of every value's packed image is hashed (bind_value_image_mix).
 */
UINT64
histogram_bind_value_hash (PARSER_CONTEXT *parser)
{
  std::uint64_t h = 1469598103934665603ULL;
  int i;

  if (parser == NULL || parser->host_variables == NULL || parser->host_var_count <= 0)
    {
      return 0;
    }

  for (i = 0; i < parser->host_var_count; i++)
    {
      if (!bind_value_image_mix (&h, &parser->host_variables[i]))
	{
	  return 0;
	}
    }
  return (h == 0) ? 1 : h;
}

/*
 * histogram_bind_same_values () - can the check be skipped because the execution binds the values of the last one?
 *
 * The same values are priced the same only while the histograms are the same, and those are checked against
 * the server at most once every plan_cache_bind_stats_check_interval seconds. So the values of the last check
 * stand for that long and no longer: a client that keeps binding one value would otherwise never look at the
 * statistics again. With the interval 0 every execution checks.
 */
bool
histogram_bind_check_aborted (void)
{
  return bind_refresh_last_aborted;
}

bool
histogram_bind_same_values (BIND_WATCH_STATE *ws, UINT64 value_hash)
{
  const int interval = prm_get_integer_value (PRM_ID_PLAN_CACHE_BIND_STATS_CHECK_INTERVAL);
  const INT64 now_ms = (INT64) std::chrono::duration_cast<std::chrono::milliseconds>
		       (std::chrono::steady_clock::now ().time_since_epoch ()).count ();

  if (value_hash != 0 && value_hash == ws->value_hash && interval > 0
      && now_ms - ws->value_hash_ms < (INT64) interval * 1000)
    {
      return true;
    }
  ws->value_hash = value_hash;
  ws->value_hash_ms = now_ms;
  return false;
}

BIND_WATCH_STATE *
histogram_bind_watch_state_alloc (PARSER_CONTEXT *parser)
{
  BIND_WATCH_STATE *ws = (BIND_WATCH_STATE *) parser_alloc (parser, sizeof (BIND_WATCH_STATE));

  if (ws == NULL)
    {
      er_clear ();
      return NULL;
    }
  memset (ws, 0, sizeof (BIND_WATCH_STATE));
  ws->terms = -1;
  ws->base_known = false;
  ws->state = BIND_VARIANT_STATE_WATCH;
  ws->cur_variant = -1;
  return ws;
}

/*
 * histogram_bind_watch_check () - price the statement's predicates under the current bind
 *   values and compare each with the rows it was expected to scan when the plan was chosen:
 *   a replan when any one moved by the band or more, either way. Predicates expected to scan
 *   fewer rows than the floor on both sides are ignored (1 row becoming 3 moves no plan).
 */
bool
histogram_bind_watch_check (PARSER_CONTEXT *parser, PT_NODE *statement, BIND_WATCH_STATE *ws, double band,
			    bool *out_usable)
{
  bind_term_ctx cur;
  const double row_floor = BIND_WATCH_ROW_FLOOR;
  /* the per-check dump rides on the general debug-log switch (on by default in debug builds,
   * where the phase-1 measurement runs); the replan reason below is what a DBA asks for when a
   * plan changed */
  const bool trace = prm_get_bool_value (PRM_ID_ER_LOG_DEBUG);
  double worst_fold = 1.0;
  int worst_i = -1, compared = 0, i;
  bool out_of_band = false;

  assert (ws != NULL && out_usable != NULL);
  *out_usable = false;

  if (!bind_term_vector (parser, statement, &cur, true, (ws != NULL) ? &ws->memo : NULL))
    {
      return false;
    }
  *out_usable = true;

  if (trace)
    {
      for (i = 0; i < cur.count; i++)
	{
	  _er_log_debug (ARG_FILE_LINE, "bind watch dump: %s scans %.0f rows (plan was chosen at %.0f)\n",
			 cur.name[i], cur.rows[i], (ws->terms > i) ? ws->rows[i] : -1.0);
	}
    }

  if (ws->terms < 0 || ws->terms != cur.count)
    {
      /* nothing recorded yet, or the set of priceable predicates itself changed (a NULL makes
       * a term unpriceable and drops it): there is nothing to compare against */
      out_of_band = (ws->terms >= 0);
      if (out_of_band)
	{
	  _er_log_debug (ARG_FILE_LINE,
			 "bind watch replan (terms): %d priced predicate(s), the plan was chosen with %d\n", cur.count,
			 ws->terms);
	}
      goto record;
    }

  for (i = 0; i < cur.count; i++)
    {
      double then = ws->rows[i], fold;

      if (cur.rows[i] < 0.0 || then < 0.0)
	{
	  /* unknown on either side: nothing to compare */
	  continue;
	}
      if (cur.rows[i] < row_floor && then < row_floor)
	{
	  continue;
	}
      compared++;
      fold = (cur.rows[i] >= then) ? cur.rows[i] / then : then / cur.rows[i];
      if (fold > worst_fold)
	{
	  worst_fold = fold;
	  worst_i = i;
	}
    }

  if (compared == 0)
    {
      return false;
    }

  if (worst_fold >= band)
    {
      /* one line, every predicate: "<label> then->now" -- with the dump off (release builds)
       * this is the only account of why the plan changed, so it must be complete */
      char buf[BIND_WATCH_MAX_TERMS * (BIND_WATCH_NAME_LEN + 32)];
      size_t used = 0;

      out_of_band = true;
      buf[0] = '\0';
      for (i = 0; i < cur.count && used < sizeof (buf); i++)
	{
	  int n = snprintf (buf + used, sizeof (buf) - used, "%s%s %.0f->%.0f", (i > 0) ? ", " : "", cur.name[i],
			    ws->rows[i], cur.rows[i]);

	  if (n < 0)
	    {
	      break;
	    }
	  used += (size_t) n;
	}
      _er_log_debug (ARG_FILE_LINE,
		     "bind watch replan: %s scans %.0f -> %.0f rows (%.1fx %s) over the %.1fx band; %s\n",
		     cur.name[worst_i], ws->rows[worst_i], cur.rows[worst_i], worst_fold,
		     (cur.rows[worst_i] >= ws->rows[worst_i]) ? "up" : "down", band, buf);
    }

record:
  if (out_of_band || ws->terms < 0)
    {
      ws->terms = cur.count;
      for (i = 0; i < cur.count; i++)
	{
	  ws->rows[i] = cur.rows[i];
	  memcpy (ws->name[i], cur.name[i], BIND_WATCH_NAME_LEN);
	}
      return true;
    }
  return false;
}

/*===========================================================================*/
/* bind-value plan watch: target selection */

/* one histogram-priceable host-variable predicate found while judging candidacy */
struct bind_target_term
{
  UINTPTR spec_id;
  PT_NODE *name;
  bool equality;		/* some predicate on the column is an equality */
  bool all_equality;		/* every predicate on the column is an equality */
  int values;			/* the values those equalities compare it with (the elements of an IN list) */
  bool has_mcv;
};

struct bind_target_ctx
{
  PARSER_CONTEXT *parser;
  int specs;			/* specs over real classes anywhere in the statement, subqueries included */
  bool ordered;			/* some query of the statement groups, orders or limits its rows */
  int terms;
  bind_target_term term[BIND_WATCH_MAX_TERMS];
};

static bool
bind_target_column_has_mcv (PT_NODE *name)
{
  hist::HistogramReader reader;

  if (!histogram_init_reader_from_lhs (name, reader))
    {
      return false;
    }
  return reader.mcv_count () > 0;
}

/* values (in): how many values an equality compares the column with; not read for another predicate */
static void
bind_target_add (bind_target_ctx *ctx, PT_NODE *name, bool equality, int values)
{
  int i;

  if (ctx->terms >= (int) (sizeof (ctx->term) / sizeof (ctx->term[0])))
    {
      /* a statement with more columns than this is judged by the first ones, the same
       * predicates its fingerprint keeps */
      return;
    }
  for (i = 0; i < ctx->terms; i++)
    {
      if (ctx->term[i].spec_id == name->info.name.spec_id && ctx->term[i].name->info.name.original != NULL
	  && name->info.name.original != NULL
	  && intl_identifier_casecmp (ctx->term[i].name->info.name.original, name->info.name.original) == 0)
	{
	  ctx->term[i].equality = ctx->term[i].equality || equality;
	  ctx->term[i].all_equality = ctx->term[i].all_equality && equality;
	  ctx->term[i].values += values;
	  return;
	}
    }

  i = ctx->terms++;
  ctx->term[i].spec_id = name->info.name.spec_id;
  ctx->term[i].name = name;
  ctx->term[i].equality = equality;
  ctx->term[i].all_equality = equality;
  ctx->term[i].values = values;
  ctx->term[i].has_mcv = bind_target_column_has_mcv (name);
}

static PT_NODE *
bind_target_walk (PARSER_CONTEXT *parser, PT_NODE *node, void *arg, int *continue_walk)
{
  bind_target_ctx *ctx = (bind_target_ctx *) arg;
  PT_NODE *name;

  if (node == NULL)
    {
      return node;
    }

  if (node->node_type == PT_SPEC && node->info.spec.entity_name != NULL
      && node->info.spec.entity_name->node_type == PT_NAME && node->info.spec.derived_table == NULL)
    {
      ctx->specs++;
      return node;
    }

  if ((node->node_type == PT_SELECT
       && (node->info.query.q.select.group_by != NULL || node->info.query.order_by != NULL
	   || node->info.query.limit != NULL || node->info.query.orderby_for != NULL
	   || node->info.query.all_distinct == PT_DISTINCT))
      || (node->node_type == PT_UPDATE && node->info.update.order_by != NULL))
    {
      ctx->ordered = true;
      return node;
    }

  if (histogram_split_hv_range (parser, node, &name))
    {
      PT_NODE *r;
      bool equality = false;
      int values = 0;

      for (r = node->info.expr.arg2; r != NULL; r = r->or_next)
	{
	  if (r->node_type == PT_EXPR && r->info.expr.op == PT_BETWEEN_EQ_NA)
	    {
	      equality = true;
	      values++;
	    }
	  else
	    {
	      equality = false;
	      break;
	    }
	}
      bind_target_add (ctx, name, equality, values);
      return node;
    }

  if (histogram_split_hv_predicate (parser, node, &name, NULL, NULL))
    {
      /* an aggregate equal to a value does not pin the column's rows */
      bind_target_add (ctx, name, node->info.expr.op == PT_EQ && node->info.expr.arg1->node_type != PT_FUNCTION
		       && node->info.expr.arg2->node_type != PT_FUNCTION, 1);
    }
  return node;
}

/* does an equality on these columns pin the spec's access path? A unique key all of whose
 * columns are matched by an equality yields at most one row whatever the value is, so the
 * optimizer has nothing left to choose there (qo_iscan_cost prices that path at 0) and
 * watching the statement for that column is pure cost. */
static bool
bind_target_spec_is_unique_pinned (PARSER_CONTEXT *parser, PT_NODE *statement, bind_target_ctx *ctx,
				   UINTPTR spec_id)
{
  const char *class_name = NULL;
  DB_OBJECT *classop;
  SM_CLASS_CONSTRAINT *constraints, *c;
  int i;

  for (i = 0; i < ctx->terms; i++)
    {
      if (ctx->term[i].spec_id == spec_id)
	{
	  class_name = histogram_spec_class_name (parser, statement, ctx->term[i].name);
	  break;
	}
    }
  if (class_name == NULL)
    {
      return false;
    }

  classop = db_find_class (class_name);
  if (classop == NULL)
    {
      er_clear ();
      return false;
    }
  constraints = sm_class_constraints (classop);
  if (constraints == NULL)
    {
      er_clear ();
      return false;
    }

  for (c = constraints; c != NULL; c = c->next)
    {
      SM_ATTRIBUTE **att;
      bool all_matched = true;

      if (!SM_IS_CONSTRAINT_UNIQUE_FAMILY (c->type) || c->attributes == NULL || c->attributes[0] == NULL
	  || c->filter_predicate != NULL || c->func_index_info != NULL)
	{
	  /* a filtered or function-based unique index does not serve a plain column equality, so
	   * it pins nothing the optimizer chooses (the grammar rejects both for UNIQUE today) */
	  continue;
	}

      for (att = c->attributes; *att != NULL && all_matched; att++)
	{
	  bool matched = false;

	  for (i = 0; i < ctx->terms; i++)
	    {
	      if (ctx->term[i].spec_id == spec_id && ctx->term[i].equality
		  && ctx->term[i].name->info.name.original != NULL
		  && intl_identifier_casecmp (ctx->term[i].name->info.name.original, (*att)->header.name) == 0)
		{
		  matched = true;
		  break;
		}
	    }
	  all_matched = matched;
	}
      if (all_matched)
	{
	  return true;
	}
    }
  return false;
}

/* can the values of this predicate move the plan of a statement over one table? The table is read by a scan of it
 * or through one of its indexes, and what the values move is the rows the predicate keeps:
 *   - equalities whose most common value keeps fewer than BIND_WATCH_ROW_FLOOR rows never leave the range where two
 *     fingerprints are taken as the same (bind_fingerprint_distance ()): the statement would check its values for a
 *     second plan it cannot get;
 *   - without an index on the column, the table is scanned whatever the values are, unless another index gives the
 *     rows in an order the statement asks for: whether that saves more than the scan does depends on the rows kept.
 * An answer of true for a predicate that moves nothing only widens the watch. */
static bool
bind_target_moves_single_table_plan (PARSER_CONTEXT *parser, PT_NODE *statement, const bind_target_ctx *ctx,
				     const bind_target_term *term)
{
  hist::HistogramReader reader;
  const char *class_name;
  DB_OBJECT *classop;
  SM_CLASS_CONSTRAINT *c;

  if (term->all_equality && histogram_init_reader_from_lhs (term->name, reader))
    {
      double max_freq = 0.0;
      std::uint32_t i;

      for (i = 0; i < reader.mcv_count (); i++)
	{
	  max_freq = MAX (max_freq, reader.mcv_freq (i));
	}
      if (max_freq * static_cast<double> (reader.total_rows ()) * term->values < BIND_WATCH_ROW_FLOOR)
	{
	  return false;
	}
    }

  if (ctx->ordered)
    {
      return true;
    }
  class_name = histogram_spec_class_name (parser, statement, term->name);
  classop = (class_name != NULL) ? db_find_class (class_name) : NULL;
  if (classop == NULL)
    {
      er_clear ();
      return true;
    }
  for (c = sm_class_constraints (classop); c != NULL; c = c->next)
    {
      SM_ATTRIBUTE **att;

      if (!SM_IS_CONSTRAINT_INDEX_FAMILY (c->type) || c->attributes == NULL)
	{
	  continue;
	}
      for (att = c->attributes; *att != NULL; att++)
	{
	  if (term->name->info.name.original != NULL
	      && intl_identifier_casecmp (term->name->info.name.original, (*att)->header.name) == 0)
	    {
	      return true;
	    }
	}
    }
  return false;
}

bool
histogram_bind_watch_candidate (PARSER_CONTEXT *parser, PT_NODE *statement)
{
  bind_target_ctx ctx;
  bool found = false;
  int i;

  /* judged whether or not this session has the feature on: the flag lives in the cached plan,
   * which every session shares, and a plan compiled by a session with plan_cache_bind_variants=0
   * would otherwise leave the query out for the sessions that have it on. Whether to act on the
   * flag is decided at execution (db_bind_variant_mode). */
  if (parser == NULL || statement == NULL || parser->host_var_count <= 0)
    {
      return false;
    }
  ctx.parser = parser;
  ctx.specs = 0;
  ctx.ordered = false;
  ctx.terms = 0;

  /* the MCV test below reads the column's histogram; give the probes the statement so a column
   * the optimizer did not annotate still resolves through the class cache */
  bind_fp_active_parser = parser;
  bind_fp_active_statement = statement;

  (void) parser_walk_tree (parser, statement, bind_target_walk, &ctx, NULL, NULL);

  /* the specs are counted over the whole statement, subqueries included: an IN or EXISTS subquery is usually
   * rewritten into a join, and a correlated one runs once per outer row (a server-side UPDATE or DELETE has a
   * single target table and reaches the others only that way). A join is watched for any column with most-common
   * values: its error multiplies at every probe. A statement over one table is watched only where the values can
   * choose between two ways to read it (bind_target_moves_single_table_plan ()): a plan of a rare value reads most
   * of the table through the index for a common one, many times the cost of a scan (CBRD-29324). */
  for (i = 0; i < ctx.terms && ctx.specs > 0 && !found; i++)
    {
      /* without most-common values the estimate does not move with the value, so watching the
       * column would cost without ever finding anything */
      if (!ctx.term[i].has_mcv)
	{
	  continue;
	}
      /* heuristics: a failed class lookup answers "moves the plan" and "not pinned", which only widens the watch */
      er_stack_push ();
      found = (ctx.specs > 1 || bind_target_moves_single_table_plan (parser, statement, &ctx, &ctx.term[i]))
	      && !bind_target_spec_is_unique_pinned (parser, statement, &ctx, ctx.term[i].spec_id);
      er_stack_pop ();
    }

  bind_fp_active_parser = NULL;
  bind_fp_active_statement = NULL;
  return found;
}

/*===========================================================================*/
/* dump_histogram */

/*
+------------------ HISTOGRAM ------------------+
| column : age (int)                            |
| rows   : 100000   sample : 10000 (10.0%)      |
| pages  : 120 / 500                            |
| buckets: 16        nulls  : 123               |
+------------------------------------------------+
#00 [-inf,  10] rows=  1234(0.012) ndv=10  cum=0.012

*/

/*===========================================================================*/
#define HIST_DUMP_WIDTH 47  /* inner width of the histogram */

int
dump_histogram (MOP classop, const char *attr_name, DB_TYPE attr_type, bool detailed, int error,
		FILE *f)
{
  char line[HIST_DUMP_WIDTH + 1];
  SM_CLASS *class_ = NULL;
  const char *col_name = attr_name;
  const char *type_name = db_get_type_name (attr_type);
  DB_VALUE histogram_value, null_frequency_value;
  DB_OBJECT *histogram_obj = NULL;
  int histogram_total_length = 0;

  /* db_get () does not touch the output on its error paths; clearing uninitialized stack
   * garbage below would free a wild pointer */
  db_make_null (&histogram_value);
  db_make_null (&null_frequency_value);

  double null_frequency = 0.0;
  if (error != NO_ERROR)
    {
      snprintf (line, sizeof (line), "ERROR: Failed to dump histogram column: %s", attr_name);

      if (error == ER_OBJ_INVALID_ARGUMENTS)
	{
	  snprintf (line, sizeof (line), "TYPE NOT SUPPORTED FOR HISTOGRAM: %s", attr_name);
	}

      fprintf (f, "| %-47s|\n", line);
      fprintf (f, "+------------------------------------------------+\n");
      return NO_ERROR;
    }

  class_ = sm_get_class_with_statistics (classop);
  if (class_ == NULL)
    {
      /* nothing to print, but an ended transaction must reach the caller: the class may be decached */
      int fetch_error = er_errid ();

      if (er_stmt_fail_is_tran_ended ())
	{
	  return er_stmt_fail_raise ();
	}
      return (ER_IS_SERVER_DOWN_ERROR (fetch_error) || ER_IS_ABORTED_DUE_TO_DEADLOCK (fetch_error)) ? fetch_error :
	     NO_ERROR;
    }

  error = db_get_histogram (classop, attr_name, &histogram_obj);
  if (error != NO_ERROR)
    {
      return ER_FAILED;
    }

  if (histogram_obj == NULL)
    {
      return NO_ERROR;
    }

  /* get histgoram */
  error = db_get (histogram_obj, "histogram_values", &histogram_value);
  if (error != NO_ERROR)
    {
      db_value_clear (&histogram_value);
      return ER_FAILED;
    }

  /* get histgoram */
  error = db_get (histogram_obj, "null_frequency", &null_frequency_value);
  if (error != NO_ERROR)
    {
      db_value_clear (&null_frequency_value);
      db_value_clear (&histogram_value);
      return ER_FAILED;
    }

  if (db_value_is_null (&null_frequency_value))
    {
      null_frequency = 0.0;
    }
  else
    {
      null_frequency = db_get_double (&null_frequency_value);
    }

  const char *histogram_blob_ptr = db_get_bit (&histogram_value, &histogram_total_length);
  if (histogram_blob_ptr == NULL || histogram_total_length <= 0)
    {
      db_value_clear (&histogram_value);
      db_value_clear (&null_frequency_value);
      return ER_FAILED;
    }

  /* need length of histogram_blob_ptr */
  std::string_view histogram_blob (histogram_blob_ptr, static_cast<std::size_t> (histogram_total_length / 8));

  hist::HistogramReader histogram_reader;
  error = histogram_reader.reset (histogram_blob);
  if (error != NO_ERROR)
    {
      db_value_clear (&histogram_value);
      db_value_clear (&null_frequency_value);
      return ER_FAILED;
    }

  /* top border */
  fputs ("+------------------ HISTOGRAM -------------------+\n", f);

  /* column line */
  snprintf (line, sizeof (line), " column : %s (%s)", col_name, type_name);
  fprintf (f, "| %-47s|\n", line);

  /* rows line */
  if (class_->stats == NULL || class_->stats->heap_num_objects <= 0 || class_->stats->heap_num_pages <= 0)
    {
      snprintf (line, sizeof (line), "Empty histogram for column: %s", attr_name);
      fprintf (f, "| %-47s|\n", line);
      fprintf (f, "+------------------------------------------------+\n");
      db_value_clear (&histogram_value);
      db_value_clear (&null_frequency_value);
      return NO_ERROR;
    }

  snprintf (line, sizeof (line), " rows   : %d ", static_cast<int> (histogram_reader.total_rows ()));
  fprintf (f, "| %-47s|\n", line);

  snprintf (line, sizeof (line), " null frequency : %.3f", null_frequency);
  fprintf (f, "| %-47s|\n", line);

  snprintf (line, sizeof (line),
	    " mcv : %d   buckets : %d",
	    static_cast<int> (histogram_reader.mcv_count()),
	    static_cast<int> (histogram_reader.bucket_count()));
  fprintf (f, "| %-47s|\n", line);

  /* bottom border */
  fputs ("+------------------------------------------------+\n", f);

  if (detailed)
    {
      const double total_rows = static_cast<double> (histogram_reader.total_rows ());

      /* MCV section (population frequency over all rows) */
      const int mcv_cnt = static_cast<int> (histogram_reader.mcv_count ());
      for (int i = 0; i < mcv_cnt; i++)
	{
	  const std::string v = histogram_reader.mcv_hi_dump_with_type (i, attr_type);
	  const double freq = histogram_reader.mcv_freq (i);
	  std::fprintf (f, "MCV#%02d [%s] freq=%.5f\n", i, v.c_str (), freq);
	}

      /* equi-depth histogram buckets (non-MCV) */
      const int bucket_cnt = static_cast<int> (histogram_reader.bucket_count ());
      for (int i = 0; i < bucket_cnt; i++)
	{
	  const int rows = static_cast<int> (histogram_reader.bucket_rows (i));
	  const double sel =
		  (total_rows > 0.0 ? static_cast<double> (rows) / total_rows : 0.0);
	  const std::int32_t ndv =
		  static_cast<std::int32_t> (histogram_reader.bucket_approx_ndv (i));
	  const double cum_sel =
		  (total_rows > 0.0
		   ? static_cast<double> (histogram_reader.bucket_cumulative (i)) / total_rows
		   : 0.0);
	  std::string hi = histogram_reader.bucket_hi_dump_with_type (i, attr_type);
	  if (i == 0)
	    {
	      std::fprintf (f, "#%02d (-inf, %s] rows=%d(%.3f) ndv=%d  cum=%.3f\n",
			    i, hi.c_str (), rows, sel, ndv, cum_sel);
	    }
	  else
	    {
	      std::string lo = histogram_reader.bucket_hi_dump_with_type (i - 1, attr_type);
	      std::fprintf (f, "#%02d (%s, %s] rows=%d(%.3f) ndv=%d  cum=%.3f\n",
			    i, lo.c_str (), hi.c_str (), rows, sel, ndv, cum_sel);
	    }
	}
    }
  db_value_clear (&histogram_value);
  db_value_clear (&null_frequency_value);

  return NO_ERROR;
}
/*
 * histogram_info_dump () - csql ";info histogram" handler: dump the stored histogram(s)
 *			    of a class (every histogrammable column, or one given column)
 *			    in the detailed format (MCVs, bucket boundaries)
 *   return: NO_ERROR or error code
 *   class_name(in): class to inspect
 *   attr_name(in): optional column name; NULL means all histogrammable columns
 *   fpp(in): output stream
 */
int
histogram_info_dump (const char *class_name, const char *attr_name, FILE *fpp)
{
  DB_OBJECT *classop;
  int error = NO_ERROR;

  if (class_name == NULL || fpp == NULL)
    {
      return ER_OBJ_INVALID_ARGUMENTS;
    }

  classop = db_find_class (class_name);
  if (classop == NULL)
    {
      assert (er_errid () != NO_ERROR);
      fprintf (fpp, "\nERROR: %s\n", er_msg ());
      return er_errid ();
    }

  if (attr_name != NULL)
    {
      DB_ATTRIBUTE *att = db_get_attribute (classop, attr_name);

      if (att == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  fprintf (fpp, "\nERROR: %s\n", er_msg ());
	  return er_errid ();
	}

      return dump_histogram (classop, attr_name, db_attribute_type (att), true, NO_ERROR, fpp);
    }

  for (DB_ATTRIBUTE *att = db_get_attributes (classop); att != NULL; att = db_attribute_next (att))
    {
      DB_TYPE attr_type = db_attribute_type (att);

      if (!is_histogrammable_type (attr_type))
	{
	  continue;
	}

      error = dump_histogram (classop, db_attribute_name (att), attr_type, true, NO_ERROR, fpp);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  return error;
}
