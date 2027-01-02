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
 * heap_oos.hpp - Heap-level OOS (Out-of-row Overflow Storage) expansion and eager cleanup
 */

#ifndef _HEAP_OOS_HPP_
#define _HEAP_OOS_HPP_

#include "heap_file.h"
#include "oos_file.hpp"
#include "storage_common.h"

#include <functional>
#include <vector>

class heap_pending_record;

/* Finalize a locally prepared record in place after routing, before heap/index
 * writes. A failed call must be rolled back; it is not a retryable insertion. */
extern int heap_oos_finalize_record (THREAD_ENTRY *thread_p, const OID *destination, RECDES *record,
				     heap_pending_record *pending = nullptr);
/* Heap-row storage contract; generic descriptors and slotted-page metadata are not row inputs. */
extern int heap_oos_validate_disk_record (THREAD_ENTRY *thread_p, const OID *class_oid, const RECDES *record);
/* Keep received inline bytes when the current representation and size rule out OOS demotion. */
extern int heap_oos_needs_record_preparation (THREAD_ENTRY *thread_p, const OID *class_oid, RECDES *record,
    bool *needs_preparation, HEAP_SCANCACHE *scan_cache = nullptr);
extern int heap_prepare_oos_record (THREAD_ENTRY *thread_p, const OID *source_class, RECDES *source,
				    heap_pending_record *pending);

enum heap_oos_demote_priority
{
  HEAP_OOS_DEMOTE_NORMAL = 0,
  HEAP_OOS_DEMOTE_PREFER_INLINE = 1
};

struct heap_oos_demote_candidate
{
  heap_oos_demote_priority priority;
  int size;
  int attr_index;
};

inline heap_oos_demote_priority
heap_oos_get_demote_priority (bool prefer_inline)
{
  return prefer_inline ? HEAP_OOS_DEMOTE_PREFER_INLINE : HEAP_OOS_DEMOTE_NORMAL;
}

inline bool
heap_oos_demote_candidate_precedes (const heap_oos_demote_candidate &a, const heap_oos_demote_candidate &b)
{
  if (a.priority != b.priority)
    {
      return a.priority < b.priority;
    }
  if (a.size != b.size)
    {
      return a.size > b.size;
    }
  return a.attr_index > b.attr_index;
}

extern SCAN_CODE heap_record_replace_oos_oids (THREAD_ENTRY *thread_p, HEAP_GET_CONTEXT *context);

/* Replace the OOS stubs of a record with values fetch supplies instead of the OOS file (cdc and flashback take them
 * from the log). fetch fills value with the full value of the chain ref names, length bytes. */
using heap_oos_value_fetch = std::function<int (const oos_chain_ref &ref, DB_BIGINT length, std::vector<char> &value)>;
/* fetch of an Internal LOB's plain bytes; length is its logical length (bytes for CLOB, bits for BLOB). Without it, the
 * expanded record holds the LOB's locator, as on the OOS file path. */
using heap_oos_lob_fetch = std::function<int (const oos_chain_ref &ref, DB_TYPE lob_type, DB_BIGINT length,
			   std::vector<char> &value)>;
extern int heap_oos_expand_record_with (const RECDES *src, const heap_oos_value_fetch &fetch, std::vector<char> &dst,
					const heap_oos_lob_fetch *lob_fetch = nullptr);

/* Grouped lazy OOS Resolve for heap_attrinfo_read_dbvalues (heap_file.c dispatches into it). */

/* Parse the OOS inline stub [OID (8B) | full_length (8B) | identity stamp (8B)] of OOS-marked variable
 * attribute `location` into the chain reference oos_read consumes and the value's full length. The
 * attribute's field is checked to be exactly one stub inside the record before any of it is read
 * (CBRD-26950). */
extern int heap_oos_parse_inline_ref (const RECDES *recdes, int location, oos_chain_ref *oos_ref,
				      DB_BIGINT *oos_len);
/* The same parse for a stub of kind expect_kind (or OR_OOS_KIND_ANY), returning the kind and its length:
 * bytes for OOS and CLOB, BITS for BLOB. */
extern int heap_oos_parse_inline_stub (const RECDES *recdes, int location, int expect_kind, oos_chain_ref *oos_ref,
				       int *kind, DB_BIGINT *length);
/* heap_oos_parse_inline_ref without the error: ER_FAILED, no error set, for a caller that reports a corrupted stub
 * itself (checkdb). */
extern int heap_oos_decode_inline_ref (const RECDES *recdes, int location, oos_chain_ref *oos_ref,
				       DB_BIGINT *oos_len);

/* Prefetch requested OOS-marked attributes of an OOS-bearing record through a single oos_read_many()
 * when grouped Resolve applies. The caller filters non-OOS records before entering this helper.
 * Each resolved attribute's raw OOS bytes are written into attr_info->values[i].oos_buf and its
 * byte length is stored in oos_lengths[i] (0 when attr i is not OOS). Buffers are owned by
 * attr_info->values[i] and reused across rows until heap_attrinfo_end(). */
extern int heap_oos_read_grouped_payloads (THREAD_ENTRY *thread_p, RECDES *recdes,
    HEAP_CACHE_ATTRINFO *attr_info, const HEAP_REC_LAYOUT *layout, cubbase::span<int> oos_lengths,
    bool *grouped_applied, const heap_pending_record *pending = nullptr);

