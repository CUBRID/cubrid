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

#ifndef _OOS_FILE_HPP_
#define _OOS_FILE_HPP_

#include "dbtype_def.h"		/* DB_BIGINT */
#include "log_lsa.hpp"
#include "memory_private_allocator.hpp"
#include "recovery.h"		/* LOG_RCV */
#include "span.hpp"
#include "storage_common.h"
#include "thread_compat.hpp"

#include <cstdint>
#include <vector>

struct oos_record_header
{
  INT64 total_data_length;	/* total length of user data across all chunks (excluding OOS headers); for an internal
				 * LOB chain, the value's length before compression, not the bytes its chunks hold */
  int chunk_index;		/* 0 at the head, one more at each chunk toward the tail; an internal LOB chain
				 * skips the indexes its compressed units leave unused */
  OID next_chunk_oid;		/* OID of next chunk, or NULL OID if this is the last */
  LOG_LSA next_chunk_stamp;	/* identity stamp the next chunk carries, or NULL_LSA if this is the last.
				 * Chains are written tail first, so it is known when this link is written.
				 * The reclaimer follows a link only when the slot it names still carries
				 * this stamp, so a rerun never walks into a reused slot (ADR-0008), and a
				 * read checks it the same way, so a read that overlaps a reclaim never
				 * returns bytes of a reused slot (CBRD-27981). */
  LOG_LSA identity_stamp;	/* Identity stamp of this chunk (CBRD-26950): the page LSA observed under
				 * the write latch immediately before this chunk's insert was logged. The
				 * head chunk's value is also stored in the owning heap record's OOS inline
				 * stub, and oos_delete reclaims a chain only when the two are equal, so with
				 * logging enabled a reused (volid|pageid|slotid) is never mistaken for the
				 * chunk a stale OOS reference was created for. Distinct stamps across slot
				 * reuse need the skipped-append case to be impossible, so they are a
				 * logged-operation guarantee only; see the invariants at the issuing site in
				 * oos_file.cpp. Each chunk carries the LSA of its own page; only the head
				 * chunk's value reaches the stub. */
};
using OOS_RECORD_HEADER = struct oos_record_header;

#define OOS_RECORD_HEADER_SIZE ((int) sizeof (OOS_RECORD_HEADER))

/* Reference to one OOS value chain: the head OOS OID plus the identity stamp the chain was created
 * with. This is the parsed form of a heap record's OOS inline stub. Keeping the pair in one value
 * means it can never be split by accident on the way to oos_delete or oos_read (CBRD-26950). */
struct oos_chain_ref
{
  OID head_oid;
  LOG_LSA identity_stamp;
};

/* Reclaim intents (ADR-0008). A unit that decides chains are dead records them as a postpone, so the
 * chunks are deleted only after that unit commits, with redo-only records:
 *   RVOOS_RECLAIM_POSTPONE      : REMOVE (vacuum sysop) and the SA/non-MVCC eager path. The postpone
 *                                 runs oos_delete on each reference. The eager path holds heap data
 *                                 pages, so its intent names the heap file and the postpone finds the
 *                                 OOS file in the heap header (oos_log_heap_reclaim_intent).
 *   RVOOS_UPDATE_DROP_POSTPONE  : an MVCC UPDATE. The postpone appends RVOOS_NOTIFY_VACUUM under the
 *                                 UPDATE's MVCCID; vacuum runs oos_delete once no snapshot can still
 *                                 read the old version.
 * An abort of the deciding unit, including a statement or savepoint rollback, discards the postpone.
 * A failed reclaim stops the server (fail-stop) so restart recovery reruns the durable postpone, except
 * for a malformed chain, which a rerun rejects again: it is reported and left in place. */
enum oos_reclaim_intent_flag
{
  OOS_RECLAIM_DIAGNOSE_SKIPS = 0x1,	/* the owner held the only reference; report a skipped chain */
  OOS_RECLAIM_INTERNAL_LOB = 0x2	/* the chains are in the heap's internal LOB file, not its OOS file */
};

using oos_chain_ref_vec = cubmem::vector<oos_chain_ref>;
using oos_vfid_vec = cubmem::vector<VFID>;

extern int oos_log_reclaim_intent (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const OID &owner_oid, int flags,
				   const char *op_ctx, cubbase::span<const oos_chain_ref> refs);
extern int oos_log_reclaim_intent (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const OID &owner_oid, int flags,
				   const char *op_ctx, const oos_chain_ref_vec &refs);
