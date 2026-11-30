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

#define HJOIN_DEFAULT_NUM_PARTS		16
#define HJOIN_MAX_NUM_PARTS		64
#define HJOIN_RADIX_BITS		6
#define HJOIN_RADIX_SLICES		(1 << HJOIN_RADIX_BITS)	/* 64 disjoint radix slices */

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
 * Per-key compile-time resolved domain, converter, and uncoerced comparison.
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

typedef struct hashprobe_stats HASHPROBE_STATS;
struct hashprobe_stats
{
  TSCTIMEVAL elapsed_time;
  UINT64 fetches;
  UINT64 ioreads;
  UINT64 probe_rows;
  UINT64 matched_rows;
  UINT64 spilled_probe_rows;
  UINT64 phase2_probe_rows;
  UINT64 phase2_chunks;
  UINT32 num_parallel_threads;
};

/* Opaque runtime state structs owned by HASHBUILD_PROC and TARGET_HASH_PROBE */
struct hjoin_build_state;
struct hjoin_probe_state;
struct hjoin_rtf_list;

/* Converter lookup (used by stream_to_xasl.c on unpack) */
extern TP_VALUE_CONVERTER hjoin_key_converter (int conv_kind, DB_TYPE source, const TP_DOMAIN * common);

/* Chain preparation & latch checks */
extern int hjoin_prepare_chain_after_aptrs (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl,
					    bool * empty_short_circuit);
extern bool hjoin_chain_has_hash_probe (const XASL_NODE * root_xasl);
extern bool hjoin_chain_has_dptr_and_hash_probe (const XASL_NODE * root_xasl);

/* HASHBUILD_PROC lifecycle (serial in-memory) */
extern int hjoin_build_start (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl, QUERY_ID query_id, VAL_DESCR * vd);
extern int hjoin_build_insert_row (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl, VAL_DESCR * vd);
extern int hjoin_build_end (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl);
extern void hjoin_build_clear (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl);

/* TARGET_HASH_PROBE lifecycle (serial in-memory) */
extern int hjoin_probe_open (THREAD_ENTRY * thread_p, XASL_NODE * probe_xasl, XASL_NODE * root_xasl, QUERY_ID query_id,
			     VAL_DESCR * vd);
extern void hjoin_probe_reset_row (XASL_NODE * probe_xasl);
extern void hjoin_probe_clear (THREAD_ENTRY * thread_p, XASL_NODE * probe_xasl);

/* Streaming probe next() state machine */
extern SCAN_CODE qexec_execute_hash_probe (THREAD_ENTRY * thread_p, XASL_NODE * xasl, struct xasl_state *xasl_state,
					   QFILE_TUPLE_RECORD * ignore, void *next_scan_fnc_void);

/* Synchronized Phase 2 EOF drain (called after driving scan closes cleanly) */
extern int qexec_hash_join_phase2_drain (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, struct xasl_state *xasl_state,
					 QFILE_TUPLE_RECORD * tplrec);

#endif /* defined (SERVER_MODE) || defined (SA_MODE) */

#endif /* _QUERY_HASH_JOIN_H_ */
