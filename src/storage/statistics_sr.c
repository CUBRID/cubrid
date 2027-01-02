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
 * statistics_sr.c - statistics manager (server)
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <string.h>
#include <math.h>

#include "statistics_sr.h"

#include "btree.h"
#include "heap_file.h"
#include "histogram_sampler_sr.hpp"
#include "boot_sr.h"
#include "log_impl.h"
#include "mvcc.h"
#include "partition_sr.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "thread_entry.hpp"
#include "system_parameter.h"
#include "xserver_interface.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define SQUARE(n) ((n)*(n))

/* Used by the "stats_update_all_statistics" routine to create the list of all
   classes from the extensible hashing directory used by the catalog manager. */
typedef struct class_id_list CLASS_ID_LIST;
struct class_id_list
{
  OID class_id;
  CLASS_ID_LIST *next;
};

typedef struct partition_stats_acumulator PARTITION_STATS_ACUMULATOR;
struct partition_stats_acumulator
{
  double leafs;			/* number of leaf pages including overflow pages */
  double pages;			/* number of total pages */
  double height;		/* the height of the B+tree */
  double keys;			/* number of keys */
  int pkeys_size;		/* pkeys array size */
  double *pkeys;		/* partial keys info for example: index (a, b, ..., x) pkeys[0] -> # of {a} pkeys[1] ->
				 * # of {a, b} ... pkeys[pkeys_size-1] -> # of {a, b, ..., x} */
};

#if defined(ENABLE_UNUSED_FUNCTION)
static int stats_compare_data (DB_DATA * data1, DB_DATA * data2, DB_TYPE type);
static int stats_compare_date (DB_DATE * date1, DB_DATE * date2);
static int stats_compare_time (DB_TIME * time1, DB_TIME * time2);
static int stats_compare_utime (DB_UTIME * utime1, DB_UTIME * utime2);
static int stats_compare_datetime (DB_DATETIME * datetime1_p, DB_DATETIME * datetime2_p);
static int stats_compare_money (DB_MONETARY * mn1, DB_MONETARY * mn2);
#endif
static INT64 stats_double_to_int64 (double value);
static unsigned int stats_get_next_time_stamp (unsigned int last);
static unsigned int stats_get_visible_time_stamp (THREAD_ENTRY * thread_p, const OID * class_id_p,
						  unsigned int time_stamp);
static int stats_update_partitioned_statistics (THREAD_ENTRY * thread_p, OID * class_oid, OID * partitions, int count,
						bool with_fullscan, CLASS_ATTR_NDV * class_attr_ndv);
static bool stats_get_provided_partition_ndv (const CLASS_ATTR_NDV * class_attr_ndv, const OID * partition_oid,
					      CLASS_ATTR_NDV * part_attr_ndv);
static int stats_update_statistics_internal (THREAD_ENTRY * thread_p, OID * class_id_p, bool with_fullscan,
					     CLASS_ATTR_NDV * class_attr_ndv, STATS_NDV_SKETCH_SET ** out_ndv_sketches);

/*
 * stats_double_to_int64 () - store a partition accumulator (double) into an INT64 statistic
 *   return: the value saturated to [0, DB_BIGINT_MAX]
 *   value(in): accumulated count
 *
 * Note: converting a double outside the target range to an integer is undefined behaviour,
 *       so saturate instead of casting blindly. (CBRD-27140)
 */
static INT64
stats_double_to_int64 (double value)
{
  if (value <= 0.0)
    {
      return 0;
    }
  if (value >= (double) DB_BIGINT_MAX)
    {
      return DB_BIGINT_MAX;
    }
  return (INT64) value;
}

/*
 * xstats_update_statistics () -  Updates the statistics for the objects
 *                                of a given class
 *   return:
 *   class_id(in): Identifier of the class
 *   with_fullscan(in): true iff WITH FULLSCAN
 */
int
xstats_update_statistics (THREAD_ENTRY * thread_p, OID * class_id_p, bool with_fullscan,
			  CLASS_ATTR_NDV * class_attr_ndv)
{
  return stats_update_statistics_internal (thread_p, class_id_p, with_fullscan, class_attr_ndv, NULL);
}

/*
 * stats_update_statistics_internal () -  Updates the statistics for the objects
 *                                        of a given class
 *   return:
 *   class_id(in): Identifier of the class
 *   with_fullscan(in): true iff WITH FULLSCAN
 *   out_ndv_sketches(out): when non-NULL, receives the per-column HLL sketches behind the class's
 *                          freshly computed NDVs (NULL when the class is partitioned or the NDV
 *                          scan was skipped). Used by stats_update_partitioned_statistics () to
 *                          merge partition sketches into the parent's global NDV. Caller frees
 *                          with stats_ndv_sketch_set_free ().
 *
 * Note: It first retrieves the whole catalog information about this class,
 *       including all possible forms of disk representations for the instance
 *       objects. Then, it performs a complete pass on the heap file of the
 *       class, reading in all of the instance objects one by one and
 *       calculating the ranges of numeric attribute values (ie. min. & max.
 *       values for each numeric attribute).
 *
 *       During this pass on the heap file, these values are maintained
 *       separately for objects with the same representation. Each minimum and
 *       maximum value is initialized when the first instance of the class
 *       with the corresponding representation is encountered. These values are
 *       continually updated as attribute values exceeding the known range are
 *       encountered. At the end of this pass, these individual ranges for
 *       each representation are uniformed in the last (the current)
 *       representation, building the global range values for the attributes
 *       of the class. Then, the btree statistical information is obtained for
 *       each attribute that is indexed and stored in this final representation
 *       structure. Finally, a new timestamp is obtained for these class
 *       statistics and they are stored to disk within the catalog structure
 *       for the last class representation.
 */
