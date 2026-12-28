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
 * query_hash_join.h - Streaming hash join (HASHBUILD_PROC + TARGET_HASH_PROBE)
 */

#ifndef _QUERY_HASH_JOIN_H_
#define _QUERY_HASH_JOIN_H_

#ident "$Id$"

#include "dbtype_def.h"
#include "domain_rules.h"
#include "object_domain.h"
#include "query_list.h"
#include "storage_common.h"
#include "thread_compat.hpp"
#include "tsc_timer.h"

/* Forward declarations */
typedef struct val_descr VAL_DESCR;
typedef struct val_list_node VAL_LIST;
typedef struct xasl_node XASL_NODE;
struct xasl_state;
struct rtmem_query_ctx;

#define HJOIN_MIN_NUM_PARTS		2
#define HJOIN_DEFAULT_NUM_PARTS		16
#define HJOIN_UNKNOWN_MAX_PARTS		256
#define HJOIN_MAX_NUM_PARTS		2048

#define HJOIN_RTF_MAX_KEYS		8
#define HJOIN_RTF_MAX_PER_SCAN		8
#define HJOIN_RTF_PROBE_SAMPLE		4096

/*
 * 64-bit avalanche mixer (SplitMix64 finalizer) applied to the 32-bit canonical key hash.
 */
