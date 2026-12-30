/*
 *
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
 * memory_monitor_sr.cpp - Implementation of memory monitor module
 */

#if !defined(WINDOWS)
#include <cassert>
#include <cstring>
#include <algorithm>

#include "memory_monitor_sr.hpp"
#if defined (SERVER_MODE)
#include "log_prior_inflight.hpp"
#endif
#include "runtime_memory.h"
#include "scope_exit.hpp"

bool mmon_disabled = true;
THREAD_LOCAL_TRIVIAL bool mmon_untracked = false;

namespace cubmem
{
  THREAD_LOCAL_TRIVIAL stat_id_cache_entry mmon_stat_id_cache[MMON_STAT_ID_CACHE_SIZE];

  memory_monitor::memory_monitor (const char *server_name)
    : m_server_name {server_name},
      m_stat_name_map {MMON_MAP_RESERVE_SIZE},
      m_next_stat_id {0},
#if (MMON_DEBUG_LEVEL == 1) || (MMON_DEBUG_LEVEL == 3)
      m_stat_alloc_count {},
      m_stat_free_count {},
      m_total_alloc_count {0},
      m_total_free_count {0},
      m_stat_memory_peak {},
      m_total_memory_peak {0},
#endif
      m_shards {},
      m_magic_number {*reinterpret_cast <const int *> ("MMON")}
  {
    std::string filecopy (__FILE__);
    std::string target ("/src/");

    // Find the last occurrence of "src" in the path
    size_t pos = filecopy.rfind (target);

    if (pos != std::string::npos)
      {
	m_target_pos = pos + target.length ();
      }
    else
      {
	m_target_pos = 0;
      }
  }

  int memory_monitor::find_stat_id (const char *file, const int line)
  {
    char stat_name[MMON_MAX_NAME_LENGTH];
    int stat_id;

    make_stat_name (stat_name, file, line);

retry:
    const auto search = m_stat_name_map.find (stat_name);
    if (search != m_stat_name_map.end ())
      {
	return search->second;
      }

    std::pair<tbb::concurrent_unordered_map<std::string, int>::iterator, bool> insert_success;
    // not m_stat_name_map.size (): two call sites inserted at the same time would get one id
    stat_id = m_next_stat_id++;
    assert (stat_id < MMON_MAP_RESERVE_SIZE);
    // stat_id starts with 0
    insert_success = m_stat_name_map.insert (std::pair <std::string, int> (stat_name, stat_id));
    if (!insert_success.second)
      {
	// another thread inserted this call site first; stat_id stays unused
	goto retry;
      }
    return stat_id;
  }

  // shards are read one after another while other threads count, so a sum can include a free but not its allocation
  // and dip below zero for a moment
  static uint64_t
  clamp_shard_sum (uint64_t sum)
  {
    return (int64_t) sum < 0 ? 0 : sum;
  }

  uint64_t memory_monitor::get_total_mem_usage ()
  {
    uint64_t sum = 0;

    for (const shard &s : m_shards)
      {
	sum += s.total_mem_usage.load ();
      }
    return clamp_shard_sum (sum);
  }

  uint64_t memory_monitor::get_meta_alloc_count ()
  {
    uint64_t sum = 0;

    for (const shard &s : m_shards)
      {
	sum += s.meta_alloc_count.load ();
      }
    return clamp_shard_sum (sum);
  }

  uint64_t memory_monitor::get_stat_mem_usage (int stat_id)
  {
    uint64_t sum = 0;

    for (const shard &s : m_shards)
      {
	sum += s.stat_mem_usage[stat_id].load ();
      }
    return clamp_shard_sum (sum);
  }