static int
stats_update_statistics_internal (THREAD_ENTRY * thread_p, OID * class_id_p, bool with_fullscan,
				  CLASS_ATTR_NDV * class_attr_ndv, STATS_NDV_SKETCH_SET ** out_ndv_sketches)
{
  CLS_INFO *cls_info_p = NULL;
  REPR_ID repr_id;
  DISK_REPR *disk_repr_p = NULL;
  DISK_ATTR *disk_attr_p = NULL;
  BTREE_STATS *btree_stats_p = NULL;
  OID dir_oid;
  int npages, estimated_nobjs;
  char *class_name = NULL;
  int i, j;
  OID *partitions = NULL;
  int count = 0, error_code = NO_ERROR;
  int lk_grant_code = 0;
  CATALOG_ACCESS_INFO catalog_access_info = CATALOG_ACCESS_INFO_INITIALIZER;
  ATTR_ID *rs_ndv_attr_ids = NULL;
  DB_TYPE *rs_ndv_attr_types = NULL;
  INT64 *rs_ndv_values = NULL;
  INT64 rs_total_rows = 0;
  int rs_n_attrs = 0;

  thread_p->push_resource_tracks ();

  OID_SET_NULL (&dir_oid);

  if (out_ndv_sketches != NULL)
    {
      *out_ndv_sketches = NULL;
    }

  if (heap_get_class_name (thread_p, class_id_p, &class_name) != NO_ERROR || class_name == NULL)
    {
      /* something wrong. give up. */
      ASSERT_ERROR_AND_SET (error_code);
      thread_p->pop_resource_tracks ();

      return error_code;
    }

  /* before go further, we should get the lock to disable updating schema */
  lk_grant_code = lock_object (thread_p, class_id_p, oid_Root_class_oid, SCH_S_LOCK, LK_COND_LOCK);
  if (lk_grant_code != LK_GRANTED)
    {
      error_code = ER_UPDATE_STAT_CANNOT_GET_LOCK;
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, error_code, 1, class_name ? class_name : "*UNKNOWN-CLASS*");

      goto error;
    }

  if (catalog_get_dir_oid_from_cache (thread_p, class_id_p, &dir_oid) != NO_ERROR)
    {
      goto error;
    }

  catalog_access_info.class_oid = class_id_p;
  catalog_access_info.dir_oid = &dir_oid;
  catalog_access_info.class_name = class_name;
  error_code = catalog_start_access_with_dir_oid (thread_p, &catalog_access_info, S_LOCK);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  cls_info_p = catalog_get_class_info (thread_p, class_id_p, &catalog_access_info);
  if (cls_info_p == NULL)
    {
      goto error;
    }

  (void) catalog_end_access_with_dir_oid (thread_p, &catalog_access_info, NO_ERROR);

  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_LOG_STARTED_TO_UPDATE_STATISTICS, 4,
	  class_name ? class_name : "*UNKNOWN-CLASS*", class_id_p->volid, class_id_p->pageid, class_id_p->slotid);

  /* if class information was not obtained */
  if (cls_info_p->ci_hfid.vfid.fileid < 0 || cls_info_p->ci_hfid.vfid.volid < 0)
    {
      /* The class does not have a heap file (i.e. it has no instances); so no statistics can be obtained for this
       * class; just set to 0 and return. */

      cls_info_p->ci_tot_pages = 0;
      cls_info_p->ci_tot_objects = 0;

      error_code = catalog_start_access_with_dir_oid (thread_p, &catalog_access_info, X_LOCK);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}

      error_code = catalog_add_class_info (thread_p, class_id_p, cls_info_p, &catalog_access_info);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}

      goto end;
    }

  error_code = partition_get_partition_oids (thread_p, class_id_p, &partitions, &count);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  if (count != 0)
    {
      /* Update statistics for all partitions and the partitioned class */
      assert (partitions != NULL);
      catalog_free_class_info_and_init (cls_info_p);
      error_code =
	stats_update_partitioned_statistics (thread_p, class_id_p, partitions, count, with_fullscan, class_attr_ndv);
      db_private_free (thread_p, partitions);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}

      goto end;
    }

  error_code = catalog_start_access_with_dir_oid (thread_p, &catalog_access_info, S_LOCK);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  if (catalog_get_last_representation_id (thread_p, class_id_p, &repr_id) != NO_ERROR)
    {
      goto error;
    }

  disk_repr_p = catalog_get_representation (thread_p, class_id_p, repr_id, &catalog_access_info);
  if (disk_repr_p == NULL)
    {
      goto error;
    }
  (void) catalog_end_access_with_dir_oid (thread_p, &catalog_access_info, NO_ERROR);

  npages = estimated_nobjs = 0;

  /* do not use estimated npages, get correct info */
  if (heap_get_num_data_pages (thread_p, &cls_info_p->ci_hfid, &npages) != NO_ERROR)
    {
      goto error;
    }
  assert (npages > 0);
  cls_info_p->ci_tot_pages = MAX (npages, 0);

  /* NDV collection. Normally one dedicated full heap scan with per-column reservoirs
   * (CBRD-26667), which also yields the exact row count. BUT when the caller supplies NDV
   * (class_attr_ndv->attr_cnt > 0) -- e.g. the histogram full scan already computed it from the
   * same reservoir sample -- reuse it and skip this second scan entirely. */
  rs_n_attrs = disk_repr_p->n_fixed + disk_repr_p->n_variable;
  if (rs_n_attrs > 0)
    {
      int rs_i;
      bool use_provided_ndv = (class_attr_ndv != NULL && class_attr_ndv->attr_cnt > 0);

      rs_ndv_attr_ids = (ATTR_ID *) db_private_alloc (thread_p, rs_n_attrs * sizeof (ATTR_ID));
      rs_ndv_attr_types = (DB_TYPE *) db_private_alloc (thread_p, rs_n_attrs * sizeof (DB_TYPE));
      rs_ndv_values = (INT64 *) db_private_alloc (thread_p, rs_n_attrs * sizeof (INT64));
      if (rs_ndv_attr_ids == NULL || rs_ndv_attr_types == NULL || rs_ndv_values == NULL)
	{
	  goto error;
	}
      for (rs_i = 0; rs_i < rs_n_attrs; rs_i++)
	{
	  DISK_ATTR *rs_attr;
	  if (rs_i < disk_repr_p->n_fixed)
	    {
	      rs_attr = disk_repr_p->fixed + rs_i;
	    }
	  else
	    {
	      rs_attr = disk_repr_p->variable + (rs_i - disk_repr_p->n_fixed);
	    }
	  rs_ndv_attr_ids[rs_i] = rs_attr->id;
	  rs_ndv_attr_types[rs_i] = (DB_TYPE) rs_attr->type;
	  rs_ndv_values[rs_i] = -1;
	}

      if (use_provided_ndv)
	{
	  /* reuse caller-provided NDV (histogram scan); map (id -> ndv) onto our attr order */
	  int pj;
	  for (pj = 0; pj < class_attr_ndv->attr_cnt; pj++)
	    {
	      for (rs_i = 0; rs_i < rs_n_attrs; rs_i++)
		{
		  if (rs_ndv_attr_ids[rs_i] == class_attr_ndv->attr_ndv[pj].id)
		    {
		      rs_ndv_values[rs_i] = class_attr_ndv->attr_ndv[pj].ndv;
		      break;
		    }
		}
	    }
	  /* The provided NDV may cover only a subset of columns (the histogram path skips columns it
	   * cannot sample). A column left unmeasured (-1) here would keep its stale optimizer NDV, so
	   * fall back to the dedicated full-scan collector below unless every MEASURABLE column is
	   * covered. Columns of unsupported types (ENUM, JSON, SET, ...) stay -1 on the dedicated
	   * scan too, so treating them as uncovered would force a second full scan that gains
	   * nothing -- and would store statistics from a different moment than the histograms. */
	  for (rs_i = 0; rs_i < rs_n_attrs; rs_i++)
	    {
	      if (rs_ndv_values[rs_i] < 0 && xstats_ndv_type_is_supported (rs_ndv_attr_types[rs_i]))
		{
		  use_provided_ndv = false;
		  break;
		}
	    }
	}

      if (use_provided_ndv)
	{
	  /* the row count rides along with the provided NDV: the scan that counted the one counted the other, so 0 is a
	   * table without rows, not a missing count. A scan that samples pages (statistics_sampling_threshold_pages)
	   * counts 0 also when no page it read has a visible row. */
	  rs_total_rows = class_attr_ndv->total_rows;
	  cls_info_p->ci_tot_objects = rs_total_rows;
	}
      else
	{
	  if (xstats_collect_ndv_by_fullscan_reservoir (thread_p, class_id_p, &(cls_info_p->ci_hfid), rs_ndv_attr_ids,
							rs_ndv_attr_types, rs_n_attrs, with_fullscan, rs_ndv_values,
							&rs_total_rows, out_ndv_sketches) != NO_ERROR)
	    {
	      goto error;
	    }
	  cls_info_p->ci_tot_objects = rs_total_rows;
	}
    }

  /* update the index statistics for each attribute */

  for (i = 0; i < disk_repr_p->n_fixed + disk_repr_p->n_variable; i++)
    {
      if (i < disk_repr_p->n_fixed)
	{
	  disk_attr_p = disk_repr_p->fixed + i;
	}
      else
	{
	  disk_attr_p = disk_repr_p->variable + (i - disk_repr_p->n_fixed);
	}

      for (j = 0, btree_stats_p = disk_attr_p->bt_stats; j < disk_attr_p->n_btstats; j++, btree_stats_p++)
	{
	  assert_release (!BTID_IS_NULL (&btree_stats_p->btid));
	  assert_release (btree_stats_p->pkeys_size > 0);
	  assert_release (btree_stats_p->pkeys_size <= BTREE_STATS_PKEYS_NUM);

	  if (btree_get_stats (thread_p, btree_stats_p, with_fullscan) != NO_ERROR)
	    {
	      goto error;
	    }

	  assert_release (btree_stats_p->keys >= 0);
	}			/* for (j = 0; ...) */

      /* put ndv of columns */
      for (int k = 0; k < rs_n_attrs; k++)
	{
	  if (disk_attr_p->id == rs_ndv_attr_ids[k])
	    {
	      if (rs_ndv_values[k] >= 0)
		{
		  /* dedicated full-scan reservoir estimate; -1 = unsupported type, keep as-is */
		  disk_attr_p->ndv = rs_ndv_values[k];
		}
	      break;
	    }
	}
    }				/* for (i = 0; ...) */

  error_code = catalog_start_access_with_dir_oid (thread_p, &catalog_access_info, X_LOCK);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  /* replace the current disk representation structure/information in the catalog with the newly computed statistics */
  assert (!OID_ISNULL (&(cls_info_p->ci_rep_dir)));
  error_code =
    catalog_add_representation (thread_p, class_id_p, repr_id, disk_repr_p, &(cls_info_p->ci_rep_dir),
				&catalog_access_info);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  cls_info_p->ci_time_stamp = stats_get_next_time_stamp (cls_info_p->ci_time_stamp);
  cls_info_p->ci_stats_strategy = with_fullscan ? CLS_STATS_FULLSCAN : CLS_STATS_SAMPLING;

  error_code = catalog_add_class_info (thread_p, class_id_p, cls_info_p, &catalog_access_info);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  (void) catalog_end_access_with_dir_oid (thread_p, &catalog_access_info, error_code);

end:

  (void) catalog_end_access_with_dir_oid (thread_p, &catalog_access_info, error_code);

  lock_unlock_object (thread_p, class_id_p, oid_Root_class_oid, SCH_S_LOCK, false);

  if (rs_ndv_attr_ids != NULL)
    {
      db_private_free_and_init (thread_p, rs_ndv_attr_ids);
    }
  if (rs_ndv_attr_types != NULL)
    {
      db_private_free_and_init (thread_p, rs_ndv_attr_types);
    }
  if (rs_ndv_values != NULL)
    {
      db_private_free_and_init (thread_p, rs_ndv_values);
    }

  if (disk_repr_p)
    {
      catalog_free_representation_and_init (disk_repr_p);
    }

  if (cls_info_p)
    {
      catalog_free_class_info_and_init (cls_info_p);
    }

  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_LOG_FINISHED_TO_UPDATE_STATISTICS, 5,
	  class_name ? class_name : "*UNKNOWN-CLASS*", class_id_p->volid, class_id_p->pageid, class_id_p->slotid,
	  error_code);

  if (class_name)
    {
      free_and_init (class_name);
    }

  thread_p->pop_resource_tracks ();

  return error_code;

error:

  if (error_code == NO_ERROR && (error_code = er_errid ()) == NO_ERROR)
    {
      error_code = ER_FAILED;
    }
  goto end;
}

/*
 * stats_is_uncollected_index () - was the index made after the last statistics of its class?
 *   return: true for an index whose statistics are still the zeros of a new index in the catalog
 *   cls_rep(in): representation of the class
 *   btree_stats_p(in): statistics of the index
 *
 * Note: an index that was read has 1 page at least, an empty one too. An index that is being built online is not one: its
 *	 keys are not all there, and the change of the class that ends the build comes here again.
 */
static bool
stats_is_uncollected_index (OR_CLASSREP * cls_rep, const BTREE_STATS * btree_stats_p)
{
  int i;

  if (btree_stats_p->pages > 0 || BTID_IS_NULL (&btree_stats_p->btid))
    {
      return false;
    }
  for (i = 0; i < cls_rep->n_indexes; i++)
    {
      if (BTID_IS_EQUAL (&cls_rep->indexes[i].btid, &btree_stats_p->btid))
	{
	  return cls_rep->indexes[i].index_status != OR_ONLINE_INDEX_BUILDING_IN_PROGRESS;
	}
    }
  return false;
}

/*
 * stats_add_partition_index () - add the statistics of an index of a partition to those of the partitioned class
 *   return: void
 *   btree_stats_p(in/out): statistics of the index of the partitioned class; its height is a sum until the caller has
 *			    added every partition
 *   part_stats_p(in): statistics of the index of the partition
 */
static void
stats_add_partition_index (BTREE_STATS * btree_stats_p, const BTREE_STATS * part_stats_p)
{
  int i;

  btree_stats_p->leafs += part_stats_p->leafs;
  btree_stats_p->pages += part_stats_p->pages;
  btree_stats_p->height += part_stats_p->height;
  btree_stats_p->keys += part_stats_p->keys;
  for (i = 0; i < btree_stats_p->pkeys_size && i < part_stats_p->pkeys_size; i++)
    {
      btree_stats_p->pkeys[i] += part_stats_p->pkeys[i];
    }
}

/*
 * stats_get_last_representation () - get the class information and the last representation of a class from the catalog
 *   return: NO_ERROR or error code
 *   class_id_p(in): class identifier
 *   cls_info_p(out): class information, to free with catalog_free_class_info ()
 *   repr_id_p(out): identifier of the representation
 *   disk_repr_p(out): representation, to free with catalog_free_representation ()
 */