extern int oos_log_heap_reclaim_intent (THREAD_ENTRY *thread_p, const HFID &heap_hfid, const OID &owner_oid,
					int flags, const char *op_ctx, cubbase::span<const oos_chain_ref> refs);
extern int oos_log_heap_reclaim_intent (THREAD_ENTRY *thread_p, const HFID &heap_hfid, const OID &owner_oid,
					int flags, const char *op_ctx, const oos_chain_ref_vec &refs);
extern int oos_log_update_drop_intent (THREAD_ENTRY *thread_p, const HFID &heap_hfid,
				       cubbase::span<const oos_chain_ref> refs, int flags = 0);
extern int oos_log_update_drop_intent (THREAD_ENTRY *thread_p, const HFID &heap_hfid,
				       const oos_chain_ref_vec &refs, int flags = 0);
#if defined (CUBRID_UNIT_TEST_ENABLED)
inline int
oos_log_reclaim_intent (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const OID &owner_oid, int flags,
			const char *op_ctx, const std::vector<oos_chain_ref> &refs)
{
  return oos_log_reclaim_intent (thread_p, oos_vfid, owner_oid, flags, op_ctx,
				 cubbase::span<const oos_chain_ref> (refs.data (), refs.size ()));
}
inline int
oos_log_heap_reclaim_intent (THREAD_ENTRY *thread_p, const HFID &heap_hfid, const OID &owner_oid, int flags,
			     const char *op_ctx, const std::vector<oos_chain_ref> &refs)
{
  return oos_log_heap_reclaim_intent (thread_p, heap_hfid, owner_oid, flags, op_ctx,
				      cubbase::span<const oos_chain_ref> (refs.data (), refs.size ()));
}
inline int
oos_log_update_drop_intent (THREAD_ENTRY *thread_p, const HFID &heap_hfid, const std::vector<oos_chain_ref> &refs,
			    int flags = 0)
{
  return oos_log_update_drop_intent (thread_p, heap_hfid,
				     cubbase::span<const oos_chain_ref> (refs.data (), refs.size ()), flags);
}
#endif /* CUBRID_UNIT_TEST_ENABLED */
/* Vacuum's consumer of one RVOOS_NOTIFY_VACUUM record. Returns NO_ERROR, ER_INTERRUPTED (shutdown), the error
 * of a failed heap header lookup for the OOS file, whose heap is returned through heap_hfid_out (the caller
 * leaves the block for a later run), or, with defer_transient, ER_VACUUM_OOS_RECLAIM_DEFERRED for a wait that
 * timed out or a failed allocation in the reclaim (the caller leaves the block for a later run, which finishes
 * the chains); any other failure stops the server, so restart processes the block again. A notification that
 * needs the OOS file of a heap in deferred_heaps (may be NULL) is left alone: NO_ERROR, nothing reclaimed,
 * because the caller already left the block for a later run. notify_data is copied before the first page fix,
 * so it may point into the caller's log page. */
extern int oos_reclaim_notified_chains (THREAD_ENTRY *thread_p, const char *notify_data, int notify_length,
					HFID *heap_hfid_out, const oos_vfid_vec *deferred_heaps, bool defer_transient);

/* What oos_delete did with the chain a reference names. Every skip is a successful call that modified
 * nothing and set no error: the chain the reference described is gone, and whatever occupies its head
 * location now belongs to another slot or page incarnation. The outcome lets a caller tell a real
 * reclamation from a skip without an occupancy probe, and name the reason when it diagnoses the skip
 * (CBRD-26950). A failed call reports OOS_DELETE_OUTCOME_UNKNOWN, so a caller that
 * reads the outcome before the return code is never told a chain was reclaimed when it was not. */
enum oos_delete_outcome
{
  OOS_DELETE_OUTCOME_UNKNOWN = 0,	/* the call failed; it reached no conclusion about the chain */
  OOS_DELETE_RECLAIMED,			/* the head carried the reference's stamp; every chunk was deleted */
  OOS_DELETE_SKIPPED_PAGE_GONE,		/* the head page is deallocated or no longer an OOS page */
  OOS_DELETE_SKIPPED_SLOT_EMPTY,	/* the head page is an OOS page, but the head slot holds no record */
  OOS_DELETE_SKIPPED_STAMP_MISMATCH	/* the head slot holds a chunk that carries another identity stamp */
};

