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
#include "memory_private_allocator.hpp"
#include "tsc_timer.h"
#include "memoize.hpp"
#include "porting.h"
#include "query_dump.h"
#include "thread_manager.hpp"

#include "memory_segment.h"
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

    cubmem::string oss (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    std::function<bool (XASL_NODE *)> dump_with_id = [xasl_type_string, &oss] (XASL_NODE * node) -> bool
    {
      char buf[128];
      if (XASL_IS_FLAGED (node, XASL_TOP_MOST_XASL))
	{
	  oss.append ("QUERY : ");
	  if (node->query_alias != NULL)
	    {
	      oss.append (node->query_alias);
	    }
	  oss.push_back ('\n');
	}
      int n = snprintf (buf, sizeof (buf), "XASL : %p id: %d type: %s\n", (void *) node, (int) node->header.id,
			xasl_type_string[node->type]);
      if (n > 0)
	{
	  oss.append (buf, static_cast<size_t> (n < (int) sizeof (buf) ? n : (int) sizeof (buf) - 1));
	}
      return true;
    };
    cubxasl::iterate_xasl_tree<bool> (xasl, dump_with_id, true);

    // the dump holds the query text, which can carry printf conversions such as %n: never pass it as the format
    _er_log_debug (ARG_FILE_LINE, "%s", oss.c_str ());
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

  /* the page batch of a heap scan a clone ran, into the main thread's scan or partition: the pages added, and the reason
   * the trace shows, which is that of a clone that handed a page back when one did */
  static void xasl_merge_batch_stats (SCAN_STATS *dst, const char *&dst_why_not, const SCAN_STATS *src,
				      const char *src_why_not)
  {
    if (src_why_not != nullptr && (dst_why_not == nullptr || src->batch_pages_rowpath > 0))
      {
	dst_why_not = src_why_not;
      }
    dst->batch_pages += src->batch_pages;
    dst->batch_pages_rowpath += src->batch_pages_rowpath;
    dst->batch_pages_offpage += src->batch_pages_offpage;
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

  static void merge_longest (struct timeval &dst, const struct timeval &src)
  {
    if (timercmp (&src, &dst, >))
      {
	dst = src;
      }
  }

  /* Each partition a clone scanned goes to the main thread's partition of the same class; both lists are in the order of
   * pos. A block that only the workers ran (a correlated derived table) has no list in the main thread: it gets a copy,
   * never the clone's list, which the worker frees. The copy is a pruned list like any other: from malloc (), freed with
   * the main thread's spec (qexec_clear_access_spec_list ()), and scanned if the main thread runs the block later. So only
   * with trace on that run skips qexec_prune_spec (). It may: the list depends on no outer row value, and the worker
   * locked the partitions for the same transaction. */
  static void xasl_merge_partitions (ACCESS_SPEC_TYPE *dst, const ACCESS_SPEC_TYPE *src)
  {
    const PARTITION_SPEC_TYPE *src_part;
    PARTITION_SPEC_TYPE *dst_part;

    if (dst->parts == nullptr && src->parts != nullptr && !dst->pruned)
      {
	int cnt = 0;

	for (src_part = src->parts; src_part != nullptr; src_part = src_part->next)
	  {
	    cnt++;
	  }
	dst_part = (PARTITION_SPEC_TYPE *) shmem_calloc_unlimited (SHMEM_ID_PARTITION_CACHE, cnt, sizeof (PARTITION_SPEC_TYPE));
	if (dst_part == nullptr)
	  {
	    /* statistics only: the query goes on without them */
	    return;
	  }
	dst->parts = dst_part;
	dst->pruned = true;
	for (src_part = src->parts; src_part != nullptr; src_part = src_part->next, dst_part++)
	  {
	    COPY_OID (&dst_part->oid, &src_part->oid);
	    HFID_COPY (&dst_part->hfid, &src_part->hfid);
	    if (IS_ANY_INDEX_ACCESS (src->access))
	      {
		/* a heap scan's list has no index: pruningset_to_spec_list () leaves its btid unset */
		BTID_COPY (&dst_part->btid, &src_part->btid);
	      }
	    dst_part->pos = src_part->pos;
	    dst_part->scan_stats = src_part->scan_stats;
	    dst_part->scan_stats.agl = nullptr;
	    dst_part->batch_why_not = src_part->batch_why_not;
	    dst_part->next = (src_part->next != nullptr) ? dst_part + 1 : nullptr;
	  }
	return;
      }

    dst_part = dst->parts;
    for (src_part = src->parts; src_part != nullptr; src_part = src_part->next)
      {
	while (dst_part != nullptr && dst_part->pos < src_part->pos)
	  {
	    dst_part = dst_part->next;
	  }
	if (dst_part != nullptr && src_part->scan_stats.num_fetches > 0 && OID_EQ (&src_part->oid, &dst_part->oid))
	  {
	    xasl_merge_partition_stats (&dst_part->scan_stats, &src_part->scan_stats);
	    xasl_merge_batch_stats (&dst_part->scan_stats, dst_part->batch_why_not, &src_part->scan_stats,
				    src_part->batch_why_not);
	  }
      }
  }

  /* the indexes an aggregate was answered from, copied for a scan that only the workers ran */
  static void xasl_copy_agl (SCAN_STATS *dst, const SCAN_STATS *src)
  {
    SCAN_AGL **tail = &dst->agl;

    if (dst->agl != nullptr)
      {
	return;
      }
    for (const SCAN_AGL *agl = src->agl; agl != nullptr; agl = agl->next)
      {
	SCAN_AGL *copy = (SCAN_AGL *) shmem_alloc_unlimited (SHMEM_ID_PERFMON, sizeof (SCAN_AGL));

	if (copy == nullptr)
	  {
	    return;
	  }
	copy->next = nullptr;
	copy->agg_index_name = shmem_strdup_unlimited (SHMEM_ID_PERFMON, agl->agg_index_name);
	if (copy->agg_index_name == nullptr)
	  {
	    shmem_free (copy);
	    return;
	  }
	*tail = copy;
	tail = &copy->next;
      }
  }

  /* The analytic functions of each run of a block, copied: the trace shows a line for every run. */
  static void xasl_append_analytic_stats (ANALYTIC_STATS **dst, const ANALYTIC_STATS *src)
  {
    while (*dst != nullptr)
      {
	dst = & (*dst)->next;
      }
    for (; src != nullptr; src = src->next)
      {
	ANALYTIC_STATS *copy = (ANALYTIC_STATS *) shmem_alloc_unlimited (SHMEM_ID_PERFMON, sizeof (ANALYTIC_STATS));

	if (copy == nullptr)
	  {
	    return;
	  }
	*copy = *src;
	copy->next = nullptr;
	*dst = copy;
	dst = &copy->next;
      }
  }

  /* what the trace reads from the scan itself, for a scan the main thread did not open */
  static void xasl_merge_scan_method (SCAN_ID *dst, const SCAN_ID *src)
  {
    if (dst->status != S_CLOSED || dst->type != src->type)
      {
	return;
      }
    if (src->type == S_INDX_SCAN && src->scan_stats.num_fetches > 0)
      {
	dst->s.isid.need_count_only = src->s.isid.need_count_only;
      }
    else if (src->type == S_LIST_SCAN && src->scan_stats.read_rows > 0)
      {
	/* the type alone: the main thread's scan has no hash table to free */
	dst->s.llsid.hlsid.hash_list_scan_type = src->s.llsid.hlsid.hash_list_scan_type;
      }
  }

  /* The rows and pages of a GROUP BY and an ORDER BY are those of the block's last run, so the clones' do not add up:
   * like the serial trace, show one run, the largest, with the longest time. The page batch counts over the runs, so its
   * rows add up. */
  static void xasl_merge_groupby_stats (GROUPBY_STATS *dst, const GROUPBY_STATS *src)
  {
    const GROUPBY_STATS before = *dst;
    struct timeval longest = dst->groupby_time;
    /* HS_NONE < HS_ACCEPT_ALL < HS_REJECT_ALL: one clone that gave up hashing keeps the GROUP BY partial */
    AGGREGATE_HASH_STATE hash_state = MAX (dst->groupby_hash, src->groupby_hash);

    merge_longest (longest, src->groupby_time);
    if (src->run_groupby && (!dst->run_groupby || src->read_rows > dst->read_rows))
      {
	*dst = *src;
      }
    dst->groupby_time = longest;
    dst->groupby_hash = hash_state;
    dst->batch_rows = before.batch_rows + src->batch_rows;
    dst->batch_rows_rowpath = before.batch_rows_rowpath + src->batch_rows_rowpath;
    dst->batch_groups_cached = before.batch_groups_cached + src->batch_groups_cached;
    dst->batch_flushes = before.batch_flushes + src->batch_flushes;
    dst->batch_clears = before.batch_clears + src->batch_clears;
    dst->batch_time = before.batch_time;
    merge_longest (dst->batch_time, src->batch_time);
  }

  static void xasl_merge_orderby_stats (ORDERBY_STATS *dst, const ORDERBY_STATS *src)
  {
    struct timeval longest = dst->orderby_time;

    merge_longest (longest, src->orderby_time);
    if ((src->orderby_filesort || src->orderby_topnsort)
	&& ((!dst->orderby_filesort && !dst->orderby_topnsort) || src->orderby_pages > dst->orderby_pages))
      {
	*dst = *src;
      }
    dst->orderby_time = longest;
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

  /* The compiled programs of a clone die with it: under ;plan detail the main thread keeps the lines of one clone for the
   * trace's plan section (qdump_print_plan_detail_text ()), of one that took a page into the batch when one did. Called
   * before the clone's pages are added. */
  static void xasl_keep_expr_compile_dump (XASL_NODE *dst_node, XASL_NODE *src_node)
  {
#if defined (SERVER_MODE)
    ACCESS_SPEC_TYPE *dst = dst_node->spec_list;
    char *buf = nullptr;
    size_t len = 0;
    FILE *fp;

    if (!thread_get_thread_entry_info ()->trace_plan_detail
	|| (dst->px_expr_compile_dump != nullptr
	    && (dst->s_id.scan_stats.batch_pages > 0 || src_node->spec_list->s_id.scan_stats.batch_pages == 0)))
      {
	return;
      }
    fp = port_open_memstream (&buf, &len);
    if (fp == nullptr)
      {
	return;
      }
    /* with the indent of trace_handler::add_expr_compile_dump (), which the plan section takes off */
    qdump_print_expr_compile_text (fp, src_node, 2, " [px worker]");
    port_close_memstream (fp, &buf, &len);
    if (buf != nullptr && buf[0] != '\0')
      {
	std::swap (dst->px_expr_compile_dump, buf);
      }
    port_free_memstream (buf);
#endif /* SERVER_MODE */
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

      dst_node->func_stats.time += src_node->func_stats.time;
      dst_node->func_stats.fetches += src_node->func_stats.fetches;
      dst_node->func_stats.ioreads += src_node->func_stats.ioreads;
      dst_node->func_stats.calls += src_node->func_stats.calls;

      xasl_merge_groupby_stats (&dst_node->groupby_stats, &src_node->groupby_stats);
      xasl_merge_orderby_stats (&dst_node->orderby_stats, &src_node->orderby_stats);
      xasl_append_analytic_stats (&dst_node->analytic_stats, src_node->analytic_stats);

      /* set operation and hash join nodes have no spec_list */
      if (src_node->spec_list != nullptr && dst_node->spec_list != nullptr)
	{
	  xasl_keep_expr_compile_dump (dst_node, src_node);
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
	  if (src_node->spec_list->s_id.type == S_HEAP_SCAN && dst_node->spec_list->s_id.type == S_HEAP_SCAN)
	    {
	      xasl_merge_batch_stats (&dst_node->spec_list->s_id.scan_stats, dst_node->spec_list->s_id.s.hsid.batch_why_not,
				      &src_node->spec_list->s_id.scan_stats, src_node->spec_list->s_id.s.hsid.batch_why_not);
	    }
	  if (src_node->spec_list->type == TARGET_HASH_PROBE && dst_node->spec_list->type == TARGET_HASH_PROBE)
	    {
	      xasl_merge_hash_join_stats (dst_node->spec_list, src_node->spec_list);
	    }
	  merge_longest (dst_node->spec_list->s_id.scan_stats.elapsed_hash_build,
			 src_node->spec_list->s_id.scan_stats.elapsed_hash_build);
	  xasl_merge_scan_method (&dst_node->spec_list->s_id, &src_node->spec_list->s_id);
	  xasl_copy_agl (&dst_node->spec_list->s_id.scan_stats, &src_node->spec_list->s_id.scan_stats);
	  xasl_merge_partitions (dst_node->spec_list, src_node->spec_list);
	}

      if (dst_node->sq_cache != nullptr && src_node->sq_cache != nullptr)
	{
	  dst_node->sq_cache->stats.hit += src_node->sq_cache->stats.hit;
	  dst_node->sq_cache->stats.miss += src_node->sq_cache->stats.miss;
	  dst_node->sq_cache->size += src_node->sq_cache->size;
	  dst_node->sq_cache->size_max += src_node->sq_cache->size_max;
	  dst_node->sq_cache->enabled = dst_node->sq_cache->enabled ? true : src_node->sq_cache->enabled;
	}

      if (dst_node->spec_list != nullptr && dst_node->spec_list->s_id.status == S_CLOSED)
	{
	  /* An inner of a block that runs once per outer row, which the main thread is not in: each run has a storage of
	   * its own, so show one run, the one with the most hits. The main thread's own last run is still in its storage,
	   * and the trace compares the two. A clone without a storage may not have run the block. */
	  if (src_node->memoize_storage != nullptr && src_node->memoize_storage->hit > dst_node->memoize_stats.hit)
	    {
	      memoize_get_stats (src_node->memoize_storage, &dst_node->memoize_stats);
	    }
	}
      else if (dst_node->memoize_storage != nullptr && src_node->memoize_storage != nullptr)
	{
	  if (!dst_node->memoize_storage->is_disabled())
	    {
	      dst_node->memoize_storage->set_disabled_flag (src_node->memoize_storage->is_disabled());
	    }
	  dst_node->memoize_storage->hit += src_node->memoize_storage->hit;
	  dst_node->memoize_storage->miss += src_node->memoize_storage->miss;
	  merge_longest (dst_node->memoize_storage->m_elapsed_time, src_node->memoize_storage->m_elapsed_time);
	  dst_node->memoize_storage->add_size_for_merge_stats (src_node->memoize_storage->get_size_for_merge_stats ());
	}
      else if (dst_node->memoize_storage != nullptr)
	{
	  clear_memoize_storage (nullptr, dst_node);
	}

      return true;
    };
    cubxasl::iterate_xasl_tree<bool> (src,merge_stats,true);
  }
}