static int
stats_get_last_representation (THREAD_ENTRY * thread_p, OID * class_id_p, CLS_INFO ** cls_info_p, REPR_ID * repr_id_p,
			       DISK_REPR ** disk_repr_p)
{
  CATALOG_ACCESS_INFO catalog_access_info = CATALOG_ACCESS_INFO_INITIALIZER;
  OID dir_oid;
  int error = NO_ERROR;

  error = catalog_get_dir_oid_from_cache (thread_p, class_id_p, &dir_oid);
  if (error != NO_ERROR)
    {
      return error;
    }
  catalog_access_info.class_oid = class_id_p;
  catalog_access_info.dir_oid = &dir_oid;
  error = catalog_start_access_with_dir_oid (thread_p, &catalog_access_info, S_LOCK);
  if (error != NO_ERROR)
    {
      return error;
    }

  *cls_info_p = catalog_get_class_info (thread_p, class_id_p, &catalog_access_info);
  if (*cls_info_p == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      goto end;
    }
  error = catalog_get_last_representation_id (thread_p, class_id_p, repr_id_p);
  if (error != NO_ERROR)
    {
      goto end;
    }
  *disk_repr_p = catalog_get_representation (thread_p, class_id_p, *repr_id_p, &catalog_access_info);
  if (*disk_repr_p == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }

end:
  (void) catalog_end_access_with_dir_oid (thread_p, &catalog_access_info, error);
  return error;
}

/*
 * xstats_update_new_index_statistics () - collect the statistics of the indexes that were made after the last statistics
 *					   of the class
 *   return: NO_ERROR or error code
 *   class_id_p(in): identifier of the class, whose schema this transaction has changed
 *
 * Note: only these indexes change. The rows, the columns and the other indexes of the class keep the statistics of the
 *	 last UPDATE STATISTICS, so the plans that do not use the new index stay as they are (CBRD-24502). A class without
 *	 statistics gets none for its new index either.
 *	 The partitions come first (the caller does them before the partitioned class): the index of the partitioned class
 *	 holds no key, and its statistics are the sums of those of its partitions
 *	 (stats_update_partitioned_statistics ()).
 */
int
xstats_update_new_index_statistics (THREAD_ENTRY * thread_p, OID * class_id_p)
{
  CLS_INFO *cls_info_p = NULL, *part_info_p = NULL;
  DISK_REPR *disk_repr_p = NULL, *part_repr_p = NULL;
  OR_CLASSREP *cls_rep = NULL, *part_rep = NULL;
  OID *partitions = NULL;
  OID dir_oid;
  CATALOG_ACCESS_INFO catalog_access_info = CATALOG_ACCESS_INFO_INITIALIZER;
  REPR_ID repr_id = NULL_REPRID, part_repr_id = NULL_REPRID;
  int cls_idx_cache = 0, part_idx_cache = 0;
  int count = 0, n_attrs, n_new = 0, i, j, k;
  int error = NO_ERROR;

  thread_p->push_resource_tracks ();

  error = stats_get_last_representation (thread_p, class_id_p, &cls_info_p, &repr_id, &disk_repr_p);
  if (error != NO_ERROR || cls_info_p->ci_time_stamp == 0)
    {
      goto end;
    }
  cls_rep = heap_classrepr_get (thread_p, class_id_p, NULL, NULL_REPRID, &cls_idx_cache);
  if (cls_rep == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      goto end;
    }
  error = partition_get_partition_oids (thread_p, class_id_p, &partitions, &count);
  if (error != NO_ERROR)
    {
      goto end;
    }

  n_attrs = disk_repr_p->n_fixed + disk_repr_p->n_variable;
  for (i = 0; i < n_attrs; i++)
    {
      DISK_ATTR *attr_p =
	(i < disk_repr_p->n_fixed) ? &disk_repr_p->fixed[i] : &disk_repr_p->variable[i - disk_repr_p->n_fixed];

      for (j = 0; j < attr_p->n_btstats; j++)
	{
	  BTREE_STATS *btree_stats_p = &attr_p->bt_stats[j];

	  if (!stats_is_uncollected_index (cls_rep, btree_stats_p))
	    {
	      continue;
	    }
	  if (count == 0)
	    {
	      error = btree_get_stats (thread_p, btree_stats_p, STATS_WITH_SAMPLING);
	      if (error != NO_ERROR)
		{
		  goto end;
		}
	      n_new++;
	      continue;
	    }

	  for (k = 0; k < count; k++)
	    {
	      DISK_ATTR *part_attr_p;
	      const BTREE_STATS *part_stats_p;
	      BTREE_STATS part_stats;

	      error =
		stats_get_last_representation (thread_p, &partitions[k], &part_info_p, &part_repr_id, &part_repr_p);
	      if (error != NO_ERROR)
		{
		  goto end;
		}
	      if (i >= part_repr_p->n_fixed + part_repr_p->n_variable)
		{
		  /* the change of the schema has not reached the partitions yet */
		  goto end;
		}
	      part_attr_p =
		(i < part_repr_p->n_fixed) ? &part_repr_p->fixed[i] : &part_repr_p->variable[i - part_repr_p->n_fixed];
	      if (part_attr_p->id != attr_p->id || part_attr_p->n_btstats != attr_p->n_btstats)
		{
		  goto end;
		}
	      part_rep = heap_classrepr_get (thread_p, &partitions[k], NULL, NULL_REPRID, &part_idx_cache);
	      if (part_rep == NULL)
		{
		  ASSERT_ERROR_AND_SET (error);
		  goto end;
		}
	      part_stats_p = stats_find_inherited_index_stats (cls_rep, part_rep, part_attr_p, &btree_stats_p->btid);
	      if (part_stats_p == NULL)
		{
		  ASSERT_ERROR_AND_SET (error);
		  goto end;
		}
	      part_stats = *part_stats_p;
	      if (part_stats.pages == 0)
		{
		  /* A partition made after the last statistics of the table (ALTER TABLE ... PARTITION BY, REORGANIZE PARTITION)
		   * has none, and its new index got none either. Its index is read for the sum only. */
		  if (!stats_is_uncollected_index (part_rep, &part_stats))
		    {
		      goto end;
		    }
		  error = btree_get_stats (thread_p, &part_stats, STATS_WITH_SAMPLING);
		  if (error != NO_ERROR)
		    {
		      goto end;
		    }
		}
	      stats_add_partition_index (btree_stats_p, &part_stats);

	      heap_classrepr_free_and_init (part_rep, &part_idx_cache);
	      catalog_free_representation_and_init (part_repr_p);
	      catalog_free_class_info_and_init (part_info_p);
	    }
	  btree_stats_p->height = (btree_stats_p->height + count - 1) / count;
	  n_new++;
	}
    }
  if (n_new == 0)
    {
      goto end;
    }

  error = catalog_get_dir_oid_from_cache (thread_p, class_id_p, &dir_oid);
  if (error != NO_ERROR)
    {
      goto end;
    }
  catalog_access_info.class_oid = class_id_p;
  catalog_access_info.dir_oid = &dir_oid;
  error = catalog_start_access_with_dir_oid (thread_p, &catalog_access_info, X_LOCK);
  if (error != NO_ERROR)
    {
      goto end;
    }
  error = catalog_add_representation (thread_p, class_id_p, repr_id, disk_repr_p, &(cls_info_p->ci_rep_dir),
				      &catalog_access_info);
  (void) catalog_end_access_with_dir_oid (thread_p, &catalog_access_info, error);

end:
  if (part_rep != NULL)
    {
      heap_classrepr_free_and_init (part_rep, &part_idx_cache);
    }
  if (part_repr_p != NULL)
    {
      catalog_free_representation_and_init (part_repr_p);
    }
  if (part_info_p != NULL)
    {
      catalog_free_class_info_and_init (part_info_p);
    }
  if (partitions != NULL)
    {
      db_private_free (thread_p, partitions);
    }
  if (cls_rep != NULL)
    {
      heap_classrepr_free_and_init (cls_rep, &cls_idx_cache);
    }
  if (disk_repr_p != NULL)
    {
      catalog_free_representation_and_init (disk_repr_p);
    }
  if (cls_info_p != NULL)
    {
      catalog_free_class_info_and_init (cls_info_p);
    }

  thread_p->pop_resource_tracks ();

  return error;
}

/*
 * xstats_get_statistics_from_server () - Retrieves the class statistics
 *   return: buffer contaning class statistics, or NULL on error
 *   class_id(in): Identifier of the class
 *   timestamp(in):
 *   length(in): Length of the buffer
 *
 * Note: This function retrieves the statistics for the given class from the
 *       catalog manager and stores them into a buffer. Note that since the
 *       statistics are kept on the current (last) representation structure of
 *       the catalog, only this structure is retrieved. Note further that
 *       since the statistics are used only on the client side they are not
 *       put into a structure here on the server side (not even temporarily),
 *       but stored into a buffer area to be transmitted to the client side.
 */