/* Short, distinct English name of an outcome for diagnostics. */
extern const char *oos_delete_outcome_string (oos_delete_outcome outcome);

/* The OOS inline stub stores the identity stamp as one 64-bit integer written with the bigint
 * helpers, so the stub stays 8-byte aligned at 24 bytes: OID (8) + full length (8) + stamp (8).
 * The stock LSA helper spends 12 bytes and is not used. pageid takes the upper 48 bits and offset
 * the lower 16, so NULL_LSA (-1, -1) packs to -1 and every LOG_LSA round-trips exactly. These two
 * helpers are used only for the stub; the chunk header stores the raw LOG_LSA. */
inline DB_BIGINT
oos_pack_identity_stamp (const LOG_LSA &identity_stamp)
{
  return (DB_BIGINT) (((std::uint64_t) identity_stamp.pageid << 16)
		      | ((std::uint64_t) identity_stamp.offset & 0xFFFFu));
}

inline LOG_LSA
oos_unpack_identity_stamp (DB_BIGINT packed)
{
  return LOG_LSA ((std::int64_t) packed >> 16, (std::int16_t) ((std::uint64_t) packed & 0xFFFFu));
}

/* Alias for a RECDES whose first OOS_RECORD_HEADER_SIZE bytes are the OOS header.
 * Documentation only — no compile-time distinction from RECDES. */
using OOS_RECDES = RECDES;

/* Caller-owned byte span for OOS payloads. size() is the authoritative length;
 * oos_insert only reads from it, oos_read only writes. Named alias because the
 * .c-file formatter mangles `cubbase::span<char>(...)`'s angle brackets. */
using oos_buffer = cubbase::span<char>;

struct oos_insert_request
{
  oos_buffer src;
  OID *oid_out;
  LOG_LSA *identity_stamp_out;	/* optional (may be NULL): receives the head chunk's identity stamp */
};

struct oos_read_request
{
  oos_chain_ref ref;
  oos_buffer dest;
};

#define OOS_NUM_BEST_SPACESTATS 10

#define OOS_STATS_NEXT_BEST_INDEX(i) \
  (((i) + 1) % OOS_NUM_BEST_SPACESTATS)

typedef struct oos_bestspace OOS_BESTSPACE;
struct oos_bestspace
{
  VPID vpid;
  int freespace;
};

typedef struct oos_hdr_stats OOS_HDR_STATS;
struct oos_hdr_stats
{
  VFID oos_vfid;
  struct
  {
    int num_pages;
    int num_recs;
    float recs_sumlen;
    int num_other_high_best;
    int num_high_best;
    int num_substitutions;
    int num_second_best;
    int head_second_best;
    int tail_second_best;
    int head;
    VPID full_search_vpid;
    VPID second_best[OOS_NUM_BEST_SPACESTATS];
    OOS_BESTSPACE best[OOS_NUM_BEST_SPACESTATS];
  } estimates;

  int reserve0_for_future;
  int reserve1_for_future;
};

extern int oos_create_file (THREAD_ENTRY *thread_p, const HFID &heap_hfid, const OID &class_oid, VFID &oos_vfid);
/* Internal LOB storage reuses the OOS file layout under its own file type; the owner descriptor is required so
 * FILE_INTERNAL_LOB stays traversable and lock-protectable exactly like FILE_OOS. */
extern int oos_create_file_with_type (THREAD_ENTRY *thread_p, int file_type, const HFID &heap_hfid,
				      const OID &class_oid, VFID &oos_vfid);
#if defined (CUBRID_UNIT_TEST_ENABLED)
/* Low-level OOS tests use a synthetic, non-null owner descriptor while exercising storage in isolation. */
extern int oos_create_file (THREAD_ENTRY *thread_p, VFID &oos_vfid);
#endif /* CUBRID_UNIT_TEST_ENABLED */
extern int oos_remove_file (THREAD_ENTRY *thread_p, const VFID &oos_vfid);
/* Forgets the bestspace hints of an OOS file that file_destroy destroys. */
extern void oos_bestspace_drop_file (THREAD_ENTRY *thread_p, const VFID &oos_vfid);
/* Inserts src.size() bytes; on multi-page payloads, oid is the head-chunk OID. identity_stamp_out
 * (optional) receives the head chunk's identity stamp; a caller that persists an OOS inline stub
 * must store it next to the head OOS OID (CBRD-26950). */