  size_t memory_monitor::get_allocated_size (char *ptr)
  {
    size_t allocated_size = 0;
    allocated_size = malloc_usable_size ((void *)ptr);

    if (allocated_size <= MMON_METAINFO_SIZE)
      {
	return allocated_size;
      }

    char *meta_ptr = get_metainfo_pos (ptr, allocated_size);

    const MMON_METAINFO *metainfo = (const MMON_METAINFO *) meta_ptr;

    if (metainfo->magic_number == m_magic_number)
      {
	allocated_size = (size_t) metainfo->allocated_size - MMON_METAINFO_SIZE;
      }

    return allocated_size;
  }

#if !defined (NDEBUG) && (MMON_DEBUG_LEVEL > 1)
  /* This section is for tracking errors of memory monitoring modules.
   *
   * The m_error_tracking_map uses the pointer address of metainfo as the key
   * and MMON_DEBUG_INFO containing necessary debugging information as the value,
   * and operates as follows:
   *
   * add_stat(): If the key exists, it checks the current usage status (is_exist)
   *             for that key. If the is_exist flag is set, it classifies it as
   *             an error case.
   *             If the key does not exist, it inserts the current information into
   *             MMON_DEBUG_INFO and adds it to the map.
   *
   * sub_stat(): If the key exists, it unset the is_exist flag for that key.
   *             If the key does not exist, it checks if the magic number matches.
   *             This is because even when memory allocated normally at the outside of the scope
   *             can come inside to the sub_stat() and go through this error check routine.
   *             If the magic number also matches, it considers the metadata to be corrupted.
   *
   * There are three cases of tracking error:
   *      1. Tracking hole
   *      2. Memory double allocation (unreachable)
   *      3. Metainfo corrupted
   * */

  void memory_monitor::check_add_stat_tracking_error_is_exist (MMON_METAINFO *metainfo, const char *file, int line)
  {
    intptr_t ptr_key = reinterpret_cast <intptr_t> (metainfo);
    auto debug_search = m_error_tracking_map.find (ptr_key);
    if (debug_search != m_error_tracking_map.end ())
      {
	if (debug_search->second.is_exist)
	  {
	    // Case1. Reveal tracking hole
	    //    This case catch the tracking holes that can occur during tracking.
	    //    These holes can occur in the following situation:
	    //              cub_alloc() -> free() -> cub_alloc()
	    //    In sub_stat(), called from cub_free(), the is_exist flag
	    //    should be disabled, but if default free() is called,
	    //    the memory is deallocated without unset the flag.
	    //    If cub_alloc() is then called to reuse that memory, it is considered
	    //    an error in memory tracking.
	    fprintf (stderr, "metainfo pointer %p is already allocated by %s:%d "
		     "but %s:%d is the allocation request of this round\n", metainfo,
		     debug_search->second.filename, debug_search->second.line, file, line);
	    fflush (stderr);
	    assert (false);
	  }
	else
	  {
	    sprintf (debug_search->second.filename, "%s", file);
	    debug_search->second.line = line;
	    debug_search->second.is_exist = true;
	  }
      }
    else
      {
	MMON_DEBUG_INFO debug_info;

	sprintf (debug_info.filename, "%s", file);
	debug_info.line = line;
	debug_info.is_exist = true;

	std::pair<tbb::concurrent_unordered_map<intptr_t, MMON_DEBUG_INFO>::iterator, bool> debug_insert;
	debug_insert = m_error_tracking_map.insert (std::pair <intptr_t, MMON_DEBUG_INFO> (ptr_key, debug_info));
	if (!debug_insert.second)
	  {
	    // Case2. Double allocation (unreachable)
	    //    This case is not reached in normal memory allocation situations and
	    //    indicates a problem in the default allocation mechanism,
	    //    such as malloc(), if it is reached.
	    fprintf (stderr, "double memory allocation is occurred\n");
	    fflush (stderr);
	    assert (false);
	  }
      }
  }

  void memory_monitor::check_sub_stat_tracking_error_is_exist (MMON_METAINFO *metainfo)
  {
    intptr_t ptr_key = reinterpret_cast <intptr_t> (metainfo);
    auto debug_search = m_error_tracking_map.find (ptr_key);
    if (debug_search != m_error_tracking_map.end())
      {
	if (debug_search->second.is_exist)
	  {
	    debug_search->second.is_exist = false;
	  }
	else
	  {
	    if (metainfo->magic_number == m_magic_number)
	      {
		// Case3. Metainfo corrupted
		//    This case indicates that the metadata information owned
		//    by the memory_monitor class for tracking has been corrupted.
		//    This can occur in two scenarios:
		//
		//      - Overflow occurring in the memory allocated through cub_alloc(),
		//      corrupting the metadata space.
		//      - Memory allocated through cub_alloc() is deallocated without
		//      erasing the metadata information via default free(), and then
		//      deallocated through cub_free after being reallocated through basic
		//      allocation functions like malloc().
		//
		//    In the second scenario, even if a different size is allocated compared
		//    to the first allocation, the position of the pointer storing the metadata
		//    information may not change. The position of the metadata is determined by
		//    malloc_usable_size(), which can return a larger value than the size
		//    requested by the user. This is because the OS allocates memory in chunks
		//    rather than exactly as much as the user requested. Thus, even if the user
		//    receives the same chunk through the basic allocation function,
		//    the amount of memory usable by the user can be larger, indicating
		//    potential corruption of the metadata space.
		fprintf (stderr, "Metainfo is corrupted by some reason.\n");
		fflush (stderr);
		assert (false);
	      }
	  }
      }
  }
#endif