char *
xstats_get_statistics_from_server (THREAD_ENTRY * thread_p, OID * class_id_p, unsigned int time_stamp, int *length_p)
{
  CLS_INFO *cls_info_p;
  REPR_ID repr_id;
  DISK_REPR *disk_repr_p;
  DISK_ATTR *disk_attr_p;
  BTREE_STATS *btree_stats_p;
  OID dir_oid;
  int i, j, k, size, n_attrs, tot_n_btstats, tot_key_info_size;
  char *buf_p, *start_p;
  int key_size;
  int lk_grant_code;
  CATALOG_ACCESS_INFO catalog_access_info = CATALOG_ACCESS_INFO_INITIALIZER;

  /* init */
  cls_info_p = NULL;
  disk_repr_p = NULL;

  thread_p->push_resource_tracks ();

  *length_p = -1;

  /* the lock on class to avoid changes of representation from rollbacked UPDATE statistics */
  lk_grant_code = lock_object (thread_p, class_id_p, oid_Root_class_oid, SCH_S_LOCK, LK_UNCOND_LOCK);
  if (lk_grant_code != LK_GRANTED)
    {
      char *class_name = NULL;

      if (lk_grant_code != LK_NOTGRANTED_DUE_TIMEOUT && er_errid () != NO_ERROR)
	{
	  /* the statement of a deadlock victim or of an interrupt must end with the error of the lock manager */
	  goto exit_on_error;
	}

      if (heap_get_class_name (thread_p, class_id_p, &class_name) != NO_ERROR)
	{
	  /* ignore */
	  er_clear ();
	}

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_UPDATE_STAT_CANNOT_GET_LOCK, 1,
	      class_name ? class_name : "*UNKNOWN-CLASS*");

      if (class_name != NULL)
	{
	  free_and_init (class_name);
	}
      goto exit_on_error;
    }

  if (catalog_get_dir_oid_from_cache (thread_p, class_id_p, &dir_oid) != NO_ERROR)
    {
      goto exit_on_error;
    }

  catalog_access_info.class_oid = class_id_p;
  catalog_access_info.dir_oid = &dir_oid;
  if (catalog_start_access_with_dir_oid (thread_p, &catalog_access_info, S_LOCK) != NO_ERROR)
    {
      goto exit_on_error;
    }

  cls_info_p = catalog_get_class_info (thread_p, class_id_p, &catalog_access_info);
  if (cls_info_p == NULL)
    {
      goto exit_on_error;
    }

  if (time_stamp > 0 && time_stamp >= cls_info_p->ci_time_stamp)
    {
      *length_p = 0;
      goto exit_on_error;
    }

  if (catalog_get_last_representation_id (thread_p, class_id_p, &repr_id) != NO_ERROR)
    {
      goto exit_on_error;
    }

  disk_repr_p = catalog_get_representation (thread_p, class_id_p, repr_id, &catalog_access_info);
  if (disk_repr_p == NULL)
    {
      goto exit_on_error;
    }

  (void) catalog_end_access_with_dir_oid (thread_p, &catalog_access_info, NO_ERROR);

  lock_unlock_object (thread_p, class_id_p, oid_Root_class_oid, SCH_S_LOCK, false);
  lk_grant_code = LK_NOTGRANTED;

  n_attrs = disk_repr_p->n_fixed + disk_repr_p->n_variable;

  tot_n_btstats = tot_key_info_size = 0;
  for (i = 0; i < n_attrs; i++)
    {
      if (i < disk_repr_p->n_fixed)
	{
	  disk_attr_p = disk_repr_p->fixed + i;
	}
      else
	{
	  disk_attr_p = disk_repr_p->variable + (i - disk_repr_p->n_fixed);
	}

      tot_n_btstats += disk_attr_p->n_btstats;
      for (j = 0, btree_stats_p = disk_attr_p->bt_stats; j < disk_attr_p->n_btstats; j++, btree_stats_p++)
	{
	  tot_key_info_size += or_packed_domain_size (btree_stats_p->key_type, 0);
	  assert (btree_stats_p->pkeys_size <= BTREE_STATS_PKEYS_NUM);
	  tot_key_info_size += (btree_stats_p->pkeys_size * OR_INT64_SIZE);	/* pkeys[] */
	}
    }

  size = (OR_INT_SIZE		/* time_stamp of CLS_INFO */
	  + OR_INT64_SIZE	/* tot_objects of CLS_INFO */
	  + OR_INT_SIZE		/* tot_pages of CLS_INFO */
	  + OR_INT_SIZE		/* n_attrs from DISK_REPR */
	  + (OR_INT_SIZE	/* id of DISK_ATTR */
	     + OR_INT_SIZE	/* type of DISK_ATTR */
	     + OR_INT_SIZE	/* n_btstats of DISK_ATTR */
	     + OR_INT64_SIZE	/* Number of Distinct Values */
	  ) * n_attrs);		/* number of attributes */

  size += ((OR_BTID_ALIGNED_SIZE	/* btid of BTREE_STATS */
	    + OR_INT_SIZE	/* leafs of BTREE_STATS */
	    + OR_INT_SIZE	/* pages of BTREE_STATS */
	    + OR_INT_SIZE	/* height of BTREE_STATS */
	    + OR_INT64_SIZE	/* keys of BTREE_STATS */
	    + OR_INT_SIZE	/* does the BTREE_STATS correspond to a function index */
	   ) * tot_n_btstats);	/* total number of indexes */

  size += tot_key_info_size;	/* key_type, pkeys[] of BTREE_STATS */

  start_p = buf_p = (char *) malloc (size);
  if (buf_p == NULL)
    {
      goto exit_on_error;
    }
  memset (start_p, 0, size);

  OR_PUT_INT (buf_p, stats_get_visible_time_stamp (thread_p, class_id_p, cls_info_p->ci_time_stamp));
  buf_p += OR_INT_SIZE;

  assert (cls_info_p->ci_tot_objects >= 0);
  assert (cls_info_p->ci_tot_pages >= 0);

  /* use statistics info */
  OR_PUT_INT64 (buf_p, &cls_info_p->ci_tot_objects);	/* #objects */
  buf_p += OR_INT64_SIZE;

  OR_PUT_INT (buf_p, MAX (cls_info_p->ci_tot_pages, 1));	/* #pages */
  buf_p += OR_INT_SIZE;

  OR_PUT_INT (buf_p, n_attrs);
  buf_p += OR_INT_SIZE;

  /* put the statistics information of each attribute to the buffer */
  for (i = 0; i < n_attrs; i++)
    {
      if (i < disk_repr_p->n_fixed)
	{
	  disk_attr_p = disk_repr_p->fixed + i;
	}
      else
	{
	  disk_attr_p = disk_repr_p->variable + (i - disk_repr_p->n_fixed);
	}

      OR_PUT_INT (buf_p, disk_attr_p->id);
      buf_p += OR_INT_SIZE;

      OR_PUT_INT (buf_p, disk_attr_p->type);
      buf_p += OR_INT_SIZE;

      OR_PUT_INT (buf_p, disk_attr_p->n_btstats);
      buf_p += OR_INT_SIZE;

      OR_PUT_INT64 (buf_p, &disk_attr_p->ndv);
      buf_p += OR_INT64_SIZE;

      for (j = 0, btree_stats_p = disk_attr_p->bt_stats; j < disk_attr_p->n_btstats; j++, btree_stats_p++)
	{
	  OR_PUT_BTID (buf_p, &btree_stats_p->btid);
	  buf_p += OR_BTID_ALIGNED_SIZE;

	  /* defense for not gathered statistics */
	  btree_stats_p->leafs = MAX (1, btree_stats_p->leafs);
	  btree_stats_p->pages = MAX (1, btree_stats_p->pages);
	  btree_stats_p->height = MAX (1, btree_stats_p->height);

	  OR_PUT_INT (buf_p, btree_stats_p->leafs);
	  buf_p += OR_INT_SIZE;

	  OR_PUT_INT (buf_p, btree_stats_p->pages);
	  buf_p += OR_INT_SIZE;

	  OR_PUT_INT (buf_p, btree_stats_p->height);
	  buf_p += OR_INT_SIZE;

	  OR_PUT_INT (buf_p, btree_stats_p->has_function);
	  buf_p += OR_INT_SIZE;

	  OR_PUT_INT64 (buf_p, &btree_stats_p->keys);
	  buf_p += OR_INT64_SIZE;

	  assert_release (btree_stats_p->leafs >= 1);
	  assert_release (btree_stats_p->pages >= 1);
	  assert_release (btree_stats_p->height >= 1);
	  assert_release (btree_stats_p->keys >= 0);

	  buf_p = or_pack_domain (buf_p, btree_stats_p->key_type, 0, 0);

	  /* get full key size */
	  if (TP_DOMAIN_TYPE (btree_stats_p->key_type) == DB_TYPE_MIDXKEY)
	    {
	      key_size = tp_domain_size (btree_stats_p->key_type->setdomain);
	    }
	  else
	    {
	      key_size = 1;
	    }
	  assert (key_size >= btree_stats_p->pkeys_size);

	  assert (btree_stats_p->pkeys_size <= BTREE_STATS_PKEYS_NUM);
	  for (k = 0; k < btree_stats_p->pkeys_size; k++)
	    {
	      if (k + 1 == key_size)
		{
		  /* this last pkeys must be equal to keys */
		  btree_stats_p->pkeys[k] = btree_stats_p->keys;
		}

	      OR_PUT_INT64 (buf_p, &btree_stats_p->pkeys[k]);
	      buf_p += OR_INT64_SIZE;
	    }
	}			/* for (j = 0, ...) */
    }

  catalog_free_representation_and_init (disk_repr_p);
  catalog_free_class_info_and_init (cls_info_p);

  *length_p = CAST_STRLEN (buf_p - start_p);

  thread_p->pop_resource_tracks ();

  return start_p;

exit_on_error:

  if (catalog_access_info.access_started)
    {
      (void) catalog_end_access_with_dir_oid (thread_p, &catalog_access_info, ER_FAILED);
    }

  if (disk_repr_p)
    {
      catalog_free_representation_and_init (disk_repr_p);
    }
  if (cls_info_p)
    {
      catalog_free_class_info_and_init (cls_info_p);
    }
  if (lk_grant_code == LK_GRANTED)
    {
      lock_unlock_object (thread_p, class_id_p, oid_Root_class_oid, SCH_S_LOCK, false);
    }

  thread_p->pop_resource_tracks ();

  return NULL;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * stats_compare_date () -
 *   return:
 *   date1(in): First date value
 *   date2(in): Second date value
 *
 * Note: This function compares two date values and returns an integer less
 *       than, equal to, or greater than 0, if the first one is less than,
 *       equal to, or greater than the second one, respectively.
 */
static int
stats_compare_date (DB_DATE * date1_p, DB_DATE * date2_p)
{
  return (*date1_p - *date2_p);
}

/*
 * stats_compare_time () -
 *   return:
 *   time1(in): First time value
 *   time2(in): Second time value
 *
 * Note: This function compares two time values and returns an integer less
 *       than, equal to, or greater than 0, if the first one is less than,
 *       equal to, or greater than the second one, respectively.
 */
static int
stats_compare_time (DB_TIME * time1_p, DB_TIME * time2_p)
{
  return (int) (*time1_p - *time2_p);
}

/*
 * stats_compare_utime () -
 *   return:
 *   utime1(in): First utime value
 *   utime2(in): Second utime value
 *
 * Note: This function compares two utime values and returns an integer less
 *       than, equal to, or greater than 0, if the first one is less than,
 *       equal to, or greater than the second one, respectively.
 */
static int
stats_compare_utime (DB_UTIME * utime1_p, DB_UTIME * utime2_p)
{
  return (int) (*utime1_p - *utime2_p);
}

/*
 * stats_compare_datetime () -
 *   return:
 *   datetime1(in): First datetime value
 *   datetime2(in): Second datetime value
 *
 * Note: This function compares two datetime values and returns an integer less
 *       than, equal to, or greater than 0, if the first one is less than,
 *       equal to, or greater than the second one, respectively.
 */