static inline UINT64
hjoin_mix64 (UINT32 h32)
{
  UINT64 z = (UINT64) h32 + 0x9E3779B97F4A7C15ULL;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

static inline int
hjoin_part_of_hash (UINT64 h64, int num_parts)
{
  /* Top bits are independent of low bucket bits and Bloom word/bit indices. */
  return (int) ((h64 >> 48) & (UINT64) (num_parts - 1));
}

#if defined (SERVER_MODE) || defined (SA_MODE)

/*
 * Blocked Bloom runtime filter (single 64-bit word, 2 bits per key: 1 cache-line load per probe).
 */
struct rtmem_query_ctx;

typedef struct hjoin_runtime_filter HJOIN_RUNTIME_FILTER;
struct hjoin_runtime_filter
{
  UINT64 *words;		/* [word_mask + 1] 64-bit blocks */
  UINT64 word_mask;		/* (num_words - 1), power-of-2 - 1 */
  UINT64 n_keys;		/* build rows inserted into the filter */
  struct rtmem_query_ctx *qctx;	/* owning query-lifetime context for words + struct */
  struct workmem_area *wm_area;	/* of the join: the words are a part of what it uses */
};

static inline void
hjoin_rtf_insert_hash64 (HJOIN_RUNTIME_FILTER * rtf, UINT64 h64)
{
  UINT64 idx = (h64 >> 6) & rtf->word_mask;
  UINT64 mask = (1ULL << (h64 & 63)) | (1ULL << ((h64 >> 26) & 63));
  rtf->words[idx] |= mask;
}

static inline bool
hjoin_rtf_test_words (const UINT64 * words, UINT64 word_mask, UINT64 h64)
{
  UINT64 idx = (h64 >> 6) & word_mask;
  UINT64 mask = (1ULL << (h64 & 63)) | (1ULL << ((h64 >> 26) & 63));
  return (words[idx] & mask) == mask;
}

static inline bool
hjoin_rtf_test_hash64 (const HJOIN_RUNTIME_FILTER * rtf, UINT64 h64)
{
  return hjoin_rtf_test_words (rtf->words, rtf->word_mask, h64);
}

/*
 * Per-key compile-time resolved domain, converter, and comparison of a probe and a build value
 * (domain_decide_hash_join_key ()): with coercion for keys of two types and for JSON and collection keys.
 */
typedef struct hjoin_key_domain HJOIN_KEY_DOMAIN;
struct hjoin_key_domain
{
  TP_DOMAIN *probe_dom;
  TP_DOMAIN *build_dom;
  TP_DOMAIN *common_dom;	/* NULL if neither side converts */
  int probe_conv_kind;		/* DOMAIN_HASH_KEY_AS_IS / CONVERTED / COERCED */
  int build_conv_kind;		/* DOMAIN_HASH_KEY_AS_IS / CONVERTED / COERCED */
  TP_VALUE_CONVERTER probe_conv;
  TP_VALUE_CONVERTER build_conv;
  DOMAIN_COMPARE compare;
};

/*
 * Trace statistics for HASHBUILD_PROC and TARGET_HASH_PROBE.
 */
typedef struct hashbuild_stats HASHBUILD_STATS;
struct hashbuild_stats
{
  TSCTIMEVAL elapsed_time;
  UINT64 fetches;
  UINT64 ioreads;
  UINT64 build_rows;
  UINT64 null_key_rows;
  UINT64 resident_rows;
  UINT64 resident_bytes;
  UINT64 spilled_rows;
  UINT32 spilled_parts;
  UINT32 num_parallel_threads;
  bool part0_evicted;
  INT64 rtf_keys;		/* -1 if not built */
  INT64 rtf_rows;
  INT64 rtf_dropped;
  INT64 rtf_off;
  bool rtf_applied;
};

/* a count of each worker: the smallest and the largest */
typedef struct hjoin_stat_range HJOIN_STAT_RANGE;
struct hjoin_stat_range
{
  UINT64 min;
  UINT64 max;
};

typedef struct hashprobe_stats HASHPROBE_STATS;
struct hashprobe_stats
{
  /* the rows looked up as they arrived: time is the stage's own, without the scans after it */
  UINT64 time_usec;
  UINT64 probe_rows;
  UINT64 key_rows;
  UINT64 matched_rows;

  /* the workers that took the rows from the exchange queue */
  UINT32 exch_workers;
  HJOIN_STAT_RANGE exch_time_usec;
  HJOIN_STAT_RANGE exch_probe_rows;
  HJOIN_STAT_RANGE exch_matched_rows;

  /* the rows of spilled partitions, read back and joined after the first scan ended */
  UINT64 spilled_probe_rows;
  UINT32 p2_workers;
  HJOIN_STAT_RANGE p2_time_usec;	/* min == max when no worker ran */
  UINT64 p2_fetches;
  UINT64 p2_ioreads;
  UINT64 p2_probe_rows;
  UINT64 p2_matched_rows;
  bool reversed;		/* true if any spilled JOIN_INNER partition reversed build and probe roles */
};

/* Opaque runtime state structs owned by HASHBUILD_PROC and TARGET_HASH_PROBE */
struct hjoin_build_state;
struct hjoin_probe_state;
struct hjoin_px_build_worker;
struct hjoin_px_exchange;

/*
 * One pushed runtime filter entry attached to a driving scan XASL_NODE.
 */
typedef struct hjoin_rtf_entry HJOIN_RTF_ENTRY;
struct hjoin_rtf_entry
{
  const HJOIN_RUNTIME_FILTER *rtf;	/* owned by build_xasl->proc.hashbuild.build_state */
  XASL_NODE *build_xasl;	/* owner HASHBUILD_PROC for trace stats */
  int key_cnt;			/* 1 .. HJOIN_RTF_MAX_KEYS */
  DB_VALUE *key_vals[HJOIN_RTF_MAX_KEYS];	/* probe key DB_VALUE slots (target or outer stage val_list) */
  bool key_is_outer[HJOIN_RTF_MAX_KEYS];	/* true iff key_vals[k] belongs to a stage strictly outer to target */
  const HJOIN_KEY_DOMAIN *key_domains;	/* [key_cnt] borrowed from probe_spec */
  INT64 rows;
  INT64 dropped;
  INT64 off_at;			/* 0 while active, row count when adaptive disable turned it off */
  bool applied;
  bool active;			/* false after adaptive disable */
  bool in_batch;		/* true while expr_batch evaluates this entry on heap pages */
};

typedef struct hjoin_rtf_list HJOIN_RTF_LIST;
struct hjoin_rtf_list
{
  struct rtmem_query_ctx *qctx;
  int count;
  HJOIN_RTF_ENTRY entries[HJOIN_RTF_MAX_PER_SCAN];
};

/* the records of one bucket of a hash table, read in turn (hjoin_ht_iter_next (), hjoin_lookup_next ()) */
typedef struct hjoin_ht_iter HJOIN_HT_ITER;
struct hjoin_ht_iter
{
  uintptr_t state;
};

/* Converter lookup (used by stream_to_xasl.c on unpack) */
extern TP_VALUE_CONVERTER hjoin_key_converter (int conv_kind, DB_TYPE source, const TP_DOMAIN * common);

/* Chain preparation, RTF pushdown & latch checks */
extern void hjoin_prepare_chain_before_aptrs (XASL_NODE * root_xasl);
extern int hjoin_prepare_chain_after_aptrs (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, bool * empty_short_circuit);
extern void hjoin_chain_release_rtfs (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl);
extern bool hjoin_chain_has_hash_probe (const XASL_NODE * root_xasl);
extern bool hjoin_chain_defers_rows (const XASL_NODE * xasl);
extern void hjoin_build_stats_reset (HASHBUILD_STATS * stats);

/* Multi-stage Blocked Bloom RTF runtime helpers */
extern bool hjoin_rtf_entry_sample (HJOIN_RTF_ENTRY * entry);
extern void hjoin_rtf_list_mark_applied (XASL_NODE * xasl);
extern unsigned int hjoin_rtf_list_account_batch (XASL_NODE * xasl, const INT64 * rows, const INT64 * dropped);
extern bool hjoin_rtf_list_pass_row (XASL_NODE * xasl, bool skip_batch_entries, unsigned int *disabled_mask_out);
extern int hjoin_rtf_hash_probe_key (const HJOIN_KEY_DOMAIN * kd, const DB_VALUE * val, UINT64 * out_hash64);
extern int hjoin_rtf_bind_clone (THREAD_ENTRY * thread_p, XASL_NODE * clone, const XASL_NODE * orig);
extern void hjoin_rtf_unbind_clone (THREAD_ENTRY * thread_p, XASL_NODE * clone, XASL_NODE * orig);
extern void hjoin_rtf_free_list (THREAD_ENTRY * thread_p, XASL_NODE * xasl);

/* HASHBUILD_PROC lifecycle (serial + parallel co-operative exchange) */
extern int hjoin_build_start (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl, QUERY_ID query_id, VAL_DESCR * vd);
extern int hjoin_build_insert_row (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl, VAL_DESCR * vd);
extern int hjoin_build_end (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl);
extern void hjoin_build_clear (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl);

extern int hjoin_px_build_leader_append (THREAD_ENTRY * thread_p, XASL_NODE * orig_build_xasl,
					 struct hjoin_px_build_worker **workers, int n_workers);
extern struct hjoin_px_build_worker *hjoin_px_build_worker_create (THREAD_ENTRY * thread_p, XASL_NODE * orig_build_xasl,
								   XASL_NODE * clone_build_xasl, QUERY_ID query_id,
								   bool append, int parallelism);
extern int hjoin_px_build_worker_insert (THREAD_ENTRY * thread_p, struct hjoin_px_build_worker *worker,
					 XASL_NODE * clone_build_xasl, VAL_DESCR * vd);
extern int hjoin_px_build_worker_finish (THREAD_ENTRY * thread_p, struct hjoin_px_build_worker *worker, bool has_error);
extern int hjoin_px_build_leader_finalize (THREAD_ENTRY * thread_p, XASL_NODE * orig_build_xasl,
					   struct hjoin_px_build_worker **workers, int n_workers,
					   void *px_worker_manager_p);
extern void hjoin_px_build_workers_destroy (THREAD_ENTRY * thread_p, struct hjoin_px_build_worker **workers,
					    int n_workers);

/* Dedicated EXPR_CHUNK_NODE batch consumer for HASHBUILD_PROC (serial + parallel). */
struct expr_batch_hbuild_map;
struct expr_chunk_node;
struct expr_batch_plan;
struct expr_batch;
struct scan_batch_project;
typedef struct hjoin_batch_build_state HJOIN_BATCH_BUILD_STATE;
struct hjoin_batch_build_state
{
  XASL_NODE *build_xasl;	/* leader or worker clone HASHBUILD_PROC */
  VAL_DESCR *vd;
  struct hjoin_px_build_worker *px_worker;	/* NULL for serial build */
  struct scan_batch_project *fallback;	/* row-path fallback when !expr_batch_hbuild_direct () */
};
extern bool hjoin_batch_build_init_map (XASL_NODE * build_xasl, struct hjoin_px_build_worker *px_worker,
					struct expr_batch_hbuild_map *map_out);
extern int hjoin_batch_build_consume (THREAD_ENTRY * thread_p, struct expr_chunk_node *node,
				      struct expr_batch_plan *plan, struct expr_batch *batch);

/* TARGET_HASH_PROBE lifecycle (serial + parallel px_scan) */
extern int hjoin_probe_open (THREAD_ENTRY * thread_p, XASL_NODE * probe_xasl, XASL_NODE * root_xasl, QUERY_ID query_id,
			     VAL_DESCR * vd);
extern void hjoin_probe_reset_row (XASL_NODE * probe_xasl);
extern void hjoin_probe_clear (THREAD_ENTRY * thread_p, XASL_NODE * probe_xasl);
extern int hjoin_probe_bind_worker_chain (THREAD_ENTRY * thread_p, XASL_NODE * clone_root, XASL_NODE * orig_root,
					  QUERY_ID query_id, VAL_DESCR * vd);
extern void hjoin_probe_unbind_worker_chain (THREAD_ENTRY * thread_p, XASL_NODE * clone_root, XASL_NODE * orig_root,
					     bool has_error);

/* Streaming probe next() state machine: the entry of a stage, and its row path */
extern SCAN_CODE qexec_execute_hash_probe (THREAD_ENTRY * thread_p, XASL_NODE * xasl, struct xasl_state *xasl_state,
					   QFILE_TUPLE_RECORD * ignore, void *next_scan_fnc_void);
extern SCAN_CODE hjoin_probe_next_row (THREAD_ENTRY * thread_p, XASL_NODE * xasl, struct xasl_state *xasl_state,
				       QFILE_TUPLE_RECORD * ignore, void *next_scan_fnc_void);
extern bool hjoin_probe_passes_batch (const XASL_NODE * probe_xasl);
extern bool hjoin_probe_follows_plain_scans (const XASL_NODE * probe_xasl);
extern UINT64 hjoin_chain_effective_probe_pages (const XASL_NODE * root_xasl, UINT64 driving_pages);

/* Adaptive serial-to-parallel probe exchange queue (CBRD-28345) */
extern int hjoin_px_exchange_maybe_setup (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl,
					  struct xasl_state *xasl_state, int *dist_stage_idx_out);
extern SCAN_CODE qexec_execute_hash_probe_exchange (THREAD_ENTRY * thread_p, XASL_NODE * xasl,
						    struct xasl_state *xasl_state, QFILE_TUPLE_RECORD * ignore,
						    void *next_scan_fnc_void);
extern int hjoin_px_exchange_finish (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, struct xasl_state *xasl_state,
				     bool normal_eof, bool * early_stopped_out);
extern void hjoin_px_exchange_destroy (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl);

/* Synchronized Phase 2 EOF drain (called after driving scan closes cleanly) */
extern int qexec_hash_join_phase2_drain (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, struct xasl_state *xasl_state,
					 QFILE_TUPLE_RECORD * tplrec);

/*
 * A list's tuples under a hash their reader computes and compares by itself (CBRD-27529, query_hash_lookup.cpp): the
 * hash join's table and record layout, without its key domains, spill and parallel build. Built by one thread, then
 * only read, by any thread.
 */
struct hjoin_ht;
extern struct hjoin_ht *hjoin_lookup_create (struct rtmem_query_ctx *qctx, INT64 est_tuples);
extern int hjoin_lookup_insert (struct hjoin_ht *ht, UINT32 hash32, QFILE_TUPLE tpl);
extern size_t hjoin_lookup_resident_bytes (const struct hjoin_ht *ht);
extern void hjoin_lookup_start (const struct hjoin_ht *ht, UINT32 hash32, HJOIN_HT_ITER * iter);
extern QFILE_TUPLE hjoin_lookup_next (HJOIN_HT_ITER * iter, UINT32 hash32);
extern void hjoin_lookup_destroy (struct hjoin_ht *ht);

#endif /* defined (SERVER_MODE) || defined (SA_MODE) */

#endif /* _QUERY_HASH_JOIN_H_ */