extern int oos_insert (THREAD_ENTRY *thread_p, const VFID &oos_vfid, oos_buffer src, OID &oid,
		       LOG_LSA *identity_stamp_out = NULL);
/* Inserts requests in logical order; each request receives its head OOS OID and, when asked, the
 * head chunk's identity stamp. */
extern int oos_insert_many (THREAD_ENTRY *thread_p, const VFID &oos_vfid, cubbase::span<oos_insert_request> requests);

/* ---- Incremental chain writer ----------------------------------------------------------------
 *
 * Builds the same chunk chain as oos_insert () without the whole value in memory, except that
 * oos_chain_insert_skip_to () can leave chunk indexes unused, as an internal LOB chain does.  Chunks come TAIL-FIRST,
 * so each header is stamped with the already-written next chunk's OID and the last one inserted is the head.  Each
 * is published for replication as a standalone record; the chunk indexes must be known up front.
 */
struct oos_chain_writer
{
  VFID oos_vfid;
  INT64 total_data_length;	/* stamped into every chunk header */
  int next_index;		/* chunk_index of the next chunk to insert; counts down to 0 (head) */
  OID next_chunk_oid;		/* the already-written following chunk; NULL while writing the tail */
  LOG_LSA next_chunk_stamp;	/* that chunk's identity stamp, stored in the link (ADR-0008) */
};
using OOS_CHAIN_WRITER = struct oos_chain_writer;

/* Usable payload bytes in one chunk (the chain header is already excluded). */
extern int oos_chain_max_chunk_payload (void);
/* index_count: the chunk indexes of the chain are below it (>= 1); the first chunk inserted takes the highest. */
extern void oos_chain_insert_begin (const VFID &oos_vfid, INT64 total_data_length, int index_count,
				    OOS_CHAIN_WRITER &writer);
/* The next chunk inserted takes chunk_index, which may not be above the next index; the indexes skipped stay unused
 * (an internal LOB unit that compression shortened). */
extern int oos_chain_insert_skip_to (OOS_CHAIN_WRITER &writer, int chunk_index);
/* Inserts the next chunk (tail-first order) and returns its OID; identity_stamp_out (optional) receives the
 * chunk's identity stamp, and the head chunk's is the one the OOS inline stub must carry. */
extern int oos_chain_insert_next (THREAD_ENTRY *thread_p, OOS_CHAIN_WRITER &writer, oos_buffer chunk, OID &oid,
				  LOG_LSA *identity_stamp_out = NULL);
/* Inserts one chunk with a caller-supplied chain position.  Used where the position is dictated from
 * outside instead of a local countdown - notably HA apply, which re-inserts a replicated chunk keeping
 * the master's chunk_index but relinking next_chunk_oid to the slave's own preceding chunk. */
extern int oos_chain_insert_chunk (THREAD_ENTRY *thread_p, const VFID &oos_vfid, oos_buffer chunk,
				   INT64 total_data_length, int chunk_index, const OID &next_chunk_oid,
				   const LOG_LSA &next_chunk_stamp, OID &oid,
				   LOG_LSA *identity_stamp_out = NULL);
/* Reads one chunk addressed directly by OID, returning its chain header (with its identity stamp) and payload; an
 * empty dest fetches only the header (to walk a chain without copying payload). */
extern int oos_chain_read_chunk (THREAD_ENTRY *thread_p, const OID &oid, oos_buffer dest, int &payload_len,
				 OOS_RECORD_HEADER &header);
/* True when the next chunk to insert is the chain head (chunk_index 0). */
extern bool oos_chain_insert_is_head_next (const OOS_CHAIN_WRITER &writer);
/* True once every chunk has been inserted (the last returned OID is the head). */
extern bool oos_chain_insert_done (const OOS_CHAIN_WRITER &writer);
/* Reads exactly dest.size() bytes of the chain ref names; the caller obtains the length from the
 * heap record's inline 8B field (or oos_get_length in tests) and sizes dest. A stale reference fails
 * with ER_HEAP_OOS_CORRUPTED_RECORD and, as long as the chain was written with logging enabled
 * (identity stamps are unique across slot reuse only for logged writes; see oos_delete), never
 * delivers another chain's bytes into dest: a deallocated head page, a head page that is no longer an
 * OOS page, a missing head slot, a head chunk whose identity stamp differs from ref.identity_stamp,
 * and a stamp-matching target that is not a chain head are all rejected before any payload is
 * copied. Every continuation chunk is checked the same way against the link of the chunk before it
 * (next-chunk OID and next-chunk stamp), so a read that passed the head check while the reclaimer was
 * deleting the chain from its tail fails at the first deleted, reused or deallocated continuation
 * instead of returning bytes of another chain (CBRD-27981). Identity is compared before the current
 * occupant's position and length are interpreted; only the minimum record size, which every record
 * of an OOS page meets, is checked first. Operational failures (I/O, interrupt) keep their own error.
 * Every chunk page is fixed with the deallocation-tolerant fix, whose sector-reservation check is
 * served from disk_manager's in-memory bitmap cache after restart recovery (CBRD-26950, CBRD-27981). */