  void memory_monitor::aggregate_server_info (MMON_SERVER_INFO &server_info)
  {
    // stat_info is not counted: it grows after the total is read, so only the entries would include it
    mmon_untracked = true;
    auto track_again = make_scope_exit ([] { mmon_untracked = false; });

    strncpy (server_info.server_name, m_server_name.c_str (), m_server_name.size () + 1);
    server_info.total_mem_usage = get_total_mem_usage ();
    server_info.total_metainfo_mem_usage = get_meta_alloc_count () * MMON_METAINFO_SIZE;

    server_info.num_stat = m_stat_name_map.size ();

    for (const auto &[stat_name, stat_id] : m_stat_name_map)
      {
	server_info.stat_info.emplace_back (stat_name, get_stat_mem_usage (stat_id));
      }

    // the runtime memory allocator maps its memory itself, so no allocation call counts it
    RTMEM_HELD_BYTES held;
    rtmem_get_held_bytes (&held);
#if defined (SERVER_MODE)
    size_t log_record_free;
    const size_t log_record = log_prior_pool_get_bytes (log_record_free);
#endif
    const std::pair<const char *, uint64_t> rtmem_stats[] =
    {
      {"base/runtime_memory.c:thread_heap", held.thread_heap},
      {"base/runtime_memory.c:query_context", held.query_context},
      {"base/runtime_memory.c:work_buffer", held.work_buffer},
      {"base/runtime_memory.c:kept_free", held.kept_free},
      {"base/runtime_memory.c:plan_cache", held.plan_cache},
      {"base/runtime_memory.c:plan_cache_free", held.plan_cache_free},
#if defined (SERVER_MODE)
      {"transaction/log_prior_inflight.cpp:log_record", log_record},
      {"transaction/log_prior_inflight.cpp:log_record_free", log_record_free}
#endif
    };
    for (const auto &[stat_name, bytes] : rtmem_stats)
      {
	server_info.stat_info.emplace_back (stat_name, bytes);
	server_info.total_mem_usage += bytes;
	server_info.num_stat++;
      }

    // This funciton is for sorting the vector in descending order by memory usage
    const auto &comp = [] (const auto &stat_pair1, const auto &stat_pair2)
    {
      return stat_pair1.second > stat_pair2.second;
    };
    std::sort (server_info.stat_info.begin (), server_info.stat_info.end (), comp);
  }

