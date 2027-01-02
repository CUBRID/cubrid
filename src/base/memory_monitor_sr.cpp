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
#include <cstdarg>
#include <cstring>
#include <algorithm>

#include "concurrent_unordered_map.h"
#include "memory_monitor_sr.hpp"
#if defined (SERVER_MODE)
#include <dlfcn.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include "log_impl.h"
#include "log_prior_inflight.hpp"
#include "connection_sr.h"
#include "thread_manager.hpp"
#include "vacuum.h"
#endif
#include "memory_private_allocator.hpp"
#include "memory_segment.h"
#if !defined (CS_MODE)
#include "work_memory.h"
#endif
#include "scope_exit.hpp"

bool mmon_disabled = true;
THREAD_LOCAL_TRIVIAL bool mmon_untracked = false;

namespace cubmem
{
  THREAD_LOCAL_TRIVIAL stat_id_cache_entry mmon_stat_id_cache[MMON_STAT_ID_CACHE_SIZE];

  struct memory_monitor::maps
  {
    using stat_map_type = tbb::concurrent_unordered_map<std::string, int, std::hash<std::string>,
	  std::equal_to<std::string>, cubmem::heap_allocator<std::pair<const std::string, int>>>;
    stat_map_type stat_name_map;	// key: stat name, value: stat id
#if !defined (NDEBUG) && (MMON_DEBUG_LEVEL > 1)
    using error_map_type = tbb::concurrent_unordered_map<intptr_t, MMON_DEBUG_INFO, std::hash<intptr_t>,
	  std::equal_to<intptr_t>, cubmem::heap_allocator<std::pair<const intptr_t, MMON_DEBUG_INFO>>>;
    error_map_type error_tracking_map;
#endif

    explicit maps (HL_HEAPID heap_id)
      : stat_name_map (MMON_MAP_RESERVE_SIZE, stat_map_type::allocator_type (heap_id))
#if !defined (NDEBUG) && (MMON_DEBUG_LEVEL > 1)
      , error_tracking_map (error_map_type::allocator_type (heap_id))
#endif
    {
    }
  };

  memory_monitor::memory_monitor (const char *server_name)
    : m_maps {cubmem::alloc_new<maps> (shmem_heap_id_unlimited (SHMEM_ID_PERFMON),
				       shmem_heap_id_unlimited (SHMEM_ID_PERFMON))},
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
    if (m_maps == nullptr)
      {
	throw std::bad_alloc ();
      }
    const std::string_view filecopy (__FILE__);
    const std::string_view target ("/src/");
    std::snprintf (m_server_name, sizeof (m_server_name), "%s", server_name != nullptr ? server_name : "");

    // Find the last occurrence of "src" in the path
    size_t pos = filecopy.rfind (target);

