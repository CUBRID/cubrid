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

#include "xasl_iteration.hpp"
#include <iostream>
#include <sstream>
#include "error_manager.h"
#include "tsc_timer.h"
#include "memoize.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

extern "C" {
  XASL_NODE *xasl_find_by_id (XASL_NODE *xasl, int target_id)
  {
    if (xasl == nullptr)
      {
	return nullptr;
      }
    std::function<XASL_NODE* (XASL_NODE *)> find_by_id = [target_id] (XASL_NODE* node) -> XASL_NODE*
    {
      if (node->header.id == target_id)
	{
	  return node;
	}
      return nullptr;
    };

    return cubxasl::iterate_xasl_tree<XASL_NODE *> (xasl,find_by_id,nullptr);
  }

  void xasl_dump_with_id (XASL_NODE *xasl)
  {
    const char *xasl_type_string[] =
    {
      "UNION_PROC",
      "DIFFERENCE_PROC",
      "INTERSECTION_PROC",
      "OBJFETCH_PROC",
      "BUILDLIST_PROC",
      "BUILDVALUE_PROC",
      "SCAN_PROC",
      "MERGELIST_PROC",
      "HASHBUILD_PROC",
      "UPDATE_PROC",
      "DELETE_PROC",
      "INSERT_PROC",
      "CONNECTBY_PROC",
      "DO_PROC",
      "MERGE_PROC",
      "BUILD_SCHEMA_PROC",
      "CTE_PROC"
    };

    std::ostringstream oss;
    std::function<bool (XASL_NODE *)> dump_with_id = [xasl_type_string, &oss] (XASL_NODE* node) -> bool
    {
      if (XASL_IS_FLAGED (node, XASL_TOP_MOST_XASL))
	{
	  oss << "QUERY : " << node->query_alias << std::endl;
	}
      oss << "XASL : " << node << " id: " << node->header.id << " type: " << xasl_type_string[node->type] << std::endl;
      return true;
    };
    cubxasl::iterate_xasl_tree<bool> (xasl,dump_with_id,true);

    std::string result = oss.str();
    // the dump holds the query text, which can carry printf conversions such as %n: never pass it as the format
    _er_log_debug (ARG_FILE_LINE, "%s", result.c_str());
  }

  /* like the scan's own figures: the longest clone's time, the clones' page counts added */
  static void merge_oos_reads (OOS_READ_STATS &dst, const OOS_READ_STATS &src)
  {
    if (timercmp (&src.elapsed, &dst.elapsed, >))
      {
	dst.elapsed = src.elapsed;
      }
    dst.fetches += src.fetches;
    dst.ioreads += src.ioreads;
  }

  /* the heap step of a bitmap heap scan a clone ran, into the main thread's scan */
  static void xasl_merge_bitmap_heap_stats (SCAN_STATS *dst, const SCAN_STATS *src)
  {
    dst->bitmap_heap |= src->bitmap_heap;
    if (timercmp (&src->bitmap_heap_time, &dst->bitmap_heap_time, >))
      {
	dst->bitmap_heap_time = src->bitmap_heap_time;
      }
    dst->bitmap_heap_fetches += src->bitmap_heap_fetches;
    dst->bitmap_heap_ioreads += src->bitmap_heap_ioreads;
    dst->bitmap_heap_pages += src->bitmap_heap_pages;
  }

  /* the statistics of one partition of a clone's scan into the main thread's (xasl_merge_stats ()) */
  static void xasl_merge_partition_stats (SCAN_STATS *dst, const SCAN_STATS *src)
  {
    if (timercmp (&src->elapsed_scan, &dst->elapsed_scan, >))
      {
	dst->elapsed_scan = src->elapsed_scan;
      }
    dst->num_fetches += src->num_fetches;
    dst->num_ioreads += src->num_ioreads;
    merge_oos_reads (dst->oos_reads, src->oos_reads);
    dst->read_rows += src->read_rows;
    dst->qualified_rows += src->qualified_rows;
    dst->read_keys += src->read_keys;
    dst->read_ahead_pages += src->read_ahead_pages;
    dst->iss_skips += src->iss_skips;
    dst->iss_sequential = dst->iss_sequential || src->iss_sequential;
    dst->qualified_keys += src->qualified_keys;
    dst->key_qualified_rows += src->key_qualified_rows;
    dst->data_qualified_rows += src->data_qualified_rows;
    if (timercmp (&src->elapsed_lookup, &dst->elapsed_lookup, >))
      {
	dst->elapsed_lookup = src->elapsed_lookup;
      }
    xasl_merge_bitmap_heap_stats (dst, src);
    dst->covered_index = dst->covered_index ? true : src->covered_index;
    dst->multi_range_opt = dst->multi_range_opt ? true : src->multi_range_opt;
    dst->index_skip_scan = dst->index_skip_scan ? true : src->index_skip_scan;
    dst->loose_index_scan = dst->loose_index_scan ? true : src->loose_index_scan;
    dst->noscan = dst->noscan ? src->noscan : false;
    dst->agl = NULL;
  }

  static bool xasl_hash_join_stats_greater (const HASHBUILD_STATS *a_build, const HASHPROBE_STATS *a_probe,
      const HASHBUILD_STATS *b_build, const HASHPROBE_STATS *b_probe)
  {
    if (a_build->build_rows != b_build->build_rows)
      {
	return a_build->build_rows > b_build->build_rows;
      }
    /* -1 when no filter was built: a build of 0 rows that built one still beats a clone that never ran */
    if (a_build->rtf_keys != b_build->rtf_keys)
      {
	return a_build->rtf_keys > b_build->rtf_keys;
      }
    if (a_probe->probe_rows != b_probe->probe_rows)
      {
	return a_probe->probe_rows > b_probe->probe_rows;
      }
    if (a_build->spilled_rows != b_build->spilled_rows)
      {
	return a_build->spilled_rows > b_build->spilled_rows;
      }
    if (a_build->rtf_applied != b_build->rtf_applied)
      {
	return a_build->rtf_applied;
      }
    return a_build->rtf_off > b_build->rtf_off;
  }

  /* the counters are reset at each run, so adding up the clones means nothing: like the serial trace, show one run,
   * and its build and probe together */
  static void xasl_merge_hash_join_stats (ACCESS_SPEC_TYPE *dst_spec, ACCESS_SPEC_TYPE *src_spec)
  {
    HASH_PROBE_SPEC_TYPE *dst_probe = &ACCESS_SPEC_HASH_PROBE_SPEC (dst_spec);
    HASH_PROBE_SPEC_TYPE *src_probe = &ACCESS_SPEC_HASH_PROBE_SPEC (src_spec);

    if (dst_probe->build_xasl == nullptr || src_probe->build_xasl == nullptr
	|| dst_probe->build_xasl->type != HASHBUILD_PROC || src_probe->build_xasl->type != HASHBUILD_PROC)
      {
	return;
      }

    HASHBUILD_STATS *dst_build = &dst_probe->build_xasl->proc.hashbuild.stats;
    const HASHBUILD_STATS *src_build = &src_probe->build_xasl->proc.hashbuild.stats;

    if (xasl_hash_join_stats_greater (src_build, &src_probe->stats, dst_build, &dst_probe->stats))
      {
	*dst_build = *src_build;
	dst_probe->stats = src_probe->stats;
      }
  }

  void xasl_merge_stats (XASL_NODE *src, XASL_NODE *dst)
  {
    std::function<bool (XASL_NODE *)> merge_stats = [dst] (XASL_NODE* src_node) -> bool
    {
      XASL_NODE *dst_node = xasl_find_by_id (dst, src_node->header.id);
      if (dst_node == nullptr)
	{
	  return true;
	}

      if (timercmp (&src_node->xasl_stats.elapsed_time, &dst_node->xasl_stats.elapsed_time, >))
	{
	  dst_node->xasl_stats.elapsed_time = src_node->xasl_stats.elapsed_time;
	}
      dst_node->xasl_stats.fetch_time += src_node->xasl_stats.fetch_time;
      dst_node->xasl_stats.ioreads += src_node->xasl_stats.ioreads;
      dst_node->xasl_stats.fetches += src_node->xasl_stats.fetches;

      /* HS_NONE < HS_ACCEPT_ALL < HS_REJECT_ALL: one clone that gave up hashing keeps the GROUP BY partial */
      if (src_node->groupby_stats.groupby_hash > dst_node->groupby_stats.groupby_hash)
	{
	  dst_node->groupby_stats.groupby_hash = src_node->groupby_stats.groupby_hash;
	}
      dst_node->groupby_stats.groupby_sort = dst_node->groupby_stats.groupby_sort ? true : src_node->groupby_stats.groupby_sort;
      dst_node->groupby_stats.run_groupby = dst_node->groupby_stats.run_groupby ? true : src_node->groupby_stats.run_groupby;
      dst_node->groupby_stats.groupby_pages += src_node->groupby_stats.groupby_pages;
      dst_node->groupby_stats.groupby_ioreads += src_node->groupby_stats.groupby_ioreads;
      dst_node->groupby_stats.rows += src_node->groupby_stats.rows;
      if (timercmp (&src_node->groupby_stats.groupby_time, &dst_node->groupby_stats.groupby_time, >))
	{
	  dst_node->groupby_stats.groupby_time = src_node->groupby_stats.groupby_time;
	}

      /* set operation and hash join nodes have no spec_list */
      if (src_node->spec_list != nullptr && dst_node->spec_list != nullptr)
	{
	  if (timercmp (&src_node->spec_list->s_id.scan_stats.elapsed_scan, &dst_node->spec_list->s_id.scan_stats.elapsed_scan,
			>))
	    {
	      dst_node->spec_list->s_id.scan_stats.elapsed_scan = src_node->spec_list->s_id.scan_stats.elapsed_scan;
	    }
	  dst_node->spec_list->s_id.scan_stats.num_fetches += src_node->spec_list->s_id.scan_stats.num_fetches;
	  dst_node->spec_list->s_id.scan_stats.num_ioreads += src_node->spec_list->s_id.scan_stats.num_ioreads;
	  merge_oos_reads (dst_node->spec_list->s_id.scan_stats.oos_reads, src_node->spec_list->s_id.scan_stats.oos_reads);
	  dst_node->spec_list->s_id.scan_stats.read_rows += src_node->spec_list->s_id.scan_stats.read_rows;
	  dst_node->spec_list->s_id.scan_stats.qualified_rows += src_node->spec_list->s_id.scan_stats.qualified_rows;
	  dst_node->spec_list->s_id.type = dst_node->spec_list->s_id.type == 0 ? src_node->spec_list->s_id.type :
					   dst_node->spec_list->s_id.type;
	  if (timercmp (&src_node->spec_list->s_id.scan_stats.elapsed_lookup,
			&dst_node->spec_list->s_id.scan_stats.elapsed_lookup, >))
	    {
	      dst_node->spec_list->s_id.scan_stats.elapsed_lookup = src_node->spec_list->s_id.scan_stats.elapsed_lookup;
	    }
	  dst_node->spec_list->s_id.scan_stats.read_keys += src_node->spec_list->s_id.scan_stats.read_keys;
	  dst_node->spec_list->s_id.scan_stats.qualified_keys += src_node->spec_list->s_id.scan_stats.qualified_keys;
	  dst_node->spec_list->s_id.scan_stats.key_qualified_rows += src_node->spec_list->s_id.scan_stats.key_qualified_rows;
	  dst_node->spec_list->s_id.scan_stats.data_qualified_rows += src_node->spec_list->s_id.scan_stats.data_qualified_rows;
	  dst_node->spec_list->s_id.scan_stats.read_ahead_pages += src_node->spec_list->s_id.scan_stats.read_ahead_pages;
	  dst_node->spec_list->s_id.scan_stats.iss_skips += src_node->spec_list->s_id.scan_stats.iss_skips;
	  dst_node->spec_list->s_id.scan_stats.iss_sequential = dst_node->spec_list->s_id.scan_stats.iss_sequential
	      || src_node->spec_list->s_id.scan_stats.iss_sequential;
	  xasl_merge_bitmap_heap_stats (&dst_node->spec_list->s_id.scan_stats, &src_node->spec_list->s_id.scan_stats);
	  dst_node->spec_list->s_id.scan_stats.index_skip_scan = dst_node->spec_list->s_id.scan_stats.index_skip_scan ? true :
	      src_node->spec_list->s_id.scan_stats.index_skip_scan;
	  dst_node->spec_list->s_id.scan_stats.loose_index_scan = dst_node->spec_list->s_id.scan_stats.loose_index_scan ? true :
	      src_node->spec_list->s_id.scan_stats.loose_index_scan;
	  dst_node->spec_list->s_id.scan_stats.noscan = dst_node->spec_list->s_id.scan_stats.noscan ? true :
	      src_node->spec_list->s_id.scan_stats.noscan;
	  dst_node->spec_list->s_id.scan_stats.min_max_only_scan = dst_node->spec_list->s_id.scan_stats.min_max_only_scan ? true :
	      src_node->spec_list->s_id.scan_stats.min_max_only_scan;
	  dst_node->spec_list->s_id.scan_stats.covered_index = dst_node->spec_list->s_id.scan_stats.covered_index ? true :
	      src_node->spec_list->s_id.scan_stats.covered_index;
	  dst_node->spec_list->s_id.scan_stats.multi_range_opt = dst_node->spec_list->s_id.scan_stats.multi_range_opt ? true :
	      src_node->spec_list->s_id.scan_stats.multi_range_opt;
	  if (src_node->spec_list->type == TARGET_HASH_PROBE && dst_node->spec_list->type == TARGET_HASH_PROBE)
	    {
	      xasl_merge_hash_join_stats (dst_node->spec_list, src_node->spec_list);
	    }
	  /* agl copy needed..? */

	  /* partition stats copy needed */
	  if (XASL_IS_PER_OUTER_ROW (src_node) && src_node->spec_list->parts != nullptr
	      && dst_node->spec_list->parts != nullptr)
	    {
	      /* a clone walking the partitions per outer row (CBRD-27493, CBRD-27866) scans every partition itself, not
	       * only the one the main thread's scan block iteration opened, so each partition goes to the main thread's
	       * partition of the same class */
	      for (PARTITION_SPEC_TYPE *src_part = src_node->spec_list->parts; src_part != nullptr; src_part = src_part->next)
		{
		  for (PARTITION_SPEC_TYPE *dst_part = dst_node->spec_list->parts; dst_part != nullptr;
		       dst_part = dst_part->next)
		    {
		      if (OID_EQ (&src_part->oid, &dst_part->oid))
			{
			  xasl_merge_partition_stats (&dst_part->scan_stats, &src_part->scan_stats);
			  break;
			}
		    }
		}
	    }
	  else if (dst_node->spec_list->s_id.partition_stats && src_node->spec_list->s_id.partition_stats)
	    {
	      xasl_merge_partition_stats (dst_node->spec_list->s_id.partition_stats,
					  src_node->spec_list->s_id.partition_stats);
	    }
	}

      if (dst_node->sq_cache != nullptr && src_node->sq_cache != nullptr)
	{
	  dst_node->sq_cache->stats.hit += src_node->sq_cache->stats.hit;
	  dst_node->sq_cache->stats.miss += src_node->sq_cache->stats.miss;
	  dst_node->sq_cache->size += src_node->sq_cache->size;
	  dst_node->sq_cache->size_max += src_node->sq_cache->size_max;
	  dst_node->sq_cache->enabled = dst_node->sq_cache->enabled ? true : src_node->sq_cache->enabled;
	}

      if (dst_node->memoize_storage != nullptr && src_node->memoize_storage != nullptr)
	{
	  if (!dst_node->memoize_storage->is_disabled())
	    {
	      dst_node->memoize_storage->set_disabled_flag (src_node->memoize_storage->is_disabled());
	    }
	  dst_node->memoize_storage->hit += src_node->memoize_storage->hit;
	  dst_node->memoize_storage->miss += src_node->memoize_storage->miss;
	  dst_node->memoize_storage->add_size_for_merge_stats (src_node->memoize_storage->get_size_for_merge_stats ());
	}

      if (dst_node->memoize_storage != nullptr && src_node->memoize_storage == nullptr)
	{
	  clear_memoize_storage (nullptr, dst_node);
	}

      return true;
    };
    cubxasl::iterate_xasl_tree<bool> (src,merge_stats,true);
  }
}

