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
 * px_scan_trace_handler.cpp
 */

#include "px_scan_trace_handler.hpp"
#include "expr_batch.h"
#include "scan_manager.h"
#include "perf_monitor.h"
#include "query_dump.h"
#include "query_hash_lookup.hpp"
#include "system_parameter.h"
#include "tsc_timer.h"
#include "xasl_iteration.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace parallel_scan
{
  /* the workers' OOS reads: their page counts added, the longest worker's time, as the scan's time is the leader's */
  static void add_workers_oos_reads (OOS_READ_STATS &total, const OOS_READ_STATS &worker, struct timeval &longest)
  {
    total.fetches += worker.fetches;
    total.ioreads += worker.ioreads;
    if (timercmp (&worker.elapsed, &longest, >))
      {
	longest = worker.elapsed;
      }
  }

  void trace_handler::add_trace (UINT64 fetches, UINT64 ioreads, UINT64 fetch_time, const OOS_READ_STATS &oos_reads,
				 SCAN_ID *scan_id, struct timeval elapsed_time)
  {
    child_stats cs = {};
    cs.fetches = fetches;
    cs.ioreads = ioreads;
    cs.fetch_time = fetch_time;
    cs.oos_reads = oos_reads;
    cs.read_rows = scan_id->scan_stats.read_rows;
    cs.qualified_rows = scan_id->scan_stats.qualified_rows;
    cs.elapsed_time = elapsed_time;
    if (scan_id->type == S_HEAP_SCAN)
      {
	cs.batch_pages = scan_id->scan_stats.batch_pages;
	cs.batch_pages_rowpath = scan_id->scan_stats.batch_pages_rowpath;
	cs.batch_pages_offpage = scan_id->scan_stats.batch_pages_offpage;
	cs.batch_why_not = scan_id->s.hsid.batch_why_not;
      }
    if (scan_id->type == S_INDX_SCAN)
      {
	cs.read_keys = scan_id->scan_stats.read_keys;
	cs.read_ahead_pages = scan_id->scan_stats.read_ahead_pages;
	cs.qualified_keys = scan_id->scan_stats.qualified_keys;
	cs.key_qualified_rows = scan_id->scan_stats.key_qualified_rows;
	cs.data_qualified_rows = scan_id->scan_stats.data_qualified_rows;
	cs.elapsed_lookup = scan_id->scan_stats.elapsed_lookup;
	cs.covered_index = scan_id->scan_stats.covered_index;
	cs.multi_range_opt = scan_id->scan_stats.multi_range_opt;
	cs.bitmap_heap = scan_id->scan_stats.bitmap_heap;
	cs.bitmap_time = scan_id->scan_stats.bitmap_heap_time;
	cs.bitmap_fetches = scan_id->scan_stats.bitmap_heap_fetches;
	cs.bitmap_ioreads = scan_id->scan_stats.bitmap_heap_ioreads;
	cs.bitmap_pages = scan_id->scan_stats.bitmap_heap_pages;
	cs.iss_skips = scan_id->scan_stats.iss_skips;
	cs.index_skip_scan = scan_id->scan_stats.index_skip_scan;
	cs.loose_index_scan = scan_id->scan_stats.loose_index_scan;
	cs.need_count_only = scan_id->s.isid.need_count_only;
      }
    std::lock_guard<std::mutex> lock (m_stats_mutex);
    m_stats.push_back (cs);
  }

  trace_handler::~trace_handler ()
  {
    free (m_px_stats);
  }

  void trace_handler::add_px_stats (const UINT64 *worker_stats)
  {
    std::lock_guard<std::mutex> lock (m_stats_mutex);

    if (m_px_stats == nullptr)
      {
	m_px_stats = (UINT64 *) calloc (perfmon_get_number_of_statistic_values (), sizeof (UINT64));
	if (m_px_stats == nullptr)
	  {
	    /* statistics only: the query goes on without this worker's counters */
	    return;
	  }
      }
    perfmon_merge_values (m_px_stats, worker_stats);
  }

  void trace_handler::merge_stats (THREAD_ENTRY *thread_p, SCAN_STATS *scan_stats)
  {
    std::lock_guard<std::mutex> lock (m_stats_mutex);

    if (m_merged)
      {
	return;
      }
    m_merged = true;

    /* Everything the workers counted (page fixes, SP calls, ...) goes to the leader's own counters while the
     * leader is still inside qexec_execute_query (), so its xasl stats, func stats and the transaction's
     * statistics include the workers' share. Zeroed after merging so a re-opened scan (the next partition)
     * merges only its own. */
    if (m_px_stats != nullptr)
      {
	perfmon_add_values_to_local (thread_p, m_px_stats);
	memset (m_px_stats, 0, perfmon_get_number_of_statistic_values () * sizeof (UINT64));
      }
    /* the workers start the heap step of a scan through a bitmap together: the longest one is the step's time */
    struct timeval bitmap_time = {0, 0};
    struct timeval oos_longest = {};

    for (auto &stat : m_stats)
      {
	add_workers_oos_reads (scan_stats->oos_reads, stat.oos_reads, oos_longest);
	scan_stats->read_rows += stat.read_rows;
	scan_stats->qualified_rows += stat.qualified_rows;
	scan_stats->num_ioreads += stat.ioreads;
	scan_stats->num_fetches += stat.fetches;
	scan_stats->read_keys += stat.read_keys;
	scan_stats->read_ahead_pages += stat.read_ahead_pages;
	scan_stats->qualified_keys += stat.qualified_keys;
	scan_stats->key_qualified_rows += stat.key_qualified_rows;
	scan_stats->data_qualified_rows += stat.data_qualified_rows;
	TSC_ADD_TIMEVAL (scan_stats->elapsed_lookup, stat.elapsed_lookup);
	scan_stats->covered_index = scan_stats->covered_index || stat.covered_index;
	scan_stats->multi_range_opt = scan_stats->multi_range_opt || stat.multi_range_opt;
	scan_stats->bitmap_heap = MAX (scan_stats->bitmap_heap, stat.bitmap_heap);
	scan_stats->bitmap_heap_fetches += stat.bitmap_fetches;
	scan_stats->bitmap_heap_ioreads += stat.bitmap_ioreads;
	scan_stats->bitmap_heap_pages += stat.bitmap_pages;
	if (timercmp (&stat.bitmap_time, &bitmap_time, >))
	  {
	    bitmap_time = stat.bitmap_time;
	  }
	scan_stats->iss_skips += stat.iss_skips;
	scan_stats->index_skip_scan = scan_stats->index_skip_scan || stat.index_skip_scan;
	scan_stats->loose_index_scan = scan_stats->loose_index_scan || stat.loose_index_scan;
      }
    TSC_ADD_TIMEVAL (scan_stats->bitmap_heap_time, bitmap_time);
    TSC_ADD_TIMEVAL (scan_stats->oos_reads.elapsed, oos_longest);
    /* merged after the leader's last next (): its scan time is complete here */
    scan_bound_oos_read_time (&scan_stats->oos_reads, &scan_stats->elapsed_scan);
  }

  void trace_handler::add_expr_compile_dump (xasl_node *xasl, SCAN_ID *scan_id)
  {
    char *buf = nullptr;
    size_t len = 0;
    FILE *fp;
    /* the expression lines' batch decision is this worker's (qdump_print_expr_batch_text ()): one that took no page
     * -- an empty share of the pages, which also ends first -- would show the row path for a scan that ran the
     * batch */
    bool paged = (scan_id != NULL && scan_id->type == S_HEAP_SCAN && scan_id->scan_stats.batch_pages > 0);

    /* Only for a session that shows its plans in detail (;plan detail, the worker inherits the
     * flag with on_trace): the listing goes to the trace's plan section, never to the statistics.
     * What a worker has to report depends on how far it got: the first worker to finalize claims
     * this slot, and one that finished before its aggregate operands were compiled reports fewer
     * sections than one that ran rows -- a plan section a test answer carries only with the
     * details asked for.  A worker that took a page takes the slot over from one that took none. */
    if (!thread_get_thread_entry_info ()->trace_plan_detail)
      {
	return;
      }

    {
      std::lock_guard<std::mutex> lock (m_stats_mutex);
      if (!m_expr_compile_dump.empty () && (m_expr_compile_dump_paged || !paged))
	{
	  return;
	}
    }
    /* rendered with indent 2 (a "%*c" of width 0 still prints a space, so 0 would put the summary lines one column off
     * their step lines); the plan section takes the 2 off and re-indents every line under the scan */
    fp = open_memstream (&buf, &len);
    if (fp == nullptr)
      {
	return;
      }
    if (scan_id != NULL && scan_id->type == S_HEAP_SCAN && scan_id->s.hsid.batch_plan != NULL)
      {
	/* the worker's plan is still alive (its scan has not ended): its shape for the expression lines */
	expr_batch_plan_shape (scan_id->s.hsid.batch_plan, &scan_id->s.hsid.batch_shape);
      }
    qdump_print_expr_compile_text (fp, xasl, 2, " [px worker]");
    if (scan_id != NULL && scan_id->type == S_HEAP_SCAN
	&& (scan_id->s.hsid.batch_plan != NULL || scan_id->s.hsid.batch_why_not != NULL))
      {
	/* the page batch's shape on this worker's scan (expr_batch.h), beside the compiler's sections; its page
	 * counts are on the scan's statistics line, per worker */
	expr_batch_dump (fp, scan_id->s.hsid.batch_plan, scan_id->s.hsid.batch_why_not, 2);
      }
    fclose (fp);
    if (buf != nullptr)
      {
	if (len > 0)
	  {
	    std::lock_guard<std::mutex> lock (m_stats_mutex);
	    if (m_expr_compile_dump.empty () || (!m_expr_compile_dump_paged && paged))
	      {
		m_expr_compile_dump.assign (buf, len);
		m_expr_compile_dump_paged = paged;
	      }
	  }
	free (buf);
      }
  }

  void trace_handler::clear()
  {
    std::lock_guard<std::mutex> lock (m_stats_mutex);
    m_stats.clear();
    m_expr_compile_dump.clear();
    m_expr_compile_dump_paged = false;
    m_merged = false;
    m_topnsort_used.store (false, std::memory_order_relaxed);   // per-reopen reset, matches m_stats.clear()
  }

  void accumulative_trace_storage::add_stats (trace_handler &trace_handler)
  {
    struct timeval bitmap_time = {0, 0};
    struct timeval oos_longest = {};

    // accumulative m_topnsort_used: no in-place reset; storage freed+realloc'd per top-level exec in qexec_clear_access_spec_list. worker per-reopen reset = trace_handler::clear().
    m_topnsort_used = m_topnsort_used || trace_handler.is_topnsort_used();
    if (m_expr_compile_dump.empty ()
	|| (!m_expr_compile_dump_paged && trace_handler.m_expr_compile_dump_paged))
      {
	/* the same preference as trace_handler::add_expr_compile_dump (): a listing of a worker that took a page */
	m_expr_compile_dump = trace_handler.m_expr_compile_dump;
	m_expr_compile_dump_paged = trace_handler.m_expr_compile_dump_paged;
      }
    if (!m_is_initialized)
      {
	m_stats.resize (trace_handler.m_stats.size());
	for (size_t i = 0; i < m_stats.size(); i++)
	  {
	    m_stats[i] = trace_handler.m_stats[i];
	    add_workers_oos_reads (m_stats_last.oos_reads, trace_handler.m_stats[i].oos_reads, oos_longest);
	    m_stats_last.fetches += trace_handler.m_stats[i].fetches;
	    m_stats_last.ioreads += trace_handler.m_stats[i].ioreads;
	    m_stats_last.read_rows += trace_handler.m_stats[i].read_rows;
	    m_stats_last.qualified_rows += trace_handler.m_stats[i].qualified_rows;
	    m_stats_last.read_keys += trace_handler.m_stats[i].read_keys;
	    m_stats_last.read_ahead_pages += trace_handler.m_stats[i].read_ahead_pages;
	    m_stats_last.qualified_keys += trace_handler.m_stats[i].qualified_keys;
	    m_stats_last.key_qualified_rows += trace_handler.m_stats[i].key_qualified_rows;
	    m_stats_last.data_qualified_rows += trace_handler.m_stats[i].data_qualified_rows;
	    m_stats_last.covered_index = m_stats_last.covered_index || trace_handler.m_stats[i].covered_index;
	    m_stats_last.multi_range_opt = m_stats_last.multi_range_opt || trace_handler.m_stats[i].multi_range_opt;
	    m_stats_last.bitmap_heap = MAX (m_stats_last.bitmap_heap, trace_handler.m_stats[i].bitmap_heap);
	    m_stats_last.bitmap_fetches += trace_handler.m_stats[i].bitmap_fetches;
	    m_stats_last.bitmap_ioreads += trace_handler.m_stats[i].bitmap_ioreads;
	    m_stats_last.bitmap_pages += trace_handler.m_stats[i].bitmap_pages;
	    if (timercmp (&trace_handler.m_stats[i].bitmap_time, &bitmap_time, >))
	      {
		bitmap_time = trace_handler.m_stats[i].bitmap_time;
	      }
	    m_stats_last.iss_skips += trace_handler.m_stats[i].iss_skips;
	    m_stats_last.index_skip_scan = m_stats_last.index_skip_scan || trace_handler.m_stats[i].index_skip_scan;
	    m_stats_last.loose_index_scan = m_stats_last.loose_index_scan || trace_handler.m_stats[i].loose_index_scan;
	    m_stats_last.need_count_only = m_stats_last.need_count_only || trace_handler.m_stats[i].need_count_only;
	  }
	m_is_initialized = true;
      }
    else
      {
	if (m_stats.size() < trace_handler.m_stats.size())
	  {
	    size_t old_size = m_stats.size();
	    m_stats.resize (trace_handler.m_stats.size());
	    for (size_t i = old_size; i < m_stats.size(); i++)
	      {
		m_stats[i] = {};
	      }
	  }
	/* partition workers may shrink; bound by current size to avoid OOB. */
	for (size_t i = 0; i < trace_handler.m_stats.size(); i++)
	  {
	    m_stats[i].fetches += trace_handler.m_stats[i].fetches;
	    m_stats[i].ioreads += trace_handler.m_stats[i].ioreads;
	    m_stats[i].fetch_time += trace_handler.m_stats[i].fetch_time;
	    add_workers_oos_reads (m_stats_last.oos_reads, trace_handler.m_stats[i].oos_reads, oos_longest);
	    m_stats[i].read_rows += trace_handler.m_stats[i].read_rows;
	    m_stats[i].qualified_rows += trace_handler.m_stats[i].qualified_rows;
	    TSC_ADD_TIMEVAL (m_stats[i].elapsed_time, trace_handler.m_stats[i].elapsed_time);
	    m_stats[i].batch_pages += trace_handler.m_stats[i].batch_pages;
	    m_stats[i].batch_pages_rowpath += trace_handler.m_stats[i].batch_pages_rowpath;
	    m_stats[i].batch_pages_offpage += trace_handler.m_stats[i].batch_pages_offpage;
	    if (trace_handler.m_stats[i].batch_why_not != NULL)
	      {
		m_stats[i].batch_why_not = trace_handler.m_stats[i].batch_why_not;
	      }
	    m_stats[i].read_keys += trace_handler.m_stats[i].read_keys;
	    m_stats[i].read_ahead_pages += trace_handler.m_stats[i].read_ahead_pages;
	    m_stats[i].qualified_keys += trace_handler.m_stats[i].qualified_keys;
	    m_stats[i].key_qualified_rows += trace_handler.m_stats[i].key_qualified_rows;
	    m_stats[i].data_qualified_rows += trace_handler.m_stats[i].data_qualified_rows;
	    TSC_ADD_TIMEVAL (m_stats[i].elapsed_lookup, trace_handler.m_stats[i].elapsed_lookup);
	    m_stats[i].covered_index = m_stats[i].covered_index || trace_handler.m_stats[i].covered_index;
	    m_stats[i].multi_range_opt = m_stats[i].multi_range_opt || trace_handler.m_stats[i].multi_range_opt;
	    m_stats[i].bitmap_heap = MAX (m_stats[i].bitmap_heap, trace_handler.m_stats[i].bitmap_heap);
	    TSC_ADD_TIMEVAL (m_stats[i].bitmap_time, trace_handler.m_stats[i].bitmap_time);
	    m_stats[i].bitmap_fetches += trace_handler.m_stats[i].bitmap_fetches;
	    m_stats[i].bitmap_ioreads += trace_handler.m_stats[i].bitmap_ioreads;
	    m_stats[i].bitmap_pages += trace_handler.m_stats[i].bitmap_pages;
	    m_stats[i].iss_skips += trace_handler.m_stats[i].iss_skips;
	    m_stats[i].index_skip_scan = m_stats[i].index_skip_scan || trace_handler.m_stats[i].index_skip_scan;
	    m_stats[i].loose_index_scan = m_stats[i].loose_index_scan || trace_handler.m_stats[i].loose_index_scan;
	    m_stats[i].need_count_only = m_stats[i].need_count_only || trace_handler.m_stats[i].need_count_only;
	    m_stats_last.fetches += trace_handler.m_stats[i].fetches;
	    m_stats_last.ioreads += trace_handler.m_stats[i].ioreads;
	    m_stats_last.read_rows += trace_handler.m_stats[i].read_rows;
	    m_stats_last.qualified_rows += trace_handler.m_stats[i].qualified_rows;
	    m_stats_last.read_keys += trace_handler.m_stats[i].read_keys;
	    m_stats_last.read_ahead_pages += trace_handler.m_stats[i].read_ahead_pages;
	    m_stats_last.qualified_keys += trace_handler.m_stats[i].qualified_keys;
	    m_stats_last.key_qualified_rows += trace_handler.m_stats[i].key_qualified_rows;
	    m_stats_last.data_qualified_rows += trace_handler.m_stats[i].data_qualified_rows;
	    m_stats_last.covered_index = m_stats_last.covered_index || trace_handler.m_stats[i].covered_index;
	    m_stats_last.multi_range_opt = m_stats_last.multi_range_opt || trace_handler.m_stats[i].multi_range_opt;
	    m_stats_last.bitmap_heap = MAX (m_stats_last.bitmap_heap, trace_handler.m_stats[i].bitmap_heap);
	    m_stats_last.bitmap_fetches += trace_handler.m_stats[i].bitmap_fetches;
	    m_stats_last.bitmap_ioreads += trace_handler.m_stats[i].bitmap_ioreads;
	    m_stats_last.bitmap_pages += trace_handler.m_stats[i].bitmap_pages;
	    if (timercmp (&trace_handler.m_stats[i].bitmap_time, &bitmap_time, >))
	      {
		bitmap_time = trace_handler.m_stats[i].bitmap_time;
	      }
	    m_stats_last.iss_skips += trace_handler.m_stats[i].iss_skips;
	    m_stats_last.index_skip_scan = m_stats_last.index_skip_scan || trace_handler.m_stats[i].index_skip_scan;
	    m_stats_last.loose_index_scan = m_stats_last.loose_index_scan || trace_handler.m_stats[i].loose_index_scan;
	    m_stats_last.need_count_only = m_stats_last.need_count_only || trace_handler.m_stats[i].need_count_only;
	  }
      }
    TSC_ADD_TIMEVAL (m_stats_last.bitmap_time, bitmap_time);
    TSC_ADD_TIMEVAL (m_stats_last.oos_reads.elapsed, oos_longest);
  }

  void accumulative_trace_storage::set_last_partition_stats (SCAN_STATS *partition_stats)
  {
    /* add to partition_stats (preserving leader deltas and any prior passes) and clear for the next partition */
    partition_stats->num_fetches += m_stats_last.fetches;
    partition_stats->num_ioreads += m_stats_last.ioreads;
    partition_stats->oos_reads.fetches += m_stats_last.oos_reads.fetches;
    partition_stats->oos_reads.ioreads += m_stats_last.oos_reads.ioreads;
    TSC_ADD_TIMEVAL (partition_stats->oos_reads.elapsed, m_stats_last.oos_reads.elapsed);
    scan_bound_oos_read_time (&partition_stats->oos_reads, &partition_stats->elapsed_scan);
    partition_stats->read_rows += m_stats_last.read_rows;
    partition_stats->qualified_rows += m_stats_last.qualified_rows;
    if (m_scan_type == SCAN_TYPE::INDEX)
      {
	partition_stats->read_keys += m_stats_last.read_keys;
	partition_stats->read_ahead_pages += m_stats_last.read_ahead_pages;
	partition_stats->qualified_keys += m_stats_last.qualified_keys;
	partition_stats->key_qualified_rows += m_stats_last.key_qualified_rows;
	partition_stats->data_qualified_rows += m_stats_last.data_qualified_rows;
	partition_stats->covered_index = partition_stats->covered_index || m_stats_last.covered_index;
	/* a partition read through a bitmap shows its heap step as the scan does */
	partition_stats->bitmap_heap = MAX (partition_stats->bitmap_heap, m_stats_last.bitmap_heap);
	TSC_ADD_TIMEVAL (partition_stats->bitmap_heap_time, m_stats_last.bitmap_time);
	partition_stats->bitmap_heap_fetches += m_stats_last.bitmap_fetches;
	partition_stats->bitmap_heap_ioreads += m_stats_last.bitmap_ioreads;
	partition_stats->bitmap_heap_pages += m_stats_last.bitmap_pages;
	partition_stats->multi_range_opt = partition_stats->multi_range_opt || m_stats_last.multi_range_opt;
	partition_stats->iss_skips += m_stats_last.iss_skips;
	partition_stats->index_skip_scan = partition_stats->index_skip_scan || m_stats_last.index_skip_scan;
	partition_stats->loose_index_scan = partition_stats->loose_index_scan || m_stats_last.loose_index_scan;
      }
    m_stats_last = {};
  }

  /* the workers' line under the heap step of a scan through a bitmap */
  void accumulative_trace_storage::dump_bitmap_heap_stats_text (FILE *fp, int indent)
  {
    UINT64 min_time = std::numeric_limits<UINT64>::max(), max_time = 0;
    UINT64 min_pages = std::numeric_limits<UINT64>::max(), max_pages = 0;
    UINT64 min_rows = std::numeric_limits<UINT64>::max(), max_rows = 0;

    if (m_stats.empty())
      {
	return;
      }
    for (size_t i = 0; i < m_stats.size(); i++)
      {
	min_time = std::min (min_time, (UINT64) (TO_MSEC (m_stats[i].bitmap_time)));
	max_time = std::max (max_time, (UINT64) (TO_MSEC (m_stats[i].bitmap_time)));
	min_pages = std::min (min_pages, m_stats[i].bitmap_pages);
	max_pages = std::max (max_pages, m_stats[i].bitmap_pages);
	min_rows = std::min (min_rows, m_stats[i].data_qualified_rows);
	max_rows = std::max (max_rows, m_stats[i].data_qualified_rows);
      }
    fprintf (fp, "\n%*c(parallel workers: %d, heap time: %lu..%lu, pages: %lu..%lu, rows: %lu..%lu)", indent, ' ',
	     (int) m_stats.size(), min_time, max_time, min_pages, max_pages, min_rows, max_rows);
  }

  void accumulative_trace_storage::dump_stats_text (FILE *fp, int indent, char *class_name)
  {
    int parallel_workers = m_stats.size();
    const char *result_type_str = m_result_type == RESULT_TYPE::MERGEABLE_LIST ? "mergeable list" :
				  m_result_type == RESULT_TYPE::XASL_SNAPSHOT ? "row by row" :
				  m_result_type == RESULT_TYPE::BUILDVALUE_OPT ? "buildvalue" : "unknown";
    const char *scan_type_str = m_scan_type == SCAN_TYPE::INDEX ? "index" :
				m_scan_type == SCAN_TYPE::LIST ? "temp" : "heap";
    if (m_stats.empty())
      {
	fprintf (fp, "\n%*c(parallel workers: 0", indent, ' ');
	fprintf (fp, ", %s time: 0..0", scan_type_str);
	if (m_scan_type == SCAN_TYPE::INDEX)
	  {
	    fprintf (fp, ", readkeys: 0..0");
	    fprintf (fp, ", filteredkeys: 0..0");
	    fprintf (fp, ", rows: 0..0");
	    fprintf (fp, ", gather: %s", result_type_str);
	    fprintf (fp, ")");
	    fprintf (fp, " (lookup time: 0..0, rows: 0..0)");
	  }
	else
	  {
	    fprintf (fp, ", readrows: 0..0");
	    fprintf (fp, ", rows: 0..0");
	    fprintf (fp, ", gather: %s", result_type_str);
	    fprintf (fp, ")");
	  }
	return;
      }
    UINT64 min_elapsed_scan = std::numeric_limits<UINT64>::max();
    UINT64 max_elapsed_scan = 0;
    UINT64 min_read_rows = std::numeric_limits<UINT64>::max();
    UINT64 max_read_rows = 0;
    UINT64 min_qualified_rows = std::numeric_limits<UINT64>::max();
    UINT64 max_qualified_rows = 0;
    UINT64 min_read_keys = std::numeric_limits<UINT64>::max();
    UINT64 max_read_keys = 0;
    UINT64 min_qualified_keys = std::numeric_limits<UINT64>::max();
    UINT64 max_qualified_keys = 0;
    UINT64 min_key_qualified_rows = std::numeric_limits<UINT64>::max();
    UINT64 max_key_qualified_rows = 0;
    UINT64 min_lookup = std::numeric_limits<UINT64>::max();
    UINT64 max_lookup = 0;
    UINT64 min_data_qualified_rows = std::numeric_limits<UINT64>::max();
    UINT64 max_data_qualified_rows = 0;
    int any_bitmap = 0;
    bool any_covered = false, any_mro = false, any_iss = false, any_lis = false, any_count_only = false;
    for (size_t i = 0; i < m_stats.size(); i++)
      {
	/* the heap step of a scan through a bitmap is shown as a scan of its own */
	const UINT64 elapsed_scan = (UINT64) (TO_MSEC (m_stats[i].elapsed_time) - TO_MSEC (m_stats[i].bitmap_time));

	min_elapsed_scan = std::min (min_elapsed_scan, elapsed_scan);
	max_elapsed_scan = std::max (max_elapsed_scan, elapsed_scan);
	min_read_rows = std::min (min_read_rows, m_stats[i].read_rows);
	max_read_rows = std::max (max_read_rows, m_stats[i].read_rows);
	min_qualified_rows = std::min (min_qualified_rows, m_stats[i].qualified_rows);
	max_qualified_rows = std::max (max_qualified_rows, m_stats[i].qualified_rows);
	min_read_keys = std::min (min_read_keys, m_stats[i].read_keys);
	max_read_keys = std::max (max_read_keys, m_stats[i].read_keys);
	min_qualified_keys = std::min (min_qualified_keys, m_stats[i].qualified_keys);
	max_qualified_keys = std::max (max_qualified_keys, m_stats[i].qualified_keys);
	min_key_qualified_rows = std::min (min_key_qualified_rows, m_stats[i].key_qualified_rows);
	max_key_qualified_rows = std::max (max_key_qualified_rows, m_stats[i].key_qualified_rows);
	min_lookup = std::min (min_lookup, (UINT64) (TO_MSEC (m_stats[i].elapsed_lookup)));
	max_lookup = std::max (max_lookup, (UINT64) (TO_MSEC (m_stats[i].elapsed_lookup)));
	min_data_qualified_rows = std::min (min_data_qualified_rows, m_stats[i].data_qualified_rows);
	max_data_qualified_rows = std::max (max_data_qualified_rows, m_stats[i].data_qualified_rows);
	any_covered = any_covered || m_stats[i].covered_index;
	any_mro = any_mro || m_stats[i].multi_range_opt;
	any_bitmap = MAX (any_bitmap, m_stats[i].bitmap_heap);
	any_iss = any_iss || m_stats[i].index_skip_scan;
	any_lis = any_lis || m_stats[i].loose_index_scan;
	any_count_only = any_count_only || m_stats[i].need_count_only;
      }
    fprintf (fp, "\n%*c(parallel workers: %d", indent, ' ', parallel_workers);
    fprintf (fp, ", %s time: %lu..%lu", scan_type_str, min_elapsed_scan, max_elapsed_scan);
    if (m_scan_type == SCAN_TYPE::INDEX)
      {
	fprintf (fp, ", readkeys: %lu..%lu", min_read_keys, max_read_keys);
	fprintf (fp, ", filteredkeys: %lu..%lu", min_qualified_keys, max_qualified_keys);
	fprintf (fp, ", rows: %lu..%lu", min_key_qualified_rows, max_key_qualified_rows);
	if (any_covered)
	  {
	    fprintf (fp, ", covered: true");
	  }
	if (any_count_only)
	  {
	    fprintf (fp, ", count_only: true");
	  }
	if (any_mro)
	  {
	    fprintf (fp, ", mro: true");
	  }
	if (any_iss)
	  {
	    fprintf (fp, ", iss: true");
	  }
	if (any_lis)
	  {
	    fprintf (fp, ", loose: true");
	  }
	if (m_topnsort_used)
	  {
	    fprintf (fp, ", topnsort: true");
	  }
	fprintf (fp, ", gather: %s", result_type_str);
	fprintf (fp, ")");
	if (!any_covered && any_bitmap == 0)
	  {
	    fprintf (fp, " (lookup time: %lu..%lu, rows: %lu..%lu)",
		     min_lookup, max_lookup, min_data_qualified_rows, max_data_qualified_rows);
	  }
      }
    else
      {
	fprintf (fp, ", readrows: %lu..%lu", min_read_rows, max_read_rows);
	fprintf (fp, ", rows: %lu..%lu", min_qualified_rows, max_qualified_rows);
	if (m_topnsort_used)
	  {
	    fprintf (fp, ", topnsort: true");
	  }
	fprintf (fp, ", gather: %s", result_type_str);
	fprintf (fp, ")");
	dump_batch_text (fp);
      }
  }

  /* the workers' page batch, per worker as the line's other counts are, in a group of its own after them -- the
   * serial scan's form (scan_print_stats_text ()) with ranges */
  void accumulative_trace_storage::batch_ranges (batch_range &r) const
  {
    r.min_pages = r.min_rowpath = r.min_offpage = std::numeric_limits<UINT64>::max();
    r.max_pages = r.max_rowpath = r.max_offpage = 0;
    r.why_not = NULL;
    r.rowpath_last = NULL;
    for (size_t i = 0; i < m_stats.size(); i++)
      {
	r.min_pages = std::min (r.min_pages, m_stats[i].batch_pages);
	r.max_pages = std::max (r.max_pages, m_stats[i].batch_pages);
	r.min_rowpath = std::min (r.min_rowpath, m_stats[i].batch_pages_rowpath);
	r.max_rowpath = std::max (r.max_rowpath, m_stats[i].batch_pages_rowpath);
	r.min_offpage = std::min (r.min_offpage, m_stats[i].batch_pages_offpage);
	r.max_offpage = std::max (r.max_offpage, m_stats[i].batch_pages_offpage);
	if (m_stats[i].batch_pages_rowpath > 0)
	  {
	    /* the serial scan's "last" (scan_print_stats_text ()): a worker that handed pages back, the first one */
	    if (r.rowpath_last == NULL)
	      {
		r.rowpath_last = m_stats[i].batch_why_not;
	      }
	  }
	else if (r.why_not == NULL && m_stats[i].batch_pages == 0)
	  {
	    r.why_not = m_stats[i].batch_why_not;
	  }
      }
  }

  void accumulative_trace_storage::dump_batch_text (FILE *fp)
  {
    batch_range r;

    if (m_scan_type != SCAN_TYPE::HEAP || m_stats.empty ())
      {
	return;
      }
    batch_ranges (r);
    if (r.max_pages > 0 || r.max_rowpath > 0)
      {
	fprintf (fp, " (batch pages: %lu..%lu (row path: %lu..%lu", r.min_pages, r.max_pages, r.min_rowpath,
		 r.max_rowpath);
	if (r.max_offpage > 0)
	  {
	    fprintf (fp, ", at records off the page: %lu..%lu", r.min_offpage, r.max_offpage);
	  }
	if (r.rowpath_last != NULL)
	  {
	    fprintf (fp, ", last: %s", r.rowpath_last);
	  }
	fprintf (fp, "))");
      }
    else if (r.why_not != NULL)
      {
	fprintf (fp, " (batch skipped: %s)", r.why_not);
      }
  }

  void accumulative_trace_storage::dump_stats_json (trace_json_t *scan, char *class_name)
  {
    int parallel_workers = m_stats.size();
    const char *result_type_str = m_result_type == RESULT_TYPE::MERGEABLE_LIST ? "mergeable list" :
				  m_result_type == RESULT_TYPE::XASL_SNAPSHOT ? "row by row" :
				  m_result_type == RESULT_TYPE::BUILDVALUE_OPT ? "buildvalue" : "unknown";
    const char *scan_type_label = m_scan_type == SCAN_TYPE::INDEX ? "parallel index" :
				  m_scan_type == SCAN_TYPE::LIST ? "parallel temp" : "parallel heap";
    if (m_stats.empty())
      {
	trace_json_t *parallel_obj;
	if (m_scan_type == SCAN_TYPE::INDEX)
	  {
	    parallel_obj = trace_json_pack ("{s:I, s:s, s:s, s:s, s:s, s:s}",
					    "parallel_workers", (trace_json_int_t) 0,
					    "time", "0..0",
					    "readkeys", "0..0",
					    "filteredkeys", "0..0",
					    "rows", "0..0",
					    "gather", result_type_str);
	    trace_json_t *lookup_obj = trace_json_pack ("{s:s, s:s}", "time", "0..0", "rows", "0..0");
	    trace_json_object_set_new (parallel_obj, "lookup", lookup_obj);
	  }
	else
	  {
	    parallel_obj = trace_json_pack ("{s:I, s:s, s:s, s:s, s:s}",
					    "parallel_workers", (trace_json_int_t) 0,
					    "time", "0..0",
					    "readrows", "0..0",
					    "rows", "0..0",
					    "gather", result_type_str);
	  }
	trace_json_object_set_new (scan, scan_type_label, parallel_obj);
	return;
      }
    UINT64 min_elapsed_scan = std::numeric_limits<UINT64>::max();
    UINT64 max_elapsed_scan = 0;
    UINT64 min_read_rows = std::numeric_limits<UINT64>::max();
    UINT64 max_read_rows = 0;
    UINT64 min_qualified_rows = std::numeric_limits<UINT64>::max();
    UINT64 max_qualified_rows = 0;
    UINT64 min_read_keys = std::numeric_limits<UINT64>::max();
    UINT64 max_read_keys = 0;
    UINT64 min_qualified_keys = std::numeric_limits<UINT64>::max();
    UINT64 max_qualified_keys = 0;
    UINT64 min_key_qualified_rows = std::numeric_limits<UINT64>::max();
    UINT64 max_key_qualified_rows = 0;
    UINT64 min_lookup = std::numeric_limits<UINT64>::max();
    UINT64 max_lookup = 0;
    UINT64 min_data_qualified_rows = std::numeric_limits<UINT64>::max();
    UINT64 max_data_qualified_rows = 0;
    int any_bitmap = 0;
    bool any_covered = false, any_mro = false, any_iss = false, any_lis = false, any_count_only = false;
    for (size_t i = 0; i < m_stats.size(); i++)
      {
	/* the heap step of a scan through a bitmap is shown as a scan of its own */
	const UINT64 elapsed_scan = (UINT64) (TO_MSEC (m_stats[i].elapsed_time) - TO_MSEC (m_stats[i].bitmap_time));

	min_elapsed_scan = std::min (min_elapsed_scan, elapsed_scan);
	max_elapsed_scan = std::max (max_elapsed_scan, elapsed_scan);
	min_read_rows = std::min (min_read_rows, m_stats[i].read_rows);
	max_read_rows = std::max (max_read_rows, m_stats[i].read_rows);
	min_qualified_rows = std::min (min_qualified_rows, m_stats[i].qualified_rows);
	max_qualified_rows = std::max (max_qualified_rows, m_stats[i].qualified_rows);
	min_read_keys = std::min (min_read_keys, m_stats[i].read_keys);
	max_read_keys = std::max (max_read_keys, m_stats[i].read_keys);
	min_qualified_keys = std::min (min_qualified_keys, m_stats[i].qualified_keys);
	max_qualified_keys = std::max (max_qualified_keys, m_stats[i].qualified_keys);
	min_key_qualified_rows = std::min (min_key_qualified_rows, m_stats[i].key_qualified_rows);
	max_key_qualified_rows = std::max (max_key_qualified_rows, m_stats[i].key_qualified_rows);
	min_lookup = std::min (min_lookup, (UINT64) (TO_MSEC (m_stats[i].elapsed_lookup)));
	max_lookup = std::max (max_lookup, (UINT64) (TO_MSEC (m_stats[i].elapsed_lookup)));
	min_data_qualified_rows = std::min (min_data_qualified_rows, m_stats[i].data_qualified_rows);
	max_data_qualified_rows = std::max (max_data_qualified_rows, m_stats[i].data_qualified_rows);
	any_covered = any_covered || m_stats[i].covered_index;
	any_mro = any_mro || m_stats[i].multi_range_opt;
	any_bitmap = MAX (any_bitmap, m_stats[i].bitmap_heap);
	any_iss = any_iss || m_stats[i].index_skip_scan;
	any_lis = any_lis || m_stats[i].loose_index_scan;
	any_count_only = any_count_only || m_stats[i].need_count_only;
      }
    char time_buf[64];
    snprintf (time_buf, sizeof (time_buf), "%lu..%lu", min_elapsed_scan, max_elapsed_scan);
    trace_json_t *parallel_obj;
    if (m_scan_type == SCAN_TYPE::INDEX)
      {
	char readkeys_buf[64], filteredkeys_buf[64], rows_buf[64];
	snprintf (readkeys_buf, sizeof (readkeys_buf), "%lu..%lu", min_read_keys, max_read_keys);
	snprintf (filteredkeys_buf, sizeof (filteredkeys_buf), "%lu..%lu", min_qualified_keys, max_qualified_keys);
	snprintf (rows_buf, sizeof (rows_buf), "%lu..%lu", min_key_qualified_rows, max_key_qualified_rows);
	parallel_obj = trace_json_pack ("{s:I, s:s, s:s, s:s, s:s, s:s}",
					"parallel_workers", (trace_json_int_t) parallel_workers,
					"time", time_buf,
					"readkeys", readkeys_buf,
					"filteredkeys", filteredkeys_buf,
					"rows", rows_buf,
					"gather", result_type_str);
	if (any_covered)
	  {
	    trace_json_object_set_new (parallel_obj, "covered", trace_json_true ());
	  }
	else if (any_bitmap != 0)
	  {
	    /* the heap step of a scan through a bitmap, per worker */
	    UINT64 min_time = std::numeric_limits<UINT64>::max(), max_time = 0;
	    UINT64 min_pages = std::numeric_limits<UINT64>::max(), max_pages = 0;
	    char heap_time_buf[64], heap_pages_buf[64], heap_rows_buf[64];

	    for (size_t i = 0; i < m_stats.size(); i++)
	      {
		min_time = std::min (min_time, (UINT64) (TO_MSEC (m_stats[i].bitmap_time)));
		max_time = std::max (max_time, (UINT64) (TO_MSEC (m_stats[i].bitmap_time)));
		min_pages = std::min (min_pages, m_stats[i].bitmap_pages);
		max_pages = std::max (max_pages, m_stats[i].bitmap_pages);
	      }
	    snprintf (heap_time_buf, sizeof (heap_time_buf), "%lu..%lu", min_time, max_time);
	    snprintf (heap_pages_buf, sizeof (heap_pages_buf), "%lu..%lu", min_pages, max_pages);
	    snprintf (heap_rows_buf, sizeof (heap_rows_buf), "%lu..%lu", min_data_qualified_rows, max_data_qualified_rows);
	    trace_json_object_set_new (parallel_obj, "bitmap heap lookup",
				       trace_json_pack ("{s:s, s:s, s:s}", "time", heap_time_buf, "pages", heap_pages_buf,
					   "rows", heap_rows_buf));
	  }
	else
	  {
	    char lookup_time_buf[64], lookup_rows_buf[64];
	    snprintf (lookup_time_buf, sizeof (lookup_time_buf), "%lu..%lu", min_lookup, max_lookup);
	    snprintf (lookup_rows_buf, sizeof (lookup_rows_buf), "%lu..%lu",
		      min_data_qualified_rows, max_data_qualified_rows);
	    trace_json_t *lookup_obj = trace_json_pack ("{s:s, s:s}", "time", lookup_time_buf, "rows", lookup_rows_buf);
	    trace_json_object_set_new (parallel_obj, "lookup", lookup_obj);
	  }
	if (any_count_only)
	  {
	    trace_json_object_set_new (parallel_obj, "count_only", trace_json_true ());
	  }
	if (any_mro)
	  {
	    trace_json_object_set_new (parallel_obj, "mro", trace_json_true ());
	  }
	if (any_iss)
	  {
	    trace_json_object_set_new (parallel_obj, "iss", trace_json_true ());
	  }
	if (any_lis)
	  {
	    trace_json_object_set_new (parallel_obj, "loose", trace_json_true ());
	  }
	if (m_topnsort_used)
	  {
	    trace_json_object_set_new (parallel_obj, "topnsort", trace_json_true ());
	  }
      }
    else
      {
	char readrows_buf[64], rows_buf[64];
	snprintf (readrows_buf, sizeof (readrows_buf), "%lu..%lu", min_read_rows, max_read_rows);
	snprintf (rows_buf, sizeof (rows_buf), "%lu..%lu", min_qualified_rows, max_qualified_rows);
	parallel_obj = trace_json_pack ("{s:I, s:s, s:s, s:s, s:s}",
					"parallel_workers", (trace_json_int_t) parallel_workers,
					"time", time_buf,
					"readrows", readrows_buf,
					"rows", rows_buf,
					"gather", result_type_str);
	if (m_topnsort_used)
	  {
	    trace_json_object_set_new (parallel_obj, "topnsort", trace_json_true ());
	  }
	if (m_scan_type == SCAN_TYPE::HEAP)
	  {
	    /* the workers' page batch, as the text trace shows it (dump_batch_text ()) */
	    batch_range r;

	    batch_ranges (r);
	    if (r.max_pages > 0 || r.max_rowpath > 0)
	      {
		char pages_buf[64], rowpath_buf[64], offpage_buf[64];

		snprintf (pages_buf, sizeof (pages_buf), "%lu..%lu", r.min_pages, r.max_pages);
		snprintf (rowpath_buf, sizeof (rowpath_buf), "%lu..%lu", r.min_rowpath, r.max_rowpath);
		trace_json_object_set_new (parallel_obj, "batch_pages", trace_json_string (pages_buf));
		trace_json_object_set_new (parallel_obj, "batch_pages_rowpath", trace_json_string (rowpath_buf));
		if (r.max_offpage > 0)
		  {
		    snprintf (offpage_buf, sizeof (offpage_buf), "%lu..%lu", r.min_offpage, r.max_offpage);
		    trace_json_object_set_new (parallel_obj, "batch_pages_offpage", trace_json_string (offpage_buf));
		  }
		if (r.rowpath_last != NULL)
		  {
		    trace_json_object_set_new (parallel_obj, "batch_rowpath_last", trace_json_string (r.rowpath_last));
		  }
	      }
	    else if (r.why_not != NULL)
	      {
		trace_json_object_set_new (parallel_obj, "batch_why_not", trace_json_string (r.why_not));
	      }
	  }
      }
    trace_json_object_set_new (scan, scan_type_label, parallel_obj);
  }

  void trace_storage_for_sibling_xasl::set_main_xasl_tree (xasl_node *xasl_tree)
  {
    m_main_xasl_tree = xasl_tree;
  }

  void trace_storage_for_sibling_xasl::merge_xasl_tree (xasl_node *xasl_tree)
  {
    std::lock_guard<std::mutex> lock (m_mutex);
    xasl_node *xptr1, *dst_node, *src_node;

    /* for main xasl correlated subquery */
    for (xptr1 = xasl_tree->dptr_list; xptr1 != nullptr; xptr1 = xptr1->next)
      {
	xasl_merge_stats (xptr1, m_main_xasl_tree);
      }

    for (xptr1 = xasl_tree->aptr_list; xptr1 != nullptr; xptr1 = xptr1->next)
      {
	if (XASL_IS_FLAGED (xptr1, XASL_LINK_TO_REGU_VARIABLE))
	  {
	    xasl_merge_stats (xptr1, m_main_xasl_tree);
	  }
      }

    dst_node = m_main_xasl_tree;
    src_node = xasl_tree;
    if (dst_node->sq_cache != nullptr && src_node->sq_cache != nullptr)
      {
	/* for main xasl correlated subquery cache */
	dst_node->sq_cache->stats.hit += src_node->sq_cache->stats.hit;
	dst_node->sq_cache->stats.miss += src_node->sq_cache->stats.miss;
	dst_node->sq_cache->size += src_node->sq_cache->size;
	dst_node->sq_cache->size_max += src_node->sq_cache->size_max;
	dst_node->sq_cache->enabled = dst_node->sq_cache->enabled ? true : src_node->sq_cache->enabled;
      }

    /* for nl join
     *
     * xasl_merge_stats () already walks the whole subtree of its source node, which includes
     * the rest of the scan_ptr chain and every level's dptr_list. Merging the chain head once
     * therefore covers all nested levels exactly once. Walking the chain here as well would
     * re-merge the node at scan_ptr depth k once per ancestor, inflating readkeys/filteredkeys/
     * rows/fetch/ioread by a factor of (k-1). */
    xasl_merge_stats (xasl_tree->scan_ptr, m_main_xasl_tree);
  }

  /*
   * merge_lookup_stats () - merge the hash lookup stats of a clone's subquery that merge_xasl_tree () does not reach
   *   leader_subquery(in/out): the leader's node of the subquery
   *   clone_subquery(in): the clone's subquery
   *
   * Reason:
   *   A hash join input's term reads a subquery of the enclosing block, which lies outside the main xasl tree, so
   *   xasl_merge_stats () finds no node to merge it into.
   */
  void trace_storage_for_sibling_xasl::merge_lookup_stats (xasl_node *leader_subquery, const xasl_node *clone_subquery)
  {
    std::lock_guard<std::mutex> lock (m_mutex);

    if (xasl_find_by_id (m_main_xasl_tree, clone_subquery->header.id) != nullptr)
      {
	/* merge_xasl_tree () merged it */
	return;
      }

    hash_lookup_merge_stats (leader_subquery, clone_subquery);
  }

}