static int
stats_compare_datetime (DB_DATETIME * datetime1_p, DB_DATETIME * datetime2_p)
{
  if (datetime1_p->date < datetime2_p->date)
    {
      return -1;
    }
  else if (datetime1_p->date > datetime2_p->date)
    {
      return 1;
    }
  else if (datetime1_p->time < datetime2_p->time)
    {
      return -1;
    }
  else if (datetime1_p->time > datetime2_p->time)
    {
      return 1;
    }
  else
    {
      return 0;
    }
}

/*
 * stats_compare_money () -
 *   return:
 *   mn1(in): First money value
 *   ,n2(in): Second money value
 *
 * Note: This function compares two money values and returns an integer less
 *       than, equal to, or greater than 0, if the first one is less than,
 *       equal to, or greater than the second one, respectively.
 */
static int
stats_compare_money (DB_MONETARY * money1_p, DB_MONETARY * money2_p)
{
  double comp_result = money1_p->amount - money2_p->amount;

  if (comp_result == 0.0)
    {
      return 0;
    }
  else if (comp_result < 0.0)
    {
      return -1;
    }
  else
    {
      return 1;
    }
}

/*
 * qst_data_compare () -
 *   return:
 *   data1(in):
 *   data2(in):
 *   type(in):
 */
static int
stats_compare_data (DB_DATA * data1_p, DB_DATA * data2_p, DB_TYPE type)
{
  int status = 0;

  switch (type)
    {
    case DB_TYPE_INTEGER:
      status = ((data1_p->i < data2_p->i) ? DB_LT : ((data1_p->i > data2_p->i) ? DB_GT : DB_EQ));
      break;

    case DB_TYPE_BIGINT:
      status = ((data1_p->bigint < data2_p->bigint) ? DB_LT : ((data1_p->bigint > data2_p->bigint) ? DB_GT : DB_EQ));
      break;

    case DB_TYPE_SHORT:
      status = ((data1_p->sh < data2_p->sh) ? DB_LT : ((data1_p->sh > data2_p->sh) ? DB_GT : DB_EQ));
      break;

    case DB_TYPE_FLOAT:
      status = ((data1_p->f < data2_p->f) ? DB_LT : ((data1_p->f > data2_p->f) ? DB_GT : DB_EQ));
      break;

    case DB_TYPE_DOUBLE:
      status = ((data1_p->d < data2_p->d) ? DB_LT : ((data1_p->d > data2_p->d) ? DB_GT : DB_EQ));
      break;

    case DB_TYPE_DATE:
      status = stats_compare_date (&data1_p->date, &data2_p->date);
      break;

    case DB_TYPE_TIME:
      status = stats_compare_time (&data1_p->time, &data2_p->time);
      break;

    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPLTZ:
      status = stats_compare_utime (&data1_p->utime, &data2_p->utime);
      break;

    case DB_TYPE_TIMESTAMPTZ:
      status = stats_compare_utime (&data1_p->timestamptz.timestamp, &data2_p->timestamptz.timestamp);
      break;

    case DB_TYPE_DATETIME:
    case DB_TYPE_DATETIMELTZ:
      status = stats_compare_datetime (&data1_p->datetime, &data2_p->datetime);
      break;

    case DB_TYPE_DATETIMETZ:
      status = stats_compare_datetime (&data1_p->datetimetz.datetime, &data2_p->datetimetz.datetime);
      break;

    case DB_TYPE_MONETARY:
      status = stats_compare_money (&data1_p->money, &data2_p->money);
      break;

    default:
      status = 0;
      break;
    }
  return (status);
}
#endif

/* a reply of xstats_get_histograms () takes no more rows from this size on: the histogram of one long string column can
 * be hundreds of KB, and a server holds a reply for each connection that compiles */
#define STATS_HISTOGRAMS_REPLY_SIZE (2 * 1024 * 1024)

/*
 * xstats_get_histograms () - read the _db_histogram rows of a list of keys
 *   return: NO_ERROR or an error code
 *   class_oid(in): _db_histogram. The client names it: the class OIDs the server caches (oid.c) are not known yet while
 *		    createdb runs
 *   btid(in): its unique index on (class_of, key_attr)
 *   keys(in): n_keys keys of that index, one for each column of a class
 *   n_keys(in):
 *   attr_ids(in): the STATS_HISTOGRAM_N_VALUES columns to read
 *   buffer(out): malloc'ed; for each key whether it has a row (int), and the values of the row if it has
 *   length(out): length of buffer
 *
 * Note: no lock is taken, so a compilation does not wait for an UPDATE STATISTICS that has not committed. The keys are
 *	 looked up first, each under its own catalog read snapshot as btree_find_unique_internal () does for this class;
 *	 the rows are then read under one, so the histograms of a reply are of one point in time. A row that is gone by
 *	 then counts as none.
 *	 The reply ends after the key that brings it to STATS_HISTOGRAMS_REPLY_SIZE: the client asks again for the keys
 *	 that are left (obj_get_histograms ()).
 */
int
xstats_get_histograms (THREAD_ENTRY * thread_p, OID * class_oid, BTID * btid, DB_VALUE * keys, int n_keys,
		       const ATTR_ID * attr_ids, char **buffer, int *length)
{
  HFID hfid;
  OID *oids = NULL;
  HEAP_SCANCACHE scan_cache;
  HEAP_CACHE_ATTRINFO attr_info;
  MVCC_SNAPSHOT catalog_snapshot;
  MVCC_SNAPSHOT dirty_snapshot;
  MVCC_SNAPSHOT *snapshot = NULL;
  bool holds_vacuum = false;
  bool is_scan_started = false;
  bool is_attrinfo_started = false;
  char *area = NULL;
  int area_size = 0, used = 0;
  int n_found = 0;
  int i, k;
  int error = NO_ERROR;

  *buffer = NULL;
  *length = 0;

  error = heap_get_class_hfid (thread_p, class_oid, &hfid, NULL);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error;
    }

  oids = (OID *) db_private_alloc (thread_p, n_keys * sizeof (OID));
  if (oids == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (i = 0; i < n_keys; i++)
    {
      BTREE_SEARCH found = xbtree_find_unique (thread_p, btid, S_SELECT, &keys[i], class_oid, &oids[i], false);

      if (found == BTREE_ERROR_OCCURRED)
	{
	  ASSERT_ERROR_AND_SET (error);
	  goto cleanup;
	}
      if (found == BTREE_KEY_FOUND)
	{
	  n_found++;
	}
      else
	{
	  OID_SET_NULL (&oids[i]);
	}
    }

  /* a table without histograms, one never analyzed for example, has no row to read */
  if (n_found > 0)
    {
      snapshot = logtb_get_catalog_read_snapshot (thread_p, &catalog_snapshot, &holds_vacuum);
      assert (snapshot != NULL);
      if (snapshot == NULL)
	{
	  /* a system transaction gets none: read as btree_find_unique_internal () does then */
	  dirty_snapshot.snapshot_fnc = mvcc_satisfies_dirty;
	  snapshot = &dirty_snapshot;
	}

      error = heap_scancache_start (thread_p, &scan_cache, &hfid, class_oid, true, snapshot);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
      is_scan_started = true;

      error = heap_attrinfo_start (thread_p, class_oid, STATS_HISTOGRAM_N_VALUES, attr_ids, &attr_info);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
      is_attrinfo_started = true;
    }

  for (i = 0; i < n_keys && used < STATS_HISTOGRAMS_REPLY_SIZE; i++)
    {
      RECDES recdes = RECDES_INITIALIZER;
      SCAN_CODE scan = S_DOESNT_EXIST;
      DB_VALUE *values[STATS_HISTOGRAM_N_VALUES] = { NULL, NULL };
      int needed = OR_INT_SIZE;
      char *ptr;

      if (!OID_ISNULL (&oids[i]))
	{
	  scan = heap_get_visible_version (thread_p, &oids[i], class_oid, &recdes, &scan_cache, PEEK, NULL_CHN,
					   HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	  if (scan == S_SUCCESS)
	    {
	      error = heap_attrinfo_read_dbvalues (thread_p, &oids[i], &recdes, &attr_info);
	      if (error != NO_ERROR)
		{
		  goto cleanup;
		}
	      for (k = 0; k < STATS_HISTOGRAM_N_VALUES; k++)
		{
		  values[k] = heap_attrinfo_access (attr_ids[k], &attr_info);
		  if (values[k] == NULL)
		    {
		      ASSERT_ERROR_AND_SET (error);
		      goto cleanup;
		    }
		  needed += OR_VALUE_ALIGNED_SIZE (values[k]);
		}
	    }
	  else if (scan == S_ERROR)
	    {
	      ASSERT_ERROR_AND_SET (error);
	      goto cleanup;
	    }
	}

      if (used + (int) MAX_ALIGNMENT + needed > area_size)
	{
	  int new_size = MAX (2 * area_size, used + (int) MAX_ALIGNMENT + needed + (n_keys - i) * OR_INT_SIZE);
	  char *new_area = (char *) realloc (area, new_size);

	  if (new_area == NULL)
	    {
	      error = ER_OUT_OF_VIRTUAL_MEMORY;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, (size_t) new_size);
	      goto cleanup;
	    }
	  /* what the packing skips for alignment is sent too */
	  memset (new_area + used, 0, new_size - used);
	  area = new_area;
	  area_size = new_size;
	}

      ptr = or_pack_int (PTR_ALIGN (area + used, INT_ALIGNMENT), scan == S_SUCCESS ? 1 : 0);
      if (scan == S_SUCCESS)
	{
	  for (k = 0; k < STATS_HISTOGRAM_N_VALUES; k++)
	    {
	      ptr = or_pack_value (ptr, values[k]);
	    }
	}
      used = CAST_BUFLEN (ptr - area);
    }

  *buffer = area;
  *length = used;
  area = NULL;

cleanup:
  if (is_attrinfo_started)
    {
      heap_attrinfo_end (thread_p, &attr_info);
    }
  if (is_scan_started)
    {
      (void) heap_scancache_end (thread_p, &scan_cache);
    }
  if (holds_vacuum)
    {
      logtb_release_catalog_read_snapshot (thread_p, &catalog_snapshot);
    }
  if (area != NULL)
    {
      free (area);
    }
  db_private_free (thread_p, oids);
  return error;
}

/*
 * stats_get_time_stamp () - returns the current system time
 *   return: current system time
 */