    if (pos != std::string_view::npos)
      {
	m_target_pos = pos + target.length ();
      }
    else
      {
	m_target_pos = 0;
      }
  }

  memory_monitor::~memory_monitor ()
  {
    cubmem::alloc_delete (shmem_heap_id_unlimited (SHMEM_ID_PERFMON), m_maps);
    m_maps = nullptr;
  }

  int memory_monitor::find_stat_id (const char *file, const int line)
  {
    char stat_name[MMON_MAX_NAME_LENGTH];
    int stat_id;

    make_stat_name (stat_name, file, line);

retry:
    const auto search = m_maps->stat_name_map.find (stat_name);
    if (search != m_maps->stat_name_map.end ())
      {
	return search->second;
      }

    std::pair<maps::stat_map_type::iterator, bool> insert_success;
    // not m_maps->stat_name_map.size (): two call sites inserted at the same time would get one id
    stat_id = m_next_stat_id++;
    assert (stat_id < MMON_MAP_RESERVE_SIZE);
    // stat_id starts with 0
    insert_success = m_maps->stat_name_map.insert (std::pair <std::string, int> (stat_name, stat_id));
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

  uint64_t memory_monitor::get_shmem_usage ()
  {
    uint64_t sum = 0;

    for (const shard &s : m_shards)
      {
	sum += s.shmem_usage.load ();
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
    auto debug_search = m_maps->error_tracking_map.find (ptr_key);
    if (debug_search != m_maps->error_tracking_map.end ())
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

	std::pair<maps::error_map_type::iterator, bool> debug_insert;
	debug_insert = m_maps->error_tracking_map.insert (std::pair <intptr_t, MMON_DEBUG_INFO> (ptr_key, debug_info));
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
    auto debug_search = m_maps->error_tracking_map.find (ptr_key);
    if (debug_search != m_maps->error_tracking_map.end())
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

    strncpy (server_info.server_name, m_server_name, sizeof (server_info.server_name) - 1);
    server_info.server_name[sizeof (server_info.server_name) - 1] = '\0';
    server_info.total_mem_usage = get_total_mem_usage ();
    server_info.total_metainfo_mem_usage = get_meta_alloc_count () * MMON_METAINFO_SIZE;

    server_info.num_stat = m_maps->stat_name_map.size ();

    for (const auto &[stat_name, stat_id] : m_maps->stat_name_map)
      {
	server_info.stat_info.emplace_back (stat_name, get_stat_mem_usage (stat_id));
      }

    // the work memory allocator maps its memory itself, so no allocation call counts it
    MEMSEG_HELD_BYTES held;
    memseg_get_held_bytes (&held);
#if defined (SERVER_MODE)
    size_t log_record_free;
    const size_t log_record = log_prior_pool_get_bytes (log_record_free);
#endif
    const std::pair<const char *, uint64_t> memseg_stats[] =
    {
      {"base/memory_segment.c:thread_heap", held.thread_heap},
      {"base/memory_segment.c:query_context", held.query_context},
      {"base/memory_segment.c:session_heap", held.session_heap},
      {"base/memory_segment.c:work_buffer", held.work_buffer},
      {"base/memory_segment.c:kept_free", held.kept_free},
      {"base/memory_segment.c:plan_cache", held.plan_cache},
      {"base/memory_segment.c:plan_cache_free", held.plan_cache_free},
      {"base/memory_segment.c:fpcache_pool", held.fpcache_pool},
      {"base/memory_segment.c:fpcache_pool_free", held.fpcache_pool_free},
#if defined (SERVER_MODE)
      {"transaction/log_prior_inflight.cpp:log_record", log_record},
      {"transaction/log_prior_inflight.cpp:log_record_free", log_record_free}
#endif
    };
    for (const auto &[stat_name, bytes] : memseg_stats)
      {
	server_info.stat_info.emplace_back (stat_name, bytes);
	server_info.total_mem_usage += bytes;
	server_info.num_stat++;
      }

#if !defined (NDEBUG)
    const uint64_t debug_uncounted = memseg_get_debug_uncounted_bytes ();
    if (debug_uncounted > 0)
      {
	server_info.stat_info.emplace_back ("base/memory_segment.c:debug_uncounted", debug_uncounted);
	server_info.total_mem_usage += debug_uncounted;
	server_info.num_stat++;
      }
#endif

#if !defined (CS_MODE)
    // CBRD-27507: keep sum(stat_info) == total_mem_usage by emitting only disjoint rows.
    // Live blocks allocated after mmon_initialize() are already counted in file:line rows via add_stat_memseg().
    shmem_stat_t shared_stats[SHMEM_ID_COUNT];
    shmem_heap_get_stats (shared_stats, SHMEM_ID_COUNT);
    uint64_t shared_live_sum = 0;
    for (size_t i = 0; i < SHMEM_ID_COUNT; i++)
      {
	shared_live_sum += shared_stats[i].live_bytes;
	if (shared_stats[i].free_bytes > 0)
	  {
	    char free_name[MMON_MAX_NAME_LENGTH];
	    std::snprintf (free_name, sizeof (free_name), "shared/%s_free", shared_stats[i].name);
	    server_info.stat_info.emplace_back (free_name, shared_stats[i].free_bytes);
	    server_info.total_mem_usage += shared_stats[i].free_bytes;
	    server_info.num_stat++;
	  }
      }
    uint64_t tracked_shared = get_shmem_usage ();
    if (shared_live_sum > tracked_shared)
      {
	/* taken before the monitor started, or by the allocations it does not count for a file, as the row locks */
	uint64_t untracked = shared_live_sum - tracked_shared;
	server_info.stat_info.emplace_back ("shared/untracked", untracked);
	server_info.total_mem_usage += untracked;
	server_info.num_stat++;
      }
#endif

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
    cubmem::vector<uint64_t> stat_alloc_count_vector (shmem_heap_id_unlimited (SHMEM_ID_PERFMON));
    cubmem::vector<uint64_t> stat_free_count_vector (shmem_heap_id_unlimited (SHMEM_ID_PERFMON));
    cubmem::vector<uint64_t> stat_peak_vector (shmem_heap_id_unlimited (SHMEM_ID_PERFMON));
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
    strncpy (server_info.server_name, m_server_name, sizeof (server_info.server_name) - 1);
    server_info.server_name[sizeof (server_info.server_name) - 1] = '\0';
    server_info.total_mem_usage = get_total_mem_usage ();
    server_info.total_metainfo_mem_usage = get_meta_alloc_count () * MMON_METAINFO_SIZE;

    server_info.num_stat = m_maps->stat_name_map.size ();

    for (const auto &[stat_name, stat_id] : m_maps->stat_name_map)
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

#if defined (SERVER_MODE)
static constexpr size_t MMON_MAX_SNAP = 4096;
static constexpr size_t MMON_MAX_TOP = 500;
static constexpr size_t MMON_MAX_SHARED = SHMEM_ID_COUNT + 3;

struct mmon_rollup
{
  uint64_t key;
  uint32_t session_id;
  int32_t tran_index;
  uint64_t mem_bytes;
  uint64_t work_bytes;
  uint32_t q_cnt;
};

struct mmon_label
{
  char user[32];
  char prog[32];
};

struct mmon_thread_kind
{
  const char *name;
  uint64_t cnt;
  uint64_t sum;
  uint64_t largest;
};

struct mmon_summary
{
  const char *server_name;
  int top_n;
  uint64_t sh_used;
  uint64_t sh_held;
  uint64_t sh_limit;
  uint64_t sh_reserve;
  bool sh_hard_limit;
  uint64_t sh_evictions;
  uint64_t sh_evict_wait_count;
  uint64_t sh_evict_wait_usecs;
  uint64_t work_used;
  uint64_t work_held;
  uint64_t work_target;
  uint64_t work_limit;
  uint64_t lib_bytes;
  uint64_t rss_bytes;
  bool mi_wrap;
  MEMSEG_HELD_BYTES held;
  shmem_stat_t sh[MMON_MAX_SHARED];
  mmon_thread_kind tk[7];
  size_t n_sess;
  size_t show_s;
  size_t n_qry;
  size_t show_q;
  size_t total_active;
  size_t overflow_accounts;
  uint64_t overflow_bytes;
  uint64_t max_stripe_ns;
  mmon_rollup sess[MMON_MAX_SNAP];
  mmon_rollup qry[MMON_MAX_SNAP];
  mmon_label lbl[2][MMON_MAX_TOP];
};

static workmem_account_snap_t g_mmon_raw[MMON_MAX_SNAP];
static mmon_summary g_mmon_summary;

static uint64_t
mmon_read_rss_bytes ()
{
  char tmp[128];
  int fd = open ("/proc/self/statm", O_RDONLY);
  ssize_t n = (fd >= 0) ? read (fd, tmp, sizeof (tmp) - 1) : -1;
  if (fd >= 0)
    {
      close (fd);
    }
  if (n <= 0)
    {
      return 0;
    }
  tmp[n] = '\0';
  unsigned long long vsz = 0;
  unsigned long long rss = 0;
  if (std::sscanf (tmp, "%llu %llu", &vsz, &rss) == 2)
    {
      return (uint64_t) rss * (uint64_t) sysconf (_SC_PAGESIZE);
    }
  return 0;
}

static uint64_t
mmon_read_glibc_bytes (bool &wrapped)
{
#if defined (__GLIBC__) && defined (__GLIBC_PREREQ) && __GLIBC_PREREQ (2, 33)
  struct mallinfo2 m = mallinfo2 ();
  wrapped = false;
  return (uint64_t) m.uordblks + (uint64_t) m.hblkhd;
#else
  struct mi2_t
  {
    size_t arena, ordblks, smblks, hblks, hblkhd, usmblks, fsmblks, uordblks, fordblks, keepcost;
  };
  // Rocky 8 glibc 2.28 lacks mallinfo2 at compile time, and mallinfo() wraps signed int at 2 GiB.
  static auto fn = reinterpret_cast<mi2_t (*) ()> (dlsym (RTLD_DEFAULT, "mallinfo2"));
  if (fn != nullptr)
    {
      mi2_t m = fn ();
      wrapped = false;
      return (uint64_t) m.uordblks + (uint64_t) m.hblkhd;
    }
  struct mallinfo m = mallinfo ();
  wrapped = (m.uordblks < 0 || m.hblkhd < 0);
  return (uint64_t) (uint32_t) m.uordblks + (uint64_t) (uint32_t) m.hblkhd;
#endif
}

static void
mmon_append (char *buf, size_t buf_size, size_t &off, const char *fmt, ...)
{
  if (off >= buf_size)
    {
      return;
    }
  va_list ap;
  va_start (ap, fmt);
  int n = std::vsnprintf (buf + off, buf_size - off, fmt, ap);
  va_end (ap);
  if (n > 0)
    {
      off = ((size_t) n < buf_size - off) ? (off + (size_t) n) : (buf_size - 1);
    }
}

static const char *
mmon_fmt_size (char *dst, size_t sz, uint64_t bytes, bool raw_bytes)
{
  if (raw_bytes)
    {
      std::snprintf (dst, sz, "%llu", (unsigned long long) bytes);
    }
  else if (bytes >= 1024ULL * 1024ULL)
    {
      std::snprintf (dst, sz, "%.1f MB", (double) bytes / (1024.0 * 1024.0));
    }
  else
    {
      std::snprintf (dst, sz, "%.1f KB", (double) bytes / 1024.0);
    }
  return dst;
}

static void
mmon_collect_summary (mmon_summary &out, int top_n)
{
  size_t log_free = 0;
  size_t log_used = log_prior_pool_get_bytes (log_free);

  out.server_name = mmon_get_server_name ();
  out.top_n = (top_n < 1) ? 1 : ((top_n > (int) MMON_MAX_TOP) ? (int) MMON_MAX_TOP : top_n);
  out.held = {};
  memseg_get_held_bytes (&out.held);
  shmem_heap_get_stats (out.sh, SHMEM_ID_COUNT);
  out.sh[SHMEM_ID_COUNT] =
  { "plan_cache", out.held.plan_cache, out.held.plan_cache + out.held.plan_cache_free, out.held.plan_cache_free, false };
  out.sh[SHMEM_ID_COUNT + 1] =
  {
    "fpcache_pool", out.held.fpcache_pool, out.held.fpcache_pool + out.held.fpcache_pool_free,
    out.held.fpcache_pool_free, false
  };
  out.sh[SHMEM_ID_COUNT + 2] = { "log_record", log_used, log_used + log_free, log_free, false };

  out.sh_used = 0;
  for (size_t i = 0; i < MMON_MAX_SHARED; i++)
    {
      if (!out.sh[i].preaccounted)
	{
	  out.sh_used += out.sh[i].live_bytes;
	}
    }
  out.sh_held = (uint64_t) shmem_get_held_bytes ();
  out.sh_limit = (uint64_t) shmem_get_limit_bytes ();
  out.sh_reserve = (uint64_t) shmem_get_reserve_bytes ();
  out.sh_hard_limit = shmem_is_hard_limit ();
  out.sh_evictions = shmem_get_eviction_count ();
  shmem_get_evict_wait_stats (&out.sh_evict_wait_count, &out.sh_evict_wait_usecs);
  out.work_used = (uint64_t) MAX (workmem_get_untunable_bytes (), 0) + (uint64_t) MAX (workmem_get_tunable_bytes (), 0);
  out.work_held = out.held.thread_heap + out.held.query_context + out.held.session_heap + out.held.work_buffer
		  + out.held.kept_free;
  out.work_target = (uint64_t) workmem_get_target_bytes ();
  out.work_limit = (uint64_t) workmem_get_limit_bytes ();
  out.lib_bytes = mmon_read_glibc_bytes (out.mi_wrap);
  out.rss_bytes = mmon_read_rss_bytes ();

  std::sort (out.sh, out.sh + MMON_MAX_SHARED,
	     [] (const shmem_stat_t &a, const shmem_stat_t &b)
  {
    return a.held_bytes > b.held_bytes;
  });

  const char *kind_names[7] = { "worker", "parallel", "daemon", "vacuum", "loaddb", "recovery", "other" };
  for (int i = 0; i < 7; i++)
    {
      out.tk[i] = { kind_names[i], 0, 0, 0 };
    }
  auto visit_entry = [&out] (THREAD_ENTRY &e)
  {
    if (e.m_status == cubthread::entry::status::TS_DEAD)
      {
	return;
      }
    uint64_t u = 0;
    uint64_t f = 0;
    uint64_t lu = 0;
    uint64_t lf = 0;
    workmem_heap_get_stats (e.own_heap_id, &u, &f);
    workmem_heap_get_stats (__atomic_load_n (&e.log_scratch_heap_id, __ATOMIC_ACQUIRE), &lu, &lf);
    uint64_t b = u + f + lu + lf;
    int k = 6;
    if (thread_is_px_worker (&e))
      {
	k = 1;
      }
    else if (e.type == TT_WORKER)
      {
	k = 0;
      }
    else if (e.type == TT_DAEMON)
      {
	k = 2;
      }
    else if (e.type == TT_VACUUM_MASTER || e.type == TT_VACUUM_WORKER)
      {
	k = 3;
      }
    else if (e.type == TT_LOADDB)
      {
	k = 4;
      }
    else if (e.type == TT_RECOVERY)
      {
	k = 5;
      }
    out.tk[k].cnt++;
    out.tk[k].sum += b;
    if (b > out.tk[k].largest)
      {
	out.tk[k].largest = b;
      }
  };
  if (THREAD_ENTRY *me = cubthread::get_main_entry (); me != NULL)
    {
      visit_entry (*me);
    }
  thread_get_manager ()->map_entries ([&visit_entry] (THREAD_ENTRY &e, bool &)
  {
    visit_entry (e);
  });

  uint64_t conn_sum = 0;
  uint64_t conn_largest = 0;
  css_sum_conn_workmem_stats (&conn_sum, &conn_largest);
  out.tk[0].sum += conn_sum;
  if (conn_largest > out.tk[0].largest)
    {
      out.tk[0].largest = conn_largest;
    }

  uint64_t vac_sum = 0;
  uint64_t vac_largest = 0;
  vacuum_sum_worker_workmem_stats (&vac_sum, &vac_largest);
  out.tk[3].sum += vac_sum;
  if (vac_largest > out.tk[3].largest)
    {
      out.tk[3].largest = vac_largest;
    }

  out.n_sess = 0;
  out.n_qry = 0;
  out.total_active = 0;
  out.overflow_bytes = 0;
  out.max_stripe_ns = 0;
  size_t n_raw = workmem_snapshot_accounts (g_mmon_raw, MMON_MAX_SNAP, &out.total_active, &out.overflow_bytes,
		 &out.max_stripe_ns);
  out.overflow_accounts = (out.total_active > n_raw) ? (out.total_active - n_raw) : 0;
  for (size_t i = 0; i < n_raw; i++)
    {
      const auto &a = g_mmon_raw[i];
      uint64_t skey = (a.session_id != 0) ? (uint64_t) a.session_id : ((1ULL << 32) | (uint32_t) a.tran_index);
      size_t j = 0;
      while (j < out.n_sess && out.sess[j].key != skey)
	{
	  j++;
	}
      if (j == out.n_sess)
	{
	  out.sess[out.n_sess++] = { skey, a.session_id, a.tran_index, 0, 0, 0 };
	}
      out.sess[j].mem_bytes += a.untunable_bytes;
      out.sess[j].work_bytes += a.tunable_bytes;
      if (out.sess[j].tran_index < 0 && a.tran_index >= 0)
	{
	  out.sess[j].tran_index = a.tran_index;
	}
      if (!a.is_session)
	{
	  out.sess[j].q_cnt++;
	  out.qry[out.n_qry++] = { skey, a.session_id, a.tran_index, a.untunable_bytes, a.tunable_bytes, 1 };
	}
    }
  auto by_total = [] (const mmon_rollup &a, const mmon_rollup &b)
  {
    return (a.mem_bytes + a.work_bytes) > (b.mem_bytes + b.work_bytes);
  };
  std::sort (out.sess, out.sess + out.n_sess, by_total);
  std::sort (out.qry, out.qry + out.n_qry, by_total);
  out.show_s = MIN (out.n_sess, (size_t) out.top_n);
  out.show_q = MIN (out.n_qry, (size_t) out.top_n);

  THREAD_ENTRY *self = thread_get_thread_entry_info ();
  auto fill_lbl = [] (int32_t ti, mmon_label &l)
  {
    LOG_TDES *td = (ti >= 0 && ti < log_Gl.trantable.num_total_indices) ? log_Gl.trantable.all_tdes[ti] : NULL;
    const char *u = (td != NULL && td->trid != NULL_TRANID) ? td->client.get_db_user () : "-";
    const char *p = (td != NULL && td->trid != NULL_TRANID) ? td->client.get_program_name () : "-";
    std::snprintf (l.user, sizeof (l.user), "%s", (u && u[0]) ? u : "-");
    std::snprintf (l.prog, sizeof (l.prog), "%s", (p && p[0]) ? p : "-");
  };
  TR_TABLE_CS_ENTER_READ_MODE (self);
  for (size_t i = 0; i < out.show_s; i++)
    {
      fill_lbl (out.sess[i].tran_index, out.lbl[0][i]);
    }
  for (size_t i = 0; i < out.show_q; i++)
    {
      fill_lbl (out.qry[i].tran_index, out.lbl[1][i]);
    }
  TR_TABLE_CS_EXIT (self);
}

static size_t
mmon_format_summary (const mmon_summary &s, char *buf, size_t buf_size, bool raw_bytes)
{
  size_t off = 0;
  char b1[32], b2[32], b3[32], b4[32];

  mmon_append (buf, buf_size, off,
	       "====================cubrid memmon====================\nServer Name: %s\n[Spaces]\n", s.server_name);
  if (s.sh_hard_limit)
    {
      mmon_append (buf, buf_size, off,
		   "  %-18s used=%12s  held=%12s  limit=%12s  reserve=%12s  evictions=%llu  evict_wait=%llu/%llums\n",
		   "shared",
		   mmon_fmt_size (b1, sizeof (b1), s.sh_used, raw_bytes),
		   mmon_fmt_size (b2, sizeof (b2), s.sh_held, raw_bytes),
		   mmon_fmt_size (b3, sizeof (b3), s.sh_limit, raw_bytes),
		   mmon_fmt_size (b4, sizeof (b4), s.sh_reserve, raw_bytes),
		   (unsigned long long) s.sh_evictions,
		   (unsigned long long) s.sh_evict_wait_count,
		   (unsigned long long) (s.sh_evict_wait_usecs / 1000ULL));
    }
  else
    {
      mmon_append (buf, buf_size, off,
		   "  %-18s used=%12s  held=%12s  goal=%12s  limit=%12s  evictions=%llu  evict_wait=%llu/%llums\n",
		   "shared",
		   mmon_fmt_size (b1, sizeof (b1), s.sh_used, raw_bytes),
		   mmon_fmt_size (b2, sizeof (b2), s.sh_held, raw_bytes),
		   mmon_fmt_size (b3, sizeof (b3), s.sh_limit, raw_bytes),
		   "none",
		   (unsigned long long) s.sh_evictions,
		   (unsigned long long) s.sh_evict_wait_count,
		   (unsigned long long) (s.sh_evict_wait_usecs / 1000ULL));
    }
  mmon_append (buf, buf_size, off,
	       "  %-18s used=%12s  held=%12s  target=%11s  limit=%12s\n",
	       "work",
	       mmon_fmt_size (b1, sizeof (b1), s.work_used, raw_bytes),
	       mmon_fmt_size (b2, sizeof (b2), s.work_held, raw_bytes),
	       mmon_fmt_size (b3, sizeof (b3), s.work_target, raw_bytes),
	       mmon_fmt_size (b4, sizeof (b4), s.work_limit, raw_bytes));
  mmon_append (buf, buf_size, off, "  %-18s size=%12s%s\n",
	       "libraries(glibc)", mmon_fmt_size (b1, sizeof (b1), s.lib_bytes, raw_bytes),
	       s.mi_wrap ? " [32-bit wrap]" : "");
  mmon_append (buf, buf_size, off, "  %-18s size=%12s\n",
	       "server RSS", mmon_fmt_size (b1, sizeof (b1), s.rss_bytes, raw_bytes));

  mmon_append (buf, buf_size, off, "[Shared by Purpose]\n  %-20s %14s %14s %14s\n", "Name", "Used", "Free", "Held");
  for (size_t i = 0; i < MMON_MAX_SHARED; i++)
    {
      if (s.sh[i].held_bytes == 0 && s.sh[i].live_bytes == 0)
	{
	  continue;
	}
      mmon_append (buf, buf_size, off, "  %-20s %14s %14s %14s\n", s.sh[i].name,
		   mmon_fmt_size (b1, sizeof (b1), s.sh[i].live_bytes, raw_bytes),
		   mmon_fmt_size (b2, sizeof (b2), s.sh[i].free_bytes, raw_bytes),
		   mmon_fmt_size (b3, sizeof (b3), s.sh[i].held_bytes, raw_bytes));
    }

  const std::pair<const char *, uint64_t> rt_rows[] =
  {
    {"thread_heap", s.held.thread_heap}, {"query_context", s.held.query_context},
    {"session_heap", s.held.session_heap}, {"work_buffer", s.held.work_buffer}, {"kept_free", s.held.kept_free}
  };
  mmon_append (buf, buf_size, off, "[Work by Category]\n  %-20s %14s\n", "Category", "Size");
  for (const auto &r : rt_rows)
    {
      if (r.second > 0)
	{
	  mmon_append (buf, buf_size, off, "  %-20s %14s\n", r.first,
		       mmon_fmt_size (b1, sizeof (b1), r.second, raw_bytes));
	}
    }

  mmon_append (buf, buf_size, off, "[Threads by Kind]\n  %-10s %6s %14s %14s\n", "Kind", "Count", "Sum", "Largest");
  for (const auto &t : s.tk)
    {
      if (t.sum > 0)
	{
	  mmon_append (buf, buf_size, off, "  %-10s %6llu %14s %14s\n", t.name, (unsigned long long) t.cnt,
		       mmon_fmt_size (b1, sizeof (b1), t.sum, raw_bytes),
		       mmon_fmt_size (b2, sizeof (b2), t.largest, raw_bytes));
	}
    }

  auto emit = [&] (const char *tag, const mmon_rollup *arr, size_t cnt, size_t show, int li, uint64_t ovf,
		   const char *unit)
  {
    mmon_append (buf, buf_size, off, "[Top %d %s]\n  %10s %5s %-12s %-18s %12s %12s %12s%s\n",
		 s.top_n, tag, "SessionId", "Tran", "User", "Program", "Memory", "Sort/Hash", "Total",
		 li == 0 ? "  Qry" : "");
    for (size_t i = 0; i < show; i++)
      {
	uint64_t tot = arr[i].mem_bytes + arr[i].work_bytes;
	if (li == 0)
	  {
	    mmon_append (buf, buf_size, off, "  %10u %5d %-12s %-18s %12s %12s %12s %4u\n",
			 arr[i].session_id, arr[i].tran_index, s.lbl[li][i].user, s.lbl[li][i].prog,
			 mmon_fmt_size (b1, sizeof (b1), arr[i].mem_bytes, raw_bytes),
			 mmon_fmt_size (b2, sizeof (b2), arr[i].work_bytes, raw_bytes),
			 mmon_fmt_size (b3, sizeof (b3), tot, raw_bytes), arr[i].q_cnt);
	  }
	else
	  {
	    mmon_append (buf, buf_size, off, "  %10u %5d %-12s %-18s %12s %12s %12s\n",
			 arr[i].session_id, arr[i].tran_index, s.lbl[li][i].user, s.lbl[li][i].prog,
			 mmon_fmt_size (b1, sizeof (b1), arr[i].mem_bytes, raw_bytes),
			 mmon_fmt_size (b2, sizeof (b2), arr[i].work_bytes, raw_bytes),
			 mmon_fmt_size (b3, sizeof (b3), tot, raw_bytes));
	  }
      }
    if (cnt > show || ovf > 0)
      {
	uint64_t om = ovf;
	uint64_t ow = 0;
	for (size_t i = show; i < cnt; i++)
	  {
	    om += arr[i].mem_bytes;
	    ow += arr[i].work_bytes;
	  }
	mmon_append (buf, buf_size, off, "  others (%zu %s)  Memory=%s  Sort/Hash=%s  Total=%s\n",
		     cnt - show, unit, mmon_fmt_size (b1, sizeof (b1), om, raw_bytes),
		     mmon_fmt_size (b2, sizeof (b2), ow, raw_bytes),
		     mmon_fmt_size (b3, sizeof (b3), om + ow, raw_bytes));
      }
  };
  emit ("Sessions (includes active queries)", s.sess, s.n_sess, s.show_s, 0, s.overflow_bytes, "sessions");
  emit ("Queries", s.qry, s.n_qry, s.show_q, 1, 0, "queries");
#if !defined (NDEBUG)
  mmon_append (buf, buf_size, off,
	       "-----------------------------------------------------\n"
	       "active_accounts=%zu overflow_accounts=%zu max_stripe_lock_us=%.2f\n",
	       s.total_active, s.overflow_accounts, (double) s.max_stripe_ns / 1000.0);
#endif
  return off;
}

size_t
mmon_build_summary (char *buf, size_t buf_size, int top_n, bool raw_bytes)
{
  mmon_collect_summary (g_mmon_summary, top_n);
  return mmon_format_summary (g_mmon_summary, buf, buf_size, raw_bytes);
}
#endif
#endif // !WINDOWS