  void memory_monitor::finalize_dump ()
  {
    double mem_usage_ratio = 0.0;
    FILE *outfile_fp = fopen ("finalize_dump.txt", "w+");
    MMON_SERVER_INFO server_info;

    aggregate_server_info (server_info);

    fprintf (outfile_fp, "====================cubrid memmon====================\n");
    fprintf (outfile_fp, "Server Name: %s\n", server_info.server_name);
    fprintf (outfile_fp, "Total Memory Usage(Bytes): %lu\n\n", server_info.total_mem_usage);
    fprintf (outfile_fp, "Total Metainfo Memory Usage(Bytes): %lu\n\n",
	     server_info.total_metainfo_mem_usage);
    fprintf (outfile_fp, "-----------------------------------------------------\n");

    fprintf (outfile_fp, "\t%-100s | %17s(%s)\n", "File Name", "Memory Usage", "Ratio");

    for (const auto &[stat_name, mem_usage] : server_info.stat_info)
      {
	if (server_info.total_mem_usage != 0)
	  {
	    mem_usage_ratio = mem_usage / (double) server_info.total_mem_usage;
	    mem_usage_ratio *= 100;
	  }
	fprintf (outfile_fp, "\t%-100s | %17lu(%3d%%)\n", stat_name.c_str (), mem_usage,
		 (int)mem_usage_ratio);
      }
    fprintf (outfile_fp, "-----------------------------------------------------\n");
    fflush (outfile_fp);
    fclose (outfile_fp);
  }

#if (MMON_DEBUG_LEVEL == 1) || (MMON_DEBUG_LEVEL == 3)
  void memory_monitor::print_debug_result ()
  {
    double mem_usage_ratio = 0.0;
    MMON_SERVER_INFO server_info;
    std::vector<uint64_t> stat_alloc_count_vector;
    std::vector<uint64_t> stat_free_count_vector;
    std::vector<uint64_t> stat_peak_vector;
    char filename[MMON_MAX_NAME_LENGTH * 2];
    FILE *outfile_fp = NULL;

    (void) envvar_logdir_file (filename, MMON_MAX_NAME_LENGTH * 2, "/server/mmon_debug_result.txt");
    outfile_fp = fopen (filename, "w+");
    if (outfile_fp == NULL)
      {
	fprintf (stdout, "fopen() error. Creating mmon_debug_result.txt failed\n");
	fflush (stdout);
	return;
      }

    auto MMON_CONVERT_TO_KB_SIZE = [] (uint64_t size)
    {
      return ((size) / 1024);
    };

    // get stat information of memory_monitor like aggregate_server_info ()
    strncpy (server_info.server_name, m_server_name.c_str (), m_server_name.size () + 1);
    server_info.total_mem_usage = get_total_mem_usage ();
    server_info.total_metainfo_mem_usage = get_meta_alloc_count () * MMON_METAINFO_SIZE;

    server_info.num_stat = m_stat_name_map.size ();

    for (const auto &[stat_name, stat_id] : m_stat_name_map)
      {
	server_info.stat_info.emplace_back (stat_name, get_stat_mem_usage (stat_id));
	// save debug result with the same order of server_info.stat_info
	stat_alloc_count_vector.emplace_back (m_stat_alloc_count[stat_id].load ());
	stat_free_count_vector.emplace_back (m_stat_free_count[stat_id].load ());
	stat_peak_vector.emplace_back (m_stat_memory_peak[stat_id]);
      }

    fprintf (outfile_fp, "====================cubrid memmon====================\n");
    fprintf (outfile_fp, "Server Name: %s\n", server_info.server_name);
    fprintf (outfile_fp, "Total Memory Usage(KB): %lu\n\n", MMON_CONVERT_TO_KB_SIZE (server_info.total_mem_usage));
    fprintf (outfile_fp, "Total Metainfo Memory Usage(KB): %lu\n\n",
	     MMON_CONVERT_TO_KB_SIZE (server_info.total_metainfo_mem_usage));
    fprintf (outfile_fp, "Total Alloc Count: %lu\n", m_total_alloc_count.load ());
    fprintf (outfile_fp, "Total Dealloc Count: %lu\n", m_total_free_count.load ());
    fprintf (outfile_fp, "Total Peak Memory(KB): %lu\n", MMON_CONVERT_TO_KB_SIZE (m_total_memory_peak));
    fprintf (outfile_fp, "-----------------------------------------------------\n");

    fprintf (outfile_fp, "\t%-50s | %10s | %10s | %10s\n", "File Name", "Alloc Cnt", "Free Cnt", "Peak Mem");

    int cnt = 0;
    for (const auto &[stat_name, mem_usage] : server_info.stat_info)
      {
	fprintf (outfile_fp, "\t%-50s | %10lu | %10lu | %10lu\n",stat_name.c_str (),
		 stat_alloc_count_vector[cnt], stat_free_count_vector[cnt],
		 MMON_CONVERT_TO_KB_SIZE (stat_peak_vector[cnt]));
	cnt++;
      }
    fprintf (outfile_fp, "-----------------------------------------------------\n");
    fflush (outfile_fp);
    fclose (outfile_fp);
  }
#endif
}
#endif // !WINDOWS
