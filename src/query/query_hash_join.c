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
 * query_hash_join.c - Streaming hash join (HASHBUILD_PROC + TARGET_HASH_PROBE,
 *                     Dynamic Hybrid Hash spill, Phase 2 drain, extreme-skew multi-pass).
 */

#include "query_hash_join.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#include "domain_rules.h"
#include "error_manager.h"
#include "expr_batch.h"
#include "expr_compile.h"
#include "fetch.h"
#include "file_manager.h"
#include "list_file.h"
#include "log_impl.h"
#include "memoize.hpp"
#include "memory_alloc.h"
#include "memory_hash.h"
#include "memory_private_allocator.hpp"
#include "memory_segment.h"
#include "work_memory.h"
#include "object_domain.h"
#include "object_domain_convert.h"
#include "object_primitive.h"
#include "page_buffer.h"
#include "perf_monitor.h"
#include "qfile_tuple_layout.h"
#include "query_evaluator.h"
#include "query_executor.h"
#include "query_hash_scan.h"
#include "query_manager.h"
#include "query_opfunc.h"
#include "scan_manager.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "xasl.h"
#include "xasl_predicate.hpp"

#if defined (SERVER_MODE)
#include "partition_sr.h"
#include "thread_manager.hpp"
#include "px_interrupt.hpp"
#include "px_parallel.hpp"
#include "px_scan_pre_execution_info.hpp"
#include "px_scan_result_handler.hpp"
#include "px_thread_safe_queue.hpp"
#include "px_worker_manager.hpp"
#include "scope_exit.hpp"
#include "stream_to_xasl.h"
#include "xasl_cache.h"
#include "xasl_iteration.hpp"
#include "xasl_unpack_info.hpp"
#endif /* SERVER_MODE */
#include "alloc_error.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define HJOIN_MIN_BUCKETS		64
#define HJOIN_SMALL_CHUNK_BYTES		4096
#define HJOIN_MAX_CHUNK_BYTES		(256 * 1024)
#define HJOIN_STACK_COLS		32

#define HJOIN_RTF_MIN_WORDS		64
#define HJOIN_RTF_MAX_WORDS		524288	/* 4 MiB max Blocked Bloom filter */
#define HJOIN_RTF_MAX_BUILD_KEYS	4194304	/* 4M build keys cap for Bloom effectiveness */

#define HJOIN_S2_BLOOM_MIN_WORDS	8	/* 64 B (1 cache line, 512 bits) minimum per partition */
#define HJOIN_S2_BLOOM_SAMPLE		1000
#define HJOIN_S2_BLOOM_SEED		0x517CC1B7U
#define HJOIN_DEPTH2_SEED		0x9E3779B9U

#define HJOIN_PX_BUILD_HT_THRESHOLD	4096
#define HJOIN_EXCH_SCATTER_BYTES	(16 * 1024)
#define HJOIN_EXCH_BUF_BYTES		(32 * 1024)
#define HJOIN_EXCH_MAX_POOL		64

#define HJOIN_SPAGE_OVERFLOW_HEAD	1U

static inline size_t
hjoin_next_pow2 (size_t v)
{
  size_t p = 1;
  while (p < v)
    {
      p <<= 1;
    }
  return p;
}

static inline size_t
hjoin_prev_pow2 (size_t v)
{
  if (v == 0)
    {
      return 0;
    }
  size_t p = 1;
  while ((p << 1) <= v)
    {
      p <<= 1;
    }
  return p;
}

static inline unsigned int
hjoin_log2_pow2 (size_t p)
{
  unsigned int b = 0;
  while ((p >> b) > 1)
    {
      b++;
    }
  return b;
}

/*
 * ============================================================================
 * Compact Record Layout, Zero-Copy Hash Table & Single-VFID Slot Spill Store
 * ============================================================================
 */

typedef struct hjoin_arena_chunk HJOIN_ARENA_CHUNK;
struct hjoin_arena_chunk
{
  HJOIN_ARENA_CHUNK *next;
  size_t cap;
  size_t used;
};

static inline char *
hjoin_chunk_data (HJOIN_ARENA_CHUNK * c)
{
  return (char *) (c + 1);
}

/*
 * Wire/memory record layout shared by retain chunks, slot buffers, exchange batches, and spill pages:
 *   [UINT32 hash32 | MinimalTuple (4B-aligned; first 4B = QFILE_GET_TUPLE_LENGTH(tpl))]
 * Every record starts on a 4-byte boundary so bit 0 of any HJOIN_REC_HDR* is always 0.
 */
typedef struct hjoin_rec_hdr HJOIN_REC_HDR;
struct hjoin_rec_hdr
{
  UINT32 hash32;
};

static inline char *
hjoin_rec_tuple (HJOIN_REC_HDR * rec)
{
  return (char *) (rec + 1);
}

static inline UINT32
hjoin_rec_tuple_size (const HJOIN_REC_HDR * rec)
{
  return (UINT32) QFILE_GET_TUPLE_LENGTH ((const char *) (rec + 1));
}

static inline size_t
hjoin_rec_total_bytes (UINT32 tpl_size)
{
  return sizeof (HJOIN_REC_HDR) + (size_t) DB_ALIGN (tpl_size, 4);
}

static inline uint32_t *
hjoin_rec_matched_flag (HJOIN_REC_HDR * rec)
{
  return (uint32_t *) ((char *) rec + hjoin_rec_total_bytes (hjoin_rec_tuple_size (rec)));
}

/*
 * On-disk PAGE_QRESULT spill page header placed at QFILE_PAGE_HEADER_SIZE (8-byte aligned).
 */
typedef struct hjoin_spill_page_hdr HJOIN_SPILL_PAGE_HDR;
struct hjoin_spill_page_hdr
{
  VPID next_vpid;		/* next data/overflow-head page in partition chain */
  VPID ovf_vpid;		/* continuation chain when HJOIN_SPAGE_OVERFLOW_HEAD is set */
  UINT32 used_bytes;		/* payload bytes in this page */
  UINT32 tuple_cnt;		/* record count in this page (1 for overflow head, 0 for continuation) */
  UINT32 total_rec_len;		/* total bytes of oversized record on head page */
  UINT32 flags;
};

static inline size_t
hjoin_spill_page_hdr_off (void)
{
  return (size_t) DB_ALIGN (QFILE_PAGE_HEADER_SIZE, 8);
}

static inline size_t
hjoin_spill_page_data_off (void)
{
  return hjoin_spill_page_hdr_off () + sizeof (HJOIN_SPILL_PAGE_HDR);
}

static inline size_t
hjoin_spill_page_payload (void)
{
  return (size_t) DB_PAGESIZE - hjoin_spill_page_data_off ();
}

static inline HJOIN_SPILL_PAGE_HDR *
hjoin_spill_page_hdr (PAGE_PTR pg)
{
  return (HJOIN_SPILL_PAGE_HDR *) ((char *) pg + hjoin_spill_page_hdr_off ());
}

static inline char *
hjoin_spill_page_data (PAGE_PTR pg)
{
  return (char *) pg + hjoin_spill_page_data_off ();
}

/*
 * Fixed-size multi-page private slot buffer (bps in {1, 2, 4}).
 * Data is laid out as bps contiguous page slices of hjoin_spill_page_payload() bytes each so flushing
 * a slot to disk is a direct memcpy per page with zero record re-parsing.
 */
typedef struct hjoin_slot HJOIN_SLOT;
struct hjoin_slot
{
  HJOIN_SLOT *next;
  UINT16 cur_page;
  UINT16 bps;
  UINT32 pad;
  UINT32 page_used[4];
  UINT32 page_tuples[4];
};

static inline char *
hjoin_slot_page_data (HJOIN_SLOT * slot, int page_idx)
{
  return (char *) (slot + 1) + (size_t) page_idx *hjoin_spill_page_payload ();
}

static inline size_t
hjoin_slot_alloc_bytes (int bps)
{
  return sizeof (HJOIN_SLOT) + (size_t) bps *hjoin_spill_page_payload ();
}

typedef struct hjoin_part HJOIN_PART;
struct hjoin_part
{
  HJOIN_SLOT *mem_slots;	/* head = active writable slot; tail = full slots */
  UINT32 mem_slot_cnt;
  UINT64 mem_bytes;
  UINT64 mem_tuples;

  VPID first_vpid;		/* head of prepended disk page chain (NULL_VPID if none) */
  UINT64 disk_pages;
  UINT64 disk_bytes;
  UINT64 disk_tuples;

  bool was_flushed;
};

typedef struct hjoin_spill_store HJOIN_SPILL_STORE;
struct hjoin_spill_store
{
  workmem_query_ctx_t *qctx;
  QUERY_ID query_id;
  int num_parts;
  int bps;
  size_t max_slots;		/* 0 = unlimited */
  size_t alloc_slots;
  HJOIN_SLOT *free_slots;
  HJOIN_PART *parts;		/* [num_parts] */
  QMGR_TEMP_FILE *tfile;	/* single TEMP_FILE_MEMBUF_NONE file for all partitions in this store */
  bool stream_flush;		/* true: probe/repartition output store; flush full head slot in place */
  workmem_area_t *wm_area;	/* of the join: the buffers are a part of what it uses. NULL: reported nowhere */
};

typedef struct hjoin_part_seg HJOIN_PART_SEG;
struct hjoin_part_seg
{
  QMGR_TEMP_FILE *tfile;
  VPID first_vpid;
  UINT64 pages;
  UINT64 bytes;
  UINT64 tuples;
};

/* *INDENT-OFF* */
struct hjoin_part_data
{
  cubmem::vector<HJOIN_PART_SEG> segs;
  UINT64 total_pages = 0;
  UINT64 total_bytes = 0;
  UINT64 total_tuples = 0;

  explicit hjoin_part_data (cubmem::heap_id hid)
    : segs (hid)
  {
  }
};
/* *INDENT-ON* */

typedef struct hjoin_part_scanner HJOIN_PART_SCANNER;
struct hjoin_part_scanner
{
  workmem_query_ctx_t *qctx;
  const hjoin_part_data *data;
  size_t seg_idx;
  VPID next_vpid;
  QMGR_TEMP_FILE *cur_tfile;
  PAGE_PTR cur_pg;
  UINT32 cur_off;
  UINT32 cur_used;
  char *ovf_buf;
  size_t ovf_cap;
};

/*
 * Zero-copy hash table:
 *   buckets[b] == 0            -> empty
 *   (buckets[b] & 1) == 0      -> single-entry direct HJOIN_REC_HDR* (zero collision node overhead)
 *   (buckets[b] & 1) == 1      -> head of HJOIN_COLL_NODE chain (masked with ~1)
 */
typedef struct hjoin_coll_node HJOIN_COLL_NODE;
struct hjoin_coll_node
{
  HJOIN_COLL_NODE *next;
  HJOIN_REC_HDR *rec;
};

typedef struct hjoin_ht_iter HJOIN_HT_ITER;
struct hjoin_ht_iter
{
  uintptr_t state;
};

typedef struct hjoin_ht HJOIN_HT;
struct hjoin_ht
{
  workmem_query_ctx_t *qctx;
  uintptr_t *buckets;
  size_t n_buckets;
  size_t max_buckets;
  unsigned int bucket_bits;
  unsigned int lane_bits;	/* 0 = flat; >0 = top lane_bits select disjoint build lane bucket slices */
  unsigned int low_bits;
  UINT64 lane_mask;
  UINT64 low_mask;
  size_t n_entries;
  size_t n_nonempty_buckets;
  size_t resident_bytes;

  HJOIN_ARENA_CHUNK *tuple_chunks;	/* Phase 2 copied [HJOIN_REC_HDR | MinimalTuple] chunks */
  size_t next_tuple_chunk_cap;
  HJOIN_ARENA_CHUNK *coll_chunks;	/* HJOIN_COLL_NODE arena chunks */
  size_t next_coll_chunk_cap;
  HJOIN_ARENA_CHUNK *adopted_chunks;	/* Retain chunks adopted zero-copy into ht0 */
  HJOIN_SLOT *adopted_slots;	/* Resident partition slot buffers adopted zero-copy into ht0 */
};

static inline size_t
hjoin_ht_bucket_idx (const HJOIN_HT * ht, UINT64 h64)
{
  if (ht->lane_bits == 0)
    {
      return (size_t) (h64 & ht->low_mask);
    }
  size_t lane = (size_t) ((h64 >> 48) & ht->lane_mask);
  size_t low = (size_t) (h64 & ht->low_mask);
  return (lane << ht->low_bits) | low;
}

static inline HJOIN_HT_ITER
hjoin_ht_bucket_iter (const HJOIN_HT * ht, UINT64 h64)
{
  HJOIN_HT_ITER it;
  it.state = ht->buckets[hjoin_ht_bucket_idx (ht, h64)];
  return it;
}

static inline HJOIN_REC_HDR *
hjoin_ht_iter_next (HJOIN_HT_ITER * it)
{
  uintptr_t s = it->state;
  if (s == 0)
    {
      return NULL;
    }
  if ((s & (uintptr_t) 1) == 0)
    {
      it->state = 0;
      return (HJOIN_REC_HDR *) s;
    }
  HJOIN_COLL_NODE *node = (HJOIN_COLL_NODE *) (s & ~(uintptr_t) 1);
  it->state = (node->next != NULL) ? ((uintptr_t) node->next | (uintptr_t) 1) : 0;
  return node->rec;
}

static inline bool
hjoin_ht_iter_has_more (const HJOIN_HT_ITER * it)
{
  return it->state != 0;
}

/*
 * Stage 2 per-partition 2-bit Blocked Bloom filter (allocated only when spilling and
 * (!stage1_rtf_active || LEFT || ANTI); 64-byte minimum per partition avoids false sharing).
 */
typedef struct hjoin_s2_bloom HJOIN_S2_BLOOM;
struct hjoin_s2_bloom
{
  workmem_query_ctx_t *qctx;
  UINT64 *words;
  UINT64 word_mask;
  UINT32 words_per_part;
  UINT32 num_parts;
  size_t total_bytes;
  workmem_area_t *wm_area;	/* of the join: the words are a part of what it uses */
};

static inline void
hjoin_s2_bloom_insert (HJOIN_S2_BLOOM * s2, int p, UINT32 h32)
{
  UINT64 h = hjoin_mix64 (h32 ^ HJOIN_S2_BLOOM_SEED);
  UINT64 *pw = s2->words + (size_t) p * (size_t) s2->words_per_part;
  UINT64 idx = (h >> 6) & s2->word_mask;
  UINT64 mask = (1ULL << (h & 63)) | (1ULL << ((h >> 26) & 63));
  pw[idx] |= mask;
}

static inline bool
hjoin_s2_bloom_test (const HJOIN_S2_BLOOM * s2, int p, UINT32 h32)
{
  UINT64 h = hjoin_mix64 (h32 ^ HJOIN_S2_BLOOM_SEED);
  const UINT64 *pw = s2->words + (size_t) p * (size_t) s2->words_per_part;
  UINT64 idx = (h >> 6) & s2->word_mask;
  UINT64 mask = (1ULL << (h & 63)) | (1ULL << ((h >> 26) & 63));
  return (pw[idx] & mask) == mask;
}

typedef struct hjoin_exch_batch HJOIN_EXCH_BATCH;
struct hjoin_exch_batch
{
  HJOIN_EXCH_BATCH *next;
  workmem_query_ctx_t *qctx;
  UINT32 used;
  UINT32 cap;
  UINT32 rows;
  UINT32 pad;
};

static inline char *
hjoin_exch_batch_data (HJOIN_EXCH_BATCH * b)
{
  return (char *) (b + 1);
}

/* *INDENT-OFF* */
struct alignas (64) hjoin_build_lane
{
  int lane_id = 0;
  bool in_retain = true;

  HJOIN_ARENA_CHUNK *retain_chunks = NULL;
  size_t next_retain_cap = HJOIN_SMALL_CHUNK_BYTES;
  size_t retain_bytes = 0;
  size_t wm_reported_bytes = 0;
  UINT64 retain_rows = 0;
  HJOIN_HT *dedup_ht = NULL;

  HJOIN_SPILL_STORE store;
  bool store_inited = false;
  UINT64 lane_mem_limit = 0;
  UINT64 total_rows = 0;

  std::mutex inbox_mu;
  HJOIN_EXCH_BATCH *inbox_head = NULL;
  HJOIN_EXCH_BATCH *inbox_tail = NULL;
  std::mutex owner_mu;

  hjoin_build_lane ()
  {
    memset (&store, 0, sizeof (store));
  }
};

struct alignas (64) hjoin_probe_exch_lane
{
  int lane_id = 0;
  size_t max_slots = 0;
  HJOIN_SPILL_STORE store;
  bool store_inited = false;
  std::mutex inbox_mu;
  HJOIN_EXCH_BATCH *inbox_head = NULL;
  HJOIN_EXCH_BATCH *inbox_tail = NULL;
  std::mutex owner_mu;

  hjoin_probe_exch_lane ()
  {
    memset (&store, 0, sizeof (store));
  }
};

struct hjoin_probe_exch
{
  int num_lanes = 0;
  unsigned int lane_bits = 0;
  int num_parts = 0;
  int bps = 1;
  QUERY_ID query_id = NULL_QUERY_ID;
  workmem_query_ctx_t *qctx = NULL;
  workmem_area_t *wm_area = NULL;
  hjoin_probe_exch_lane *lanes = NULL;
  std::atomic<int> next_worker_id{ 0 };
  std::atomic<int> error_code{ NO_ERROR };
#if defined (SERVER_MODE)
  parallel_query::err_messages_with_lock err_msgs;
#endif
};
/* *INDENT-ON* */

typedef struct hjoin_build_state HJOIN_BUILD_STATE;
struct hjoin_build_state
{
  QUERY_ID query_id;
  workmem_query_ctx_t *qctx;
  workmem_area_t wm_area;
  UINT64 mem_limit;
  UINT64 est_build_bytes;
  UINT64 est_build_keys;
  int key_cnt;
  int col_cnt;
  JOIN_TYPE join_type;
  bool has_during_join_pred;
  bool dedup_keys;
  bool has_nested_probe;
  const HJOIN_KEY_DOMAIN *key_domains;

  QFILE_TUPLE_VALUE_TYPE_LIST type_list;
  HJOIN_HT *ht0;

  int num_parts;
  int bps;
  size_t max_slots;
  int num_lanes;
  unsigned int lane_bits;
  bool spilled;
  bool part0_evicted;
  UINT8 *is_resident;		/* [(num_parts + 7) / 8] bitmap of partitions kept in ht0 */
  hjoin_build_lane *lanes;	/* [num_lanes] */

  bool want_rtf;
  bool rtf_live_during_spill;
  bool px_rtf_aborted;
  HJOIN_RUNTIME_FILTER *rtf;
  UINT64 px_rtf_word_mask;

/* *INDENT-OFF* */
  std::mutex px_init_mu;
  std::atomic<bool> any_spilled{ false };
  std::atomic<int> px_next_worker_id{ 0 };
  std::atomic<int> px_lane_err{ NO_ERROR };
  std::mutex s2_init_mu;
/* *INDENT-ON* */
  HJOIN_S2_BLOOM *s2_bloom;
  bool s2_tried;
  bool px_lanes_inited;
  bool ht0_built;
  bool px_finalized;
  UINT32 px_num_threads;

  UINT64 total_rows;
  UINT64 null_key_rows;
  UINT64 spilled_rows;
  UINT32 spilled_parts;
  double est_fanout;		/* Linear Counting estimate of average rows per distinct build key (>= 1.0) */

  char *tpl_buf;
  size_t tpl_cap;
  DB_VALUE *key_conv_buf;

  TSC_TICKS start_tick;
  UINT64 start_fetches;
  UINT64 start_ioreads;
  bool on_trace;
  bool finalized;
};

static inline bool
hjoin_part_is_resident (const HJOIN_BUILD_STATE * bs, int p)
{
  if (!bs->spilled)
    {
      return true;
    }
  if (bs->is_resident == NULL)
    {
      return false;
    }
  return (bs->is_resident[p >> 3] & (UINT8) (1U << (p & 7))) != 0;
}

static inline void
hjoin_part_set_resident (HJOIN_BUILD_STATE * bs, int p)
{
  bs->is_resident[p >> 3] |= (UINT8) (1U << (p & 7));
}

/*
 * Snapshot of upstream val_list / fptr_list slots [root_xasl .. stop_xasl) packed as MinimalTuple.
 * Shared between Phase 2 probe spill and adaptive serial-to-parallel probe exchange queue.
 */
typedef struct hjoin_upstream_tuple HJOIN_UPSTREAM_TUPLE;
struct hjoin_upstream_tuple
{
  workmem_query_ctx_t *qctx;
  DB_VALUE **vals;
  TP_DOMAIN **doms;
  int val_cnt;
  QFILE_TUPLE_VALUE_TYPE_LIST type_list;
  bool type_ready;
  char *pack_buf;
  size_t pack_cap;
};

typedef enum hjoin_probe_phase
{
  HJOIN_PROBE_INIT = 0,
  HJOIN_PROBE_SCAN,
  HJOIN_PROBE_DONE
} HJOIN_PROBE_PHASE;

typedef struct hjoin_probe_state HJOIN_PROBE_STATE;
/*
 * Trace of a stage's own work: its time, page fetches and page reads. What the rows set off in the scans after the
 * stage is measured too and taken out, so the sums are signed.
 */
typedef struct hjoin_trace_work HJOIN_TRACE_WORK;
struct hjoin_trace_work
{
  INT64 usec;
  INT64 fetches;
  INT64 ioreads;
};

typedef struct hjoin_trace_mark HJOIN_TRACE_MARK;
struct hjoin_trace_mark
{
  TSC_TICKS tick;
  UINT64 fetches;
  UINT64 ioreads;
};

struct hjoin_probe_state
{
  workmem_query_ctx_t *qctx;
  QUERY_ID query_id;
  XASL_NODE *root_xasl;
  XASL_NODE *probe_xasl;
  HJOIN_BUILD_STATE *build_state;
  const HJOIN_KEY_DOMAIN *key_domains;
  int key_cnt;
  int build_val_cnt;
  const int *build_val_pos;
  JOIN_TYPE join_type;

  HJOIN_PROBE_PHASE state;
  HJOIN_HT_ITER curr_iter;
  UINT32 curr_hash32;
  bool matched;

  DB_VALUE *probe_key_vals;
  DB_VALUE *build_key_vals;

  HJOIN_UPSTREAM_TUPLE upstream;
  HJOIN_SPILL_STORE probe_store;
  bool probe_store_inited;
  hjoin_probe_exch *probe_exch;	/* leader-owned co-operative probe exchange */
  hjoin_probe_exch *worker_exch;	/* borrowed pointer on probe workers */
  int worker_lane;
  HJOIN_EXCH_BATCH **worker_scatter;	/* [worker_exch->num_lanes] */
  bool p2_started;
  bool reversed;

  bool s2_active;
  UINT64 s2_probed;
  UINT64 s2_dropped;

/* *INDENT-OFF* */
  std::mutex spill_merge_mutex;
  int spill_merge_err = NO_ERROR;
/* *INDENT-ON* */
  bool is_worker;
  bool on_trace;
  bool exch_worker;		/* a worker of the exchange queue: its counts make the workers' ranges */
  bool had_workers;		/* workers probed for this state (a parallel first scan, the exchange queue, Phase 2) */

  UINT64 probe_rows;
  UINT64 key_rows;
  UINT64 matched_rows;		/* of both phases */
  UINT64 spilled_probe_rows;
  UINT64 phase2_probe_rows;
  UINT64 phase2_matched_rows;
  UINT32 p2_workers;

  HJOIN_TRACE_WORK own;		/* the lookups of the rows as they arrived */
  HJOIN_TRACE_WORK p2_own;	/* the spilled partitions: the leader's part, the workers' pages added */
  INT64 worker_usec_max;	/* the longest "own" of a worker */
  UINT32 exch_merged;		/* exchange workers merged into the three ranges below */
  HJOIN_STAT_RANGE exch_usec;
  HJOIN_STAT_RANGE exch_probe_rows;
  HJOIN_STAT_RANGE exch_matched_rows;
  HJOIN_STAT_RANGE p2_worker_usec;
};

/* a mark is taken before a piece of work and added (sign 1) or taken out (sign -1) after it */
static inline void
hjoin_trace_mark (THREAD_ENTRY * thread_p, HJOIN_TRACE_MARK * mark)
{
  tsc_getticks (&mark->tick);
  mark->fetches = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES);
  mark->ioreads = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS);
}

static inline void
hjoin_trace_add (THREAD_ENTRY * thread_p, const HJOIN_TRACE_MARK * mark, HJOIN_TRACE_WORK * work, int sign)
{
  TSC_TICKS now;
  TSCTIMEVAL tv;

  tsc_getticks (&now);
  tsc_elapsed_time_usec (&tv, now, mark->tick);
  work->usec += sign * ((INT64) tv.tv_sec * 1000000 + (INT64) tv.tv_usec);
  work->fetches += sign * (INT64) (perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES) - mark->fetches);
  work->ioreads += sign * (INT64) (perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS) - mark->ioreads);
}

static inline void
hjoin_stat_range_add (HJOIN_STAT_RANGE * range, UINT64 value, bool first)
{
  if (first || value < range->min)
    {
      range->min = value;
    }
  if (first || value > range->max)
    {
      range->max = value;
    }
}

/*
 * ============================================================================
 * Key Conversion & Canonical Hashing
 * ============================================================================
 */

static TP_DOMAIN_STATUS
hjoin_coerce_key (const DB_VALUE * value, DB_VALUE * result, const TP_DOMAIN * domain, date_conversion_error *)
{
  return tp_value_coerce (value, result, domain);
}

TP_VALUE_CONVERTER
hjoin_key_converter (int conv_kind, DB_TYPE source, const TP_DOMAIN * common)
{
  return conv_kind == DOMAIN_HASH_KEY_COERCED ? hjoin_coerce_key
    : conv_kind == DOMAIN_HASH_KEY_CONVERTED ? tp_value_find_converter (source, common, DOMAIN_CONVERT_IMPLICIT) : NULL;
}

static inline DB_VALUE_COMPARE_RESULT
hjoin_compare_key (const DOMAIN_COMPARE * compare, const DB_VALUE * v1, const DB_VALUE * v2)
{
  if (compare->method != DOMAIN_COMPARE_OBJECT && compare->method != DOMAIN_COMPARE_VALUES
      && compare->method != DOMAIN_COMPARE_KEYS)
    {
      return domain_compare_values (compare, v1, v2, 0, NULL);
    }
  return tp_value_compare_with_error (v1, v2, 1, 0, NULL);
}

/* Returns: 1 ok, 0 NULL, -1 error. */
static inline int
hjoin_convert_key_value (const HJOIN_KEY_DOMAIN * kd, bool is_probe, const DB_VALUE * src, DB_VALUE * dst,
			 const DB_VALUE ** out_val)
{
  if (src == NULL || DB_IS_NULL (src))
    {
      *out_val = NULL;
      return 0;
    }

  int conv_kind = is_probe ? kd->probe_conv_kind : kd->build_conv_kind;
  if (conv_kind == DOMAIN_HASH_KEY_AS_IS || kd->common_dom == NULL)
    {
      *out_val = src;
      return 1;
    }

  TP_VALUE_CONVERTER fn = is_probe ? kd->probe_conv : kd->build_conv;
  if (fn == NULL)
    {
      fn = hjoin_key_converter (conv_kind, DB_VALUE_DOMAIN_TYPE (src), kd->common_dom);
      if (fn == NULL)
	{
	  fn = hjoin_coerce_key;
	}
    }

  pr_clear_value (dst);
  TP_DOMAIN_STATUS status = tp_value_convert (fn, kd->common_dom, src, dst);
  if (status != DOMAIN_COMPATIBLE)
    {
      tp_domain_status_er_set (status, ARG_FILE_LINE, src, kd->common_dom);
      pr_clear_value (dst);
      return -1;
    }

  if (DB_IS_NULL (dst))
    {
      *out_val = NULL;
      return 0;
    }
  *out_val = dst;
  return 1;
}

static inline UINT32
hjoin_hash_key_values (const DB_VALUE * const *vals, int key_cnt)
{
  UINT64 h64 = 0;
  for (int i = 0; i < key_cnt; i++)
    {
      h64 = mht_combinehash64 (h64, mht_valhash64 (vals[i]));
    }
  return mht_foldhash64_to_32 (h64);
}

/*
 * ============================================================================
 * Arena & Hash Table Helpers
 * ============================================================================
 */

static inline void *
hjoin_qctx_alloc (workmem_query_ctx_t * qctx, size_t size)
{
  assert (qctx != NULL);
  return workmem_qctx_alloc (qctx, size);
}

static inline void *
hjoin_qctx_calloc (workmem_query_ctx_t * qctx, size_t nmemb, size_t size)
{
  size_t total = nmemb * size;
  void *p = hjoin_qctx_alloc (qctx, MAX (total, (size_t) 1));
  if (p != NULL && total > 0)
    {
      memset (p, 0, total);
    }
  return p;
}

/* purpose: a string literal for the debug build, what a leak is written to the error log with */
#if defined (SERVER_MODE) && !defined (NDEBUG)
#define hjoin_qctx_alloc_for(qctx, size, purpose) (RESTRACK_HERE (purpose), hjoin_qctx_alloc (qctx, size))
#define hjoin_qctx_calloc_for(qctx, nmemb, size, purpose) \
  (RESTRACK_HERE (purpose), hjoin_qctx_calloc (qctx, nmemb, size))
#else
#define hjoin_qctx_alloc_for(qctx, size, purpose) hjoin_qctx_alloc (qctx, size)
#define hjoin_qctx_calloc_for(qctx, nmemb, size, purpose) hjoin_qctx_calloc (qctx, nmemb, size)
#endif

static inline void
hjoin_qctx_free (workmem_query_ctx_t * qctx, void *ptr)
{
  if (ptr != NULL)
    {
      assert (qctx != NULL);
      (void) memseg_free (workmem_qctx_to_heap_id (qctx), ptr);
    }
}

#if defined (SERVER_MODE)
#define hjoin_qctx_new(qctx, T, ...)       cubmem::alloc_new<T> (workmem_qctx_to_heap_id (qctx), ##__VA_ARGS__)
#define hjoin_qctx_delete(qctx, p)         cubmem::alloc_delete (workmem_qctx_to_heap_id (qctx), (p))
#define hjoin_qctx_new_array(qctx, T, n)   cubmem::alloc_new_array<T> (workmem_qctx_to_heap_id (qctx), (n))
#define hjoin_qctx_delete_array(qctx, p)   cubmem::alloc_delete_array (workmem_qctx_to_heap_id (qctx), (p))
#else /* !SERVER_MODE */
#define hjoin_qctx_new(qctx, T, ...)       new T (__VA_ARGS__)
#define hjoin_qctx_delete(qctx, p)         delete (p)
#define hjoin_qctx_new_array(qctx, T, n)   new T[n] ()
#define hjoin_qctx_delete_array(qctx, p)   delete[] (p)
#endif /* !SERVER_MODE */

static inline int
hjoin_qctx_grow_scratch (workmem_query_ctx_t * qctx, char **buf_p, size_t * cap_p, size_t needed)
{
  if (needed <= *cap_p)
    {
      return NO_ERROR;
    }
  size_t new_cap = DB_ALIGN (needed, 4096);
  char *nb = (char *) hjoin_qctx_alloc_for (qctx, new_cap, "scratch buffer of a hash join");
  if (nb == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_cap);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  hjoin_qctx_free (qctx, *buf_p);
  *buf_p = nb;
  *cap_p = new_cap;
  return NO_ERROR;
}

static void
hjoin_free_chunks (workmem_query_ctx_t * qctx, HJOIN_ARENA_CHUNK * head)
{
  while (head != NULL)
    {
      HJOIN_ARENA_CHUNK *next = head->next;
      hjoin_qctx_free (qctx, head);
      head = next;
    }
}

static void
hjoin_free_slots (workmem_query_ctx_t * qctx, HJOIN_SLOT * head)
{
  while (head != NULL)
    {
      HJOIN_SLOT *next = head->next;
      hjoin_qctx_free (qctx, head);
      head = next;
    }
}

static void
hjoin_exch_batch_free (HJOIN_EXCH_BATCH * b)
{
  if (b == NULL)
    {
      return;
    }
  assert (b->qctx != NULL);
  workmem_query_ctx_t *qctx = b->qctx;
  b->qctx = NULL;
  memseg_free (workmem_qctx_to_heap_id (qctx), b);
}

static void
hjoin_free_batches (HJOIN_EXCH_BATCH * head)
{
  while (head != NULL)
    {
      HJOIN_EXCH_BATCH *next = head->next;
      hjoin_exch_batch_free (head);
      head = next;
    }
}

static char *
hjoin_arena_alloc_align (workmem_query_ctx_t * qctx, HJOIN_ARENA_CHUNK ** head, size_t * next_cap,
			 size_t * resident_bytes, size_t bytes, size_t align)
{
  size_t aligned = DB_ALIGN (bytes, align);
  HJOIN_ARENA_CHUNK *c = *head;

  if (c == NULL || c->cap - c->used < aligned)
    {
      /* next_cap covers the headers too, so that four of the largest chunks fill a 1 MiB extent of the query context;
       * with the headers on top only three fit and a quarter of the extent is lost. */
      size_t cap = *next_cap - sizeof (HJOIN_ARENA_CHUNK) - 32;
      if (cap < aligned)
	{
	  cap = DB_ALIGN (aligned, 4096);
	}
      c =
	(HJOIN_ARENA_CHUNK *) hjoin_qctx_alloc_for (qctx, sizeof (HJOIN_ARENA_CHUNK) + cap,
						    "record chunk of a hash join table");
      if (c == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_ARENA_CHUNK) + cap);
	  return NULL;
	}
      c->next = *head;
      c->cap = cap;
      c->used = 0;
      *head = c;
      if (resident_bytes != NULL)
	{
	  *resident_bytes += sizeof (HJOIN_ARENA_CHUNK);
	}
      if (*next_cap < HJOIN_MAX_CHUNK_BYTES)
	{
	  *next_cap = MIN (*next_cap * 2, (size_t) HJOIN_MAX_CHUNK_BYTES);
	}
    }

  char *ptr = hjoin_chunk_data (c) + c->used;
  c->used += aligned;
  if (resident_bytes != NULL)
    {
      *resident_bytes += aligned;
    }
  return ptr;
}

static inline char *
hjoin_arena_alloc (workmem_query_ctx_t * qctx, HJOIN_ARENA_CHUNK ** head, size_t * next_cap, size_t * resident_bytes,
		   size_t bytes)
{
  return hjoin_arena_alloc_align (qctx, head, next_cap, resident_bytes, bytes, 8);
}

static inline char *
hjoin_arena_alloc_rec (workmem_query_ctx_t * qctx, HJOIN_ARENA_CHUNK ** head, size_t * next_cap,
		       size_t * resident_bytes, size_t rec_len)
{
  assert ((rec_len & 3) == 0);
  return hjoin_arena_alloc_align (qctx, head, next_cap, resident_bytes, rec_len, 4);
}

static inline size_t
hjoin_max_buckets_for_limit (UINT64 mem_limit)
{
  if (mem_limit == 0)
    {
      return 0;
    }
  size_t max_nb = (size_t) (mem_limit / (8ULL * sizeof (uintptr_t)));
  size_t pow2 = (size_t) HJOIN_MIN_BUCKETS;
  while (pow2 * 2 <= max_nb && pow2 < (1ULL << 26))
    {
      pow2 *= 2;
    }
  return pow2;
}

static HJOIN_HT *
hjoin_ht_create_sliced (workmem_query_ctx_t * qctx, size_t initial_buckets, unsigned int lane_bits)
{
  size_t min_b = MAX ((size_t) HJOIN_MIN_BUCKETS, ((size_t) 1 << lane_bits) * 8ULL);
  size_t nb = hjoin_next_pow2 (MAX (initial_buckets, min_b));
  HJOIN_HT *ht = (HJOIN_HT *) hjoin_qctx_calloc_for (qctx, 1, sizeof (HJOIN_HT), "hash join table");
  if (ht == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_HT));
      return NULL;
    }

  ht->qctx = qctx;
  ht->buckets = (uintptr_t *) hjoin_qctx_calloc_for (qctx, nb, sizeof (uintptr_t), "buckets of a hash join table");
  if (ht->buckets == NULL)
    {
      hjoin_qctx_free (qctx, ht);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, nb * sizeof (uintptr_t));
      return NULL;
    }
  ht->n_buckets = nb;
  ht->max_buckets = 0;
  ht->bucket_bits = hjoin_log2_pow2 (nb);
  ht->lane_bits = lane_bits;
  ht->low_bits = ht->bucket_bits - lane_bits;
  ht->lane_mask = (lane_bits > 0) ? (((UINT64) 1 << lane_bits) - 1) : 0;
  ht->low_mask = ((UINT64) 1 << ht->low_bits) - 1;
  ht->next_tuple_chunk_cap = HJOIN_SMALL_CHUNK_BYTES;
  ht->next_coll_chunk_cap = HJOIN_SMALL_CHUNK_BYTES;
  ht->resident_bytes = sizeof (HJOIN_HT) + nb * sizeof (uintptr_t);
  return ht;
}

static inline HJOIN_HT *
hjoin_ht_create (workmem_query_ctx_t * qctx, size_t initial_buckets)
{
  return hjoin_ht_create_sliced (qctx, initial_buckets, 0);
}

static void
hjoin_ht_destroy (HJOIN_HT * ht)
{
  if (ht == NULL)
    {
      return;
    }
  workmem_query_ctx_t *qctx = ht->qctx;
  hjoin_free_chunks (qctx, ht->tuple_chunks);
  hjoin_free_chunks (qctx, ht->coll_chunks);
  hjoin_free_chunks (qctx, ht->adopted_chunks);
  hjoin_free_slots (qctx, ht->adopted_slots);
  hjoin_qctx_free (qctx, ht->buckets);
  hjoin_qctx_free (qctx, ht);
}

static inline int
hjoin_ht_insert_rec_arena (HJOIN_HT * ht, HJOIN_REC_HDR * rec, UINT64 h64, HJOIN_ARENA_CHUNK ** coll_head,
			   size_t * coll_next_cap, size_t * bytes_acc, size_t * nonempty_cnt)
{
  assert (((uintptr_t) rec & (uintptr_t) 1) == 0);
  size_t b = hjoin_ht_bucket_idx (ht, h64);
  uintptr_t cur = ht->buckets[b];

  if (cur == 0)
    {
      ht->buckets[b] = (uintptr_t) rec;
      (*nonempty_cnt)++;
      return NO_ERROR;
    }
  if ((cur & (uintptr_t) 1) == 0)
    {
      HJOIN_COLL_NODE *pair = (HJOIN_COLL_NODE *) hjoin_arena_alloc (ht->qctx, coll_head, coll_next_cap, bytes_acc,
								     2 * sizeof (HJOIN_COLL_NODE));
      if (pair == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      pair[0].rec = (HJOIN_REC_HDR *) cur;
      pair[0].next = NULL;
      pair[1].rec = rec;
      pair[1].next = &pair[0];
      ht->buckets[b] = (uintptr_t) (&pair[1]) | (uintptr_t) 1;
      return NO_ERROR;
    }

  HJOIN_COLL_NODE *node =
    (HJOIN_COLL_NODE *) hjoin_arena_alloc (ht->qctx, coll_head, coll_next_cap, bytes_acc, sizeof (HJOIN_COLL_NODE));
  if (node == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  node->rec = rec;
  node->next = (HJOIN_COLL_NODE *) (cur & ~(uintptr_t) 1);
  ht->buckets[b] = (uintptr_t) node | (uintptr_t) 1;
  return NO_ERROR;
}

static int
hjoin_ht_rehash (HJOIN_HT * ht)
{
  assert (ht->lane_bits == 0);
  size_t new_nb = ht->n_buckets * 2;
  unsigned int new_bits = ht->bucket_bits + 1;
  uintptr_t *new_buckets =
    (uintptr_t *) hjoin_qctx_calloc_for (ht->qctx, new_nb, sizeof (uintptr_t), "larger buckets of a hash join table");
  if (new_buckets == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_nb * sizeof (uintptr_t));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  HJOIN_ARENA_CHUNK *new_coll = NULL;
  size_t new_coll_cap = HJOIN_SMALL_CHUNK_BYTES;
  size_t new_coll_bytes = 0;
  UINT64 new_low_mask = ((UINT64) 1 << new_bits) - 1;

  size_t new_nonempty = 0;
  for (size_t i = 0; i < ht->n_buckets; i++)
    {
      HJOIN_HT_ITER it;
      it.state = ht->buckets[i];
      HJOIN_REC_HDR *rec;
      while ((rec = hjoin_ht_iter_next (&it)) != NULL)
	{
	  size_t b = (size_t) (hjoin_mix64 (rec->hash32) & new_low_mask);
	  uintptr_t cur = new_buckets[b];
	  if (cur == 0)
	    {
	      new_buckets[b] = (uintptr_t) rec;
	      new_nonempty++;
	    }
	  else if ((cur & (uintptr_t) 1) == 0)
	    {
	      HJOIN_COLL_NODE *pair =
		(HJOIN_COLL_NODE *) hjoin_arena_alloc (ht->qctx, &new_coll, &new_coll_cap, &new_coll_bytes,
						       2 * sizeof (HJOIN_COLL_NODE));
	      if (pair == NULL)
		{
		  hjoin_free_chunks (ht->qctx, new_coll);
		  hjoin_qctx_free (ht->qctx, new_buckets);
		  return ER_OUT_OF_VIRTUAL_MEMORY;
		}
	      pair[0].rec = (HJOIN_REC_HDR *) cur;
	      pair[0].next = NULL;
	      pair[1].rec = rec;
	      pair[1].next = &pair[0];
	      new_buckets[b] = (uintptr_t) (&pair[1]) | (uintptr_t) 1;
	    }
	  else
	    {
	      HJOIN_COLL_NODE *node =
		(HJOIN_COLL_NODE *) hjoin_arena_alloc (ht->qctx, &new_coll, &new_coll_cap, &new_coll_bytes,
						       sizeof (HJOIN_COLL_NODE));
	      if (node == NULL)
		{
		  hjoin_free_chunks (ht->qctx, new_coll);
		  hjoin_qctx_free (ht->qctx, new_buckets);
		  return ER_OUT_OF_VIRTUAL_MEMORY;
		}
	      node->rec = rec;
	      node->next = (HJOIN_COLL_NODE *) (cur & ~(uintptr_t) 1);
	      new_buckets[b] = (uintptr_t) node | (uintptr_t) 1;
	    }
	}
    }

  /* Subtract old coll chunks estimate by recomputing bucket+coll contribution cleanly. */
  size_t old_coll_bytes = 0;
  for (HJOIN_ARENA_CHUNK * c = ht->coll_chunks; c != NULL; c = c->next)
    {
      old_coll_bytes += sizeof (HJOIN_ARENA_CHUNK) + c->used;
    }
  size_t old_b_bytes = ht->n_buckets * sizeof (uintptr_t);
  size_t new_b_bytes = new_nb * sizeof (uintptr_t);
  if (ht->resident_bytes >= old_b_bytes + old_coll_bytes)
    {
      ht->resident_bytes -= (old_b_bytes + old_coll_bytes);
    }
  ht->resident_bytes += new_b_bytes + new_coll_bytes;

  hjoin_free_chunks (ht->qctx, ht->coll_chunks);
  hjoin_qctx_free (ht->qctx, ht->buckets);
  ht->buckets = new_buckets;
  ht->coll_chunks = new_coll;
  ht->next_coll_chunk_cap = new_coll_cap;
  ht->n_buckets = new_nb;
  ht->n_nonempty_buckets = new_nonempty;
  ht->bucket_bits = new_bits;
  ht->low_bits = new_bits;
  ht->low_mask = new_low_mask;
  return NO_ERROR;
}

static int
hjoin_ht_insert_rec (HJOIN_HT * ht, HJOIN_REC_HDR * rec, UINT64 h64, bool allow_rehash)
{
  if (allow_rehash && ht->lane_bits == 0 && ht->n_entries >= ht->n_buckets
      && (ht->max_buckets == 0 || ht->n_buckets < ht->max_buckets))
    {
      int err = hjoin_ht_rehash (ht);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  int err = hjoin_ht_insert_rec_arena (ht, rec, h64, &ht->coll_chunks, &ht->next_coll_chunk_cap, &ht->resident_bytes,
				       &ht->n_nonempty_buckets);
  if (err == NO_ERROR)
    {
      ht->n_entries++;
    }
  return err;
}

static int
hjoin_ht_insert_tuple_copy (HJOIN_HT * ht, UINT32 hash32, UINT64 h64, const char *tpl_bytes, UINT32 tpl_size,
			    bool allow_rehash, bool track_matched)
{
  size_t base_len = hjoin_rec_total_bytes (tpl_size);
  size_t alloc_len = track_matched ? (base_len + sizeof (uint32_t)) : base_len;
  HJOIN_REC_HDR *rec = (HJOIN_REC_HDR *) hjoin_arena_alloc_rec (ht->qctx, &ht->tuple_chunks, &ht->next_tuple_chunk_cap,
								&ht->resident_bytes, alloc_len);
  if (rec == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  rec->hash32 = hash32;
  if (tpl_size > 0)
    {
      memcpy (hjoin_rec_tuple (rec), tpl_bytes, tpl_size);
    }
  if (track_matched)
    {
      *(uint32_t *) ((char *) rec + base_len) = 0U;
    }
  return hjoin_ht_insert_rec (ht, rec, h64, allow_rehash);
}

/*
 * ============================================================================
 * Stage 2 Per-Partition Blocked Bloom Filter & Dynamic (Fanout, BPS) Sizing
 * ============================================================================
 */

static HJOIN_S2_BLOOM *
hjoin_s2_bloom_create (workmem_query_ctx_t * qctx, workmem_area_t * wm_area, int num_parts, UINT64 mem_limit)
{
  if (num_parts <= 0 || mem_limit == 0)
    {
      return NULL;
    }
  UINT64 budget = mem_limit / 20ULL;
  UINT64 min_total = (UINT64) num_parts * (UINT64) HJOIN_S2_BLOOM_MIN_WORDS * sizeof (UINT64);
  if (budget < min_total)
    {
      return NULL;
    }
  size_t raw_wpp = (size_t) (budget / ((UINT64) num_parts * sizeof (UINT64)));
  size_t wpp = hjoin_prev_pow2 (raw_wpp);
  if (wpp < HJOIN_S2_BLOOM_MIN_WORDS)
    {
      wpp = HJOIN_S2_BLOOM_MIN_WORDS;
    }
  size_t total_words = (size_t) num_parts * wpp;
  size_t total_bytes = total_words * sizeof (UINT64);
  cubmem::no_refusal scope (total_bytes);	/* as in hjoin_rtf_alloc () */

  HJOIN_S2_BLOOM *s2 =
    (HJOIN_S2_BLOOM *) hjoin_qctx_calloc_for (qctx, 1, sizeof (HJOIN_S2_BLOOM), "second bloom filter of a hash join");
  if (s2 == NULL)
    {
      er_clear ();
      return NULL;
    }
  s2->qctx = qctx;
  s2->words =
    (UINT64 *) hjoin_qctx_calloc_for (qctx, total_words, sizeof (UINT64),
				      "words of the second bloom filter of a hash join");
  if (s2->words == NULL)
    {
      er_clear ();
      hjoin_qctx_free (qctx, s2);
      return NULL;
    }
  s2->words_per_part = (UINT32) wpp;
  s2->word_mask = (UINT64) (wpp - 1);
  s2->num_parts = (UINT32) num_parts;
  s2->total_bytes = total_bytes;
  s2->wm_area = wm_area;
  workmem_area_add_used_concurrent (wm_area, (int64_t) total_bytes);
  return s2;
}

static void
hjoin_s2_bloom_destroy (HJOIN_S2_BLOOM * s2)
{
  if (s2 == NULL)
    {
      return;
    }
  workmem_query_ctx_t *qctx = s2->qctx;
  workmem_area_add_used_concurrent (s2->wm_area, -(int64_t) s2->total_bytes);
  hjoin_qctx_free (qctx, s2->words);
  hjoin_qctx_free (qctx, s2);
}

/*
 * Compute dynamic (fanout, bps, max_slots) from workarea budget M and estimated build input bytes.
 * Selects the largest bps in {4, 2, 1} satisfying mSlots > 1.5 * F, F >= 8, and est_build_bytes / F < usable.
 */
static void
hjoin_compute_fanout_and_bps (UINT64 mem_limit, UINT64 est_build_bytes, int min_lanes, int *out_parts, int *out_bps,
			      size_t * out_max_slots)
{
  if (mem_limit == 0)
    {
      int p = MAX (HJOIN_DEFAULT_NUM_PARTS, (int) hjoin_next_pow2 ((size_t) MAX (min_lanes, 1)));
      *out_parts = MIN (p, HJOIN_MAX_NUM_PARTS);
      *out_bps = 4;
      *out_max_slots = 0;
      return;
    }

  UINT64 overhead = MIN (mem_limit / 8ULL, (mem_limit / 20ULL) + 32768ULL);
  UINT64 usable = (mem_limit > overhead) ? (mem_limit - overhead) : mem_limit;
  const int bps_candidates[3] = { 4, 2, 1 };

  for (int ci = 0; ci < 3; ci++)
    {
      int bps = bps_candidates[ci];
      UINT64 slot_bytes = (UINT64) bps * (UINT64) DB_PAGESIZE;
      UINT64 m_slots = usable / slot_bytes;
      /* Largest power-of-2 F with m_slots > 1.5 * F (i.e. 2 * m_slots > 3 * F). */
      UINT64 f_max = 0;
      if (m_slots >= 4)
	{
	  UINT64 raw_f = (m_slots * 2ULL - 1ULL) / 3ULL;
	  f_max = (UINT64) hjoin_prev_pow2 ((size_t) raw_f);
	  if (f_max > (UINT64) HJOIN_MAX_NUM_PARTS)
	    {
	      f_max = (UINT64) HJOIN_MAX_NUM_PARTS;
	    }
	}

      bool viable = false;
      if (f_max >= 8)
	{
	  if (est_build_bytes == 0)
	    {
	      viable = (f_max >= (UINT64) HJOIN_UNKNOWN_MAX_PARTS || bps == 1);
	    }
	  else
	    {
	      viable = (est_build_bytes <= usable * f_max);
	    }
	}

      if (viable || bps == 1)
	{
	  if (f_max < (UINT64) HJOIN_MIN_NUM_PARTS)
	    {
	      *out_parts = HJOIN_MIN_NUM_PARTS;
	      *out_bps = 1;
	      *out_max_slots = (size_t) MAX (m_slots, (UINT64) HJOIN_MIN_NUM_PARTS);
	      return;
	    }

	  UINT64 f;
	  if (est_build_bytes == 0)
	    {
	      f = MIN (f_max, (UINT64) HJOIN_UNKNOWN_MAX_PARTS);
	      if (f < (UINT64) HJOIN_MIN_NUM_PARTS)
		{
		  f = (UINT64) HJOIN_MIN_NUM_PARTS;
		}
	    }
	  else
	    {
	      UINT64 i_slots = (est_build_bytes + slot_bytes - 1ULL) / slot_bytes;
	      f = MIN ((UINT64) HJOIN_DEFAULT_NUM_PARTS, f_max);
	      if (f < (UINT64) HJOIN_MIN_NUM_PARTS)
		{
		  f = (UINT64) HJOIN_MIN_NUM_PARTS;
		}
	      while (f < f_max && (f * f < f + i_slots || est_build_bytes > usable * f))
		{
		  f <<= 1;
		}
	    }

	  *out_parts = (int) f;
	  *out_bps = bps;
	  *out_max_slots = (size_t) MAX (m_slots, (UINT64) f + 2ULL);
	  return;
	}
    }

  *out_parts = HJOIN_MIN_NUM_PARTS;
  *out_bps = 1;
  *out_max_slots = (size_t) HJOIN_MIN_NUM_PARTS;
}

/*
 * ============================================================================
 * Single Temp-VFID Spill Store & Private Slot Pool (0 pinned pgbuf pages)
 * ============================================================================
 */

static int
hjoin_spill_store_init (HJOIN_SPILL_STORE * st, workmem_query_ctx_t * qctx, workmem_area_t * wm_area, QUERY_ID query_id,
			int num_parts, int bps, size_t max_slots)
{
  memset (st, 0, sizeof (*st));
  st->wm_area = wm_area;
  st->qctx = qctx;
  st->query_id = query_id;
  st->num_parts = num_parts;
  st->bps = bps;
  st->max_slots = max_slots;
  st->parts =
    (HJOIN_PART *) hjoin_qctx_calloc_for (qctx, (size_t) num_parts, sizeof (HJOIN_PART),
					  "partitions of a hash join spill store");
  if (st->parts == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) num_parts * sizeof (HJOIN_PART));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int i = 0; i < num_parts; i++)
    {
      VPID_SET_NULL (&st->parts[i].first_vpid);
    }
  return NO_ERROR;
}

static int
hjoin_spill_store_ensure_tfile (THREAD_ENTRY * thread_p, HJOIN_SPILL_STORE * st)
{
  if (st->tfile != NULL)
    {
      return NO_ERROR;
    }
  st->tfile = qmgr_create_new_temp_file (thread_p, st->query_id, TEMP_FILE_MEMBUF_NONE);
  if (st->tfile == NULL)
    {
      return ER_FAILED;
    }
  return NO_ERROR;
}

static inline void
hjoin_slot_reset (HJOIN_SLOT * slot, int bps)
{
  slot->next = NULL;
  slot->cur_page = 0;
  slot->bps = (UINT16) bps;
  slot->page_used[0] = 0;
  slot->page_used[1] = 0;
  slot->page_used[2] = 0;
  slot->page_used[3] = 0;
  slot->page_tuples[0] = 0;
  slot->page_tuples[1] = 0;
  slot->page_tuples[2] = 0;
  slot->page_tuples[3] = 0;
}

static inline size_t
hjoin_spill_store_bytes (const HJOIN_SPILL_STORE * st)
{
  return st->alloc_slots * hjoin_slot_alloc_bytes (st->bps);
}

static inline void
hjoin_spill_store_report (HJOIN_SPILL_STORE * st, int64_t slots)
{
  if (st->wm_area != NULL)
    {
      workmem_area_add_used_concurrent (st->wm_area, slots * (int64_t) hjoin_slot_alloc_bytes (st->bps));
    }
}

static inline bool
hjoin_spill_store_is_over_grant (const HJOIN_SPILL_STORE * st)
{
  if (st->wm_area == NULL || !st->wm_area->registered)
    {
      return false;
    }
  size_t grant = __atomic_load_n (&st->wm_area->grant_bytes, __ATOMIC_RELAXED);
  return grant < st->wm_area->op_max_bytes
    && __atomic_load_n (&st->wm_area->reported_used_bytes, __ATOMIC_RELAXED) > grant;
}

/* Whether the store may take one more buffer. max_slots is from the grant at the start of the join, which may be lower now;
 * while it is the whole operator memory, max_slots alone counts, as the filters of the join are beside that memory.
 * One buffer for each partition is never refused: with less, a page would be written for each row. */
static bool
hjoin_spill_store_may_grow (HJOIN_SPILL_STORE * st)
{
  if (st->max_slots > 0 && st->alloc_slots >= st->max_slots)
    {
      return false;
    }
  if (st->wm_area == NULL || !st->wm_area->registered)
    {
      return true;
    }
  size_t want =
    __atomic_load_n (&st->wm_area->reported_used_bytes, __ATOMIC_RELAXED) + hjoin_slot_alloc_bytes (st->bps);
  size_t grant = workmem_area_check_grant (st->wm_area, want);
  return grant >= st->wm_area->op_max_bytes || want <= grant || st->alloc_slots < (size_t) st->num_parts;
}

static HJOIN_SLOT *
hjoin_spill_store_alloc_slot (HJOIN_SPILL_STORE * st)
{
  if (st->free_slots != NULL)
    {
      HJOIN_SLOT *s = st->free_slots;
      st->free_slots = s->next;
      hjoin_slot_reset (s, st->bps);
      return s;
    }
  size_t sz = hjoin_slot_alloc_bytes (st->bps);
  HJOIN_SLOT *s = (HJOIN_SLOT *) hjoin_qctx_alloc_for (st->qctx, sz, "slot of a hash join partition");
  if (s == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sz);
      return NULL;
    }
  hjoin_slot_reset (s, st->bps);
  st->alloc_slots++;
  hjoin_spill_store_report (st, 1);
  return s;
}

static int
hjoin_spill_store_flush_slot (THREAD_ENTRY * thread_p, HJOIN_SPILL_STORE * st, HJOIN_PART * part, HJOIN_SLOT * slot,
			      bool return_to_pool)
{
  UINT64 flushed_bytes = 0;
  UINT64 flushed_tuples = 0;
  int err = NO_ERROR;

  for (int i = 0; i <= (int) slot->cur_page; i++)
    {
      flushed_bytes += slot->page_used[i];
      flushed_tuples += slot->page_tuples[i];
    }

  if (flushed_tuples > 0)
    {
      err = hjoin_spill_store_ensure_tfile (thread_p, st);
      if (err == NO_ERROR)
	{
	  for (int i = 0; i <= (int) slot->cur_page; i++)
	    {
	      if (slot->page_used[i] == 0)
		{
		  continue;
		}
	      VPID vpid;
	      PAGE_PTR pg = qmgr_get_new_page (thread_p, &vpid, st->tfile);
	      if (pg == NULL)
		{
		  int er = er_errid ();
		  err = (er != NO_ERROR) ? er : ER_FAILED;
		  break;
		}
	      HJOIN_SPILL_PAGE_HDR *hdr = hjoin_spill_page_hdr (pg);
	      hdr->next_vpid = part->first_vpid;
	      VPID_SET_NULL (&hdr->ovf_vpid);
	      hdr->used_bytes = slot->page_used[i];
	      hdr->tuple_cnt = slot->page_tuples[i];
	      hdr->total_rec_len = 0;
	      hdr->flags = 0;
	      memcpy (hjoin_spill_page_data (pg), hjoin_slot_page_data (slot, i), slot->page_used[i]);
	      qmgr_set_dirty_page (thread_p, pg, FREE, NULL, st->tfile);

	      part->first_vpid = vpid;
	      part->disk_pages++;
	      part->disk_bytes += slot->page_used[i];
	      part->disk_tuples += slot->page_tuples[i];
	    }
	}
      if (part->mem_bytes >= flushed_bytes)
	{
	  part->mem_bytes -= flushed_bytes;
	}
      else
	{
	  part->mem_bytes = 0;
	}
      if (part->mem_tuples >= flushed_tuples)
	{
	  part->mem_tuples -= flushed_tuples;
	}
      else
	{
	  part->mem_tuples = 0;
	}
      part->was_flushed = true;
    }

  HJOIN_SLOT *saved_next = return_to_pool ? NULL : slot->next;
  hjoin_slot_reset (slot, st->bps);
  if (return_to_pool)
    {
      slot->next = st->free_slots;
      st->free_slots = slot;
    }
  else
    {
      slot->next = saved_next;
    }
  return err;
}

static int
hjoin_spill_store_write_overflow (THREAD_ENTRY * thread_p, HJOIN_SPILL_STORE * st, HJOIN_PART * part, UINT32 h32,
				  const char *tpl, UINT32 tpl_size)
{
  int err = hjoin_spill_store_ensure_tfile (thread_p, st);
  if (err != NO_ERROR)
    {
      return err;
    }

  size_t payload = hjoin_spill_page_payload ();
  size_t total_len = hjoin_rec_total_bytes (tpl_size);
  assert (total_len > payload);

  VPID head_vpid;
  PAGE_PTR head_pg = qmgr_get_new_page (thread_p, &head_vpid, st->tfile);
  if (head_pg == NULL)
    {
      int er = er_errid ();
      return (er != NO_ERROR) ? er : ER_FAILED;
    }

  char *head_dst = hjoin_spill_page_data (head_pg);
  ((HJOIN_REC_HDR *) head_dst)->hash32 = h32;
  size_t first_tpl_bytes = payload - sizeof (HJOIN_REC_HDR);
  memcpy (head_dst + sizeof (HJOIN_REC_HDR), tpl, first_tpl_bytes);

  HJOIN_SPILL_PAGE_HDR *head_hdr = hjoin_spill_page_hdr (head_pg);
  head_hdr->next_vpid = part->first_vpid;
  VPID_SET_NULL (&head_hdr->ovf_vpid);
  head_hdr->used_bytes = (UINT32) payload;
  head_hdr->tuple_cnt = 1;
  head_hdr->total_rec_len = (UINT32) total_len;
  head_hdr->flags = HJOIN_SPAGE_OVERFLOW_HEAD;

  /* Link continuation pages while holding at most 2 pages fixed at once. */
  size_t tpl_off = first_tpl_bytes;
  PAGE_PTR prev_pg = head_pg;
  bool prev_is_head = true;
  UINT64 pages_written = 1;

  while (tpl_off < (size_t) tpl_size)
    {
      VPID cont_vpid;
      PAGE_PTR cont_pg = qmgr_get_new_page (thread_p, &cont_vpid, st->tfile);
      if (cont_pg == NULL)
	{
	  int er = er_errid ();
	  qmgr_set_dirty_page (thread_p, prev_pg, FREE, NULL, st->tfile);
	  return (er != NO_ERROR) ? er : ER_FAILED;
	}
      pages_written++;

      if (prev_is_head)
	{
	  hjoin_spill_page_hdr (prev_pg)->ovf_vpid = cont_vpid;
	}
      else
	{
	  hjoin_spill_page_hdr (prev_pg)->next_vpid = cont_vpid;
	}
      qmgr_set_dirty_page (thread_p, prev_pg, FREE, NULL, st->tfile);

      size_t chunk = MIN ((size_t) tpl_size - tpl_off, payload);
      HJOIN_SPILL_PAGE_HDR *chdr = hjoin_spill_page_hdr (cont_pg);
      VPID_SET_NULL (&chdr->next_vpid);
      VPID_SET_NULL (&chdr->ovf_vpid);
      chdr->used_bytes = (UINT32) chunk;
      chdr->tuple_cnt = 0;
      chdr->total_rec_len = 0;
      chdr->flags = 0;
      memcpy (hjoin_spill_page_data (cont_pg), tpl + tpl_off, chunk);
      tpl_off += chunk;

      prev_pg = cont_pg;
      prev_is_head = false;
    }

  qmgr_set_dirty_page (thread_p, prev_pg, FREE, NULL, st->tfile);

  part->first_vpid = head_vpid;
  part->disk_pages += pages_written;
  part->disk_bytes += total_len;
  part->disk_tuples++;
  part->was_flushed = true;
  return NO_ERROR;
}

static int
hjoin_spill_store_flush_non_head_slots (THREAD_ENTRY * thread_p, HJOIN_SPILL_STORE * st, HJOIN_PART * part)
{
  if (part->mem_slots == NULL || part->mem_slots->next == NULL)
    {
      return NO_ERROR;
    }
  HJOIN_SLOT *cur = part->mem_slots->next;
  part->mem_slots->next = NULL;
  part->mem_slot_cnt = 1;
  int err = NO_ERROR;

  while (cur != NULL)
    {
      HJOIN_SLOT *nxt = cur->next;
      cur->next = NULL;
      int ferr = hjoin_spill_store_flush_slot (thread_p, st, part, cur, true);
      if (err == NO_ERROR && ferr != NO_ERROR)
	{
	  err = ferr;
	}
      cur = nxt;
    }
  return err;
}

static int
hjoin_spill_store_flush_part (THREAD_ENTRY * thread_p, HJOIN_SPILL_STORE * st, int local_p)
{
  HJOIN_PART *part = &st->parts[local_p];
  HJOIN_SLOT *cur = part->mem_slots;
  part->mem_slots = NULL;
  part->mem_slot_cnt = 0;
  int err = NO_ERROR;

  while (cur != NULL)
    {
      HJOIN_SLOT *nxt = cur->next;
      cur->next = NULL;
      int ferr = hjoin_spill_store_flush_slot (thread_p, st, part, cur, true);
      if (err == NO_ERROR && ferr != NO_ERROR)
	{
	  err = ferr;
	}
      cur = nxt;
    }
  return err;
}

static int
hjoin_spill_store_evict_one (THREAD_ENTRY * thread_p, HJOIN_SPILL_STORE * st, int skip_local_p)
{
  /* 1. Prefer an already-flushed partition holding extra full slots. */
  for (int i = 0; i < st->num_parts; i++)
    {
      if (st->parts[i].was_flushed && st->parts[i].mem_slot_cnt > 1)
	{
	  return hjoin_spill_store_flush_non_head_slots (thread_p, st, &st->parts[i]);
	}
    }

  /* 2. Evict full slots from the largest unflushed in-memory partition (on-demand flush). */
  int best = -1;
  UINT32 best_slots = 0;
  UINT64 best_bytes = 0;
  for (int i = 0; i < st->num_parts; i++)
    {
      if (i == skip_local_p || st->parts[i].was_flushed || st->parts[i].mem_slots == NULL)
	{
	  continue;
	}
      if (st->parts[i].mem_slot_cnt > best_slots
	  || (st->parts[i].mem_slot_cnt == best_slots && st->parts[i].mem_bytes > best_bytes))
	{
	  best = i;
	  best_slots = st->parts[i].mem_slot_cnt;
	  best_bytes = st->parts[i].mem_bytes;
	}
    }
  if (best < 0 && skip_local_p >= 0 && skip_local_p < st->num_parts && !st->parts[skip_local_p].was_flushed
      && st->parts[skip_local_p].mem_slots != NULL)
    {
      best = skip_local_p;
    }
  if (best >= 0)
    {
      if (st->parts[best].mem_slot_cnt > 1)
	{
	  return hjoin_spill_store_flush_non_head_slots (thread_p, st, &st->parts[best]);
	}
      return hjoin_spill_store_flush_part (thread_p, st, best);
    }

  /* 3. Defensive fallback (tight M): flush the fullest partial slot of any partition. */
  best = -1;
  best_bytes = 0;
  for (int i = 0; i < st->num_parts; i++)
    {
      if (st->parts[i].mem_slots != NULL && st->parts[i].mem_bytes >= best_bytes)
	{
	  best = i;
	  best_bytes = st->parts[i].mem_bytes;
	}
    }
  if (best >= 0)
    {
      return hjoin_spill_store_flush_part (thread_p, st, best);
    }
  return NO_ERROR;
}

static inline bool
hjoin_slot_try_append (HJOIN_SLOT * slot, UINT32 h32, const char *tpl, UINT32 tpl_size, size_t rec_len, size_t payload)
{
  if ((size_t) slot->page_used[slot->cur_page] + rec_len > payload)
    {
      if ((int) slot->cur_page + 1 >= (int) slot->bps)
	{
	  return false;
	}
      slot->cur_page++;
    }
  char *dst = hjoin_slot_page_data (slot, (int) slot->cur_page) + slot->page_used[slot->cur_page];
  ((HJOIN_REC_HDR *) dst)->hash32 = h32;
  if (tpl_size > 0)
    {
      memcpy (dst + sizeof (HJOIN_REC_HDR), tpl, tpl_size);
    }
  slot->page_used[slot->cur_page] += (UINT32) rec_len;
  slot->page_tuples[slot->cur_page]++;
  return true;
}

static void
hjoin_spill_store_free_one (HJOIN_SPILL_STORE * st)
{
  HJOIN_SLOT *nxt = st->free_slots->next;
  hjoin_qctx_free (st->qctx, st->free_slots);
  st->free_slots = nxt;
  assert (st->alloc_slots > 0);
  st->alloc_slots--;
  hjoin_spill_store_report (st, -1);
}

static void
hjoin_spill_store_free_pool_unused (HJOIN_SPILL_STORE * st)
{
  while (st->free_slots != NULL)
    {
      hjoin_spill_store_free_one (st);
    }
}

/*
 * hjoin_spill_store_trim () - give back the unused buffers the join has no grant for, and all when none will be used: a
 *                             partition that was written once keeps to one buffer
 */
static void
hjoin_spill_store_trim (HJOIN_SPILL_STORE * st)
{
  if (st->free_slots == NULL)
    {
      return;
    }
  bool is_growing = false;
  for (int i = 0; i < st->num_parts && !is_growing; i++)
    {
      is_growing = !st->parts[i].was_flushed;
    }
  while (st->free_slots != NULL && (!is_growing || hjoin_spill_store_is_over_grant (st)))
    {
      hjoin_spill_store_free_one (st);
    }
}

static int
hjoin_spill_store_insert (THREAD_ENTRY * thread_p, HJOIN_SPILL_STORE * st, int local_p, UINT32 h32, const char *tpl,
			  UINT32 tpl_size)
{
  assert (local_p >= 0 && local_p < st->num_parts);
  HJOIN_PART *part = &st->parts[local_p];
  size_t payload = hjoin_spill_page_payload ();
  size_t rec_len = hjoin_rec_total_bytes (tpl_size);

  if (unlikely (rec_len > payload))
    {
      return hjoin_spill_store_write_overflow (thread_p, st, part, h32, tpl, tpl_size);
    }

  HJOIN_SLOT *head = part->mem_slots;
  if (head != NULL)
    {
      if (hjoin_slot_try_append (head, h32, tpl, tpl_size, rec_len, payload))
	{
	  part->mem_bytes += rec_len;
	  part->mem_tuples++;
	  return NO_ERROR;
	}
      /* Head slot is full: flush in place and reuse it for spilled or streaming-output stores. */
      if (part->was_flushed || st->stream_flush)
	{
	  int err = hjoin_spill_store_flush_slot (thread_p, st, part, head, false);
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	  hjoin_spill_store_trim (st);
	  bool ok = hjoin_slot_try_append (head, h32, tpl, tpl_size, rec_len, payload);
	  assert (ok);
	  (void) ok;
	  part->mem_bytes += rec_len;
	  part->mem_tuples++;
	  return NO_ERROR;
	}
    }

  if (st->free_slots == NULL && !hjoin_spill_store_may_grow (st))
    {
      size_t before;
      do			/* the grant may have fallen by more than one buffer */
	{
	  before = st->alloc_slots;
	  int err = hjoin_spill_store_evict_one (thread_p, st, local_p);
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	  hjoin_spill_store_trim (st);
	}
      while (hjoin_spill_store_is_over_grant (st) && st->alloc_slots < before
	     && st->alloc_slots > (size_t) st->num_parts);

      /* If eviction marked this partition flushed while leaving its full head slot in place, flush head in place. */
      if (part->was_flushed && part->mem_slots != NULL)
	{
	  HJOIN_SLOT *cur_head = part->mem_slots;
	  if (!hjoin_slot_try_append (cur_head, h32, tpl, tpl_size, rec_len, payload))
	    {
	      int err = hjoin_spill_store_flush_slot (thread_p, st, part, cur_head, false);
	      if (err != NO_ERROR)
		{
		  return err;
		}
	      bool ok = hjoin_slot_try_append (cur_head, h32, tpl, tpl_size, rec_len, payload);
	      assert (ok);
	      (void) ok;
	    }
	  part->mem_bytes += rec_len;
	  part->mem_tuples++;
	  return NO_ERROR;
	}
    }

  HJOIN_SLOT *slot = hjoin_spill_store_alloc_slot (st);
  if (slot == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  slot->next = part->mem_slots;
  part->mem_slots = slot;
  part->mem_slot_cnt++;

  bool ok = hjoin_slot_try_append (slot, h32, tpl, tpl_size, rec_len, payload);
  assert (ok);
  (void) ok;
  part->mem_bytes += rec_len;
  part->mem_tuples++;
  return NO_ERROR;
}

static int
hjoin_spill_store_flush_all (THREAD_ENTRY * thread_p, HJOIN_SPILL_STORE * st)
{
  int err = NO_ERROR;
  if (st->parts == NULL)
    {
      return NO_ERROR;
    }
  for (int i = 0; i < st->num_parts && err == NO_ERROR; i++)
    {
      if (st->parts[i].mem_slots != NULL)
	{
	  err = hjoin_spill_store_flush_part (thread_p, st, i);
	}
    }
  return err;
}

static void
hjoin_spill_store_destroy (THREAD_ENTRY * thread_p, HJOIN_SPILL_STORE * st)
{
  if (st == NULL)
    {
      return;
    }
  if (st->parts != NULL)
    {
      for (int i = 0; i < st->num_parts; i++)
	{
	  hjoin_free_slots (st->qctx, st->parts[i].mem_slots);
	  st->parts[i].mem_slots = NULL;
	}
      hjoin_qctx_free (st->qctx, st->parts);
      st->parts = NULL;
    }
  hjoin_free_slots (st->qctx, st->free_slots);
  st->free_slots = NULL;
  hjoin_spill_store_report (st, -(int64_t) st->alloc_slots);
  st->alloc_slots = 0;
  if (st->tfile != NULL)
    {
      (void) qmgr_free_list_temp_file (thread_p, st->query_id, st->tfile);
      st->tfile = NULL;
    }
  st->num_parts = 0;
}

static int
hjoin_part_data_add_part (hjoin_part_data * dst, QMGR_TEMP_FILE * tfile, const HJOIN_PART * part)
{
  if (part == NULL || part->disk_tuples == 0 || VPID_ISNULL (&part->first_vpid) || tfile == NULL)
    {
      return NO_ERROR;
    }
  HJOIN_PART_SEG seg;
  seg.tfile = tfile;
  seg.first_vpid = part->first_vpid;
  seg.pages = part->disk_pages;
  seg.bytes = part->disk_bytes;
  seg.tuples = part->disk_tuples;
/* *INDENT-OFF* */
  try
    {
      dst->segs.push_back (seg);
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_PART_SEG));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
/* *INDENT-ON* */
  dst->total_pages += seg.pages;
  dst->total_bytes += seg.bytes;
  dst->total_tuples += seg.tuples;
  return NO_ERROR;
}

/* Assemble an oversized record starting at overflow head page pg (already fixed read-only by caller). */
static int
hjoin_part_read_page_overflow (THREAD_ENTRY * thread_p, workmem_query_ctx_t * qctx, PAGE_PTR head_pg,
			       QMGR_TEMP_FILE * tfile, char **ovf_buf_p, size_t * ovf_cap_p, HJOIN_REC_HDR ** rec_out)
{
  const HJOIN_SPILL_PAGE_HDR *hdr = hjoin_spill_page_hdr (head_pg);
  size_t total_len = (size_t) hdr->total_rec_len;
  int err = hjoin_qctx_grow_scratch (qctx, ovf_buf_p, ovf_cap_p, total_len);
  if (err != NO_ERROR)
    {
      return err;
    }

  size_t copied = (size_t) hdr->used_bytes;
  if (copied > total_len)
    {
      copied = total_len;
    }
  memcpy (*ovf_buf_p, hjoin_spill_page_data (head_pg), copied);

  VPID cont = hdr->ovf_vpid;
  while (!VPID_ISNULL (&cont) && copied < total_len)
    {
      PAGE_PTR cpg = qmgr_get_old_page_read_only (thread_p, &cont, tfile);
      if (cpg == NULL)
	{
	  return ER_FAILED;
	}
      const HJOIN_SPILL_PAGE_HDR *chdr = hjoin_spill_page_hdr (cpg);
      size_t chunk = MIN ((size_t) chdr->used_bytes, total_len - copied);
      memcpy (*ovf_buf_p + copied, hjoin_spill_page_data (cpg), chunk);
      copied += chunk;
      cont = chdr->next_vpid;
      qmgr_free_old_page (thread_p, cpg, tfile);
    }

  *rec_out = (HJOIN_REC_HDR *) (*ovf_buf_p);
  return NO_ERROR;
}

static void
hjoin_part_scan_open (HJOIN_PART_SCANNER * sc, workmem_query_ctx_t * qctx, const hjoin_part_data * data)
{
  memset (sc, 0, sizeof (*sc));
  sc->qctx = qctx;
  sc->data = data;
  VPID_SET_NULL (&sc->next_vpid);
}

static void
hjoin_part_scan_close (THREAD_ENTRY * thread_p, HJOIN_PART_SCANNER * sc)
{
  if (sc->cur_pg != NULL)
    {
      qmgr_free_old_page (thread_p, sc->cur_pg, sc->cur_tfile);
      sc->cur_pg = NULL;
    }
  hjoin_qctx_free (sc->qctx, sc->ovf_buf);
  sc->ovf_buf = NULL;
  sc->ovf_cap = 0;
}

static SCAN_CODE
hjoin_part_scan_next (THREAD_ENTRY * thread_p, HJOIN_PART_SCANNER * sc, HJOIN_REC_HDR ** rec_out)
{
  for (;;)
    {
      if (sc->cur_pg != NULL && sc->cur_off < sc->cur_used)
	{
	  HJOIN_REC_HDR *rec = (HJOIN_REC_HDR *) (hjoin_spill_page_data (sc->cur_pg) + sc->cur_off);
	  UINT32 tsz = hjoin_rec_tuple_size (rec);
	  sc->cur_off += (UINT32) hjoin_rec_total_bytes (tsz);
	  *rec_out = rec;
	  return S_SUCCESS;
	}

      if (sc->cur_pg != NULL)
	{
	  qmgr_free_old_page (thread_p, sc->cur_pg, sc->cur_tfile);
	  sc->cur_pg = NULL;
	}

      while (VPID_ISNULL (&sc->next_vpid))
	{
	  if (sc->data == NULL || sc->seg_idx >= sc->data->segs.size ())
	    {
	      return S_END;
	    }
	  const HJOIN_PART_SEG & seg = sc->data->segs[sc->seg_idx++];
	  sc->cur_tfile = seg.tfile;
	  sc->next_vpid = seg.first_vpid;
	}

      VPID cur_vpid = sc->next_vpid;
      PAGE_PTR pg = qmgr_get_old_page_read_only (thread_p, &cur_vpid, sc->cur_tfile);
      if (pg == NULL)
	{
	  return S_ERROR;
	}
      const HJOIN_SPILL_PAGE_HDR *hdr = hjoin_spill_page_hdr (pg);
      sc->next_vpid = hdr->next_vpid;

      if (unlikely ((hdr->flags & HJOIN_SPAGE_OVERFLOW_HEAD) != 0))
	{
	  int err =
	    hjoin_part_read_page_overflow (thread_p, sc->qctx, pg, sc->cur_tfile, &sc->ovf_buf, &sc->ovf_cap, rec_out);
	  qmgr_free_old_page (thread_p, pg, sc->cur_tfile);
	  if (err != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	  return S_SUCCESS;
	}

      if (hdr->used_bytes == 0 || hdr->tuple_cnt == 0)
	{
	  qmgr_free_old_page (thread_p, pg, sc->cur_tfile);
	  continue;
	}

      sc->cur_pg = pg;
      sc->cur_off = 0;
      sc->cur_used = hdr->used_bytes;
    }
}

/*
 * ============================================================================
 * MinimalTuple Packing, Key Comparison & Payload Decode
 * ============================================================================
 */

static int
hjoin_pack_values_to_buf (workmem_query_ctx_t * qctx, QFILE_TUPLE_VALUE_TYPE_LIST * type_list, DB_VALUE ** vals, int n,
			  char **buf_p, size_t * cap_p, UINT32 * out_size)
{
  int lens_stack[HJOIN_STACK_COLS];
  int *lens = lens_stack;
  bool has_null = false;
  int size;
  int err = NO_ERROR;

  if (n > HJOIN_STACK_COLS)
    {
      lens = (int *) db_private_alloc (NULL, sizeof (int) * n);
      if (lens == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (int) * n);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  size = qfile_tuple_size_from_values (type_list, vals, lens, n, &has_null);
  if (size < 0)
    {
      err = ER_FAILED;
      goto done;
    }

  err = hjoin_qctx_grow_scratch (qctx, buf_p, cap_p, (size_t) size);
  if (err != NO_ERROR)
    {
      goto done;
    }

  err = qfile_tuple_fill_from_values (type_list, vals, lens, n, *buf_p, size, has_null);
  if (err == NO_ERROR)
    {
      *out_size = (UINT32) size;
    }

done:
  if (lens != lens_stack)
    {
      db_private_free (NULL, lens);
    }
  return err;
}

static inline void
hjoin_clear_val_fast (DB_VALUE * v)
{
  if (v->need_clear)
    {
      pr_clear_value (v);
      return;
    }
  DB_TYPE dt = DB_VALUE_DOMAIN_TYPE (v);
  if (dt == DB_TYPE_INTEGER || dt == DB_TYPE_BIGINT || dt == DB_TYPE_SMALLINT || dt == DB_TYPE_NUMERIC
      || dt == DB_TYPE_DATE || dt == DB_TYPE_DOUBLE || dt == DB_TYPE_FLOAT || dt == DB_TYPE_DATETIME
      || dt == DB_TYPE_TIMESTAMP || dt == DB_TYPE_TIME)
    {
      v->domain.general_info.is_null = 1;
      return;
    }
  pr_clear_value (v);
}

/* Build key i of a tuple, converted as its comparison takes it. Returns: 1 ok (*cmp_val points into raw_val or
 * tmp_build_key; the caller clears raw_val after comparing), 0 NULL, -1 error. */
static inline int
hjoin_read_build_key (const QFILE_TUPLE_VALUE_TYPE_LIST * build_type_list, QFILE_TUPLE_RECORD * rec, int i,
		      const HJOIN_KEY_DOMAIN * kd, DB_VALUE * raw_val, DB_VALUE * tmp_build_key,
		      const DB_VALUE ** cmp_val)
{
  bool is_null = false;
  bool need_copy = qfile_col_body_needs_copy (&build_type_list->column_layout_array[i], build_type_list->domp[i]);
  int rc;

  db_make_null (raw_val);
  rc = qfile_slot_read_column_value (rec, i, build_type_list->domp[i], raw_val, need_copy, &is_null);
  if (rc != NO_ERROR)
    {
      hjoin_clear_val_fast (raw_val);
      return -1;
    }
  if (is_null)
    {
      hjoin_clear_val_fast (raw_val);
      return 0;
    }

  int conv_rc = hjoin_convert_key_value (kd, false, raw_val, tmp_build_key, cmp_val);
  if (conv_rc <= 0)
    {
      hjoin_clear_val_fast (raw_val);
    }
  return conv_rc;
}

/* Returns: 1 match, 0 mismatch, -1 error. */
static int
hjoin_tuple_keys_equal (const QFILE_TUPLE_VALUE_TYPE_LIST * build_type_list, char *build_tpl,
			const HJOIN_KEY_DOMAIN * key_domains, int key_cnt, const DB_VALUE * probe_keys,
			DB_VALUE * tmp_build_keys)
{
  QFILE_TUPLE_RECORD rec = QFILE_TUPLE_RECORD_INITIALIZER;
  qfile_slot_set_tuple_ptr_and_layout (&rec, build_tpl, 0, build_type_list);

  for (int i = 0; i < key_cnt; i++)
    {
      DB_VALUE raw_val;
      const DB_VALUE *cmp_val = NULL;
      const HJOIN_KEY_DOMAIN *kd = &key_domains[i];
      int rc = hjoin_read_build_key (build_type_list, &rec, i, kd, &raw_val, &tmp_build_keys[i], &cmp_val);

      if (rc <= 0)
	{
	  return rc;
	}
      DB_VALUE_COMPARE_RESULT cmp = hjoin_compare_key (&kd->compare, &probe_keys[i], cmp_val);
      hjoin_clear_val_fast (&raw_val);
      if (cmp != DB_EQ)
	{
	  return (cmp == DB_UNK && er_errid () != NO_ERROR) ? -1 : 0;
	}
    }

  return 1;
}

/* hjoin_tuple_keys_equal () for the keys of another build tuple. The key's comparison is decided for a probe and a
 * build value, which a pair of one hash type keeps in their own domains (domain_decide_hash_join_key ()), so two
 * build values compare by their values. Returns: 1 match, 0 mismatch, -1 error. */
static int
hjoin_build_keys_equal (const QFILE_TUPLE_VALUE_TYPE_LIST * build_type_list, char *build_tpl,
			const HJOIN_KEY_DOMAIN * key_domains, int key_cnt, const DB_VALUE * build_keys,
			DB_VALUE * tmp_build_keys)
{
  QFILE_TUPLE_RECORD rec = QFILE_TUPLE_RECORD_INITIALIZER;
  qfile_slot_set_tuple_ptr_and_layout (&rec, build_tpl, 0, build_type_list);

  for (int i = 0; i < key_cnt; i++)
    {
      DB_VALUE raw_val;
      const DB_VALUE *cmp_val = NULL;
      int rc = hjoin_read_build_key (build_type_list, &rec, i, &key_domains[i], &raw_val, &tmp_build_keys[i],
				     &cmp_val);

      if (rc <= 0)
	{
	  return rc;
	}
      DB_VALUE_COMPARE_RESULT cmp = tp_value_compare_with_error (&build_keys[i], cmp_val, 1, 0, NULL);
      hjoin_clear_val_fast (&raw_val);
      if (cmp != DB_EQ)
	{
	  return (cmp == DB_UNK && er_errid () != NO_ERROR) ? -1 : 0;
	}
    }

  return 1;
}

static int
hjoin_decode_build_payload (const QFILE_TUPLE_VALUE_TYPE_LIST * build_type_list, char *build_tpl, VAL_LIST * val_list,
			    const int *build_val_pos, int build_val_cnt, bool force_copy)
{
  if (build_val_cnt <= 0 || val_list == NULL)
    {
      return NO_ERROR;
    }

  QFILE_TUPLE_RECORD rec = QFILE_TUPLE_RECORD_INITIALIZER;
  qfile_slot_set_tuple_ptr_and_layout (&rec, build_tpl, 0, build_type_list);

  QPROC_DB_VALUE_LIST vp = val_list->valp;
  for (int j = 0; j < build_val_cnt && vp != NULL; j++, vp = vp->next)
    {
      int col = build_val_pos[j];
      bool is_null = false;
      bool need_copy = force_copy
	|| qfile_col_body_needs_copy (&build_type_list->column_layout_array[col], build_type_list->domp[col]);

      hjoin_clear_val_fast (vp->val);
      int rc = qfile_slot_read_column_value (&rec, col, build_type_list->domp[col], vp->val, need_copy, &is_null);
      if (rc != NO_ERROR)
	{
	  return rc;
	}
      if (is_null)
	{
	  db_make_null (vp->val);
	}
    }

  return NO_ERROR;
}

static inline void
hjoin_null_pad_val_list (VAL_LIST * val_list)
{
  if (val_list == NULL)
    {
      return;
    }
  for (QPROC_DB_VALUE_LIST vp = val_list->valp; vp != NULL; vp = vp->next)
    {
      hjoin_clear_val_fast (vp->val);
      db_make_null (vp->val);
    }
}

/*
 * ============================================================================
 * Chain Checks & Empty-Build Short-Circuit
 * ============================================================================
 */

/*
 * hjoin_chain_defers_rows () - can a row of this scan that no row came back for still be joined later
 *   return: true when a hash probe stage after the scan has a spilled build: a row of a spilled partition is
 *	     written out and joined after the first scan ends
 *
 * Note: a scan that locks its rows for an update or a delete unlocks the rows that did not join. A row written
 *	 out has not failed the join yet, so its lock must stay.
 *	 shortcut: a row that did fail the join in memory keeps its lock too while a later build is spilled;
 *	 remember the rows written out if those extra locks matter.
 */
bool
hjoin_chain_defers_rows (const XASL_NODE * xasl)
{
  for (const XASL_NODE * x = xasl->scan_ptr; x != NULL; x = x->scan_ptr)
    {
      if (x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	{
	  const HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (x->spec_list).probe_state;

	  if (ps != NULL && ps->build_state != NULL && ps->build_state->spilled)
	    {
	      return true;
	    }
	}
    }
  return false;
}

/*
 * hjoin_build_stats_reset () - clear the trace counters of a hash build
 *   return: none
 *   stats(out): the counters to clear
 */
void
hjoin_build_stats_reset (HASHBUILD_STATS * stats)
{
  memset (stats, 0, sizeof (HASHBUILD_STATS));
  stats->rtf_keys = -1;
}

bool
hjoin_chain_has_hash_probe (const XASL_NODE * root_xasl)
{
  for (const XASL_NODE * x = root_xasl; x != NULL; x = x->scan_ptr)
    {
      if (x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	{
	  return true;
	}
    }
  return false;
}

static void
hjoin_build_update_est_fanout (HJOIN_BUILD_STATE * bs)
{
  bs->est_fanout = 1.0;
  if (bs->join_type == JOIN_SEMI || bs->join_type == JOIN_ANTI)
    {
      return;
    }
  const HJOIN_HT *ht = bs->ht0;
  if (ht == NULL || ht->n_entries < 2 || ht->n_buckets == 0 || ht->n_nonempty_buckets == 0)
    {
      return;
    }

  /* Linear Counting (Whang et al., ACM TODS 1990) estimates distinct hashed keys D = -B * ln(1 - U / B)
   * from bucket occupancy U / B, separating unique 1:1 keys (mult ~ 1.0) from 1:N / M:N join expansion. */
  double n = (double) ht->n_entries;
  double b = (double) ht->n_buckets;
  double u = (double) ht->n_nonempty_buckets;
  double est_distinct = (u < b) ? (-b * std::log (1.0 - (u / b))) : b;
  if (est_distinct < 1.0)
    {
      est_distinct = 1.0;
    }
  else if (est_distinct > n)
    {
      est_distinct = n;
    }

  double mult = n / est_distinct;
  if (mult < 1.5)
    {
      bs->est_fanout = 1.0;
    }
  else if (mult > 4096.0)
    {
      bs->est_fanout = 4096.0;
    }
  else
    {
      bs->est_fanout = mult;
    }
}

UINT64
hjoin_chain_effective_probe_pages (const XASL_NODE * root_xasl, UINT64 driving_pages)
{
  if (root_xasl == NULL || driving_pages == 0 || root_xasl->parallelism == 0 || root_xasl->parallelism == 1)
    {
      return driving_pages;
    }

  double fanout = 1.0;
  bool has_probe = false;
  for (const XASL_NODE * sx = root_xasl->scan_ptr; sx != NULL; sx = sx->scan_ptr)
    {
      if (sx->spec_list != NULL && sx->spec_list->type == TARGET_HASH_PROBE)
	{
	  if (ACCESS_SPEC_IS_FLAGED (sx->spec_list, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN))
	    {
	      return driving_pages;
	    }
	  has_probe = true;
	  const HASH_PROBE_SPEC_TYPE *hsp = &ACCESS_SPEC_HASH_PROBE_SPEC (sx->spec_list);
	  if (hsp->build_xasl != NULL && hsp->build_xasl->type == HASHBUILD_PROC
	      && hsp->build_xasl->proc.hashbuild.build_state != NULL)
	    {
	      double f = hsp->build_xasl->proc.hashbuild.build_state->est_fanout;
	      if (f > 1.0)
		{
		  fanout *= f;
		  if (fanout > 4096.0)
		    {
		      fanout = 4096.0;
		    }
		}
	    }
	}
    }

  if (!has_probe || fanout <= 1.0)
    {
      return driving_pages;
    }

  double scaled = (double) driving_pages * fanout;
  if (scaled > (double) (1ULL << 40))
    {
      scaled = (double) (1ULL << 40);
    }
  UINT64 eff = (UINT64) scaled;
  return (eff > driving_pages) ? eff : driving_pages;
}

static inline size_t
hjoin_rtf_bytes (const HJOIN_RUNTIME_FILTER * rtf)
{
  return (rtf != NULL) ? (size_t) (rtf->word_mask + 1) * sizeof (UINT64) : 0;
}

static HJOIN_RUNTIME_FILTER *
hjoin_rtf_alloc (workmem_query_ctx_t * qctx, workmem_area_t * wm_area, size_t num_words)
{
  size_t pw = hjoin_next_pow2 (MAX (num_words, (size_t) HJOIN_RTF_MIN_WORDS));
  /* the join goes on without a filter, but a statement that was refused memory must fail */
  cubmem::no_refusal scope (pw * sizeof (UINT64));
  HJOIN_RUNTIME_FILTER *rtf = (HJOIN_RUNTIME_FILTER *) hjoin_qctx_alloc_for (qctx, sizeof (HJOIN_RUNTIME_FILTER),
									     "runtime filter of a hash join");
  if (rtf == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_RUNTIME_FILTER));
      return NULL;
    }
  rtf->qctx = qctx;
  rtf->words = (UINT64 *) hjoin_qctx_calloc_for (qctx, pw, sizeof (UINT64), "words of a runtime filter of a hash join");
  if (rtf->words == NULL)
    {
      hjoin_qctx_free (qctx, rtf);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, pw * sizeof (UINT64));
      return NULL;
    }
  rtf->word_mask = (UINT64) (pw - 1);
  rtf->n_keys = 0;
  rtf->wm_area = wm_area;
  workmem_area_add_used_concurrent (wm_area, (int64_t) hjoin_rtf_bytes (rtf));
  return rtf;
}

static void
hjoin_rtf_destroy (HJOIN_RUNTIME_FILTER * rtf)
{
  if (rtf == NULL)
    {
      return;
    }
  workmem_query_ctx_t *qctx = rtf->qctx;
  workmem_area_add_used_concurrent (rtf->wm_area, -(int64_t) hjoin_rtf_bytes (rtf));
  hjoin_qctx_free (qctx, rtf->words);
  hjoin_qctx_free (qctx, rtf);
}

static size_t
hjoin_rtf_words_for_keys (UINT64 n_keys, size_t max_words)
{
  /* 16 bits/key -> ~1.4% FP with 2 bits per 64-bit word (1 cache-line load). */
  size_t need = (size_t) ((n_keys * 16ULL + 63ULL) / 64ULL);
  size_t pw = hjoin_next_pow2 (MAX (need, (size_t) HJOIN_RTF_MIN_WORDS));
  return MIN (pw, max_words);
}

static bool
hjoin_val_in_val_list (const VAL_LIST * val_list, const DB_VALUE * target)
{
  if (val_list == NULL || target == NULL)
    {
      return false;
    }
  for (QPROC_DB_VALUE_LIST vp = val_list->valp; vp != NULL; vp = vp->next)
    {
      if (vp->val == target)
	{
	  return true;
	}
    }
  return false;
}

static XASL_NODE *
hjoin_find_rtf_target_stage (XASL_NODE * root_xasl, XASL_NODE * probe_xasl, const HASH_PROBE_SPEC_TYPE * spec,
			     DB_VALUE ** out_key_vals, bool * out_key_is_outer)
{
  if (root_xasl == NULL || probe_xasl == NULL || root_xasl->spec_list == NULL || root_xasl->val_list == NULL)
    {
      return NULL;
    }
  /* Never push RTF onto a preserved side (LEFT / RIGHT / ANTI). */
  if (spec->join_type != JOIN_INNER && spec->join_type != JOIN_SEMI)
    {
      return NULL;
    }
  if (spec->key_cnt <= 0 || spec->key_cnt > HJOIN_RTF_MAX_KEYS || spec->key_domains == NULL)
    {
      return NULL;
    }

  XASL_NODE *target = root_xasl;
  int target_depth = 0;
  int key_depths[HJOIN_RTF_MAX_KEYS];
  REGU_VARIABLE_LIST pnode = spec->probe_key_list;
  for (int i = 0; i < spec->key_cnt; i++, pnode = pnode->next)
    {
      if (pnode == NULL || pnode->value.type != TYPE_CONSTANT || pnode->value.xasl != NULL
	  || pnode->value.conv != NULL || REGU_VARIABLE_IS_FLAGED (&pnode->value, REGU_VARIABLE_APPLY_COLLATION)
	  || pnode->value.value.dbvalptr == NULL)
	{
	  return NULL;
	}
      int found_depth = -1;
      XASL_NODE *found_stage = NULL;
      int depth = 0;
      for (XASL_NODE * s = root_xasl; s != NULL && s != probe_xasl; s = s->scan_ptr, depth++)
	{
	  if (hjoin_val_in_val_list (s->val_list, pnode->value.value.dbvalptr))
	    {
	      found_depth = depth;
	      found_stage = s;
	      break;
	    }
	}
      if (found_stage == NULL)
	{
	  return NULL;
	}
      key_depths[i] = found_depth;
      if (found_depth > target_depth)
	{
	  target_depth = found_depth;
	  target = found_stage;
	}
      if (out_key_vals != NULL)
	{
	  out_key_vals[i] = pnode->value.value.dbvalptr;
	}
    }

  bool has_outer_key = false;
  for (int i = 0; i < spec->key_cnt; i++)
    {
      bool is_outer = (key_depths[i] < target_depth);
      if (out_key_is_outer != NULL)
	{
	  out_key_is_outer[i] = is_outer;
	}
      if (is_outer)
	{
	  has_outer_key = true;
	}
    }

  /* For non-driving upstream stages (level >= 1), only push onto plain inner TARGET_CLASS scans with
   * no outer/semi/anti/fetch side effects. Never push an RTF referencing an outer-stage key onto a memoized
   * inner scan, because filtering before memoize_put would pollute cached rows for other outer key values.
   * Whether such an inner is memoized is decided once at plan generation (XASL_NO_MEMOIZE), which every copy
   * of the plan reads: the leader and each worker clone open the same scan with the same answer. */
  if (target != root_xasl)
    {
      if (target->spec_list == NULL || target->spec_list->type != TARGET_CLASS || target->spec_list->next != NULL
	  || target->spec_list->single_fetch != QPROC_NO_SINGLE_INNER || XASL_IS_NL_SEMI_OR_ANTI (target)
	  || target->dptr_list != NULL || target->bptr_list != NULL)
	{
	  return NULL;
	}
      if (has_outer_key)
	{
	  if (target->memoize_storage != NULL)
	    {
	      return NULL;
	    }
	  if (target->memoize_key != NULL && !XASL_IS_FLAGED (target, XASL_NO_MEMOIZE))
	    {
	      return NULL;
	    }
	}
    }

  /* Ensure no stage strictly between target and probe_xasl preserves unmatched rows from target.
   * JOIN_ANTI is a pure row filter (never NULL-pads target columns), so downstream INNER/SEMI RTFs remain exact. */
  for (XASL_NODE * s = target->scan_ptr; s != NULL && s != probe_xasl; s = s->scan_ptr)
    {
      if (s->spec_list == NULL)
	{
	  return NULL;
	}
      if (s->spec_list->type == TARGET_HASH_PROBE)
	{
	  const HASH_PROBE_SPEC_TYPE *mid = &ACCESS_SPEC_HASH_PROBE_SPEC (s->spec_list);
	  if (mid->join_type != JOIN_INNER && mid->join_type != JOIN_SEMI && mid->join_type != JOIN_ANTI)
	    {
	      return NULL;
	    }
	}
      else if (s->spec_list->single_fetch != QPROC_NO_SINGLE_INNER || XASL_IS_NL_SEMI_OR_ANTI (s))
	{
	  return NULL;
	}
    }

  return target;
}

void
hjoin_prepare_chain_before_aptrs (XASL_NODE * root_xasl)
{
  bool rtf_enabled = prm_get_bool_value (PRM_ID_HASH_JOIN_RUNTIME_FILTER);

  for (XASL_NODE * x = root_xasl ? root_xasl->scan_ptr : NULL; x != NULL; x = x->scan_ptr)
    {
      if (x->spec_list == NULL || x->spec_list->type != TARGET_HASH_PROBE)
	{
	  continue;
	}
      HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (x->spec_list);
      if (spec->build_xasl != NULL && spec->build_xasl->type == HASHBUILD_PROC)
	{
	  spec->build_xasl->proc.hashbuild.key_domains = spec->key_domains;
	  spec->build_xasl->proc.hashbuild.want_rtf =
	    rtf_enabled && (hjoin_find_rtf_target_stage (root_xasl, x, spec, NULL, NULL) != NULL);
	  hjoin_build_stats_reset (&spec->build_xasl->proc.hashbuild.stats);
	}
      memset (&spec->stats, 0, sizeof (HASHPROBE_STATS));
    }
}

int
hjoin_prepare_chain_after_aptrs (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, bool * empty_short_circuit)
{
  if (empty_short_circuit != NULL)
    {
      *empty_short_circuit = false;
    }
  for (XASL_NODE * s = root_xasl; s != NULL; s = s->scan_ptr)
    {
      hjoin_rtf_free_list (thread_p, s);
    }

  for (XASL_NODE * x = root_xasl->scan_ptr; x != NULL; x = x->scan_ptr)
    {
      if (x->spec_list == NULL || x->spec_list->type != TARGET_HASH_PROBE)
	{
	  continue;
	}
      HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (x->spec_list);
      XASL_NODE *bx = spec->build_xasl;
      if (bx == NULL || bx->type != HASHBUILD_PROC)
	{
	  continue;
	}
      HJOIN_BUILD_STATE *bs = bx->proc.hashbuild.build_state;
      bool build_empty = (bs == NULL || bs->total_rows == 0);
      if (build_empty && (spec->join_type == JOIN_INNER || spec->join_type == JOIN_SEMI))
	{
	  if (empty_short_circuit != NULL)
	    {
	      *empty_short_circuit = true;
	    }
	  return NO_ERROR;
	}

      if (bs != NULL && bs->rtf != NULL && bx->proc.hashbuild.want_rtf)
	{
	  DB_VALUE *key_vals[HJOIN_RTF_MAX_KEYS];
	  bool key_is_outer[HJOIN_RTF_MAX_KEYS] = { false };
	  XASL_NODE *target = hjoin_find_rtf_target_stage (root_xasl, x, spec, key_vals, key_is_outer);
	  if (target != NULL)
	    {
	      if (target->rtf_list == NULL)
		{
		  target->rtf_list =
		    (HJOIN_RTF_LIST *) hjoin_qctx_calloc_for (bs->qctx, 1, sizeof (HJOIN_RTF_LIST),
							      "list of the runtime filters of a scan");
		  if (target->rtf_list == NULL)
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_RTF_LIST));
		      return ER_OUT_OF_VIRTUAL_MEMORY;
		    }
		  target->rtf_list->qctx = bs->qctx;
		  workmem_qctx_attach (bs->qctx);
		}
	      if (target->rtf_list->count < HJOIN_RTF_MAX_PER_SCAN)
		{
		  HJOIN_RTF_ENTRY *e = &target->rtf_list->entries[target->rtf_list->count++];
		  memset (e, 0, sizeof (*e));
		  e->rtf = bs->rtf;
		  e->build_xasl = bx;
		  e->key_cnt = spec->key_cnt;
		  for (int k = 0; k < spec->key_cnt; k++)
		    {
		      e->key_vals[k] = key_vals[k];
		      e->key_is_outer[k] = key_is_outer[k];
		    }
		  e->key_domains = spec->key_domains;
		  e->active = true;
		}
	    }
	}
    }

  return NO_ERROR;
}

void
hjoin_chain_release_rtfs (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl)
{
  for (XASL_NODE * s = root_xasl; s != NULL; s = s->scan_ptr)
    {
      if (s->rtf_list == NULL)
	{
	  continue;
	}
      for (int i = 0; i < s->rtf_list->count; i++)
	{
	  HJOIN_RTF_ENTRY *e = &s->rtf_list->entries[i];
	  if (e->build_xasl != NULL && e->build_xasl->type == HASHBUILD_PROC)
	    {
	      HASHBUILD_STATS *st = &e->build_xasl->proc.hashbuild.stats;
	      st->rtf_rows = e->rows;
	      st->rtf_dropped = e->dropped;
	      st->rtf_off = e->off_at;
	      st->rtf_applied = e->applied;
	    }
	}
      hjoin_rtf_free_list (thread_p, s);
    }
}

bool
hjoin_rtf_entry_sample (HJOIN_RTF_ENTRY * entry)
{
  if (entry != NULL && entry->active && entry->dropped * 8 < entry->rows)
    {
      entry->active = false;
      entry->off_at = entry->rows;
      return true;
    }
  return false;
}

void
hjoin_rtf_list_mark_applied (XASL_NODE * xasl)
{
  if (xasl == NULL || xasl->rtf_list == NULL)
    {
      return;
    }
  for (int i = 0; i < xasl->rtf_list->count; i++)
    {
      if (xasl->rtf_list->entries[i].rtf != NULL)
	{
	  xasl->rtf_list->entries[i].applied = true;
	}
    }
}

unsigned int
hjoin_rtf_list_account_batch (XASL_NODE * xasl, const INT64 * rows, const INT64 * dropped)
{
  unsigned int disabled_mask = 0;

  if (xasl == NULL || xasl->rtf_list == NULL || rows == NULL || dropped == NULL)
    {
      return 0;
    }

  HJOIN_RTF_LIST *list = xasl->rtf_list;
  for (int i = 0; i < list->count; i++)
    {
      HJOIN_RTF_ENTRY *e = &list->entries[i];
      if (!e->in_batch || !e->active || rows[i] == 0)
	{
	  continue;
	}
      INT64 prev = e->rows;
      e->applied = true;
      e->rows += rows[i];
      e->dropped += dropped[i];
      if (prev < HJOIN_RTF_PROBE_SAMPLE && e->rows >= HJOIN_RTF_PROBE_SAMPLE && hjoin_rtf_entry_sample (e))
	{
	  disabled_mask |= (1u << i);
	}
    }
  return disabled_mask;
}

/* The hash of one probe key of a runtime filter, in the domain the build side hashes it (mht_valhash64 ()).
 * Returns: 1 with *out_hash64 set, 0 NULL, -1 a key that fails to convert (its error cleared). */
int
hjoin_rtf_hash_probe_key (const HJOIN_KEY_DOMAIN * kd, const DB_VALUE * val, UINT64 * out_hash64)
{
  if (kd == NULL || val == NULL)
    {
      return -1;
    }
  if (kd->probe_conv_kind == DOMAIN_HASH_KEY_AS_IS)
    {
      if (DB_IS_NULL (val))
	{
	  return 0;
	}
      *out_hash64 = mht_valhash64 (val);
      return 1;
    }

  /* the row passes when its key finds no memory, but a statement that was refused memory must fail; a number or a date
   * takes no large block */
  const DB_TYPE type = DB_VALUE_DOMAIN_TYPE (val);
  cubmem::no_refusal scope ((TP_IS_NUMERIC_TYPE (type) || TP_IS_DATE_OR_TIME_TYPE (type)) ? 0 : SIZE_MAX);
  DB_VALUE conv;
  const DB_VALUE *ptr = NULL;
  db_make_null (&conv);
  int rc = hjoin_convert_key_value (kd, true, val, &conv, &ptr);
  if (rc == 1)
    {
      *out_hash64 = mht_valhash64 (ptr);
    }
  else if (rc < 0)
    {
      er_clear ();
    }
  /* a collection value is freed whatever its need_clear says: clear by type */
  hjoin_clear_val_fast (&conv);
  return rc;
}

bool
hjoin_rtf_list_pass_row (XASL_NODE * xasl, bool skip_batch_entries, unsigned int *disabled_mask_out)
{
  if (disabled_mask_out != NULL)
    {
      *disabled_mask_out = 0;
    }
  if (xasl == NULL || xasl->rtf_list == NULL)
    {
      return true;
    }

  HJOIN_RTF_LIST *list = xasl->rtf_list;
  for (int i = 0; i < list->count; i++)
    {
      HJOIN_RTF_ENTRY *e = &list->entries[i];
      if (!e->active || e->rtf == NULL)
	{
	  continue;
	}
      if (skip_batch_entries && e->in_batch)
	{
	  continue;
	}

      UINT64 h64 = 0;
      int rc = 1;

      e->applied = true;
      for (int k = 0; k < e->key_cnt; k++)
	{
	  UINT64 key_h64 = 0;

	  rc = hjoin_rtf_hash_probe_key (&e->key_domains[k], e->key_vals[k], &key_h64);
	  if (rc <= 0)
	    {
	      break;
	    }
	  h64 = mht_combinehash64 (h64, key_h64);
	}

      /* a NULL key never matches an INNER/SEMI join: the row drops. A key that fails to convert passes the row, so that
       * the probe raises the error. Otherwise the keys' hash as hjoin_hash_key_values () gives it. */
      bool pass = (rc > 0) ? hjoin_rtf_test_hash64 (e->rtf, hjoin_mix64 (mht_foldhash64_to_32 (h64))) : (rc < 0);

      e->rows++;
      if (!pass)
	{
	  e->dropped++;
	}
      if (e->rows == HJOIN_RTF_PROBE_SAMPLE && hjoin_rtf_entry_sample (e))
	{
	  if (disabled_mask_out != NULL)
	    {
	      *disabled_mask_out |= (1u << i);
	    }
	}
      if (!pass)
	{
	  return false;
	}
    }

  return true;
}

/* *INDENT-OFF* */
static std::mutex hjoin_rtf_merge_mutex;
/* *INDENT-ON* */

static DB_VALUE *
hjoin_map_val_across_chain (const XASL_NODE * orig_root, const XASL_NODE * orig_stop, XASL_NODE * clone_root,
			    const DB_VALUE * target)
{
  const XASL_NODE *os = orig_root;
  XASL_NODE *cs = clone_root;
  while (os != NULL && cs != NULL)
    {
      if (os->val_list != NULL && cs->val_list != NULL)
	{
	  QPROC_DB_VALUE_LIST ovp = os->val_list->valp;
	  QPROC_DB_VALUE_LIST cvp = cs->val_list->valp;
	  while (ovp != NULL && cvp != NULL)
	    {
	      if (ovp->val == target)
		{
		  return cvp->val;
		}
	      ovp = ovp->next;
	      cvp = cvp->next;
	    }
	}
      if (os == orig_stop)
	{
	  break;
	}
      os = os->scan_ptr;
      cs = cs->scan_ptr;
    }
  return NULL;
}

int
hjoin_rtf_bind_clone (THREAD_ENTRY * thread_p, XASL_NODE * clone, const XASL_NODE * orig)
{
  for (XASL_NODE * cs = clone; cs != NULL; cs = cs->scan_ptr)
    {
      hjoin_rtf_free_list (thread_p, cs);
    }

  if (clone == NULL || orig == NULL)
    {
      return NO_ERROR;
    }

  const XASL_NODE *os = orig;
  XASL_NODE *cs = clone;
  for (; os != NULL && cs != NULL; os = os->scan_ptr, cs = cs->scan_ptr)
    {
      if (os->rtf_list == NULL || os->rtf_list->count <= 0)
	{
	  continue;
	}
      workmem_query_ctx_t *rtf_qctx = os->rtf_list->qctx;
      HJOIN_RTF_LIST *dst = (HJOIN_RTF_LIST *) hjoin_qctx_calloc_for (rtf_qctx, 1, sizeof (HJOIN_RTF_LIST),
								      "copy of the list of runtime filters for a worker");
      if (dst == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_RTF_LIST));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      dst->qctx = rtf_qctx;
      workmem_qctx_attach (rtf_qctx);

      for (int i = 0; i < os->rtf_list->count; i++)
	{
	  const HJOIN_RTF_ENTRY *src = &os->rtf_list->entries[i];
	  if (!src->active || src->rtf == NULL || src->key_cnt <= 0 || src->key_cnt > HJOIN_RTF_MAX_KEYS)
	    {
	      continue;
	    }

	  HJOIN_RTF_ENTRY e;
	  memset (&e, 0, sizeof (e));
	  e.rtf = src->rtf;
	  e.build_xasl = src->build_xasl;
	  e.key_cnt = src->key_cnt;
	  e.key_domains = src->key_domains;
	  e.active = true;
	  e.in_batch = false;

	  bool ok = true;
	  for (int k = 0; k < src->key_cnt; k++)
	    {
	      DB_VALUE *mapped = hjoin_map_val_across_chain (orig, os, clone, src->key_vals[k]);
	      if (mapped == NULL)
		{
		  ok = false;
		  break;
		}
	      e.key_vals[k] = mapped;
	    }
	  if (ok && dst->count < HJOIN_RTF_MAX_PER_SCAN)
	    {
	      dst->entries[dst->count++] = e;
	    }
	}

      if (dst->count == 0)
	{
	  hjoin_qctx_free (rtf_qctx, dst);
	  workmem_qctx_detach (rtf_qctx);
	}
      else
	{
	  cs->rtf_list = dst;
	}
    }

  return NO_ERROR;
}

void
hjoin_rtf_unbind_clone (THREAD_ENTRY * thread_p, XASL_NODE * clone, XASL_NODE * orig)
{
  XASL_NODE *cs = clone;
  XASL_NODE *os = orig;
  while (cs != NULL)
    {
      if (cs->rtf_list != NULL)
	{
	  if (os != NULL && os->rtf_list != NULL)
	    {
/* *INDENT-OFF* */
	      std::lock_guard<std::mutex> lk (hjoin_rtf_merge_mutex);
/* *INDENT-ON* */
	      for (int i = 0; i < cs->rtf_list->count; i++)
		{
		  const HJOIN_RTF_ENTRY *ce = &cs->rtf_list->entries[i];
		  for (int j = 0; j < os->rtf_list->count; j++)
		    {
		      HJOIN_RTF_ENTRY *oe = &os->rtf_list->entries[j];
		      if (oe->rtf == ce->rtf && oe->build_xasl == ce->build_xasl)
			{
			  oe->rows += ce->rows;
			  oe->dropped += ce->dropped;
			  oe->applied |= ce->applied;
			  if (!ce->active && oe->off_at == 0)
			    {
			      oe->off_at = ce->off_at;
			    }
			  break;
			}
		    }
		}
	    }
	  hjoin_rtf_free_list (thread_p, cs);
	}
      cs = cs->scan_ptr;
      if (os != NULL)
	{
	  os = os->scan_ptr;
	}
    }
}

void
hjoin_rtf_free_list (THREAD_ENTRY * thread_p, XASL_NODE * xasl)
{
  (void) thread_p;
  if (xasl != NULL && xasl->rtf_list != NULL)
    {
      workmem_query_ctx_t *qctx = xasl->rtf_list->qctx;
      hjoin_qctx_free (qctx, xasl->rtf_list);
      xasl->rtf_list = NULL;
      workmem_qctx_detach (qctx);
    }
}

/*
 * ============================================================================
 * HASHBUILD_PROC Lifecycle (Retain Fast-Path, Slot Spill & Co-operative Exchange)
 * ============================================================================
 */

static void
hjoin_build_lane_clear (THREAD_ENTRY * thread_p, workmem_query_ctx_t * qctx, hjoin_build_lane * lane, int key_cnt)
{
  if (lane == NULL)
    {
      return;
    }
  hjoin_ht_destroy (lane->dedup_ht);
  lane->dedup_ht = NULL;
  hjoin_free_chunks (qctx, lane->retain_chunks);
  lane->retain_chunks = NULL;
  lane->retain_bytes = 0;
  lane->retain_rows = 0;
  (void) key_cnt;
  if (lane->store_inited)
    {
      hjoin_spill_store_destroy (thread_p, &lane->store);
      lane->store_inited = false;
    }
  hjoin_free_batches (lane->inbox_head);
  lane->inbox_head = NULL;
  lane->inbox_tail = NULL;
}

static void
hjoin_ensure_leader_err (int err)
{
  if (err == NO_ERROR || er_errid () != NO_ERROR)
    {
      return;
    }
  if (err == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (void *));
    }
  else if (err == ER_INTERRUPTED)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
    }
}

static UINT64 hjoin_cur_limit (HJOIN_BUILD_STATE * bs, UINT64 want_bytes);

static void
hjoin_build_ensure_s2_bloom (HJOIN_BUILD_STATE * bs, bool force_no_rtf)
{
/* *INDENT-OFF* */
  std::lock_guard<std::mutex> lk (bs->s2_init_mu);
/* *INDENT-ON* */
  if (bs->s2_tried)
    {
      return;
    }
  bs->s2_tried = true;

  /* Allocate Stage 2 per-partition Blocked Bloom only when spilling and Stage 1 does not already filter this join. */
  bool want_s2 = (force_no_rtf || !bs->want_rtf || bs->join_type == JOIN_LEFT || bs->join_type == JOIN_ANTI
		  || bs->est_build_keys > HJOIN_RTF_MAX_BUILD_KEYS);
  if (!want_s2 || bs->mem_limit == 0)
    {
      return;
    }
  bs->s2_bloom = hjoin_s2_bloom_create (bs->qctx, &bs->wm_area, bs->num_parts, hjoin_cur_limit (bs, 0));
}

static int
hjoin_build_lane_dedup_check (HJOIN_BUILD_STATE * bs, hjoin_build_lane * lane, UINT32 h32, UINT64 h64, const char *tpl)
{
  if (lane->dedup_ht == NULL)
    {
      lane->dedup_ht = hjoin_ht_create (bs->qctx, HJOIN_MIN_BUCKETS);
      if (lane->dedup_ht == NULL)
	{
	  return -1;
	}
      lane->dedup_ht->max_buckets = hjoin_max_buckets_for_limit (lane->lane_mem_limit);
      return 0;
    }

  if (lane->dedup_ht->n_entries == 0)
    {
      return 0;
    }

  HJOIN_HT_ITER it = hjoin_ht_bucket_iter (lane->dedup_ht, h64);
  HJOIN_REC_HDR *e;
  bool in_keys_decoded = false;
  int ret = 0;

  /* Thread-local scratch DB_VALUE buffers so values allocated on a worker's private heap are cleared on the same thread. */
  DB_VALUE cmp_stack[8];
  DB_VALUE raw_stack[8];
  DB_VALUE conv_stack[8];
  DB_VALUE *cmp_buf = cmp_stack;
  DB_VALUE *raw_buf = raw_stack;
  DB_VALUE *conv_buf = conv_stack;
  int key_cnt = bs->key_cnt;
  if (key_cnt > 8)
    {
      cmp_buf = (DB_VALUE *) db_private_alloc (NULL, (size_t) key_cnt * sizeof (DB_VALUE));
      raw_buf = (DB_VALUE *) db_private_alloc (NULL, (size_t) key_cnt * sizeof (DB_VALUE));
      conv_buf = (DB_VALUE *) db_private_alloc (NULL, (size_t) key_cnt * sizeof (DB_VALUE));
      if (cmp_buf == NULL || raw_buf == NULL || conv_buf == NULL)
	{
	  db_private_free (NULL, cmp_buf);
	  db_private_free (NULL, raw_buf);
	  db_private_free (NULL, conv_buf);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) key_cnt * sizeof (DB_VALUE));
	  return -1;
	}
    }
  for (int i = 0; i < key_cnt; i++)
    {
      db_make_null (&cmp_buf[i]);
      db_make_null (&raw_buf[i]);
      db_make_null (&conv_buf[i]);
    }

  while ((e = hjoin_ht_iter_next (&it)) != NULL)
    {
      if (e->hash32 != h32)
	{
	  continue;
	}
      if (!in_keys_decoded)
	{
	  QFILE_TUPLE_RECORD rec = QFILE_TUPLE_RECORD_INITIALIZER;
	  qfile_slot_set_tuple_ptr_and_layout (&rec, CONST_CAST (char *, tpl), 0, &bs->type_list);
	  for (int i = 0; i < key_cnt; i++)
	    {
	      bool is_null = false;
	      const DB_VALUE *cmp_val = NULL;
	      bool nc = qfile_col_body_needs_copy (&bs->type_list.column_layout_array[i], bs->type_list.domp[i]);
	      hjoin_clear_val_fast (&raw_buf[i]);
	      if (qfile_slot_read_column_value (&rec, i, bs->type_list.domp[i], &raw_buf[i], nc, &is_null) != NO_ERROR)
		{
		  ret = -1;
		  goto done;
		}
	      if (is_null)
		{
		  ret = 0;
		  goto done;
		}
	      int crc = hjoin_convert_key_value (&bs->key_domains[i], false, &raw_buf[i], &conv_buf[i], &cmp_val);
	      if (crc < 0)
		{
		  ret = -1;
		  goto done;
		}
	      if (crc == 0)
		{
		  ret = 0;
		  goto done;
		}
	      if (cmp_val != &conv_buf[i])
		{
		  hjoin_clear_val_fast (&conv_buf[i]);
		  pr_share_value (CONST_CAST (DB_VALUE *, cmp_val), &conv_buf[i]);
		}
	    }
	  in_keys_decoded = true;
	}

      int eq = hjoin_build_keys_equal (&bs->type_list, hjoin_rec_tuple (e), bs->key_domains, key_cnt, conv_buf,
				       cmp_buf);
      if (eq < 0)
	{
	  ret = -1;
	  goto done;
	}
      if (eq > 0)
	{
	  ret = 1;
	  goto done;
	}
    }

done:
  for (int i = 0; i < key_cnt; i++)
    {
      hjoin_clear_val_fast (&cmp_buf[i]);
      hjoin_clear_val_fast (&raw_buf[i]);
      hjoin_clear_val_fast (&conv_buf[i]);
    }
  if (cmp_buf != cmp_stack)
    {
      db_private_free (NULL, cmp_buf);
      db_private_free (NULL, raw_buf);
      db_private_free (NULL, conv_buf);
    }
  return ret;
}

/* One-time migration of a lane's retain chunks into partition slots using stored hash32 (zero re-hashing). */
static int
hjoin_build_lane_migrate_to_spill (THREAD_ENTRY * thread_p, HJOIN_BUILD_STATE * bs, hjoin_build_lane * lane,
				   bool is_serial)
{
  if (!lane->in_retain)
    {
      return NO_ERROR;
    }

  bs->any_spilled.store (true, std::memory_order_release);

  bool force_no_rtf = (is_serial && bs->want_rtf && bs->rtf == NULL && lane->total_rows > HJOIN_RTF_MAX_BUILD_KEYS);
  hjoin_build_ensure_s2_bloom (bs, force_no_rtf);

  bool newly_alloc_rtf = false;
  if (is_serial && !bs->px_rtf_aborted && bs->want_rtf && bs->rtf == NULL
      && lane->total_rows <= HJOIN_RTF_MAX_BUILD_KEYS)
    {
      UINT64 est_k = MAX (lane->retain_rows * 4ULL, MAX (bs->est_build_keys, 4096ULL));
      UINT64 cur_limit = hjoin_cur_limit (bs, 0);
      size_t max_words = HJOIN_RTF_MAX_WORDS;
      if (cur_limit < bs->mem_limit)
	{
	  /* the grant fell: the filter takes an eighth of it at most */
	  max_words = MIN (max_words, hjoin_prev_pow2 ((size_t) (cur_limit / 8ULL / sizeof (UINT64))));
	}
      size_t rtf_words = hjoin_rtf_words_for_keys (est_k, max_words);
      bs->rtf = hjoin_rtf_alloc (bs->qctx, &bs->wm_area, rtf_words);
      if (bs->rtf != NULL)
	{
	  bs->rtf_live_during_spill = true;
	  newly_alloc_rtf = true;
	}
      else
	{
	  er_clear ();
	}
    }

  hjoin_ht_destroy (lane->dedup_ht);
  lane->dedup_ht = NULL;

  int local_parts = bs->num_parts >> bs->lane_bits;
  size_t lane_max_slots = (bs->max_slots > 0) ? MAX ((size_t) local_parts, bs->max_slots >> bs->lane_bits) : 0;
  int err =
    hjoin_spill_store_init (&lane->store, bs->qctx, &bs->wm_area, bs->query_id, local_parts, bs->bps, lane_max_slots);
  if (err != NO_ERROR)
    {
      return err;
    }
  lane->store_inited = true;

  /* A chunk is freed as soon as its rows are in the slots, and leaves what the join uses after they entered it: the chunks and
   * the slots may each take the whole grant. */
  while (lane->retain_chunks != NULL && err == NO_ERROR)
    {
      HJOIN_ARENA_CHUNK *c = lane->retain_chunks;
      size_t off = 0;
      char *base = hjoin_chunk_data (c);
      while (off < c->used)
	{
	  HJOIN_REC_HDR *rec = (HJOIN_REC_HDR *) (base + off);
	  UINT32 tsz = hjoin_rec_tuple_size (rec);
	  off += hjoin_rec_total_bytes (tsz);

	  UINT64 mh64 = hjoin_mix64 (rec->hash32);
	  int mp = hjoin_part_of_hash (mh64, bs->num_parts);
	  assert ((mp & ((1 << bs->lane_bits) - 1)) == lane->lane_id);
	  int local_p = mp >> bs->lane_bits;

	  if (newly_alloc_rtf && bs->rtf != NULL)
	    {
	      hjoin_rtf_insert_hash64 (bs->rtf, mh64);
	      bs->rtf->n_keys++;
	    }
	  if (bs->s2_bloom != NULL)
	    {
	      hjoin_s2_bloom_insert (bs->s2_bloom, mp, rec->hash32);
	    }
	  err = hjoin_spill_store_insert (thread_p, &lane->store, local_p, rec->hash32, hjoin_rec_tuple (rec), tsz);
	  if (err != NO_ERROR)
	    {
	      break;
	    }
	}
      lane->retain_chunks = c->next;
      c->next = NULL;
      size_t gone = MIN (lane->wm_reported_bytes, sizeof (HJOIN_ARENA_CHUNK) + c->used);
      hjoin_free_chunks (bs->qctx, c);
      if (bs->wm_area.registered)
	{
	  workmem_area_add_used_concurrent (&bs->wm_area, -((int64_t) gone));
	  lane->wm_reported_bytes -= gone;
	}
    }

  hjoin_free_chunks (bs->qctx, lane->retain_chunks);
  if (lane->wm_reported_bytes > 0 && bs->wm_area.registered)
    {
      workmem_area_add_used_concurrent (&bs->wm_area, -((int64_t) lane->wm_reported_bytes));
      lane->wm_reported_bytes = 0;
    }
  lane->retain_chunks = NULL;
  lane->retain_bytes = 0;
  lane->retain_rows = 0;
  lane->in_retain = false;
  return err;
}

/* Current workarea grant for a join about to hold want_bytes: global_bound may have dropped since hjoin_build_start(). */
static UINT64
hjoin_cur_limit (HJOIN_BUILD_STATE * bs, UINT64 want_bytes)
{
  if (bs->mem_limit == 0 || !bs->wm_area.registered)
    {
      return bs->mem_limit;
    }
  size_t g = workmem_area_check_grant (&bs->wm_area, (size_t) want_bytes);
  return (g > 0 && (UINT64) g < bs->mem_limit) ? (UINT64) g : bs->mem_limit;
}

/* a build lane tells the work area what it holds each time it grew by this much */
#define HJOIN_WM_REPORT_BYTES (64ULL * 1024ULL)

static inline void
hjoin_lane_check_wm_grant (HJOIN_BUILD_STATE * bs, hjoin_build_lane * lane)
{
  if (lane->retain_bytes - lane->wm_reported_bytes >= HJOIN_WM_REPORT_BYTES && bs->wm_area.registered)
    {
      int64_t delta = (int64_t) lane->retain_bytes - (int64_t) lane->wm_reported_bytes;
      lane->wm_reported_bytes = lane->retain_bytes;
      workmem_area_add_used_concurrent (&bs->wm_area, delta);

      /* with the hash table, which is made at the end: a slot and a collision node for each row at most */
      size_t used = __atomic_load_n (&bs->wm_area.reported_used_bytes, __ATOMIC_RELAXED);
      size_t cur_grant =
	workmem_area_check_grant (&bs->wm_area, used + lane->retain_rows * 16ULL * (size_t) MAX (bs->num_lanes, 1));
      if (cur_grant > 0 && (UINT64) cur_grant < bs->mem_limit)
	{
	  UINT64 lane_lim = (UINT64) cur_grant / (UINT64) MAX (bs->num_lanes, 1);
	  if (lane_lim < lane->lane_mem_limit)
	    {
	      lane->lane_mem_limit = lane_lim;
	    }
	}
    }
}

static int
hjoin_build_lane_ingest_rec (THREAD_ENTRY * thread_p, HJOIN_BUILD_STATE * bs, hjoin_build_lane * lane, UINT32 h32,
			     UINT64 h64, const char *tpl, UINT32 tpl_size, bool is_serial, bool in_filter)
{
  if (bs->dedup_keys && lane->in_retain)
    {
      int drc = hjoin_build_lane_dedup_check (bs, lane, h32, h64, tpl);
      if (drc < 0)
	{
	  return ER_FAILED;
	}
      if (drc > 0)
	{
	  return NO_ERROR;
	}
    }

  size_t rec_len = hjoin_rec_total_bytes (tpl_size);
  if (lane->in_retain && lane->lane_mem_limit > 0)
    {
      hjoin_lane_check_wm_grant (bs, lane);
      size_t ht_est = (lane->dedup_ht != NULL) ? lane->dedup_ht->resident_bytes : ((lane->retain_rows + 1ULL) * 16ULL);
      if ((UINT64) lane->retain_bytes + (UINT64) rec_len + (UINT64) ht_est > lane->lane_mem_limit)
	{
	  int merr = hjoin_build_lane_migrate_to_spill (thread_p, bs, lane, is_serial);
	  if (merr != NO_ERROR)
	    {
	      return merr;
	    }
	}
    }

  if (lane->in_retain)
    {
      HJOIN_REC_HDR *rec =
	(HJOIN_REC_HDR *) hjoin_arena_alloc_rec (bs->qctx, &lane->retain_chunks, &lane->next_retain_cap,
						 &lane->retain_bytes, rec_len);
      if (rec == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      rec->hash32 = h32;
      if (tpl_size > 0)
	{
	  memcpy (hjoin_rec_tuple (rec), tpl, tpl_size);
	}
      lane->retain_rows++;
      lane->total_rows++;

      if (bs->dedup_keys && lane->dedup_ht != NULL)
	{
	  int herr = hjoin_ht_insert_rec (lane->dedup_ht, rec, h64, true);
	  if (herr != NO_ERROR)
	    {
	      return herr;
	    }
	}
      /* Keep live Stage 1 RTF updated if a nested Phase 2 appends serially into a single-lane retain build. */
      if (is_serial && bs->rtf_live_during_spill && bs->rtf != NULL)
	{
	  if (lane->total_rows > HJOIN_RTF_MAX_BUILD_KEYS)
	    {
	      hjoin_rtf_destroy (bs->rtf);
	      bs->rtf = NULL;
	      bs->rtf_live_during_spill = false;
	      bs->px_rtf_aborted = true;
	    }
	  else if (!in_filter)
	    {
	      hjoin_rtf_insert_hash64 (bs->rtf, h64);
	      bs->rtf->n_keys++;
	    }
	}
      return NO_ERROR;
    }

  lane->total_rows++;
  if (is_serial && bs->rtf_live_during_spill && bs->rtf != NULL)
    {
      if (lane->total_rows > HJOIN_RTF_MAX_BUILD_KEYS)
	{
	  hjoin_rtf_destroy (bs->rtf);
	  bs->rtf = NULL;
	  bs->rtf_live_during_spill = false;
	  bs->px_rtf_aborted = true;
	}
      else if (!in_filter)
	{
	  hjoin_rtf_insert_hash64 (bs->rtf, h64);
	  bs->rtf->n_keys++;
	}
    }

  int p = hjoin_part_of_hash (h64, bs->num_parts);
  assert ((p & ((1 << bs->lane_bits) - 1)) == lane->lane_id);
  int local_p = p >> bs->lane_bits;
  if (bs->s2_bloom != NULL)
    {
      hjoin_s2_bloom_insert (bs->s2_bloom, p, h32);
    }
  return hjoin_spill_store_insert (thread_p, &lane->store, local_p, h32, tpl, tpl_size);
}

static int
hjoin_build_init_type_list (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl, QFILE_TUPLE_VALUE_TYPE_LIST * dst)
{
  QFILE_TUPLE_VALUE_TYPE_LIST tmp;
  memset (&tmp, 0, sizeof (tmp));
  memset (dst, 0, sizeof (*dst));

  if (qdata_get_valptr_type_list (thread_p, build_xasl->outptr_list, &tmp) != NO_ERROR)
    {
      return ER_FAILED;
    }
  if (qfile_type_list_alloc (dst, tmp.type_cnt, QFILE_TUPLE_HDR_SIZE_FORWARD) != NO_ERROR)
    {
      db_private_free_and_init (thread_p, tmp.domp);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int i = 0; i < tmp.type_cnt; i++)
    {
      dst->domp[i] = (TP_DOMAIN *) domain_key_value_domain (tmp.domp[i]);
    }
  db_private_free_and_init (thread_p, tmp.domp);
  qfile_set_layout (dst);
  return NO_ERROR;
}

int
hjoin_build_start (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl, QUERY_ID query_id, VAL_DESCR * vd)
{
  HASHBUILD_PROC_NODE *node = &build_xasl->proc.hashbuild;
  HJOIN_BUILD_STATE *bs = NULL;
  int err;

  (void) vd;
  assert (build_xasl->type == HASHBUILD_PROC);
  assert (node->key_cnt > 0 && node->key_domains != NULL);

  hjoin_build_clear (thread_p, build_xasl);

  workmem_query_ctx_t *qctx = qmgr_get_query_ctx (thread_p, query_id);
  assert (qctx != NULL);
  workmem_qctx_attach (qctx);

/* *INDENT-OFF* */
  try
    {
      bs = hjoin_qctx_new (qctx, HJOIN_BUILD_STATE);
    }
  catch (const std::bad_alloc &)
    {
      bs = NULL;
    }
/* *INDENT-ON* */
  if (bs == NULL)
    {
      workmem_qctx_detach (qctx);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_BUILD_STATE));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  bs->query_id = query_id;
  bs->qctx = qctx;
  memset (&bs->wm_area, 0, sizeof (bs->wm_area));
  bs->mem_limit =
    (node->mem_limit > 0) ? node->mem_limit : (UINT64) prm_get_bigint_value (PRM_ID_MAX_HASH_LIST_SCAN_SIZE);
  if (bs->mem_limit > 0)
    {
      size_t floor_b = MIN ((size_t) bs->mem_limit, (size_t) (256 * 1024));
      workmem_query_account_t *acc = (thread_p != NULL) ? workmem_heap_get_account (thread_p->private_heap_id) : NULL;
      bs->mem_limit = (UINT64) workmem_area_acquire (&bs->wm_area, true, false, floor_b, (size_t) bs->mem_limit, acc);
    }
  int est_pages = 0;
  UINT64 est_build_keys = 0;
  if (build_xasl->spec_list != NULL && build_xasl->spec_list->next == NULL && build_xasl->scan_ptr == NULL)
    {
      ACCESS_SPEC_TYPE *sp = build_xasl->spec_list;
      if (sp->type == TARGET_CLASS && !HFID_IS_NULL (&sp->s.cls_node.hfid))
	{
	  if (file_get_num_user_pages (thread_p, &sp->s.cls_node.hfid.vfid, &est_pages) != NO_ERROR)
	    {
	      er_clear ();
	      est_pages = 0;
	    }
	  if (est_pages > 0)
	    {
	      est_build_keys = (UINT64) est_pages *128ULL;
	    }
	}
      else if (sp->type == TARGET_LIST && sp->s.list_node.xasl_node != NULL
	       && sp->s.list_node.xasl_node->list_id != NULL)
	{
	  QFILE_LIST_ID *lid = sp->s.list_node.xasl_node->list_id;
	  est_pages = lid->page_cnt;
	  est_build_keys = (lid->tuple_cnt > 0) ? (UINT64) lid->tuple_cnt : ((UINT64) MAX (est_pages, 0) * 128ULL);
	}
    }

  bs->est_build_bytes = (est_pages > 0) ? ((UINT64) est_pages * (UINT64) DB_PAGESIZE) : 0ULL;
  bs->est_build_keys = est_build_keys;
  UINT64 est_for_parts = (bs->est_build_bytes > 0) ? MAX (bs->est_build_bytes, bs->mem_limit * 2ULL) : 0ULL;
  hjoin_compute_fanout_and_bps (bs->mem_limit, est_for_parts, 1, &bs->num_parts, &bs->bps, &bs->max_slots);

  bs->spilled = false;
  bs->part0_evicted = false;
  bs->is_resident = NULL;
  bs->key_cnt = node->key_cnt;
  bs->join_type = node->join_type;
  bs->has_during_join_pred = node->has_during_join_pred;
  bs->dedup_keys = ((node->join_type == JOIN_SEMI || node->join_type == JOIN_ANTI) && !node->has_during_join_pred);
  bs->has_nested_probe = hjoin_chain_has_hash_probe (build_xasl);
  bs->want_rtf = node->want_rtf;
  bs->rtf_live_during_spill = false;
  bs->px_rtf_aborted = false;
  bs->rtf = NULL;
  bs->s2_bloom = NULL;
  bs->s2_tried = false;
  bs->px_lanes_inited = false;
  bs->ht0_built = false;
  bs->px_finalized = false;
  bs->px_num_threads = 0;

  UINT64 rtf_est = (est_build_keys == 0) ? 65536ULL
    : MIN (MAX (est_build_keys, 4096ULL), (UINT64) HJOIN_RTF_MAX_BUILD_KEYS);
  bs->px_rtf_word_mask = (UINT64) (hjoin_rtf_words_for_keys (rtf_est, HJOIN_RTF_MAX_WORDS) - 1);
  bs->key_domains = node->key_domains;
  bs->ht0 = NULL;
  bs->total_rows = 0;
  bs->null_key_rows = 0;
  bs->spilled_rows = 0;
  bs->spilled_parts = 0;
  bs->est_fanout = 1.0;
  bs->tpl_buf = NULL;
  bs->tpl_cap = 0;
  bs->key_conv_buf = NULL;
  bs->finalized = false;

  err = hjoin_build_init_type_list (thread_p, build_xasl, &bs->type_list);
  if (err != NO_ERROR)
    {
      workmem_area_release (&bs->wm_area);
      hjoin_qctx_delete (qctx, bs);
      workmem_qctx_detach (qctx);
      return err;
    }
  bs->col_cnt = bs->type_list.type_cnt;

/* *INDENT-OFF* */
  try
    {
      bs->lanes = hjoin_qctx_new_array (qctx, hjoin_build_lane, 1);
    }
  catch (const std::bad_alloc &)
    {
      bs->lanes = NULL;
    }
/* *INDENT-ON* */
  if (bs->lanes == NULL)
    {
      shmem_free_and_init (bs->type_list.domp);
      workmem_area_release (&bs->wm_area);
      hjoin_qctx_delete (qctx, bs);
      workmem_qctx_detach (qctx);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_build_lane));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  bs->num_lanes = 1;
  bs->lane_bits = 0;
  bs->lanes[0].lane_id = 0;
  bs->lanes[0].in_retain = true;
  bs->lanes[0].lane_mem_limit = bs->mem_limit;

  bs->key_conv_buf =
    (DB_VALUE *) hjoin_qctx_calloc_for (bs->qctx, bs->key_cnt, sizeof (DB_VALUE),
					"converted build keys of a hash join");
  if (bs->key_conv_buf == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE) * bs->key_cnt);
      hjoin_qctx_delete_array (qctx, bs->lanes);
      shmem_free_and_init (bs->type_list.domp);
      workmem_area_release (&bs->wm_area);
      hjoin_qctx_delete (qctx, bs);
      workmem_qctx_detach (qctx);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int i = 0; i < bs->key_cnt; i++)
    {
      db_make_null (&bs->key_conv_buf[i]);
    }

  hjoin_build_stats_reset (&node->stats);
  bs->on_trace = thread_is_on_trace (thread_p);
  if (bs->on_trace)
    {
      tsc_getticks (&bs->start_tick);
      bs->start_fetches = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES);
      bs->start_ioreads = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS);
    }

  node->build_state = bs;
  return NO_ERROR;
}

int
hjoin_build_insert_row (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl, VAL_DESCR * vd)
{
  HASHBUILD_PROC_NODE *node = &build_xasl->proc.hashbuild;
  HJOIN_BUILD_STATE *bs = node->build_state;
  REGU_VARIABLE_LIST valptrp;
  DB_VALUE *vals_stack[HJOIN_STACK_COLS];
  DB_VALUE **vals = vals_stack;
  const DB_VALUE *key_ptrs_stack[HJOIN_RTF_MAX_KEYS];
  const DB_VALUE **key_ptrs = key_ptrs_stack;
  int col_cnt = bs->col_cnt;
  int err = NO_ERROR;
  UINT32 h32 = 0;
  UINT64 h64 = 0;
  UINT32 tpl_size = 0;

  if (col_cnt > HJOIN_STACK_COLS)
    {
      vals = (DB_VALUE **) db_private_alloc (NULL, sizeof (DB_VALUE *) * col_cnt);
      if (vals == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE *) * col_cnt);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }
  if (bs->key_cnt > HJOIN_RTF_MAX_KEYS)
    {
      key_ptrs = (const DB_VALUE **) db_private_alloc (NULL, sizeof (const DB_VALUE *) * bs->key_cnt);
      if (key_ptrs == NULL)
	{
	  if (vals != vals_stack)
	    {
	      db_private_free (NULL, vals);
	    }
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  sizeof (const DB_VALUE *) * bs->key_cnt);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  /* 1. Evaluate build keys [0..key_cnt-1] first; drop NULL-key build rows immediately. */
  {
    OUTPTR_LIST *outptr_list = build_xasl->outptr_list;
    int prog_err = NO_ERROR;
    EXPR_PROG *eval_prog = (EXPR_PROG *) qdata_valptr_prog_ensure_row (thread_p, outptr_list, vd, &prog_err);
    if (prog_err != NO_ERROR)
      {
	err = ER_FAILED;
	goto cleanup;
      }

    int raw_k = 0;
    valptrp = outptr_list->valptrp;
    for (int i = 0; i < bs->key_cnt; valptrp = valptrp->next, raw_k++)
      {
	assert (valptrp != NULL);
	if (REGU_VARIABLE_IS_FLAGED (&valptrp->value, REGU_VARIABLE_HIDDEN_COLUMN))
	  {
	    continue;
	  }
	if (eval_prog != NULL && outptr_list->eval_prog_idx != NULL && outptr_list->eval_prog_idx[raw_k] >= 0)
	  {
	    vals[i] = expr_prog_value (eval_prog, outptr_list->eval_prog_idx[raw_k]);
	  }
	else if (fetch_peek_dbval (thread_p, &valptrp->value, vd, NULL, NULL, NULL, &vals[i]) != NO_ERROR)
	  {
	    err = ER_FAILED;
	    goto cleanup;
	  }
	int rc = hjoin_convert_key_value (&bs->key_domains[i], false, vals[i], &bs->key_conv_buf[i], &key_ptrs[i]);
	if (rc < 0)
	  {
	    err = ER_FAILED;
	    goto cleanup;
	  }
	if (rc == 0)
	  {
	    bs->null_key_rows++;
	    goto cleanup;
	  }
	i++;
      }

    h32 = hjoin_hash_key_values (key_ptrs, bs->key_cnt);
    h64 = hjoin_mix64 (h32);

    /* 2. Evaluate remaining payload columns [key_cnt..col_cnt-1] and pack MinimalTuple. */
    for (int i = bs->key_cnt; i < col_cnt; valptrp = valptrp->next, raw_k++)
      {
	assert (valptrp != NULL);
	if (REGU_VARIABLE_IS_FLAGED (&valptrp->value, REGU_VARIABLE_HIDDEN_COLUMN))
	  {
	    continue;
	  }
	if (eval_prog != NULL && outptr_list->eval_prog_idx != NULL && outptr_list->eval_prog_idx[raw_k] >= 0)
	  {
	    vals[i] = expr_prog_value (eval_prog, outptr_list->eval_prog_idx[raw_k]);
	  }
	else if (fetch_peek_dbval (thread_p, &valptrp->value, vd, NULL, NULL, NULL, &vals[i]) != NO_ERROR)
	  {
	    err = ER_FAILED;
	    goto cleanup;
	  }
	i++;
      }
  }

  tpl_size = 0;
  err = hjoin_pack_values_to_buf (bs->qctx, &bs->type_list, vals, col_cnt, &bs->tpl_buf, &bs->tpl_cap, &tpl_size);
  if (err != NO_ERROR)
    {
      goto cleanup;
    }

  {
    int lane_idx = (bs->lane_bits > 0) ? (hjoin_part_of_hash (h64, bs->num_parts) & (bs->num_lanes - 1)) : 0;
    bool is_serial = (bs->num_lanes == 1);
    err = hjoin_build_lane_ingest_rec (thread_p, bs, &bs->lanes[lane_idx], h32, h64, bs->tpl_buf, tpl_size, is_serial,
				       false);
    /* If serial nested Phase 2 appends to a build that already built parallel RTF, keep RTF up to date too. */
    if (err == NO_ERROR && !is_serial && bs->rtf_live_during_spill && bs->rtf != NULL)
      {
	UINT64 sum_rows = 0;
	for (int l = 0; l < bs->num_lanes; l++)
	  {
	    sum_rows += bs->lanes[l].total_rows;
	  }
	if (sum_rows > HJOIN_RTF_MAX_BUILD_KEYS)
	  {
	    hjoin_rtf_destroy (bs->rtf);
	    bs->rtf = NULL;
	    bs->rtf_live_during_spill = false;
	    bs->px_rtf_aborted = true;
	  }
	else
	  {
	    hjoin_rtf_insert_hash64 (bs->rtf, h64);
	    bs->rtf->n_keys++;
	  }
      }
  }

cleanup:
  if (bs->key_conv_buf != NULL)
    {
      for (int i = 0; i < bs->key_cnt; i++)
	{
	  hjoin_clear_val_fast (&bs->key_conv_buf[i]);
	}
    }
  if (key_ptrs != key_ptrs_stack)
    {
      db_private_free (NULL, key_ptrs);
    }
  if (vals != vals_stack)
    {
      db_private_free (NULL, vals);
    }
  return err;
}

/*
 * Parallel zero-copy ht0 construction across disjoint build lanes.
 */
struct hjoin_ht0_build_lane_out
{
  HJOIN_ARENA_CHUNK *coll_chunks;
  size_t coll_bytes;
  size_t entries;
  size_t nonempty;
  int err;
};

struct hjoin_ht0_build_ctx
{
  HJOIN_BUILD_STATE *bs;
  HJOIN_HT *ht;
  bool from_retain;
  hjoin_ht0_build_lane_out *outs;
/* *INDENT-OFF* */
  std::atomic<int> next_lane;
  std::atomic<int> worker_err;
/* *INDENT-ON* */
};

/*
 * hjoin_ht0_build_stopped () - is the statement aborted for its memory. The lanes read no row and call this per chunk;
 *                              without it the table grows to its end over work_memory_limit.
 */
static inline bool
hjoin_ht0_build_stopped (const hjoin_ht0_build_ctx * ctx)
{
  return workmem_heap_is_aborted_fast (workmem_qctx_to_heap_id (ctx->bs->qctx), false);
}

static void
hjoin_ht0_build_run_lane (hjoin_ht0_build_ctx * ctx, int lane_id)
{
  HJOIN_BUILD_STATE *bs = ctx->bs;
  HJOIN_HT *ht = ctx->ht;
  hjoin_build_lane *lane = &bs->lanes[lane_id];
  hjoin_ht0_build_lane_out *out = &ctx->outs[lane_id];
  HJOIN_ARENA_CHUNK *local_coll = NULL;
  size_t local_coll_cap = HJOIN_SMALL_CHUNK_BYTES;
  size_t local_coll_bytes = 0;
  size_t local_entries = 0;
  size_t local_nonempty = 0;
  int err = NO_ERROR;

  if (ctx->from_retain)
    {
      for (HJOIN_ARENA_CHUNK * c = lane->retain_chunks; c != NULL && err == NO_ERROR; c = c->next)
	{
	  size_t off = 0;
	  char *base = hjoin_chunk_data (c);
	  if (hjoin_ht0_build_stopped (ctx))
	    {
	      err = ER_INTERRUPTED;
	      break;
	    }
	  while (off < c->used)
	    {
	      HJOIN_REC_HDR *rec = (HJOIN_REC_HDR *) (base + off);
	      UINT32 tsz = hjoin_rec_tuple_size (rec);
	      off += hjoin_rec_total_bytes (tsz);
	      UINT64 h64 = hjoin_mix64 (rec->hash32);
	      err =
		hjoin_ht_insert_rec_arena (ht, rec, h64, &local_coll, &local_coll_cap, &local_coll_bytes,
					   &local_nonempty);
	      if (err != NO_ERROR)
		{
		  break;
		}
	      local_entries++;
	    }
	}
    }
  else
    {
      int local_parts = lane->store.num_parts;
      for (int lp = 0; lp < local_parts && err == NO_ERROR; lp++)
	{
	  int gp = (lp << bs->lane_bits) | lane_id;
	  if (!hjoin_part_is_resident (bs, gp))
	    {
	      continue;
	    }
	  HJOIN_PART *part = &lane->store.parts[lp];
	  for (HJOIN_SLOT * s = part->mem_slots; s != NULL && err == NO_ERROR; s = s->next)
	    {
	      if (hjoin_ht0_build_stopped (ctx))
		{
		  err = ER_INTERRUPTED;
		  break;
		}
	      for (int pi = 0; pi <= (int) s->cur_page && err == NO_ERROR; pi++)
		{
		  UINT32 used = s->page_used[pi];
		  if (used == 0)
		    {
		      continue;
		    }
		  char *base = hjoin_slot_page_data (s, pi);
		  UINT32 off = 0;
		  while (off < used)
		    {
		      HJOIN_REC_HDR *rec = (HJOIN_REC_HDR *) (base + off);
		      UINT32 tsz = hjoin_rec_tuple_size (rec);
		      off += (UINT32) hjoin_rec_total_bytes (tsz);
		      UINT64 h64 = hjoin_mix64 (rec->hash32);
		      err =
			hjoin_ht_insert_rec_arena (ht, rec, h64, &local_coll, &local_coll_cap, &local_coll_bytes,
						   &local_nonempty);
		      if (err != NO_ERROR)
			{
			  break;
			}
		      local_entries++;
		    }
		}
	    }
	}
    }

  out->coll_chunks = local_coll;
  out->coll_bytes = local_coll_bytes;
  out->entries = local_entries;
  out->nonempty = local_nonempty;
  out->err = err;
}

#if defined (SERVER_MODE)
/* *INDENT-OFF* */
class hjoin_ht0_build_task : public cubthread::entry_task
{
public:
  hjoin_ht0_build_task (hjoin_ht0_build_ctx * ctx, parallel_query::worker_manager * wm)
    : m_ctx (ctx), m_wm (wm)
  {
  }
  void execute (cubthread::entry & thread_ref) override
  {
    workmem_worker_guard mem_guard (0, nullptr, m_ctx->bs->qctx, false);
    int n_lanes = m_ctx->bs->num_lanes;
    try
      {
	for (;;)
	  {
	    int l = m_ctx->next_lane.fetch_add (1, std::memory_order_relaxed);
	    if (l >= n_lanes)
	      {
		break;
	      }
	    hjoin_ht0_build_run_lane (m_ctx, l);
	  }
      }
    catch (const std::bad_alloc &)
      {
	cubmem::ensure_out_of_memory_error ();
	int expected = NO_ERROR;
	m_ctx->worker_err.compare_exchange_strong (expected, ER_OUT_OF_VIRTUAL_MEMORY, std::memory_order_relaxed);
	pgbuf_unfix_all (&thread_ref);
      }
  }
  void retire () override
  {
    parallel_query::worker_manager *wm = m_wm;
    workmem_query_ctx_t *qctx = m_ctx->bs->qctx;
    this->~hjoin_ht0_build_task ();
    hjoin_qctx_free (qctx, this);
    wm->pop_task ();
  }
private:
  hjoin_ht0_build_ctx *m_ctx;
  parallel_query::worker_manager *m_wm;
};
/* *INDENT-ON* */
#endif /* SERVER_MODE */

static int
hjoin_build_link_ht0 (HJOIN_BUILD_STATE * bs, HJOIN_HT * ht, bool from_retain, size_t total_rows,
		      void *px_worker_manager_p)
{
  int n_lanes = bs->num_lanes;
  hjoin_ht0_build_lane_out *outs =
    (hjoin_ht0_build_lane_out *) db_private_alloc (NULL, (size_t) MAX (n_lanes, 1) * sizeof (*outs));
  if (outs != NULL)
    {
      memset (outs, 0, (size_t) MAX (n_lanes, 1) * sizeof (*outs));
    }
  if (outs == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) n_lanes * sizeof (*outs));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  hjoin_ht0_build_ctx ctx;
  ctx.bs = bs;
  ctx.ht = ht;
  ctx.from_retain = from_retain;
  ctx.outs = outs;
  ctx.next_lane.store (0, std::memory_order_relaxed);
  ctx.worker_err.store (NO_ERROR, std::memory_order_relaxed);

#if defined (SERVER_MODE)
  auto *wm = static_cast < parallel_query::worker_manager * >(px_worker_manager_p);
  if (wm != nullptr && n_lanes > 1 && wm->get_reserved_workers () > 1 && total_rows >= HJOIN_PX_BUILD_HT_THRESHOLD)
    {
      int b_workers = MIN (wm->get_reserved_workers (), n_lanes);
      for (int t = 0; t < b_workers; t++)
	{
	  void *mem =
	    hjoin_qctx_alloc_for (bs->qctx, sizeof (hjoin_ht0_build_task), "task that links a hash join table");
	  if (mem == NULL)
	    {
	      er_clear ();
	      break;
	    }
	  hjoin_ht0_build_task *task = placement_new (static_cast < hjoin_ht0_build_task * >(mem), &ctx, wm);
	  wm->push_task (task);
	}
      for (;;)
	{
	  int l = ctx.next_lane.fetch_add (1, std::memory_order_relaxed);
	  if (l >= n_lanes)
	    {
	      break;
	    }
	  hjoin_ht0_build_run_lane (&ctx, l);
	}
      wm->wait_workers ();
    }
  else
#else
  (void) px_worker_manager_p;
  (void) total_rows;
#endif /* SERVER_MODE */
  {
    for (int l = 0; l < n_lanes; l++)
      {
	hjoin_ht0_build_run_lane (&ctx, l);
      }
  }

  int err = ctx.worker_err.load (std::memory_order_relaxed);
  for (int l = 0; l < n_lanes; l++)
    {
      if (outs[l].coll_chunks != NULL)
	{
	  HJOIN_ARENA_CHUNK *tail = outs[l].coll_chunks;
	  while (tail->next != NULL)
	    {
	      tail = tail->next;
	    }
	  tail->next = ht->coll_chunks;
	  ht->coll_chunks = outs[l].coll_chunks;
	}
      ht->resident_bytes += outs[l].coll_bytes;
      ht->n_entries += outs[l].entries;
      ht->n_nonempty_buckets += outs[l].nonempty;
      if (err == NO_ERROR && outs[l].err != NO_ERROR)
	{
	  err = outs[l].err;
	}
    }
  db_private_free (NULL, outs);
  if (err != NO_ERROR)
    {
      hjoin_ensure_leader_err (err);
    }
  return err;
}

struct hjoin_fit_cand
{
  int global_p;
  UINT64 mem_bytes;
  UINT64 mem_tuples;
  UINT32 mem_slot_cnt;
};

/*
 * Build-EOF FitInMemory + zero-copy ht0 construction:
 *   1. If all lanes stayed in Retain Mode and total fits within M, build ht0 directly over retain chunks.
 *   2. Otherwise migrate remaining retain lanes to slots, sort unflushed partitions ascending by size,
 *      keep maximal prefix in is_resident[p], flush remaining partitions, and build zero-copy ht0 over
 *      resident slot buffers.
 */
static int
hjoin_build_finalize_ht0 (THREAD_ENTRY * thread_p, HJOIN_BUILD_STATE * bs, void *px_worker_manager_p)
{
  if (bs->ht0_built)
    {
      return NO_ERROR;
    }

  UINT64 total_rows = 0;
  size_t total_retain_bytes = 0;
  size_t total_retain_rows = 0;
  for (int l = 0; l < bs->num_lanes; l++)
    {
      total_rows += bs->lanes[l].total_rows;
      total_retain_bytes += bs->lanes[l].retain_bytes;
      total_retain_rows += (size_t) bs->lanes[l].retain_rows;
    }
  bs->total_rows = total_rows;

  if (total_rows == 0)
    {
      hjoin_build_update_est_fanout (bs);
      bs->spilled = false;
      bs->part0_evicted = false;
      bs->ht0_built = true;
      return NO_ERROR;
    }

  bool any_spilled = bs->any_spilled.load (std::memory_order_acquire);
  size_t nb = hjoin_next_pow2 (MAX (total_retain_rows, (size_t) HJOIN_MIN_BUCKETS));
  size_t max_b = hjoin_max_buckets_for_limit (bs->mem_limit);
  if (max_b > 0 && nb > max_b)
    {
      nb = max_b;
    }
  size_t min_lane_b = ((size_t) 1 << bs->lane_bits) * 8ULL;
  if (nb < min_lane_b)
    {
      nb = min_lane_b;
    }
  size_t est_ht_bytes =
    sizeof (HJOIN_HT) + nb * sizeof (uintptr_t) + (total_retain_rows / 4ULL) * sizeof (HJOIN_COLL_NODE);

  /* Case 1: Pure Retain Fast-Path (0 spills, 0 partition slot overhead, 0 tuple copy). */
  UINT64 cur_lim = hjoin_cur_limit (bs, (UINT64) total_retain_bytes + (UINT64) est_ht_bytes);
  if (!any_spilled && (cur_lim == 0 || (UINT64) total_retain_bytes + (UINT64) est_ht_bytes <= cur_lim))
    {
      if (bs->num_lanes == 1 && bs->lanes[0].dedup_ht != NULL)
	{
	  bs->ht0 = bs->lanes[0].dedup_ht;
	  bs->lanes[0].dedup_ht = NULL;
	  bs->ht0->adopted_chunks = bs->lanes[0].retain_chunks;
	  bs->lanes[0].retain_chunks = NULL;
	  bs->ht0->resident_bytes += bs->lanes[0].retain_bytes;
	  bs->lanes[0].retain_bytes = 0;
	  bs->lanes[0].retain_rows = 0;
	}
      else
	{
	  for (int l = 0; l < bs->num_lanes; l++)
	    {
	      hjoin_ht_destroy (bs->lanes[l].dedup_ht);
	      bs->lanes[l].dedup_ht = NULL;
	    }
	  HJOIN_HT *ht = hjoin_ht_create_sliced (bs->qctx, nb, bs->lane_bits);
	  if (ht == NULL)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  ht->max_buckets = max_b;
	  int lerr = hjoin_build_link_ht0 (bs, ht, true, total_retain_rows, px_worker_manager_p);
	  if (lerr != NO_ERROR)
	    {
	      hjoin_ht_destroy (ht);
	      return lerr;
	    }
	  for (int l = 0; l < bs->num_lanes; l++)
	    {
	      if (bs->lanes[l].retain_chunks != NULL)
		{
		  HJOIN_ARENA_CHUNK *tail = bs->lanes[l].retain_chunks;
		  while (tail->next != NULL)
		    {
		      tail = tail->next;
		    }
		  tail->next = ht->adopted_chunks;
		  ht->adopted_chunks = bs->lanes[l].retain_chunks;
		  bs->lanes[l].retain_chunks = NULL;
		}
	      ht->resident_bytes += bs->lanes[l].retain_bytes;
	      bs->lanes[l].retain_bytes = 0;
	      bs->lanes[l].retain_rows = 0;
	    }
	  bs->ht0 = ht;
	}

      /* Build Stage 1 Blocked Bloom RTF after in-memory build finishes if not already built in parallel. */
      if (!bs->px_rtf_aborted && bs->want_rtf && bs->rtf == NULL && bs->ht0 != NULL && bs->ht0->n_entries > 0
	  && bs->ht0->n_entries <= HJOIN_RTF_MAX_BUILD_KEYS)
	{
	  size_t rtf_words = hjoin_rtf_words_for_keys (bs->ht0->n_entries, HJOIN_RTF_MAX_WORDS);
	  bs->rtf = hjoin_rtf_alloc (bs->qctx, &bs->wm_area, rtf_words);
	  if (bs->rtf != NULL)
	    {
	      for (HJOIN_ARENA_CHUNK * c = bs->ht0->adopted_chunks; c != NULL; c = c->next)
		{
		  size_t off = 0;
		  char *base = hjoin_chunk_data (c);
		  while (off < c->used)
		    {
		      HJOIN_REC_HDR *rec = (HJOIN_REC_HDR *) (base + off);
		      off += hjoin_rec_total_bytes (hjoin_rec_tuple_size (rec));
		      hjoin_rtf_insert_hash64 (bs->rtf, hjoin_mix64 (rec->hash32));
		      bs->rtf->n_keys++;
		    }
		}
	    }
	  else
	    {
	      er_clear ();
	    }
	}

      hjoin_build_update_est_fanout (bs);
      bs->spilled = false;
      bs->part0_evicted = false;
      bs->ht0_built = true;
      return NO_ERROR;
    }

  /* Case 2: Spill Mode + FitInMemory. */
  bs->spilled = true;
  if (bs->num_lanes > 1)
    {
      /* The workers ended and this thread frees their chunks below: as the owner, or the memory would not come back. */
      workmem_qctx_adopt_detached_shards (bs->qctx);
    }
  for (int l = 0; l < bs->num_lanes; l++)
    {
      if (bs->lanes[l].in_retain)
	{
	  int merr = hjoin_build_lane_migrate_to_spill (thread_p, bs, &bs->lanes[l], bs->num_lanes == 1);
	  if (merr != NO_ERROR)
	    {
	      return merr;
	    }
	}
    }

  /* If Stage 1 RTF survived for INNER/SEMI, discard Stage 2 Bloom to avoid duplicating filter memory. */
  if (bs->s2_bloom != NULL && bs->rtf != NULL && (bs->join_type == JOIN_INNER || bs->join_type == JOIN_SEMI))
    {
      hjoin_s2_bloom_destroy (bs->s2_bloom);
      bs->s2_bloom = NULL;
    }

  size_t bm_bytes = (size_t) ((bs->num_parts + 7) / 8);
  hjoin_qctx_free (bs->qctx, bs->is_resident);
  bs->is_resident =
    (UINT8 *) hjoin_qctx_calloc_for (bs->qctx, MAX (bm_bytes, (size_t) 1), 1,
				     "map of the hash join partitions in memory");
  if (bs->is_resident == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, bm_bytes);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

/* *INDENT-OFF* */
  cubmem::vector<hjoin_fit_cand> cands (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
  int total_non_empty = 0;
  try
    {
      cands.reserve ((size_t) bs->num_parts);
      for (int p = 0; p < bs->num_parts; p++)
	{
	  int lid = p & (bs->num_lanes - 1);
	  int lp = p >> bs->lane_bits;
	  const HJOIN_PART *part = &bs->lanes[lid].store.parts[lp];
	  if (part->mem_tuples == 0 && part->disk_tuples == 0)
	    {
	      /* Empty build partition costs 0 bytes: marking resident avoids all probe spill I/O for it. */
	      hjoin_part_set_resident (bs, p);
	      continue;
	    }
	  total_non_empty++;
	  if (!part->was_flushed && part->mem_tuples > 0)
	    {
	      hjoin_fit_cand c;
	      c.global_p = p;
	      c.mem_bytes = part->mem_bytes;
	      c.mem_tuples = part->mem_tuples;
	      c.mem_slot_cnt = part->mem_slot_cnt;
	      cands.push_back (c);
	    }
	}
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_fit_cand) * bs->num_parts);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  std::sort (cands.begin (), cands.end (), [] (const hjoin_fit_cand & a, const hjoin_fit_cand & b) {
    if (a.mem_bytes != b.mem_bytes)
      {
	return a.mem_bytes < b.mem_bytes;
      }
    if (a.mem_tuples != b.mem_tuples)
      {
	return a.mem_tuples < b.mem_tuples;
      }
    return a.global_p < b.global_p;
  });
/* *INDENT-ON* */

  UINT64 s2_bytes = (bs->s2_bloom != NULL) ? (UINT64) bs->s2_bloom->total_bytes : 0ULL;
  UINT64 usable_m = (cur_lim > s2_bytes) ? (cur_lim - s2_bytes) : cur_lim;
  UINT64 slot_alloc_sz = (UINT64) hjoin_slot_alloc_bytes (bs->bps);
  int probe_bps = bs->bps;
  while (probe_bps > 1 && (UINT64) total_non_empty * (UINT64) hjoin_slot_alloc_bytes (probe_bps) > usable_m / 2ULL)
    {
      probe_bps >>= 1;
    }
  UINT64 probe_slot_sz = (UINT64) hjoin_slot_alloc_bytes (probe_bps);

  UINT64 kept_rows = 0;
  UINT64 kept_slots = 0;
  int kept_non_empty_parts = 0;

  for (size_t ci = 0; ci < cands.size (); ci++)
    {
      const hjoin_fit_cand & c = cands[ci];
      UINT64 cand_rows = kept_rows + c.mem_tuples;
      UINT64 cand_slots = kept_slots + c.mem_slot_cnt;
      size_t cand_nb = hjoin_next_pow2 (MAX ((size_t) cand_rows, (size_t) HJOIN_MIN_BUCKETS));
      if (max_b > 0 && cand_nb > max_b)
	{
	  cand_nb = max_b;
	}
      if (cand_nb < min_lane_b)
	{
	  cand_nb = min_lane_b;
	}
      UINT64 cand_ht = (UINT64) sizeof (HJOIN_HT) + (UINT64) cand_nb * sizeof (uintptr_t)
	+ (cand_rows / 3ULL) * (UINT64) sizeof (HJOIN_COLL_NODE)
	+ (UINT64) bs->num_lanes * (UINT64) HJOIN_SMALL_CHUNK_BYTES;
      int rem_spilled = total_non_empty - (kept_non_empty_parts + 1);
      UINT64 probe_res = (UINT64) MAX (rem_spilled, 0) * probe_slot_sz;
      if (cand_slots * slot_alloc_sz + cand_ht + probe_res <= usable_m)
	{
	  hjoin_part_set_resident (bs, c.global_p);
	  kept_rows = cand_rows;
	  kept_slots = cand_slots;
	  kept_non_empty_parts++;
	}
      else
	{
	  break;
	}
    }

  /* Flush every non-resident partition to its lane's single temp VFID and reclaim unused slot buffers. */
  bs->spilled_rows = 0;
  bs->spilled_parts = 0;
  for (int p = 0; p < bs->num_parts; p++)
    {
      int lid = p & (bs->num_lanes - 1);
      int lp = p >> bs->lane_bits;
      HJOIN_SPILL_STORE *st = &bs->lanes[lid].store;
      if (!hjoin_part_is_resident (bs, p))
	{
	  if (st->parts[lp].mem_slots != NULL)
	    {
	      int ferr = hjoin_spill_store_flush_part (thread_p, st, lp);
	      if (ferr != NO_ERROR)
		{
		  return ferr;
		}
	    }
	  if (st->parts[lp].disk_tuples > 0)
	    {
	      bs->spilled_rows += st->parts[lp].disk_tuples;
	      bs->spilled_parts++;
	    }
	}
    }
  for (int l = 0; l < bs->num_lanes; l++)
    {
      hjoin_spill_store_free_pool_unused (&bs->lanes[l].store);
    }

  bs->part0_evicted = (kept_non_empty_parts == 0);

  if (kept_rows > 0)
    {
      size_t kept_nb = hjoin_next_pow2 (MAX ((size_t) kept_rows, (size_t) HJOIN_MIN_BUCKETS));
      if (max_b > 0 && kept_nb > max_b)
	{
	  kept_nb = max_b;
	}
      if (kept_nb < min_lane_b)
	{
	  kept_nb = min_lane_b;
	}
      HJOIN_HT *ht = hjoin_ht_create_sliced (bs->qctx, kept_nb, bs->lane_bits);
      if (ht == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      ht->max_buckets = max_b;
      int lerr = hjoin_build_link_ht0 (bs, ht, false, (size_t) kept_rows, px_worker_manager_p);
      if (lerr != NO_ERROR)
	{
	  hjoin_ht_destroy (ht);
	  return lerr;
	}
      /* Adopt resident partition slot buffers zero-copy into ht0 so hjoin_ht_destroy frees them before Phase 2. */
      for (int p = 0; p < bs->num_parts; p++)
	{
	  if (!hjoin_part_is_resident (bs, p))
	    {
	      continue;
	    }
	  int lid = p & (bs->num_lanes - 1);
	  int lp = p >> bs->lane_bits;
	  HJOIN_PART *part = &bs->lanes[lid].store.parts[lp];
	  if (part->mem_slots != NULL)
	    {
	      HJOIN_SLOT *tail = part->mem_slots;
	      while (tail->next != NULL)
		{
		  tail = tail->next;
		}
	      tail->next = ht->adopted_slots;
	      ht->adopted_slots = part->mem_slots;
	      part->mem_slots = NULL;
	      hjoin_spill_store_report (&bs->lanes[lid].store, -(int64_t) part->mem_slot_cnt);	/* hjoin_build_end () counts them */
	      bs->lanes[lid].store.alloc_slots -= part->mem_slot_cnt;
	      part->mem_slot_cnt = 0;
	    }
	}
      ht->resident_bytes += (size_t) (kept_slots * slot_alloc_sz);
      bs->ht0 = ht;
    }

  if (bs->spilled_parts == 0 && bs->spilled_rows == 0)
    {
      bs->spilled = false;
      hjoin_s2_bloom_destroy (bs->s2_bloom);
      bs->s2_bloom = NULL;
      hjoin_qctx_free (bs->qctx, bs->is_resident);
      bs->is_resident = NULL;
    }

  hjoin_build_update_est_fanout (bs);
  bs->ht0_built = true;
  return NO_ERROR;
}

int
hjoin_build_end (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl)
{
  HASHBUILD_PROC_NODE *node = &build_xasl->proc.hashbuild;
  HJOIN_BUILD_STATE *bs = node->build_state;
  int err = NO_ERROR;

  if (bs == NULL || bs->finalized)
    {
      return NO_ERROR;
    }
  bs->finalized = true;

  if (!bs->ht0_built)
    {
      err = hjoin_build_finalize_ht0 (thread_p, bs, NULL);
    }

  hjoin_qctx_free (bs->qctx, bs->tpl_buf);
  bs->tpl_buf = NULL;
  bs->tpl_cap = 0;
  if (bs->key_conv_buf != NULL)
    {
      for (int i = 0; i < bs->key_cnt; i++)
	{
	  pr_clear_value (&bs->key_conv_buf[i]);
	}
      hjoin_qctx_free (bs->qctx, bs->key_conv_buf);
      bs->key_conv_buf = NULL;
    }

  if (err != NO_ERROR)
    {
      return err;
    }

  HASHBUILD_STATS *st = &node->stats;
  st->build_rows = bs->total_rows;
  st->null_key_rows = bs->null_key_rows;
  st->resident_rows = (bs->ht0 != NULL) ? bs->ht0->n_entries : 0;
  st->resident_bytes = (bs->ht0 != NULL) ? bs->ht0->resident_bytes : 0;
  if (bs->wm_area.registered)
    {
      size_t actual_bytes =
	(size_t) st->resident_bytes + (size_t) ((bs->s2_bloom != NULL) ? bs->s2_bloom->total_bytes : 0) +
	hjoin_rtf_bytes (bs->rtf);
      (void) workmem_area_set_used (&bs->wm_area, actual_bytes);
      if (!bs->spilled)
	{
	  /* a spilled join needs its memory again for the probe rows and the partitions */
	  workmem_area_finish_growth (&bs->wm_area);
	}
    }
  st->spilled_rows = bs->spilled_rows;
  st->spilled_parts = bs->spilled_parts;
  st->num_parallel_threads = bs->px_num_threads;
  st->part0_evicted = bs->part0_evicted;
  st->rtf_keys = (bs->rtf != NULL) ? (INT64) bs->rtf->n_keys : -1;

  if (bs->on_trace)
    {
      TSC_TICKS end_tick;
      TSCTIMEVAL tv_diff;
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&tv_diff, end_tick, bs->start_tick);
      TSC_ADD_TIMEVAL (st->elapsed_time, tv_diff);
      st->fetches += perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES) - bs->start_fetches;
      st->ioreads += perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS) - bs->start_ioreads;
    }

  return NO_ERROR;
}

void
hjoin_build_clear (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl)
{
  if (build_xasl == NULL || build_xasl->type != HASHBUILD_PROC)
    {
      return;
    }
  HJOIN_BUILD_STATE *bs = build_xasl->proc.hashbuild.build_state;
  if (bs == NULL)
    {
      return;
    }

  hjoin_ht_destroy (bs->ht0);
  bs->ht0 = NULL;
  hjoin_s2_bloom_destroy (bs->s2_bloom);
  bs->s2_bloom = NULL;
  hjoin_rtf_destroy (bs->rtf);
  bs->rtf = NULL;
  hjoin_qctx_free (bs->qctx, bs->is_resident);
  bs->is_resident = NULL;

  workmem_query_ctx_t *qctx = bs->qctx;

  if (bs->lanes != NULL)
    {
      for (int l = 0; l < bs->num_lanes; l++)
	{
	  hjoin_build_lane_clear (thread_p, qctx, &bs->lanes[l], bs->key_cnt);
	}
      hjoin_qctx_delete_array (qctx, bs->lanes);
      bs->lanes = NULL;
      bs->num_lanes = 0;
    }

  hjoin_qctx_free (qctx, bs->tpl_buf);
  bs->tpl_buf = NULL;
  if (bs->key_conv_buf != NULL)
    {
      for (int i = 0; i < bs->key_cnt; i++)
	{
	  pr_clear_value (&bs->key_conv_buf[i]);
	}
      hjoin_qctx_free (qctx, bs->key_conv_buf);
      bs->key_conv_buf = NULL;
    }

  shmem_free_and_init (bs->type_list.domp);
  workmem_area_release (&bs->wm_area);
  bs->qctx = NULL;
  hjoin_qctx_delete (qctx, bs);
  workmem_qctx_detach (qctx);
  build_xasl->proc.hashbuild.build_state = NULL;
}

/*
 * ============================================================================
 * Parallel Co-operative Hash Exchange Build (scatter[E] -> inbox[owner] -> lane)
 * ============================================================================
 */

typedef struct hjoin_px_build_worker HJOIN_PX_BUILD_WORKER;
struct hjoin_px_build_worker
{
  HJOIN_BUILD_STATE *shared;
  workmem_query_ctx_t *qctx;
  QUERY_ID query_id;
  int key_cnt;
  int col_cnt;
  int num_lanes;
  int my_lane;
  HJOIN_EXCH_BATCH **scatter;	/* [num_lanes] outgoing 16 KiB scatter buffers */
  HJOIN_RUNTIME_FILTER *w_rtf;
  DB_VALUE *key_conv_buf;
  char *spill_tpl_buf;
  size_t spill_tpl_cap;
  UINT64 local_rows;
  UINT64 local_null_rows;
  bool finished;
  bool append;
};

static HJOIN_EXCH_BATCH *
hjoin_exch_batch_alloc (workmem_query_ctx_t * qctx, size_t min_cap)
{
  size_t cap = MAX ((size_t) HJOIN_EXCH_SCATTER_BYTES, DB_ALIGN (min_cap, 4096));
  assert (qctx != NULL);
  HJOIN_EXCH_BATCH *b = (HJOIN_EXCH_BATCH *) workmem_qctx_alloc_for (qctx, sizeof (HJOIN_EXCH_BATCH) + cap,
								     "batch between hash join workers");
  if (b == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_EXCH_BATCH) + cap);
      return NULL;
    }
  b->next = NULL;
  b->qctx = qctx;
  b->used = 0;
  b->cap = (UINT32) cap;
  b->rows = 0;
  b->pad = 0;
  return b;
}

static void
hjoin_build_lane_push_batch (hjoin_build_lane * lane, HJOIN_EXCH_BATCH * batch)
{
  batch->next = NULL;
/* *INDENT-OFF* */
  std::lock_guard<std::mutex> lk (lane->inbox_mu);
/* *INDENT-ON* */
  if (lane->inbox_tail != NULL)
    {
      lane->inbox_tail->next = batch;
      lane->inbox_tail = batch;
    }
  else
    {
      lane->inbox_head = batch;
      lane->inbox_tail = batch;
    }
}

static int
hjoin_build_lane_drain_inbox (THREAD_ENTRY * thread_p, HJOIN_BUILD_STATE * bs, hjoin_build_lane * lane, bool blocking)
{
  /* not where a partition is written: the other workers of the lane wait for its lock then */
  WORKMEM_PAY_GROWTH_DEBT (thread_p);
/* *INDENT-OFF* */
  std::unique_lock<std::mutex> owner_lk (lane->owner_mu, std::defer_lock);
  if (blocking)
    {
      owner_lk.lock ();
    }
  else if (!owner_lk.try_lock ())
    {
      return NO_ERROR;
    }

  int err = NO_ERROR;
  for (;;)
    {
      HJOIN_EXCH_BATCH *head = NULL;
      {
	std::lock_guard<std::mutex> lk (lane->inbox_mu);
	head = lane->inbox_head;
	lane->inbox_head = NULL;
	lane->inbox_tail = NULL;
      }
      if (head == NULL)
	{
	  break;
	}
      while (head != NULL)
	{
	  HJOIN_EXCH_BATCH *b = head;
	  head = b->next;
	  if (err == NO_ERROR && bs->px_lane_err.load (std::memory_order_acquire) == NO_ERROR)
	    {
	      char *base = hjoin_exch_batch_data (b);
	      UINT32 off = 0;
	      while (off < b->used)
		{
		  HJOIN_REC_HDR *rec = (HJOIN_REC_HDR *) (base + off);
		  UINT32 tsz = hjoin_rec_tuple_size (rec);
		  off += (UINT32) hjoin_rec_total_bytes (tsz);
		  err = hjoin_build_lane_ingest_rec (thread_p, bs, lane, rec->hash32, hjoin_mix64 (rec->hash32),
						     hjoin_rec_tuple (rec), tsz, false, true);
		  if (err != NO_ERROR)
		    {
		      int actual = (er_errid () != NO_ERROR) ? er_errid () : err;
		      int expected = NO_ERROR;
		      bs->px_lane_err.compare_exchange_strong (expected, actual, std::memory_order_acq_rel);
		      err = actual;
		      break;
		    }
		}
	    }
	  hjoin_exch_batch_free (b);
	}
      if (err != NO_ERROR)
	{
	  break;
	}
    }
  return err;
/* *INDENT-ON* */
}

static int
hjoin_px_build_ensure_lanes (HJOIN_BUILD_STATE * bs, int parallelism, bool append)
{
/* *INDENT-OFF* */
  std::lock_guard<std::mutex> lk (bs->px_init_mu);
/* *INDENT-ON* */
  if (append || bs->px_lanes_inited)
    {
      return NO_ERROR;
    }

  int want = (int) hjoin_next_pow2 ((size_t) MAX (parallelism, 1));
  if (bs->mem_limit == 0)
    {
      want = MIN (want, HJOIN_MAX_NUM_PARTS);
      if (want > bs->num_parts)
	{
	  bs->num_parts = want;
	}
    }
  else
    {
      if (want > bs->num_parts)
	{
	  want = bs->num_parts;
	}
      int max_for_m =
	MAX (1, (int) hjoin_prev_pow2 ((size_t) MAX (1ULL, bs->mem_limit / (2ULL * (UINT64) DB_PAGESIZE))));
      if (want > max_for_m)
	{
	  want = max_for_m;
	}
    }

  if (want > 1 && bs->lanes[0].total_rows == 0)
    {
      hjoin_build_lane *new_lanes = NULL;
/* *INDENT-OFF* */
      try
	{
	  new_lanes = hjoin_qctx_new_array (bs->qctx, hjoin_build_lane, (size_t) want);
	}
      catch (const std::bad_alloc &)
	{
	  new_lanes = NULL;
	}
/* *INDENT-ON* */
      if (new_lanes == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  (size_t) want * sizeof (hjoin_build_lane));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      hjoin_qctx_delete_array (bs->qctx, bs->lanes);
      bs->lanes = new_lanes;
      bs->num_lanes = want;
      bs->lane_bits = hjoin_log2_pow2 ((size_t) want);
      UINT64 lane_lim = (bs->mem_limit > 0) ? (bs->mem_limit / (UINT64) want) : 0ULL;
      for (int l = 0; l < want; l++)
	{
	  bs->lanes[l].lane_id = l;
	  bs->lanes[l].in_retain = true;
	  bs->lanes[l].lane_mem_limit = lane_lim;
	}
    }

  bs->px_lanes_inited = true;
  return NO_ERROR;
}

HJOIN_PX_BUILD_WORKER *
hjoin_px_build_worker_create (THREAD_ENTRY * thread_p, XASL_NODE * orig_build_xasl, XASL_NODE * clone_build_xasl,
			      QUERY_ID query_id, bool append, int parallelism)
{
  (void) thread_p;
  (void) clone_build_xasl;
  HJOIN_BUILD_STATE *bs = orig_build_xasl->proc.hashbuild.build_state;
  assert (bs != NULL);

  if (hjoin_px_build_ensure_lanes (bs, parallelism, append) != NO_ERROR)
    {
      return NULL;
    }

  HJOIN_PX_BUILD_WORKER *w =
    (HJOIN_PX_BUILD_WORKER *) hjoin_qctx_calloc_for (bs->qctx, 1, sizeof (HJOIN_PX_BUILD_WORKER),
						     "build state of a hash join worker");
  if (w == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_PX_BUILD_WORKER));
      return NULL;
    }

  w->shared = bs;
  w->qctx = bs->qctx;
  w->query_id = query_id;
  w->key_cnt = bs->key_cnt;
  w->col_cnt = bs->col_cnt;
  w->num_lanes = bs->num_lanes;
  w->my_lane = bs->px_next_worker_id.fetch_add (1, std::memory_order_relaxed) & (bs->num_lanes - 1);
  w->append = append;

  w->scatter =
    (HJOIN_EXCH_BATCH **) hjoin_qctx_calloc_for (bs->qctx, (size_t) w->num_lanes, sizeof (HJOIN_EXCH_BATCH *),
						 "batches a hash join build worker fills");
  w->key_conv_buf =
    (DB_VALUE *) hjoin_qctx_calloc_for (bs->qctx, w->key_cnt, sizeof (DB_VALUE),
					"converted build keys of a hash join worker");
  if (w->scatter == NULL || w->key_conv_buf == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE) * w->key_cnt);
      hjoin_qctx_free (bs->qctx, w->scatter);
      hjoin_qctx_free (bs->qctx, w->key_conv_buf);
      hjoin_qctx_free (bs->qctx, w);
      return NULL;
    }
  for (int i = 0; i < w->key_cnt; i++)
    {
      db_make_null (&w->key_conv_buf[i]);
    }

  if (append ? (bs->rtf != NULL) : bs->want_rtf)
    {
      size_t n_words = (bs->px_rtf_word_mask > 0) ? (size_t) (bs->px_rtf_word_mask + 1) : 16384;
      if (append)
	{
	  n_words = (size_t) (bs->rtf->word_mask + 1);
	}
      w->w_rtf = hjoin_rtf_alloc (bs->qctx, &bs->wm_area, n_words);
      if (w->w_rtf == NULL)
	{
	  er_clear ();
	}
    }

  return w;
}

int
hjoin_px_build_worker_insert (THREAD_ENTRY * thread_p, HJOIN_PX_BUILD_WORKER * w, XASL_NODE * clone_build_xasl,
			      VAL_DESCR * vd)
{
  HJOIN_BUILD_STATE *bs = w->shared;
  OUTPTR_LIST *outptr_list = clone_build_xasl->outptr_list;
  DB_VALUE *vals_stack[HJOIN_STACK_COLS];
  DB_VALUE **vals = vals_stack;
  const DB_VALUE *key_ptrs_stack[HJOIN_STACK_COLS];
  const DB_VALUE **key_ptrs = key_ptrs_stack;
  int key_cnt = w->key_cnt;
  int col_cnt = w->col_cnt;
  int err = NO_ERROR;
  UINT32 h32;
  UINT64 h64;
  UINT32 tpl_size = 0;

  if (unlikely (bs->px_lane_err.load (std::memory_order_acquire) != NO_ERROR))
    {
      return bs->px_lane_err.load (std::memory_order_acquire);
    }

  if (col_cnt > HJOIN_STACK_COLS)
    {
      vals = (DB_VALUE **) db_private_alloc (NULL, sizeof (DB_VALUE *) * col_cnt);
      key_ptrs = (const DB_VALUE **) db_private_alloc (NULL, sizeof (const DB_VALUE *) * key_cnt);
      if (vals == NULL || key_ptrs == NULL)
	{
	  db_private_free (NULL, vals);
	  db_private_free (NULL, key_ptrs);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE *) * col_cnt);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  {
    int prog_err = NO_ERROR;
    EXPR_PROG *eval_prog = (EXPR_PROG *) qdata_valptr_prog_ensure_row (thread_p, outptr_list, vd, &prog_err);
    if (prog_err != NO_ERROR)
      {
	err = ER_FAILED;
	goto cleanup;
      }

    REGU_VARIABLE_LIST r = outptr_list->valptrp;
    int idx = 0;
    int raw_k = 0;
    while (r != NULL && idx < key_cnt)
      {
	if (unlikely (r->value.flags & REGU_VARIABLE_HIDDEN_COLUMN))
	  {
	    r = r->next;
	    raw_k++;
	    continue;
	  }
	if (eval_prog != NULL && outptr_list->eval_prog_idx != NULL && outptr_list->eval_prog_idx[raw_k] >= 0)
	  {
	    vals[idx] = expr_prog_value (eval_prog, outptr_list->eval_prog_idx[raw_k]);
	  }
	else if (fetch_peek_dbval (thread_p, &r->value, vd, NULL, NULL, NULL, &vals[idx]) != NO_ERROR)
	  {
	    err = ER_FAILED;
	    goto cleanup;
	  }
	int conv_rc = hjoin_convert_key_value (&bs->key_domains[idx], false, vals[idx], &w->key_conv_buf[idx],
					       &key_ptrs[idx]);
	if (conv_rc < 0)
	  {
	    err = ER_FAILED;
	    goto cleanup;
	  }
	if (conv_rc == 0)
	  {
	    w->local_null_rows++;
	    goto cleanup;
	  }
	idx++;
	r = r->next;
	raw_k++;
      }

    h32 = hjoin_hash_key_values (key_ptrs, key_cnt);
    h64 = hjoin_mix64 (h32);

    while (r != NULL && idx < col_cnt)
      {
	if (unlikely (r->value.flags & REGU_VARIABLE_HIDDEN_COLUMN))
	  {
	    r = r->next;
	    raw_k++;
	    continue;
	  }
	if (eval_prog != NULL && outptr_list->eval_prog_idx != NULL && outptr_list->eval_prog_idx[raw_k] >= 0)
	  {
	    vals[idx] = expr_prog_value (eval_prog, outptr_list->eval_prog_idx[raw_k]);
	  }
	else if (fetch_peek_dbval (thread_p, &r->value, vd, NULL, NULL, NULL, &vals[idx]) != NO_ERROR)
	  {
	    err = ER_FAILED;
	    goto cleanup;
	  }
	idx++;
	r = r->next;
	raw_k++;
      }
  }

  err =
    hjoin_pack_values_to_buf (bs->qctx, &bs->type_list, vals, col_cnt, &w->spill_tpl_buf, &w->spill_tpl_cap, &tpl_size);
  if (err != NO_ERROR)
    {
      goto cleanup;
    }

  w->local_rows++;
  if (w->w_rtf != NULL)
    {
      hjoin_rtf_insert_hash64 (w->w_rtf, h64);
      w->w_rtf->n_keys++;
    }

  {
    int owner = (w->num_lanes > 1) ? (hjoin_part_of_hash (h64, bs->num_parts) & (w->num_lanes - 1)) : 0;
    size_t rec_len = hjoin_rec_total_bytes (tpl_size);
    HJOIN_EXCH_BATCH *b = w->scatter[owner];

    if (b != NULL && (size_t) b->used + rec_len > (size_t) b->cap)
      {
	hjoin_build_lane_push_batch (&bs->lanes[owner], b);
	w->scatter[owner] = NULL;
	b = NULL;

	/* Co-operatively drain own lane (and target lane if idle) to bound in-flight exchange memory. */
	err = hjoin_build_lane_drain_inbox (thread_p, bs, &bs->lanes[w->my_lane], false);
	if (err == NO_ERROR && owner != w->my_lane)
	  {
	    err = hjoin_build_lane_drain_inbox (thread_p, bs, &bs->lanes[owner], false);
	  }
	if (err != NO_ERROR)
	  {
	    goto cleanup;
	  }
      }

    if (b == NULL)
      {
	b = hjoin_exch_batch_alloc (bs->qctx, rec_len);
	if (b == NULL)
	  {
	    err = ER_OUT_OF_VIRTUAL_MEMORY;
	    goto cleanup;
	  }
	w->scatter[owner] = b;
      }

    char *dst = hjoin_exch_batch_data (b) + b->used;
    ((HJOIN_REC_HDR *) dst)->hash32 = h32;
    if (tpl_size > 0)
      {
	memcpy (dst + sizeof (HJOIN_REC_HDR), w->spill_tpl_buf, tpl_size);
      }
    b->used += (UINT32) rec_len;
    b->rows++;
  }

cleanup:
  for (int i = 0; i < key_cnt; i++)
    {
      hjoin_clear_val_fast (&w->key_conv_buf[i]);
    }
  if (vals != vals_stack)
    {
      db_private_free (NULL, vals);
      db_private_free (NULL, key_ptrs);
    }
  return err;
}

/*
 * ============================================================================
 * Dedicated EXPR_CHUNK_NODE Batch Consumer for HASHBUILD_PROC
 * ============================================================================
 */

bool
hjoin_batch_build_init_map (XASL_NODE * build_xasl, HJOIN_PX_BUILD_WORKER * px_worker, EXPR_BATCH_HBUILD_MAP * map_out)
{
  HJOIN_BUILD_STATE *bs =
    (px_worker != NULL) ? px_worker->shared : ((build_xasl != NULL) ? build_xasl->proc.hashbuild.build_state : NULL);

  if (bs == NULL || bs->key_cnt <= 0 || bs->key_domains == NULL || !bs->type_list.layout_ready
      || bs->type_list.type_cnt < bs->key_cnt)
    {
      return false;
    }
  map_out->key_cnt = bs->key_cnt;
  map_out->key_domains = bs->key_domains;
  map_out->type_list = &bs->type_list;
  return true;
}

static inline int
hjoin_put_fixed_view_val (char *dst, const EXPR_BATCH_HBUILD_COL_VIEW * v, int idx)
{
  if (v->kind == EB_HBC_FIXED_I64)
    {
      int64_t iv = ((const int64_t *) v->data)[idx];
      switch (v->dbtype)
	{
	case DB_TYPE_SHORT:
	  OR_PUT_SHORT (dst, (short) iv);
	  return OR_SHORT_SIZE;
	case DB_TYPE_INTEGER:
	  OR_PUT_INT (dst, (int) iv);
	  return OR_INT_SIZE;
	case DB_TYPE_DATE:
	  {
	    DB_DATE d = (DB_DATE) iv;
	    OR_PUT_DATE (dst, &d);
	    return OR_DATE_SIZE;
	  }
	default:
	  {
	    DB_BIGINT bi = (DB_BIGINT) iv;
	    OR_PUT_BIGINT (dst, &bi);
	    return OR_BIGINT_SIZE;
	  }
	}
    }
  else
    {
      double dv = ((const double *) v->data)[idx];
      if (v->dbtype == DB_TYPE_FLOAT)
	{
	  OR_PUT_FLOAT (dst, (float) dv);
	  return OR_FLOAT_SIZE;
	}
      OR_PUT_DOUBLE (dst, dv);
      return OR_DOUBLE_SIZE;
    }
}

static inline int
hjoin_fixed_row_measure (const QFILE_TUPLE_VALUE_TYPE_LIST * tl, const EXPR_BATCH_HBUILD_COL_VIEW * views, int key_cnt,
			 int col_cnt, int no_null_size, int r, bool * has_null_out)
{
  unsigned char any_null = 0;
  for (int i = key_cnt; i < col_cnt; i++)
    {
      int idx = views[i].is_scalar ? 0 : r;
      any_null |= views[i].isnull[idx];
    }
  if (!any_null)
    {
      *has_null_out = false;
      return no_null_size;
    }

  int values_size = 0;
  for (int i = 0; i < col_cnt; i++)
    {
      int idx = views[i].is_scalar ? 0 : r;
      if (i >= key_cnt && views[i].isnull[idx])
	{
	  continue;
	}
      const QFILE_COL_LAYOUT *cl = &tl->column_layout_array[i];
      values_size = DB_ALIGN (values_size, cl->alignby) + cl->size;
    }
  *has_null_out = true;
  return qfile_tuple_size_finalize (tl, values_size, true);
}

static inline void
hjoin_fixed_row_fill (const QFILE_TUPLE_VALUE_TYPE_LIST * tl, const EXPR_BATCH_HBUILD_COL_VIEW * views,
		      const int *no_null_off, int key_cnt, int col_cnt, int r, char *out, int tpl_size, bool has_null)
{
  if (!has_null)
    {
      QFILE_PUT_TUPLE_LENGTH (out, tpl_size, false);
#if !defined (NDEBUG)
      memset (out + QFILE_TUPLE_LENGTH_OFFSET + 4, 0, (size_t) (tpl_size - 4));
#endif
      for (int i = 0; i < col_cnt; i++)
	{
	  int idx = views[i].is_scalar ? 0 : r;
	  (void) hjoin_put_fixed_view_val (out + no_null_off[i], &views[i], idx);
	}
      return;
    }

  QFILE_PUT_TUPLE_LENGTH (out, tpl_size, true);
  int off = tl->data_offset[1];
#if !defined (NDEBUG)
  memset (out + QFILE_TUPLE_LENGTH_OFFSET + 4, 0, (size_t) (off - 4));
#endif
  unsigned char *bm = (unsigned char *) out + tl->hdr_size;
  memset (bm, 0, tl->bitmap_size);

  for (int i = 0; i < col_cnt; i++)
    {
      int idx = views[i].is_scalar ? 0 : r;
      if (i >= key_cnt && views[i].isnull[idx])
	{
	  continue;
	}
      QFILE_BITMAP_SET_BOUND (bm, i);
      const QFILE_COL_LAYOUT *cl = &tl->column_layout_array[i];
      int aligned_off = DB_ALIGN (off, cl->alignby);
#if !defined (NDEBUG)
      memset (out + off, 0, (size_t) (aligned_off - off));
#endif
      off = aligned_off;
      off += hjoin_put_fixed_view_val (out + off, &views[i], idx);
    }

  assert ((int) DB_ALIGN (off, QFILE_TUPLE_ALIGNMENT) == tpl_size);
#if !defined (NDEBUG)
  memset (out + off, 0, (size_t) (tpl_size - off));
#endif
}

static inline int
hjoin_vec_row_measure (const EXPR_BATCH_PLAN * plan, const EXPR_BATCH * batch, const QFILE_TUPLE_VALUE_TYPE_LIST * tl,
		       const EXPR_BATCH_HBUILD_COL_VIEW * views, int key_cnt, int col_cnt, int r, DB_VALUE * var_vals,
		       int *var_lens, bool * has_null_out)
{
  int values_size = 0;
  bool hn = false;

  for (int i = 0; i < col_cnt; i++)
    {
      const QFILE_COL_LAYOUT *cl = &tl->column_layout_array[i];
      if (views[i].kind != EB_HBC_VAR_PACK)
	{
	  int idx = views[i].is_scalar ? 0 : r;
	  if (i >= key_cnt && views[i].isnull[idx])
	    {
	      hn = true;
	      continue;
	    }
	  values_size = DB_ALIGN (values_size, cl->alignby) + cl->size;
	}
      else
	{
	  /* the previous row's value may own the compressed copy qfile_tuple_size_add_value () attached to it */
	  if (TP_IS_CHAR_TYPE (DB_VALUE_DOMAIN_TYPE (&var_vals[i])) && var_vals[i].data.ch.info.compressed_need_clear)
	    {
	      pr_clear_compressed_string (&var_vals[i]);
	    }
	  bool bound = expr_batch_hbuild_pack_col (plan, batch, i, r, &var_vals[i]);
	  assert (!var_vals[i].need_clear);
	  if (!bound)
	    {
	      hn = true;
	      var_lens[i] = 0;
	      continue;
	    }
	  values_size = qfile_tuple_size_add_value (cl, &var_vals[i], &var_lens[i], values_size, &hn);
	  if (values_size < 0)
	    {
	      return ER_FAILED;
	    }
	}
    }

  *has_null_out = hn;
  return qfile_tuple_size_finalize (tl, values_size, hn);
}

static inline int
hjoin_vec_row_fill (const QFILE_TUPLE_VALUE_TYPE_LIST * tl, const EXPR_BATCH_HBUILD_COL_VIEW * views, int key_cnt,
		    int col_cnt, int r, const DB_VALUE * var_vals, const int *var_lens, char *out, int tpl_size,
		    bool has_null)
{
  QFILE_PUT_TUPLE_LENGTH (out, tpl_size, has_null);
  int off = tl->data_offset[has_null ? 1 : 0];
#if !defined (NDEBUG)
  memset (out + QFILE_TUPLE_LENGTH_OFFSET + 4, 0, (size_t) (off - 4));
#endif
  unsigned char *bm = NULL;
  if (has_null)
    {
      bm = (unsigned char *) out + tl->hdr_size;
      memset (bm, 0, tl->bitmap_size);
    }

  for (int i = 0; i < col_cnt; i++)
    {
      const QFILE_COL_LAYOUT *cl = &tl->column_layout_array[i];
      if (views[i].kind != EB_HBC_VAR_PACK)
	{
	  int idx = views[i].is_scalar ? 0 : r;
	  if (i >= key_cnt && views[i].isnull[idx])
	    {
	      assert (has_null);
	      continue;
	    }
	  if (bm != NULL)
	    {
	      QFILE_BITMAP_SET_BOUND (bm, i);
	    }
	  int aligned_off = DB_ALIGN (off, cl->alignby);
#if !defined (NDEBUG)
	  memset (out + off, 0, (size_t) (aligned_off - off));
#endif
	  off = aligned_off;
	  off += hjoin_put_fixed_view_val (out + off, &views[i], idx);
	}
      else
	{
	  if (qfile_col_stores_null (cl, &var_vals[i]))
	    {
	      assert (has_null);
	      continue;
	    }
	  if (bm != NULL)
	    {
	      QFILE_BITMAP_SET_BOUND (bm, i);
	    }
	  QFILE_TUPLE_COL_SRC src;
	  src.val = &var_vals[i];
	  src.data = NULL;
	  src.len = var_lens[i];
	  src.is_null = false;
#if !defined (NDEBUG)
	  qfile_tuple_check_col_type (tl, i, &var_vals[i]);
#endif
	  int aligned_off = DB_ALIGN (off, cl->alignby);
#if !defined (NDEBUG)
	  memset (out + off, 0, (size_t) (aligned_off - off));
#endif
	  off = aligned_off;
	  int w = qfile_tuple_put_value (out + off, cl, &src, qfile_value_pr_type (&var_vals[i]));
	  if (w < 0)
	    {
	      return ER_FAILED;
	    }
	  off += w;
	}
    }

  assert ((int) DB_ALIGN (off, QFILE_TUPLE_ALIGNMENT) == tpl_size);
#if !defined (NDEBUG)
  memset (out + off, 0, (size_t) (tpl_size - off));
#endif
  return NO_ERROR;
}

static inline int
hjoin_ensure_tpl_buf (workmem_query_ctx_t * qctx, char **buf_p, size_t * cap_p, int needed)
{
  return hjoin_qctx_grow_scratch (qctx, buf_p, cap_p, (size_t) needed);
}

static inline int
hjoin_px_scatter_reserve (THREAD_ENTRY * thread_p, HJOIN_PX_BUILD_WORKER * w, HJOIN_BUILD_STATE * bs, int owner,
			  size_t rec_len, HJOIN_EXCH_BATCH ** b_out)
{
  HJOIN_EXCH_BATCH *b = w->scatter[owner];
  if (b != NULL && (size_t) b->used + rec_len > (size_t) b->cap)
    {
      hjoin_build_lane_push_batch (&bs->lanes[owner], b);
      w->scatter[owner] = NULL;
      b = NULL;

      int err = hjoin_build_lane_drain_inbox (thread_p, bs, &bs->lanes[w->my_lane], false);
      if (err == NO_ERROR && owner != w->my_lane)
	{
	  err = hjoin_build_lane_drain_inbox (thread_p, bs, &bs->lanes[owner], false);
	}
      if (err != NO_ERROR)
	{
	  return err;
	}
    }
  if (b == NULL)
    {
      b = hjoin_exch_batch_alloc (bs->qctx, rec_len);
      if (b == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      w->scatter[owner] = b;
    }
  *b_out = b;
  return NO_ERROR;
}

int
hjoin_batch_build_consume (THREAD_ENTRY * thread_p, EXPR_CHUNK_NODE * node, EXPR_BATCH_PLAN * plan, EXPR_BATCH * batch)
{
  HJOIN_BATCH_BUILD_STATE *st = (HJOIN_BATCH_BUILD_STATE *) node->state;
  HJOIN_PX_BUILD_WORKER *w = st->px_worker;
  HJOIN_BUILD_STATE *bs = (w != NULL) ? w->shared : st->build_xasl->proc.hashbuild.build_state;

  if (bs == NULL || !expr_batch_hbuild_direct (plan) || expr_batch_hbuild_col_count (plan) != bs->col_cnt)
    {
      EXPR_CHUNK_NODE fb_node = *node;
      fb_node.state = st->fallback;
      return scan_batch_project_consume (thread_p, &fb_node, plan, batch);
    }

  if (batch->n_sel == 0)
    {
      return NO_ERROR;
    }

  if (w != NULL && unlikely (bs->px_lane_err.load (std::memory_order_acquire) != NO_ERROR))
    {
      return bs->px_lane_err.load (std::memory_order_acquire);
    }

  const int n_sel = batch->n_sel;
  const int key_cnt = bs->key_cnt;
  const int col_cnt = bs->col_cnt;
  const bool all_fixed = expr_batch_hbuild_all_fixed (plan);

  int kept_rows_stack[512];
  UINT32 kept_h32_stack[512];
  int *kept_rows = kept_rows_stack;
  UINT32 *kept_h32 = kept_h32_stack;

  EXPR_BATCH_HBUILD_COL_VIEW views_stack[HJOIN_STACK_COLS];
  int no_null_off_stack[HJOIN_STACK_COLS];
  DB_VALUE var_vals_stack[HJOIN_STACK_COLS];
  int var_lens_stack[HJOIN_STACK_COLS];
  EXPR_BATCH_HBUILD_COL_VIEW *views = views_stack;
  int *no_null_off = no_null_off_stack;
  DB_VALUE *var_vals = var_vals_stack;
  int *var_lens = var_lens_stack;
  int n_var_vals = 0;
  int n_kept = 0;
  int n_null = 0;
  int no_null_size = 0;
  int err = NO_ERROR;

  if (n_sel > 512)
    {
      kept_rows = (int *) db_private_alloc (NULL, sizeof (int) * n_sel);
      kept_h32 = (UINT32 *) db_private_alloc (NULL, sizeof (UINT32) * n_sel);
      if (kept_rows == NULL || kept_h32 == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  (sizeof (int) + sizeof (UINT32)) * n_sel);
	  err = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto cleanup;
	}
    }

  /* Phase 1: atomic read-only vectorized key NULL filter + hash + EB_STR decompression check. */
  err = expr_batch_hbuild_hash_chunk (plan, batch, kept_rows, kept_h32, &n_kept, &n_null);
  if (err != NO_ERROR)
    {
      goto cleanup;
    }

  if (w != NULL)
    {
      w->local_null_rows += (UINT64) n_null;
    }
  else
    {
      bs->null_key_rows += (UINT64) n_null;
    }
  if (n_kept == 0)
    {
      goto cleanup;
    }

  if (col_cnt > HJOIN_STACK_COLS)
    {
      views = (EXPR_BATCH_HBUILD_COL_VIEW *) db_private_alloc (NULL, sizeof (EXPR_BATCH_HBUILD_COL_VIEW) * col_cnt);
      no_null_off = all_fixed ? (int *) db_private_alloc (NULL, sizeof (int) * col_cnt) : NULL;
      var_vals = (!all_fixed) ? (DB_VALUE *) db_private_alloc (NULL, sizeof (DB_VALUE) * col_cnt) : NULL;
      var_lens = (!all_fixed) ? (int *) db_private_alloc (NULL, sizeof (int) * col_cnt) : NULL;
      if (views == NULL || (all_fixed && no_null_off == NULL) || (!all_fixed && (var_vals == NULL || var_lens == NULL)))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  sizeof (EXPR_BATCH_HBUILD_COL_VIEW) * col_cnt);
	  err = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto cleanup;
	}
    }
  if (!all_fixed)
    {
      for (int i = 0; i < col_cnt; i++)
	{
	  db_make_null (&var_vals[i]);
	}
      n_var_vals = col_cnt;
    }

  expr_batch_hbuild_col_views (plan, views, col_cnt);

  if (all_fixed)
    {
      int off = bs->type_list.data_offset[0];
      for (int i = 0; i < col_cnt; i++)
	{
	  const QFILE_COL_LAYOUT *cl = &bs->type_list.column_layout_array[i];
	  off = DB_ALIGN (off, cl->alignby);
	  no_null_off[i] = off;
	  off += cl->size;
	}
      no_null_size = DB_ALIGN (off, QFILE_TUPLE_ALIGNMENT);
    }

  /* Phase 2: commit directly into parallel scatter buffers or serial retain arena / lane ingest. */
  if (w != NULL)
    {
      w->local_rows += (UINT64) n_kept;
      if (w->w_rtf != NULL)
	{
	  UINT64 *words = w->w_rtf->words;
	  const UINT64 wmask = w->w_rtf->word_mask;
	  for (int m = 0; m < n_kept; m++)
	    {
	      UINT64 h64 = hjoin_mix64 (kept_h32[m]);
	      UINT64 widx = (h64 >> 6) & wmask;
	      words[widx] |= (1ULL << (h64 & 63)) | (1ULL << ((h64 >> 26) & 63));
	    }
	  w->w_rtf->n_keys += (UINT64) n_kept;
	}

      const int num_lanes = w->num_lanes;
      const int lane_mask = num_lanes - 1;
      const int num_parts = bs->num_parts;

      if (all_fixed)
	{
	  for (int m = 0; m < n_kept; m++)
	    {
	      int r = kept_rows[m];
	      UINT32 h32 = kept_h32[m];
	      UINT64 h64 = hjoin_mix64 (h32);
	      bool has_null = false;
	      int tpl_size = hjoin_fixed_row_measure (&bs->type_list, views, key_cnt, col_cnt, no_null_size, r,
						      &has_null);
	      size_t rec_len = hjoin_rec_total_bytes ((UINT32) tpl_size);
	      int owner = (num_lanes > 1) ? (hjoin_part_of_hash (h64, num_parts) & lane_mask) : 0;

	      HJOIN_EXCH_BATCH *b = NULL;
	      err = hjoin_px_scatter_reserve (thread_p, w, bs, owner, rec_len, &b);
	      if (err != NO_ERROR)
		{
		  goto cleanup;
		}
	      char *dst = hjoin_exch_batch_data (b) + b->used;
	      ((HJOIN_REC_HDR *) dst)->hash32 = h32;
	      hjoin_fixed_row_fill (&bs->type_list, views, no_null_off, key_cnt, col_cnt, r,
				    dst + sizeof (HJOIN_REC_HDR), tpl_size, has_null);
	      b->used += (UINT32) rec_len;
	      b->rows++;
	    }
	}
      else
	{
	  for (int m = 0; m < n_kept; m++)
	    {
	      int r = kept_rows[m];
	      UINT32 h32 = kept_h32[m];
	      UINT64 h64 = hjoin_mix64 (h32);
	      bool has_null = false;
	      int tpl_size = hjoin_vec_row_measure (plan, batch, &bs->type_list, views, key_cnt, col_cnt, r, var_vals,
						    var_lens, &has_null);
	      if (tpl_size < 0)
		{
		  err = ER_FAILED;
		  goto cleanup;
		}
	      size_t rec_len = hjoin_rec_total_bytes ((UINT32) tpl_size);
	      int owner = (num_lanes > 1) ? (hjoin_part_of_hash (h64, num_parts) & lane_mask) : 0;

	      HJOIN_EXCH_BATCH *b = NULL;
	      err = hjoin_px_scatter_reserve (thread_p, w, bs, owner, rec_len, &b);
	      if (err != NO_ERROR)
		{
		  goto cleanup;
		}
	      char *dst = hjoin_exch_batch_data (b) + b->used;
	      ((HJOIN_REC_HDR *) dst)->hash32 = h32;
	      err = hjoin_vec_row_fill (&bs->type_list, views, key_cnt, col_cnt, r, var_vals, var_lens,
					dst + sizeof (HJOIN_REC_HDR), tpl_size, has_null);
	      if (err != NO_ERROR)
		{
		  goto cleanup;
		}
	      b->used += (UINT32) rec_len;
	      b->rows++;
	    }
	}
    }
  else
    {
      const bool is_serial = (bs->num_lanes == 1);
      hjoin_build_lane *lane0 = &bs->lanes[0];

      for (int m = 0; m < n_kept; m++)
	{
	  int r = kept_rows[m];
	  UINT32 h32 = kept_h32[m];
	  UINT64 h64 = hjoin_mix64 (h32);
	  bool has_null = false;
	  int tpl_size;

	  if (all_fixed)
	    {
	      tpl_size = hjoin_fixed_row_measure (&bs->type_list, views, key_cnt, col_cnt, no_null_size, r, &has_null);
	    }
	  else
	    {
	      tpl_size = hjoin_vec_row_measure (plan, batch, &bs->type_list, views, key_cnt, col_cnt, r, var_vals,
						var_lens, &has_null);
	      if (tpl_size < 0)
		{
		  err = ER_FAILED;
		  goto cleanup;
		}
	    }

	  size_t rec_len = hjoin_rec_total_bytes ((UINT32) tpl_size);
	  if (is_serial && lane0->in_retain && lane0->lane_mem_limit > 0)
	    {
	      hjoin_lane_check_wm_grant (bs, lane0);
	    }
	  if (is_serial && !bs->dedup_keys && lane0->in_retain
	      && (lane0->lane_mem_limit == 0
		  || (UINT64) lane0->retain_bytes + (UINT64) rec_len + (lane0->retain_rows + 1ULL) * 16ULL
		  <= lane0->lane_mem_limit))
	    {
	      HJOIN_REC_HDR *rec =
		(HJOIN_REC_HDR *) hjoin_arena_alloc_rec (bs->qctx, &lane0->retain_chunks, &lane0->next_retain_cap,
							 &lane0->retain_bytes, rec_len);
	      if (rec == NULL)
		{
		  err = ER_OUT_OF_VIRTUAL_MEMORY;
		  goto cleanup;
		}
	      rec->hash32 = h32;
	      if (all_fixed)
		{
		  hjoin_fixed_row_fill (&bs->type_list, views, no_null_off, key_cnt, col_cnt, r, hjoin_rec_tuple (rec),
					tpl_size, has_null);
		}
	      else
		{
		  err = hjoin_vec_row_fill (&bs->type_list, views, key_cnt, col_cnt, r, var_vals, var_lens,
					    hjoin_rec_tuple (rec), tpl_size, has_null);
		  if (err != NO_ERROR)
		    {
		      goto cleanup;
		    }
		}
	      lane0->retain_rows++;
	      lane0->total_rows++;
	      if (unlikely (bs->rtf_live_during_spill && bs->rtf != NULL))
		{
		  if (lane0->total_rows > HJOIN_RTF_MAX_BUILD_KEYS)
		    {
		      hjoin_rtf_destroy (bs->rtf);
		      bs->rtf = NULL;
		      bs->rtf_live_during_spill = false;
		      bs->px_rtf_aborted = true;
		    }
		  else
		    {
		      hjoin_rtf_insert_hash64 (bs->rtf, h64);
		      bs->rtf->n_keys++;
		    }
		}
	      continue;
	    }

	  err = hjoin_ensure_tpl_buf (bs->qctx, &bs->tpl_buf, &bs->tpl_cap, tpl_size);
	  if (err != NO_ERROR)
	    {
	      goto cleanup;
	    }
	  if (all_fixed)
	    {
	      hjoin_fixed_row_fill (&bs->type_list, views, no_null_off, key_cnt, col_cnt, r, bs->tpl_buf, tpl_size,
				    has_null);
	    }
	  else
	    {
	      err = hjoin_vec_row_fill (&bs->type_list, views, key_cnt, col_cnt, r, var_vals, var_lens, bs->tpl_buf,
					tpl_size, has_null);
	      if (err != NO_ERROR)
		{
		  goto cleanup;
		}
	    }

	  int lane_idx = (bs->lane_bits > 0) ? (hjoin_part_of_hash (h64, bs->num_parts) & (bs->num_lanes - 1)) : 0;
	  err = hjoin_build_lane_ingest_rec (thread_p, bs, &bs->lanes[lane_idx], h32, h64, bs->tpl_buf,
					     (UINT32) tpl_size, is_serial, false);
	  if (err != NO_ERROR)
	    {
	      goto cleanup;
	    }
	  if (!is_serial && bs->rtf_live_during_spill && bs->rtf != NULL)
	    {
	      UINT64 sum_rows = 0;
	      for (int l = 0; l < bs->num_lanes; l++)
		{
		  sum_rows += bs->lanes[l].total_rows;
		}
	      if (sum_rows > HJOIN_RTF_MAX_BUILD_KEYS)
		{
		  hjoin_rtf_destroy (bs->rtf);
		  bs->rtf = NULL;
		  bs->rtf_live_during_spill = false;
		  bs->px_rtf_aborted = true;
		}
	      else
		{
		  hjoin_rtf_insert_hash64 (bs->rtf, h64);
		  bs->rtf->n_keys++;
		}
	    }
	}
    }

cleanup:
  if (kept_rows != kept_rows_stack)
    {
      db_private_free (NULL, kept_rows);
    }
  if (kept_h32 != kept_h32_stack)
    {
      db_private_free (NULL, kept_h32);
    }
  if (views != views_stack)
    {
      db_private_free (NULL, views);
    }
  if (no_null_off != no_null_off_stack)
    {
      db_private_free (NULL, no_null_off);
    }
  for (int i = 0; i < n_var_vals; i++)
    {
      pr_clear_compressed_string (&var_vals[i]);
    }
  if (var_vals != var_vals_stack)
    {
      db_private_free (NULL, var_vals);
    }
  if (var_lens != var_lens_stack)
    {
      db_private_free (NULL, var_lens);
    }
  return err;
}

int
hjoin_px_build_worker_finish (THREAD_ENTRY * thread_p, HJOIN_PX_BUILD_WORKER * w, bool has_error)
{
  if (w == NULL || w->finished)
    {
      return NO_ERROR;
    }
  w->finished = true;

  int err = NO_ERROR;
  HJOIN_BUILD_STATE *bs = w->shared;
  if (w->scatter != NULL)
    {
      for (int l = 0; l < w->num_lanes; l++)
	{
	  HJOIN_EXCH_BATCH *b = w->scatter[l];
	  w->scatter[l] = NULL;
	  if (b == NULL)
	    {
	      continue;
	    }
	  if (!has_error && b->used > 0 && bs->px_lane_err.load (std::memory_order_acquire) == NO_ERROR)
	    {
	      hjoin_build_lane_push_batch (&bs->lanes[l], b);
	    }
	  else
	    {
	      hjoin_exch_batch_free (b);
	    }
	}
    }

  if (!has_error && bs->px_lane_err.load (std::memory_order_acquire) == NO_ERROR)
    {
      err = hjoin_build_lane_drain_inbox (thread_p, bs, &bs->lanes[w->my_lane], true);
    }

  hjoin_qctx_free (w->shared->qctx, w->spill_tpl_buf);
  w->spill_tpl_buf = NULL;
  w->spill_tpl_cap = 0;
  if (w->key_conv_buf != NULL)
    {
      for (int i = 0; i < w->key_cnt; i++)
	{
	  pr_clear_value (&w->key_conv_buf[i]);
	}
      hjoin_qctx_free (w->shared->qctx, w->key_conv_buf);
      w->key_conv_buf = NULL;
    }
  return err;
}

void
hjoin_px_build_workers_destroy (THREAD_ENTRY * thread_p, HJOIN_PX_BUILD_WORKER ** workers, int n_workers)
{
  (void) thread_p;
  if (workers == NULL)
    {
      return;
    }
  for (int i = 0; i < n_workers; i++)
    {
      HJOIN_PX_BUILD_WORKER *w = workers[i];
      if (w == NULL)
	{
	  continue;
	}
      workmem_query_ctx_t *qctx = w->qctx;
      if (w->scatter != NULL)
	{
	  for (int l = 0; l < w->num_lanes; l++)
	    {
	      hjoin_exch_batch_free (w->scatter[l]);
	      w->scatter[l] = NULL;
	    }
	  hjoin_qctx_free (qctx, w->scatter);
	  w->scatter = NULL;
	}
      hjoin_rtf_destroy (w->w_rtf);
      w->w_rtf = NULL;
      hjoin_qctx_free (qctx, w->spill_tpl_buf);
      w->spill_tpl_buf = NULL;
      if (w->key_conv_buf != NULL)
	{
	  for (int k = 0; k < w->key_cnt; k++)
	    {
	      pr_clear_value (&w->key_conv_buf[k]);
	    }
	  hjoin_qctx_free (qctx, w->key_conv_buf);
	  w->key_conv_buf = NULL;
	}
      hjoin_qctx_free (qctx, w);
      workers[i] = NULL;
    }
}

static int
hjoin_px_build_sweep_inboxes (THREAD_ENTRY * thread_p, HJOIN_BUILD_STATE * bs, HJOIN_PX_BUILD_WORKER ** workers,
			      int n_workers, bool merge_rtf_append)
{
  /* Flush any scatter buffers not yet pushed and sweep all lane inboxes. */
  for (int wi = 0; wi < n_workers; wi++)
    {
      HJOIN_PX_BUILD_WORKER *w = workers[wi];
      if (w == NULL)
	{
	  continue;
	}
      bs->null_key_rows += w->local_null_rows;
      if (w->scatter != NULL)
	{
	  for (int l = 0; l < w->num_lanes; l++)
	    {
	      if (w->scatter[l] != NULL)
		{
		  if (w->scatter[l]->used > 0)
		    {
		      hjoin_build_lane_push_batch (&bs->lanes[l], w->scatter[l]);
		    }
		  else
		    {
		      hjoin_exch_batch_free (w->scatter[l]);
		    }
		  w->scatter[l] = NULL;
		}
	    }
	}
    }

  int lane_err = bs->px_lane_err.load (std::memory_order_acquire);
  if (lane_err != NO_ERROR)
    {
      hjoin_ensure_leader_err (lane_err);
      return lane_err;
    }

  for (int l = 0; l < bs->num_lanes; l++)
    {
      int derr = hjoin_build_lane_drain_inbox (thread_p, bs, &bs->lanes[l], true);
      if (derr != NO_ERROR)
	{
	  return derr;
	}
    }

  UINT64 sum_rows = 0;
  for (int l = 0; l < bs->num_lanes; l++)
    {
      sum_rows += bs->lanes[l].total_rows;
    }

  if (merge_rtf_append)
    {
      if (bs->rtf != NULL)
	{
	  bool mergeable = (sum_rows <= HJOIN_RTF_MAX_BUILD_KEYS);
	  for (int wi = 0; wi < n_workers && mergeable; wi++)
	    {
	      HJOIN_PX_BUILD_WORKER *w = workers[wi];
	      if (w != NULL && w->local_rows > 0 && (w->w_rtf == NULL || w->w_rtf->word_mask != bs->rtf->word_mask))
		{
		  mergeable = false;
		}
	    }
	  if (mergeable)
	    {
	      size_t nw = (size_t) (bs->rtf->word_mask + 1);
	      for (int wi = 0; wi < n_workers; wi++)
		{
		  HJOIN_PX_BUILD_WORKER *w = workers[wi];
		  if (w == NULL || w->w_rtf == NULL || w->local_rows == 0)
		    {
		      continue;
		    }
		  for (size_t i = 0; i < nw; i++)
		    {
		      bs->rtf->words[i] |= w->w_rtf->words[i];
		    }
		  bs->rtf->n_keys += w->w_rtf->n_keys;
		}
	    }
	  else
	    {
	      hjoin_rtf_destroy (bs->rtf);
	      bs->rtf = NULL;
	      bs->rtf_live_during_spill = false;
	      bs->px_rtf_aborted = true;
	    }
	}
    }
  else
    {
      bool all_have_rtf = bs->want_rtf;
      for (int wi = 0; wi < n_workers; wi++)
	{
	  HJOIN_PX_BUILD_WORKER *w = workers[wi];
	  if (w != NULL && w->w_rtf == NULL && w->local_rows > 0)
	    {
	      all_have_rtf = false;
	    }
	}
      if (all_have_rtf && sum_rows > 0 && sum_rows <= HJOIN_RTF_MAX_BUILD_KEYS)
	{
	  for (int wi = 0; wi < n_workers; wi++)
	    {
	      HJOIN_PX_BUILD_WORKER *w = workers[wi];
	      if (w == NULL || w->w_rtf == NULL)
		{
		  continue;
		}
	      if (bs->rtf == NULL)
		{
		  bs->rtf = w->w_rtf;
		  w->w_rtf = NULL;
		}
	      else
		{
		  assert (bs->rtf->word_mask == w->w_rtf->word_mask);
		  size_t nw = (size_t) (bs->rtf->word_mask + 1);
		  for (size_t i = 0; i < nw; i++)
		    {
		      bs->rtf->words[i] |= w->w_rtf->words[i];
		    }
		  bs->rtf->n_keys += w->w_rtf->n_keys;
		  hjoin_rtf_destroy (w->w_rtf);
		  w->w_rtf = NULL;
		}
	    }
	  if (bs->rtf != NULL)
	    {
	      bs->rtf_live_during_spill = true;
	    }
	}
      else
	{
	  if (!all_have_rtf || sum_rows > HJOIN_RTF_MAX_BUILD_KEYS)
	    {
	      bs->px_rtf_aborted = true;
	    }
	  hjoin_rtf_destroy (bs->rtf);
	  bs->rtf = NULL;
	}
    }

  return NO_ERROR;
}

int
hjoin_px_build_leader_finalize (THREAD_ENTRY * thread_p, XASL_NODE * orig_build_xasl, HJOIN_PX_BUILD_WORKER ** workers,
				int n_workers, void *px_worker_manager_p)
{
  HASHBUILD_PROC_NODE *node = &orig_build_xasl->proc.hashbuild;
  HJOIN_BUILD_STATE *bs = node->build_state;
  assert (bs != NULL);

  bs->px_num_threads = (UINT32) MAX (n_workers, 1);

  int err = hjoin_px_build_sweep_inboxes (thread_p, bs, workers, n_workers, false);
  if (err != NO_ERROR)
    {
      return err;
    }

  bs->px_finalized = true;
  if (!bs->has_nested_probe)
    {
      err = hjoin_build_finalize_ht0 (thread_p, bs, px_worker_manager_p);
    }
  return err;
}

int
hjoin_px_build_leader_append (THREAD_ENTRY * thread_p, XASL_NODE * orig_build_xasl, HJOIN_PX_BUILD_WORKER ** workers,
			      int n_workers)
{
  HJOIN_BUILD_STATE *bs = orig_build_xasl->proc.hashbuild.build_state;
  assert (bs != NULL && !bs->finalized);
  return hjoin_px_build_sweep_inboxes (thread_p, bs, workers, n_workers, true);
}

/*
 * ============================================================================
 * Upstream Tuple Snapshot Helpers (shared by Phase 2 spill & probe exchange)
 * ============================================================================
 */

static void
hjoin_upstream_clear (HJOIN_UPSTREAM_TUPLE * up)
{
  if (up == NULL)
    {
      return;
    }
  hjoin_qctx_free (up->qctx, up->vals);
  up->vals = NULL;
  hjoin_qctx_free (up->qctx, up->doms);
  up->doms = NULL;
  hjoin_qctx_free (up->qctx, up->pack_buf);
  up->pack_buf = NULL;
  up->pack_cap = 0;
  up->val_cnt = 0;
  shmem_free_and_init (up->type_list.domp);
  memset (&up->type_list, 0, sizeof (up->type_list));
  up->type_ready = false;
}

static int
hjoin_upstream_init (workmem_query_ctx_t * qctx, XASL_NODE * root_xasl, XASL_NODE * stop_xasl,
		     HJOIN_UPSTREAM_TUPLE * up)
{
  memset (up, 0, sizeof (*up));
  up->qctx = qctx;

  int cnt = 0;
  for (XASL_NODE * x = root_xasl; x != NULL && x != stop_xasl; x = x->scan_ptr)
    {
      if (x->val_list != NULL)
	{
	  cnt += x->val_list->val_cnt;
	}
      for (XASL_NODE * fp = x->fptr_list; fp != NULL; fp = fp->next)
	{
	  if (fp->val_list != NULL)
	    {
	      cnt += fp->val_list->val_cnt;
	    }
	}
    }

  up->val_cnt = cnt;
  if (cnt == 0)
    {
      return NO_ERROR;
    }

  up->vals =
    (DB_VALUE **) hjoin_qctx_alloc_for (up->qctx, sizeof (DB_VALUE *) * cnt, "values a hash join tuple is unpacked to");
  up->doms =
    (TP_DOMAIN **) hjoin_qctx_alloc_for (up->qctx, sizeof (TP_DOMAIN *) * cnt,
					 "domains a hash join tuple is unpacked with");
  if (up->vals == NULL || up->doms == NULL)
    {
      hjoin_upstream_clear (up);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE *) * cnt);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  int i = 0;
  for (XASL_NODE * x = root_xasl; x != NULL && x != stop_xasl; x = x->scan_ptr)
    {
      if (x->val_list != NULL)
	{
	  for (QPROC_DB_VALUE_LIST vp = x->val_list->valp; vp != NULL && i < cnt; vp = vp->next, i++)
	    {
	      up->vals[i] = vp->val;
	      up->doms[i] = (vp->dom != NULL) ? (TP_DOMAIN *) domain_key_value_domain (vp->dom)
		: tp_domain_resolve_default (DB_TYPE_VARIABLE);
	    }
	}
      for (XASL_NODE * fp = x->fptr_list; fp != NULL; fp = fp->next)
	{
	  if (fp->val_list != NULL)
	    {
	      for (QPROC_DB_VALUE_LIST vp = fp->val_list->valp; vp != NULL && i < cnt; vp = vp->next, i++)
		{
		  up->vals[i] = vp->val;
		  up->doms[i] = (vp->dom != NULL) ? (TP_DOMAIN *) domain_key_value_domain (vp->dom)
		    : tp_domain_resolve_default (DB_TYPE_VARIABLE);
		}
	    }
	}
    }

  return NO_ERROR;
}

static int
hjoin_upstream_ensure_layout (HJOIN_UPSTREAM_TUPLE * up)
{
  if (up->type_ready)
    {
      return NO_ERROR;
    }

  int err = qfile_type_list_alloc (&up->type_list, up->val_cnt, QFILE_TUPLE_HDR_SIZE_FORWARD);
  if (err != NO_ERROR)
    {
      return err;
    }
  for (int i = 0; i < up->val_cnt; i++)
    {
      /* Use only compile-time slot domains (falling back to DB_TYPE_VARIABLE) so leader and parallel workers
       * always construct identical tuple column_layout_array descriptors regardless of first-row NULL values. */
      TP_DOMAIN *d = up->doms[i];
      up->type_list.domp[i] = (d != NULL) ? d : tp_domain_resolve_default (DB_TYPE_VARIABLE);
    }
  qfile_set_layout (&up->type_list);
  up->type_ready = true;
  return NO_ERROR;
}

static int
hjoin_upstream_pack (HJOIN_UPSTREAM_TUPLE * up, UINT32 * out_size)
{
  int err = hjoin_upstream_ensure_layout (up);
  if (err != NO_ERROR)
    {
      return err;
    }
  return hjoin_pack_values_to_buf (up->qctx, &up->type_list, up->vals, up->val_cnt, &up->pack_buf, &up->pack_cap,
				   out_size);
}

static int
hjoin_upstream_restore (THREAD_ENTRY * thread_p, const HJOIN_UPSTREAM_TUPLE * up, XASL_NODE * root_xasl,
			XASL_NODE * stop_xasl, QFILE_TUPLE_RECORD * p_rec, XASL_STATE * xasl_state)
{
  const QFILE_TUPLE_VALUE_TYPE_LIST *tl = p_rec->type_list;

  for (int i = 0; i < up->val_cnt; i++)
    {
      bool is_null = false;
      bool need_copy = (tl->column_layout_array[i].kind != QFILE_COL_FIXED);
      pr_clear_value (up->vals[i]);
      int rc = qfile_slot_read_column_value (p_rec, i, tl->domp[i], up->vals[i], need_copy, &is_null);
      if (rc != NO_ERROR)
	{
	  return rc;
	}
      if (is_null)
	{
	  db_make_null (up->vals[i]);
	}
    }

  /* Re-execute any correlated subqueries attached to upstream stages [root_xasl .. stop_xasl). */
  for (XASL_NODE * x = root_xasl; x != NULL && x != stop_xasl; x = x->scan_ptr)
    {
      if (x->dptr_list != NULL && qexec_execute_dptr_list (thread_p, x->dptr_list, xasl_state, true) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
  return NO_ERROR;
}

/*
 * ============================================================================
 * TARGET_HASH_PROBE Lifecycle, Co-operative Probe Spill & Streaming State Machine
 * ============================================================================
 */

static void
hjoin_probe_exch_destroy (THREAD_ENTRY * thread_p, hjoin_probe_exch * exch)
{
  if (exch == NULL)
    {
      return;
    }
  workmem_query_ctx_t *qctx = exch->qctx;

  if (exch->lanes != NULL)
    {
      for (int l = 0; l < exch->num_lanes; l++)
	{
	  if (exch->lanes[l].store_inited)
	    {
	      hjoin_spill_store_destroy (thread_p, &exch->lanes[l].store);
	      exch->lanes[l].store_inited = false;
	    }
	  hjoin_free_batches (exch->lanes[l].inbox_head);
	  exch->lanes[l].inbox_head = NULL;
	  exch->lanes[l].inbox_tail = NULL;
	}
      hjoin_qctx_delete_array (qctx, exch->lanes);
      exch->lanes = NULL;
    }
  hjoin_qctx_delete (qctx, exch);
}

static void
hjoin_probe_exch_push_batch (hjoin_probe_exch_lane * lane, HJOIN_EXCH_BATCH * batch)
{
  batch->next = NULL;
/* *INDENT-OFF* */
  std::lock_guard<std::mutex> lk (lane->inbox_mu);
/* *INDENT-ON* */
  if (lane->inbox_tail != NULL)
    {
      lane->inbox_tail->next = batch;
      lane->inbox_tail = batch;
    }
  else
    {
      lane->inbox_head = batch;
      lane->inbox_tail = batch;
    }
}

static int
hjoin_probe_exch_drain_lane (THREAD_ENTRY * thread_p, hjoin_probe_exch * exch, hjoin_probe_exch_lane * lane,
			     bool blocking, bool capture_err_msg)
{
  WORKMEM_PAY_GROWTH_DEBT (thread_p);	/* as hjoin_build_lane_drain_inbox () */
/* *INDENT-OFF* */
  std::unique_lock<std::mutex> owner_lk (lane->owner_mu, std::defer_lock);
  if (blocking)
    {
      owner_lk.lock ();
    }
  else if (!owner_lk.try_lock ())
    {
      return NO_ERROR;
    }

  int err = NO_ERROR;
  for (;;)
    {
      HJOIN_EXCH_BATCH *head = NULL;
      {
	std::lock_guard<std::mutex> lk (lane->inbox_mu);
	head = lane->inbox_head;
	lane->inbox_head = NULL;
	lane->inbox_tail = NULL;
      }
      if (head == NULL)
	{
	  break;
	}
      if (err == NO_ERROR && exch->error_code.load (std::memory_order_acquire) == NO_ERROR && !lane->store_inited)
	{
	  int local_parts = exch->num_parts >> exch->lane_bits;
	  err = hjoin_spill_store_init (&lane->store, exch->qctx, exch->wm_area, exch->query_id, local_parts, exch->bps,
					lane->max_slots);
	  if (err == NO_ERROR)
	    {
	      lane->store.stream_flush = true;
	      lane->store_inited = true;
	    }
	  else
	    {
	      int actual = (er_errid () != NO_ERROR) ? er_errid () : err;
#if defined (SERVER_MODE)
	      if (capture_err_msg)
		{
		  exch->err_msgs.move_top_error_message_to_this ();
		}
#else
	      (void) capture_err_msg;
#endif
	      int expected = NO_ERROR;
	      exch->error_code.compare_exchange_strong (expected, actual, std::memory_order_acq_rel);
	      err = actual;
	    }
	}
      while (head != NULL)
	{
	  HJOIN_EXCH_BATCH *b = head;
	  head = b->next;
	  if (err == NO_ERROR && exch->error_code.load (std::memory_order_acquire) == NO_ERROR)
	    {
	      char *base = hjoin_exch_batch_data (b);
	      UINT32 off = 0;
	      while (off < b->used)
		{
		  HJOIN_REC_HDR *rec = (HJOIN_REC_HDR *) (base + off);
		  UINT32 tsz = hjoin_rec_tuple_size (rec);
		  off += (UINT32) hjoin_rec_total_bytes (tsz);
		  int p = hjoin_part_of_hash (hjoin_mix64 (rec->hash32), exch->num_parts);
		  assert ((p & ((1 << exch->lane_bits) - 1)) == lane->lane_id);
		  int lp = p >> exch->lane_bits;
		  err = hjoin_spill_store_insert (thread_p, &lane->store, lp, rec->hash32, hjoin_rec_tuple (rec), tsz);
		  if (err != NO_ERROR)
		    {
		      int actual = (er_errid () != NO_ERROR) ? er_errid () : err;
#if defined (SERVER_MODE)
		      if (capture_err_msg)
			{
			  exch->err_msgs.move_top_error_message_to_this ();
			}
#else
		      (void) capture_err_msg;
#endif
		      int expected = NO_ERROR;
		      exch->error_code.compare_exchange_strong (expected, actual, std::memory_order_acq_rel);
		      err = actual;
		      break;
		    }
		}
	    }
	  hjoin_exch_batch_free (b);
	}
      if (err != NO_ERROR)
	{
	  break;
	}
    }
  return err;
/* *INDENT-ON* */
}

static void
hjoin_probe_compute_store_budget (HJOIN_BUILD_STATE * bs, int *out_bps, size_t * out_max_slots)
{
  if (bs->mem_limit == 0)
    {
      *out_bps = bs->bps;
      *out_max_slots = 0;
      return;
    }
  UINT64 ht0_bytes = (bs->ht0 != NULL) ? (UINT64) bs->ht0->resident_bytes : 0ULL;
  UINT64 s2_bytes = (bs->s2_bloom != NULL) ? (UINT64) bs->s2_bloom->total_bytes : 0ULL;
  UINT64 used = ht0_bytes + s2_bytes;
  UINT64 mem_limit = hjoin_cur_limit (bs, used);
  UINT64 avail = (mem_limit > used) ? (mem_limit - used) : 0ULL;
  UINT32 sp = MAX (bs->spilled_parts, 1U);
  int pbps = bs->bps;
  while (pbps > 1 && (UINT64) sp * (UINT64) hjoin_slot_alloc_bytes (pbps) > avail)
    {
      pbps >>= 1;
    }
  /* Guarantee at least 1 output slot per spilled partition (16 KiB at bps=1) to prevent partial-page thrashing. */
  size_t mslots = (size_t) (avail / (UINT64) hjoin_slot_alloc_bytes (pbps));
  if (mslots < (size_t) sp)
    {
      pbps = 1;
      mslots = (size_t) sp;
    }
  *out_bps = pbps;
  *out_max_slots = mslots;
}

/* Caller must hold lps->spill_merge_mutex. */
static int
hjoin_probe_ensure_exch (HJOIN_PROBE_STATE * lps)
{
  if (lps->probe_exch != NULL)
    {
      return NO_ERROR;
    }
  HJOIN_BUILD_STATE *bs = lps->build_state;
  assert (bs != NULL && bs->spilled);

  int pbps = 1;
  size_t total_slots = 0;
  hjoin_probe_compute_store_budget (bs, &pbps, &total_slots);

  int est_w = (lps->root_xasl != NULL && lps->root_xasl->parallelism > 1)
    ? lps->root_xasl->parallelism : prm_get_integer_value (PRM_ID_PARALLELISM);
  int want = (int) hjoin_next_pow2 ((size_t) MIN (MAX (est_w, 2), 16));
  if (want > bs->num_parts)
    {
      want = bs->num_parts;
    }

  hjoin_probe_exch *exch = NULL;
/* *INDENT-OFF* */
  try
    {
      exch = hjoin_qctx_new (bs->qctx, hjoin_probe_exch);
      if (exch != NULL)
	{
	  exch->lanes = hjoin_qctx_new_array (bs->qctx, hjoin_probe_exch_lane, (size_t) want);
	  if (exch->lanes == NULL)
	    {
	      hjoin_qctx_delete (bs->qctx, exch);
	      exch = NULL;
	    }
	}
    }
  catch (const std::bad_alloc &)
    {
      hjoin_qctx_delete (bs->qctx, exch);
      exch = NULL;
    }
/* *INDENT-ON* */
  if (exch == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      sizeof (hjoin_probe_exch) + (size_t) want * sizeof (hjoin_probe_exch_lane));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  exch->num_lanes = want;
  exch->lane_bits = hjoin_log2_pow2 ((size_t) want);
  exch->num_parts = bs->num_parts;
  exch->bps = pbps;
  exch->query_id = lps->query_id;
  exch->qctx = bs->qctx;
  exch->wm_area = &bs->wm_area;
  for (int l = 0; l < want; l++)
    {
      exch->lanes[l].lane_id = l;
      if (total_slots == 0)
	{
	  exch->lanes[l].max_slots = 0;
	}
      else
	{
	  size_t local_spilled = 0;
	  for (int p = l; p < bs->num_parts; p += want)
	    {
	      if (!hjoin_part_is_resident (bs, p))
		{
		  local_spilled++;
		}
	    }
	  exch->lanes[l].max_slots = MAX ((size_t) 1, local_spilled);
	}
    }

  lps->probe_exch = exch;
  return NO_ERROR;
}

static int
hjoin_probe_spill_current_row (THREAD_ENTRY * thread_p, HJOIN_PROBE_STATE * ps, UINT32 h32, int part)
{
  UINT32 tpl_size = 0;
  int err = hjoin_upstream_pack (&ps->upstream, &tpl_size);
  if (err != NO_ERROR)
    {
      return err;
    }

  if (ps->worker_exch != NULL)
    {
      hjoin_probe_exch *exch = ps->worker_exch;
      int ecode = exch->error_code.load (std::memory_order_acquire);
      if (unlikely (ecode != NO_ERROR))
	{
	  return ecode;
	}

      int owner = (exch->num_lanes > 1) ? (part & (exch->num_lanes - 1)) : 0;
      size_t rec_len = hjoin_rec_total_bytes (tpl_size);
      HJOIN_EXCH_BATCH *b = ps->worker_scatter[owner];

      if (b != NULL && (size_t) b->used + rec_len > (size_t) b->cap)
	{
	  hjoin_probe_exch_push_batch (&exch->lanes[owner], b);
	  ps->worker_scatter[owner] = NULL;
	  b = NULL;

	  err = hjoin_probe_exch_drain_lane (thread_p, exch, &exch->lanes[ps->worker_lane], false, false);
	  if (err == NO_ERROR && owner != ps->worker_lane)
	    {
	      err = hjoin_probe_exch_drain_lane (thread_p, exch, &exch->lanes[owner], false, false);
	    }
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	}

      if (b == NULL)
	{
	  b = hjoin_exch_batch_alloc (exch->qctx, rec_len);
	  if (b == NULL)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  ps->worker_scatter[owner] = b;
	}

      char *dst = hjoin_exch_batch_data (b) + b->used;
      ((HJOIN_REC_HDR *) dst)->hash32 = h32;
      if (tpl_size > 0)
	{
	  memcpy (dst + sizeof (HJOIN_REC_HDR), ps->upstream.pack_buf, tpl_size);
	}
      b->used += (UINT32) rec_len;
      b->rows++;
      ps->spilled_probe_rows++;
      return NO_ERROR;
    }

  if (!ps->probe_store_inited)
    {
      int pbps = 1;
      size_t mslots = 0;
      hjoin_probe_compute_store_budget (ps->build_state, &pbps, &mslots);
      err =
	hjoin_spill_store_init (&ps->probe_store, ps->build_state->qctx, &ps->build_state->wm_area, ps->query_id,
				ps->build_state->num_parts, pbps, mslots);
      if (err != NO_ERROR)
	{
	  return err;
	}
      ps->probe_store.stream_flush = true;
      ps->probe_store_inited = true;
    }

  err = hjoin_spill_store_insert (thread_p, &ps->probe_store, part, h32, ps->upstream.pack_buf, tpl_size);
  if (err != NO_ERROR)
    {
      return err;
    }
  ps->spilled_probe_rows++;
  return NO_ERROR;
}

static int
hjoin_probe_open_common (THREAD_ENTRY * thread_p, XASL_NODE * probe_xasl, XASL_NODE * root_xasl,
			 HJOIN_BUILD_STATE * leader_bs, QUERY_ID query_id, bool is_worker)
{
  assert (probe_xasl->spec_list != NULL && probe_xasl->spec_list->type == TARGET_HASH_PROBE);
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list);

  hjoin_probe_clear (thread_p, probe_xasl);

  workmem_query_ctx_t *qctx = (leader_bs != NULL) ? leader_bs->qctx : qmgr_get_query_ctx (thread_p, query_id);
  assert (qctx != NULL);
  workmem_qctx_attach (qctx);

  HJOIN_PROBE_STATE *ps = NULL;
/* *INDENT-OFF* */
  try
    {
      ps = hjoin_qctx_new (qctx, HJOIN_PROBE_STATE);
    }
  catch (const std::bad_alloc &)
    {
      ps = NULL;
    }
/* *INDENT-ON* */
  if (ps == NULL)
    {
      workmem_qctx_detach (qctx);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_PROBE_STATE));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  ps->query_id = query_id;
  ps->qctx = qctx;
  ps->root_xasl = root_xasl;
  ps->probe_xasl = probe_xasl;
  ps->build_state = leader_bs;
  ps->key_domains = spec->key_domains;
  ps->key_cnt = spec->key_cnt;
  ps->build_val_cnt = spec->build_val_cnt;
  ps->build_val_pos = spec->build_val_pos;
  ps->join_type = spec->join_type;
  ps->state = HJOIN_PROBE_INIT;
  ps->curr_iter.state = 0;
  ps->curr_hash32 = 0;
  ps->matched = false;
  memset (&ps->upstream, 0, sizeof (ps->upstream));
  memset (&ps->probe_store, 0, sizeof (ps->probe_store));
  ps->probe_store_inited = false;
  ps->probe_exch = NULL;
  ps->worker_exch = NULL;
  ps->worker_lane = 0;
  ps->worker_scatter = NULL;
  ps->p2_started = false;
  ps->reversed = false;
  ps->s2_active = (leader_bs != NULL && leader_bs->spilled && leader_bs->s2_bloom != NULL);
  ps->s2_probed = 0;
  ps->s2_dropped = 0;
  ps->is_worker = is_worker;
  ps->on_trace = thread_is_on_trace (thread_p);
  ps->exch_worker = false;
  ps->had_workers = false;
  ps->probe_rows = 0;
  ps->key_rows = 0;
  ps->matched_rows = 0;
  ps->spilled_probe_rows = 0;
  ps->phase2_probe_rows = 0;
  ps->phase2_matched_rows = 0;
  ps->p2_workers = 0;
  memset (&ps->own, 0, sizeof (ps->own));
  memset (&ps->p2_own, 0, sizeof (ps->p2_own));
  ps->worker_usec_max = 0;
  ps->exch_merged = 0;
  memset (&ps->exch_usec, 0, sizeof (ps->exch_usec));
  memset (&ps->exch_probe_rows, 0, sizeof (ps->exch_probe_rows));
  memset (&ps->exch_matched_rows, 0, sizeof (ps->exch_matched_rows));
  memset (&ps->p2_worker_usec, 0, sizeof (ps->p2_worker_usec));

  ps->probe_key_vals =
    (DB_VALUE *) hjoin_qctx_calloc_for (ps->qctx, ps->key_cnt, sizeof (DB_VALUE), "probe keys of a hash join");
  ps->build_key_vals =
    (DB_VALUE *) hjoin_qctx_calloc_for (ps->qctx, ps->key_cnt, sizeof (DB_VALUE),
					"build keys a hash join probe compares");
  if (ps->probe_key_vals == NULL || ps->build_key_vals == NULL)
    {
      hjoin_qctx_free (qctx, ps->probe_key_vals);
      hjoin_qctx_free (qctx, ps->build_key_vals);
      hjoin_qctx_delete (qctx, ps);
      workmem_qctx_detach (qctx);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE) * spec->key_cnt);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int i = 0; i < ps->key_cnt; i++)
    {
      db_make_null (&ps->probe_key_vals[i]);
      db_make_null (&ps->build_key_vals[i]);
    }

  if (ps->build_state != NULL && ps->build_state->spilled)
    {
      int err = hjoin_upstream_init (ps->qctx, root_xasl, probe_xasl, &ps->upstream);
      if (err == NO_ERROR)
	{
	  err = hjoin_upstream_ensure_layout (&ps->upstream);
	}
      if (err != NO_ERROR)
	{
	  hjoin_upstream_clear (&ps->upstream);
	  hjoin_qctx_free (qctx, ps->probe_key_vals);
	  hjoin_qctx_free (qctx, ps->build_key_vals);
	  hjoin_qctx_delete (qctx, ps);
	  workmem_qctx_detach (qctx);
	  return err;
	}
    }

  if (!is_worker)
    {
      memset (&spec->stats, 0, sizeof (spec->stats));
    }
  spec->probe_state = ps;
  return NO_ERROR;
}

int
hjoin_probe_open (THREAD_ENTRY * thread_p, XASL_NODE * probe_xasl, XASL_NODE * root_xasl, QUERY_ID query_id,
		  VAL_DESCR * vd)
{
  (void) vd;
  assert (probe_xasl->spec_list != NULL && probe_xasl->spec_list->type == TARGET_HASH_PROBE);
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list);
  XASL_NODE *bx = spec->build_xasl;

  assert (bx != NULL && bx->type == HASHBUILD_PROC);
  return hjoin_probe_open_common (thread_p, probe_xasl, root_xasl, bx->proc.hashbuild.build_state, query_id, false);
}

int
hjoin_probe_bind_worker_chain (THREAD_ENTRY * thread_p, XASL_NODE * clone_root, XASL_NODE * orig_root,
			       QUERY_ID query_id, VAL_DESCR * vd)
{
  (void) vd;
  if (clone_root == NULL || orig_root == NULL)
    {
      return NO_ERROR;
    }

  for (XASL_NODE * cx = clone_root->scan_ptr, *ox = orig_root->scan_ptr; cx != NULL && ox != NULL;
       cx = cx->scan_ptr, ox = ox->scan_ptr)
    {
      if (cx->spec_list == NULL || cx->spec_list->type != TARGET_HASH_PROBE)
	{
	  continue;
	}
      if (ox->spec_list == NULL || ox->spec_list->type != TARGET_HASH_PROBE)
	{
	  hjoin_probe_unbind_worker_chain (thread_p, clone_root, orig_root, true);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	  return ER_QPROC_INVALID_XASLNODE;
	}

      HASH_PROBE_SPEC_TYPE *orig_spec = &ACCESS_SPEC_HASH_PROBE_SPEC (ox->spec_list);
      HJOIN_PROBE_STATE *lps = orig_spec->probe_state;
      HJOIN_BUILD_STATE *leader_bs = NULL;
      if (lps != NULL)
	{
	  leader_bs = lps->build_state;
	}
      else if (orig_spec->build_xasl != NULL && orig_spec->build_xasl->type == HASHBUILD_PROC)
	{
	  leader_bs = orig_spec->build_xasl->proc.hashbuild.build_state;
	}

      int err = hjoin_probe_open_common (thread_p, cx, clone_root, leader_bs, query_id, true);
      if (err != NO_ERROR)
	{
	  hjoin_probe_unbind_worker_chain (thread_p, clone_root, orig_root, true);
	  return err;
	}
      cx->curr_spec = cx->spec_list;

      /* Attach worker to leader's co-operative probe spill exchange if this stage may spill during Phase 1. */
      if (lps != NULL && leader_bs != NULL && leader_bs->spilled && !lps->p2_started)
	{
	  HJOIN_PROBE_STATE *wps = ACCESS_SPEC_HASH_PROBE_SPEC (cx->spec_list).probe_state;
	  {
/* *INDENT-OFF* */
	    std::lock_guard<std::mutex> lk (lps->spill_merge_mutex);
/* *INDENT-ON* */
	    err = hjoin_probe_ensure_exch (lps);
	  }
	  if (err != NO_ERROR)
	    {
	      hjoin_probe_unbind_worker_chain (thread_p, clone_root, orig_root, true);
	      return err;
	    }
	  wps->worker_exch = lps->probe_exch;
	  wps->worker_lane =
	    lps->probe_exch->next_worker_id.fetch_add (1, std::memory_order_relaxed) & (lps->probe_exch->num_lanes - 1);
	  wps->worker_scatter =
	    (HJOIN_EXCH_BATCH **) hjoin_qctx_calloc_for (wps->qctx, (size_t) lps->probe_exch->num_lanes,
							 sizeof (HJOIN_EXCH_BATCH *),
							 "batches a hash join probe worker fills");
	  if (wps->worker_scatter == NULL)
	    {
	      wps->worker_exch = NULL;
	      hjoin_probe_unbind_worker_chain (thread_p, clone_root, orig_root, true);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		      (size_t) lps->probe_exch->num_lanes * sizeof (HJOIN_EXCH_BATCH *));
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	}
    }

  return NO_ERROR;
}

void
hjoin_probe_unbind_worker_chain (THREAD_ENTRY * thread_p, XASL_NODE * clone_root, XASL_NODE * orig_root, bool has_error)
{
  if (clone_root == NULL)
    {
      return;
    }

  for (XASL_NODE * cx = clone_root->scan_ptr, *ox = (orig_root != NULL) ? orig_root->scan_ptr : NULL; cx != NULL;
       cx = cx->scan_ptr, ox = (ox != NULL) ? ox->scan_ptr : NULL)
    {
      if (cx->spec_list == NULL || cx->spec_list->type != TARGET_HASH_PROBE)
	{
	  continue;
	}

      HJOIN_PROBE_STATE *wps = ACCESS_SPEC_HASH_PROBE_SPEC (cx->spec_list).probe_state;
      if (wps == NULL)
	{
	  continue;
	}

      if (wps->worker_exch != NULL && wps->worker_scatter != NULL)
	{
	  hjoin_probe_exch *exch = wps->worker_exch;
	  for (int l = 0; l < exch->num_lanes; l++)
	    {
	      HJOIN_EXCH_BATCH *b = wps->worker_scatter[l];
	      wps->worker_scatter[l] = NULL;
	      if (b == NULL)
		{
		  continue;
		}
	      if (!has_error && b->used > 0 && exch->error_code.load (std::memory_order_acquire) == NO_ERROR)
		{
		  hjoin_probe_exch_push_batch (&exch->lanes[l], b);
		}
	      else
		{
		  hjoin_exch_batch_free (b);
		}
	    }
	  if (!has_error && exch->error_code.load (std::memory_order_acquire) == NO_ERROR)
	    {
	      (void) hjoin_probe_exch_drain_lane (thread_p, exch, &exch->lanes[wps->worker_lane], true, true);
	    }
	  hjoin_qctx_free (wps->qctx, wps->worker_scatter);
	  wps->worker_scatter = NULL;
	  wps->worker_exch = NULL;
	}

      HJOIN_PROBE_STATE *lps =
	(ox != NULL && ox->spec_list != NULL && ox->spec_list->type == TARGET_HASH_PROBE)
	? ACCESS_SPEC_HASH_PROBE_SPEC (ox->spec_list).probe_state : NULL;

      if (lps != NULL)
	{
/* *INDENT-OFF* */
	  std::lock_guard<std::mutex> lk (lps->spill_merge_mutex);
/* *INDENT-ON* */
	  lps->had_workers = true;
	  lps->probe_rows += wps->probe_rows;
	  lps->key_rows += wps->key_rows;
	  lps->matched_rows += wps->matched_rows;
	  lps->spilled_probe_rows += wps->spilled_probe_rows;
	  if (wps->own.usec > lps->worker_usec_max)
	    {
	      lps->worker_usec_max = wps->own.usec;
	    }
	  if (wps->exch_worker)
	    {
	      bool first = (lps->exch_merged++ == 0);
	      hjoin_stat_range_add (&lps->exch_usec, (UINT64) MAX (wps->own.usec, 0), first);
	      hjoin_stat_range_add (&lps->exch_probe_rows, wps->probe_rows, first);
	      hjoin_stat_range_add (&lps->exch_matched_rows, wps->matched_rows, first);
	    }
	}

      hjoin_probe_clear (thread_p, cx);
      cx->curr_spec = NULL;
    }
}

void
hjoin_probe_reset_row (XASL_NODE * probe_xasl)
{
  if (probe_xasl == NULL || probe_xasl->spec_list == NULL || probe_xasl->spec_list->type != TARGET_HASH_PROBE)
    {
      return;
    }
  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list).probe_state;
  if (ps != NULL)
    {
      ps->state = HJOIN_PROBE_INIT;
      ps->curr_iter.state = 0;
      ps->matched = false;
    }
  probe_xasl->next_scan_on = false;
}

void
hjoin_probe_clear (THREAD_ENTRY * thread_p, XASL_NODE * probe_xasl)
{
  if (probe_xasl == NULL || probe_xasl->spec_list == NULL || probe_xasl->spec_list->type != TARGET_HASH_PROBE)
    {
      return;
    }
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  if (ps == NULL)
    {
      return;
    }

  if (!ps->is_worker)
    {
      HASHPROBE_STATS *st = &spec->stats;
      const HASHBUILD_STATS *bst = (spec->build_xasl != NULL) ? &spec->build_xasl->proc.hashbuild.stats : NULL;

      /* each hash join is counted once, as before: one whose build stayed in memory, one whose build spilled, or
       * one whose build spilled and that workers took part in */
      if (bst == NULL || (bst->spilled_rows == 0 && bst->spilled_parts == 0))
	{
	  perfmon_inc_stat (thread_p, PSTAT_QM_NUM_HASHJOINS);
	}
      else if (ps->had_workers || bst->num_parallel_threads > 1)
	{
	  perfmon_inc_stat (thread_p, PSTAT_QM_NUM_HASHJOINS_PARALLEL);
	}
      else
	{
	  perfmon_inc_stat (thread_p, PSTAT_QM_NUM_HASHJOINS_PARTITIONED);
	}

      /* workers ran side by side: the longest one stands for them, after what this thread did itself */
      st->time_usec = (UINT64) MAX (ps->own.usec, 0) + (UINT64) ps->worker_usec_max;
      st->probe_rows = ps->probe_rows;
      st->key_rows = ps->key_rows;
      st->matched_rows = ps->matched_rows - ps->phase2_matched_rows;
      st->exch_time_usec = ps->exch_usec;
      st->exch_probe_rows = ps->exch_probe_rows;
      st->exch_matched_rows = ps->exch_matched_rows;
      st->spilled_probe_rows = ps->spilled_probe_rows;
      st->p2_workers = ps->p2_workers;
      /* the spilled build rows are loaded by this thread before its workers join them */
      st->p2_time_usec.min = (UINT64) MAX (ps->p2_own.usec, 0) + ps->p2_worker_usec.min;
      st->p2_time_usec.max = (UINT64) MAX (ps->p2_own.usec, 0) + ps->p2_worker_usec.max;
      st->p2_fetches = (UINT64) MAX (ps->p2_own.fetches, 0);
      st->p2_ioreads = (UINT64) MAX (ps->p2_own.ioreads, 0);
      st->p2_probe_rows = ps->phase2_probe_rows;
      st->p2_matched_rows = ps->phase2_matched_rows;
      st->reversed = ps->reversed;
    }

  if (ps->worker_scatter != NULL)
    {
      int nl = (ps->worker_exch != NULL) ? ps->worker_exch->num_lanes : 0;
      for (int l = 0; l < nl; l++)
	{
	  hjoin_exch_batch_free (ps->worker_scatter[l]);
	  ps->worker_scatter[l] = NULL;
	}
      hjoin_qctx_free (ps->qctx, ps->worker_scatter);
      ps->worker_scatter = NULL;
      ps->worker_exch = NULL;
    }

  /* The build, and its work area, may be gone already: the area gave back all it had. */
  if (ps->probe_store_inited)
    {
      ps->probe_store.wm_area = NULL;
      hjoin_spill_store_destroy (thread_p, &ps->probe_store);
      ps->probe_store_inited = false;
    }

  if (ps->probe_exch != NULL)
    {
      for (int l = 0; l < ps->probe_exch->num_lanes; l++)
	{
	  ps->probe_exch->lanes[l].store.wm_area = NULL;
	}
      hjoin_probe_exch_destroy (thread_p, ps->probe_exch);
      ps->probe_exch = NULL;
    }

  hjoin_upstream_clear (&ps->upstream);

  if (ps->probe_key_vals != NULL)
    {
      for (int i = 0; i < ps->key_cnt; i++)
	{
	  pr_clear_value (&ps->probe_key_vals[i]);
	}
      hjoin_qctx_free (ps->qctx, ps->probe_key_vals);
      ps->probe_key_vals = NULL;
    }
  if (ps->build_key_vals != NULL)
    {
      for (int i = 0; i < ps->key_cnt; i++)
	{
	  pr_clear_value (&ps->build_key_vals[i]);
	}
      hjoin_qctx_free (ps->qctx, ps->build_key_vals);
      ps->build_key_vals = NULL;
    }

  workmem_query_ctx_t *qctx = ps->qctx;
  ps->qctx = NULL;
  hjoin_qctx_delete (qctx, ps);
  workmem_qctx_detach (qctx);
  spec->probe_state = NULL;
}

/* Evaluate bptr / dptr / after_join_pred / if_pred / fptr on probe_xasl. Returns 1 pass, 0 drop, -1 error. */
static int
hjoin_probe_eval_post_filters (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state)
{
  for (XASL_NODE * xptr = xasl->bptr_list; xptr != NULL; xptr = xptr->next)
    {
      if (qexec_execute_obj_fetch (thread_p, xptr, xasl_state, S_SELECT) != NO_ERROR)
	{
	  return -1;
	}
      if (xptr->proc.fetch.fetch_res == false)
	{
	  return 0;
	}
    }

  if (xasl->dptr_list != NULL && qexec_execute_dptr_list (thread_p, xasl->dptr_list, xasl_state, true) != NO_ERROR)
    {
      return -1;
    }

  if (xasl->after_join_pred != NULL)
    {
      DB_LOGICAL ev = eval_pred (thread_p, xasl->after_join_pred, &xasl_state->vd, NULL);
      if (ev == V_ERROR)
	{
	  return -1;
	}
      if (ev != V_TRUE)
	{
	  return 0;
	}
    }

  if (xasl->if_pred != NULL)
    {
      DB_LOGICAL ev = eval_pred (thread_p, xasl->if_pred, &xasl_state->vd, NULL);
      if (ev == V_ERROR)
	{
	  return -1;
	}
      if (ev != V_TRUE)
	{
	  return 0;
	}
    }

  for (XASL_NODE * xptr = xasl->fptr_list; xptr != NULL; xptr = xptr->next)
    {
      if (qexec_execute_obj_fetch (thread_p, xptr, xasl_state, S_SELECT) != NO_ERROR)
	{
	  return -1;
	}
      if (!xptr->proc.fetch.fetch_res)
	{
	  return 0;
	}
    }

  return 1;
}

typedef SCAN_CODE (*HJOIN_SCAN_FUNC) (THREAD_ENTRY * thread_p, XASL_NODE *, XASL_STATE *, QFILE_TUPLE_RECORD *, void *);
typedef HJOIN_SCAN_FUNC *HJOIN_SCAN_FNC_PTR;

/* the scans after the stage take the row: their work is not the stage's own */
static SCAN_CODE
hjoin_probe_call_downstream (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state,
			     QFILE_TUPLE_RECORD * ignore, HJOIN_SCAN_FNC_PTR next_scan_fnc)
{
  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (xasl->spec_list).probe_state;
  HJOIN_TRACE_MARK mark;
  SCAN_CODE xs;

  if (ps->on_trace)
    {
      hjoin_trace_mark (thread_p, &mark);
    }
  xs = (*next_scan_fnc) (thread_p, xasl->scan_ptr, xasl_state, ignore, next_scan_fnc + 1);
  if (ps->on_trace)
    {
      hjoin_trace_add (thread_p, &mark, &ps->own, -1);
    }
  return xs;
}

static SCAN_CODE
hjoin_probe_emit_downstream (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state,
			     QFILE_TUPLE_RECORD * ignore, HJOIN_SCAN_FNC_PTR next_scan_fnc)
{
  if (xasl->scan_ptr == NULL)
    {
      return S_SUCCESS;
    }
  xasl->scan_ptr->next_scan_on = false;
  if (qexec_reset_sa_inner_scan_block (thread_p, xasl->scan_ptr) == S_ERROR)
    {
      return S_ERROR;
    }
  xasl->next_scan_on = true;
  if (xasl->scan_ptr->memoize_storage != NULL)
    {
      xasl->scan_ptr->memoize_storage->set_key_changed ();
    }
  SCAN_CODE xs = hjoin_probe_call_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
  if (xs != S_SUCCESS)
    {
      xasl->next_scan_on = false;
    }
  return xs;
}

/* Returns: 1 ok, 0 NULL key, -1 error. */
static int
hjoin_probe_eval_keys (THREAD_ENTRY * thread_p, const HASH_PROBE_SPEC_TYPE * spec, HJOIN_PROBE_STATE * ps,
		       VAL_DESCR * vd, UINT32 * hash32_out)
{
  const DB_VALUE *key_ptrs_stack[HJOIN_RTF_MAX_KEYS];
  const DB_VALUE **key_ptrs = key_ptrs_stack;
  REGU_VARIABLE_LIST rp = spec->probe_key_list;
  int ret = 1;

  if (ps->key_cnt > HJOIN_RTF_MAX_KEYS)
    {
      key_ptrs = (const DB_VALUE **) db_private_alloc (NULL, sizeof (DB_VALUE *) * ps->key_cnt);
      if (key_ptrs == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE *) * ps->key_cnt);
	  return -1;
	}
    }

  for (int i = 0; i < ps->key_cnt; i++, rp = rp->next)
    {
      DB_VALUE *raw = NULL;
      const DB_VALUE *conv_ptr = NULL;
      assert (rp != NULL);

      if (fetch_peek_dbval (thread_p, &rp->value, vd, NULL, NULL, NULL, &raw) != NO_ERROR)
	{
	  ret = -1;
	  goto done;
	}

      int rc = hjoin_convert_key_value (&ps->key_domains[i], true, raw, &ps->probe_key_vals[i], &conv_ptr);
      if (rc <= 0)
	{
	  ret = rc;
	  goto done;
	}
      if (conv_ptr != &ps->probe_key_vals[i])
	{
	  pr_clear_value (&ps->probe_key_vals[i]);
	  pr_share_value (CONST_CAST (DB_VALUE *, conv_ptr), &ps->probe_key_vals[i]);
	}
      key_ptrs[i] = &ps->probe_key_vals[i];
    }

  *hash32_out = hjoin_hash_key_values (key_ptrs, ps->key_cnt);

done:
  if (key_ptrs != key_ptrs_stack)
    {
      db_private_free (NULL, key_ptrs);
    }
  return ret;
}

/*
 * hjoin_probe_follows_plain_scans () - is every scan before a probe stage one that the scan block iterator drives?
 *   return: false when a semi or anti inner, a partitioned scan or a class hierarchy comes between the first scan
 *	     and the stage: the scans after it are then driven per outer row for more than the stage
 */
bool
hjoin_probe_follows_plain_scans (const XASL_NODE * probe_xasl)
{
  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list).probe_state;
  const XASL_NODE *x;

  if (ps == NULL || ps->root_xasl == NULL)
    {
      return false;
    }
  for (x = ps->root_xasl->scan_ptr; x != NULL && x != probe_xasl; x = x->scan_ptr)
    {
      if (x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	{
	  continue;
	}
      if (XASL_IS_NL_SEMI_OR_ANTI (x) || x->spec_list == NULL || x->spec_list->next != NULL
	  || x->spec_list->parts != NULL)
	{
	  return false;
	}
    }
  return (x == probe_xasl);
}

/*
 * hjoin_probe_passes_batch () - may the scans after a probe stage hold rows while the scans before it move on?
 *   return: false when the rows of the scans before the stage may go to the workers of a probe exchange
 */
bool
hjoin_probe_passes_batch (const XASL_NODE * probe_xasl)
{
#if defined (SERVER_MODE)
  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list).probe_state;

  if (ps == NULL || ps->root_xasl == NULL || ps->root_xasl->px_exchange != NULL)
    {
      return false;
    }
#endif
  return hjoin_probe_follows_plain_scans (probe_xasl);
}

/*
 * hjoin_probe_rebind_keys () - the scans after the stage returned and the walk of the bucket goes on
 *   return: NO_ERROR, or ER_FAILED
 *
 * Note: rows held below while the scans before the stage moved on were joined through it: the value lists of
 *	 those scans were written, and the probe keys share their values.
 */
static inline int
hjoin_probe_rebind_keys (THREAD_ENTRY * thread_p, const XASL_NODE * xasl, const HASH_PROBE_SPEC_TYPE * spec,
			 HJOIN_PROBE_STATE * ps, VAL_DESCR * vd, bool more)
{
  UINT32 h32 = 0;

  if (!more || !qexec_nl_batch_holds_across (xasl))
    {
      return NO_ERROR;
    }
  return (hjoin_probe_eval_keys (thread_p, spec, ps, vd, &h32) > 0) ? NO_ERROR : ER_FAILED;
}

static SCAN_CODE
hjoin_probe_step (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * ignore,
		  HJOIN_SCAN_FNC_PTR next_scan_fnc)
{
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  HJOIN_BUILD_STATE *bs = ps->build_state;

  if (xasl->next_scan_on)
    {
      SCAN_CODE xs = hjoin_probe_call_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
      if (xs != S_END)
	{
	  if (xs == S_ERROR)
	    {
	      xasl->next_scan_on = false;
	    }
	  return xs;
	}
      xasl->next_scan_on = false;
      if (ps->state == HJOIN_PROBE_DONE)
	{
	  return S_END;
	}
      if (hjoin_probe_rebind_keys (thread_p, xasl, spec, ps, &xasl_state->vd, hjoin_ht_iter_has_more (&ps->curr_iter))
	  != NO_ERROR)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_ERROR;
	}
    }

  if (ps->state == HJOIN_PROBE_INIT)
    {
      UINT32 h32 = 0;
      ps->probe_rows++;
      ps->matched = false;

      int krc = hjoin_probe_eval_keys (thread_p, spec, ps, &xasl_state->vd, &h32);
      if (krc < 0)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_ERROR;
	}
      if (krc > 0)
	{
	  ps->key_rows++;
	}
      if (krc == 0 || bs == NULL)
	{
	  /* NULL probe key never spills; empty build never spills. */
	  ps->state = HJOIN_PROBE_DONE;
	  if (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_ANTI)
	    {
	      hjoin_null_pad_val_list (xasl->val_list);
	      int pf = hjoin_probe_eval_post_filters (thread_p, xasl, xasl_state);
	      if (pf < 0)
		{
		  return S_ERROR;
		}
	      if (pf == 0)
		{
		  return S_END;
		}
	      ps->matched_rows++;
	      return hjoin_probe_emit_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
	    }
	  return S_END;
	}

      UINT64 h64 = hjoin_mix64 (h32);
      if (bs->spilled)
	{
	  int p = hjoin_part_of_hash (h64, bs->num_parts);
	  if (!hjoin_part_is_resident (bs, p))
	    {
	      /* Stage 2 per-partition Blocked Bloom check immediately before spilling. */
	      if (ps->s2_active && bs->s2_bloom != NULL)
		{
		  ps->s2_probed++;
		  if (!hjoin_s2_bloom_test (bs->s2_bloom, p, h32))
		    {
		      ps->s2_dropped++;
		      if (ps->s2_probed == HJOIN_S2_BLOOM_SAMPLE && ps->s2_dropped * 10ULL < ps->s2_probed)
			{
			  ps->s2_active = false;
			}
		      ps->state = HJOIN_PROBE_DONE;
		      if (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_ANTI)
			{
			  hjoin_null_pad_val_list (xasl->val_list);
			  int pf = hjoin_probe_eval_post_filters (thread_p, xasl, xasl_state);
			  if (pf < 0)
			    {
			      return S_ERROR;
			    }
			  if (pf == 0)
			    {
			      return S_END;
			    }
			  ps->matched_rows++;
			  return hjoin_probe_emit_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
			}
		      return S_END;
		    }
		  if (ps->s2_probed == HJOIN_S2_BLOOM_SAMPLE && ps->s2_dropped * 10ULL < ps->s2_probed)
		    {
		      ps->s2_active = false;
		    }
		}

	      if (hjoin_probe_spill_current_row (thread_p, ps, h32, p) != NO_ERROR)
		{
		  ps->state = HJOIN_PROBE_DONE;
		  return S_ERROR;
		}
	      ps->state = HJOIN_PROBE_DONE;
	      return S_END;
	    }
	}

      if (bs->ht0 == NULL || bs->ht0->n_entries == 0)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  if (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_ANTI)
	    {
	      hjoin_null_pad_val_list (xasl->val_list);
	      int pf = hjoin_probe_eval_post_filters (thread_p, xasl, xasl_state);
	      if (pf < 0)
		{
		  return S_ERROR;
		}
	      if (pf == 0)
		{
		  return S_END;
		}
	      ps->matched_rows++;
	      return hjoin_probe_emit_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
	    }
	  return S_END;
	}

      ps->curr_iter = hjoin_ht_bucket_iter (bs->ht0, h64);
      ps->curr_hash32 = h32;
      ps->state = HJOIN_PROBE_SCAN;
    }

  if (ps->state == HJOIN_PROBE_DONE)
    {
      return S_END;
    }

  HJOIN_REC_HDR *e;
  while ((e = hjoin_ht_iter_next (&ps->curr_iter)) != NULL)
    {
      if (e->hash32 != ps->curr_hash32)
	{
	  continue;
	}

      int eq = hjoin_tuple_keys_equal (&bs->type_list, hjoin_rec_tuple (e), ps->key_domains, ps->key_cnt,
				       ps->probe_key_vals, ps->build_key_vals);
      if (eq < 0)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_ERROR;
	}
      if (eq == 0)
	{
	  continue;
	}

      if (ps->build_val_cnt > 0
	  && hjoin_decode_build_payload (&bs->type_list, hjoin_rec_tuple (e), xasl->val_list, ps->build_val_pos,
					 ps->build_val_cnt, false) != NO_ERROR)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_ERROR;
	}

      if (xasl->during_join_pred != NULL)
	{
	  DB_LOGICAL dj = eval_pred (thread_p, xasl->during_join_pred, &xasl_state->vd, NULL);
	  if (dj == V_ERROR)
	    {
	      ps->state = HJOIN_PROBE_DONE;
	      return S_ERROR;
	    }
	  if (dj != V_TRUE)
	    {
	      continue;
	    }
	}

      if (ps->join_type == JOIN_ANTI)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_END;
	}

      ps->matched = true;
      if (ps->join_type == JOIN_SEMI)
	{
	  ps->curr_iter.state = 0;
	  ps->state = HJOIN_PROBE_DONE;
	}

      int pf = hjoin_probe_eval_post_filters (thread_p, xasl, xasl_state);
      if (pf < 0)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_ERROR;
	}
      if (pf == 0)
	{
	  continue;
	}

      ps->matched_rows++;
      SCAN_CODE xs = hjoin_probe_emit_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
      if (xs != S_END)
	{
	  return xs;
	}
      if (hjoin_probe_rebind_keys (thread_p, xasl, spec, ps, &xasl_state->vd, hjoin_ht_iter_has_more (&ps->curr_iter))
	  != NO_ERROR)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_ERROR;
	}
    }

  ps->state = HJOIN_PROBE_DONE;
  if (!ps->matched && (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_ANTI))
    {
      hjoin_null_pad_val_list (xasl->val_list);
      int pf = hjoin_probe_eval_post_filters (thread_p, xasl, xasl_state);
      if (pf < 0)
	{
	  return S_ERROR;
	}
      if (pf == 0)
	{
	  return S_END;
	}
      ps->matched_rows++;
      return hjoin_probe_emit_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
    }

  return S_END;
}

SCAN_CODE
hjoin_probe_next_row (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state,
		      QFILE_TUPLE_RECORD * ignore, void *next_scan_fnc_void)
{
  HJOIN_SCAN_FNC_PTR next_scan_fnc = (HJOIN_SCAN_FNC_PTR) next_scan_fnc_void;
  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (xasl->spec_list).probe_state;
  HJOIN_TRACE_MARK mark;
  SCAN_CODE xs;

  /* one call site, so that the step stays inlined here */
  if (ps->on_trace)
    {
      hjoin_trace_mark (thread_p, &mark);
    }
  xs = hjoin_probe_step (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
  if (ps->on_trace)
    {
      hjoin_trace_add (thread_p, &mark, &ps->own, 1);
    }
  return xs;
}

/*
 * ============================================================================
 * Phase 2 Synchronized EOF Drain (Multi-Stage + Extreme-Skew Chunked Multi-Pass)
 * ============================================================================
 */

static inline bool
hjoin_root_stopped_early (const XASL_NODE * root_xasl)
{
  if ((root_xasl->instnum_flag & (XASL_INSTNUM_FLAG_SCAN_STOP | XASL_INSTNUM_FLAG_SCAN_LAST_STOP)) != 0)
    {
      return true;
    }
  if (XASL_IS_FLAGED (root_xasl, XASL_NEED_SINGLE_TUPLE_SCAN) && root_xasl->list_id != NULL
      && root_xasl->list_id->tuple_cnt > 0)
    {
      return true;
    }
  if (qexec_gby_skip_is_stopped (root_xasl))
    {
      return true;
    }
  return false;
}

static inline bool
hjoin_check_interrupted (THREAD_ENTRY * thread_p)
{
  bool continue_checking = false;
  if (logtb_is_interrupted_tran (thread_p, false, &continue_checking, thread_p->tran_index))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
      return true;
    }
  return false;
}

static int hjoin_p2_join_rows (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl,
			       XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * tplrec,
			       HJOIN_SCAN_FNC_PTR downstream_fncs, bool * stop_early);

static int
hjoin_p2_emit_final_row (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_STATE * xasl_state,
			 QFILE_TUPLE_RECORD * tplrec, bool * stop_early)
{
  if (XASL_IS_FLAGED (root_xasl, XASL_HAS_CONNECT_BY))
    {
      return qexec_update_connect_by_lists (thread_p, root_xasl->connect_by_ptr, xasl_state, tplrec);
    }

  DB_LOGICAL ev_res = V_TRUE;
  if (root_xasl->instnum_val != NULL)
    {
      ev_res = qexec_eval_instnum_pred (thread_p, root_xasl, xasl_state);
      if (ev_res == V_ERROR)
	{
	  return ER_FAILED;
	}
      if (root_xasl->instnum_flag & XASL_INSTNUM_FLAG_SCAN_LAST_STOP)
	{
	  if (qexec_end_one_iteration (thread_p, root_xasl, xasl_state, tplrec) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	  *stop_early = true;
	  return NO_ERROR;
	}
      if (root_xasl->instnum_flag & XASL_INSTNUM_FLAG_SCAN_STOP)
	{
	  *stop_early = true;
	  return NO_ERROR;
	}
      if (ev_res == V_FALSE && !(root_xasl->instnum_flag & XASL_INSTNUM_FLAG_SCAN_CHECK)
	  && XASL_IS_FLAGED (root_xasl, XASL_ANALYTIC_USES_LIMIT_OPT))
	{
	  if (qexec_analytic_eval_in_processing (thread_p, root_xasl, xasl_state) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
    }
  if (root_xasl->instnum_pred == NULL || ev_res == V_TRUE)
    {
      if (qexec_end_one_iteration (thread_p, root_xasl, xasl_state, tplrec) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      if (XASL_IS_FLAGED (root_xasl, XASL_NEED_SINGLE_TUPLE_SCAN) || hjoin_root_stopped_early (root_xasl))
	{
	  *stop_early = true;
	}
    }
  return NO_ERROR;
}

static int
hjoin_p2_emit_row_work (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl,
			XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs,
			bool * stop_early)
{
  if (stage_xasl->scan_ptr == NULL)
    {
      return hjoin_p2_emit_final_row (thread_p, root_xasl, xasl_state, tplrec, stop_early);
    }

  stage_xasl->scan_ptr->next_scan_on = false;
  if (qexec_reset_sa_inner_scan_block (thread_p, stage_xasl->scan_ptr) == S_ERROR)
    {
      return ER_FAILED;
    }
  if (stage_xasl->scan_ptr->memoize_storage != NULL)
    {
      stage_xasl->scan_ptr->memoize_storage->set_key_changed ();
    }

  return hjoin_p2_join_rows (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs, stop_early);
}

/* a joined row goes on to the scans after the stage or to the result: not the stage's own work */
static int
hjoin_p2_emit_row (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl, XASL_STATE * xasl_state,
		   QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs, bool * stop_early)
{
  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (stage_xasl->spec_list).probe_state;
  HJOIN_TRACE_MARK mark;
  int err;

  if (ps->on_trace)
    {
      hjoin_trace_mark (thread_p, &mark);
    }
  err = hjoin_p2_emit_row_work (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs, stop_early);
  if (ps->on_trace)
    {
      hjoin_trace_add (thread_p, &mark, &ps->p2_own, -1);
    }
  return err;
}

/*
 * hjoin_p2_join_rows () - take the rows the scans after a stage have, for the row handed to them or for the
 *			   rows they held
 */
static int
hjoin_p2_join_rows (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl, XASL_STATE * xasl_state,
		    QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs, bool * stop_early)
{
  SCAN_CODE xs;
  while ((xs = (*downstream_fncs) (thread_p, stage_xasl->scan_ptr, xasl_state, tplrec, downstream_fncs + 1))
	 == S_SUCCESS)
    {
      if (hjoin_p2_emit_final_row (thread_p, root_xasl, xasl_state, tplrec, stop_early) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      if (*stop_early)
	{
	  return NO_ERROR;
	}
    }

  return (xs == S_ERROR) ? ER_FAILED : NO_ERROR;
}

static int
hjoin_ensure_root_list_appendable (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl)
{
  if (XASL_IS_FLAGED (root_xasl, XASL_HAS_CONNECT_BY))
    {
      return NO_ERROR;
    }
  if (root_xasl->type == BUILDLIST_PROC && root_xasl->list_id != NULL && root_xasl->list_id->type_list.type_cnt > 0)
    {
      if (root_xasl->list_id->tpl_descr.f_valp == NULL)
	{
	  root_xasl->list_id->tpl_descr.f_cnt = root_xasl->list_id->type_list.type_cnt;
	  if (qfile_tpl_descr_alloc_values (&root_xasl->list_id->tpl_descr,
					    root_xasl->list_id->type_list.type_cnt) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
      if (root_xasl->list_id->tuple_cnt > 0 && root_xasl->list_id->last_pgptr == NULL)
	{
	  if (qfile_reopen_list_as_append_mode (thread_p, root_xasl->list_id) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
    }
  return NO_ERROR;
}

/*
 * ============================================================================
 * Phase 2 Partition Execution Helpers (Role Reversal, Depth-2, Parallel Waves)
 * ============================================================================
 */

/* *INDENT-OFF* */
struct hjoin_p2_part
{
  hjoin_part_data build_part;
  hjoin_part_data probe_part;
  int depth = 1;
  bool reversed = false;

  explicit hjoin_p2_part (cubmem::heap_id hid)
    : build_part (hid),
      probe_part (hid)
  {
  }
};
/* *INDENT-ON* */

static inline bool
hjoin_p2_should_reverse (JOIN_TYPE join_type, const hjoin_part_data * build_part, const hjoin_part_data * probe_part)
{
  if (build_part->total_tuples == 0 || probe_part->total_tuples == 0)
    {
      return false;
    }
  if (join_type != JOIN_INNER && join_type != JOIN_LEFT && join_type != JOIN_SEMI && join_type != JOIN_ANTI)
    {
      return false;
    }
  UINT64 eff_probe_bytes = probe_part->total_bytes
    + ((join_type != JOIN_INNER) ? (probe_part->total_tuples * (UINT64) sizeof (uint32_t)) : 0ULL);
  return (eff_probe_bytes < build_part->total_bytes
	  || (eff_probe_bytes == build_part->total_bytes && probe_part->total_tuples < build_part->total_tuples));
}

static inline UINT64
hjoin_p2_est_ht_bytes (const hjoin_part_data * d, UINT64 mem_limit, bool track_matched)
{
  size_t nb = hjoin_next_pow2 (MAX ((size_t) MIN (d->total_tuples, (UINT64) (1ULL << 24)), (size_t) HJOIN_MIN_BUCKETS));
  size_t max_b = hjoin_max_buckets_for_limit (mem_limit);
  if (max_b > 0 && nb > max_b)
    {
      nb = max_b;
    }
  UINT64 flag_bytes = track_matched ? (d->total_tuples * (UINT64) sizeof (uint32_t)) : 0ULL;
  return (UINT64) sizeof (HJOIN_HT) + d->total_bytes + flag_bytes + (UINT64) nb *sizeof (uintptr_t)
    + (d->total_tuples / 4ULL) * (UINT64) sizeof (HJOIN_COLL_NODE);
}

static int
hjoin_p2_load_ht_chunk (THREAD_ENTRY * thread_p, workmem_query_ctx_t * qctx, HJOIN_PART_SCANNER * scan,
			HJOIN_REC_HDR ** lookahead_p, bool * eof_p, UINT64 est_rem_tuples, UINT64 budget,
			bool track_matched, HJOIN_HT ** ht_out)
{
  *ht_out = NULL;
  size_t init_nb =
    hjoin_next_pow2 (MAX ((size_t) MIN (est_rem_tuples, (UINT64) (1ULL << 24)), (size_t) HJOIN_MIN_BUCKETS));
  size_t max_b = hjoin_max_buckets_for_limit (budget);
  if (max_b > 0 && init_nb > max_b)
    {
      init_nb = max_b;
    }

  HJOIN_HT *ht_p = hjoin_ht_create (qctx, init_nb);
  if (ht_p == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  ht_p->max_buckets = max_b;

  int err = NO_ERROR;
  while (!(*eof_p))
    {
      if (ht_p->n_entries > 0 && budget > 0 && (UINT64) ht_p->resident_bytes >= budget)
	{
	  break;
	}
      HJOIN_REC_HDR *rec = *lookahead_p;
      UINT32 h32 = rec->hash32;
      UINT32 tsz = hjoin_rec_tuple_size (rec);
      err = hjoin_ht_insert_tuple_copy (ht_p, h32, hjoin_mix64 (h32), hjoin_rec_tuple (rec), tsz, false, track_matched);
      if (err != NO_ERROR)
	{
	  break;
	}

      SCAN_CODE sc = hjoin_part_scan_next (thread_p, scan, lookahead_p);
      if (sc == S_ERROR)
	{
	  err = ER_FAILED;
	  break;
	}
      if (sc == S_END)
	{
	  *eof_p = true;
	}
    }

  if (err != NO_ERROR)
    {
      hjoin_ht_destroy (ht_p);
      return err;
    }
  *ht_out = ht_p;
  return NO_ERROR;
}

static inline bool
hjoin_ht_bucket_has_hash32 (const HJOIN_HT * ht, UINT64 h64, UINT32 h32)
{
  HJOIN_HT_ITER it = hjoin_ht_bucket_iter (ht, h64);
  HJOIN_REC_HDR *e;
  while ((e = hjoin_ht_iter_next (&it)) != NULL)
    {
      if (e->hash32 == h32)
	{
	  return true;
	}
    }
  return false;
}

#if defined (SERVER_MODE)

/*
 * ============================================================================
 * Parallel Phase 2 Spilled-Partition Drain (Small-Part Parallel + Large-Page Wave)
 * ============================================================================
 */

struct hjoin_p2_page_ref
{
  VPID vpid;
  QMGR_TEMP_FILE *tfile;
};

enum hjoin_p2_wave_mode
{
  HJOIN_P2_WAVE_LARGE_PAGES = 0,
  HJOIN_P2_WAVE_SMALL_PARTS = 1,
  HJOIN_P2_WAVE_UNMATCHED = 2
};

/*
 * hjoin_worker_open_chain () - a worker clone's scans from first down that are not hash probes (a hash join
 *   followed by a nested-loop inner) open as a parallel scan worker's inner scans do, then the chain's probe
 *   states bind to the leader's hash tables
 *   return: NO_ERROR or an error code
 *   depth_out(out): number of stages from first down
 */
static int
hjoin_worker_open_chain (THREAD_ENTRY * thread_p, XASL_NODE * clone_root, XASL_NODE * first, XASL_NODE * orig_root,
			 parallel_scan::pre_execution_info * pre_exec_info, QUERY_ID query_id, VAL_DESCR * vd,
			 int *depth_out)
{
  int depth = 0;

  for (XASL_NODE * xptr = first; xptr != nullptr; xptr = xptr->scan_ptr, depth++)
    {
      int err = pre_exec_info->open_inner_scan (thread_p, clone_root, xptr, vd, query_id);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }
  *depth_out = depth;
  return hjoin_probe_bind_worker_chain (thread_p, clone_root, orig_root, query_id, vd);
}

/* *INDENT-OFF* */
struct hjoin_p2_px_ctx
{
  XASL_NODE *root_xasl;
  XASL_NODE *stage_xasl;
  int stage_level;
  QUERY_ID query_id;
  bool is_buildvalue;
  bool uses_xasl_clone;
  bool bv_borrowed;
  int num_workers;

  QMGR_QUERY_ENTRY *query_entry;
  XASL_STATE *snapshot_xasl_state;
  parallel_query::worker_manager *worker_manager;
  parallel_query::interrupt interrupt;
  parallel_query::err_messages_with_lock err_messages;
  parallel_scan::pre_execution_info pre_exec_info;
  parallel_scan::result_handler<parallel_scan::RESULT_TYPE::MERGEABLE_LIST> *list_rh;
  parallel_scan::result_handler<parallel_scan::RESULT_TYPE::BUILDVALUE_OPT> *bv_rh;
  UINT64 *px_stats;

  /* Current wave state (leader writes before incrementing wave_gen; workers read-only during wave). */
  hjoin_p2_wave_mode wave_mode;
  HJOIN_HT *wave_ht;
  bool wave_reversed;
  bool wave_is_multi_chunk;
  bool wave_is_final_chunk;
  using p2_bm_vec = cubmem::vector<uint8_t>;
  cubmem::vector<hjoin_p2_page_ref> pages;
  cubmem::vector<p2_bm_vec> page_matched;
  std::atomic<size_t> next_page;

  const cubmem::vector<hjoin_p2_part> *small_parts;
  std::atomic<size_t> next_small_part;
  std::atomic<size_t> next_bucket;

  /* 2-phase generation barrier protecting init handshake and per-partition waves. */
  std::mutex wave_mu;
  std::condition_variable wave_cv;
  std::condition_variable done_cv;
  int init_done_cnt;
  bool init_failed;
  UINT64 wave_gen;
  int wave_pending;
  bool stage_done;

  /* Per-worker aggregated trace counters. */
  std::mutex stat_mu;
  UINT64 p2_probe_rows;
  UINT64 p2_matched_rows;
  HJOIN_TRACE_WORK p2_work;
  HJOIN_STAT_RANGE p2_usec;
  int p2_merged;
  bool p2_reversed;

  explicit hjoin_p2_px_ctx (cubmem::heap_id hid)
    : root_xasl (nullptr),
      stage_xasl (nullptr),
      stage_level (0),
      query_id (NULL_QUERY_ID),
      is_buildvalue (false),
      uses_xasl_clone (false),
      bv_borrowed (false),
      num_workers (0),
      query_entry (nullptr),
      snapshot_xasl_state (nullptr),
      worker_manager (nullptr),
      err_messages (hid),
      pre_exec_info (hid),
      list_rh (nullptr),
      bv_rh (nullptr),
      px_stats (nullptr),
      wave_mode (HJOIN_P2_WAVE_LARGE_PAGES),
      wave_ht (nullptr),
      wave_reversed (false),
      wave_is_multi_chunk (false),
      wave_is_final_chunk (false),
      pages (hid),
      page_matched (hid),
      next_page (0),
      small_parts (nullptr),
      next_small_part (0),
      next_bucket (0),
      init_done_cnt (0),
      init_failed (false),
      wave_gen (0),
      wave_pending (0),
      stage_done (false),
      p2_probe_rows (0),
      p2_matched_rows (0),
      p2_work { 0, 0, 0 },
      p2_usec { 0, 0 },
      p2_merged (0),
      p2_reversed (false)
  {
  }
};

class hjoin_p2_worker_task : public cubthread::entry_task
{
public:
  hjoin_p2_worker_task (THREAD_ENTRY * parent_thread_p, hjoin_p2_px_ctx * ctx)
    : m_parent_thread_p (parent_thread_p),
      m_workmem_account ((ctx->query_entry != nullptr && ctx->query_entry->qctx != nullptr)
		       ? workmem_qctx_get_account (ctx->query_entry->qctx)
		       : workmem_heap_get_account ((thread_get_thread_entry_info () != nullptr)
						 ? thread_get_thread_entry_info ()->private_heap_id
						 : parent_thread_p->private_heap_id)),
      m_ctx (ctx),
      m_xasl_tree (nullptr),
      m_xasl (nullptr),
      m_stage_xasl (nullptr),
      m_xasl_unpack_info (nullptr),
      m_xasl_cache_entry (nullptr),
      m_xasl_clone (XASL_CLONE_INITIALIZER),
      m_xasl_state (nullptr),
      m_vd (nullptr),
      m_scan_func_ptr (nullptr),
      m_w_upstream {},
      m_ovf_buf (nullptr),
      m_ovf_cap (0),
      m_handlers_initialized (false),
      m_finalized (false),
      m_stats_merged (false),
      m_local_reversed (false),
      m_local_probe_rows (0),
      m_local_matched_rows (0),
      m_own { 0, 0, 0 },
      m_injected_precomps (ctx->pre_exec_info.heap_id ()),
      m_borrowed_ctes (ctx->pre_exec_info.heap_id ())
  {
  }

  ~hjoin_p2_worker_task () override
  {
    assert (m_xasl_state == nullptr);
    assert (m_scan_func_ptr == nullptr);
    assert (m_ovf_buf == nullptr);
  }

  void retire () override
  {
    parallel_query::worker_manager *wm = m_ctx->worker_manager;
    workmem_query_ctx_t *qctx = m_ctx->query_entry->qctx;
    this->~hjoin_p2_worker_task ();
    hjoin_qctx_free (qctx, this);
    if (wm != nullptr)
      {
	wm->pop_task ();
      }
  }

  void execute (cubthread::entry & thread_ref) override
  {
    auto done_guard = make_scope_exit ([this] ()
				       {
					 if (m_ctx->is_buildvalue && m_ctx->bv_rh != nullptr)
					   {
					     m_ctx->bv_rh->signal_worker_done ();
					   }
				       });
    bool is_worker = (&thread_ref != m_parent_thread_p);
    workmem_query_ctx_t *qctx = (m_ctx->query_entry != nullptr) ? m_ctx->query_entry->qctx : nullptr;
    workmem_worker_guard mem_guard (is_worker ? thread_ref.private_heap_id : 0,
				  is_worker ? m_workmem_account : nullptr,
				  is_worker ? qctx : nullptr,
				  is_worker && (thread_ref.m_px_orig_thread_entry == nullptr));

    bool init_notified = false;
    auto init_guard = make_scope_exit ([this, &init_notified] ()
				       {
					 if (!init_notified)
					   {
					     std::lock_guard<std::mutex> lk (m_ctx->wave_mu);
					     m_ctx->init_failed = true;
					     m_ctx->init_done_cnt++;
					     if (m_ctx->init_done_cnt == m_ctx->num_workers)
					       {
						 m_ctx->done_cv.notify_one ();
					       }
					     init_notified = true;
					   }
				       });
    try
      {
	int err_code = initialize (thread_ref);
	{
	  std::lock_guard<std::mutex> lk (m_ctx->wave_mu);
	  if (err_code != NO_ERROR)
	    {
	      m_ctx->init_failed = true;
	      m_ctx->err_messages.move_top_error_message_to_this ();
	      if (m_ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
		{
		  m_ctx->interrupt.set_code (
		    parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		}
	    }
	  m_ctx->init_done_cnt++;
	  init_notified = true;
	  if (m_ctx->init_done_cnt == m_ctx->num_workers)
	    {
	      m_ctx->done_cv.notify_one ();
	    }
	}

	if (err_code == NO_ERROR)
	  {
	    wave_loop (thread_ref);
	  }

	if (!m_finalized)
	  {
	    finalize (thread_ref);
	  }
      }
    catch (const std::bad_alloc &)
      {
	cubmem::ensure_out_of_memory_error ();
	set_worker_error ();
	if (!m_finalized)
	  {
	    finalize (thread_ref);
	  }
	pgbuf_unfix_all (&thread_ref);
      }
  }

private:
  void set_worker_error ()
  {
    m_ctx->err_messages.move_top_error_message_to_this ();
    m_ctx->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
  }

  int clone_xasl (cubthread::entry & thread_ref)
  {
    THREAD_ENTRY *main_thread_p = thread_get_main_thread (m_parent_thread_p);
    int err_code = NO_ERROR;

    if (m_ctx->uses_xasl_clone)
      {
	pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
	/* the entry the main thread executes, not a lookup by XASL_ID (CBRD-28655, as task::clone_xasl ()) */
	err_code = xcache_clone_fixed_entry (&thread_ref, m_ctx->query_entry->xasl_ent, &m_xasl_clone);
	if (err_code != NO_ERROR)
	  {
	    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
	    return err_code;
	  }
	m_xasl_cache_entry = m_ctx->query_entry->xasl_ent;
	m_xasl = xasl_find_by_id (m_xasl_clone.xasl, m_ctx->root_xasl->header.id);
	pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
      }
    else
      {
	pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
	/* the query's stream, not the main thread's unpack info pointer (CBRD-28602, as task::clone_xasl ()) */
	err_code = stx_map_stream_to_xasl (&thread_ref, &m_xasl_tree, false,
					   m_ctx->query_entry->xasl_unpack_info->packed_xasl,
					   m_ctx->query_entry->xasl_unpack_info->packed_size, &m_xasl_unpack_info);
	if (err_code != NO_ERROR)
	  {
	    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
	    return err_code;
	  }
	m_xasl = xasl_find_by_id (m_xasl_tree, m_ctx->root_xasl->header.id);
	pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
      }

    if (m_xasl == nullptr)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	return ER_FAILED;
      }

    m_xasl_state = qexec_deep_copy_xasl_state (&thread_ref, m_ctx->snapshot_xasl_state);
    if (m_xasl_state == nullptr)
      {
	if (er_errid () == NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (XASL_STATE));
	  }
	return ER_FAILED;
      }
    m_vd = &m_xasl_state->vd;
    m_xasl_state->xasl = m_ctx->uses_xasl_clone ? m_xasl_clone.xasl : m_xasl_tree;
    return NO_ERROR;
  }

  int initialize (cubthread::entry & thread_ref)
  {
    thread_ref.m_px_orig_thread_entry = m_parent_thread_p;
    thread_ref.conn_entry = m_parent_thread_p->conn_entry;
    thread_ref.tran_index = m_parent_thread_p->tran_index;
    thread_ref.on_trace = m_parent_thread_p->on_trace;

    if (perfmon_parallel_stats_needed (&thread_ref))
      {
	perfmon_initialize_parallel_stats (&thread_ref);
      }

    int err_code = clone_xasl (thread_ref);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    err_code = m_ctx->pre_exec_info.inject_precomp_into_clone (m_xasl, m_injected_precomps);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    err_code = m_ctx->pre_exec_info.bind_cte_lists (m_xasl_state->xasl, m_borrowed_ctes);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    XASL_NODE *cx = m_xasl;
    for (int i = 0; i < m_ctx->stage_level && cx != nullptr; i++)
      {
	cx = cx->scan_ptr;
      }
    if (cx == nullptr || cx->spec_list == nullptr || cx->spec_list->type != TARGET_HASH_PROBE)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	return ER_QPROC_INVALID_XASLNODE;
      }
    m_stage_xasl = cx;

    err_code = hjoin_upstream_init (m_ctx->query_entry->qctx, m_xasl, m_stage_xasl, &m_w_upstream);
    if (err_code == NO_ERROR)
      {
	err_code = hjoin_upstream_ensure_layout (&m_w_upstream);
      }
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    int downstream_depth = 0;
    err_code = hjoin_worker_open_chain (&thread_ref, m_xasl, m_stage_xasl->scan_ptr, m_ctx->root_xasl,
					&m_ctx->pre_exec_info, m_ctx->query_id, m_vd, &downstream_depth);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    if (downstream_depth > 0)
      {
	m_scan_func_ptr = (UINTPTR *) db_private_alloc (&thread_ref, (size_t) (downstream_depth + 1) * sizeof (UINTPTR));
	if (m_scan_func_ptr == nullptr)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		    (size_t) (downstream_depth + 1) * sizeof (UINTPTR));
	    return ER_OUT_OF_VIRTUAL_MEMORY;
	  }
	memset (m_scan_func_ptr, 0, (size_t) (downstream_depth + 1) * sizeof (UINTPTR));
      }

    qexec_nl_batch_arm_phase2 (&thread_ref, m_xasl, m_stage_xasl, m_xasl_state);

    bool started = m_ctx->is_buildvalue
      ? m_ctx->bv_rh->write_initialize (&thread_ref, m_xasl->outptr_list, m_xasl->proc.buildvalue.agg_list, m_vd,
					m_xasl)
      : m_ctx->list_rh->write_initialize (&thread_ref, m_xasl->outptr_list, m_xasl, m_vd);
    /* finalize () ends the handler of a start that failed, too */
    m_handlers_initialized = true;
    if (!started)
      {
	return ER_FAILED;
      }
    if (er_errid () != NO_ERROR)
      {
	return er_errid ();
      }
    return NO_ERROR;
  }

  bool emit_row (cubthread::entry & thread_ref)
  {
    HJOIN_TRACE_MARK mark;

    if (thread_ref.on_trace)
      {
	hjoin_trace_mark (&thread_ref, &mark);
      }
    bool ok = emit_row_work (thread_ref);
    if (thread_ref.on_trace)
      {
	hjoin_trace_add (&thread_ref, &mark, &m_own, -1);
      }
    return ok;
  }

  bool emit_row_work (cubthread::entry & thread_ref)
  {
    if (m_stage_xasl->scan_ptr == nullptr)
      {
	bool ok = m_ctx->is_buildvalue ? m_ctx->bv_rh->write (&thread_ref)
	  : m_ctx->list_rh->write (&thread_ref, m_xasl->outptr_list);
	if (!ok || m_ctx->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    if (!ok && m_ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	      {
		set_worker_error ();
	      }
	    return false;
	  }
	return true;
      }

    m_stage_xasl->scan_ptr->next_scan_on = false;
    if (qexec_reset_sa_inner_scan_block (&thread_ref, m_stage_xasl->scan_ptr) == S_ERROR)
      {
	set_worker_error ();
	return false;
      }
    if (m_stage_xasl->scan_ptr->memoize_storage != nullptr)
      {
	m_stage_xasl->scan_ptr->memoize_storage->set_key_changed ();
      }

    return join_rows (thread_ref);
  }

  bool join_rows (cubthread::entry & thread_ref)
  {
    SCAN_CODE xs = S_END;
    while ((xs = qexec_execute_scan_ptr (&thread_ref, m_stage_xasl->scan_ptr, m_xasl_state, m_scan_func_ptr))
	   == S_SUCCESS)
      {
	bool ok = m_ctx->is_buildvalue ? m_ctx->bv_rh->write (&thread_ref)
	  : m_ctx->list_rh->write (&thread_ref, m_xasl->outptr_list);
	if (!ok || m_ctx->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    if (!ok && m_ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	      {
		set_worker_error ();
	      }
	    return false;
	  }
      }
    if (xs == S_ERROR)
      {
	set_worker_error ();
	return false;
      }
    return true;
  }

  /* Probe one normal (non-reversed) probe spill record against ht_p (which may be nullptr for empty build LEFT/ANTI). */
  bool probe_one_normal (cubthread::entry & thread_ref, HASH_PROBE_SPEC_TYPE * spec, HJOIN_PROBE_STATE * wps,
			 HJOIN_BUILD_STATE * bs, HJOIN_HT * ht_p, HJOIN_REC_HDR * p_hdr, uint8_t * matched_slot,
			 bool is_final_chunk)
  {
    bool already_matched = (matched_slot != nullptr && *matched_slot != 0);
    if (already_matched && (wps->join_type == JOIN_SEMI || wps->join_type == JOIN_ANTI))
      {
	return true;
      }

    m_local_probe_rows++;

    if (ht_p == nullptr)
      {
	QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
	qfile_slot_set_tuple_ptr_and_layout (&p_rec, hjoin_rec_tuple (p_hdr), 0, &m_w_upstream.type_list);
	if (hjoin_upstream_restore (&thread_ref, &m_w_upstream, m_xasl, m_stage_xasl, &p_rec, m_xasl_state) != NO_ERROR)
	  {
	    set_worker_error ();
	    return false;
	  }
	hjoin_null_pad_val_list (m_stage_xasl->val_list);
	int pf = hjoin_probe_eval_post_filters (&thread_ref, m_stage_xasl, m_xasl_state);
	if (pf < 0)
	  {
	    set_worker_error ();
	    return false;
	  }
	if (pf > 0)
	  {
	    m_local_matched_rows++;
	    return emit_row (thread_ref);
	  }
	return true;
      }

    UINT32 ph32 = p_hdr->hash32;
    UINT64 ph64 = hjoin_mix64 (ph32);
    bool has_cand = (ht_p->n_entries > 0) && hjoin_ht_bucket_has_hash32 (ht_p, ph64, ph32);

    if (!has_cand)
      {
	if (!is_final_chunk || already_matched || (wps->join_type != JOIN_LEFT && wps->join_type != JOIN_ANTI))
	  {
	    return true;
	  }
	QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
	qfile_slot_set_tuple_ptr_and_layout (&p_rec, hjoin_rec_tuple (p_hdr), 0, &m_w_upstream.type_list);
	if (hjoin_upstream_restore (&thread_ref, &m_w_upstream, m_xasl, m_stage_xasl, &p_rec, m_xasl_state) != NO_ERROR)
	  {
	    set_worker_error ();
	    return false;
	  }
	hjoin_null_pad_val_list (m_stage_xasl->val_list);
	int pf = hjoin_probe_eval_post_filters (&thread_ref, m_stage_xasl, m_xasl_state);
	if (pf < 0)
	  {
	    set_worker_error ();
	    return false;
	  }
	if (pf > 0)
	  {
	    m_local_matched_rows++;
	    return emit_row (thread_ref);
	  }
	return true;
      }

    QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
    qfile_slot_set_tuple_ptr_and_layout (&p_rec, hjoin_rec_tuple (p_hdr), 0, &m_w_upstream.type_list);
    if (hjoin_upstream_restore (&thread_ref, &m_w_upstream, m_xasl, m_stage_xasl, &p_rec, m_xasl_state) != NO_ERROR)
      {
	set_worker_error ();
	return false;
      }

    UINT32 eval_h32 = 0;
    int krc = hjoin_probe_eval_keys (&thread_ref, spec, wps, m_vd, &eval_h32);
    if (krc < 0)
      {
	set_worker_error ();
	return false;
      }

    bool row_matched_now = false;
    if (krc > 0)
      {
	HJOIN_HT_ITER it = hjoin_ht_bucket_iter (ht_p, ph64);
	HJOIN_REC_HDR *e;
	while ((e = hjoin_ht_iter_next (&it)) != nullptr)
	  {
	    if (e->hash32 != ph32)
	      {
		continue;
	      }
	    int eq = hjoin_tuple_keys_equal (&bs->type_list, hjoin_rec_tuple (e), wps->key_domains, wps->key_cnt,
					     wps->probe_key_vals, wps->build_key_vals);
	    if (eq < 0)
	      {
		set_worker_error ();
		return false;
	      }
	    if (eq == 0)
	      {
		continue;
	      }

	    if (wps->build_val_cnt > 0
		&& hjoin_decode_build_payload (&bs->type_list, hjoin_rec_tuple (e), m_stage_xasl->val_list,
					       wps->build_val_pos, wps->build_val_cnt, true) != NO_ERROR)
	      {
		set_worker_error ();
		return false;
	      }

	    if (m_stage_xasl->during_join_pred != nullptr)
	      {
		DB_LOGICAL dj = eval_pred (&thread_ref, m_stage_xasl->during_join_pred, m_vd, nullptr);
		if (dj == V_ERROR)
		  {
		    set_worker_error ();
		    return false;
		  }
		if (dj != V_TRUE)
		  {
		    continue;
		  }
	      }

	    row_matched_now = true;
	    if (matched_slot != nullptr)
	      {
		*matched_slot = 1;
	      }
	    if (wps->join_type == JOIN_ANTI)
	      {
		break;
	      }

	    int pf = hjoin_probe_eval_post_filters (&thread_ref, m_stage_xasl, m_xasl_state);
	    if (pf < 0)
	      {
		set_worker_error ();
		return false;
	      }
	    if (pf > 0)
	      {
		m_local_matched_rows++;
		if (!emit_row (thread_ref))
		  {
		    return false;
		  }
		if (hjoin_probe_rebind_keys (&thread_ref, m_stage_xasl, spec, wps, m_vd,
					     hjoin_ht_iter_has_more (&it) && wps->join_type != JOIN_SEMI) != NO_ERROR)
		  {
		    set_worker_error ();
		    return false;
		  }
	      }

	    if (wps->join_type == JOIN_SEMI)
	      {
		break;
	      }
	  }
      }

    if (is_final_chunk && (wps->join_type == JOIN_LEFT || wps->join_type == JOIN_ANTI)
	&& !(row_matched_now || already_matched))
      {
	hjoin_null_pad_val_list (m_stage_xasl->val_list);
	int pf = hjoin_probe_eval_post_filters (&thread_ref, m_stage_xasl, m_xasl_state);
	if (pf < 0)
	  {
	    set_worker_error ();
	    return false;
	  }
	if (pf > 0)
	  {
	    m_local_matched_rows++;
	    return emit_row (thread_ref);
	  }
      }

    return true;
  }

  /* Probe one reversed build spill record against ht_p (which holds probe upstream tuples).
   * For LEFT/SEMI/ANTI, each ht_p entry carries a trailing 4-byte matched flag (plain write in small_parts,
   * check-before-write atomic in large_parts shared HT). */
  bool probe_one_reversed (cubthread::entry & thread_ref, HASH_PROBE_SPEC_TYPE * spec, HJOIN_PROBE_STATE * wps,
			   HJOIN_BUILD_STATE * bs, HJOIN_HT * ht_p, HJOIN_REC_HDR * b_hdr, bool atomic_match)
  {
    const JOIN_TYPE jtype = wps->join_type;
    assert (jtype == JOIN_INNER || jtype == JOIN_LEFT || jtype == JOIN_SEMI || jtype == JOIN_ANTI);
    m_local_probe_rows++;

    if (ht_p == nullptr || ht_p->n_entries == 0)
      {
	return true;
      }

    const bool track_matched = (jtype != JOIN_INNER);
    const bool is_semi_or_anti = (jtype == JOIN_SEMI || jtype == JOIN_ANTI);
    UINT32 bh32 = b_hdr->hash32;
    UINT64 bh64 = hjoin_mix64 (bh32);
    char *build_tpl = hjoin_rec_tuple (b_hdr);

    HJOIN_HT_ITER it = hjoin_ht_bucket_iter (ht_p, bh64);
    HJOIN_REC_HDR *pe;
    while ((pe = hjoin_ht_iter_next (&it)) != nullptr)
      {
	if (pe->hash32 != bh32)
	  {
	    continue;
	  }

	uint32_t *mflag = track_matched ? hjoin_rec_matched_flag (pe) : nullptr;
	if (is_semi_or_anti)
	  {
	    uint32_t cur = atomic_match ? __atomic_load_n (mflag, __ATOMIC_RELAXED) : *mflag;
	    if (cur != 0U)
	      {
		continue;
	      }
	  }

	QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
	qfile_slot_set_tuple_ptr_and_layout (&p_rec, hjoin_rec_tuple (pe), 0, &m_w_upstream.type_list);
	if (hjoin_upstream_restore (&thread_ref, &m_w_upstream, m_xasl, m_stage_xasl, &p_rec, m_xasl_state) != NO_ERROR)
	  {
	    set_worker_error ();
	    return false;
	  }

	UINT32 ph32 = 0;
	int krc = hjoin_probe_eval_keys (&thread_ref, spec, wps, m_vd, &ph32);
	if (krc < 0)
	  {
	    set_worker_error ();
	    return false;
	  }
	if (krc == 0)
	  {
	    continue;
	  }

	int eq = hjoin_tuple_keys_equal (&bs->type_list, build_tpl, wps->key_domains, wps->key_cnt,
					 wps->probe_key_vals, wps->build_key_vals);
	if (eq < 0)
	  {
	    set_worker_error ();
	    return false;
	  }
	if (eq == 0)
	  {
	    continue;
	  }

	if (wps->build_val_cnt > 0
	    && hjoin_decode_build_payload (&bs->type_list, build_tpl, m_stage_xasl->val_list, wps->build_val_pos,
					   wps->build_val_cnt, true) != NO_ERROR)
	  {
	    set_worker_error ();
	    return false;
	  }

	if (m_stage_xasl->during_join_pred != nullptr)
	  {
	    DB_LOGICAL dj = eval_pred (&thread_ref, m_stage_xasl->during_join_pred, m_vd, nullptr);
	    if (dj == V_ERROR)
	      {
		set_worker_error ();
		return false;
	      }
	    if (dj != V_TRUE)
	      {
		continue;
	      }
	  }

	if (track_matched)
	  {
	    if (jtype == JOIN_SEMI)
	      {
		if (atomic_match)
		  {
		    if (__atomic_exchange_n (mflag, 1U, __ATOMIC_RELAXED) != 0U)
		      {
			continue;
		      }
		  }
		else
		  {
		    if (*mflag != 0U)
		      {
			continue;
		      }
		    *mflag = 1U;
		  }
	      }
	    else
	      {
		if (atomic_match)
		  {
		    if (__atomic_load_n (mflag, __ATOMIC_RELAXED) == 0U)
		      {
			__atomic_store_n (mflag, 1U, __ATOMIC_RELAXED);
		      }
		  }
		else
		  {
		    *mflag = 1U;
		  }
		if (jtype == JOIN_ANTI)
		  {
		    continue;
		  }
	      }
	  }

	int pf = hjoin_probe_eval_post_filters (&thread_ref, m_stage_xasl, m_xasl_state);
	if (pf < 0)
	  {
	    set_worker_error ();
	    return false;
	  }
	if (pf > 0)
	  {
	    m_local_matched_rows++;
	    if (!emit_row (thread_ref))
	      {
		return false;
	      }
	  }
      }
    return true;
  }

  /* Emit unmatched preserved probe rows (matched == 0) from reversed LEFT/ANTI ht_p buckets [b_start, b_end). */
  bool emit_unmatched_bucket_range (cubthread::entry & thread_ref, HJOIN_HT * ht_p, size_t b_start, size_t b_end)
  {
    if (ht_p == nullptr || ht_p->n_entries == 0)
      {
	return true;
      }

    UINT64 cnt = 0;
    bool continue_checking = false;
    for (size_t b = b_start; b < b_end; b++)
      {
	if (ht_p->buckets[b] == 0)
	  {
	    continue;
	  }
	HJOIN_HT_ITER it;
	it.state = ht_p->buckets[b];
	HJOIN_REC_HDR *pe;
	while ((pe = hjoin_ht_iter_next (&it)) != nullptr)
	  {
	    if ((*hjoin_rec_matched_flag (pe)) != 0U)
	      {
		continue;
	      }
	    UINT64 cur_cnt = cnt++;
	    if ((cur_cnt & 63ULL) == 0)
	      {
		if (m_ctx->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
		  {
		    return false;
		  }
		if ((cur_cnt & 255ULL) == 0
		    && logtb_is_interrupted_tran (&thread_ref, false, &continue_checking, thread_ref.tran_index))
		  {
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
		    m_ctx->err_messages.move_top_error_message_to_this ();
		    m_ctx->interrupt.set_code (
		      parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
		    return false;
		  }
	      }

	    QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
	    qfile_slot_set_tuple_ptr_and_layout (&p_rec, hjoin_rec_tuple (pe), 0, &m_w_upstream.type_list);
	    if (hjoin_upstream_restore (&thread_ref, &m_w_upstream, m_xasl, m_stage_xasl, &p_rec, m_xasl_state)
		!= NO_ERROR)
	      {
		set_worker_error ();
		return false;
	      }
	    hjoin_null_pad_val_list (m_stage_xasl->val_list);
	    int pf = hjoin_probe_eval_post_filters (&thread_ref, m_stage_xasl, m_xasl_state);
	    if (pf < 0)
	      {
		set_worker_error ();
		return false;
	      }
	    if (pf > 0)
	      {
		m_local_matched_rows++;
		if (!emit_row (thread_ref))
		  {
		    return false;
		  }
	      }
	  }
      }
    return true;
  }

  bool probe_small_part_outer (cubthread::entry & thread_ref, HASH_PROBE_SPEC_TYPE * spec, HJOIN_PROBE_STATE * wps,
			       HJOIN_BUILD_STATE * bs, const hjoin_part_data * outer_data, HJOIN_HT * local_ht,
			       bool reversed, uint8_t * bm, size_t bm_size, bool is_final_chunk)
  {
    HJOIN_PART_SCANNER sc;
    hjoin_part_scan_open (&sc, bs->qctx, outer_data);
    HJOIN_REC_HDR *rec = nullptr;
    SCAN_CODE rsc = S_END;
    UINT64 cnt = 0;
    bool ok = true;
    bool continue_checking = false;

    while (ok && (rsc = hjoin_part_scan_next (&thread_ref, &sc, &rec)) == S_SUCCESS)
      {
	UINT64 cur_cnt = cnt++;
	if ((cur_cnt & 63ULL) == 0)
	  {
	    if (m_ctx->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	      {
		ok = false;
		break;
	      }
	    if ((cur_cnt & 255ULL) == 0
		&& logtb_is_interrupted_tran (&thread_ref, false, &continue_checking, thread_ref.tran_index))
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
		m_ctx->err_messages.move_top_error_message_to_this ();
		m_ctx->interrupt.set_code (
		  parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
		ok = false;
		break;
	      }
	  }
	uint8_t *mslot = (bm != nullptr && cur_cnt < bm_size) ? &bm[cur_cnt] : nullptr;
	ok = reversed ? probe_one_reversed (thread_ref, spec, wps, bs, local_ht, rec, false)
	  : probe_one_normal (thread_ref, spec, wps, bs, local_ht, rec, mslot, is_final_chunk);
      }

    hjoin_part_scan_close (&thread_ref, &sc);
    if (ok && rsc == S_ERROR)
      {
	set_worker_error ();
	ok = false;
      }
    if (ok && reversed && (wps->join_type == JOIN_LEFT || wps->join_type == JOIN_ANTI)
	&& m_ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
      {
	ok = emit_unmatched_bucket_range (thread_ref, local_ht, 0, local_ht->n_buckets);
      }
    hjoin_null_pad_val_list (m_stage_xasl->val_list);
    return ok;
  }

  void run_small_parts_wave (cubthread::entry & thread_ref)
  {
    HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (m_stage_xasl->spec_list);
    HJOIN_PROBE_STATE *wps = spec->probe_state;
    HJOIN_BUILD_STATE *bs = wps->build_state;
    const cubmem::vector<hjoin_p2_part> & parts = *m_ctx->small_parts;
    size_t n_parts = parts.size ();
    bool stop = false;

    while (!stop)
      {
	if (m_ctx->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    break;
	  }
	bool continue_checking = false;
	if (logtb_is_interrupted_tran (&thread_ref, false, &continue_checking, thread_ref.tran_index))
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	    m_ctx->err_messages.move_top_error_message_to_this ();
	    m_ctx->interrupt.set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
	    break;
	  }

	size_t idx = m_ctx->next_small_part.fetch_add (1, std::memory_order_relaxed);
	if (idx >= n_parts)
	  {
	    break;
	  }

	const hjoin_p2_part & part = parts[idx];
	UINT64 cur_lim = hjoin_cur_limit (bs, bs->mem_limit);
	UINT64 part_budget = (cur_lim > 0) ? (cur_lim / (UINT64) MAX (m_ctx->num_workers, 1)) : 0ULL;

	if (part.build_part.total_tuples == 0)
	  {
	    if (!probe_small_part_outer (thread_ref, spec, wps, bs, &part.probe_part, nullptr, false, nullptr, 0, true))
	      {
		stop = true;
	      }
	    continue;
	  }

	const hjoin_part_data *inner_data = part.reversed ? &part.probe_part : &part.build_part;
	const hjoin_part_data *outer_data = part.reversed ? &part.build_part : &part.probe_part;
	if (part.reversed)
	  {
	    m_local_reversed = true;
	  }

	HJOIN_PART_SCANNER inner_scan;
	hjoin_part_scan_open (&inner_scan, bs->qctx, inner_data);
	HJOIN_REC_HDR *lookahead = nullptr;
	SCAN_CODE isc = hjoin_part_scan_next (&thread_ref, &inner_scan, &lookahead);
	if (isc == S_ERROR)
	  {
	    hjoin_part_scan_close (&thread_ref, &inner_scan);
	    set_worker_error ();
	    stop = true;
	    break;
	  }

	bool inner_eof = (isc == S_END);
	UINT64 rem_tuples = inner_data->total_tuples;
	cubmem::vector<uint8_t> matched_bm (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));

	while (!inner_eof && !stop)
	  {
	    if (m_ctx->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	      {
		stop = true;
		break;
	      }
	    if (logtb_is_interrupted_tran (&thread_ref, false, &continue_checking, thread_ref.tran_index))
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
		m_ctx->err_messages.move_top_error_message_to_this ();
		m_ctx->interrupt.set_code (
		  parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
		stop = true;
		break;
	      }

	    HJOIN_HT *local_ht = nullptr;
	    bool track_matched = (part.reversed && wps->join_type != JOIN_INNER);
	    if (hjoin_p2_load_ht_chunk (&thread_ref, wps->build_state->qctx, &inner_scan, &lookahead, &inner_eof,
					rem_tuples, part_budget, track_matched, &local_ht) != NO_ERROR)
	      {
		set_worker_error ();
		stop = true;
		break;
	      }
	    size_t local_ht_bytes = local_ht->resident_bytes;
	    if (bs->wm_area.registered && local_ht_bytes > 0)
	      {
		workmem_area_add_used_concurrent (&bs->wm_area, (int64_t) local_ht_bytes);
	      }
	    rem_tuples = (rem_tuples >= local_ht->n_entries) ? (rem_tuples - local_ht->n_entries) : 0ULL;

	    /* Allocate matched bitmap lazily only when actual HT memory exceeds part_budget and spills to >1 chunk. */
	    if (!inner_eof && matched_bm.empty () && !part.reversed
		&& (wps->join_type == JOIN_LEFT || wps->join_type == JOIN_SEMI || wps->join_type == JOIN_ANTI))
	      {
		try
		  {
		    matched_bm.assign ((size_t) outer_data->total_tuples, 0);
		  }
		catch (const std::bad_alloc &)
		  {
		    if (bs->wm_area.registered && local_ht_bytes > 0)
		      {
			workmem_area_add_used_concurrent (&bs->wm_area, -((int64_t) local_ht_bytes));
		      }
		    hjoin_ht_destroy (local_ht);
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			    (size_t) outer_data->total_tuples);
		    set_worker_error ();
		    stop = true;
		    break;
		  }
	      }

	    uint8_t *bm = matched_bm.empty () ? nullptr : matched_bm.data ();
	    if (!probe_small_part_outer (thread_ref, spec, wps, bs, outer_data, local_ht, part.reversed, bm,
					 matched_bm.size (), inner_eof))
	      {
		stop = true;
	      }
	    if (bs->wm_area.registered && local_ht_bytes > 0)
	      {
		workmem_area_add_used_concurrent (&bs->wm_area, -((int64_t) local_ht_bytes));
	      }
	    hjoin_ht_destroy (local_ht);
	  }

	hjoin_part_scan_close (&thread_ref, &inner_scan);
      }

    if (!stop && m_ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT
	&& m_stage_xasl->scan_ptr != nullptr && qexec_nl_batch_flush_worker (m_stage_xasl))
      {
	HJOIN_TRACE_MARK mark;
	hjoin_trace_mark (&thread_ref, &mark);
	(void) join_rows (thread_ref);
	hjoin_trace_add (&thread_ref, &mark, &m_own, -1);
      }
    hjoin_null_pad_val_list (m_stage_xasl->val_list);
  }

  void run_large_pages_wave (cubthread::entry & thread_ref)
  {
    HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (m_stage_xasl->spec_list);
    HJOIN_PROBE_STATE *wps = spec->probe_state;
    HJOIN_BUILD_STATE *bs = wps->build_state;
    HJOIN_HT *ht_p = m_ctx->wave_ht;
    bool reversed = m_ctx->wave_reversed;
    bool use_bm = (!reversed && m_ctx->wave_is_multi_chunk && !m_ctx->page_matched.empty ());
    size_t n_pages = m_ctx->pages.size ();
    bool stop = false;

    while (!stop)
      {
	if (m_ctx->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    break;
	  }

	bool continue_checking = false;
	if (logtb_is_interrupted_tran (&thread_ref, false, &continue_checking, thread_ref.tran_index))
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	    m_ctx->err_messages.move_top_error_message_to_this ();
	    m_ctx->interrupt.set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
	    break;
	  }

	size_t page_idx = m_ctx->next_page.fetch_add (1, std::memory_order_relaxed);
	if (page_idx >= n_pages)
	  {
	    break;
	  }

	const hjoin_p2_page_ref & ref = m_ctx->pages[page_idx];
	PAGE_PTR pg = qmgr_get_old_page_read_only (&thread_ref, CONST_CAST (VPID *, &ref.vpid), ref.tfile);
	if (pg == nullptr)
	  {
	    set_worker_error ();
	    break;
	  }

	const HJOIN_SPILL_PAGE_HDR *hdr = hjoin_spill_page_hdr (pg);
	if (hdr->tuple_cnt == 0 || hdr->used_bytes == 0)
	  {
	    qmgr_free_old_page (&thread_ref, pg, ref.tfile);
	    continue;
	  }

	uint8_t *bm = nullptr;
	if (use_bm)
	  {
	    cubmem::vector<uint8_t> & pbm = m_ctx->page_matched[page_idx];
	    if (pbm.size () < (size_t) hdr->tuple_cnt)
	      {
		try
		  {
		    pbm.assign ((size_t) hdr->tuple_cnt, 0);
		  }
		catch (const std::bad_alloc &)
		  {
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) hdr->tuple_cnt);
		    set_worker_error ();
		    qmgr_free_old_page (&thread_ref, pg, ref.tfile);
		    stop = true;
		    break;
		  }
	      }
	    bm = pbm.data ();
	  }

	if (unlikely ((hdr->flags & HJOIN_SPAGE_OVERFLOW_HEAD) != 0))
	  {
	    HJOIN_REC_HDR *ovf_rec = nullptr;
	    if (hjoin_part_read_page_overflow (&thread_ref, m_ctx->query_entry->qctx, pg, ref.tfile, &m_ovf_buf,
					       &m_ovf_cap, &ovf_rec) != NO_ERROR)
	      {
		set_worker_error ();
		qmgr_free_old_page (&thread_ref, pg, ref.tfile);
		stop = true;
		break;
	      }
	    bool ok = reversed ? probe_one_reversed (thread_ref, spec, wps, bs, ht_p, ovf_rec, true)
	      : probe_one_normal (thread_ref, spec, wps, bs, ht_p, ovf_rec, (bm != nullptr) ? &bm[0] : nullptr,
				  m_ctx->wave_is_final_chunk);
	    qmgr_free_old_page (&thread_ref, pg, ref.tfile);
	    if (!ok)
	      {
		stop = true;
		break;
	      }
	    continue;
	  }

	char *base = hjoin_spill_page_data (pg);
	UINT32 off = 0;
	UINT32 used = hdr->used_bytes;
	UINT32 t = 0;

	while (off < used && !stop)
	  {
	    HJOIN_REC_HDR *rec = (HJOIN_REC_HDR *) (base + off);
	    UINT32 tsz = hjoin_rec_tuple_size (rec);
	    off += (UINT32) hjoin_rec_total_bytes (tsz);

	    if ((t & 63U) == 0
		&& m_ctx->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	      {
		stop = true;
		break;
	      }

	    bool ok = reversed ? probe_one_reversed (thread_ref, spec, wps, bs, ht_p, rec, true)
	      : probe_one_normal (thread_ref, spec, wps, bs, ht_p, rec, (bm != nullptr) ? &bm[t] : nullptr,
				  m_ctx->wave_is_final_chunk);
	    if (!ok)
	      {
		stop = true;
		break;
	      }
	    t++;
	  }

	qmgr_free_old_page (&thread_ref, pg, ref.tfile);
      }

    if (!stop && m_ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT
	&& m_stage_xasl->scan_ptr != nullptr && qexec_nl_batch_flush_worker (m_stage_xasl))
      {
	HJOIN_TRACE_MARK mark;
	hjoin_trace_mark (&thread_ref, &mark);
	(void) join_rows (thread_ref);
	hjoin_trace_add (&thread_ref, &mark, &m_own, -1);
      }

    hjoin_null_pad_val_list (m_stage_xasl->val_list);
  }

  void run_unmatched_wave (cubthread::entry & thread_ref)
  {
    HJOIN_HT *ht_p = m_ctx->wave_ht;
    size_t n_buckets = (ht_p != nullptr) ? ht_p->n_buckets : 0;
    bool stop = false;
    const size_t stride = 64;

    while (!stop)
      {
	if (m_ctx->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    break;
	  }
	size_t b_start = m_ctx->next_bucket.fetch_add (stride, std::memory_order_relaxed);
	if (b_start >= n_buckets)
	  {
	    break;
	  }
	size_t b_end = MIN (b_start + stride, n_buckets);
	if (!emit_unmatched_bucket_range (thread_ref, ht_p, b_start, b_end))
	  {
	    stop = true;
	    break;
	  }
      }

    if (!stop && m_ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT
	&& m_stage_xasl->scan_ptr != nullptr && qexec_nl_batch_flush_worker (m_stage_xasl))
      {
	HJOIN_TRACE_MARK mark;
	hjoin_trace_mark (&thread_ref, &mark);
	(void) join_rows (thread_ref);
	hjoin_trace_add (&thread_ref, &mark, &m_own, -1);
      }

    hjoin_null_pad_val_list (m_stage_xasl->val_list);
  }

  void run_one_wave (cubthread::entry & thread_ref)
  {
    if (m_ctx->wave_mode == HJOIN_P2_WAVE_SMALL_PARTS)
      {
	run_small_parts_wave (thread_ref);
      }
    else if (m_ctx->wave_mode == HJOIN_P2_WAVE_UNMATCHED)
      {
	run_unmatched_wave (thread_ref);
      }
    else
      {
	run_large_pages_wave (thread_ref);
      }
  }

  /* A worker that stopped early (its LIMIT quota is full, a row failed) left its inner scans where they stopped, and a
   * fixed heap scan among them still holds its page. Let it go before the barrier: the leader waits there for every
   * worker, and a sibling worker that queues for the page behind a writer waiting for it never arrives */
  void release_chain_pages (cubthread::entry & thread_ref)
  {
    for (XASL_NODE * xptr = m_stage_xasl->scan_ptr; xptr != nullptr; xptr = xptr->scan_ptr)
      {
	ACCESS_SPEC_TYPE *specp = xptr->spec_list;
	if (specp != nullptr && specp->type != TARGET_HASH_PROBE && xptr->curr_spec != nullptr
	    && specp->s_id.type == S_HEAP_SCAN && specp->s_id.s.hsid.scan_cache.page_watcher.pgptr != NULL)
	  {
	    pgbuf_ordered_unfix (&thread_ref, &specp->s_id.s.hsid.scan_cache.page_watcher);
	  }
      }
  }

  void wave_loop (cubthread::entry & thread_ref)
  {
    UINT64 my_gen = 0;

    for (;;)
      {
	/* the leader waits here for every worker: a page held across the wait can wait for a writer that waits for it */
	assert (!pgbuf_holds_heap_or_btree_page (&thread_ref));
	{
	  std::unique_lock<std::mutex> lk (m_ctx->wave_mu);
	  m_ctx->wave_cv.wait (lk, [&] () { return m_ctx->wave_gen != my_gen || m_ctx->stage_done; });
	  if (m_ctx->stage_done)
	    {
	      break;
	    }
	  my_gen = m_ctx->wave_gen;
	}

	/* on every way out: the leader waits for the count without a time limit */
	auto pending_guard = make_scope_exit ([this] ()
					      {
						std::lock_guard<std::mutex> lk (m_ctx->wave_mu);
						m_ctx->wave_pending--;
						if (m_ctx->wave_pending == 0)
						  {
						    m_ctx->done_cv.notify_one ();
						  }
					      });
	if (m_finalized)
	  {
	    /* it failed in an earlier wave, and only answers until the stage ends */
	    continue;
	  }
	try
	  {
	    HJOIN_TRACE_MARK mark;
	    hjoin_trace_mark (&thread_ref, &mark);
	    run_one_wave (thread_ref);
	    hjoin_trace_add (&thread_ref, &mark, &m_own, 1);
	    release_chain_pages (thread_ref);
	  }
	catch (const std::bad_alloc &)
	  {
	    /* before the count: the error, which the leader looks for, and the pages, which a sibling may wait for */
	    cubmem::ensure_out_of_memory_error ();
	    set_worker_error ();
	    finalize (thread_ref);
	    pgbuf_unfix_all (&thread_ref);
	  }
      }
  }

  void finalize (cubthread::entry & thread_ref)
  {
    THREAD_ENTRY *main_thread_p = thread_get_main_thread (m_parent_thread_p);

    hjoin_qctx_free (m_ctx->query_entry->qctx, m_ovf_buf);
    m_ovf_buf = nullptr;
    m_ovf_cap = 0;

    if (m_scan_func_ptr != nullptr)
      {
	db_private_free_and_init (&thread_ref, m_scan_func_ptr);
      }

    bool handlers_init = m_handlers_initialized;
    m_handlers_initialized = false;
    if (handlers_init)
      {
	try
	  {
	    if (m_ctx->is_buildvalue)
	      {
		m_ctx->bv_rh->write_finalize (&thread_ref);
	      }
	    else
	      {
		m_ctx->list_rh->write_finalize (&thread_ref);
	      }
	  }
	catch (const std::bad_alloc &)
	  {
	    cubmem::ensure_out_of_memory_error ();
	    set_worker_error ();
	  }
      }

    if (!m_stats_merged)
      {
	m_stats_merged = true;
	std::lock_guard<std::mutex> lk (m_ctx->stat_mu);
	m_ctx->p2_probe_rows += m_local_probe_rows;
	m_ctx->p2_matched_rows += m_local_matched_rows;
	m_ctx->p2_work.fetches += m_own.fetches;
	m_ctx->p2_work.ioreads += m_own.ioreads;
	hjoin_stat_range_add (&m_ctx->p2_usec, (UINT64) MAX (m_own.usec, 0), m_ctx->p2_merged++ == 0);
	if (m_local_reversed)
	  {
	    m_ctx->p2_reversed = true;
	  }
      }

    hjoin_upstream_clear (&m_w_upstream);

    if (m_xasl != nullptr)
      {
	parallel_query::interrupt::interrupt_code code = m_ctx->interrupt.get_code ();
	bool has_err = (code != parallel_query::interrupt::interrupt_code::NO_INTERRUPT
			&& code != parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED);

	hjoin_probe_unbind_worker_chain (&thread_ref, m_xasl, m_ctx->root_xasl, has_err);

	for (XASL_NODE * xptr = (m_stage_xasl != nullptr) ? m_stage_xasl->scan_ptr : nullptr; xptr != nullptr;
	     xptr = xptr->scan_ptr)
	  {
	    ACCESS_SPEC_TYPE *specp = xptr->spec_list;
	    if (specp == nullptr || specp->type == TARGET_HASH_PROBE)
	      {
		continue;
	      }
	    if (xptr->curr_spec != nullptr)
	      {
		scan_end_scan (&thread_ref, &specp->s_id);
		scan_close_scan (&thread_ref, &specp->s_id);
		xptr->curr_spec = nullptr;
	      }
	    if (specp->type == TARGET_CLASS && specp->parts != nullptr)
	      {
		specp->curent = nullptr;
	      }
	    if (specp->type == TARGET_CLASS && specp->indexptr != nullptr)
	      {
		BTID_COPY (&specp->indexptr->btid, &specp->btid);
	      }
	  }
      }

    if (m_xasl_state != nullptr)
      {
	qexec_free_xasl_state (&thread_ref, m_xasl_state);
	m_xasl_state = nullptr;
      }

    parallel_scan::pre_execution_info::restore_precomp_in_clone (m_injected_precomps);
    parallel_scan::pre_execution_info::restore_cte_lists (m_borrowed_ctes);
    if (m_xasl_tree != nullptr)
      {
	qexec_clear_worker_xasl (&thread_ref, m_xasl_tree, m_xasl);
	m_xasl_tree = nullptr;
	m_xasl = nullptr;
      }
    else if (m_xasl != nullptr)
      {
	qexec_clear_xasl (&thread_ref, m_xasl, true, false);
	m_xasl = nullptr;
      }

    pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
    if (m_ctx->uses_xasl_clone)
      {
	if (m_xasl_clone.xasl != nullptr)
	  {
	    xcache_retire_clone (&thread_ref, m_xasl_cache_entry, &m_xasl_clone);
	    m_xasl_clone.xasl = nullptr;
	  }
	if (m_xasl_cache_entry != nullptr)
	  {
	    xcache_unfix (&thread_ref, m_xasl_cache_entry);
	    m_xasl_cache_entry = nullptr;
	  }
      }
    else if (m_xasl_unpack_info != nullptr)
      {
	free_xasl_unpack_info (&thread_ref, m_xasl_unpack_info);
	m_xasl_unpack_info = nullptr;
      }
    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);

    if (thread_ref.m_px_stats != nullptr)
      {
	pthread_mutex_lock (&main_thread_p->m_px_stats_mutex);
	if (m_ctx->px_stats == nullptr)
	  {
	    m_ctx->px_stats =
	      (UINT64 *) hjoin_qctx_calloc_for (m_ctx->query_entry->qctx, perfmon_get_number_of_statistic_values (),
					    sizeof (UINT64), "statistics of a hash join worker");
	  }
	if (m_ctx->px_stats != nullptr)
	  {
	    perfmon_merge_values (m_ctx->px_stats, thread_ref.m_px_stats);
	  }
	perfmon_destroy_parallel_stats (&thread_ref);
	pthread_mutex_unlock (&main_thread_p->m_px_stats_mutex);
      }

    m_finalized = true;
  }

  THREAD_ENTRY *m_parent_thread_p;
  workmem_query_account_t *m_workmem_account;
  hjoin_p2_px_ctx *m_ctx;
  XASL_NODE *m_xasl_tree;
  XASL_NODE *m_xasl;
  XASL_NODE *m_stage_xasl;
  XASL_UNPACK_INFO *m_xasl_unpack_info;
  XASL_CACHE_ENTRY *m_xasl_cache_entry;
  XASL_CLONE m_xasl_clone;
  XASL_STATE *m_xasl_state;
  VAL_DESCR *m_vd;
  UINTPTR *m_scan_func_ptr;
  HJOIN_UPSTREAM_TUPLE m_w_upstream;
  char *m_ovf_buf;
  size_t m_ovf_cap;
  bool m_handlers_initialized;
  bool m_finalized;
  bool m_stats_merged;
  bool m_local_reversed;
  UINT64 m_local_probe_rows;
  UINT64 m_local_matched_rows;
  HJOIN_TRACE_WORK m_own;
  parallel_scan::px_sh_vec<parallel_scan::pre_execution_info::injected_precomp> m_injected_precomps;
  parallel_scan::px_sh_vec<parallel_scan::pre_execution_info::borrowed_cte> m_borrowed_ctes;
};

static int
hjoin_p2_px_collect_part_pages (THREAD_ENTRY * thread_p, const hjoin_part_data * data,
				cubmem::vector<hjoin_p2_page_ref> & out_pages)
{
  out_pages.clear ();
  if (data == nullptr || data->total_tuples == 0)
    {
      return NO_ERROR;
    }

  try
    {
      out_pages.reserve ((size_t) data->total_pages);
      for (size_t si = 0; si < data->segs.size (); si++)
	{
	  const HJOIN_PART_SEG & seg = data->segs[si];
	  VPID vpid = seg.first_vpid;
	  while (!VPID_ISNULL (&vpid))
	    {
	      PAGE_PTR pg = qmgr_get_old_page_read_only (thread_p, &vpid, seg.tfile);
	      if (pg == nullptr)
		{
		  out_pages.clear ();
		  return ER_FAILED;
		}
	      hjoin_p2_page_ref ref;
	      ref.vpid = vpid;
	      ref.tfile = seg.tfile;
	      out_pages.push_back (ref);
	      vpid = hjoin_spill_page_hdr (pg)->next_vpid;
	      qmgr_free_old_page (thread_p, pg, seg.tfile);
	    }
	}
    }
  catch (const std::bad_alloc &)
    {
      out_pages.clear ();
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_p2_page_ref));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  return NO_ERROR;
}
/* *INDENT-ON* */

static void
hjoin_p2_px_destroy (THREAD_ENTRY * thread_p, hjoin_p2_px_ctx * ctx)
{
  if (ctx == nullptr)
    {
      return;
    }
  if (ctx->worker_manager != nullptr)
    {
      ctx->worker_manager->release_workers ();
      ctx->worker_manager = nullptr;
    }
  workmem_query_ctx_t *qctx = (ctx->query_entry != nullptr) ? ctx->query_entry->qctx : nullptr;
  if (ctx->list_rh != nullptr)
    {
      ctx->list_rh->read_finalize (thread_p);
      hjoin_qctx_delete (qctx, ctx->list_rh);
      ctx->list_rh = nullptr;
    }
  if (ctx->bv_rh != nullptr)
    {
      if (ctx->is_buildvalue && ctx->bv_borrowed)
	{
	  (void) ctx->bv_rh->rehome_agg_list (thread_p, parallel_scan::agg_rehome_dir::DISCARD);
	  ctx->bv_borrowed = false;
	}
      ctx->bv_rh->read_finalize (thread_p);
      hjoin_qctx_delete (qctx, ctx->bv_rh);
      ctx->bv_rh = nullptr;
    }
  if (ctx->snapshot_xasl_state != nullptr)
    {
      qexec_free_xasl_state (thread_p, ctx->snapshot_xasl_state);
      ctx->snapshot_xasl_state = nullptr;
    }
  if (ctx->px_stats != nullptr)
    {
      hjoin_qctx_free (qctx, ctx->px_stats);
      ctx->px_stats = nullptr;
    }
  hjoin_qctx_delete (qctx, ctx);
  if (qctx != nullptr)
    {
      workmem_qctx_detach (qctx);
    }
}

/* *INDENT-OFF* */
static int
hjoin_p2_px_try_start (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl, int stage_level,
		       XASL_STATE * xasl_state, UINT64 total_pages, hjoin_p2_px_ctx ** out_ctx)
{
  *out_ctx = nullptr;

  if (root_xasl == nullptr || stage_xasl == nullptr || stage_xasl->spec_list == nullptr
      || root_xasl->max_iterations != -1 || !XASL_IS_FLAGED (root_xasl, XASL_HASH_PROBE_EXCHANGE_ELIGIBLE))
    {
      return NO_ERROR;
    }
  if (ACCESS_SPEC_IS_FLAGED (stage_xasl->spec_list, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN))
    {
      return NO_ERROR;
    }
  if (root_xasl->parallelism == 0 || root_xasl->parallelism == 1)
    {
      return NO_ERROR;
    }
  if (root_xasl->parallelism < 0 && prm_get_integer_value (PRM_ID_PARALLELISM) < 2)
    {
      return NO_ERROR;
    }
  if (parallel_query::is_under_system_operation ())
    {
      return NO_ERROR;
    }
  if (root_xasl->type == BUILDVALUE_PROC && root_xasl->proc.buildvalue.agg_list == nullptr)
    {
      return NO_ERROR;
    }
  if (root_xasl->type != BUILDLIST_PROC && root_xasl->type != BUILDVALUE_PROC && root_xasl->type != HASHBUILD_PROC)
    {
      return NO_ERROR;
    }

  int deg = (int) parallel_query::compute_parallel_degree (parallel_query::parallel_type::HASH_JOIN, total_pages,
							   root_xasl->parallelism);
  if (deg < 2)
    {
      return NO_ERROR;
    }

  QMGR_QUERY_ENTRY *qentry = qmgr_get_query_entry (thread_p, xasl_state->query_id, thread_p->tran_index);
  if (qentry == nullptr)
    {
      return NO_ERROR;
    }

  int sha_nz = qentry->xasl_id.sha1.h[0] | qentry->xasl_id.sha1.h[1] | qentry->xasl_id.sha1.h[2]
    | qentry->xasl_id.sha1.h[3] | qentry->xasl_id.sha1.h[4];
  if (sha_nz == 0 && qentry->xasl_unpack_info == nullptr)
    {
      return NO_ERROR;
    }

  parallel_query::worker_manager *wm = parallel_query::worker_manager::try_reserve_workers (deg);
  if (wm == nullptr)
    {
      return NO_ERROR;
    }
  int w_cnt = wm->get_reserved_workers ();
  if (w_cnt < 2)
    {
      wm->release_workers ();
      return NO_ERROR;
    }

  workmem_query_ctx_t *qctx = qentry->qctx;
  assert (qctx != nullptr);
  workmem_qctx_attach (qctx);

  hjoin_p2_px_ctx *ctx = nullptr;
  try
    {
      ctx = hjoin_qctx_new (qctx, hjoin_p2_px_ctx, cubmem::qctx_heap_id (qctx, SHMEM_ID_QUERY_MGR));
    }
  catch (const std::bad_alloc &)
    {
      ctx = nullptr;
    }
  if (ctx == nullptr)
    {
      workmem_qctx_detach (qctx);
      wm->release_workers ();
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_p2_px_ctx));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  ctx->root_xasl = root_xasl;
  ctx->stage_xasl = stage_xasl;
  ctx->stage_level = stage_level;
  ctx->query_id = xasl_state->query_id;
  ctx->is_buildvalue = (root_xasl->type == BUILDVALUE_PROC);
  ctx->uses_xasl_clone = (sha_nz != 0);
  ctx->num_workers = w_cnt;
  ctx->query_entry = qentry;
  ctx->worker_manager = wm;

  ctx->snapshot_xasl_state = qexec_deep_copy_xasl_state (thread_p, xasl_state);
  if (ctx->snapshot_xasl_state == nullptr)
    {
      hjoin_p2_px_destroy (thread_p, ctx);
      if (er_errid () == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (XASL_STATE));
	}
      return ER_FAILED;
    }

  if (thread_p->m_px_orig_thread_entry == nullptr)
    {
      thread_p->m_px_orig_thread_entry = thread_p;
    }

  if (ctx->pre_exec_info.capture_precomp_vals (root_xasl) != NO_ERROR)
    {
      hjoin_p2_px_destroy (thread_p, ctx);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  if (xasl_state != nullptr && xasl_state->xasl != nullptr)
    {
      if (ctx->pre_exec_info.capture_cte_lists (xasl_state->xasl) != NO_ERROR)
	{
	  hjoin_p2_px_destroy (thread_p, ctx);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }
  if (stage_xasl->scan_ptr != nullptr)
    {
      if (ctx->pre_exec_info.capture_pre_execution_info (stage_xasl->scan_ptr) != NO_ERROR)
	{
	  hjoin_p2_px_destroy (thread_p, ctx);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  ctx->interrupt.clear ();

  if (ctx->is_buildvalue)
    {
      try
	{
	  ctx->bv_rh = hjoin_qctx_new (qctx,
				       parallel_scan::result_handler<parallel_scan::RESULT_TYPE::BUILDVALUE_OPT>,
				       ctx->query_id, &ctx->interrupt,
				       &ctx->err_messages, w_cnt,
				       root_xasl->proc.buildvalue.agg_list,
				       cubmem::qctx_heap_id (qctx, SHMEM_ID_QUERY_MGR));
	}
      catch (const std::bad_alloc &)
	{
	  ctx->bv_rh = nullptr;
	}
      if (ctx->bv_rh == nullptr)
	{
	  hjoin_p2_px_destroy (thread_p, ctx);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*ctx->bv_rh));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (ctx->bv_rh->rehome_agg_list (thread_p, parallel_scan::agg_rehome_dir::BORROW) == S_ERROR)
	{
	  hjoin_p2_px_destroy (thread_p, ctx);
	  return ER_FAILED;
	}
      ctx->bv_borrowed = true;
      ctx->bv_rh->read_initialize (thread_p);
    }
  else
    {
      try
	{
	  ctx->list_rh = hjoin_qctx_new (qctx,
					 parallel_scan::result_handler<parallel_scan::RESULT_TYPE::MERGEABLE_LIST>,
					 ctx->query_id, &ctx->interrupt,
					 &ctx->err_messages, w_cnt,
					 root_xasl,
					 cubmem::qctx_heap_id (qctx, SHMEM_ID_QUERY_MGR));
	}
      catch (const std::bad_alloc &)
	{
	  ctx->list_rh = nullptr;
	}
      if (ctx->list_rh == nullptr)
	{
	  hjoin_p2_px_destroy (thread_p, ctx);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*ctx->list_rh));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      ctx->list_rh->set_orig_vd (&xasl_state->vd);
      ctx->list_rh->set_instnum_seed ((root_xasl->list_id != nullptr) ? root_xasl->list_id->tuple_cnt : 0);
      if (root_xasl->type == HASHBUILD_PROC)
	{
	  ctx->list_rh->set_hashbuild_append ();
	}
      ctx->list_rh->read_initialize (thread_p);
    }

  int pushed = 0;
  for (int i = 0; i < w_cnt; i++)
    {
      hjoin_p2_worker_task *t =
	(hjoin_p2_worker_task *) hjoin_qctx_alloc_for (ctx->query_entry->qctx, sizeof (hjoin_p2_worker_task), "task that joins hash join partitions");
      if (t == nullptr)
	{
	  {
	    std::lock_guard<std::mutex> lk (ctx->wave_mu);
	    ctx->stage_done = true;
	    ctx->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
	  }
	  ctx->wave_cv.notify_all ();
	  wm->wait_workers ();
	  if (ctx->is_buildvalue && ctx->bv_borrowed)
	    {
	      (void) ctx->bv_rh->rehome_agg_list (thread_p,
						  (pushed > 0) ? parallel_scan::agg_rehome_dir::DISCARD
						  : parallel_scan::agg_rehome_dir::RESTORE);
	      ctx->bv_borrowed = false;
	    }
	  hjoin_p2_px_destroy (thread_p, ctx);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_p2_worker_task));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      t = placement_new (t, thread_p, ctx);
      wm->push_task (t);
      pushed++;
    }

  {
    std::unique_lock<std::mutex> lk (ctx->wave_mu);
    ctx->done_cv.wait (lk, [&] () { return ctx->init_done_cnt == w_cnt; });
    if (ctx->init_failed)
      {
	ctx->stage_done = true;
	lk.unlock ();
	ctx->wave_cv.notify_all ();
	wm->wait_workers ();
	if (ctx->is_buildvalue && ctx->bv_borrowed)
	  {
	    (void) ctx->bv_rh->read (thread_p, root_xasl->proc.buildvalue.agg_list);
	    ctx->bv_borrowed = false;
	  }
	{
	  std::lock_guard<std::mutex> elock (ctx->err_messages.m_mutex);
	  if (!ctx->err_messages.m_error_messages.empty () && er_errid () == NO_ERROR)
	    {
	      cuberr::context::get_thread_local_error ().swap (*ctx->err_messages.m_error_messages[0]);
	    }
	}
	hjoin_p2_px_destroy (thread_p, ctx);
	return ER_FAILED;
      }
  }

  *out_ctx = ctx;
  return NO_ERROR;
}

static int
hjoin_p2_px_dispatch_wave (hjoin_p2_px_ctx * ctx, bool * stop_early)
{
  {
    std::lock_guard<std::mutex> lk (ctx->wave_mu);
    ctx->wave_pending = ctx->num_workers;
    ctx->wave_gen++;
  }
  ctx->wave_cv.notify_all ();

  {
    std::unique_lock<std::mutex> lk (ctx->wave_mu);
    ctx->done_cv.wait (lk, [&] () { return ctx->wave_pending == 0; });
  }

  parallel_query::interrupt::interrupt_code code = ctx->interrupt.get_code ();
  if (code == parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED)
    {
      *stop_early = true;
      return NO_ERROR;
    }
  if (code != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
    {
      return ER_FAILED;
    }
  return NO_ERROR;
}

static int
hjoin_p2_px_run_large_wave (hjoin_p2_px_ctx * ctx, HJOIN_HT * ht_p, bool reversed, bool is_multi_chunk,
			    bool is_final_chunk, bool * stop_early)
{
  if (ctx->pages.empty ())
    {
      return NO_ERROR;
    }
  ctx->wave_mode = HJOIN_P2_WAVE_LARGE_PAGES;
  ctx->wave_ht = ht_p;
  ctx->wave_reversed = reversed;
  ctx->wave_is_multi_chunk = is_multi_chunk;
  ctx->wave_is_final_chunk = is_final_chunk;
  ctx->next_page.store (0, std::memory_order_relaxed);
  return hjoin_p2_px_dispatch_wave (ctx, stop_early);
}

static int
hjoin_p2_px_run_unmatched_wave (hjoin_p2_px_ctx * ctx, HJOIN_HT * ht_p, bool * stop_early)
{
  if (ht_p == nullptr || ht_p->n_entries == 0)
    {
      return NO_ERROR;
    }
  ctx->wave_mode = HJOIN_P2_WAVE_UNMATCHED;
  ctx->wave_ht = ht_p;
  ctx->next_bucket.store (0, std::memory_order_relaxed);
  return hjoin_p2_px_dispatch_wave (ctx, stop_early);
}

static int
hjoin_p2_px_run_small_parts_wave (hjoin_p2_px_ctx * ctx, const cubmem::vector<hjoin_p2_part> * small_parts,
				  bool * stop_early)
{
  if (small_parts == nullptr || small_parts->empty ())
    {
      return NO_ERROR;
    }
  ctx->wave_mode = HJOIN_P2_WAVE_SMALL_PARTS;
  ctx->small_parts = small_parts;
  ctx->next_small_part.store (0, std::memory_order_relaxed);
  return hjoin_p2_px_dispatch_wave (ctx, stop_early);
}

static int
hjoin_p2_px_finish (THREAD_ENTRY * thread_p, hjoin_p2_px_ctx * ctx, HJOIN_PROBE_STATE * ps, bool had_leader_error,
		    bool * stop_early)
{
  if (ctx == nullptr)
    {
      return NO_ERROR;
    }

  {
    std::lock_guard<std::mutex> lk (ctx->wave_mu);
    if (had_leader_error
	&& ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
      {
	ctx->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
      }
    ctx->stage_done = true;
  }
  ctx->wave_cv.notify_all ();

  if (ctx->worker_manager != nullptr)
    {
      ctx->worker_manager->wait_workers ();
    }

  if (ctx->px_stats != nullptr)
    {
      perfmon_add_values_to_local (thread_p, ctx->px_stats);
    }

  ps->phase2_probe_rows += ctx->p2_probe_rows;
  ps->matched_rows += ctx->p2_matched_rows;
  ps->phase2_matched_rows += ctx->p2_matched_rows;
  ps->p2_workers = (UINT32) ctx->num_workers;
  ps->p2_own.fetches += ctx->p2_work.fetches;
  ps->p2_own.ioreads += ctx->p2_work.ioreads;
  ps->p2_worker_usec = ctx->p2_usec;
  if (ctx->p2_reversed)
    {
      ps->reversed = true;
    }

  parallel_query::interrupt::interrupt_code code = ctx->interrupt.get_code ();
  bool ok_or_limit = (!had_leader_error
		      && (code == parallel_query::interrupt::interrupt_code::NO_INTERRUPT
			  || code == parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED));

  int ret = NO_ERROR;
  if (ok_or_limit)
    {
      SCAN_CODE rc = S_END;
      if (ctx->is_buildvalue)
	{
	  rc = ctx->bv_rh->read (thread_p, ctx->root_xasl->proc.buildvalue.agg_list);
	  ctx->bv_borrowed = false;
	}
      else
	{
	  rc = ctx->list_rh->read (thread_p, ctx->root_xasl->list_id);
	}

      if (rc == S_ERROR)
	{
	  std::lock_guard<std::mutex> elock (ctx->err_messages.m_mutex);
	  if (!ctx->err_messages.m_error_messages.empty () && er_errid () == NO_ERROR)
	    {
	      cuberr::context::get_thread_local_error ().swap (*ctx->err_messages.m_error_messages[0]);
	    }
	  ret = ER_FAILED;
	}
      else if (code == parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED)
	{
	  *stop_early = true;
	  ctx->root_xasl->instnum_flag |= XASL_INSTNUM_FLAG_SCAN_STOP;
	}
    }
  else
    {
      if (ctx->is_buildvalue && ctx->bv_borrowed && ctx->bv_rh != nullptr)
	{
	  (void) ctx->bv_rh->read (thread_p, ctx->root_xasl->proc.buildvalue.agg_list);
	  ctx->bv_borrowed = false;
	}
      {
	std::lock_guard<std::mutex> elock (ctx->err_messages.m_mutex);
	if (!ctx->err_messages.m_error_messages.empty ()
	    && (code == parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD
		|| code == parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD
		|| er_errid () == NO_ERROR))
	  {
	    cuberr::context::get_thread_local_error ().swap (*ctx->err_messages.m_error_messages[0]);
	  }
      }
      ret = ER_FAILED;
    }

  hjoin_p2_px_destroy (thread_p, ctx);
  return ret;
}
/* *INDENT-ON* */

#else
struct hjoin_p2_px_ctx;
#endif /* SERVER_MODE */

static int
hjoin_p2_serial_probe_normal (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl,
			      XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs,
			      const hjoin_part_data * probe_data, HJOIN_HT * ht_p, unsigned char *p2_matched,
			      bool is_multi_chunk, bool is_final_chunk, bool * stop_early)
{
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (stage_xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  HJOIN_BUILD_STATE *bs = ps->build_state;
  HJOIN_PART_SCANNER p_scan;
  hjoin_part_scan_open (&p_scan, bs->qctx, probe_data);

  int err = NO_ERROR;
  INT64 row_idx = 0;
  HJOIN_REC_HDR *p_hdr = NULL;
  SCAN_CODE psc = S_END;

  while (!(*stop_early) && err == NO_ERROR && (psc = hjoin_part_scan_next (thread_p, &p_scan, &p_hdr)) == S_SUCCESS)
    {
      if ((row_idx & 255) == 0 && hjoin_check_interrupted (thread_p))
	{
	  err = ER_INTERRUPTED;
	  break;
	}

      bool already_matched = (is_multi_chunk && p2_matched != NULL)
	? ((p2_matched[row_idx >> 3] & (1U << (row_idx & 7))) != 0) : false;

      if (already_matched && (ps->join_type == JOIN_SEMI || ps->join_type == JOIN_ANTI))
	{
	  row_idx++;
	  continue;
	}

      ps->phase2_probe_rows++;

      if (ht_p == NULL)
	{
	  QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
	  qfile_slot_set_tuple_ptr_and_layout (&p_rec, hjoin_rec_tuple (p_hdr), 0, &ps->upstream.type_list);
	  if (hjoin_upstream_restore (thread_p, &ps->upstream, root_xasl, stage_xasl, &p_rec, xasl_state) != NO_ERROR)
	    {
	      err = ER_FAILED;
	      break;
	    }
	  hjoin_null_pad_val_list (stage_xasl->val_list);
	  int pf = hjoin_probe_eval_post_filters (thread_p, stage_xasl, xasl_state);
	  if (pf < 0)
	    {
	      err = ER_FAILED;
	      break;
	    }
	  if (pf > 0)
	    {
	      ps->matched_rows++;
	      ps->phase2_matched_rows++;
	      err =
		hjoin_p2_emit_row (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs, stop_early);
	    }
	  row_idx++;
	  continue;
	}

      UINT32 ph32 = p_hdr->hash32;
      UINT64 ph64 = hjoin_mix64 (ph32);
      bool has_cand = (ht_p->n_entries > 0) && hjoin_ht_bucket_has_hash32 (ht_p, ph64, ph32);

      if (!has_cand)
	{
	  if (is_final_chunk && !already_matched && (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_ANTI))
	    {
	      QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
	      qfile_slot_set_tuple_ptr_and_layout (&p_rec, hjoin_rec_tuple (p_hdr), 0, &ps->upstream.type_list);
	      if (hjoin_upstream_restore (thread_p, &ps->upstream, root_xasl, stage_xasl, &p_rec, xasl_state)
		  != NO_ERROR)
		{
		  err = ER_FAILED;
		  break;
		}
	      hjoin_null_pad_val_list (stage_xasl->val_list);
	      int pf = hjoin_probe_eval_post_filters (thread_p, stage_xasl, xasl_state);
	      if (pf < 0)
		{
		  err = ER_FAILED;
		  break;
		}
	      if (pf > 0)
		{
		  ps->matched_rows++;
		  ps->phase2_matched_rows++;
		  err =
		    hjoin_p2_emit_row (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs,
				       stop_early);
		}
	    }
	  row_idx++;
	  continue;
	}

      QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
      qfile_slot_set_tuple_ptr_and_layout (&p_rec, hjoin_rec_tuple (p_hdr), 0, &ps->upstream.type_list);
      if (hjoin_upstream_restore (thread_p, &ps->upstream, root_xasl, stage_xasl, &p_rec, xasl_state) != NO_ERROR)
	{
	  err = ER_FAILED;
	  break;
	}

      UINT32 eval_h32 = 0;
      int krc = hjoin_probe_eval_keys (thread_p, spec, ps, &xasl_state->vd, &eval_h32);
      if (krc < 0)
	{
	  err = ER_FAILED;
	  break;
	}

      bool row_matched_now = false;
      if (krc > 0)
	{
	  HJOIN_HT_ITER it = hjoin_ht_bucket_iter (ht_p, ph64);
	  HJOIN_REC_HDR *e;
	  while ((e = hjoin_ht_iter_next (&it)) != NULL && !(*stop_early))
	    {
	      if (e->hash32 != ph32)
		{
		  continue;
		}
	      int eq = hjoin_tuple_keys_equal (&bs->type_list, hjoin_rec_tuple (e), ps->key_domains, ps->key_cnt,
					       ps->probe_key_vals, ps->build_key_vals);
	      if (eq < 0)
		{
		  err = ER_FAILED;
		  break;
		}
	      if (eq == 0)
		{
		  continue;
		}

	      if (ps->build_val_cnt > 0
		  && hjoin_decode_build_payload (&bs->type_list, hjoin_rec_tuple (e), stage_xasl->val_list,
						 ps->build_val_pos, ps->build_val_cnt, true) != NO_ERROR)
		{
		  err = ER_FAILED;
		  break;
		}

	      if (stage_xasl->during_join_pred != NULL)
		{
		  DB_LOGICAL dj = eval_pred (thread_p, stage_xasl->during_join_pred, &xasl_state->vd, NULL);
		  if (dj == V_ERROR)
		    {
		      err = ER_FAILED;
		      break;
		    }
		  if (dj != V_TRUE)
		    {
		      continue;
		    }
		}

	      row_matched_now = true;
	      if (p2_matched != NULL)
		{
		  p2_matched[row_idx >> 3] |= (unsigned char) (1U << (row_idx & 7));
		}

	      if (ps->join_type == JOIN_ANTI)
		{
		  break;
		}

	      int pf = hjoin_probe_eval_post_filters (thread_p, stage_xasl, xasl_state);
	      if (pf < 0)
		{
		  err = ER_FAILED;
		  break;
		}
	      if (pf > 0)
		{
		  ps->matched_rows++;
		  ps->phase2_matched_rows++;
		  err =
		    hjoin_p2_emit_row (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs,
				       stop_early);
		  if (err == NO_ERROR)
		    {
		      err = hjoin_probe_rebind_keys (thread_p, stage_xasl, spec, ps, &xasl_state->vd,
						     hjoin_ht_iter_has_more (&it) && ps->join_type != JOIN_SEMI);
		    }
		  if (err != NO_ERROR)
		    {
		      break;
		    }
		}

	      if (ps->join_type == JOIN_SEMI)
		{
		  break;
		}
	    }
	}

      if (err != NO_ERROR)
	{
	  break;
	}

      if (is_final_chunk && !(*stop_early) && (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_ANTI)
	  && !(row_matched_now || already_matched))
	{
	  hjoin_null_pad_val_list (stage_xasl->val_list);
	  int pf = hjoin_probe_eval_post_filters (thread_p, stage_xasl, xasl_state);
	  if (pf < 0)
	    {
	      err = ER_FAILED;
	      break;
	    }
	  if (pf > 0)
	    {
	      ps->matched_rows++;
	      ps->phase2_matched_rows++;
	      err =
		hjoin_p2_emit_row (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs, stop_early);
	    }
	}

      row_idx++;
    }

  hjoin_part_scan_close (thread_p, &p_scan);
  hjoin_null_pad_val_list (stage_xasl->val_list);
  if (err == NO_ERROR && psc == S_ERROR)
    {
      err = ER_FAILED;
    }
  return err;
}

static int
hjoin_p2_serial_probe_reversed (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl,
				XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * tplrec,
				HJOIN_SCAN_FNC_PTR downstream_fncs, const hjoin_part_data * build_data, HJOIN_HT * ht_p,
				bool * stop_early)
{
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (stage_xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  HJOIN_BUILD_STATE *bs = ps->build_state;
  const JOIN_TYPE jtype = ps->join_type;
  assert (jtype == JOIN_INNER || jtype == JOIN_LEFT || jtype == JOIN_SEMI || jtype == JOIN_ANTI);
  const bool track_matched = (jtype != JOIN_INNER);
  const bool is_semi_or_anti = (jtype == JOIN_SEMI || jtype == JOIN_ANTI);

  HJOIN_PART_SCANNER b_scan;
  hjoin_part_scan_open (&b_scan, bs->qctx, build_data);

  int err = NO_ERROR;
  INT64 row_idx = 0;
  HJOIN_REC_HDR *b_hdr = NULL;
  SCAN_CODE bsc = S_END;

  while (!(*stop_early) && err == NO_ERROR && (bsc = hjoin_part_scan_next (thread_p, &b_scan, &b_hdr)) == S_SUCCESS)
    {
      if ((row_idx++ & 255) == 0 && hjoin_check_interrupted (thread_p))
	{
	  err = ER_INTERRUPTED;
	  break;
	}

      ps->phase2_probe_rows++;
      if (ht_p == NULL || ht_p->n_entries == 0)
	{
	  continue;
	}

      UINT32 bh32 = b_hdr->hash32;
      UINT64 bh64 = hjoin_mix64 (bh32);
      char *build_tpl = hjoin_rec_tuple (b_hdr);

      HJOIN_HT_ITER it = hjoin_ht_bucket_iter (ht_p, bh64);
      HJOIN_REC_HDR *pe;
      while ((pe = hjoin_ht_iter_next (&it)) != NULL && !(*stop_early))
	{
	  if (pe->hash32 != bh32)
	    {
	      continue;
	    }
	  uint32_t *mflag = track_matched ? hjoin_rec_matched_flag (pe) : NULL;
	  if (is_semi_or_anti && *mflag != 0U)
	    {
	      continue;
	    }

	  QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
	  qfile_slot_set_tuple_ptr_and_layout (&p_rec, hjoin_rec_tuple (pe), 0, &ps->upstream.type_list);
	  if (hjoin_upstream_restore (thread_p, &ps->upstream, root_xasl, stage_xasl, &p_rec, xasl_state) != NO_ERROR)
	    {
	      err = ER_FAILED;
	      break;
	    }

	  UINT32 ph32 = 0;
	  int krc = hjoin_probe_eval_keys (thread_p, spec, ps, &xasl_state->vd, &ph32);
	  if (krc < 0)
	    {
	      err = ER_FAILED;
	      break;
	    }
	  if (krc == 0)
	    {
	      continue;
	    }

	  int eq = hjoin_tuple_keys_equal (&bs->type_list, build_tpl, ps->key_domains, ps->key_cnt,
					   ps->probe_key_vals, ps->build_key_vals);
	  if (eq < 0)
	    {
	      err = ER_FAILED;
	      break;
	    }
	  if (eq == 0)
	    {
	      continue;
	    }

	  if (ps->build_val_cnt > 0
	      && hjoin_decode_build_payload (&bs->type_list, build_tpl, stage_xasl->val_list, ps->build_val_pos,
					     ps->build_val_cnt, true) != NO_ERROR)
	    {
	      err = ER_FAILED;
	      break;
	    }

	  if (stage_xasl->during_join_pred != NULL)
	    {
	      DB_LOGICAL dj = eval_pred (thread_p, stage_xasl->during_join_pred, &xasl_state->vd, NULL);
	      if (dj == V_ERROR)
		{
		  err = ER_FAILED;
		  break;
		}
	      if (dj != V_TRUE)
		{
		  continue;
		}
	    }

	  if (track_matched)
	    {
	      if (jtype == JOIN_SEMI)
		{
		  if (*mflag != 0U)
		    {
		      continue;
		    }
		  *mflag = 1U;
		}
	      else
		{
		  *mflag = 1U;
		  if (jtype == JOIN_ANTI)
		    {
		      continue;
		    }
		}
	    }

	  int pf = hjoin_probe_eval_post_filters (thread_p, stage_xasl, xasl_state);
	  if (pf < 0)
	    {
	      err = ER_FAILED;
	      break;
	    }
	  if (pf > 0)
	    {
	      ps->matched_rows++;
	      ps->phase2_matched_rows++;
	      err =
		hjoin_p2_emit_row (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs, stop_early);
	      if (err != NO_ERROR)
		{
		  break;
		}
	    }
	}
    }

  hjoin_part_scan_close (thread_p, &b_scan);
  if (err == NO_ERROR && bsc == S_ERROR)
    {
      err = ER_FAILED;
    }

  /* Emit unmatched preserved probe rows (matched == 0) for reversed LEFT/ANTI. */
  if (err == NO_ERROR && !(*stop_early) && ht_p != NULL && ht_p->n_entries > 0
      && (jtype == JOIN_LEFT || jtype == JOIN_ANTI))
    {
      INT64 um_idx = 0;
      for (size_t b = 0; b < ht_p->n_buckets && err == NO_ERROR && !(*stop_early); b++)
	{
	  if (ht_p->buckets[b] == 0)
	    {
	      continue;
	    }
	  HJOIN_HT_ITER it;
	  it.state = ht_p->buckets[b];
	  HJOIN_REC_HDR *pe;
	  while ((pe = hjoin_ht_iter_next (&it)) != NULL && err == NO_ERROR && !(*stop_early))
	    {
	      if ((*hjoin_rec_matched_flag (pe)) != 0U)
		{
		  continue;
		}
	      if ((um_idx++ & 255) == 0 && hjoin_check_interrupted (thread_p))
		{
		  err = ER_INTERRUPTED;
		  break;
		}

	      QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
	      qfile_slot_set_tuple_ptr_and_layout (&p_rec, hjoin_rec_tuple (pe), 0, &ps->upstream.type_list);
	      if (hjoin_upstream_restore (thread_p, &ps->upstream, root_xasl, stage_xasl, &p_rec, xasl_state)
		  != NO_ERROR)
		{
		  err = ER_FAILED;
		  break;
		}
	      hjoin_null_pad_val_list (stage_xasl->val_list);
	      int pf = hjoin_probe_eval_post_filters (thread_p, stage_xasl, xasl_state);
	      if (pf < 0)
		{
		  err = ER_FAILED;
		  break;
		}
	      if (pf > 0)
		{
		  ps->matched_rows++;
		  ps->phase2_matched_rows++;
		  err =
		    hjoin_p2_emit_row (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs,
				       stop_early);
		}
	    }
	}
    }

  hjoin_null_pad_val_list (stage_xasl->val_list);
  return err;
}

static int hjoin_p2_drain_part_list (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl,
				     XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * tplrec,
				     HJOIN_SCAN_FNC_PTR downstream_fncs, hjoin_p2_px_ctx * p2_ctx,
				     cubmem::vector < hjoin_p2_part > &parts, bool * stop_early);

static int
hjoin_p2_exec_chunked (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl, XASL_STATE * xasl_state,
		       QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs, hjoin_p2_px_ctx * p2_ctx,
		       const hjoin_p2_part & part, bool * stop_early)
{
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (stage_xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  HJOIN_BUILD_STATE *bs = ps->build_state;
  int err = NO_ERROR;

  /* Empty build partition: LEFT/ANTI emit unmatched probe rows once. */
  if (part.build_part.total_tuples == 0)
    {
      if (ps->join_type != JOIN_LEFT && ps->join_type != JOIN_ANTI)
	{
	  return NO_ERROR;
	}
#if defined (SERVER_MODE)
      if (p2_ctx != nullptr)
	{
	  err = hjoin_p2_px_collect_part_pages (thread_p, &part.probe_part, p2_ctx->pages);
	  p2_ctx->page_matched.clear ();
	  if (err == NO_ERROR)
	    {
	      HJOIN_TRACE_MARK mark;
	      hjoin_trace_mark (thread_p, &mark);
	      err = hjoin_p2_px_run_large_wave (p2_ctx, nullptr, false, false, true, stop_early);
	      hjoin_trace_add (thread_p, &mark, &ps->p2_own, -1);
	    }
	  return err;
	}
#endif /* SERVER_MODE */
      return hjoin_p2_serial_probe_normal (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs,
					   &part.probe_part, NULL, NULL, false, true, stop_early);
    }

  const hjoin_part_data *inner_data = part.reversed ? &part.probe_part : &part.build_part;
  const hjoin_part_data *outer_data = part.reversed ? &part.build_part : &part.probe_part;
  if (part.reversed)
    {
      ps->reversed = true;
    }

#if defined (SERVER_MODE)
  if (p2_ctx != nullptr)
    {
      err = hjoin_p2_px_collect_part_pages (thread_p, outer_data, p2_ctx->pages);
      p2_ctx->page_matched.clear ();
      if (err != NO_ERROR)
	{
	  return err;
	}
    }
#endif /* SERVER_MODE */

  HJOIN_PART_SCANNER inner_scan;
  hjoin_part_scan_open (&inner_scan, bs->qctx, inner_data);
  HJOIN_REC_HDR *lookahead = NULL;
  SCAN_CODE isc = hjoin_part_scan_next (thread_p, &inner_scan, &lookahead);
  if (isc == S_ERROR)
    {
      hjoin_part_scan_close (thread_p, &inner_scan);
      return ER_FAILED;
    }

  bool inner_eof = (isc == S_END);
  bool is_multi_chunk = false;
  unsigned char *p2_matched = NULL;
  UINT64 rem_tuples = inner_data->total_tuples;

  while (!inner_eof && !(*stop_early) && err == NO_ERROR)
    {
      if (hjoin_check_interrupted (thread_p))
	{
	  err = ER_INTERRUPTED;
	  break;
	}

      HJOIN_HT *ht_p = NULL;
      bool track_matched = (part.reversed && ps->join_type != JOIN_INNER);
      err = hjoin_p2_load_ht_chunk (thread_p, bs->qctx, &inner_scan, &lookahead, &inner_eof, rem_tuples,
				    hjoin_cur_limit (bs, bs->mem_limit), track_matched, &ht_p);
      if (err != NO_ERROR)
	{
	  break;
	}
      size_t ht_bytes = ht_p->resident_bytes;
      if (bs->wm_area.registered && ht_bytes > 0)
	{
	  workmem_area_add_used_concurrent (&bs->wm_area, (int64_t) ht_bytes);
	}
      if (rem_tuples >= ht_p->n_entries)
	{
	  rem_tuples -= ht_p->n_entries;
	}
      else
	{
	  rem_tuples = 0;
	}

      if (!inner_eof && !is_multi_chunk)
	{
	  is_multi_chunk = true;
	  if (!part.reversed
	      && (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_SEMI || ps->join_type == JOIN_ANTI))
	    {
#if defined (SERVER_MODE)
	      if (p2_ctx != nullptr)
		{
/* *INDENT-OFF* */
		  try
		    {
		      p2_ctx->page_matched.resize (p2_ctx->pages.size (),
						   hjoin_p2_px_ctx::p2_bm_vec (p2_ctx->page_matched.get_heap_id ()));
		    }
		  catch (const std::bad_alloc &)
		    {
		      if (bs->wm_area.registered && ht_bytes > 0)
			{
			  workmem_area_add_used_concurrent (&bs->wm_area, -((int64_t) ht_bytes));
			}
		      hjoin_ht_destroy (ht_p);
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			      p2_ctx->pages.size () * sizeof (cubmem::vector<uint8_t>));
		      err = ER_OUT_OF_VIRTUAL_MEMORY;
		      break;
		    }
/* *INDENT-ON* */
		}
	      else
#endif /* SERVER_MODE */
		{
		  size_t bm_bytes = (size_t) ((outer_data->total_tuples + 7ULL) / 8ULL);
		  p2_matched = (unsigned char *) db_private_alloc (NULL, MAX (bm_bytes, (size_t) 1));
		  if (p2_matched != NULL)
		    {
		      memset (p2_matched, 0, MAX (bm_bytes, (size_t) 1));
		    }
		  if (p2_matched == NULL)
		    {
		      if (bs->wm_area.registered && ht_bytes > 0)
			{
			  workmem_area_add_used_concurrent (&bs->wm_area, -((int64_t) ht_bytes));
			}
		      hjoin_ht_destroy (ht_p);
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, bm_bytes);
		      err = ER_OUT_OF_VIRTUAL_MEMORY;
		      break;
		    }
		}
	    }
	}

#if defined (SERVER_MODE)
      if (p2_ctx != nullptr)
	{
	  HJOIN_TRACE_MARK mark;
	  hjoin_trace_mark (thread_p, &mark);
	  err = hjoin_p2_px_run_large_wave (p2_ctx, ht_p, part.reversed, is_multi_chunk, inner_eof, stop_early);
	  if (err == NO_ERROR && !(*stop_early) && part.reversed
	      && (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_ANTI))
	    {
	      err = hjoin_p2_px_run_unmatched_wave (p2_ctx, ht_p, stop_early);
	    }
	  hjoin_trace_add (thread_p, &mark, &ps->p2_own, -1);
	}
      else
#endif /* SERVER_MODE */
	{
	  if (part.reversed)
	    {
	      err = hjoin_p2_serial_probe_reversed (thread_p, root_xasl, stage_xasl, xasl_state, tplrec,
						    downstream_fncs, outer_data, ht_p, stop_early);
	    }
	  else
	    {
	      err = hjoin_p2_serial_probe_normal (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs,
						  outer_data, ht_p, p2_matched, is_multi_chunk, inner_eof, stop_early);
	    }
	}

      if (bs->wm_area.registered && ht_bytes > 0)
	{
	  workmem_area_add_used_concurrent (&bs->wm_area, -((int64_t) ht_bytes));
	}
      hjoin_ht_destroy (ht_p);
    }

  hjoin_part_scan_close (thread_p, &inner_scan);
  db_private_free_and_init (NULL, p2_matched);
  return err;
}

static int
hjoin_p2_repartition_store_from_data (THREAD_ENTRY * thread_p, const hjoin_part_data * src, HJOIN_SPILL_STORE * dst,
				      int f2)
{
  HJOIN_PART_SCANNER sc;
  hjoin_part_scan_open (&sc, dst->qctx, src);
  HJOIN_REC_HDR *rec = NULL;
  SCAN_CODE s = S_END;
  int err = NO_ERROR;
  UINT64 cnt = 0;

  while (err == NO_ERROR && (s = hjoin_part_scan_next (thread_p, &sc, &rec)) == S_SUCCESS)
    {
      if ((cnt++ & 255ULL) == 0)
	{
	  if (hjoin_check_interrupted (thread_p))
	    {
	      err = ER_INTERRUPTED;
	      break;
	    }
	  WORKMEM_PAY_GROWTH_DEBT (thread_p);
	}
      UINT32 h32 = rec->hash32;
      UINT32 tsz = hjoin_rec_tuple_size (rec);
      int sub_p = hjoin_part_of_hash (hjoin_mix64 (h32 ^ HJOIN_DEPTH2_SEED), f2);
      err = hjoin_spill_store_insert (thread_p, dst, sub_p, h32, hjoin_rec_tuple (rec), tsz);
    }

  hjoin_part_scan_close (thread_p, &sc);
  if (err == NO_ERROR && s == S_ERROR)
    {
      err = ER_FAILED;
    }
  if (err == NO_ERROR)
    {
      err = hjoin_spill_store_flush_all (thread_p, dst);
    }
  hjoin_spill_store_free_pool_unused (dst);
  return err;
}

static int
hjoin_p2_repartition_and_drain (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl,
				XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * tplrec,
				HJOIN_SCAN_FNC_PTR downstream_fncs, hjoin_p2_px_ctx * p2_ctx,
				const hjoin_p2_part & parent, bool * stop_early)
{
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (stage_xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  HJOIN_BUILD_STATE *bs = ps->build_state;
  const hjoin_part_data *eff_build = parent.reversed ? &parent.probe_part : &parent.build_part;

  int f2 = 0;
  int bps2 = 1;
  size_t max_slots2 = 0;
  hjoin_compute_fanout_and_bps (hjoin_cur_limit (bs, bs->mem_limit), eff_build->total_bytes, 1, &f2, &bps2,
				&max_slots2);

  HJOIN_SPILL_STORE d2_build;
  HJOIN_SPILL_STORE d2_probe;
  memset (&d2_build, 0, sizeof (d2_build));
  memset (&d2_probe, 0, sizeof (d2_probe));

  int err = hjoin_spill_store_init (&d2_build, bs->qctx, &bs->wm_area, ps->query_id, f2, bps2, max_slots2);
  if (err == NO_ERROR)
    {
      d2_build.stream_flush = true;
      err = hjoin_p2_repartition_store_from_data (thread_p, &parent.build_part, &d2_build, f2);
    }
  if (err == NO_ERROR)
    {
      err = hjoin_spill_store_init (&d2_probe, bs->qctx, &bs->wm_area, ps->query_id, f2, bps2, max_slots2);
    }
  if (err == NO_ERROR)
    {
      d2_probe.stream_flush = true;
      err = hjoin_p2_repartition_store_from_data (thread_p, &parent.probe_part, &d2_probe, f2);
    }

  if (err == NO_ERROR)
    {
/* *INDENT-OFF* */
      cubmem::vector<hjoin_p2_part> children (cubmem::qctx_heap_id (bs->qctx, SHMEM_ID_QUERY_MGR));
      try
	{
	  children.reserve ((size_t) f2);
	}
      catch (const std::bad_alloc &)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_p2_part) * f2);
	  err = ER_OUT_OF_VIRTUAL_MEMORY;
	}
      for (int sp = 0; sp < f2 && err == NO_ERROR; sp++)
	{
	  const HJOIN_PART *bp = &d2_build.parts[sp];
	  const HJOIN_PART *pp = &d2_probe.parts[sp];
	  if (pp->disk_tuples == 0)
	    {
	      continue;
	    }
	  if (bp->disk_tuples == 0 && ps->join_type != JOIN_LEFT && ps->join_type != JOIN_ANTI)
	    {
	      continue;
	    }
	  hjoin_p2_part child (cubmem::qctx_heap_id (bs->qctx, SHMEM_ID_QUERY_MGR));
	  child.depth = parent.depth + 1;
	  err = hjoin_part_data_add_part (&child.build_part, d2_build.tfile, bp);
	  if (err == NO_ERROR)
	    {
	      err = hjoin_part_data_add_part (&child.probe_part, d2_probe.tfile, pp);
	    }
	  if (err == NO_ERROR)
	    {
	      if (hjoin_p2_should_reverse (ps->join_type, &child.build_part, &child.probe_part))
		{
		  child.reversed = true;
		}
	      try
		{
		  children.push_back (std::move (child));
		}
	      catch (const std::bad_alloc &)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_p2_part));
		  err = ER_OUT_OF_VIRTUAL_MEMORY;
		}
	    }
	}
      if (err == NO_ERROR && !children.empty ())
	{
	  err = hjoin_p2_drain_part_list (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs, p2_ctx,
					  children, stop_early);
	}
/* *INDENT-ON* */
    }

  /* Reclaim depth-2 temp VFIDs immediately once this parent partition finishes. */
  hjoin_spill_store_destroy (thread_p, &d2_build);
  hjoin_spill_store_destroy (thread_p, &d2_probe);
  return err;
}

static int
hjoin_p2_drain_part_list (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl,
			  XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs,
			  hjoin_p2_px_ctx * p2_ctx, cubmem::vector < hjoin_p2_part > &parts, bool * stop_early)
{
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (stage_xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  HJOIN_BUILD_STATE *bs = ps->build_state;
  int err = NO_ERROR;
  /* what a chunk is loaded with (hjoin_p2_exec_chunked ()): the grant may have fallen since the build */
  const UINT64 mem_limit = hjoin_cur_limit (bs, bs->mem_limit);

#if defined (SERVER_MODE)
  if (p2_ctx != nullptr && parts.size () > 1)
    {
      /* Classify into Small (<= M / W: parallel per-partition work-stealing) vs Large (> M / W: shared ht_p wave). */
      UINT64 per_worker_budget = (mem_limit > 0) ? (mem_limit / (UINT64) p2_ctx->num_workers) : 0ULL;
/* *INDENT-OFF* */
      cubmem::vector<hjoin_p2_part> small_parts (cubmem::qctx_heap_id (bs->qctx, SHMEM_ID_QUERY_MGR));
      cubmem::vector<hjoin_p2_part> large_parts (cubmem::qctx_heap_id (bs->qctx, SHMEM_ID_QUERY_MGR));
      try
	{
	  small_parts.reserve (parts.size ());
	  large_parts.reserve (parts.size ());
	  for (size_t i = 0; i < parts.size (); i++)
	    {
	      const hjoin_part_data *eff_b = parts[i].reversed ? &parts[i].probe_part : &parts[i].build_part;
	      const hjoin_part_data *eff_p = parts[i].reversed ? &parts[i].build_part : &parts[i].probe_part;
	      bool track_matched = (parts[i].reversed && ps->join_type != JOIN_INNER);
	      UINT64 est_ht = (parts[i].build_part.total_tuples == 0) ? 0ULL
		: hjoin_p2_est_ht_bytes (eff_b, mem_limit, track_matched);
	      if (eff_p->total_pages <= 256ULL && (mem_limit == 0 || est_ht <= per_worker_budget))
		{
		  small_parts.push_back (std::move (parts[i]));
		}
	      else
		{
		  large_parts.push_back (std::move (parts[i]));
		}
	    }
	}
      catch (const std::bad_alloc &)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_p2_part));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
/* *INDENT-ON* */

      if (!small_parts.empty () && !(*stop_early))
	{
	  HJOIN_TRACE_MARK mark;
	  hjoin_trace_mark (thread_p, &mark);
	  err = hjoin_p2_px_run_small_parts_wave (p2_ctx, &small_parts, stop_early);
	  hjoin_trace_add (thread_p, &mark, &ps->p2_own, -1);
	}

      for (size_t i = 0; i < large_parts.size () && !(*stop_early) && err == NO_ERROR; i++)
	{
	  if (hjoin_check_interrupted (thread_p))
	    {
	      err = ER_INTERRUPTED;
	      break;
	    }
	  const hjoin_p2_part & part = large_parts[i];
	  const hjoin_part_data *eff_b = part.reversed ? &part.probe_part : &part.build_part;
	  const hjoin_part_data *eff_p = part.reversed ? &part.build_part : &part.probe_part;
	  bool track_matched = (part.reversed && ps->join_type != JOIN_INNER);
	  UINT64 est_ht = (part.build_part.total_tuples == 0) ? 0ULL
	    : hjoin_p2_est_ht_bytes (eff_b, mem_limit, track_matched);
	  bool do_repart = false;
	  if (part.depth < 2 && part.build_part.total_tuples > 0 && mem_limit > 0 && est_ht > mem_limit
	      && eff_b->total_tuples >= 64)
	    {
	      UINT64 k = (est_ht + mem_limit - 1ULL) / mem_limit;
	      if (k >= 4 && 2ULL * (eff_b->total_bytes + eff_p->total_bytes) < (k - 1ULL) * eff_p->total_bytes)
		{
		  do_repart = true;
		}
	    }
	  if (do_repart)
	    {
	      err = hjoin_p2_repartition_and_drain (thread_p, root_xasl, stage_xasl, xasl_state, tplrec,
						    downstream_fncs, p2_ctx, part, stop_early);
	    }
	  else
	    {
	      err = hjoin_p2_exec_chunked (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs,
					   p2_ctx, part, stop_early);
	    }
	}
      return err;
    }
#endif /* SERVER_MODE */

  for (size_t i = 0; i < parts.size () && !(*stop_early) && err == NO_ERROR; i++)
    {
      if (hjoin_check_interrupted (thread_p))
	{
	  err = ER_INTERRUPTED;
	  break;
	}
      const hjoin_p2_part & part = parts[i];
      const hjoin_part_data *eff_b = part.reversed ? &part.probe_part : &part.build_part;
      const hjoin_part_data *eff_p = part.reversed ? &part.build_part : &part.probe_part;
      bool track_matched = (part.reversed && ps->join_type != JOIN_INNER);
      UINT64 est_ht = (part.build_part.total_tuples == 0) ? 0ULL
	: hjoin_p2_est_ht_bytes (eff_b, mem_limit, track_matched);
      bool do_repart = false;
      if (part.depth < 2 && part.build_part.total_tuples > 0 && mem_limit > 0 && est_ht > mem_limit
	  && eff_b->total_tuples >= 64)
	{
	  UINT64 k = (est_ht + mem_limit - 1ULL) / mem_limit;
	  if (k >= 4 && 2ULL * (eff_b->total_bytes + eff_p->total_bytes) < (k - 1ULL) * eff_p->total_bytes)
	    {
	      do_repart = true;
	    }
	}
      if (do_repart)
	{
	  err = hjoin_p2_repartition_and_drain (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs,
						p2_ctx, part, stop_early);
	}
      else
	{
	  err = hjoin_p2_exec_chunked (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs, p2_ctx,
				       part, stop_early);
	}
    }
  return err;
}

static int
hjoin_p2_drain_stage (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl, int stage_level,
		      XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs,
		      bool * stop_early)
{
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (stage_xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  HJOIN_BUILD_STATE *bs = (ps != NULL) ? ps->build_state : NULL;
  int err = NO_ERROR;
  (void) stage_level;

  if (ps == NULL || bs == NULL || !bs->spilled)
    {
      return NO_ERROR;
    }

  ps->p2_started = true;

  /* Free resident ht0 and Stage 2 Bloom before Phase 2 starts so the full M budget is available. The workers that made them
   * have ended: this thread takes their memory over first, or it would not come back before the end of the query. */
  workmem_qctx_adopt_detached_shards (bs->qctx);
  hjoin_ht_destroy (bs->ht0);
  bs->ht0 = NULL;
  hjoin_s2_bloom_destroy (bs->s2_bloom);
  bs->s2_bloom = NULL;
  if (bs->wm_area.registered)
    {
      size_t kept_bytes = hjoin_rtf_bytes (bs->rtf);
      kept_bytes += ps->probe_store_inited ? hjoin_spill_store_bytes (&ps->probe_store) : 0;
      for (int l = 0; ps->probe_exch != NULL && l < ps->probe_exch->num_lanes; l++)
	{
	  kept_bytes +=
	    ps->probe_exch->lanes[l].store_inited ? hjoin_spill_store_bytes (&ps->probe_exch->lanes[l].store) : 0;
	}
      (void) workmem_area_set_used (&bs->wm_area, kept_bytes);
    }

  /* Sweep any remaining probe exchange inboxes and flush all in-memory probe spill slots to disk. */
  if (ps->probe_exch != NULL)
    {
      int exch_err = ps->probe_exch->error_code.load (std::memory_order_acquire);
      if (exch_err != NO_ERROR)
	{
#if defined (SERVER_MODE)
	  {
/* *INDENT-OFF* */
	    std::lock_guard<std::mutex> elock (ps->probe_exch->err_msgs.m_mutex);
/* *INDENT-ON* */
	    if (!ps->probe_exch->err_msgs.m_error_messages.empty () && er_errid () == NO_ERROR)
	      {
		cuberr::context::get_thread_local_error ().swap (*ps->probe_exch->err_msgs.m_error_messages[0]);
	      }
	  }
#endif
	  hjoin_ensure_leader_err (exch_err);
	  err = exch_err;
	  goto reclaim_stores;
	}
      for (int l = 0; l < ps->probe_exch->num_lanes && err == NO_ERROR; l++)
	{
	  err = hjoin_probe_exch_drain_lane (thread_p, ps->probe_exch, &ps->probe_exch->lanes[l], true, false);
	  if (err == NO_ERROR && ps->probe_exch->lanes[l].store_inited)
	    {
	      err = hjoin_spill_store_flush_all (thread_p, &ps->probe_exch->lanes[l].store);
	      hjoin_spill_store_free_pool_unused (&ps->probe_exch->lanes[l].store);
	    }
	}
      if (err != NO_ERROR)
	{
	  goto reclaim_stores;
	}
    }
  if (ps->probe_store_inited)
    {
      err = hjoin_spill_store_flush_all (thread_p, &ps->probe_store);
      hjoin_spill_store_free_pool_unused (&ps->probe_store);
      if (err != NO_ERROR)
	{
	  goto reclaim_stores;
	}
    }

  /* Collect all active spilled partitions, decide JOIN_INNER Role Reversal, and sum page counts. */
  {
/* *INDENT-OFF* */
    cubmem::vector<hjoin_p2_part> active_parts (cubmem::qctx_heap_id (bs->qctx, SHMEM_ID_QUERY_MGR));
    UINT64 total_p2_probe_pages = 0;
    UINT64 total_p2_build_pages = 0;

    for (int p = 0; p < bs->num_parts && err == NO_ERROR; p++)
      {
	if (hjoin_part_is_resident (bs, p))
	  {
	    continue;
	  }

	hjoin_p2_part item (cubmem::qctx_heap_id (bs->qctx, SHMEM_ID_QUERY_MGR));
	item.depth = 1;

	/* Gather probe segments (leader serial store + parallel probe exchange owner lane, if any). */
	if (ps->probe_store_inited)
	  {
	    err = hjoin_part_data_add_part (&item.probe_part, ps->probe_store.tfile, &ps->probe_store.parts[p]);
	  }
	if (err == NO_ERROR && ps->probe_exch != NULL)
	  {
	    int plid = p & (ps->probe_exch->num_lanes - 1);
	    int plp = p >> ps->probe_exch->lane_bits;
	    if (ps->probe_exch->lanes[plid].store_inited)
	      {
		err = hjoin_part_data_add_part (&item.probe_part, ps->probe_exch->lanes[plid].store.tfile,
						&ps->probe_exch->lanes[plid].store.parts[plp]);
	      }
	  }
	if (err != NO_ERROR || item.probe_part.total_tuples == 0)
	  {
	    continue;
	  }

	/* Gather build segment from owner build lane. */
	int blid = p & (bs->num_lanes - 1);
	int blp = p >> bs->lane_bits;
	if (bs->lanes != NULL && bs->lanes[blid].store_inited)
	  {
	    err = hjoin_part_data_add_part (&item.build_part, bs->lanes[blid].store.tfile,
					    &bs->lanes[blid].store.parts[blp]);
	  }
	if (err != NO_ERROR)
	  {
	    break;
	  }

	if (item.build_part.total_tuples == 0 && ps->join_type != JOIN_LEFT && ps->join_type != JOIN_ANTI)
	  {
	    continue;
	  }

	if (hjoin_p2_should_reverse (ps->join_type, &item.build_part, &item.probe_part))
	  {
	    item.reversed = true;
	  }

	total_p2_probe_pages += MAX (item.probe_part.total_pages, 1ULL);
	total_p2_build_pages += item.build_part.total_pages;

	try
	  {
	    active_parts.push_back (std::move (item));
	  }
	catch (const std::bad_alloc &)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_p2_part));
	    err = ER_OUT_OF_VIRTUAL_MEMORY;
	    break;
	  }
      }

    if (err == NO_ERROR && !active_parts.empty ())
      {
	hjoin_p2_px_ctx *p2_ctx = nullptr;
#if defined (SERVER_MODE)
	err = hjoin_p2_px_try_start (thread_p, root_xasl, stage_xasl, stage_level, xasl_state,
				     MAX (total_p2_probe_pages, total_p2_build_pages), &p2_ctx);
	if (err == NO_ERROR && p2_ctx == nullptr)
#endif /* SERVER_MODE */
	  {
	    err = hjoin_ensure_root_list_appendable (thread_p, root_xasl);
	  }

	if (err == NO_ERROR)
	  {
	    err = hjoin_p2_drain_part_list (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs,
					    p2_ctx, active_parts, stop_early);
	  }

	if (err == NO_ERROR && !(*stop_early) && stage_xasl->scan_ptr != NULL
	    && qexec_nl_batch_flush_worker (stage_xasl))
	  {
	    HJOIN_TRACE_MARK mark;
	    hjoin_trace_mark (thread_p, &mark);
	    err = hjoin_p2_join_rows (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs, stop_early);
	    hjoin_trace_add (thread_p, &mark, &ps->p2_own, -1);
	  }

#if defined (SERVER_MODE)
	if (p2_ctx != nullptr)
	  {
	    HJOIN_TRACE_MARK mark;
	    hjoin_trace_mark (thread_p, &mark);
	    int ferr = hjoin_p2_px_finish (thread_p, p2_ctx, ps, err != NO_ERROR, stop_early);
	    hjoin_trace_add (thread_p, &mark, &ps->p2_own, -1);
	    if (err == NO_ERROR && ferr != NO_ERROR)
	      {
		err = ferr;
	      }
	    if (err == NO_ERROR)
	      {
		err = hjoin_ensure_root_list_appendable (thread_p, root_xasl);
	      }
	  }
#endif /* SERVER_MODE */
      }
/* *INDENT-ON* */
  }

reclaim_stores:
  if (ps->probe_store_inited)
    {
      hjoin_spill_store_destroy (thread_p, &ps->probe_store);
      ps->probe_store_inited = false;
    }
  if (ps->probe_exch != NULL)
    {
      hjoin_probe_exch_destroy (thread_p, ps->probe_exch);
      ps->probe_exch = NULL;
    }
  if (bs->lanes != NULL)
    {
      for (int l = 0; l < bs->num_lanes; l++)
	{
	  if (bs->lanes[l].store_inited)
	    {
	      hjoin_spill_store_destroy (thread_p, &bs->lanes[l].store);
	      bs->lanes[l].store_inited = false;
	    }
	}
    }
  return err;
}

int
qexec_hash_join_phase2_drain (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_STATE * xasl_state,
			      QFILE_TUPLE_RECORD * tplrec)
{
  bool any_spilled = false;
  int depth = 0;

  for (XASL_NODE * x = root_xasl; x != NULL; x = x->scan_ptr)
    {
      depth++;
      if (x != root_xasl && x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	{
	  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (x->spec_list).probe_state;
	  if (ps != NULL && ps->build_state != NULL && ps->build_state->spilled)
	    {
	      any_spilled = true;
	    }
	}
    }

  if (!any_spilled || hjoin_root_stopped_early (root_xasl))
    {
      return NO_ERROR;
    }

  if (hjoin_check_interrupted (thread_p))
    {
      return ER_INTERRUPTED;
    }

  /* After parallel px_scan or probe exchange merge_list_ids (), root_xasl->list_id is left closed and
   * descriptor-less; restore it for append before Phase 2 emits rows into it. */
  if (hjoin_ensure_root_list_appendable (thread_p, root_xasl) != NO_ERROR)
    {
      return ER_FAILED;
    }

  HJOIN_SCAN_FNC_PTR fvec =
    (HJOIN_SCAN_FNC_PTR) db_private_alloc (NULL, sizeof (HJOIN_SCAN_FUNC) * (size_t) (depth + 1));
  if (fvec == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_SCAN_FUNC) * (depth + 1));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  int level = 0;
  for (XASL_NODE * x = root_xasl; x != NULL; x = x->scan_ptr, level++)
    {
      if (level > 0 && x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	{
	  fvec[level] = qexec_execute_hash_probe;
	}
      else
	{
	  fvec[level] = qexec_execute_scan_public;
	}
    }
  fvec[depth] = NULL;

  /* Reopen any downstream non-TARGET_HASH_PROBE scans (e.g. mixed HJ -> NL chain) for Phase 2. */
  int err = NO_ERROR;
  bool reopened_nl = false;
  for (XASL_NODE * x = root_xasl->scan_ptr; x != NULL; x = x->scan_ptr)
    {
      if (x->spec_list != NULL && x->spec_list->type != TARGET_HASH_PROBE)
	{
	  for (ACCESS_SPEC_TYPE * sp = x->spec_list; sp != NULL; sp = sp->next)
	    {
	      err = qexec_reopen_scan_for_hash_phase2 (thread_p, x, sp, xasl_state);
	      if (err != NO_ERROR)
		{
		  goto cleanup;
		}
	    }
	  x->curr_spec = x->spec_list;
	  reopened_nl = true;
	}
    }

  /* Walk stages strictly top-down (k = 1 .. depth - 1) so Phase 2 rows hitting a later spilled stage
   * append to that later stage's open probe_spill[p] and get drained when the loop reaches it. */
  {
    bool stop_early = false;
    level = 1;
    for (XASL_NODE * x = root_xasl->scan_ptr; x != NULL && !stop_early; x = x->scan_ptr, level++)
      {
	if (x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	  {
	    /* the stage's driver is the outer of the scan after it: every batch of the chain is decided again */
	    qexec_nl_batch_free_chain (thread_p, root_xasl);
	    qexec_nl_batch_arm_phase2 (thread_p, root_xasl, x, xasl_state);
	    HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (x->spec_list).probe_state;
	    HJOIN_TRACE_MARK mark;

	    hjoin_trace_mark (thread_p, &mark);
	    err = hjoin_p2_drain_stage (thread_p, root_xasl, x, level, xasl_state, tplrec, &fvec[level + 1],
					&stop_early);
	    if (ps != NULL)
	      {
		hjoin_trace_add (thread_p, &mark, &ps->p2_own, 1);
	      }
	    if (err != NO_ERROR)
	      {
		break;
	      }
	  }
      }
  }

cleanup:
  if (reopened_nl)
    {
      for (XASL_NODE * x = root_xasl->scan_ptr; x != NULL; x = x->scan_ptr)
	{
	  if (x->spec_list != NULL && x->spec_list->type != TARGET_HASH_PROBE)
	    {
	      for (ACCESS_SPEC_TYPE * sp = x->spec_list; sp != NULL; sp = sp->next)
		{
		  qexec_close_scan_for_hash_phase2 (thread_p, sp);
		}
	      x->curr_spec = NULL;
	    }
	}
    }
  db_private_free (NULL, fvec);
  return err;
}

/*
 * ============================================================================
 * Adaptive Serial-to-Parallel Probe Exchange Queue (CBRD-28345; Graefe, SIGMOD 1990)
 * ============================================================================
 */

#if defined (SERVER_MODE)

struct alignas (64) HJOIN_EXCH_BUF
{
  unsigned char *data;		/* fixed HJOIN_EXCH_BUF_BYTES payload buffer */
  unsigned char *oversize_data;	/* single-row > HJOIN_EXCH_BUF_BYTES buffer (owned here until consumed/destroyed) */
  UINT32 used;
  UINT32 oversize_size;
  UINT32 row_cnt;
  bool is_oversize;
};

/* *INDENT-OFF* */
struct hjoin_px_exchange
{
  XASL_NODE *root_xasl;
  XASL_NODE *dist_xasl;
  XASL_NODE *last_probe_xasl;
  int dist_stage_idx;
  QUERY_ID query_id;
  bool is_buildvalue;
  bool promoted;
  bool promo_failed;
  bool finished;
  bool bv_borrowed;
  bool uses_xasl_clone;
  int num_workers;
  int pool_cnt;

  UINT64 threshold_bytes;
  UINT64 serial_bytes;
  UINT64 serial_rows;
  UINT64 serial_out_rows;
  double chain_fanout;
  UINT32 max_buf_rows;
  UINT64 queued_rows;

  HJOIN_UPSTREAM_TUPLE upstream;
  QMGR_QUERY_ENTRY *query_entry;
  workmem_query_ctx_t *qctx = nullptr;
  XASL_STATE *snapshot_xasl_state;

  parallel_query::interrupt interrupt;
  parallel_query::err_messages_with_lock err_messages;
  parallel_scan::pre_execution_info pre_exec_info;
  parallel_query::worker_manager *worker_manager;
  parallel_query::thread_safe_queue<void *> *work_q;
  parallel_query::thread_safe_queue<void *> *free_q;
  parallel_scan::result_handler<parallel_scan::RESULT_TYPE::MERGEABLE_LIST> *list_rh;
  parallel_scan::result_handler<parallel_scan::RESULT_TYPE::BUILDVALUE_OPT> *bv_rh;

  void *pool_area;		/* the block that holds pool */
  HJOIN_EXCH_BUF *pool;
  HJOIN_EXCH_BUF *cur_buf;

  std::mutex px_stats_mutex;
  UINT64 *px_stats;

  explicit hjoin_px_exchange (cubmem::heap_id hid)
    : root_xasl (nullptr), dist_xasl (nullptr), last_probe_xasl (nullptr), dist_stage_idx (0),
      query_id (NULL_QUERY_ID), is_buildvalue (false),
      promoted (false), promo_failed (false), finished (false), bv_borrowed (false), uses_xasl_clone (false),
      num_workers (0), pool_cnt (0), threshold_bytes (0), serial_bytes (0), serial_rows (0), serial_out_rows (0),
      chain_fanout (1.0), max_buf_rows (0), queued_rows (0),
      query_entry (nullptr), snapshot_xasl_state (nullptr),
      err_messages (hid), pre_exec_info (hid),
      worker_manager (nullptr), work_q (nullptr), free_q (nullptr), list_rh (nullptr), bv_rh (nullptr),
      pool_area (nullptr), pool (nullptr), cur_buf (nullptr), px_stats (nullptr)
  {
    memset (&upstream, 0, sizeof (upstream));
  }

  void add_px_stats (const UINT64 * worker_stats)
  {
    if (worker_stats == nullptr)
      {
	return;
      }
    std::lock_guard<std::mutex> lk (px_stats_mutex);
    if (px_stats == nullptr)
      {
	px_stats = (UINT64 *) hjoin_qctx_calloc_for (qctx, perfmon_get_number_of_statistic_values (), sizeof (UINT64), "statistics of the workers of a hash join");
      }
    if (px_stats != nullptr)
      {
	perfmon_merge_values (px_stats, CONST_CAST (UINT64 *, worker_stats));
      }
  }
};

static UINT32
hjoin_upstream_row_bytes (const HJOIN_UPSTREAM_TUPLE * up)
{
  UINT32 sz = (UINT32) QFILE_TUPLE_HDR_SIZE_FORWARD + (UINT32) ((up->val_cnt + 7) / 8);
  for (int i = 0; i < up->val_cnt; i++)
    {
      const DB_VALUE *v = up->vals[i];
      if (v == NULL || DB_IS_NULL (v))
	{
	  continue;
	}
      sz += (UINT32) pr_data_writeval_disk_size (CONST_CAST (DB_VALUE *, v));
    }
  return sz;
}
/* *INDENT-ON* */

/* *INDENT-OFF* */
class hjoin_exch_worker_task : public cubthread::entry_task
{
public:
  hjoin_exch_worker_task (THREAD_ENTRY * parent_thread_p, hjoin_px_exchange * exch)
    : m_parent_thread_p (parent_thread_p),
      m_workmem_account ((exch->query_entry != nullptr && exch->query_entry->qctx != nullptr)
		       ? workmem_qctx_get_account (exch->query_entry->qctx)
		       : workmem_heap_get_account ((thread_get_thread_entry_info () != nullptr)
						 ? thread_get_thread_entry_info ()->private_heap_id
						 : parent_thread_p->private_heap_id)),
      m_exch (exch), m_xasl_tree (nullptr), m_xasl (nullptr),
      m_dist_xasl (nullptr), m_xasl_unpack_info (nullptr), m_xasl_cache_entry (nullptr), m_xasl_clone ({}),
      m_xasl_state (nullptr), m_vd (nullptr), m_scan_func_ptr (nullptr), m_handlers_initialized (false),
      m_injected_precomps (exch->pre_exec_info.heap_id ()),
      m_borrowed_ctes (exch->pre_exec_info.heap_id ())
  {
    memset (&m_w_upstream, 0, sizeof (m_w_upstream));
  }

  void execute (cubthread::entry & thread_ref) override
  {
    auto done_guard = make_scope_exit ([this] ()
				       {
					 if (m_exch->is_buildvalue && m_exch->bv_rh != nullptr)
					   {
					     m_exch->bv_rh->signal_worker_done ();
					   }
				       });
    bool is_worker = (&thread_ref != m_parent_thread_p);
    workmem_query_ctx_t *qctx = (m_exch->query_entry != nullptr) ? m_exch->query_entry->qctx : nullptr;
    workmem_worker_guard mem_guard (is_worker ? thread_ref.private_heap_id : 0,
				  is_worker ? m_workmem_account : nullptr,
				  is_worker ? qctx : nullptr,
				  is_worker && (thread_ref.m_px_orig_thread_entry == nullptr));

    bool finalized = false;
    try
      {
	int err = initialize (thread_ref);
	if (err != NO_ERROR)
	  {
	    /* Match px_scan_task::execute: an init failure before write_initialize() leaves active_results
	     * un-decremented, so it must overwrite even INST_NUM_SATISFIED to unblock result_handler::read(). */
	    m_exch->err_messages.move_top_error_message_to_this ();
	    m_exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    m_exch->work_q->abort ();
	    m_exch->free_q->abort ();
	    finalize (thread_ref);
	    finalized = true;
	    return;
	  }

	loop (thread_ref);
	finalize (thread_ref);
	finalized = true;
      }
    catch (const std::bad_alloc &)
      {
	cubmem::ensure_out_of_memory_error ();
	m_exch->err_messages.move_top_error_message_to_this ();
	m_exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	m_exch->work_q->abort ();
	m_exch->free_q->abort ();
	if (!finalized)
	  {
	    finalize (thread_ref);
	  }
	pgbuf_unfix_all (&thread_ref);
      }
  }

  void retire () override
  {
    parallel_query::worker_manager *wm = m_exch->worker_manager;
    workmem_query_ctx_t *qctx = m_exch->qctx;
    this->~hjoin_exch_worker_task ();
    hjoin_qctx_free (qctx, this);
    wm->pop_task ();
  }

private:
  int clone_xasl (cubthread::entry & thread_ref)
  {
    THREAD_ENTRY *main_thread_p = thread_get_main_thread (m_parent_thread_p);
    int err_code = NO_ERROR;

    if (m_exch->uses_xasl_clone)
      {
	pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
	/* the entry the main thread executes, not a lookup by XASL_ID (CBRD-28655, as task::clone_xasl ()) */
	err_code = xcache_clone_fixed_entry (&thread_ref, m_exch->query_entry->xasl_ent, &m_xasl_clone);
	if (err_code != NO_ERROR)
	  {
	    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
	    return err_code;
	  }
	m_xasl_cache_entry = m_exch->query_entry->xasl_ent;
	m_xasl = xasl_find_by_id (m_xasl_clone.xasl, m_exch->root_xasl->header.id);
	pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
      }
    else
      {
	pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
	/* the query's stream, not the main thread's unpack info pointer (CBRD-28602, as task::clone_xasl ()) */
	err_code = stx_map_stream_to_xasl (&thread_ref, &m_xasl_tree, false,
					   m_exch->query_entry->xasl_unpack_info->packed_xasl,
					   m_exch->query_entry->xasl_unpack_info->packed_size, &m_xasl_unpack_info);
	if (err_code != NO_ERROR)
	  {
	    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
	    return err_code;
	  }
	m_xasl = xasl_find_by_id (m_xasl_tree, m_exch->root_xasl->header.id);
	pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
      }

    if (m_xasl == nullptr)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	return ER_FAILED;
      }

    m_xasl_state = qexec_deep_copy_xasl_state (&thread_ref, m_exch->snapshot_xasl_state);
    if (m_xasl_state == nullptr)
      {
	if (er_errid () == NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (XASL_STATE));
	  }
	return ER_FAILED;
      }
    m_vd = &m_xasl_state->vd;
    m_xasl_state->xasl = m_exch->uses_xasl_clone ? m_xasl_clone.xasl : m_xasl_tree;
    return NO_ERROR;
  }

  int initialize (cubthread::entry & thread_ref)
  {
    thread_ref.m_px_orig_thread_entry = m_parent_thread_p;
    thread_ref.conn_entry = m_parent_thread_p->conn_entry;
    thread_ref.tran_index = m_parent_thread_p->tran_index;
    thread_ref.on_trace = m_parent_thread_p->on_trace;

    if (perfmon_parallel_stats_needed (&thread_ref))
      {
	perfmon_initialize_parallel_stats (&thread_ref);
      }

    int err_code = clone_xasl (thread_ref);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    err_code = m_exch->pre_exec_info.inject_precomp_into_clone (m_xasl, m_injected_precomps);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    err_code = m_exch->pre_exec_info.bind_cte_lists (m_xasl_state->xasl, m_borrowed_ctes);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    XASL_NODE *cx = m_xasl;
    for (int i = 0; i < m_exch->dist_stage_idx && cx != nullptr; i++)
      {
	cx = cx->scan_ptr;
      }
    if (cx == nullptr || cx->spec_list == nullptr || cx->spec_list->type != TARGET_HASH_PROBE)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	return ER_QPROC_INVALID_XASLNODE;
      }
    m_dist_xasl = cx;

    err_code = hjoin_upstream_init (m_exch->qctx, m_xasl, m_dist_xasl, &m_w_upstream);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }
    assert (m_w_upstream.val_cnt == m_exch->upstream.val_cnt);

    /* Open any downstream non-TARGET_HASH_PROBE scans (e.g. mixed HJ -> NL chain) and bind the probe states. */
    int downstream_depth = 0;
    err_code = hjoin_worker_open_chain (&thread_ref, m_xasl, m_dist_xasl, m_exch->root_xasl, &m_exch->pre_exec_info,
					m_exch->query_id, m_vd, &downstream_depth);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }
    ACCESS_SPEC_HASH_PROBE_SPEC (m_dist_xasl->spec_list).probe_state->exch_worker = true;

    m_scan_func_ptr = (UINTPTR *) db_private_alloc (&thread_ref, (size_t) (downstream_depth + 1) * sizeof (UINTPTR));
    if (m_scan_func_ptr == nullptr)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		(size_t) (downstream_depth + 1) * sizeof (UINTPTR));
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
    memset (m_scan_func_ptr, 0, (size_t) (downstream_depth + 1) * sizeof (UINTPTR));

    bool started = m_exch->is_buildvalue
      ? m_exch->bv_rh->write_initialize (&thread_ref, m_xasl->outptr_list, m_xasl->proc.buildvalue.agg_list, m_vd,
					 m_xasl)
      : m_exch->list_rh->write_initialize (&thread_ref, m_xasl->outptr_list, m_xasl, m_vd);
    /* finalize () ends the handler of a start that failed, too */
    m_handlers_initialized = true;
    if (!started)
      {
	return ER_FAILED;
      }
    if (er_errid () != NO_ERROR)
      {
	return er_errid ();
      }
    return NO_ERROR;
  }

  void loop (cubthread::entry & thread_ref)
  {
    if (m_exch->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
      {
	return;
      }
    void *tok = nullptr;
    bool stop = false;
    QFILE_TUPLE_RECORD rec = QFILE_TUPLE_RECORD_INITIALIZER;
    rec.type_list = &m_exch->upstream.type_list;

    while (!stop && m_exch->work_q->pop (tok))
      {
	HJOIN_EXCH_BUF *buf = static_cast<HJOIN_EXCH_BUF *> (tok);
	bool continue_checking = false;

	if (m_exch->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    stop = true;
	  }
	else if (logtb_is_interrupted_tran (&thread_ref, false, &continue_checking, thread_ref.tran_index))
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	    m_exch->err_messages.move_top_error_message_to_this ();
	    m_exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
	    m_exch->work_q->abort ();
	    m_exch->free_q->abort ();
	    stop = true;
	  }

	if (!stop)
	  {
	    UINT32 off = 0;
	    UINT32 end = buf->is_oversize ? 1U : buf->used;

	    while (!stop && (buf->is_oversize ? (off == 0U) : (off + (UINT32) sizeof (UINT32) <= end)))
	      {
		UINT32 tsz = 0;
		QFILE_TUPLE tpl_ptr = nullptr;
		if (buf->is_oversize)
		  {
		    tsz = buf->oversize_size;
		    tpl_ptr = (QFILE_TUPLE) buf->oversize_data;
		    off = 1U;
		  }
		else
		  {
		    memcpy (&tsz, buf->data + off, sizeof (UINT32));
		    off += (UINT32) sizeof (UINT32);
		    tpl_ptr = (QFILE_TUPLE) (buf->data + off);
		    off += tsz;
		  }

		/* Reset per-row cursor/offset cache in QFILE_TUPLE_RECORD before decoding this tuple. */
		qfile_slot_set_tuple_ptr_and_layout (&rec, tpl_ptr, (int) tsz, &m_exch->upstream.type_list);

		if (hjoin_upstream_restore (&thread_ref, &m_w_upstream, m_xasl, m_dist_xasl, &rec, m_xasl_state)
		    != NO_ERROR)
		  {
		    m_exch->err_messages.move_top_error_message_to_this ();
		    m_exch->interrupt.set_code (
		      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    m_exch->work_q->abort ();
		    m_exch->free_q->abort ();
		    stop = true;
		    break;
		  }

		m_dist_xasl->next_scan_on = false;
		if (qexec_reset_sa_inner_scan_block (&thread_ref, m_dist_xasl) == S_ERROR)
		  {
		    m_exch->err_messages.move_top_error_message_to_this ();
		    m_exch->interrupt.set_code (
		      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    m_exch->work_q->abort ();
		    m_exch->free_q->abort ();
		    stop = true;
		    break;
		  }
		if (m_dist_xasl->memoize_storage != nullptr)
		  {
		    m_dist_xasl->memoize_storage->set_key_changed ();
		  }

		SCAN_CODE xs = S_END;
		while ((xs = qexec_execute_scan_ptr (&thread_ref, m_dist_xasl, m_xasl_state, m_scan_func_ptr))
		       == S_SUCCESS)
		  {
		    bool ok = m_exch->is_buildvalue ? m_exch->bv_rh->write (&thread_ref)
		      : m_exch->list_rh->write (&thread_ref, m_xasl->outptr_list);
		    if (!ok || m_exch->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
		      {
			if (!ok
			    && m_exch->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
			  {
			    m_exch->err_messages.move_top_error_message_to_this ();
			    m_exch->interrupt.set_code (
			      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
			  }
			m_exch->work_q->abort ();
			m_exch->free_q->abort ();
			stop = true;
			break;
		      }
		  }

		if (!stop && xs == S_ERROR)
		  {
		    m_exch->err_messages.move_top_error_message_to_this ();
		    m_exch->interrupt.set_code (
		      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    m_exch->work_q->abort ();
		    m_exch->free_q->abort ();
		    stop = true;
		    break;
		  }
	      }
	  }

	/* Return buffer credit to free_q immediately after freeing any oversize payload. */
	if (buf->oversize_data != nullptr)
	  {
	    hjoin_qctx_free (m_exch->qctx, buf->oversize_data);
	    buf->oversize_data = nullptr;
	    buf->oversize_size = 0;
	    buf->is_oversize = false;
	  }
	buf->used = 0;
	buf->row_cnt = 0;
	(void) m_exch->free_q->push (buf);
      }
  }

  void finalize (cubthread::entry & thread_ref)
  {
    THREAD_ENTRY *main_thread_p = thread_get_main_thread (m_parent_thread_p);

    if (m_scan_func_ptr != nullptr)
      {
	db_private_free_and_init (&thread_ref, m_scan_func_ptr);
      }

    bool handlers_init = m_handlers_initialized;
    m_handlers_initialized = false;
    if (handlers_init)
      {
	try
	  {
	    if (m_exch->is_buildvalue)
	      {
		m_exch->bv_rh->write_finalize (&thread_ref);
	      }
	    else
	      {
		m_exch->list_rh->write_finalize (&thread_ref);
	      }
	  }
	catch (const std::bad_alloc &)
	  {
	    cubmem::ensure_out_of_memory_error ();
	    m_exch->err_messages.move_top_error_message_to_this ();
	    m_exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    m_exch->work_q->abort ();
	    m_exch->free_q->abort ();
	  }
      }

    hjoin_upstream_clear (&m_w_upstream);

    if (m_xasl != nullptr)
      {
	parallel_query::interrupt::interrupt_code code = m_exch->interrupt.get_code ();
	bool has_err = (code != parallel_query::interrupt::interrupt_code::NO_INTERRUPT
			&& code != parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED);

	hjoin_probe_unbind_worker_chain (&thread_ref, m_xasl, m_exch->root_xasl, has_err);

	for (XASL_NODE * xptr = m_dist_xasl; xptr != nullptr; xptr = xptr->scan_ptr)
	  {
	    ACCESS_SPEC_TYPE *specp = xptr->spec_list;
	    if (specp == nullptr || specp->type == TARGET_HASH_PROBE)
	      {
		continue;
	      }
	    if (xptr->curr_spec != nullptr)
	      {
		scan_end_scan (&thread_ref, &specp->s_id);
		scan_close_scan (&thread_ref, &specp->s_id);
		xptr->curr_spec = nullptr;
	      }
	    if (specp->type == TARGET_CLASS && specp->parts != nullptr)
	      {
		specp->curent = nullptr;
	      }
	    if (specp->type == TARGET_CLASS && specp->indexptr != nullptr)
	      {
		BTID_COPY (&specp->indexptr->btid, &specp->btid);
	      }
	  }
      }

    if (m_xasl_state != nullptr)
      {
	qexec_free_xasl_state (&thread_ref, m_xasl_state);
	m_xasl_state = nullptr;
      }

    parallel_scan::pre_execution_info::restore_precomp_in_clone (m_injected_precomps);
    parallel_scan::pre_execution_info::restore_cte_lists (m_borrowed_ctes);
    if (m_xasl_tree != nullptr)
      {
	qexec_clear_worker_xasl (&thread_ref, m_xasl_tree, m_xasl);
	m_xasl_tree = nullptr;
	m_xasl = nullptr;
      }
    else if (m_xasl != nullptr)
      {
	qexec_clear_xasl (&thread_ref, m_xasl, true, false);
	m_xasl = nullptr;
      }

    pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
    if (m_exch->uses_xasl_clone)
      {
	if (m_xasl_clone.xasl != nullptr)
	  {
	    xcache_retire_clone (&thread_ref, m_xasl_cache_entry, &m_xasl_clone);
	    m_xasl_clone.xasl = nullptr;
	  }
	if (m_xasl_cache_entry != nullptr)
	  {
	    xcache_unfix (&thread_ref, m_xasl_cache_entry);
	    m_xasl_cache_entry = nullptr;
	  }
      }
    else if (m_xasl_unpack_info != nullptr)
      {
	free_xasl_unpack_info (&thread_ref, m_xasl_unpack_info);
	m_xasl_unpack_info = nullptr;
      }
    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);

    if (thread_ref.m_px_stats != nullptr)
      {
	try
	  {
	    m_exch->add_px_stats (thread_ref.m_px_stats);
	  }
	catch (const std::bad_alloc &)
	  {
	    cubmem::ensure_out_of_memory_error ();
	    m_exch->err_messages.move_top_error_message_to_this ();
	    m_exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    m_exch->work_q->abort ();
	    m_exch->free_q->abort ();
	  }
      }
    perfmon_destroy_parallel_stats (&thread_ref);
  }

  THREAD_ENTRY *m_parent_thread_p;
  workmem_query_account_t *m_workmem_account;
  hjoin_px_exchange *m_exch;
  XASL_NODE *m_xasl_tree;
  XASL_NODE *m_xasl;
  XASL_NODE *m_dist_xasl;
  XASL_UNPACK_INFO *m_xasl_unpack_info;
  XASL_CACHE_ENTRY *m_xasl_cache_entry;
  XASL_CLONE m_xasl_clone;
  XASL_STATE *m_xasl_state;
  VAL_DESCR *m_vd;
  UINTPTR *m_scan_func_ptr;
  HJOIN_UPSTREAM_TUPLE m_w_upstream;
  bool m_handlers_initialized;
  parallel_scan::px_sh_vec<parallel_scan::pre_execution_info::injected_precomp> m_injected_precomps;
  parallel_scan::px_sh_vec<parallel_scan::pre_execution_info::borrowed_cte> m_borrowed_ctes;
};

static int
hjoin_px_exchange_promote (THREAD_ENTRY * thread_p, hjoin_px_exchange * exch, XASL_STATE * xasl_state)
{
  UINT64 actual_pages = (exch->serial_bytes + (UINT64) IO_PAGESIZE - 1) / (UINT64) IO_PAGESIZE;
  int hint_deg = exch->root_xasl->parallelism;
  double obs_fanout = (exch->serial_rows > 0 && exch->serial_out_rows > exch->serial_rows)
    ? ((double) exch->serial_out_rows / (double) exch->serial_rows) : 1.0;
  double eff_fanout = MAX (obs_fanout, exch->chain_fanout);
  UINT64 work_pages = actual_pages;
  if (eff_fanout > 1.0)
    {
      UINT64 thresh_pages = (UINT64) MAX (prm_get_integer_value (PRM_ID_PARALLEL_HASH_JOIN_PAGE_THRESHOLD), 2);
      double scaled = (double) MAX (actual_pages, thresh_pages) * eff_fanout;
      if (scaled > (double) (1ULL << 40))
	{
	  scaled = (double) (1ULL << 40);
	}
      work_pages = MAX (work_pages, (UINT64) scaled);
    }

  int deg = (int) parallel_query::compute_parallel_degree (parallel_query::parallel_type::HASH_JOIN, work_pages,
							   hint_deg);
  if (deg < 2)
    {
      exch->promo_failed = true;
      return NO_ERROR;
    }

  if (eff_fanout >= 4.0)
    {
      UINT32 cap_rows = (UINT32) MAX (8.0, 2048.0 / eff_fanout);
      exch->max_buf_rows = MIN (cap_rows, 256U);
    }
  else
    {
      exch->max_buf_rows = 0;
    }

  /* In auto mode, inherit the highest build-stage worker degree used anywhere in the hash-join chain
   * (capped by parallelism and core count) so a large stream behind a small driving scan uses the same
   * parallelism as its heaviest parallel hash build instead of stalling at the threshold floor. */
  if (hint_deg < 0)
    {
      int max_build_deg = 0;
      for (XASL_NODE * sx = exch->dist_xasl; sx != nullptr; sx = sx->scan_ptr)
	{
	  if (sx->spec_list != nullptr && sx->spec_list->type == TARGET_HASH_PROBE)
	    {
	      HASH_PROBE_SPEC_TYPE *hsp = &ACCESS_SPEC_HASH_PROBE_SPEC (sx->spec_list);
	      if (hsp->build_xasl != nullptr && hsp->build_xasl->type == HASHBUILD_PROC
		  && hsp->build_xasl->proc.hashbuild.build_state != nullptr)
		{
		  int bw = (int) hsp->build_xasl->proc.hashbuild.build_state->px_num_threads;
		  if (bw > max_build_deg)
		    {
		      max_build_deg = bw;
		    }
		}
	    }
	}
      if (max_build_deg > deg)
	{
	  int cap = MIN (prm_get_integer_value (PRM_ID_PARALLELISM), (int) cubthread::system_core_count ());
	  deg = MIN (max_build_deg, cap);
	}
    }

  parallel_query::worker_manager *wm = parallel_query::worker_manager::try_reserve_workers (deg);
  if (wm == nullptr)
    {
      exch->promo_failed = true;
      return NO_ERROR;
    }

  int w_cnt = wm->get_reserved_workers ();
  if (w_cnt < 2)
    {
      wm->release_workers ();
      exch->promo_failed = true;
      return NO_ERROR;
    }

  QMGR_QUERY_ENTRY *qentry = qmgr_get_query_entry (thread_p, exch->query_id, thread_p->tran_index);
  if (qentry == nullptr)
    {
      wm->release_workers ();
      exch->promo_failed = true;
      return NO_ERROR;
    }

  int sha_nz = qentry->xasl_id.sha1.h[0] | qentry->xasl_id.sha1.h[1] | qentry->xasl_id.sha1.h[2]
    | qentry->xasl_id.sha1.h[3] | qentry->xasl_id.sha1.h[4];
  if (sha_nz == 0 && qentry->xasl_unpack_info == nullptr)
    {
      wm->release_workers ();
      exch->promo_failed = true;
      return NO_ERROR;
    }

  int err = hjoin_upstream_ensure_layout (&exch->upstream);
  if (err != NO_ERROR)
    {
      wm->release_workers ();
      return err;
    }

  exch->snapshot_xasl_state = qexec_deep_copy_xasl_state (thread_p, xasl_state);
  if (exch->snapshot_xasl_state == nullptr)
    {
      wm->release_workers ();
      if (er_errid () == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (XASL_STATE));
	}
      return ER_FAILED;
    }

  int pool_cnt = MIN (4 * w_cnt, HJOIN_EXCH_MAX_POOL);
  size_t q_cap = hjoin_next_pow2 (MAX ((size_t) pool_cnt * 2, (size_t) 16));

  exch->worker_manager = wm;
  exch->query_entry = qentry;
  if (exch->qctx == nullptr)
    {
      exch->qctx = qentry->qctx;
      assert (exch->qctx != nullptr);
      workmem_qctx_attach (exch->qctx);
    }
  exch->uses_xasl_clone = (sha_nz != 0);
  exch->num_workers = w_cnt;
  exch->pool_cnt = pool_cnt;

  try
    {
      cubmem::heap_id exch_hid = cubmem::qctx_heap_id (exch->qctx, SHMEM_ID_QUERY_MGR);
      exch->work_q = hjoin_qctx_new (exch->qctx, parallel_query::thread_safe_queue<void *>, q_cap, exch_hid);
      exch->free_q = hjoin_qctx_new (exch->qctx, parallel_query::thread_safe_queue<void *>, q_cap, exch_hid);
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (void *) * q_cap);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  /* the memory of the query is aligned to 16 bytes only, less than what the type needs: one more element makes room */
  exch->pool_area =
    hjoin_qctx_calloc_for (exch->qctx, (size_t) pool_cnt + 1, sizeof (HJOIN_EXCH_BUF),
			   "buffers of a hash join exchange");
  if (exch->pool_area != nullptr)
    {
      exch->pool = (HJOIN_EXCH_BUF *) DB_ALIGN ((uintptr_t) exch->pool_area, alignof (HJOIN_EXCH_BUF));
    }
  if (exch->work_q == nullptr || exch->free_q == nullptr || exch->pool == nullptr)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_EXCH_BUF) * pool_cnt);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  for (int i = 0; i < pool_cnt; i++)
    {
      exch->pool[i].data = (unsigned char *) hjoin_qctx_alloc_for (exch->qctx, HJOIN_EXCH_BUF_BYTES, "data of a hash join exchange buffer");
      if (exch->pool[i].data == nullptr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, HJOIN_EXCH_BUF_BYTES);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (!exch->free_q->push (&exch->pool[i]))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_FAILED;
	}
    }

  if (thread_p->m_px_orig_thread_entry == nullptr)
    {
      thread_p->m_px_orig_thread_entry = thread_p;
    }

  if (exch->pre_exec_info.capture_precomp_vals (exch->root_xasl) != NO_ERROR)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  if (xasl_state != nullptr && xasl_state->xasl != nullptr)
    {
      if (exch->pre_exec_info.capture_cte_lists (xasl_state->xasl) != NO_ERROR)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }
  if (exch->pre_exec_info.capture_pre_execution_info (exch->dist_xasl) != NO_ERROR)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (XASL_NODE * xptr = exch->dist_xasl->scan_ptr; xptr != nullptr; xptr = xptr->scan_ptr)
    {
      if (xptr->spec_list != nullptr && xptr->spec_list->type == TARGET_LIST)
	{
	  scan_end_scan (thread_p, &xptr->spec_list->s_id);
	}
    }

  exch->interrupt.clear ();

  if (exch->is_buildvalue)
    {
      try
	{
	  exch->bv_rh = hjoin_qctx_new (exch->qctx,
					parallel_scan::result_handler<parallel_scan::RESULT_TYPE::BUILDVALUE_OPT>,
					exch->query_id, &exch->interrupt,
					&exch->err_messages, w_cnt,
					exch->root_xasl->proc.buildvalue.agg_list,
					cubmem::qctx_heap_id (exch->qctx, SHMEM_ID_QUERY_MGR));
	}
      catch (const std::bad_alloc &)
	{
	  exch->bv_rh = nullptr;
	}
      if (exch->bv_rh == nullptr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*exch->bv_rh));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (exch->bv_rh->rehome_agg_list (thread_p, parallel_scan::agg_rehome_dir::BORROW) == S_ERROR)
	{
	  return ER_FAILED;
	}
      exch->bv_borrowed = true;
      exch->bv_rh->read_initialize (thread_p);
    }
  else
    {
      try
	{
	  exch->list_rh = hjoin_qctx_new (exch->qctx,
					  parallel_scan::result_handler<parallel_scan::RESULT_TYPE::MERGEABLE_LIST>,
					  exch->query_id, &exch->interrupt,
					  &exch->err_messages, w_cnt,
					  exch->root_xasl,
					  cubmem::qctx_heap_id (exch->qctx, SHMEM_ID_QUERY_MGR));
	}
      catch (const std::bad_alloc &)
	{
	  exch->list_rh = nullptr;
	}
      if (exch->list_rh == nullptr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*exch->list_rh));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      exch->list_rh->set_orig_vd (&xasl_state->vd);
      exch->list_rh->set_instnum_seed ((exch->root_xasl->list_id != nullptr) ? exch->root_xasl->list_id->tuple_cnt : 0);
      exch->list_rh->read_initialize (thread_p);
    }

  int pushed = 0;
  for (int i = 0; i < w_cnt; i++)
    {
      hjoin_exch_worker_task *t =
	(hjoin_exch_worker_task *) hjoin_qctx_alloc_for (exch->qctx, sizeof (hjoin_exch_worker_task), "task that reads for a hash join exchange");
      if (t == nullptr)
	{
	  exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
	  exch->work_q->abort ();
	  exch->free_q->abort ();
	  wm->wait_workers ();
	  if (exch->is_buildvalue && exch->bv_borrowed)
	    {
	      (void) exch->bv_rh->rehome_agg_list (thread_p,
						   (pushed > 0) ? parallel_scan::agg_rehome_dir::DISCARD
						   : parallel_scan::agg_rehome_dir::RESTORE);
	      exch->bv_borrowed = false;
	    }
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_exch_worker_task));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      t = placement_new (t, thread_p, exch);
      wm->push_task (t);
      pushed++;
    }

  exch->promoted = true;
  return NO_ERROR;
}
/* *INDENT-ON* */

/* *INDENT-OFF* */
static int
hjoin_px_exchange_enqueue_row (THREAD_ENTRY * thread_p, hjoin_px_exchange * exch)
{
  UINT32 tpl_size = 0;
  int err = hjoin_upstream_pack (&exch->upstream, &tpl_size);
  if (err != NO_ERROR)
    {
      exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
      exch->work_q->abort ();
      exch->free_q->abort ();
      return err;
    }

  UINT32 rec_bytes = (UINT32) sizeof (UINT32) + tpl_size;
  if (rec_bytes > HJOIN_EXCH_BUF_BYTES)
    {
      /* Flush any pending normal buffer first to preserve bounded credit ownership. */
      if (exch->cur_buf != nullptr && exch->cur_buf->used > 0)
	{
	  HJOIN_EXCH_BUF *full = exch->cur_buf;
	  exch->cur_buf = nullptr;
	  if (!exch->work_q->push (full))
	    {
	      return ER_FAILED;
	    }
	}

      if (exch->cur_buf == nullptr)
	{
	  void *tok = nullptr;
	  if (!exch->free_q->pop (tok))
	    {
	      return ER_FAILED;
	    }
	  exch->cur_buf = static_cast<HJOIN_EXCH_BUF *> (tok);
	}

      unsigned char *big = (unsigned char *) hjoin_qctx_alloc_for (exch->qctx, tpl_size, "tuple larger than a hash join exchange buffer");
      if (big == nullptr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, tpl_size);
	  exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
	  exch->work_q->abort ();
	  exch->free_q->abort ();
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      memcpy (big, exch->upstream.pack_buf, tpl_size);

      HJOIN_EXCH_BUF *obuf = exch->cur_buf;
      exch->cur_buf = nullptr;
      obuf->oversize_data = big;
      obuf->oversize_size = tpl_size;
      obuf->used = 0;
      obuf->row_cnt = 1;
      obuf->is_oversize = true;

      exch->queued_rows++;
      if (!exch->work_q->push (obuf))
	{
	  return ER_FAILED;
	}
      return NO_ERROR;
    }

  if (exch->cur_buf != nullptr
      && (exch->cur_buf->used + rec_bytes > HJOIN_EXCH_BUF_BYTES
	  || (exch->max_buf_rows > 0 && exch->cur_buf->row_cnt >= exch->max_buf_rows)))
    {
      HJOIN_EXCH_BUF *full = exch->cur_buf;
      exch->cur_buf = nullptr;
      if (!exch->work_q->push (full))
	{
	  return ER_FAILED;
	}
    }

  if (exch->cur_buf == nullptr)
    {
      void *tok = nullptr;
      if (!exch->free_q->pop (tok))
	{
	  return ER_FAILED;
	}
      exch->cur_buf = static_cast<HJOIN_EXCH_BUF *> (tok);
      exch->cur_buf->used = 0;
      exch->cur_buf->row_cnt = 0;
      exch->cur_buf->is_oversize = false;
      exch->cur_buf->oversize_data = nullptr;
      exch->cur_buf->oversize_size = 0;
    }

  memcpy (exch->cur_buf->data + exch->cur_buf->used, &tpl_size, sizeof (UINT32));
  exch->cur_buf->used += (UINT32) sizeof (UINT32);
  memcpy (exch->cur_buf->data + exch->cur_buf->used, exch->upstream.pack_buf, tpl_size);
  exch->cur_buf->used += tpl_size;
  exch->cur_buf->row_cnt++;
  exch->queued_rows++;
  (void) thread_p;
  return NO_ERROR;
}
/* *INDENT-ON* */

int
hjoin_px_exchange_maybe_setup (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_STATE * xasl_state,
			       int *dist_stage_idx_out)
{
  *dist_stage_idx_out = 0;
  if (root_xasl == nullptr || root_xasl->spec_list == nullptr || root_xasl->max_iterations != -1
      || !XASL_IS_FLAGED (root_xasl, XASL_HASH_PROBE_EXCHANGE_ELIGIBLE))
    {
      return NO_ERROR;
    }

  /* Driving scan already parallel, or partitioned driving table (which may promote later partitions to px_scan). */
  SCAN_TYPE drv_type = root_xasl->spec_list->s_id.type;
  if (drv_type == S_PARALLEL_HEAP_SCAN || drv_type == S_PARALLEL_LIST_SCAN || drv_type == S_PARALLEL_INDEX_SCAN
      || root_xasl->spec_list->parts != nullptr || root_xasl->spec_list->pruning_type != DB_NOT_PARTITIONED_CLASS)
    {
      return NO_ERROR;
    }

  if (root_xasl->parallelism == 0 || root_xasl->parallelism == 1)
    {
      return NO_ERROR;
    }
  if (root_xasl->parallelism < 0 && prm_get_integer_value (PRM_ID_PARALLELISM) < 2)
    {
      return NO_ERROR;
    }
  if (parallel_query::is_under_system_operation ())
    {
      return NO_ERROR;
    }
  if (root_xasl->type == BUILDVALUE_PROC && root_xasl->proc.buildvalue.agg_list == nullptr)
    {
      return NO_ERROR;
    }
  if (root_xasl->type != BUILDLIST_PROC && root_xasl->type != BUILDVALUE_PROC)
    {
      return NO_ERROR;
    }

  /* Locate first and last TARGET_HASH_PROBE stages and verify NO_PARALLEL_HASH_JOIN is not set. */
  XASL_NODE *dist_xasl = nullptr;
  XASL_NODE *last_probe_xasl = nullptr;
  double chain_fanout = 1.0;
  int dist_idx = 0;
  int idx = 1;
  for (XASL_NODE * sx = root_xasl->scan_ptr; sx != nullptr; sx = sx->scan_ptr, idx++)
    {
      if (sx->spec_list != nullptr && sx->spec_list->type == TARGET_HASH_PROBE)
	{
	  if (ACCESS_SPEC_IS_FLAGED (sx->spec_list, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN))
	    {
	      return NO_ERROR;
	    }
	  if (dist_xasl == nullptr)
	    {
	      dist_xasl = sx;
	      dist_idx = idx;
	    }
	  last_probe_xasl = sx;
	  const HASH_PROBE_SPEC_TYPE *hsp = &ACCESS_SPEC_HASH_PROBE_SPEC (sx->spec_list);
	  if (hsp->build_xasl != nullptr && hsp->build_xasl->type == HASHBUILD_PROC
	      && hsp->build_xasl->proc.hashbuild.build_state != nullptr)
	    {
	      double f = hsp->build_xasl->proc.hashbuild.build_state->est_fanout;
	      if (f > 1.0)
		{
		  chain_fanout *= f;
		  if (chain_fanout > 4096.0)
		    {
		      chain_fanout = 4096.0;
		    }
		}
	    }
	}
    }
  if (dist_xasl == nullptr)
    {
      return NO_ERROR;
    }

  hjoin_px_exchange_destroy (thread_p, root_xasl);

  workmem_query_ctx_t *qctx = qmgr_get_query_ctx (thread_p, xasl_state->query_id);
  assert (qctx != nullptr);
  workmem_qctx_attach (qctx);

  hjoin_px_exchange *exch = nullptr;
/* *INDENT-OFF* */
  try
    {
      exch = hjoin_qctx_new (qctx, hjoin_px_exchange, cubmem::qctx_heap_id (qctx, SHMEM_ID_QUERY_MGR));
    }
  catch (const std::bad_alloc &)
    {
      exch = nullptr;
    }
/* *INDENT-ON* */
  if (exch == nullptr)
    {
      workmem_qctx_detach (qctx);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_px_exchange));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  exch->root_xasl = root_xasl;
  exch->dist_xasl = dist_xasl;
  exch->last_probe_xasl = last_probe_xasl;
  exch->chain_fanout = chain_fanout;
  exch->dist_stage_idx = dist_idx;
  exch->query_id = xasl_state->query_id;
  exch->is_buildvalue = (root_xasl->type == BUILDVALUE_PROC);

  UINT64 thresh_pages = (UINT64) MAX (prm_get_integer_value (PRM_ID_PARALLEL_HASH_JOIN_PAGE_THRESHOLD), 2);
  exch->threshold_bytes = thresh_pages * (UINT64) IO_PAGESIZE;

  exch->qctx = qctx;

  int err = hjoin_upstream_init (exch->qctx, root_xasl, dist_xasl, &exch->upstream);
  if (err != NO_ERROR)
    {
      exch->qctx = nullptr;
      hjoin_qctx_delete (qctx, exch);
      workmem_qctx_detach (qctx);
      return err;
    }

  root_xasl->px_exchange = exch;
  *dist_stage_idx_out = dist_idx;
  return NO_ERROR;
}

SCAN_CODE
qexec_execute_hash_probe_exchange (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state,
				   QFILE_TUPLE_RECORD * ignore, void *next_scan_fnc_void)
{
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  XASL_NODE *root_xasl = (ps != NULL) ? ps->root_xasl : NULL;
  hjoin_px_exchange *exch = (root_xasl != NULL) ? root_xasl->px_exchange : NULL;

  if (exch == nullptr || exch->promo_failed)
    {
      return qexec_execute_hash_probe (thread_p, xasl, xasl_state, ignore, next_scan_fnc_void);
    }

  if (!exch->promoted)
    {
      /* Mid-emission of a pre-promotion serial probe row: finish draining matches serially. */
      if (xasl->next_scan_on || ps->state != HJOIN_PROBE_INIT)
	{
	  return qexec_execute_hash_probe (thread_p, xasl, xasl_state, ignore, next_scan_fnc_void);
	}

      exch->serial_rows++;
      exch->serial_bytes += hjoin_upstream_row_bytes (&exch->upstream);
      bool fanout_trigger = false;
      if (exch->last_probe_xasl != nullptr && exch->last_probe_xasl->spec_list != nullptr)
	{
	  const HJOIN_PROBE_STATE *last_ps = ACCESS_SPEC_HASH_PROBE_SPEC (exch->last_probe_xasl->spec_list).probe_state;
	  if (last_ps != nullptr)
	    {
	      exch->serial_out_rows = last_ps->matched_rows;
	      if (exch->serial_out_rows >= 8192ULL && exch->serial_out_rows >= exch->serial_rows * 2ULL)
		{
		  fanout_trigger = true;
		}
	    }
	}
      if (exch->serial_bytes < exch->threshold_bytes && !fanout_trigger)
	{
	  return qexec_execute_hash_probe (thread_p, xasl, xasl_state, ignore, next_scan_fnc_void);
	}

      int perr = hjoin_px_exchange_promote (thread_p, exch, xasl_state);
      if (perr != NO_ERROR)
	{
	  return S_ERROR;
	}
      if (!exch->promoted)
	{
	  return qexec_execute_hash_probe (thread_p, xasl, xasl_state, ignore, next_scan_fnc_void);
	}
      /* Promoted on a brand-new upstream row (HJOIN_PROBE_INIT): enqueue this exact row below. */
    }

  if (exch->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
    {
      return S_ERROR;
    }

  if ((exch->queued_rows & 255ULL) == 0ULL && hjoin_check_interrupted (thread_p))
    {
      exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_MAIN_THREAD);
      exch->work_q->abort ();
      exch->free_q->abort ();
      return S_ERROR;
    }

  if (hjoin_px_exchange_enqueue_row (thread_p, exch) != NO_ERROR)
    {
      return S_ERROR;
    }

  /* Upstream stage advances to next row; workers own downstream emission. */
  return S_END;
}

/* *INDENT-OFF* */
int
hjoin_px_exchange_finish (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_STATE * xasl_state, bool normal_eof,
			  bool * early_stopped_out)
{
  (void) xasl_state;
  *early_stopped_out = false;

  if (root_xasl == nullptr || root_xasl->px_exchange == nullptr)
    {
      return NO_ERROR;
    }

  hjoin_px_exchange *exch = root_xasl->px_exchange;
  if (!exch->promoted || exch->finished)
    {
      exch->finished = true;
      return NO_ERROR;
    }

  exch->finished = true;

  if (normal_eof && exch->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
    {
      if (exch->cur_buf != nullptr && exch->cur_buf->used > 0)
	{
	  HJOIN_EXCH_BUF *partial = exch->cur_buf;
	  exch->cur_buf = nullptr;
	  if (!exch->work_q->push (partial))
	    {
	      normal_eof = false;
	    }
	}
      if (normal_eof)
	{
	  exch->work_q->push_last ();
	}
    }
  else
    {
      if (exch->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	{
	  exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
	}
      exch->work_q->abort ();
      exch->free_q->abort ();
    }

  /* Wait for every worker to exit execute() & retire() so result handlers, errors, and spills are finalized. */
  if (exch->worker_manager != nullptr)
    {
      exch->worker_manager->wait_workers ();
    }

  if (exch->px_stats != nullptr)
    {
      perfmon_add_values_to_local (thread_p, exch->px_stats);
    }

  parallel_query::interrupt::interrupt_code code = exch->interrupt.get_code ();
  bool ok_or_limit = (code == parallel_query::interrupt::interrupt_code::NO_INTERRUPT
		      || code == parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED);

  if (ok_or_limit)
    {
      SCAN_CODE rc = S_END;
      if (exch->is_buildvalue)
	{
	  rc = exch->bv_rh->read (thread_p, root_xasl->proc.buildvalue.agg_list);
	  exch->bv_borrowed = false;
	}
      else
	{
	  rc = exch->list_rh->read (thread_p, root_xasl->list_id);
	}

      if (rc == S_ERROR)
	{
	  std::lock_guard<std::mutex> lock (exch->err_messages.m_mutex);
	  if (!exch->err_messages.m_error_messages.empty () && er_errid () == NO_ERROR)
	    {
	      cuberr::context::get_thread_local_error ().swap (*exch->err_messages.m_error_messages[0]);
	    }
	  return ER_FAILED;
	}

      if (code == parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED)
	{
	  *early_stopped_out = true;
	  root_xasl->instnum_flag |= XASL_INSTNUM_FLAG_SCAN_STOP;
	}

      if (exch->dist_xasl != nullptr && exch->dist_xasl->spec_list != nullptr)
	{
	  HASHPROBE_STATS *st = &ACCESS_SPEC_HASH_PROBE_SPEC (exch->dist_xasl->spec_list).stats;
	  st->exch_workers = (UINT32) exch->num_workers;
	}
      return NO_ERROR;
    }

  /* Error or user-cancel path: discard borrowed BUILDVALUE accumulators and surface worker error. */
  if (exch->is_buildvalue && exch->bv_borrowed && exch->bv_rh != nullptr)
    {
      (void) exch->bv_rh->read (thread_p, root_xasl->proc.buildvalue.agg_list);
      exch->bv_borrowed = false;
    }

  {
    std::lock_guard<std::mutex> lock (exch->err_messages.m_mutex);
    if (!exch->err_messages.m_error_messages.empty ()
	&& (code == parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD
	    || code == parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD
	    || er_errid () == NO_ERROR))
      {
	cuberr::context::get_thread_local_error ().swap (*exch->err_messages.m_error_messages[0]);
      }
  }
  return ER_FAILED;
}
/* *INDENT-ON* */

void
hjoin_px_exchange_destroy (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl)
{
  if (root_xasl == nullptr || root_xasl->px_exchange == nullptr)
    {
      return;
    }

  hjoin_px_exchange *exch = root_xasl->px_exchange;
  root_xasl->px_exchange = nullptr;

  if (exch->promoted && !exch->finished)
    {
      if (exch->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	{
	  exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
	}
      if (exch->work_q != nullptr)
	{
	  exch->work_q->abort ();
	}
      if (exch->free_q != nullptr)
	{
	  exch->free_q->abort ();
	}
    }

  if (exch->worker_manager != nullptr)
    {
      exch->worker_manager->release_workers ();
      exch->worker_manager = nullptr;
    }

  if (exch->is_buildvalue && exch->bv_borrowed && exch->bv_rh != nullptr)
    {
      (void) exch->bv_rh->rehome_agg_list (thread_p, parallel_scan::agg_rehome_dir::DISCARD);
      exch->bv_borrowed = false;
    }

  workmem_query_ctx_t *qctx = exch->qctx;

  if (exch->list_rh != nullptr)
    {
      exch->list_rh->read_finalize (thread_p);
      hjoin_qctx_delete (qctx, exch->list_rh);
      exch->list_rh = nullptr;
    }
  if (exch->bv_rh != nullptr)
    {
      exch->bv_rh->read_finalize (thread_p);
      hjoin_qctx_delete (qctx, exch->bv_rh);
      exch->bv_rh = nullptr;
    }

  hjoin_qctx_delete (qctx, exch->work_q);
  exch->work_q = nullptr;
  hjoin_qctx_delete (qctx, exch->free_q);
  exch->free_q = nullptr;

  if (exch->pool != nullptr)
    {
      for (int i = 0; i < exch->pool_cnt; i++)
	{
	  hjoin_qctx_free (qctx, exch->pool[i].oversize_data);
	  exch->pool[i].oversize_data = nullptr;
	  hjoin_qctx_free (qctx, exch->pool[i].data);
	  exch->pool[i].data = nullptr;
	}
      exch->pool = nullptr;
      hjoin_qctx_free (exch->qctx, exch->pool_area);
      exch->pool_area = nullptr;
    }

  if (exch->snapshot_xasl_state != nullptr)
    {
      qexec_free_xasl_state (thread_p, exch->snapshot_xasl_state);
      exch->snapshot_xasl_state = nullptr;
    }

  hjoin_qctx_free (qctx, exch->px_stats);
  exch->px_stats = nullptr;
  hjoin_upstream_clear (&exch->upstream);
  exch->qctx = nullptr;
  hjoin_qctx_delete (qctx, exch);
  if (qctx != nullptr)
    {
      workmem_qctx_detach (qctx);
    }
}

#else /* !SERVER_MODE (SA_MODE) */

int
hjoin_px_exchange_maybe_setup (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_STATE * xasl_state,
			       int *dist_stage_idx_out)
{
  (void) thread_p;
  (void) root_xasl;
  (void) xasl_state;
  *dist_stage_idx_out = 0;
  return NO_ERROR;
}

SCAN_CODE
qexec_execute_hash_probe_exchange (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state,
				   QFILE_TUPLE_RECORD * ignore, void *next_scan_fnc_void)
{
  return qexec_execute_hash_probe (thread_p, xasl, xasl_state, ignore, next_scan_fnc_void);
}

int
hjoin_px_exchange_finish (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_STATE * xasl_state, bool normal_eof,
			  bool * early_stopped_out)
{
  (void) thread_p;
  (void) root_xasl;
  (void) xasl_state;
  (void) normal_eof;
  *early_stopped_out = false;
  return NO_ERROR;
}

void
hjoin_px_exchange_destroy (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl)
{
  (void) thread_p;
  (void) root_xasl;
}

#endif /* SERVER_MODE */