unsigned int
stats_get_time_stamp (void)
{
  time_t tloc;

  return (unsigned int) time (&tloc);
}

/*
 * stats_get_next_time_stamp () - the time stamp of class statistics that replace the ones of time stamp last
 *
 * Note: always greater than last: a client tells newer statistics by it, and two updates may fall in one second.
 */
static unsigned int
stats_get_next_time_stamp (unsigned int last)
{
  return MAX (stats_get_time_stamp (), last + 1);
}

/*
 * stats_get_visible_time_stamp () - the time stamp a client keeps class statistics and histograms under
 *   return: time_stamp, or one less while another transaction that updated the statistics has not ended
 *   class_id_p(in): class identifier
 *   time_stamp(in): the time stamp read from the catalog, before this call
 *
 * Note: UPDATE STATISTICS makes the class statistics visible at once (catalog_end_access_with_dir_oid ()), while the
 *	 rows of _db_histogram it writes next are visible after its commit. A client keeps the histograms it reads as
 *	 long as the time stamp stays the same, so one that read them in between would keep the old ones for good. It
 *	 is given a time stamp that is behind the catalog's, and fetches both again at its next compilation.
 *	 A transaction that wrote the catalog entry holds IX on the virtual class of the class's directory until it
 *	 ends: the X lock on the directory is released early, the intention lock it took is not. The locks of a
 *	 transaction are released after its commit is visible, so when no lock is found, the histograms the client
 *	 reads after this are the ones of time_stamp.
 */
static unsigned int
stats_get_visible_time_stamp (THREAD_ENTRY * thread_p, const OID * class_id_p, unsigned int time_stamp)
{
  OID virtual_class_dir_oid;

  OID_GET_VIRTUAL_CLASS_OF_DIR_OID (class_id_p, &virtual_class_dir_oid);
  if (time_stamp > 1 && lock_class_has_conflicting_holder (thread_p, &virtual_class_dir_oid, S_LOCK))
    {
      return time_stamp - 1;
    }
  return time_stamp;
}

#if defined(CUBRID_DEBUG)
/*
 * stats_dump_class_stats () - Dumps the given statistics about a class
 *   return:
 *   class_stats(in): statistics to be printed
 *   fpp(in):
 */
void
stats_dump_class_statistics (CLASS_STATS * class_stats, FILE * fpp)
{
  int i, j, k;
  const char *prefix = "";
  time_t tloc;

  if (class_stats == NULL)
    {
      return;
    }

  fprintf (fpp, "\nCLASS STATISTICS\n");
  fprintf (fpp, "****************\n");
  tloc = (time_t) class_stats->time_stamp;
  fprintf (fpp, " Timestamp: %s", ctime (&tloc));
  fprintf (fpp, " Total Pages in Class Heap: %d\n", class_stats->heap_num_pages);
  fprintf (fpp, " Total Objects: %lld\n", (long long) class_stats->heap_num_objects);
  fprintf (fpp, " Number of attributes: %d\n", class_stats->n_attrs);

  for (i = 0; i < class_stats->n_attrs; i++)
    {
      fprintf (fpp, "\n Attribute :\n");
      fprintf (fpp, "    id: %d\n", class_stats->attr_stats[i].id);
      fprintf (fpp, "    Type: ");

      switch (class_stats->attr_stats[i].type)
	{
	case DB_TYPE_INTEGER:
	  fprintf (fpp, "DB_TYPE_INTEGER \n");
	  break;

	case DB_TYPE_BIGINT:
	  fprintf (fpp, "DB_TYPE_BIGINT \n");
	  break;

	case DB_TYPE_SHORT:
	  fprintf (fpp, "DB_TYPE_SHORT \n");
	  break;

	case DB_TYPE_FLOAT:
	  fprintf (fpp, "DB_TYPE_FLOAT \n");
	  break;

	case DB_TYPE_DOUBLE:
	  fprintf (fpp, "DB_TYPE_DOUBLE \n");
	  break;

	case DB_TYPE_STRING:
	  fprintf (fpp, "DB_TYPE_STRING \n");
	  break;

	case DB_TYPE_OBJECT:
	  fprintf (fpp, "DB_TYPE_OBJECT \n");
	  break;

	case DB_TYPE_SET:
	  fprintf (fpp, "DB_TYPE_SET \n");
	  break;

	case DB_TYPE_JSON:
	  fprintf (fpp, "DB_TYPE_JSON \n");
	  break;

	case DB_TYPE_MULTISET:
	  fprintf (fpp, "DB_TYPE_MULTISET \n");
	  break;

	case DB_TYPE_SEQUENCE:
	  fprintf (fpp, "DB_TYPE_SEQUENCE \n");
	  break;

	case DB_TYPE_TIME:
	  fprintf (fpp, "DB_TYPE_TIME \n");
	  break;

	case DB_TYPE_TIMESTAMP:
	  fprintf (fpp, "DB_TYPE_TIMESTAMP \n");
	  break;

	case DB_TYPE_TIMESTAMPLTZ:
	  fprintf (fpp, "DB_TYPE_TIMESTAMPLTZ \n");
	  break;

	case DB_TYPE_TIMESTAMPTZ:
	  fprintf (fpp, "DB_TYPE_TIMESTAMPTZ \n");
	  break;

	case DB_TYPE_DATETIME:
	  fprintf (fpp, "DB_TYPE_DATETIME \n");
	  break;

	case DB_TYPE_DATETIMELTZ:
	  fprintf (fpp, "DB_TYPE_DATETIMELTZ \n");
	  break;

	case DB_TYPE_DATETIMETZ:
	  fprintf (fpp, "DB_TYPE_DATETIMETZ \n");
	  break;

	case DB_TYPE_MONETARY:
	  fprintf (fpp, "DB_TYPE_MONETARY \n");
	  break;

	case DB_TYPE_DATE:
	  fprintf (fpp, "DB_TYPE_DATE \n");
	  break;

	case DB_TYPE_BFILE:
	  fprintf (fpp, "DB_TYPE_BFILE \n");
	  break;

	case DB_TYPE_CFILE:
	  fprintf (fpp, "DB_TYPE_CFILE \n");
	  break;

	case DB_TYPE_BLOB:
	  fprintf (fpp, "DB_TYPE_BLOB \n");
	  break;

	case DB_TYPE_CLOB:
	  fprintf (fpp, "DB_TYPE_CLOB \n");
	  break;

	case DB_TYPE_VARIABLE:
	  fprintf (fpp, "DB_TYPE_VARIABLE  \n");
	  break;

	case DB_TYPE_SUB:
	  fprintf (fpp, "DB_TYPE_SUB \n");
	  break;

	case DB_TYPE_POINTER:
	  fprintf (fpp, "DB_TYPE_POINTER \n");
	  break;

	case DB_TYPE_NULL:
	  fprintf (fpp, "DB_TYPE_NULL \n");
	  break;

	case DB_TYPE_NUMERIC:
	  fprintf (fpp, "DB_TYPE_NUMERIC \n");
	  break;

	case DB_TYPE_BIT:
	  fprintf (fpp, "DB_TYPE_BIT \n");
	  break;

	case DB_TYPE_VARBIT:
	  fprintf (fpp, "DB_TYPE_VARBIT \n");
	  break;

	case DB_TYPE_CHAR:
	  fprintf (fpp, "DB_TYPE_CHAR \n");
	  break;

	default:
	  break;
	}

      fprintf (fpp, "    BTree statistics:\n");

      for (j = 0; j < class_stats->attr_stats[i].n_btstats; j++)
	{
	  BTREE_STATS *bt_statsp = &class_stats->attr_stats[i].bt_stats[j];
	  fprintf (fpp, "        BTID: { %d , %d }\n", bt_statsp->btid.vfid.volid, bt_statsp->btid.vfid.fileid);
	  fprintf (fpp, "        Cardinality: %lld (", (long long) bt_statsp->keys);

	  prefix = "";
	  assert (bt_statsp->pkeys_size <= BTREE_STATS_PKEYS_NUM);
	  for (k = 0; k < bt_statsp->pkeys_size; k++)
	    {
	      fprintf (fpp, "%s%lld", prefix, (long long) bt_statsp->pkeys[k]);
	      prefix = ",";
	    }

	  fprintf (fpp, ") ,");
	  fprintf (fpp, " Total Pages: %d , Leaf Pages: %d , Height: %d\n", bt_statsp->pages, bt_statsp->leafs,
		   bt_statsp->height);
	}
      fprintf (fpp, "\n");
    }

  fprintf (fpp, "\n\n");
}
#endif /* CUBRID_DEBUG */

/*
 * stats_get_provided_partition_ndv () - take the values of one partition out of the ones the caller provided
 *   return: false if there are none, or the scan that counted them found no row in the partition
 *   class_attr_ndv(in): what the histogram scan of the partitioned class counted
 *   partition_oid(in):
 *   part_attr_ndv(out): in the form a class without partitions gets; attr_ndv has room for all columns
 */
static bool
stats_get_provided_partition_ndv (const CLASS_ATTR_NDV * class_attr_ndv, const OID * partition_oid,
				  CLASS_ATTR_NDV * part_attr_ndv)
{
  const INT64 *values;
  int i;

  for (i = 0; i < class_attr_ndv->part_cnt; i++)
    {
      if (OID_EQ (&class_attr_ndv->part_oids[i], partition_oid))
	{
	  break;
	}
    }
  if (i >= class_attr_ndv->part_cnt)
    {
      return false;
    }

  values = &class_attr_ndv->part_ndv[(size_t) i * STATS_PARTITION_NDV_SIZE (class_attr_ndv->attr_cnt)];
  if (values[0] <= 0)
    {
      return false;		/* 0 means "not counted" in total_rows */
    }

  part_attr_ndv->attr_cnt = class_attr_ndv->attr_cnt;
  part_attr_ndv->total_rows = values[0];
  for (i = 0; i < class_attr_ndv->attr_cnt; i++)
    {
      part_attr_ndv->attr_ndv[i].id = class_attr_ndv->attr_ndv[i].id;
      part_attr_ndv->attr_ndv[i].ndv = values[1 + i];
    }
  return true;
}