extern int oos_read (THREAD_ENTRY *thread_p, const oos_chain_ref &ref, oos_buffer dest);
extern int oos_read_many (THREAD_ENTRY *thread_p, cubbase::span<oos_read_request> requests);
/* The OOS reclaimer (ADR-0008): deletes the OOS value chain ref names with redo-only records, so a
 * delete is never undone. Call it only after the unit that decided the chain is dead has committed:
 * from a reclaim postpone, or from vacuum's RVOOS_NOTIFY_VACUUM consumer. It proves target identity
 * first: the head chunk must carry ref.identity_stamp, and every link is followed only when the slot
 * it names carries the stamp stored in the link. It deletes from the tail and the head last, so an
 * interrupted reclaim leaves a linked prefix with an intact head and a rerun finishes it.
 * A deallocated head page, a head page that is no longer an OOS page, a missing head slot or a
 * mismatched head stamp is a successful no-op that modifies nothing and leaves the error stack clean,
 * which gives every caller retry idempotency without extra state as long
 * as the chain was written with logging enabled; the page type is checked under the latch before the
 * page is read as a slotted page.
 * A stamp-matching reference to a continuation chunk is malformed and fails with
 * ER_HEAP_OOS_CORRUPTED_RECORD before any chunk is modified, and a reference with no head OOS OID at
 * all fails with ER_HEAP_OOS_INVALID_ARGUMENT. Operational failures keep their own error (CBRD-26950).
 * outcome_out (optional): receives what happened, see oos_delete_outcome. Vacuum passes nothing and
 * stays quiet, because a retry finding its target gone is expected there; the eager cleanup of a
 * non-MVCC UPDATE or DELETE asks and diagnoses every skip, because the row it completes was the only
 * reference and a vanished or reused target is unexpected. */
extern int oos_delete (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const oos_chain_ref &ref,
		       oos_delete_outcome *outcome_out = NULL);
/* Occupancy probe for tests and diagnostics: *out_exists is true iff SOME record occupies the slot
 * at oid. A deallocated page, a page that is no longer an OOS page and a removed slot all report
 * "gone" with NO_ERROR; any other failure is propagated. It proves occupancy, not identity: it
 * cannot tell the chunk a reference was created for from a later occupant of the same slot, so it
 * must never gate a delete. oos_delete verifies identity itself (CBRD-26950). */
extern int oos_chunk_exists (THREAD_ENTRY *thread_p, const OID &oid, bool *out_exists);
/* Reads the identity stamp the head chunk at head_oid currently carries, for building a chain
 * reference in tests and diagnostics. Fails when the page is deallocated or no longer an OOS page,
 * or the slot is absent. */
extern int oos_get_identity_stamp (THREAD_ENTRY *thread_p, const OID &head_oid, LOG_LSA *identity_stamp_out);
extern INT64 oos_get_length (THREAD_ENTRY *thread_p, const OID &oid);

/* Forward-only streaming reader over an OOS chunk chain: open with oos_read_open on the chain reference, then call
 * oos_read_pull until nread == 0.  Memory stays bounded and the chain is walked once, unlike repeated oos_read.
 * A dest with no buffer (data () NULL) skips dest.size () bytes without copying them.
 * A head chunk that does not carry the reference's identity stamp, or a chunk whose slot another chain took while
 * the walk was on its way, fails with ER_HEAP_OOS_CORRUPTED_RECORD. */