/* Collect OOS head VPIDs from REC_HOME records on a latched heap page into vpids_out (zero allocations). */
extern void heap_oos_collect_page_vpids (PAGE_PTR page_ptr, const HEAP_CACHE_ATTRINFO *attr_info, bool eager_only,
    REPR_ID last_reprid, const int *fast_locs, int n_fast_locs, bool overflow_fast_locs, VPID *vpids_out,
    int max_vpids, int *count_in_out);
/* Whether a scan's read-ahead looks for out-of-row values of this attribute: a variable instance attribute, only the
 * ones read for every row when eager_only. An Internal LOB is left out: the scan hands out its locator and reads
 * none of its chain. */
extern bool heap_oos_is_read_ahead_attr (const HEAP_ATTRVALUE &val, bool eager_only);
/* Sort, deduplicate, and pass OOS head VPIDs to pgbuf_read_ahead(); returns the pages handed to the OS, 0 when the
 * buffer holds them all or they are one contiguous run, which the kernel's own readahead serves. */
extern int heap_oos_read_ahead_vpids (THREAD_ENTRY *thread_p, VPID *vpids, int count);

/* Begin one logical heap-record OOS insert preparation by clearing its OID/LSA publication state.
 * Resolves the current LOG_TDES before clearing either side, so failure leaves both containers untouched. */
extern SCAN_CODE heap_oos_begin_insert_publication (THREAD_ENTRY *thread_p);

/* Insert already-serialized attribute values into the class OOS file. Attribute serialization and
 * the logical-start publication reset stay in heap_file.c; OOS lookup and oos_insert_many live here. */
extern SCAN_CODE heap_oos_insert_serialized_values (THREAD_ENTRY *thread_p, const OID *class_oid,
    cubbase::span<oos_insert_request> requests);

#if defined(CUBRID_UNIT_TEST_ENABLED)
/* One-shot failure seam immediately before the OOS VFID lookup owned by the heap insert wrapper. */
extern void heap_oos_test_fail_preparation_once ();
extern void heap_oos_test_fail_heap_insert_once ();
extern void heap_oos_test_fail_before_vfid_lookup_once ();
extern void heap_oos_test_disarm_fail_before_vfid_lookup ();
#endif

/* Eager OOS cleanup for the non-MVCC (!is_mvcc_op) heap delete/update paths. Records, as a postpone of
 * the current unit, the reclaim of the OOS value chains referenced by old_recdes and not referenced by
 * new_recdes (NULL = delete all); the chains are deleted when the unit commits (ADR-0008). A reference
 * whose target is gone or reused by then (deallocated or retyped head page, empty head slot, identity
 * stamp mismatch) is skipped: the commit completes and the error stack stays clean. Skips are reported
 * once per record as a notification in the server error log, naming how many chains were skipped and
 * describing the first (CBRD-26950). */
extern int heap_oos_delete_unreferenced (THREAD_ENTRY *thread_p, HEAP_OPERATION_CONTEXT *context,
    const RECDES *old_recdes, const RECDES *new_recdes, const char *op_ctx);
/* MVCC UPDATE: records the chains old_recdes references and new_recdes does not, for vacuum to reclaim
 * after the UPDATE commits and no snapshot can read the old version (A', ADR-0008). */
extern int heap_oos_log_update_drop (THREAD_ENTRY *thread_p, HEAP_OPERATION_CONTEXT *context,
				     const RECDES *old_recdes, const RECDES *new_recdes);
/* Notification for a committed eager reclaim that skipped chains; see heap_oos_delete_unreferenced. */
extern void heap_oos_diagnose_skipped_cleanup (const OID &owner_oid, const char *op_ctx,
    const oos_chain_ref &first_ref, oos_delete_outcome first_outcome, int skipped_count);

/* Supplemental log of the OOS values of a DML, for cdc and flashback (LOG_SUPPLEMENT_OOS_REF/COPY).
 * An UPDATE or DELETE first remembers the chains of the row version it replaces; just before the DML's
 * supplemental record, heap_oos_append_supplemental_values logs every OOS value of its row images. */
extern void heap_oos_reset_supplemental_old_refs (THREAD_ENTRY *thread_p);
extern int heap_oos_capture_supplemental_old_refs (THREAD_ENTRY *thread_p, const OID *owner_oid,
    const RECDES *old_recdes);
extern int heap_oos_append_supplemental_values (THREAD_ENTRY *thread_p, const OID *class_oid, const OID *owner_oid,
    const RECDES *new_recdes, bool replaces_old_version);

#if defined(CUBRID_UNIT_TEST_ENABLED)
/* Observability of the skipped-cleanup diagnostic: how many notifications committed eager reclaims
 * emitted since the last reset, and the first outcome (-1 when none) and chain count (0 when none) the
 * last one carried. */
extern int heap_oos_test_skipped_cleanup_notifications ();
extern int heap_oos_test_last_skipped_cleanup_outcome ();
extern int heap_oos_test_last_skipped_cleanup_count ();
extern void heap_oos_test_reset_skipped_cleanup_diagnostics ();
#endif

#endif /* _HEAP_OOS_HPP_ */