/*
 * stats_update_partitioned_statistics () - compute statistics for a partitioned class
 * return : error code or NO_ERROR
 * thread_p (in) :
 * class_id_p (in) : oid of the partitioned class
 * partitions (in) : oids of partitions
 * int partitions_count (in) : number of partitions
 * with_fullscan(in): true iff WITH FULLSCAN
 *
 * Note: Since, during plan generation we only have access to the partitioned
 * class, we have to keep an estimate of average statistics in this class. We
 * are using the average because we consider the case in which only one
 * partition is pruned to be the most common case.
 *
 * The average is computed as the mean (1 + coefficient of variation). We
 * use this coefficient to account for situations in which an index is not
 * balanced in the hierarchy (i.e: has lots of keys in some partitions but
 * very few keys in others). This type of distribution should be considered
 * worse than a balanced distribution since we don't know which partition
 * will be used in the query.
 */
static int
stats_update_partitioned_statistics (THREAD_ENTRY * thread_p, OID * class_id_p, OID * partitions, int partitions_count,
				     bool with_fullscan, CLASS_ATTR_NDV * class_attr_ndv)
{
  int i, j, k, btree_iter, m;
  int error = NO_ERROR;
  CLS_INFO *cls_info_p = NULL;
  CLS_INFO *subcls_info = NULL;
  DISK_REPR *disk_repr_p = NULL, *subcls_disk_rep = NULL;
  REPR_ID repr_id = NULL_REPRID, subcls_repr_id = NULL_REPRID;
  DISK_ATTR *disk_attr_p = NULL, *subcls_attr_p = NULL;
  BTREE_STATS *btree_stats_p = NULL;
  int n_btrees = 0;
  PARTITION_STATS_ACUMULATOR *sum = NULL;
  OR_CLASSREP *cls_rep = NULL;
  OR_CLASSREP *subcls_rep = NULL;
  int cls_idx_cache = 0, subcls_idx_cache = 0;
  CATALOG_ACCESS_INFO catalog_access_info = CATALOG_ACCESS_INFO_INITIALIZER;
  CATALOG_ACCESS_INFO part_catalog_access_info = CATALOG_ACCESS_INFO_INITIALIZER;
  OID dir_oid;
  OID part_dir_oid;
  INT64 *rs_part_ndv = NULL;	/* per parent attr: sum of partition NDVs (fallback upper bound) */
  INT64 rs_part_total = 0;	/* sum of partition row counts */
  STATS_NDV_SKETCH_SET *rs_merged_sketches = NULL;	/* partitions' HLL sketches, merged register-wise */
  STATS_NDV_SKETCH_SET *rs_part_sketches = NULL;
  CLASS_ATTR_NDV part_attr_ndv = CLASS_ATTR_NDV_INITIALIZER;	/* the provided values of one partition */
  bool use_provided_ndv = false;

  assert_release (class_id_p != NULL);
  assert_release (partitions != NULL);
  assert_release (partitions_count > 0);

  use_provided_ndv = (class_attr_ndv != NULL && class_attr_ndv->attr_cnt > 0 && class_attr_ndv->part_cnt > 0);
  if (use_provided_ndv)
    {
      part_attr_ndv.attr_ndv = (ATTR_NDV *) db_private_alloc (thread_p, class_attr_ndv->attr_cnt * sizeof (ATTR_NDV));
      if (part_attr_ndv.attr_ndv == NULL)
	{
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto cleanup;
	}
    }

  for (i = 0; i < partitions_count; i++)
    {
      /* Do NOT forward the parent's provided NDV/total_rows to each partition: it is a whole-table
       * value, so every partition would record the parent total as its own ci_tot_objects and the
       * aggregation below (sum of partition totals) would multiply the row count by the partition
       * count. The histogram scan counts each partition on its own as well: give the partition those.
       * Without them (a page sample, or a partition the scan found no row in) NULL makes the partition
       * compute its own exact stats. The parent is the sum of the partitions either way. */
      bool is_provided = (use_provided_ndv
			  && stats_get_provided_partition_ndv (class_attr_ndv, &partitions[i], &part_attr_ndv));

      error = stats_update_statistics_internal (thread_p, &partitions[i], with_fullscan,
						is_provided ? &part_attr_ndv : NULL, &rs_part_sketches);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
      /* Merge this partition's per-column HLL sketches into the parent's accumulated set
       * (register-wise max == one sketch over all partition rows). The merged sketch yields the
       * parent's true global NDV below; summing per-partition NDVs instead would overcount every
       * value that repeats across partitions. */
      if (rs_part_sketches != NULL)
	{
	  error = stats_ndv_sketch_set_merge (&rs_merged_sketches, rs_part_sketches);
	  stats_ndv_sketch_set_free (rs_part_sketches);
	  rs_part_sketches = NULL;
	  if (error != NO_ERROR)
	    {
	      goto cleanup;
	    }
	}
    }

  error = catalog_get_dir_oid_from_cache (thread_p, class_id_p, &dir_oid);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  catalog_access_info.class_oid = class_id_p;
  catalog_access_info.dir_oid = &dir_oid;
  error = catalog_start_access_with_dir_oid (thread_p, &catalog_access_info, S_LOCK);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  cls_info_p = catalog_get_class_info (thread_p, class_id_p, &catalog_access_info);
  if (cls_info_p == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      goto cleanup;
    }

  error = catalog_get_last_representation_id (thread_p, class_id_p, &repr_id);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  cls_info_p->ci_tot_pages = 0;
  cls_info_p->ci_tot_objects = 0;

  disk_repr_p = catalog_get_representation (thread_p, class_id_p, repr_id, &catalog_access_info);
  if (disk_repr_p == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      goto cleanup;
    }

  (void) catalog_end_access_with_dir_oid (thread_p, &catalog_access_info, NO_ERROR);

  /* fallback accumulator for the parent's per-attribute NDV (sum over partitions), used only for
   * columns the merged HLL sketches do not cover */
  {
    int rs_pn_attrs = disk_repr_p->n_fixed + disk_repr_p->n_variable;
    if (rs_pn_attrs > 0)
      {
	rs_part_ndv = (INT64 *) db_private_alloc (thread_p, rs_pn_attrs * sizeof (INT64));
	if (rs_part_ndv == NULL)
	  {
	    error = ER_OUT_OF_VIRTUAL_MEMORY;
	    goto cleanup;
	  }
	memset (rs_part_ndv, 0, rs_pn_attrs * sizeof (INT64));
      }
  }

  /* partitions_count number of btree_stats we will need to use */
  n_btrees = 0;
  for (i = 0; i < disk_repr_p->n_fixed + disk_repr_p->n_variable; i++)
    {
      if (i < disk_repr_p->n_fixed)
	{
	  disk_attr_p = disk_repr_p->fixed + i;
	}
      else
	{
	  disk_attr_p = disk_repr_p->variable + (i - disk_repr_p->n_fixed);
	}

      for (j = 0, btree_stats_p = disk_attr_p->bt_stats; j < disk_attr_p->n_btstats; j++, btree_stats_p++)
	{
	  n_btrees++;
	}
    }

  if (n_btrees != 0)
    {
      sum = (PARTITION_STATS_ACUMULATOR *) db_private_alloc (thread_p, n_btrees * sizeof (PARTITION_STATS_ACUMULATOR));
      if (sum == NULL)
	{
	  error = ER_FAILED;
	  goto cleanup;
	}

      memset (sum, 0, n_btrees * sizeof (PARTITION_STATS_ACUMULATOR));

      /* initialize pkeys */
      btree_iter = 0;
      for (i = 0; i < disk_repr_p->n_fixed + disk_repr_p->n_variable; i++)
	{
	  if (i < disk_repr_p->n_fixed)
	    {
	      disk_attr_p = disk_repr_p->fixed + i;
	    }
	  else
	    {
	      disk_attr_p = disk_repr_p->variable + (i - disk_repr_p->n_fixed);
	    }

	  for (j = 0, btree_stats_p = disk_attr_p->bt_stats; j < disk_attr_p->n_btstats; j++, btree_stats_p++)
	    {
	      sum[btree_iter].pkeys_size = btree_stats_p->pkeys_size;
	      sum[btree_iter].pkeys =
		(double *) db_private_alloc (thread_p, sum[btree_iter].pkeys_size * sizeof (double));
	      if (sum[btree_iter].pkeys == NULL)
		{
		  error = ER_FAILED;
		  goto cleanup;
		}
	      memset (sum[btree_iter].pkeys, 0, sum[btree_iter].pkeys_size * sizeof (double));
	      btree_iter++;
	    }
	}


    }

  /*
   * The statistics of the main table is generated as the sum of the statistics of each sub-partition.
   * Only the index height is averaged. The parent's per-column Number of Distinct Values comes from
   * the partitions' HLL sketches merged register-wise (== one sketch over all partition rows), so
   * values repeated across partitions are counted once; the sum of partition NDVs is kept only as a
   * fallback upper bound for columns without a sketch.
   */
  cls_rep = heap_classrepr_get (thread_p, class_id_p, NULL, NULL_REPRID, &cls_idx_cache);
  if (cls_rep == NULL)
    {
      error = ER_FAILED;
      goto cleanup;
    }

  for (i = 0; i < partitions_count; i++)
    {
      /* clean subclass loaded in previous iteration */
      if (subcls_info != NULL)
	{
	  catalog_free_class_info_and_init (subcls_info);
	}
      if (subcls_disk_rep != NULL)
	{
	  catalog_free_representation_and_init (subcls_disk_rep);
	}
      if (subcls_rep != NULL)
	{
	  heap_classrepr_free_and_init (subcls_rep, &subcls_idx_cache);
	}

      if (catalog_get_dir_oid_from_cache (thread_p, &partitions[i], &part_dir_oid) != NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();
	  goto cleanup;
	}

      part_catalog_access_info.class_oid = &partitions[i];
      part_catalog_access_info.dir_oid = &part_dir_oid;
      if (catalog_start_access_with_dir_oid (thread_p, &part_catalog_access_info, S_LOCK) != NO_ERROR)
	{
	  ASSERT_ERROR_AND_SET (error);
	  goto cleanup;
	}

      /* load new subclass */
      subcls_info = catalog_get_class_info (thread_p, &partitions[i], &part_catalog_access_info);
      if (subcls_info == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  goto cleanup;
	}
      cls_info_p->ci_tot_pages += subcls_info->ci_tot_pages;
      /* partition row counts were computed exactly by the per-partition full scan */
      rs_part_total += subcls_info->ci_tot_objects;

      /* get disk repr for subclass */
      error = catalog_get_last_representation_id (thread_p, &partitions[i], &subcls_repr_id);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}

      subcls_disk_rep = catalog_get_representation (thread_p, &partitions[i], subcls_repr_id,
						    &part_catalog_access_info);
      if (subcls_disk_rep == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  goto cleanup;
	}

      (void) catalog_end_access_with_dir_oid (thread_p, &part_catalog_access_info, NO_ERROR);

      subcls_rep = heap_classrepr_get (thread_p, &partitions[i], NULL, NULL_REPRID, &subcls_idx_cache);
      if (subcls_rep == NULL)
	{
	  error = ER_FAILED;
	  goto cleanup;
	}

      /* add partition information to the accumulators and also update min/max values for partitioned class disk
       * representation */
      btree_iter = 0;
      for (j = 0; j < subcls_disk_rep->n_fixed + subcls_disk_rep->n_variable; j++)
	{
	  if (j < subcls_disk_rep->n_fixed)
	    {
	      subcls_attr_p = subcls_disk_rep->fixed + j;
	      disk_attr_p = disk_repr_p->fixed + j;
	    }
	  else
	    {
	      subcls_attr_p = subcls_disk_rep->variable + (j - subcls_disk_rep->n_fixed);
	      disk_attr_p = disk_repr_p->variable + (j - disk_repr_p->n_fixed);
	    }

	  /* check for partitions schema changes are not yet finished */
	  if (subcls_attr_p->id != disk_attr_p->id || subcls_attr_p->n_btstats != disk_attr_p->n_btstats)
	    {
	      error = NO_ERROR;
	      goto cleanup;
	    }

	  assert_release (subcls_attr_p->id == disk_attr_p->id);
	  assert_release (subcls_attr_p->n_btstats == disk_attr_p->n_btstats);

	  /* sum partition NDVs -- fallback only, for columns without an HLL sketch (exact for the
	   * disjoint partition key, upper bound otherwise); the merged-sketch estimate below takes
	   * precedence. rs_part_ndv is sized from the PARENT repr, so bound j against it. */
	  if (rs_part_ndv != NULL && j < disk_repr_p->n_fixed + disk_repr_p->n_variable && subcls_attr_p->ndv > 0)
	    {
	      rs_part_ndv[j] += subcls_attr_p->ndv;
	    }

	  for (k = 0, btree_stats_p = disk_attr_p->bt_stats; k < disk_attr_p->n_btstats; k++, btree_stats_p++)
	    {
	      const BTREE_STATS *subcls_stats;

	      subcls_stats = stats_find_inherited_index_stats (cls_rep, subcls_rep, subcls_attr_p,
							       &btree_stats_p->btid);
	      if (subcls_stats == NULL)
		{
		  error = ER_FAILED;
		  goto cleanup;
		}

	      sum[btree_iter].leafs += subcls_stats->leafs;

	      sum[btree_iter].pages += subcls_stats->pages;

	      sum[btree_iter].height += subcls_stats->height;

	      sum[btree_iter].keys += subcls_stats->keys;

	      assert (subcls_stats->pkeys_size <= BTREE_STATS_PKEYS_NUM);
	      for (m = 0; m < subcls_stats->pkeys_size; m++)
		{
		  sum[btree_iter].pkeys[m] += subcls_stats->pkeys[m];
		}

	      btree_iter++;
	    }
	}
    }

  /* recalculate the height of the btree to the average */
  for (btree_iter = 0; btree_iter < n_btrees; btree_iter++)
    {
      sum[btree_iter].height = ceil (sum[btree_iter].height / partitions_count);
    }

  /* parent row count = exact sum of partition row counts */
  cls_info_p->ci_tot_objects = rs_part_total;

  /* put new statistics */
  btree_iter = 0;
  for (i = 0; i < disk_repr_p->n_fixed + disk_repr_p->n_variable; i++)
    {
      if (i < disk_repr_p->n_fixed)
	{
	  disk_attr_p = disk_repr_p->fixed + i;
	}
      else
	{
	  disk_attr_p = disk_repr_p->variable + (i - disk_repr_p->n_fixed);
	}

      /* put ndv of columns: prefer the partitions' merged HLL sketches -- register-wise max is
       * exactly one sketch over all partition rows, so the estimate is the true global NDV
       * (values repeated across partitions counted once). When the partitions took the values of the
       * histogram scan there is no sketch of them here, and that scan made the same estimate. */
      {
	INT64 rs_est = -1;

	if (use_provided_ndv)
	  {
	    for (j = 0; j < class_attr_ndv->attr_cnt; j++)
	      {
		if (class_attr_ndv->attr_ndv[j].id == disk_attr_p->id)
		  {
		    rs_est = class_attr_ndv->attr_ndv[j].ndv;
		    break;
		  }
	      }
	  }
	if (rs_est < 0)
	  {
	    rs_est = stats_ndv_sketch_set_estimate (rs_merged_sketches, disk_attr_p->id);
	  }
	if (rs_est >= 0)
	  {
	    disk_attr_p->ndv = MIN (rs_est, rs_part_total);
	  }
	else if (rs_part_ndv != NULL && rs_part_ndv[i] > 0)
	  {
	    /* no sketch for this column: fall back to summed partition NDVs (upper bound),
	     * clamped by the parent's exact row count */
	    disk_attr_p->ndv = MIN (rs_part_ndv[i], rs_part_total);
	  }
      }
      /* put btree stats */
      for (j = 0, btree_stats_p = disk_attr_p->bt_stats; j < disk_attr_p->n_btstats; j++, btree_stats_p++)
	{
	  btree_stats_p->leafs = sum[btree_iter].leafs;
	  btree_stats_p->pages = sum[btree_iter].pages;
	  btree_stats_p->height = sum[btree_iter].height;	/* average height */
	  btree_stats_p->keys = stats_double_to_int64 (sum[btree_iter].keys);

	  assert (sum[btree_iter].pkeys_size <= BTREE_STATS_PKEYS_NUM);
	  for (m = 0; m < sum[btree_iter].pkeys_size; m++)
	    {
	      if (sum[btree_iter].pkeys[m] != 0)
		{
		  btree_stats_p->pkeys[m] = stats_double_to_int64 (sum[btree_iter].pkeys[m]);
		}
	    }
	  btree_iter++;
	}
    }

  error = catalog_start_access_with_dir_oid (thread_p, &catalog_access_info, X_LOCK);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  /* replace the current disk representation structure/information in the catalog with the newly computed statistics */
  assert (!OID_ISNULL (&(cls_info_p->ci_rep_dir)));
  error = catalog_add_representation (thread_p, class_id_p, repr_id, disk_repr_p, &(cls_info_p->ci_rep_dir),
				      &catalog_access_info);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  cls_info_p->ci_time_stamp = stats_get_next_time_stamp (cls_info_p->ci_time_stamp);
  cls_info_p->ci_stats_strategy = with_fullscan ? CLS_STATS_FULLSCAN : CLS_STATS_SAMPLING;

  error = catalog_add_class_info (thread_p, class_id_p, cls_info_p, &catalog_access_info);

  (void) catalog_end_access_with_dir_oid (thread_p, &catalog_access_info, error);