struct oos_reader
{
  OID current;			/* chunk currently being read; NULL OID once exhausted */
  LOG_LSA head_identity_stamp;	/* the reference's identity stamp, checked when the head is read */
  LOG_LSA current_identity_stamp;	/* stamp `current` must carry: the previous chunk's link (CBRD-27981) */
  OID prev;			/* the chunk before `current`, which must still link to it */
  LOG_LSA prev_identity_stamp;
  int chunk_consumed;		/* bytes already returned from current chunk's payload */
  int prev_index;		/* chunk_index of `prev`, -1 while `current` is the head: `current` must carry a
				 * higher one, not always the next (an internal LOB chain skips indexes) */
};
using OOS_READER = struct oos_reader;

extern int oos_read_open (THREAD_ENTRY *thread_p, const oos_chain_ref &ref, OOS_READER &reader);
extern int oos_chain_check_link (THREAD_ENTRY *thread_p, const OID &prev, const LOG_LSA &prev_stamp, const OID &next);
extern int oos_read_pull (THREAD_ENTRY *thread_p, OOS_READER &reader, oos_buffer dest, int &nread);

/* checkdb: what oos_check_chain found at the chunk where it stopped. */
enum oos_check_verdict
{
  OOS_CHECK_CHAIN_OK = 0,	/* every chunk is in place and the chain matches the reference */
  OOS_CHECK_PAGE_GONE,		/* the page of the chunk is deallocated or no longer an OOS page */
  OOS_CHECK_SLOT_EMPTY,		/* the slot of the chunk holds no record */
  OOS_CHECK_SHORT_RECORD,	/* the slot holds a record shorter than a chunk header */
  OOS_CHECK_RECORD_OUT_OF_PAGE,	/* the slot holds a record that reaches past the end of its page */
  OOS_CHECK_STAMP_MISMATCH,	/* the chunk carries another identity stamp than the stub or the link expects */
  OOS_CHECK_BAD_CHUNK_INDEX,	/* the chunk is not the next one of the chain (the head must have index 0) */
  OOS_CHECK_BAD_TOTAL_LENGTH,	/* the chunk's chain length differs from the length the stub stores */
  OOS_CHECK_EMPTY_CHUNK,	/* the chunk holds no data */
  OOS_CHECK_BAD_DATA_LENGTH,	/* the chunks hold more or fewer bytes than the chain length */
  OOS_CHECK_TOO_MANY_CHUNKS	/* the links do not end within the chunk count the chain length allows */
};

/* checkdb: the verdict on one chain and where it was reached. */
struct oos_check_report
{
  oos_check_verdict verdict;
  int chunk_index;		/* position in the chain of the chunk the verdict is about; 0 is the head */
  OID chunk_oid;		/* OID of that chunk */
  LOG_LSA expected_stamp;	/* OOS_CHECK_STAMP_MISMATCH: the stamp the stub or the link expects */
  LOG_LSA found_stamp;		/* OOS_CHECK_STAMP_MISMATCH: the stamp the chunk carries */
  INT64 expected;		/* chunk index, chain length or data length the chain must have */
  INT64 found;			/* the value found */
};

/* checkdb: walks the chain ref names, reading the chunk headers only, and checks it against the length the stub
 * stores, with the rules oos_read applies: the head carries ref.identity_stamp, has chunk index 0 and that length;
 * every link leads to a chunk that carries the stamp the link stores and has the next index and the same length;
 * the links end and the chunks hold exactly that many bytes. Every page is fixed with the deallocation-tolerant fix,
 * so a link into a deallocated page is a verdict, not an assertion. Returns NO_ERROR with the verdict in report_out,
 * or the error of an operational failure (I/O, interrupt). */
extern int oos_check_chain (THREAD_ENTRY *thread_p, const oos_chain_ref &ref, DB_BIGINT length,
			    oos_check_report &report_out);
/* checkdb: writes an English description of a verdict other than OOS_CHECK_CHAIN_OK to buf. */
extern void oos_check_describe (const oos_check_report &report, char *buf, std::size_t buf_size);

/* Strict order of chain references by head OID and then identity stamp, for sorted lookups. */
inline bool
oos_chain_ref_less (const oos_chain_ref &a, const oos_chain_ref &b)
{
  if (a.head_oid.volid != b.head_oid.volid)
    {
      return a.head_oid.volid < b.head_oid.volid;
    }
  if (a.head_oid.pageid != b.head_oid.pageid)
    {
      return a.head_oid.pageid < b.head_oid.pageid;
    }
  if (a.head_oid.slotid != b.head_oid.slotid)
    {
      return a.head_oid.slotid < b.head_oid.slotid;
    }
  return LSA_LT (&a.identity_stamp, &b.identity_stamp);
}

/* checkdb: a chain head (chunk index 0) of an OOS file and the chain length it stores. */
struct oos_check_head
{
  oos_chain_ref ref;
  int length;
};

/* checkdb: appends to unreferenced_out every chain head of oos_vfid whose OID and identity stamp no element of
 * sorted_refs (sorted by oos_chain_ref_less) has. The caller must exclude every writer of the file and every pending
 * reclaim for the result to be exact. */
using oos_check_head_vec = cubmem::vector<oos_check_head>;
extern int oos_check_find_unreferenced_heads (THREAD_ENTRY *thread_p, const VFID &oos_vfid,
    const oos_chain_ref_vec &sorted_refs,
    oos_check_head_vec &unreferenced_out);

extern int oos_rv_redo_delete (THREAD_ENTRY *thread_p, LOG_RCV *rcv);
extern int oos_rv_undo_insert (THREAD_ENTRY *thread_p, LOG_RCV *rcv);
extern int oos_rv_redo_insert (THREAD_ENTRY *thread_p, LOG_RCV *rcv);
extern int oos_rv_reclaim_on_postpone (THREAD_ENTRY *thread_p, LOG_RCV *rcv);
extern int oos_rv_update_drop_on_postpone (THREAD_ENTRY *thread_p, LOG_RCV *rcv);
extern void oos_rv_dump_reclaim_intent (FILE *fp, int length, void *data);

typedef enum
{
  OOS_FINDSPACE_FOUND = 0,
  OOS_FINDSPACE_NOTFOUND,
  OOS_FINDSPACE_ERROR
} OOS_FINDSPACE;

extern int oos_bestspace_initialize (void);
extern int oos_bestspace_finalize (void);

struct oos_stats_info
{
  int has_oos_file;		/* 0 if class has no OOS file, 1 otherwise */
  VFID oos_vfid;
  int num_user_pages;		/* physical user pages allocated to OOS file */
  int page_size;		/* DB_PAGESIZE */
  int num_recs;			/* live chunk records found by walking the OOS data pages, not OOS_HDR_STATS */
  INT64 recs_sumlen;		/* sum of their slot lengths, each including its OOS_RECORD_HEADER_SIZE header */
};
using OOS_STATS_INFO = struct oos_stats_info;

extern int oos_get_stats_by_vfid (THREAD_ENTRY *thread_p, const VFID &oos_vfid, OOS_STATS_INFO *out);

#if defined(CUBRID_UNIT_TEST_ENABLED)
extern int xoos_get_stats_by_class_oid (THREAD_ENTRY *thread_p, const OID *class_oid, OOS_STATS_INFO *out);

struct oos_debug_counters
{
  unsigned long long insert_many_calls;
  unsigned long long insert_many_requests;
  unsigned long long single_page_batch_count;
  unsigned long long insert_reused_pages;
  unsigned long long insert_fresh_pages;
  unsigned long long insert_values_per_fixed_page;
  unsigned long long read_many_calls;
  unsigned long long read_many_requests;
  unsigned long long read_many_grouped_head_pages;
  unsigned long long read_values_per_fixed_page;
  unsigned long long reclaim_growth_examined_pages;
  unsigned long long reclaim_growth_laps;	/* growths that ran a step of a lap */
  unsigned long long reclaim_growth_reused_pages;	/* empty pages a growth took instead of allocating */
  unsigned long long reclaim_growth_reinit_pages;	/* of those, pages reinitialized for want of room */
  unsigned long long bestspace_busy_candidates;
};

/* One-shot publication failure seams used by focused SERVER_MODE tests. */
extern void oos_test_fail_insert_many_after_publications (int publication_count);
extern void oos_test_throw_bad_alloc_on_next_oid_publication ();
extern void oos_test_disarm_insert_publication_failures ();
/* Simulates a process restart for the reclaim bookkeeping: the next growth of each file falls
 * under the boot rule. */
extern void oos_test_reclaim_reset_side_map ();
/* Deterministic concurrency seams for the growth lock: oos_test_reclaim_claim_growth takes the lock,
 * waiting like a grower (it checks thread_p's interrupt before each wait), and releases it at once. */