cleanup:
  (void) catalog_end_access_with_dir_oid (thread_p, &catalog_access_info, error);
  (void) catalog_end_access_with_dir_oid (thread_p, &part_catalog_access_info, error);

  if (rs_part_sketches != NULL)
    {
      stats_ndv_sketch_set_free (rs_part_sketches);
    }
  if (rs_merged_sketches != NULL)
    {
      stats_ndv_sketch_set_free (rs_merged_sketches);
    }
  if (rs_part_ndv != NULL)
    {
      db_private_free_and_init (thread_p, rs_part_ndv);
    }
  if (part_attr_ndv.attr_ndv != NULL)
    {
      db_private_free_and_init (thread_p, part_attr_ndv.attr_ndv);
    }

  if (cls_rep != NULL)
    {
      heap_classrepr_free_and_init (cls_rep, &cls_idx_cache);
    }
  if (subcls_rep != NULL)
    {
      heap_classrepr_free_and_init (subcls_rep, &subcls_idx_cache);
    }
  if (sum != NULL)
    {
      for (i = 0; i < n_btrees; i++)
	{
	  if (sum[i].pkeys != NULL)
	    {
	      db_private_free_and_init (thread_p, sum[i].pkeys);
	    }
	}
      db_private_free_and_init (thread_p, sum);
    }
  if (subcls_info)
    {
      catalog_free_class_info_and_init (subcls_info);
    }
  if (subcls_disk_rep != NULL)
    {
      catalog_free_representation_and_init (subcls_disk_rep);
    }
  if (cls_info_p != NULL)
    {
      catalog_free_class_info_and_init (cls_info_p);
    }
  if (disk_repr_p != NULL)
    {
      catalog_free_representation_and_init (disk_repr_p);
    }

  return error;
}

/*
 * stats_find_inherited_index_stats () - find the btree statistics corresponding to an index in a subclass
 * return : btree statistics
 * cls_rep (in)	   : superclass representation
 * subcls_rep (in) : subclass representation
 * subcls_attr (in): subclass attribute representation which contains the
 *		     statistics
 * cls_btid (in)   : BTID of the index in the superclass
 */
const BTREE_STATS *
stats_find_inherited_index_stats (OR_CLASSREP * cls_rep, OR_CLASSREP * subcls_rep, DISK_ATTR * subcls_attr,
				  BTID * cls_btid)
{
  int i;
  const char *cls_btname = NULL;
  const BTID *subcls_btid = NULL;
  BTREE_STATS *btstats = NULL;

  /* find the index representation in the superclass */
  for (i = 0; i < cls_rep->n_indexes; i++)
    {
      if (BTID_IS_EQUAL (&cls_rep->indexes[i].btid, cls_btid))
	{
	  cls_btname = cls_rep->indexes[i].btname;
	  break;
	}
    }

  if (cls_btname == NULL)
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return NULL;
    }

  /* find the inherited index in the subclass */
  for (i = 0; i < subcls_rep->n_indexes; i++)
    {
      if (strcasecmp (cls_btname, subcls_rep->indexes[i].btname) == 0)
	{
	  subcls_btid = &subcls_rep->indexes[i].btid;
	  break;
	}
    }

  if (subcls_btid == NULL)
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return NULL;
    }

  for (i = 0, btstats = subcls_attr->bt_stats; i < subcls_attr->n_btstats; i++, btstats++)
    {
      if (BTID_IS_EQUAL (subcls_btid, &btstats->btid))
	{
	  return btstats;
	}
    }

  assert (false);
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
  return NULL;
}