extern void oos_test_reclaim_force_sweep_in_progress (const VFID &oos_vfid);
extern void oos_test_reclaim_release_sweep (const VFID &oos_vfid);
extern int oos_test_reclaim_claim_growth (THREAD_ENTRY *thread_p, const VFID &oos_vfid);
extern int oos_test_reclaim_waiter_count ();
extern void oos_test_fail_next_reclaim_write_fix ();
/* NO_ERROR stands for a latched page; ER_INTERRUPTED makes the fix fail with that error. */
extern void oos_test_fail_next_reclaim_read_fix (int error = NO_ERROR);
/* Makes a header fix of oos_find_best_page fail with error (ER_INTERRUPTED, ER_PAGE_LATCH_TIMEDOUT
 * or ER_GENERIC_ERROR) instead of fixing the page. The first fixes_to_skip fixes still succeed; 1
 * fails the re-fix after the bestspace sync scan. NO_ERROR disarms the hook. */
extern void oos_test_fail_next_find_best_page_header_fix (int error, int fixes_to_skip = 0);
/* Makes every bestspace lookup see vpid as latched by another thread; NULL disarms. */
extern void oos_test_bestspace_set_busy_page (const VPID *vpid);
/* The free space the bestspace hash records for vpid, or -1 when it holds no hint for the page. */
extern int oos_test_bestspace_hint_freespace (const VPID &vpid);
/* Makes the next n_pushes error-level pushes before a free-space hint update throw std::bad_alloc (0 disarms);
 * returns how many of the previous arming were left unused. */
extern int oos_test_fail_hint_error_level_pushes (int n_pushes);
/* Sets how many pages a file's emptied-page set holds before it marks the file unknown; 0 restores
 * the default. */
extern void oos_test_reclaim_set_emptied_limit (std::size_t limit);
/* Sets how many pages one growth checks in the lap of an unknown file, 2 or more; 0 restores the default. Call it
 * while no growth runs. */
extern void oos_test_reclaim_set_lap_budget (int n_pages);
extern std::size_t oos_test_reclaim_emptied_count (const VFID &oos_vfid);
/* Reclaim intents (ADR-0008): the payload RVOOS_RECLAIM_POSTPONE and RVOOS_NOTIFY_VACUUM carry; a one-shot
 * failure of the reclaimer after it performed n_deletes more chunk deletes (0 fails before the next one, -1
 * disarms), with ER_GENERIC_ERROR or with error, which is ER_GENERIC_ERROR, ER_CSS_PTHREAD_COND_TIMEDOUT or
 * ER_LK_UNILATERALLY_ABORTED; and a hook that replaces the server stop of the fail-stop policy, so a test can
 * observe it (NULL restores the stop). */
extern std::vector<char> oos_test_make_reclaim_intent_payload (const VFID &oos_vfid,
    const std::vector<oos_chain_ref> &refs);
/* The RVOOS_NOTIFY_VACUUM payload of an UPDATE that did not resolve the OOS file: vacuum looks it up from heap_hfid. */
extern std::vector<char> oos_test_make_update_drop_notify_payload (const HFID &heap_hfid,
    const std::vector<oos_chain_ref> &refs);
extern void oos_test_fail_reclaim_after_chunk_deletes (int n_deletes);
extern void oos_test_fail_reclaim_after_chunk_deletes (int n_deletes, int error);
extern void oos_test_set_reclaim_fail_stop_hook (void (*hook) (int error));
/* A hook the reclaim postpone (RVOOS_RECLAIM_POSTPONE) calls before its first chunk delete, so a test can hold the
 * reclaim and observe what its unit holds meanwhile (NULL disarms). */
extern void oos_test_set_reclaim_postpone_hook (void (*hook) (THREAD_ENTRY *thread_p));
/* Stops the process with std::_Exit (exit_code) right after the n-th following UPDATE drop postpone appended its
 * RVOOS_NOTIFY_VACUUM, with the log flushed up to it: a crash in the middle of a commit's postpones (0 disarms). */
extern void oos_test_exit_after_update_drop_notifications (int n_notifications, int exit_code);
/* Stops the process with std::_Exit (exit_code) right after oos_reinit_empty_page logs RVPGBUF_NEW_PAGE
 * (redo-only) and flushes the log, before the caller logs RVOOS_INSERT into the page (0 disarms). */
extern void oos_test_exit_after_empty_page_reinit (int exit_code);
/* Removes the files the synthetic-owner oos_create_file overload created that still exist. */
extern void oos_test_remove_created_files (THREAD_ENTRY *thread_p);
#endif

#endif /* _OOS_FILE_HPP_ */
