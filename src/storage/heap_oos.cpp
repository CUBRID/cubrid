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
 * heap_oos.cpp - Heap-level OOS (Out-of-row Overflow Storage) expansion, cleanup, and diagnostics
 *
 *   Replaces inlined OOS OID slots in heap records with the actual variable-attribute bytes,
 *   producing records that look as if OOS had never been used.
 */

#include "heap_oos.hpp"

#include "dbtype.h"
#include "error_code.h"
#include "error_manager.h"
#include "file_manager.h"
#include "heap_file.h"
#include "heap_oos_value_ref.hpp"
#include "heap_pending_record.hpp"
#include "heap_show_scan_context.hpp"
#include "internal_lob_file.hpp"
#include "log_impl.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "oos_file.hpp"
#include "oos_log.hpp"
#include "oos_small_vector.hpp"
#include "oos_util.hpp"
#include "page_buffer.h"
#include "porting.h"
#include "slotted_page.h"
#include "storage_common.h"
#include "log_manager.h"
#include "scope_exit.hpp"
#include "thread_entry.hpp"

#if defined(CUBRID_UNIT_TEST_ENABLED)
#include <atomic>
#endif
#include <algorithm>
#include <cassert>
#include <cstring>
#include <climits>
#include <cstdint>
#include <new>
#include <vector>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

int
heap_oos_validate_disk_record (THREAD_ENTRY *thread_p, const OID *class_oid, const RECDES *record)
{
  if (OID_IS_ROOTOID (class_oid) || (record != nullptr && record->type == REC_ASSIGN_ADDRESS))
    {
      return NO_ERROR;
    }
  if (!heap_recdes_has_valid_header (record))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_BAD_INLINE_HEADER, 3, OID_AS_ARGS (&oid_Null_oid));
      return ER_HEAP_OOS_BAD_INLINE_HEADER;
    }
  if (!heap_recdes_contains_oos (record))
    {
      return NO_ERROR;
    }

  int cache_index = -1;
  RECDES view = *record;
  OR_CLASSREP *repr = heap_classrepr_get (thread_p, class_oid, nullptr, or_rep_id (&view), &cache_index);
  if (repr == nullptr)
    {
      return er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
    }
  int error = NO_ERROR;
  bool found_oos = false;
  const int table_entries = (record->length - OR_HEADER_SIZE (record->data)) / OR_GET_OFFSET_SIZE (record->data);
  if (repr->n_variable < 1 || repr->n_variable >= table_entries)
    {
      error = ER_HEAP_OOS_BAD_INLINE_HEADER;
    }
  for (int i = 0; i < repr->n_attributes && error == NO_ERROR; ++i)
    {
      const OR_ATTRIBUTE &attr = repr->attributes[i];
      if (attr.is_fixed)
	{
	  continue;
	}
      int entry = 0;
      if (attr.location < 0 || attr.location >= repr->n_variable
	  || heap_recdes_get_var_offset_entry (record, attr.location, &entry) != NO_ERROR)
	{
	  error = ER_HEAP_OOS_BAD_INLINE_HEADER;
	  break;
	}
      if (OR_IS_OOS (entry))
	{
	  oos_chain_ref ref;
	  DB_BIGINT length;
	  int kind;
	  found_oos = true;
	  /* Internal LOB stubs share the OOS bit; any kind is a valid disk stub here */
	  error = heap_oos_parse_inline_stub (record, attr.location, OR_OOS_KIND_ANY, &ref, &kind, &length);
	}
    }
  heap_classrepr_free_and_init (repr, &cache_index);
  if (error != NO_ERROR || !found_oos)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_BAD_INLINE_HEADER, 3, OID_AS_ARGS (&oid_Null_oid));
      return ER_HEAP_OOS_BAD_INLINE_HEADER;
    }
  return NO_ERROR;
}

int
heap_oos_needs_record_preparation (THREAD_ENTRY *thread_p, const OID *class_oid, RECDES *record,
				   bool *needs_preparation, HEAP_SCANCACHE *scan_cache)
{
  *needs_preparation = true;
  if (!heap_recdes_has_valid_header (record))
    {
      return heap_oos_validate_disk_record (thread_p, class_oid, record);
    }
  /* Reserve the full MVCC header, even when part of it is already present. Existing stubs must be
   * rebuilt in the destination heap regardless of the compact record's size. */
  if (record->length > heap_oos_inline_target_size (class_oid) - OR_MVCC_MAX_HEADER_SIZE
      || heap_recdes_contains_oos (record))
    {
      return NO_ERROR;
    }

  /* Changing oos_storage does not allocate a new repr_id; correctness relies on scan_cache lifetime
   * (single request under schema locks) and reset_oos_prep () on root-class updates/deletes. */
  if (scan_cache != nullptr && OID_EQ (&scan_cache->oos_prep_class_oid, class_oid))
    {
      *needs_preparation = (or_rep_id (record) != scan_cache->oos_prep_repr_id)
			   || scan_cache->oos_prep_has_force_outline;
      return NO_ERROR;
    }

  int cache_index = -1;
  OR_CLASSREP *repr = heap_classrepr_get (thread_p, class_oid, nullptr, NULL_REPRID, &cache_index);
  if (repr == nullptr)
    {
      return er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
    }
  /* Older representations may acquire defaults or change layout when decoded into the current one.
   * A BLOB/CLOB value always lives as a chain in the class LOB file, never inline in the row. */
  const bool has_force_outline = repr->has_oos_force_outline != 0;
  const bool has_internal_lob = repr->has_internal_lob != 0;
  const REPR_ID current_rep_id = repr->id;
  bool record_needs_prep = (or_rep_id (record) != current_rep_id) || has_force_outline;
  if (!record_needs_prep && has_internal_lob)
    {
      for (int i = 0; i < repr->n_attributes; ++i)
	{
	  if (!repr->attributes[i].is_fixed && TP_IS_LOB_TYPE (repr->attributes[i].type)
	      && !OR_VAR_IS_NULL (record->data, repr->attributes[i].location))
	    {
	      record_needs_prep = true;
	      break;
	    }
	}
    }
  heap_classrepr_free_and_init (repr, &cache_index);

  if (scan_cache != nullptr)
    {
      if (has_internal_lob)
	{
	  scan_cache->reset_oos_prep ();
	}
      else
	{
	  COPY_OID (&scan_cache->oos_prep_class_oid, class_oid);
	  scan_cache->oos_prep_repr_id = current_rep_id;
	  scan_cache->oos_prep_has_force_outline = has_force_outline;
	}
    }
  *needs_preparation = record_needs_prep;
  return NO_ERROR;
}

/*
 * heap_oos_begin_finalize_publication () - heap_oos_begin_insert_publication () that keeps the Internal LOB
 *   entries (and their insert LSAs) the record's preparation published: its chains are already written.
 */
static SCAN_CODE
heap_oos_begin_finalize_publication (THREAD_ENTRY *thread_p)
{
  LOG_TDES *tdes = LOG_FIND_TDES (LOG_FIND_THREAD_TRAN_INDEX (thread_p));
  std::vector<cubthread::entry::oos_published_ref> lob_oids;
  std::vector<int> lob_attrids;
  std::vector<LOG_LSA> lob_lsas;
  /* the queue holds one LSA per published entry only while replication tracks the inserts */
  const bool has_lsas = (tdes != NULL && tdes->oos_insert_lsa_queue.m_head == 0
			 && tdes->oos_insert_lsa_queue.m_queue.size () == thread_p->oos_oids.size ());

  try
    {
      for (std::size_t i = 0; thread_p->oos_tracking_is_paired () && i < thread_p->oos_oids.size (); i++)
	{
	  if (thread_p->oos_is_internal_lob[i])
	    {
	      lob_oids.push_back (thread_p->oos_oids[i]);
	      lob_attrids.push_back (thread_p->oos_attrids[i]);
	      if (has_lsas)
		{
		  lob_lsas.push_back (tdes->oos_insert_lsa_queue.m_queue[i]);
		}
	    }
	}
      if (heap_oos_begin_insert_publication (thread_p) != S_SUCCESS)
	{
	  return S_ERROR;
	}
      for (std::size_t i = 0; i < lob_oids.size (); i++)
	{
	  thread_p->oos_oids.push_back (lob_oids[i]);
	  thread_p->pair_oos_oids (thread_p->oos_oids.size (), lob_attrids[i], true);
	  if (has_lsas)
	    {
	      tdes->oos_insert_lsa_queue.push (lob_lsas[i]);
	    }
	}
    }
  catch (const std::bad_alloc &)
    {
      (void) heap_oos_begin_insert_publication (thread_p);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (LOG_LSA));
      return S_ERROR;
    }
  return S_SUCCESS;
}

/*
 * heap_oos_publish_reused_in_order () - Publish, among the chains the record's finalization inserted, a reused entry
 *   for each column whose stub the record reuses, in attribute order: the order the replica's fixup consumes them in
 *   (CBRD-27230)
 *   start(in): the first entry the finalization published; the entries before it (internal LOB chains the
 *		preparation published) are kept as they are
 *   reused(in): per OOS column of the record in attribute order, true when the column reuses its stub
 *   attrids(in): the attribute id of each of those columns
 *
 * Note: The insert published each new chain in attribute order, a multi-chunk chain as a boundary entry and then the
 *	 chain. Each entry keeps its attribute pairing for the replication log.
 */
static void
heap_oos_publish_reused_in_order (THREAD_ENTRY *thread_p, std::size_t start, cubbase::span<const uint8_t> reused,
				  cubbase::span<const int> attrids)
{
  const bool paired = thread_p->oos_tracking_is_paired ();
  oos_small_vector<cubthread::entry::oos_published_ref, 8> inserted;
  oos_small_vector<int, 8> inserted_attrids;
  std::size_t next = 0;

  inserted.reserve (thread_p->oos_oids.size () - start);
  inserted_attrids.reserve (thread_p->oos_oids.size () - start);
  for (std::size_t i = start; i < thread_p->oos_oids.size (); i++)
    {
      inserted.push_back (thread_p->oos_oids[i]);
      inserted_attrids.push_back (paired ? thread_p->oos_attrids[i] : NULL_ATTRID);
    }

  thread_p->oos_oids.resize (start);
  thread_p->oos_attrids.resize (start);
  thread_p->oos_is_internal_lob.resize (start);
  thread_p->oos_oids.reserve (start + inserted.size () + reused.size ());
  for (std::size_t column = 0; column < reused.size (); column++)
    {
      if (reused[column] != 0)
	{
	  thread_p->oos_oids.push_back ({ oid_Null_oid, NULL_LSA, true });
	  thread_p->pair_oos_oids (thread_p->oos_oids.size (), attrids[column], false);
	  continue;
	}
      if (next < inserted.size () && OID_ISNULL (&inserted[next].oid))
	{
	  thread_p->oos_oids.push_back (inserted[next]);
	  thread_p->pair_oos_oids (thread_p->oos_oids.size (), inserted_attrids[next++], false);
	}
      assert (next < inserted.size ());
      thread_p->oos_oids.push_back (inserted[next]);
      thread_p->pair_oos_oids (thread_p->oos_oids.size (), inserted_attrids[next++], false);
    }
  assert (next == inserted.size ());
}

/*
 * heap_oos_copy_reused_value () - Read the value of a reused stub into a buffer that pending owns (CBRD-28614)
 *   return: NO_ERROR or error code
 *   ref(in): the reused stub, which names a chain of the OOS file of the class the stub was copied in
 *   pending(in/out): owns the buffer and frees it with the record
 *   copy(out): the value
 *
 * Note: The row's previous version keeps the chain alive. The row is locked, and vacuum reclaims the chain only
 *	 after that version is gone.
 */
static int
heap_oos_copy_reused_value (THREAD_ENTRY *thread_p, const heap_oos_value_ref &ref, heap_pending_record *pending,
			    oos_buffer &copy)
{
  char *data = (char *) malloc (ref.length ());
  if (data == nullptr)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, ref.length ());
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  int index = -1;
  int error = ref.read_into (thread_p, oos_buffer (data, ref.length ()));
  if (error == NO_ERROR)
    {
      error = pending->retain (oos_buffer (data, ref.length ()), index);
    }
  if (error != NO_ERROR)
    {
      free_and_init (data);
      return error;
    }
  copy = oos_buffer (data, ref.length ());
  return NO_ERROR;
}

int
heap_oos_finalize_record (THREAD_ENTRY *thread_p, const OID *destination, RECDES *record,
			  heap_pending_record *pending)
{
  if (pending == nullptr)
    {
      return heap_oos_validate_disk_record (thread_p, destination, record);
    }
  if (!heap_recdes_has_valid_header (record) || !pending->owns (*record)
      || (!pending->is_prepared () && !pending->is_finalized ()))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }
  if (pending->is_finalized ())
    {
      return heap_oos_validate_disk_record (thread_p, destination, record);
    }
  if (heap_oos_begin_finalize_publication (thread_p) != S_SUCCESS)
    {
      pending->finish (false);
      return er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
    }
  /* the entries the finalization publishes start here, after the internal LOB chains the preparation published */
  const std::size_t publish_start = thread_p->oos_oids.size ();
  if (!heap_recdes_contains_oos (record))
    {
      pending->record ().set_record_length (record->length);
      pending->finish (true);
      return NO_ERROR;
    }

  int cache_index = -1;
  OR_CLASSREP *repr = heap_classrepr_get (thread_p, destination, nullptr, or_rep_id (record), &cache_index);
  if (repr == nullptr)
    {
      pending->finish (false);
      return er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
    }
  struct pending_value
  {
    char *stub;
    oos_buffer payload;
    oos_chain_ref result;
    int attrid;
  };
  oos_small_vector<pending_value, 8> values;
  oos_small_vector<oos_insert_request, 8> requests;
  oos_small_vector<uint8_t, 8> reused;
  oos_small_vector<int, 8> reused_attrids;	/* attribute id of each entry of reused */
  int error = NO_ERROR;
  try
    {
      for (int i = 0; i < repr->n_attributes; ++i)
	{
	  OR_ATTRIBUTE &attr = repr->attributes[i];
	  if (attr.is_fixed)
	    {
	      continue;
	    }
	  int entry = 0;
	  error = heap_recdes_get_var_offset_entry (record, attr.location, &entry);
	  if (error != NO_ERROR)
	    {
	      break;
	    }
	  if (!OR_IS_OOS (entry))
	    {
	      continue;
	    }
	  if (TP_IS_LOB_TYPE (attr.type))
	    {
	      /* An Internal LOB is never retained: its chain was written when the record was prepared, or the UPDATE
	       * reused the old version's stub, which the replica must take from its own previous version. */
	      if (pending->reuses_stubs_of (*destination) && pending->reuses_lob_attr (attr.id))
		{
		  reused.push_back (1);
		  reused_attrids.push_back (attr.id);
		}
	      continue;
	    }
	  char *stub = nullptr;
	  (void) heap_recdes_get_oos_inline_stub (record, attr.location, &stub);
	  heap_oos_value_ref ref;
	  error = heap_oos_value_ref::decode_stub (*record, stub, ref, pending);
	  if (error != NO_ERROR)
	    {
	      break;
	    }
	  oos_buffer payload;
	  if (ref.m_kind != heap_oos_value_ref::kind::memory)
	    {
	      /* a stub the UPDATE reused names a chain of the OOS file of the class it was copied in */
	      if (!pending->reuses_stubs ())
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
		  error = ER_GENERIC_ERROR;
		  break;
		}
	      if (pending->reuses_stubs_of (*destination))
		{
		  reused.push_back (1);
		  reused_attrids.push_back (attr.id);
		  continue;
		}
	      /* The row goes to a class other than the one recorded for its stubs: another partition, or any partition
	       * when ODKU recorded the partitioned table's root. The chain can be in another OOS file, so copy the
	       * value and write it to the destination's OOS file (CBRD-28614). */
	      error = heap_oos_copy_reused_value (thread_p, ref, pending, payload);
	      if (error != NO_ERROR)
		{
		  break;
		}
	    }
	  else
	    {
	      payload = oos_buffer (const_cast<char *> (ref.m_value.memory), ref.length ());
	    }
	  reused.push_back (0);
	  reused_attrids.push_back (attr.id);
	  values.push_back ({ stub, payload, {}, attr.id });
	}
      /* A record whose out-of-row columns are all Internal LOBs retains nothing: skip the OOS file lookup,
       * or the class would get an empty OOS file. */
      if (error == NO_ERROR && !values.empty ())
	{
	  /* Collect every value before borrowing result addresses for the batch. */
	  requests.reserve (values.size ());
	  for (auto &value : values)
	    {
	      requests.push_back ({ value.payload, &value.result.head_oid, &value.result.identity_stamp });
	    }
	  cubbase::span<oos_insert_request> batch { requests.data (), requests.size () };
	  std::size_t published = thread_p->oos_oids.size ();
	  if (heap_oos_insert_serialized_values (thread_p, destination, batch) != S_SUCCESS)
	    {
	      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
	    }
	  else
	    {
	      /* pair each value's published OIDs with its attribute for the replication log; a multi-chunk
	       * value publishes a null boundary marker before its head OID */
	      for (const auto &value : values)
		{
		  while (published < thread_p->oos_oids.size ())
		    {
		      if (!OID_ISNULL (&thread_p->oos_oids[published++].oid))
			{
			  break;
			}
		    }
		  thread_p->pair_oos_oids (published, value.attrid, false);
		}
	    }
	}
      if (error == NO_ERROR)
	{
	  for (const auto &value : values)
	    {
	      OR_BUF buf;
	      or_init (&buf, value.stub, OR_OOS_INLINE_SIZE);
	      or_put_oid (&buf, &value.result.head_oid);
	      or_put_bigint (&buf, (DB_BIGINT) value.payload.size ());
	      or_put_bigint (&buf, oos_pack_identity_stamp (value.result.identity_stamp));
	    }
	  if (values.size () != reused.size ())
	    {
	      heap_oos_publish_reused_in_order (thread_p, publish_start, reused.cspan (), reused_attrids.cspan ());
	    }
	  pending->record ().set_record_length (record->length);
	}
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (std::size_t) repr->n_variable * (sizeof (pending_value) + sizeof (oos_insert_request)));
      error = ER_OUT_OF_VIRTUAL_MEMORY;
    }
  heap_classrepr_free_and_init (repr, &cache_index);
  pending->finish (error == NO_ERROR);
  if (error != NO_ERROR)
    {
      (void) heap_oos_begin_insert_publication (thread_p);
    }
  return error;
}

/*
 * State shared across heap_record_replace_oos_oids() sub-functions.
 */
struct HEAP_OOS_EXPAND_STATE
{
  const char *src;
  int src_length;
  int src_offset_size;
  int src_header_size;
  int n_var;
  int new_length;
  int src_vot_bytes;
  int dst_vot_bytes;
  int fixed_bitmap_bytes;
  std::vector<int> vot_entries;
  /* Indexed by variable attribute; set only for OOS-marked entries. oos_lengths come from the inline stubs and size
   * the expanded record before any chunk is read; oos_payloads are filled only once the record is known to fit. */
  std::vector<oos_chain_ref> oos_refs;
  std::vector<std::size_t> oos_lengths;
  std::vector<std::vector<char>> oos_payloads;
  /* Internal LOB entries: heap_oos_parse_stubs puts the locator image in oos_payloads, and no chunk is read */
  std::vector<bool> oos_is_lob;
  const OID *class_oid;		/* the record's class, named by the internal LOB locators the image carries */
  /* when set, an Internal LOB entry gets an image of the content lob_fetch gives instead of its locator */
  const heap_oos_lob_fetch *lob_fetch;
};

#if defined(CUBRID_UNIT_TEST_ENABLED)
static std::atomic<bool> heap_Oos_test_fail_before_vfid_lookup { false };
static std::atomic<int> heap_Oos_test_skipped_cleanup_diagnostics { 0 };
static std::atomic<int> heap_Oos_test_last_skipped_cleanup_outcome { -1 };
static std::atomic<int> heap_Oos_test_last_skipped_cleanup_count { 0 };
#endif

static int heap_oos_collect_dropped_refs (HEAP_OPERATION_CONTEXT *context, const RECDES *old_recdes,
    const RECDES *new_recdes, const char *op_ctx, OOS_REF_SMALL_VECTOR &dropped_out,
    OOS_REF_SMALL_VECTOR &dropped_lob_out);
static void heap_oos_write_record (const struct HEAP_OOS_EXPAND_STATE *state, char *dst);
static int heap_oos_decode_located_stub (const char *stub, int expect_kind, oos_chain_ref *oos_ref, int *kind,
    DB_BIGINT *length);

/*
 * heap_oos_parse_vot () - Walk the source VOT and collect each entry (including flag bits).
 *   return: NO_ERROR or ER_FAILED
 *   state(in/out): fills vot_entries and n_var
 */
static int
heap_oos_parse_vot (HEAP_OOS_EXPAND_STATE *state)
{
  const char *src_vot = (const char *) OR_GET_OBJECT_VAR_TABLE (state->src);
  const int capacity = (state->src_length - state->src_header_size) / state->src_offset_size;

  state->vot_entries.reserve (capacity + 1);
  state->n_var = -1;

  for (int i = 0; i <= capacity; ++i)
    {
      if (i == capacity)
	{
	  assert_release (false && "VOT sentinel (LAST_ELEMENT) not found within record bounds");
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_FAILED;
	}
      int entry;
      const char *ep = src_vot + i * state->src_offset_size;
      switch (state->src_offset_size)
	{
	case OR_BYTE_SIZE:
	  entry = OR_GET_BYTE (ep);
	  break;
	case OR_SHORT_SIZE:
	  entry = OR_GET_SHORT (ep);
	  break;
	case OR_INT_SIZE:
	  entry = OR_GET_INT (ep);
	  break;
	default:
	  assert_release (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_FAILED;
	}
      state->vot_entries.push_back (entry);
      if (OR_IS_LAST_ELEMENT (entry))
	{
	  state->n_var = i;
	  break;
	}
    }

  if (state->n_var <= 0)
    {
      /* OR_RECORD_FLAG_HAS_OOS was set but the record has no variable attributes. Corrupt record. */
      assert_release (false && "OOS flag set without variable attributes");
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * heap_oos_read_stub () - Read the inline stub of an OOS-tagged variable attribute.
 *   return: NO_ERROR, or ER_HEAP_OOS_BAD_INLINE_HEADER when the stub is corrupted
 *   stub(in): the stub field, located by heap_recdes_get_oos_inline_stub () and so exactly OR_OOS_INLINE_SIZE bytes
 *   oos_ref(out): head-chunk OID (NULL OID for an empty LOB) and the identity stamp the stub carries
 *   kind(out): OR_OOS_KIND_OOS / _CLOB / _BLOB, decided by the record alone (see object_representation.h)
 *   oos_len(out): stub length field (bit length for BLOB, byte length otherwise)
 *
 * An Internal LOB stub is fully checked here, an ordinary OOS stub by heap_oos_decode_located_stub (): an empty LOB
 * is legitimately a NULL OID with length 0, and that parser's DB_MAX_STRING_LENGTH ceiling would cap a BLOB
 * (length in BITS) at 128MiB.
 */
static int
heap_oos_read_stub (const char *stub, oos_chain_ref *oos_ref, int *kind, DB_BIGINT *oos_len)
{
  OR_BUF buf;
  DB_BIGINT packed_identity_stamp = 0;

  /* keep the reference well-defined for an error raised before it is read */
  OID_SET_NULL (&oos_ref->head_oid);
  LSA_SET_NULL (&oos_ref->identity_stamp);
  *kind = OR_OOS_KIND_OOS;
  *oos_len = 0;

  /* The field is exactly one stub, so the fixed-width reads below cannot run past it. */
  or_init (&buf, (char *) stub, OR_OOS_INLINE_SIZE);
  if (or_get_oos_stub (&buf, &oos_ref->head_oid, kind, oos_len, &packed_identity_stamp, OR_OOS_KIND_ANY) != NO_ERROR
      || (OR_OOS_IS_LOB_KIND (*kind) && (*oos_len < 0 || (OID_ISNULL (&oos_ref->head_oid) && *oos_len != 0))))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_BAD_INLINE_HEADER, 3, OID_AS_ARGS (&oos_ref->head_oid));
      return ER_HEAP_OOS_BAD_INLINE_HEADER;
    }

  oos_ref->identity_stamp = oos_unpack_identity_stamp (packed_identity_stamp);
  return NO_ERROR;
}

/*
 * heap_oos_make_lob_image () - Build the on-record image of an Internal LOB attribute from its OOS stub.
 *   return: NO_ERROR or error code
 *   lob_type(in): DB_TYPE_BLOB or DB_TYPE_CLOB
 *   oos_ref(in): head-chunk OID and identity stamp parsed out of the inline stub
 *   oos_len(in): stub length field (bit length for BLOB, byte length for CLOB)
 *   class_oid(in): the record's class, carried by the locator; NULL when unknown
 *   image(out): the replacement bytes for this variable index
 *
 * A heap record holds a BLOB/CLOB as a locator, never as payload: inlining the chain would materialize up to
 * 4GB in the server, and readers would take the first content byte for the value's length.  Emit the plain
 * locator disk image, without the query path's transport marker: expanded records are parsed by primitive readers.
 */
static int
heap_oos_make_lob_image (DB_TYPE lob_type, const oos_chain_ref &oos_ref, DB_BIGINT oos_len,
			 const OID *class_oid, std::vector<char> &image)
{
  INTERNAL_LOB_LOCATOR locator = { oos_ref.head_oid, oos_ref.identity_stamp, 0 };
  char locator_str[128];
  int locator_len;
  DB_VALUE value;
  OR_BUF buf;
  int size;
  int error;

  error = internal_lob_decode_disk_length (locator, oos_len);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (class_oid != NULL)
    {
      locator.class_oid = *class_oid;
    }

  locator_len = internal_lob_format_locator (locator, locator_str, sizeof (locator_str));
  if (locator_len <= 0 || locator_len >= (int) sizeof (locator_str))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  db_make_null (&value);
  if (lob_type == DB_TYPE_CLOB)
    {
      error = db_make_clob (&value, DB_MAX_LOB_PRECISION, locator_str, locator_len);
    }
  else
    {
      error = db_make_blob (&value, DB_MAX_LOB_PRECISION, (DB_CONST_C_BIT) locator_str, locator_len * 8);
    }
  if (error != NO_ERROR)
    {
      return error;
    }

  size = pr_data_writeval_disk_size (&value);
  if (size <= 0)
    {
      pr_clear_value (&value);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  image.resize ((std::size_t) size);
  or_init (&buf, image.data (), size);
  pr_data_writeval (&buf, &value);
  pr_clear_value (&value);

  return NO_ERROR;
}

/*
 * heap_oos_make_lob_content_image () - Build the on-record image of an Internal LOB attribute holding its content,
 *   for a reader that asked for the values themselves (heap_oos_expand_record_with with a LOB fetch).
 *   return: NO_ERROR or error code
 *   lob_type(in): DB_TYPE_BLOB or DB_TYPE_CLOB
 *   oos_ref(in): head-chunk OID and identity stamp parsed out of the inline stub
 *   oos_len(in): stub length field (bit length for BLOB, byte length for CLOB)
 *   lob_fetch(in): gives the plain bytes of the value
 *   image(out): the replacement bytes for this variable index
 *
 * A DB_VALUE keeps the length (bits for BLOB, bytes for CLOB) in an int: a longer value is refused.
 */
static int
heap_oos_make_lob_content_image (DB_TYPE lob_type, const oos_chain_ref &oos_ref, DB_BIGINT oos_len,
				 const heap_oos_lob_fetch &lob_fetch, std::vector<char> &image)
{
  std::vector<char> content;
  DB_BIGINT content_length = 0;
  DB_VALUE value;
  OR_BUF buf;
  int size;
  int error;

  error = internal_lob_physical_bytes (lob_type, oos_len, content_length);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (!internal_lob_fits_db_value (oos_len))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  error = lob_fetch (oos_ref, lob_type, oos_len, content);
  if (error != NO_ERROR)
    {
      return error;
    }
  if ((DB_BIGINT) content.size () != content_length)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }

  /* an empty value keeps a non-NULL buffer, or it would be made NULL */
  const char *data = content.empty () ? "" : content.data ();

  db_make_null (&value);
  if (lob_type == DB_TYPE_CLOB)
    {
      error = db_make_clob (&value, DB_MAX_LOB_PRECISION, data, (int) oos_len);
    }
  else
    {
      error = db_make_blob (&value, DB_MAX_LOB_PRECISION, (DB_CONST_C_BIT) data, (int) oos_len);
    }
  if (error != NO_ERROR)
    {
      return error;
    }

  size = pr_data_writeval_disk_size (&value);
  if (size <= 0)
    {
      pr_clear_value (&value);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  image.resize ((std::size_t) size);
  or_init (&buf, image.data (), size);
  pr_data_writeval (&buf, &value);
  pr_clear_value (&value);

  return NO_ERROR;
}

/*
 * heap_oos_parse_stubs () - Parse the inline stub of every OOS-marked variable attribute, keeping its chain
 *   reference and its full value length. Reads no OOS chunk; an Internal LOB gets its locator image here.
 *   return: NO_ERROR or error code
 *   state(in/out): fills oos_refs, oos_lengths and oos_is_lob (resized to n_var), and the Internal LOB oos_payloads
 */
static int
heap_oos_parse_stubs (HEAP_OOS_EXPAND_STATE *state)
{
  int64_t lob_content_bytes = 0;

  state->oos_refs.resize (state->n_var);
  state->oos_lengths.assign (state->n_var, 0);
  state->oos_payloads.resize (state->n_var);
  state->oos_is_lob.assign (state->n_var, false);

  const RECDES rec = { state->src_length, state->src_length, REC_HOME, (char *) state->src };
  for (int i = 0; i < state->n_var; ++i)
    {
      if (!OR_IS_OOS (state->vot_entries[i]))
	{
	  continue;
	}

      /* Locate the field once, through the bounds check every stub reader shares, before reading any of its bytes,
       * so a corrupted offset can neither send the reads outside the record nor overflow into it (CBRD-29074).
       * A field that fails the check has no stub to read, so the error names no OID. */
      char *stub = NULL;
      if (heap_recdes_get_oos_inline_stub (&rec, i, &stub) != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_BAD_INLINE_HEADER, 3, OID_AS_ARGS (&oid_Null_oid));
	  return ER_HEAP_OOS_BAD_INLINE_HEADER;
	}
      oos_chain_ref oos_ref;
      DB_BIGINT oos_len;
      int stub_kind;

      /* The slot's kind is stamped in the stub itself, so expansion needs no class representation: no
       * schema-change hazard and no page fix while the heap page is latched. */
      if (heap_oos_read_stub (stub, &oos_ref, &stub_kind, &oos_len) != NO_ERROR)
	{
	  return ER_HEAP_OOS_BAD_INLINE_HEADER;
	}

      if (OR_OOS_IS_LOB_KIND (stub_kind))
	{
	  /* Internal LOB: store the locator, never the chunk chain, unless the caller supplies the content. */
	  const DB_TYPE lob_type = (stub_kind == OR_OOS_KIND_BLOB ? DB_TYPE_BLOB : DB_TYPE_CLOB);

	  if (state->lob_fetch != NULL)
	    {
	      /* each value may fit a DB_VALUE while the record that holds them all does not: refuse before reading */
	      DB_BIGINT plain_bytes = 0;
	      int bytes_err = internal_lob_physical_bytes (lob_type, oos_len, plain_bytes);

	      if (bytes_err != NO_ERROR)
		{
		  return bytes_err;
		}
	      lob_content_bytes += plain_bytes;
	      if ((int64_t) state->src_length + lob_content_bytes > (int64_t) INT_MAX)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
		  return ER_GENERIC_ERROR;
		}
	    }

	  int lob_err = (state->lob_fetch != NULL
			 ? heap_oos_make_lob_content_image (lob_type, oos_ref, oos_len, *state->lob_fetch,
			     state->oos_payloads[i])
			 : heap_oos_make_lob_image (lob_type, oos_ref, oos_len, state->class_oid, state->oos_payloads[i]));

	  if (lob_err != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      return lob_err;
	    }
	  state->oos_lengths[i] = state->oos_payloads[i].size ();
	  state->oos_is_lob[i] = true;
	  continue;
	}

      /* Reuse the single inline-stub decoder on the located field (same [OID | full_length | identity stamp] layout
       * and the same corruption checks the lazy Resolve path uses), reported as heap_oos_parse_inline_ref () does. */
      if (heap_oos_decode_located_stub (stub, OR_OOS_KIND_OOS, &state->oos_refs[i], &stub_kind, &oos_len) != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_BAD_INLINE_HEADER, 3,
		  OID_AS_ARGS (&state->oos_refs[i].head_oid));
	  return ER_HEAP_OOS_BAD_INLINE_HEADER;
	}

      state->oos_lengths[i] = (std::size_t) oos_len;
    }

  return NO_ERROR;
}

/*
 * heap_oos_read_values () - Read the OOS value of every OOS-marked variable attribute through one oos_read_many.
 *   return: NO_ERROR or error code
 *   thread_p(in): thread entry
 *   state(in/out): oos_refs and oos_lengths filled by heap_oos_parse_stubs; fills oos_payloads
 */
static int
heap_oos_read_values (THREAD_ENTRY *thread_p, HEAP_OOS_EXPAND_STATE *state)
{
  std::vector<oos_read_request> requests;

  state->oos_payloads.resize (state->n_var);
  for (int i = 0; i < state->n_var; ++i)
    {
      if (!OR_IS_OOS (state->vot_entries[i]) || state->oos_is_lob[i])
	{
	  continue;
	}

      state->oos_payloads[i].resize (state->oos_lengths[i]);
      oos_read_request request = { state->oos_refs[i],
				   oos_buffer (state->oos_payloads[i].data (), state->oos_lengths[i])
				 };
      requests.push_back (request);
    }

  if (!requests.empty ())
    {
      int oos_err = oos_read_many (thread_p, cubbase::span<oos_read_request> (requests.data (), requests.size ()));
      if (oos_err != NO_ERROR)
	{
	  oos_error ("oos_read_many failed while expanding OOS record");
	  return oos_err;
	}
    }

  return NO_ERROR;
}

/*
 * heap_oos_compute_layout () - Compute the output record layout and total length.
 *   return: NO_ERROR or ER_FAILED
 *   state(in/out): fills new_length, src_vot_bytes, dst_vot_bytes, fixed_bitmap_bytes
 */
static int
heap_oos_compute_layout (HEAP_OOS_EXPAND_STATE *state)
{
  const int dst_offset_size = BIG_VAR_OFFSET_SIZE;
  state->src_vot_bytes = OR_VAR_TABLE_SIZE_INTERNAL (state->n_var, state->src_offset_size);
  state->dst_vot_bytes = OR_VAR_TABLE_SIZE_INTERNAL (state->n_var, dst_offset_size);

  /* Compare each offset before subtracting from it, so corrupted 4-byte offsets cannot overflow into a plausible
   * length (CBRD-29074). The first offset is then at least the table size, and every later one at least the one
   * before it, so every subtraction below works on non-negative offsets. */
  const int first_off = OR_GET_VAR_OFFSET (state->vot_entries[0]);
  if (first_off < state->src_vot_bytes)
    {
      assert_release (false && "first VOT offset inside the offset table");
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_FAILED;
    }
  state->fixed_bitmap_bytes = first_off - state->src_vot_bytes;

  int64_t new_values_bytes = 0;
  for (int i = 0; i < state->n_var; ++i)
    {
      const int this_off = OR_GET_VAR_OFFSET (state->vot_entries[i]);
      const int next_off = OR_GET_VAR_OFFSET (state->vot_entries[i + 1]);
      if (next_off < this_off || next_off > state->src_length - state->src_header_size)
	{
	  assert_release (false && "VOT offsets out of order or past record");
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_FAILED;
	}
      const int src_val_len = next_off - this_off;
      if (OR_IS_OOS (state->vot_entries[i]))
	{
	  assert_release (src_val_len == OR_OOS_INLINE_SIZE);
	  new_values_bytes += (int64_t) state->oos_lengths[i];
	}
      else
	{
	  new_values_bytes += src_val_len;
	}
    }

  const int64_t new_length_64 =
	  (int64_t) state->src_header_size + state->dst_vot_bytes + state->fixed_bitmap_bytes + new_values_bytes;
  if (new_length_64 > (int64_t) INT_MAX)
    {
      /* the contents of Internal LOBs, which a reader can ask for, may add up to more than a record holds */
      assert_release (state->lob_fetch != NULL && "OOS-expanded record size exceeds INT_MAX");
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_FAILED;
    }
  state->new_length = (int) new_length_64;

  return NO_ERROR;
}

/*
 * heap_oos_expansion_doesnt_fit () - Tell whether an expansion of new_length bytes must answer S_DOESNT_FIT: it
 *   outgrows the caller's COPY area (a PEEK always needs a new area), and no scan cache area may take its place,
 *   because there is no scan cache or because the caller positioned recdes_p->data itself (keep_recdes_buffer).
 *   The caller then grows its area to the negated length and retries.
 *
 *   heap_record_replace_oos_oids () asks this before any chunk is read, so a retry reads the chain only once.
 *
 *   return: true when the expansion does not fit
 *   context(in): heap get context
 *   new_length(in): expanded record length
 */
static bool
heap_oos_expansion_doesnt_fit (const HEAP_GET_CONTEXT *context, int new_length)
{
  if (context->ispeeking != PEEK && context->recdes_p->area_size >= new_length)
    {
      return false;
    }
  if (context->scan_cache == NULL)
    {
      return true;
    }
  return context->ispeeking != PEEK && context->keep_recdes_buffer;
}

/*
 * heap_oos_build_record () - Assemble the expanded output record from the computed layout.
 *   return: SCAN_CODE
 *   thread_p(in): thread entry
 *   context(in/out): heap get context — rec->data may be reallocated
 *   state(in): OOS expansion state with all phases completed
 */
static SCAN_CODE
heap_oos_build_record (THREAD_ENTRY *thread_p, HEAP_GET_CONTEXT *context, const HEAP_OOS_EXPAND_STATE *state)
{
  RECDES *rec = context->recdes_p;
  const int dst_offset_size = BIG_VAR_OFFSET_SIZE;

  /* heap_record_replace_oos_oids () has already answered S_DOESNT_FIT when no area may take the record. */
  assert (!heap_oos_expansion_doesnt_fit (context, state->new_length));

  const bool need_realloc = (context->ispeeking == PEEK) || (rec->area_size < state->new_length);
  if (need_realloc)
    {
      if (context->scan_cache->assign_recdes_to_area (*rec, (size_t) state->new_length) != NO_ERROR)
	{
	  return S_ERROR;
	}
      context->ispeeking = COPY;
    }

  heap_oos_write_record (state, rec->data);

  rec->length = state->new_length;
  return S_SUCCESS;
}

/*
 * heap_oos_write_record () - Write the expanded record from the computed layout into dst, which holds at least
 *   state->new_length bytes.
 */
static void
heap_oos_write_record (const HEAP_OOS_EXPAND_STATE *state, char *dst)
{
  const int dst_offset_size = BIG_VAR_OFFSET_SIZE;

  /* Header: copy verbatim, then clear the OOS flag and reset the offset-size bits. */
  std::memcpy (dst, state->src, state->src_header_size);
  unsigned int repid_bits = (unsigned int) OR_GET_INT (dst + OR_REP_OFFSET);
  repid_bits &= ~ ((unsigned int) OR_RECORD_FLAG_HAS_OOS << OR_RECORD_FLAG_SHIFT_BITS);
  repid_bits &= ~ (unsigned int) OR_OFFSET_SIZE_FLAG;
  repid_bits |= OR_OFFSET_SIZE_4BYTE;
  OR_PUT_INT (dst + OR_REP_OFFSET, (int) repid_bits);

  /* Rewrite the VOT with new offsets. */
  const int dst_first_value_rel = state->dst_vot_bytes + state->fixed_bitmap_bytes;
  char *dst_vot = dst + state->src_header_size;
  int cumulative = 0;
  for (int i = 0; i < state->n_var; ++i)
    {
      OR_PUT_INT (dst_vot + i * dst_offset_size, dst_first_value_rel + cumulative);
      const int val_len = (OR_IS_OOS (state->vot_entries[i])
			   ? (int) state->oos_lengths[i]
			   : (OR_GET_VAR_OFFSET (state->vot_entries[i + 1]) - OR_GET_VAR_OFFSET (state->vot_entries[i])));
      cumulative += val_len;
    }
  OR_PUT_INT (dst_vot + state->n_var * dst_offset_size, OR_SET_VAR_LAST_ELEMENT (dst_first_value_rel + cumulative));

  /* Zero any alignment padding past the last VOT entry. */
  const int vot_entry_bytes = (state->n_var + 1) * dst_offset_size;
  if (state->dst_vot_bytes > vot_entry_bytes)
    {
      std::memset (dst_vot + vot_entry_bytes, 0, state->dst_vot_bytes - vot_entry_bytes);
    }

  /* Fixed attributes + bound-bit bitmap: copy unchanged. */
  if (state->fixed_bitmap_bytes > 0)
    {
      std::memcpy (dst + state->src_header_size + state->dst_vot_bytes,
		   state->src + state->src_header_size + state->src_vot_bytes, state->fixed_bitmap_bytes);
    }

  /* Variable values: inline the OOS blobs in place of their inline slots. */
  int dst_pos = state->src_header_size + state->dst_vot_bytes + state->fixed_bitmap_bytes;
  for (int i = 0; i < state->n_var; ++i)
    {
      if (OR_IS_OOS (state->vot_entries[i]))
	{
	  std::memcpy (dst + dst_pos, state->oos_payloads[i].data (), state->oos_payloads[i].size ());
	  dst_pos += (int) state->oos_payloads[i].size ();
	}
      else
	{
	  const int src_off = state->src_header_size + OR_GET_VAR_OFFSET (state->vot_entries[i]);
	  const int len = OR_GET_VAR_OFFSET (state->vot_entries[i + 1]) - OR_GET_VAR_OFFSET (state->vot_entries[i]);
	  std::memcpy (dst + dst_pos, state->src + src_off, len);
	  dst_pos += len;
	}
    }
  assert (dst_pos == state->new_length);
}

/*
 * heap_oos_expand_record_with () - Replace the OOS stubs of a record with values fetch supplies instead of the OOS
 *   file, producing in dst a record that looks as if OOS had never been used.
 *   return: NO_ERROR or error code
 *   src(in): the record; only data/length are read
 *   fetch(in): called once per OOS stub with its chain reference and full length; fills the value
 *   dst(out): the expanded record
 *   lob_fetch(in): called once per Internal LOB stub for its plain bytes; NULL keeps the LOB's locator
 */
int
heap_oos_expand_record_with (const RECDES *src, const heap_oos_value_fetch &fetch, std::vector<char> &dst,
			     const heap_oos_lob_fetch *lob_fetch)
{
  try
    {
      HEAP_OOS_EXPAND_STATE state = { };
      state.src = src->data;
      state.src_length = src->length;
      state.src_offset_size = OR_GET_OFFSET_SIZE (state.src);
      state.src_header_size = OR_HEADER_SIZE ((char *) state.src);
      state.lob_fetch = lob_fetch;

      if (heap_oos_parse_vot (&state) != NO_ERROR)
	{
	  return ER_FAILED;
	}

      /* the layout and the writer take each value's length from oos_lengths, filled from the stubs */
      int error_code = heap_oos_parse_stubs (&state);
      if (error_code != NO_ERROR)
	{
	  /* a stub that does not parse is ER_HEAP_OOS_BAD_INLINE_HEADER; lob_fetch reports its own error */
	  return error_code;
	}

      state.oos_payloads.resize (state.n_var);
      for (int i = 0; i < state.n_var; ++i)
	{
	  /* an internal LOB entry already holds its image (heap_oos_parse_stubs), the locator or the content */
	  if (!OR_IS_OOS (state.vot_entries[i]) || state.oos_is_lob[i])
	    {
	      continue;
	    }

	  error_code = fetch (state.oos_refs[i], (DB_BIGINT) state.oos_lengths[i], state.oos_payloads[i]);
	  if (error_code != NO_ERROR)
	    {
	      return error_code;
	    }
	  if (state.oos_payloads[i].size () != state.oos_lengths[i])
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
	      return ER_HEAP_OOS_CORRUPTED_RECORD;
	    }
	}

      if (heap_oos_compute_layout (&state) != NO_ERROR)
	{
	  return ER_FAILED;
	}

      dst.resize ((std::size_t) state.new_length);
      heap_oos_write_record (&state, dst.data ());
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) src->length);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  return NO_ERROR;
}

/*
 * heap_record_replace_oos_oids () - Replace inlined OOS OID slots in a heap record with the actual
 *                                   variable-attribute bytes, producing a record that looks as if
 *                                   OOS had never been used.
 *
 * Reconstruction uses only oos_read() + the on-record variable offset table (VOT). It does NOT
 * consult the class representation, so it is schema-change safe and much cheaper than the previous
 * approach that round-tripped through heap_attrinfo_*.
 *
 * Output VOT is always written with 4-byte offsets (BIG_VAR_OFFSET_SIZE) so that arbitrarily large
 * expansions fit without re-examining the offset-size bits of the original record.
 */
SCAN_CODE
heap_record_replace_oos_oids (THREAD_ENTRY *thread_p, HEAP_GET_CONTEXT *context)
{
  RECDES *rec = context->recdes_p;

  if (!HEAP_IS_VALID_RECDES_CONSUMPTION_POLICY (context->recdes_consumption_policy))
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return S_ERROR;
    }

  if (context->recdes_consumption_policy == HEAP_RECDES_DONT_CONSUME_RAW_BYTES)
    {
      /* Preserve the stored record. The caller either does not consume its raw bytes or resolves OOS values through
       * the attribute layer (e.g. heap_attrinfo_read_dbvalues). */
      return S_SUCCESS;
    }

  assert (rec != NULL && rec->data != NULL && rec->length > 0);

  if (rec == NULL || rec->data == NULL || rec->length <= 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return S_ERROR;
    }

  if (!heap_recdes_contains_oos (rec))
    {
      return S_SUCCESS;
    }

  try
    {
      /* Snapshot input bytes: rec->data may be invalidated during reallocation below. */
      std::vector<char> src_buf (rec->data, rec->data + rec->length);

      HEAP_OOS_EXPAND_STATE state = { };
      state.src = src_buf.data ();
      state.src_length = (int) src_buf.size ();
      state.src_offset_size = OR_GET_OFFSET_SIZE (state.src);
      state.src_header_size = OR_HEADER_SIZE ((char *) state.src);
      state.class_oid = context->class_oid_p;

      if (heap_oos_parse_vot (&state) != NO_ERROR)
	{
	  return S_ERROR;
	}

      /* The inline stubs carry each value's full length, so size the expanded record before reading any chunk. */
      if (heap_oos_parse_stubs (&state) != NO_ERROR)
	{
	  return S_ERROR;
	}

      if (heap_oos_compute_layout (&state) != NO_ERROR)
	{
	  return S_ERROR;
	}

      /* A caller that gets S_DOESNT_FIT grows its area and retries; reading the chunks now would read them twice. */
      if (heap_oos_expansion_doesnt_fit (context, state.new_length))
	{
	  rec->length = - (state.new_length);
	  return S_DOESNT_FIT;
	}

      if (heap_oos_read_values (thread_p, &state) != NO_ERROR)
	{
	  return S_ERROR;
	}

      return heap_oos_build_record (thread_p, context, &state);
    }
  catch (std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) rec->length);
      return S_ERROR;
    }
}

/*
 * heap_oos_decode_inline_ref () - Validate and parse the OOS inline stub of an OOS-marked variable
 *   attribute. Stub layout: [head OOS OID (8B) | full_length (8B bigint) | identity stamp (8B, a
 *   LOG_LSA packed into one bigint, CBRD-26950)].
 *
 *   The attribute's field is located through heap_recdes_get_oos_inline_stub, which checks that the
 *   variable offset table marks it OOS, makes it exactly one stub wide and keeps it inside the record.
 *   Those bounds are the oracle: a field that is too short cannot borrow the next attribute's bytes
 *   as its identity stamp, and nothing is read before the check passes.
 *
 *   return: NO_ERROR, or ER_FAILED when the field or the stub is corrupted. No error is set.
 *   recdes(in): heap record holding the attribute (only data/length are read)
 *   location(in): the attribute's index in the variable offset table
 *   oos_ref(out): chain reference (head OOS OID + identity stamp) for oos_read / oos_delete
 *   oos_len(out): full byte length of the referenced OOS value
 */
int
heap_oos_decode_inline_ref (const RECDES *recdes, int location, oos_chain_ref *oos_ref, DB_BIGINT *oos_len)
{
  int stub_kind = OR_OOS_KIND_OOS;

  /* Demand OR_OOS_KIND_OOS: this parser's callers inline the chain's bytes into the record, which is only ever
   * right for a serialized value. An Internal LOB reaching here would be expanded as raw content and
   * silently corrupt the value, so a kind mismatch has to fail loudly instead. */
  return heap_oos_parse_inline_stub (recdes, location, OR_OOS_KIND_OOS, oos_ref, &stub_kind, oos_len);
}

/*
 * heap_oos_parse_inline_stub () - heap_oos_parse_inline_ref () for a stub of any kind the caller accepts.
 *   expect_kind(in): OR_OOS_KIND_OOS / _CLOB / _BLOB, or OR_OOS_KIND_ANY
 *   kind(out): the stub's kind
 *   length(out): bytes for OOS and CLOB, BITS for BLOB
 *
 * The length limit follows the kind: DB_MAX_STRING_LENGTH for a serialized value, DB_MAX_INTERNAL_LOB_LENGTH bytes
 * for an Internal LOB (eight times that in bits for BLOB). An empty LOB is a chain of length 0.
 */
int
heap_oos_parse_inline_stub (const RECDES *recdes, int location, int expect_kind, oos_chain_ref *oos_ref, int *kind,
			    DB_BIGINT *length)
{
  char *stub = NULL;

  /* Keep the reference well-defined for corruption errors raised before it is read. */
  OID_SET_NULL (&oos_ref->head_oid);
  LSA_SET_NULL (&oos_ref->identity_stamp);
  *kind = OR_OOS_KIND_OOS;
  *length = 0;

  if (heap_recdes_get_oos_inline_stub (recdes, location, &stub) != NO_ERROR)
    {
      return ER_FAILED;
    }

  return heap_oos_decode_located_stub (stub, expect_kind, oos_ref, kind, length);
}

/*
 * heap_oos_decode_located_stub () - heap_oos_parse_inline_stub () on a field heap_recdes_get_oos_inline_stub ()
 *   has already located, for a caller that needs the field before it knows the stub's kind.
 *   return: NO_ERROR, or ER_FAILED when the stub is corrupted. No error is set.
 *   stub(in): the located field, exactly OR_OOS_INLINE_SIZE bytes
 */
static int
heap_oos_decode_located_stub (const char *stub, int expect_kind, oos_chain_ref *oos_ref, int *kind,
			      DB_BIGINT *length)
{
  OR_BUF buf;
  int rc = NO_ERROR;
  DB_BIGINT packed_identity_stamp = 0;
  DB_BIGINT min_length = 1;
  DB_BIGINT max_length = (DB_BIGINT) DB_MAX_STRING_LENGTH;

  /* Keep the reference well-defined for corruption errors raised before it is read. */
  OID_SET_NULL (&oos_ref->head_oid);
  LSA_SET_NULL (&oos_ref->identity_stamp);
  *kind = OR_OOS_KIND_OOS;
  *length = 0;

  /* The field is exactly one stub, so the fixed-width reads below cannot run past it. */
  or_init (&buf, (char *) stub, OR_OOS_INLINE_SIZE);
  rc = or_get_oos_stub (&buf, &oos_ref->head_oid, kind, length, &packed_identity_stamp, expect_kind);
  if (rc == NO_ERROR && OR_OOS_IS_LOB_KIND (*kind))
    {
      min_length = 0;
      max_length = DB_MAX_INTERNAL_LOB_LENGTH * (*kind == OR_OOS_KIND_BLOB ? 8 : 1);
    }

  /* Reject an unreadable or unexpected stub, a NULL OOS OID, or a length outside the stored-value range.
   * A NULL identity stamp is an ordinary value and is not rejected. */
  if (rc != NO_ERROR || OID_ISNULL (&oos_ref->head_oid) || *length < min_length || *length > max_length)
    {
      return ER_FAILED;
    }

  oos_ref->identity_stamp = oos_unpack_identity_stamp (packed_identity_stamp);
  return NO_ERROR;
}

/*
 * heap_oos_parse_inline_ref () - heap_oos_decode_inline_ref that reports a corrupted field or stub.
 *
 *   return: NO_ERROR, or ER_HEAP_OOS_BAD_INLINE_HEADER (set) when the field or the stub is corrupted.
 */
int
heap_oos_parse_inline_ref (const RECDES *recdes, int location, oos_chain_ref *oos_ref, DB_BIGINT *oos_len)
{
  if (heap_oos_decode_inline_ref (recdes, location, oos_ref, oos_len) != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_BAD_INLINE_HEADER, 3, OID_AS_ARGS (&oos_ref->head_oid));
      return ER_HEAP_OOS_BAD_INLINE_HEADER;
    }
  return NO_ERROR;
}

namespace
{
  struct decoded_oos_attr
  {
    int attr_index;
    heap_oos_value_ref ref;
  };
}

static int
heap_oos_prepare_grouped_slot (THREAD_ENTRY *thread_p, HEAP_ATTRVALUE *val, const heap_oos_value_ref &ref,
			       int *oos_len_out)
{
  const std::size_t oos_len = ref.length ();

  if (val->oos_buf_cap >= (int) oos_len
      && (val->state == HEAP_UNINIT_ATTRVALUE || heap_attrvalue_can_skip_clear (val, val->read_attrepr)))
    {
      val->state = HEAP_UNINIT_ATTRVALUE;
    }
  else
    {
      int err = heap_attrvalue_ensure_oos_buf (thread_p, val, (int) oos_len);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  *oos_len_out = (int) oos_len;
  return NO_ERROR;
}

/*
 * heap_oos_attr_is_internal_lob () - Is this attribute's OOS inline stub an Internal LOB locator?
 *
 * A BLOB/CLOB must be handed out as a locator, not as payload bytes, so the grouped reader leaves it to the
 * per-attribute reader, which builds the locator value.
 */
static bool
heap_oos_attr_is_internal_lob (const HEAP_ATTRVALUE *value)
{
  const OR_ATTRIBUTE *attrepr = value->read_attrepr;

  return attrepr != NULL && TP_IS_LOB_TYPE (attrepr->type);
}

struct heap_oos_grouped_decoder
{
  static inline int
  decode_attr (const RECDES &recdes, const HEAP_ATTRVALUE *val, const char *var_table, int header_size,
	       int offset_size, int max_location, const heap_pending_record *pending, heap_oos_value_ref &ref,
	       bool *has_oos)
  {
    *has_oos = false;

    const OR_ATTRIBUTE *attrepr = val->read_attrepr;
    if (attrepr == NULL || val->attr_type == HEAP_SHARED_ATTR || val->attr_type == HEAP_CLASS_ATTR
	|| attrepr->is_fixed != 0 || heap_oos_attr_is_internal_lob (val))
      {
	return NO_ERROR;
      }

    const int location = attrepr->location;
    if (location < 0 || location > max_location)
      {
	return NO_ERROR;
      }

    const char *entry = var_table + location * offset_size;
    int vot_entry = 0;
    int next_entry = 0;
    switch (offset_size)
      {
      case OR_BYTE_SIZE:
	vot_entry = OR_GET_BYTE (entry);
	next_entry = OR_GET_BYTE (entry + OR_BYTE_SIZE);
	break;
      case OR_SHORT_SIZE:
	vot_entry = OR_GET_SHORT (entry);
	next_entry = OR_GET_SHORT (entry + OR_SHORT_SIZE);
	break;
      case OR_INT_SIZE:
	vot_entry = OR_GET_INT (entry);
	next_entry = OR_GET_INT (entry + OR_INT_SIZE);
	break;
      default:
	assert (false);
	return ER_FAILED;
      }

    if (!OR_IS_OOS (vot_entry))
      {
	return NO_ERROR;
      }
    const int this_offset = OR_GET_VAR_OFFSET (vot_entry);
    const int next_offset = OR_GET_VAR_OFFSET (next_entry);
    if (this_offset == next_offset)
      {
	return NO_ERROR;
      }

    if (this_offset >= (location + 2) * offset_size && next_offset - this_offset == OR_OOS_INLINE_SIZE
	&& header_size + next_offset <= recdes.length)
      {
	char *const stub = recdes.data + header_size + this_offset;
	OID head = OID_INITIALIZER;
	DB_BIGINT length = 0;
	OR_GET_OID (stub, &head);
	OR_GET_BIGINT (stub + OR_OID_SIZE, &length);
	if (!OID_ISNULL (&head) && length > 0 && length <= DB_MAX_STRING_LENGTH)
	  {
	    DB_BIGINT packed_identity_stamp;
	    OR_GET_BIGINT (stub + OR_OID_SIZE + OR_BIGINT_SIZE, &packed_identity_stamp);
	    ref.set_disk (head, (std::size_t) length, oos_unpack_identity_stamp (packed_identity_stamp));
	    *has_oos = true;
	    return NO_ERROR;
	  }
	int err = heap_oos_value_ref::decode_stub (recdes, stub, ref, pending);
	*has_oos = (err == NO_ERROR);
	return err;
      }

    return heap_oos_value_ref::decode_stub (recdes, NULL, ref, pending);
  }

  static int
  read_large (THREAD_ENTRY *thread_p, RECDES *recdes, HEAP_CACHE_ATTRINFO *attr_info, const char *var_table,
	      int header_size, int offset_size, int max_location, int start_attr,
	      const decoded_oos_attr *prefix_decoded, int prefix_count, cubbase::span<int> oos_lengths,
	      bool *grouped_applied, const heap_pending_record *pending)
  {
    try
      {
	std::vector<decoded_oos_attr> decoded (prefix_decoded, prefix_decoded + prefix_count);

	for (int i = start_attr; i < attr_info->num_values; i++)
	  {
	    heap_oos_value_ref ref;
	    bool has_oos = false;
	    int decode_err = decode_attr (*recdes, &attr_info->values[i], var_table, header_size, offset_size,
					  max_location, pending, ref, &has_oos);
	    if (decode_err != NO_ERROR)
	      {
		return decode_err;
	      }
	    if (has_oos)
	      {
		decoded.push_back ({ i, ref });
	      }
	  }

	if (decoded.size () < 2)
	  {
	    return NO_ERROR;
	  }

	*grouped_applied = true;
	std::memset (oos_lengths.data (), 0, oos_lengths.size () * sizeof (int));

	std::vector<oos_read_request> requests;
	requests.reserve (decoded.size ());

	for (const decoded_oos_attr &item : decoded)
	  {
	    const int idx = item.attr_index;
	    const heap_oos_value_ref &ref = item.ref;
	    int err = heap_oos_prepare_grouped_slot (thread_p, &attr_info->values[idx], ref, &oos_lengths[idx]);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    oos_buffer dest (attr_info->values[idx].oos_buf, ref.length ());
	    if (!ref.is_disk ())
	      {
		err = ref.read_into (thread_p, dest);
		if (err != NO_ERROR)
		  {
		    return err;
		  }
	      }
	    else
	      {
		requests.push_back ({ ref.disk_ref (), dest });
	      }
	  }

	if (!requests.empty ())
	  {
	    return oos_read_many (thread_p, cubbase::span<oos_read_request> (requests.data (), requests.size ()));
	  }
	return NO_ERROR;
      }
    catch (std::bad_alloc &)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		(size_t) attr_info->num_values * sizeof (decoded_oos_attr));
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }
};

/*
 * heap_oos_read_grouped_payloads () - Prefetch requested OOS-marked attributes of one record
 *   through a single grouped oos_read_many() call when at least two requested attributes are OOS-backed.
 *
 *   return: NO_ERROR, or an error from inline-reference parsing, buffer allocation, or oos_read_many.
 *   grouped_applied(out): true when grouped Resolve was selected; false when the caller must use scalar Resolve.
 *   oos_lengths(out): populated only when grouped_applied is true. oos_lengths[i] > 0 holds the byte length
 *              of attribute i's raw OOS bytes stored in attr_info->values[i].oos_buf; 0 means "not OOS
 *              here: read per-attribute". Buffers remain owned by attr_info->values[i] across rows.
 */
int
heap_oos_read_grouped_payloads (THREAD_ENTRY *thread_p, RECDES *recdes, HEAP_CACHE_ATTRINFO *attr_info,
				const HEAP_REC_LAYOUT *layout, cubbase::span<int> oos_lengths,
				bool *grouped_applied, const heap_pending_record *pending)
{
  constexpr int SMALL_ATTR_CAP = 16;
  decoded_oos_attr small_decoded[SMALL_ATTR_CAP];
  int decoded_count = 0;

  assert (grouped_applied != NULL);
  assert (recdes != NULL && recdes->data != NULL && heap_recdes_contains_oos (recdes));
  *grouped_applied = false;

  if (attr_info->num_values < 2)
    {
      return NO_ERROR;
    }
  assert (oos_lengths.size () == (std::size_t) attr_info->num_values);

  if (recdes->length < OR_MVCC_MIN_HEADER_SIZE)
    {
      return NO_ERROR;
    }

  const int offset_size = (layout != NULL) ? layout->offset_size : OR_GET_OFFSET_SIZE (recdes->data);
  if (offset_size != OR_BYTE_SIZE && offset_size != OR_SHORT_SIZE && offset_size != OR_INT_SIZE)
    {
      assert_release (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }
  const char *var_table = (layout != NULL) ? layout->var_table : (recdes->data + OR_HEADER_SIZE (recdes->data));
  const int header_size = (int) (var_table - recdes->data);
  if (header_size > recdes->length)
    {
      return NO_ERROR;
    }
  const int table_bytes = recdes->length - header_size;
  const int max_location = (table_bytes >> (offset_size >> 1)) - 2;
  if (table_bytes < 0 || max_location < 0)
    {
      return NO_ERROR;
    }

  for (int i = 0; i < attr_info->num_values; i++)
    {
      heap_oos_value_ref ref;
      bool has_oos = false;
      int decode_err = heap_oos_grouped_decoder::decode_attr (*recdes, &attr_info->values[i], var_table, header_size,
		       offset_size, max_location, pending, ref, &has_oos);
      if (decode_err != NO_ERROR)
	{
	  return decode_err;
	}
      if (!has_oos)
	{
	  continue;
	}

      if (decoded_count == SMALL_ATTR_CAP)
	{
	  return heap_oos_grouped_decoder::read_large (thread_p, recdes, attr_info, var_table, header_size,
		 offset_size, max_location, i, small_decoded,
		 decoded_count, oos_lengths, grouped_applied, pending);
	}
      small_decoded[decoded_count++] = { i, ref };
    }

  if (decoded_count < 2)
    {
      return NO_ERROR;
    }

  *grouped_applied = true;
  std::memset (oos_lengths.data (), 0, oos_lengths.size () * sizeof (int));

  oos_read_request small_requests[SMALL_ATTR_CAP];
  int request_count = 0;

  for (int k = 0; k < decoded_count; k++)
    {
      const int idx = small_decoded[k].attr_index;
      const heap_oos_value_ref &ref = small_decoded[k].ref;
      int err = heap_oos_prepare_grouped_slot (thread_p, &attr_info->values[idx], ref, &oos_lengths[idx]);
      if (err != NO_ERROR)
	{
	  return err;
	}

      oos_buffer dest (attr_info->values[idx].oos_buf, ref.length ());
      if (!ref.is_disk ())
	{
	  err = ref.read_into (thread_p, dest);
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	}
      else
	{
	  small_requests[request_count++] = { ref.disk_ref (), dest };
	}
    }

  if (request_count > 0)
    {
      return oos_read_many (thread_p, cubbase::span<oos_read_request> (small_requests, (std::size_t) request_count));
    }

  return NO_ERROR;
}

/*
 * heap_oos_begin_insert_publication () - Start one logical heap-record OOS insert preparation.
 *
 * Resolve the transaction descriptor before clearing either publication container. This makes the
 * reset all-or-nothing: a missing descriptor preserves both containers and returns a fatal error.
 */
SCAN_CODE
heap_oos_begin_insert_publication (THREAD_ENTRY *thread_p)
{
  const int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  LOG_TDES *tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      return S_ERROR;
    }

  thread_p->clear_oos_tracking ();
  tdes->oos_insert_lsa_queue.clear ();
  return S_SUCCESS;
}

/*
 * heap_oos_insert_serialized_values () - Insert already-serialized attribute payloads into
 *   the class OOS file.
 *
 * heap_file.c keeps DB_VALUE-to-RECDES serialization, including the BLOB/CLOB ELO-locator copy
 * step. The logical heap caller owns the publication-state reset before serialization. This helper
 * owns class OOS file lookup and the batched OOS API call.
 */
SCAN_CODE
heap_oos_insert_serialized_values (THREAD_ENTRY *thread_p, const OID *class_oid,
				   cubbase::span<oos_insert_request> requests)
{
  HFID oos_hfid;
  VFID oos_vfid;

  if (heap_get_class_hfid (thread_p, class_oid, &oos_hfid, NULL) != NO_ERROR)
    {
      return S_ERROR;
    }
#if defined(CUBRID_UNIT_TEST_ENABLED)
  if (heap_Oos_test_fail_before_vfid_lookup.exchange (false, std::memory_order_relaxed))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return S_ERROR;
    }
#endif
  if (!heap_oos_find_vfid (thread_p, &oos_hfid, &oos_vfid, true))
    {
      return S_ERROR;
    }

  if (!requests.empty () && oos_insert_many (thread_p, oos_vfid, requests) != NO_ERROR)
    {
      return S_ERROR;
    }

  return S_SUCCESS;
}

#if defined(CUBRID_UNIT_TEST_ENABLED)
void
heap_oos_test_fail_before_vfid_lookup_once ()
{
  heap_Oos_test_fail_before_vfid_lookup.store (true, std::memory_order_relaxed);
}

void
heap_oos_test_disarm_fail_before_vfid_lookup ()
{
  heap_Oos_test_fail_before_vfid_lookup.store (false, std::memory_order_relaxed);
}
#endif

/*
 * heap_oos_collect_dropped_refs () - List the OOS value chains old_recdes references and new_recdes does
 *   not. new_recdes == NULL means none are referenced anymore (DELETE). An UPDATE copies the inline stub
 *   of each OOS attribute it does not assign, so the new image may name a chain of the old one; such a
 *   chain is kept, and only a chain the new image does not name is dropped.
 *
 * For REC_RELOCATION rows the caller passes the forward (REC_NEWHOME) record as old_recdes, because the
 * actual data (and OOS attributes) live on the forward page; the home slot holds only an 8-byte
 * forwarding OID.
 *
 * A failed OID extraction indicates real corruption or an allocation failure — log and propagate.
 *
 * dropped_out(out): the dropped ordinary OOS chain references
 * dropped_lob_out(out): the dropped internal LOB chain references
 */
static int
heap_oos_collect_dropped_refs (HEAP_OPERATION_CONTEXT *context, const RECDES *old_recdes, const RECDES *new_recdes,
			       const char *op_ctx, OOS_REF_SMALL_VECTOR &dropped_out, OOS_REF_SMALL_VECTOR &dropped_lob_out)
{
  HEAP_OOS_REFERENCE_SMALL_VECTOR old_oos_refs;
  OOS_REF_SMALL_VECTOR new_oos_refs;
  int error_code;

  dropped_out.clear ();
  dropped_lob_out.clear ();
  error_code = heap_recdes_get_oos_references (NULL, old_recdes, old_oos_refs);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      er_log_debug (ARG_FILE_LINE,
		    "OOS cleanup (%s): heap_recdes_get_oos_refs(old) failed"
		    " (hfid=%d|%d, oid=%d|%d|%d, old_rec_len=%d).",
		    op_ctx, VFID_AS_ARGS (&context->hfid.vfid),
		    context->oid.volid, context->oid.pageid, context->oid.slotid, old_recdes->length);
      return error_code;
    }

  if (new_recdes != NULL)
    {
      /* heap_recdes_get_oos_refs returns NO_ERROR with an empty vector when the new record has no
       * OOS — no heap_recdes_contains_oos guard needed. */
      error_code = heap_recdes_get_oos_refs (new_recdes, new_oos_refs);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  er_log_debug (ARG_FILE_LINE,
			"OOS cleanup (%s): heap_recdes_get_oos_refs(new) failed"
			" (hfid=%d|%d, oid=%d|%d|%d, new_rec_len=%d).",
			op_ctx, VFID_AS_ARGS (&context->hfid.vfid),
			context->oid.volid, context->oid.pageid, context->oid.slotid, new_recdes->length);
	  return error_code;
	}
    }

  try
    {
      for (const HEAP_OOS_REFERENCE &old_reference : old_oos_refs)
	{
	  const oos_chain_ref &old_ref = old_reference.ref;
	  if (!oos_refs_contain_head_oid (new_oos_refs.cspan (), &old_ref.head_oid))
	    {
	      /* an internal LOB chain lives in the heap's internal LOB file */
	      (TP_IS_LOB_TYPE (old_reference.type) ? dropped_lob_out : dropped_out).push_back (old_ref);
	    }
#if !defined (NDEBUG)
	  else
	    {
	      /* A kept chain is a byte copy of the old stub; another stamp at the same head OID would be a
	       * stub that names a reused slot. */
	      for (const oos_chain_ref &new_ref : new_oos_refs)
		{
		  assert (!OID_EQ (&new_ref.head_oid, &old_ref.head_oid)
			  || LSA_EQ (&new_ref.identity_stamp, &old_ref.identity_stamp));
		}
	    }
#endif
	}
    }
  catch (std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      old_oos_refs.size () * sizeof (oos_chain_ref));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  return NO_ERROR;
}

/*
 * heap_oos_delete_unreferenced () - Record, as a postpone of the current unit, the reclaim of the OOS
 *   value chains old_recdes references and new_recdes does not (ADR-0008). The chains are deleted when
 *   the unit commits; an abort discards the intent and the restored record finds its chains intact.
 *
 * Called from the non-MVCC (!is_mvcc_op) branches of heap delete/update. MVCC mode keeps the old OOS
 * alive for concurrent readers and records an UPDATE's dropped chains with heap_oos_log_update_drop;
 * vacuum reclaims them later. SA_MODE has no readers and no vacuum, so the commit reclaims them.
 * Despite the historical "SA_MODE" tag in the diagnostics, the !is_mvcc_op gate also fires for
 * SERVER_MODE operations on MVCC-disabled classes (catalog tables), so this code can execute
 * server-side too.
 *
 * Skipped targets (CBRD-26950): the reclaim skips a reference whose head page is deallocated or no
 * longer an OOS page, whose head slot is empty, or whose head chunk carries another identity stamp,
 * because the chain the reference described is gone. Here the old record was the chain's only
 * reference, so a skip is unexpected: the intent asks the reclaim to report skips once, as a
 * notification that leaves the error stack clean (heap_oos_diagnose_skipped_cleanup).
 *
 * No page is fixed here. The callers hold the home page, and the forward page of a relocated record,
 * while heap_alloc_new_pages and heap_remove_page_on_vacuum hold the heap header and then fix a heap
 * page. Page latches have no deadlock detection, so this function must not wait for the heap header
 * (CBRD-28012). The intent names the heap file, and its commit, which holds no heap page, finds the
 * OOS file, or the internal LOB file for LOB chains, in the heap header (oos_rv_reclaim_on_postpone). This holds with logging on; with the hidden
 * no_logging parameter the intent runs at once, under the caller's latches (oos_log_heap_reclaim_intent).
 *
 * op_ctx (in): short operation tag for diagnostics, e.g. "update home", "delete relocation".
 */
int
heap_oos_delete_unreferenced (THREAD_ENTRY *thread_p, HEAP_OPERATION_CONTEXT *context,
			      const RECDES *old_recdes, const RECDES *new_recdes, const char *op_ctx)
{
  OOS_REF_SMALL_VECTOR dropped_refs;
  OOS_REF_SMALL_VECTOR dropped_lob_refs;
  int error_code =
	  heap_oos_collect_dropped_refs (context, old_recdes, new_recdes, op_ctx, dropped_refs, dropped_lob_refs);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  /* The caller holds heap data pages; the commit resolves the OOS or internal LOB file (CBRD-28012). */
  error_code = oos_log_heap_reclaim_intent (thread_p, context->hfid, context->oid, OOS_RECLAIM_DIAGNOSE_SKIPS, op_ctx,
	       dropped_refs.cspan ());
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  return oos_log_heap_reclaim_intent (thread_p, context->hfid, context->oid,
				      OOS_RECLAIM_DIAGNOSE_SKIPS | OOS_RECLAIM_INTERNAL_LOB, op_ctx, dropped_lob_refs.cspan ());
}

/*
 * heap_oos_log_update_drop () - Record the OOS value chains an MVCC UPDATE dropped: those old_recdes
 *   references and new_recdes does not (A', ADR-0008). Once the UPDATE's transaction commits, a postpone
 *   hands them to vacuum under the UPDATE's MVCCID; a statement, savepoint or transaction rollback
 *   discards the record and the chains stay with the restored version. Undo images are never a deletion
 *   source.
 *
 * old_recdes (in): the record before the update; the forward REC_NEWHOME record of a relocated row
 * new_recdes (in): the record after the update
 */
int
heap_oos_log_update_drop (THREAD_ENTRY *thread_p, HEAP_OPERATION_CONTEXT *context, const RECDES *old_recdes,
			  const RECDES *new_recdes)
{
  OOS_REF_SMALL_VECTOR dropped_refs;
  OOS_REF_SMALL_VECTOR dropped_lob_refs;
  int error_code =
	  heap_oos_collect_dropped_refs (context, old_recdes, new_recdes, "mvcc update", dropped_refs, dropped_lob_refs);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  /* The caller holds heap data pages; the OOS and internal LOB files are resolved by vacuum, not here. */
  error_code = oos_log_update_drop_intent (thread_p, context->hfid, dropped_refs.cspan ());
  if (error_code == NO_ERROR)
    {
      error_code = oos_log_update_drop_intent (thread_p, context->hfid, dropped_lob_refs.cspan (),
		   OOS_RECLAIM_INTERNAL_LOB);
    }
  return error_code;
}

/*
 * heap_oos_diagnose_skipped_cleanup () - Report the OOS value chains one eager cleanup could not
 *   reclaim because their targets were gone or reused.
 *   owner_oid(in): heap record whose old image held the references
 *   op_ctx(in): short operation tag, e.g. "delete home", carried by the reclaim intent
 *   first_ref(in): the first skipped chain reference, the one the message describes
 *   first_outcome(in): why oos_delete skipped that one (never OOS_DELETE_RECLAIMED)
 *   skipped_count(in): how many of the record's chains were skipped, at least one
 *
 * The report is a notification: it is written to the server error log and does not become the current
 * error, so the DML or commit that continues past it still reports success (accepted policy,
 * CBRD-26950). Note that oos_delete already clears the error stack in each skip branch, so a
 * notification here has no earlier error to preserve.
 */
void
heap_oos_diagnose_skipped_cleanup (const OID &owner_oid, const char *op_ctx, const oos_chain_ref &first_ref,
				   oos_delete_outcome first_outcome, int skipped_count)
{
  assert (first_outcome != OOS_DELETE_RECLAIMED && first_outcome != OOS_DELETE_OUTCOME_UNKNOWN);
  assert (skipped_count > 0);

  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_EAGER_CLEANUP_SKIPPED, 9, op_ctx,
	  OID_AS_ARGS (&owner_oid), OID_AS_ARGS (&first_ref.head_oid),
	  oos_delete_outcome_string (first_outcome), skipped_count);

#if defined(CUBRID_UNIT_TEST_ENABLED)
  heap_Oos_test_skipped_cleanup_diagnostics.fetch_add (1, std::memory_order_relaxed);
  heap_Oos_test_last_skipped_cleanup_outcome.store ((int) first_outcome, std::memory_order_relaxed);
  heap_Oos_test_last_skipped_cleanup_count.store (skipped_count, std::memory_order_relaxed);
#endif
}

/*
 * heap_oos_reset_supplemental_old_refs () - Forget the chains heap_oos_capture_supplemental_old_refs remembered.
 */
void
heap_oos_reset_supplemental_old_refs (THREAD_ENTRY *thread_p)
{
  thread_p->supp_oos_old_refs.clear ();
  OID_SET_NULL (&thread_p->supp_oos_old_owner);
}

/*
 * heap_oos_capture_supplemental_old_refs () - Remember the OOS value chains of the row version an UPDATE or DELETE
 *   replaces, so that the supplemental log of the DML can copy their values. Called with the row latched and locked,
 *   before the DML records any reclaim of those chains.
 *   return: NO_ERROR or error code
 *   owner_oid(in): the row
 *   old_recdes(in): the row version being replaced; the forward REC_NEWHOME record of a relocated row
 */
int
heap_oos_capture_supplemental_old_refs (THREAD_ENTRY *thread_p, const OID *owner_oid, const RECDES *old_recdes)
{
  HEAP_OOS_REFERENCE_VECTOR refs;

  heap_oos_reset_supplemental_old_refs (thread_p);
  if (old_recdes == NULL || !heap_recdes_contains_oos (old_recdes))
    {
      return NO_ERROR;
    }

  int error_code = heap_recdes_get_oos_references (thread_p, old_recdes, refs);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }

  try
    {
      for (const HEAP_OOS_REFERENCE &reference : refs)
	{
	  cubthread::entry::supp_oos_old_ref old_ref = { reference.ref.head_oid, reference.ref.identity_stamp };

	  if (TP_IS_LOB_TYPE (reference.type))
	    {
	      /* an Internal LOB stub holds its logical length */
	      old_ref.lob_type = (int) reference.type;
	      old_ref.lob_length = reference.disk_length;
	    }
	  thread_p->supp_oos_old_refs.push_back (old_ref);
	}
    }
  catch (const std::bad_alloc &)
    {
      heap_oos_reset_supplemental_old_refs (thread_p);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, refs.size () * sizeof (oos_chain_ref));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  thread_p->supp_oos_old_owner = *owner_oid;
  return NO_ERROR;
}

/* A value the supplemental log of a DML copies: an ordinary OOS chain, or an Internal LOB when lob_type is set. */
struct heap_oos_supplemental_copy_value
{
  oos_chain_ref ref;
  DB_TYPE lob_type;		/* DB_TYPE_BLOB or DB_TYPE_CLOB for an Internal LOB, else DB_TYPE_NULL */
  DB_BIGINT lob_length;		/* an Internal LOB's logical length: bytes for CLOB, bits for BLOB */
};

/* | HEAD OID | IDENTITY STAMP | TOTAL LENGTH | OFFSET | of a LOG_SUPPLEMENT_OOS_COPY record; the bytes follow */
static const int HEAP_OOS_SUPPLEMENTAL_COPY_HEADER_SIZE =
	(int) (sizeof (OID) + sizeof (LOG_LSA) + sizeof (INT64) + sizeof (INT64));

/*
 * heap_oos_append_supplemental_copy_piece () - Log one LOG_SUPPLEMENT_OOS_COPY record whose bytes are already in
 *   piece after its header, which this fills in.
 */
static void
heap_oos_append_supplemental_copy_piece (THREAD_ENTRY *thread_p, const oos_chain_ref &ref, INT64 total_length,
    INT64 offset, int piece_length, std::vector<char> &piece, TDE_ALGORITHM tde_algo)
{
  char *ptr = piece.data ();

  memcpy (ptr, &ref.head_oid, sizeof (OID));
  ptr += sizeof (OID);
  memcpy (ptr, &ref.identity_stamp, sizeof (LOG_LSA));
  ptr += sizeof (LOG_LSA);
  memcpy (ptr, &total_length, sizeof (INT64));
  ptr += sizeof (INT64);
  memcpy (ptr, &offset, sizeof (INT64));

  log_append_supplemental_oos_copy (thread_p, HEAP_OOS_SUPPLEMENTAL_COPY_HEADER_SIZE + piece_length, piece.data (),
				    tde_algo);
}

/*
 * heap_oos_append_supplemental_lob_copy () - Log the plain bytes of one Internal LOB as LOG_SUPPLEMENT_OOS_COPY records
 *   of at most one page each, read from its chain a piece at a time so that the value is never held in memory whole.
 *   An empty value logs nothing: cdc and flashback need no bytes for it.
 */
static int
heap_oos_append_supplemental_lob_copy (THREAD_ENTRY *thread_p, const heap_oos_supplemental_copy_value &copy,
				       TDE_ALGORITHM tde_algo)
{
  const int header_size = HEAP_OOS_SUPPLEMENTAL_COPY_HEADER_SIZE;
  INTERNAL_LOB_LOCATOR locator;
  INTERNAL_LOB_READER reader;
  DB_BIGINT total_length = 0;
  std::vector<char> piece;

  locator.oid = copy.ref.head_oid;
  locator.identity_stamp = copy.ref.identity_stamp;
  locator.length = copy.lob_length;

  int error_code = internal_lob_physical_bytes (copy.lob_type, copy.lob_length, total_length);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  if (total_length == 0)
    {
      return NO_ERROR;
    }

  try
    {
      piece.resize ((std::size_t) header_size + (std::size_t) MIN (total_length, (DB_BIGINT) DB_PAGESIZE));
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) header_size + DB_PAGESIZE);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  error_code = internal_lob_read_open (thread_p, locator, reader);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }

  for (INT64 offset = 0; offset < total_length;)
    {
      const int piece_length = (int) MIN ((INT64) DB_PAGESIZE, total_length - offset);
      int nread = 0;

      error_code = internal_lob_read_pull (thread_p, reader, oos_buffer (piece.data () + header_size,
					   (std::size_t) piece_length), nread);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return error_code;
	}
      if (nread != piece_length)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
	  return ER_HEAP_OOS_CORRUPTED_RECORD;
	}

      heap_oos_append_supplemental_copy_piece (thread_p, copy.ref, total_length, offset, piece_length, piece, tde_algo);
      offset += piece_length;
    }

  return NO_ERROR;
}

/*
 * heap_oos_append_supplemental_copy () - Log the bytes of one OOS value as LOG_SUPPLEMENT_OOS_COPY records of at most
 *   one page each, so that a large value is not built into a single log record. An Internal LOB logs its plain bytes.
 */
static int
heap_oos_append_supplemental_copy (THREAD_ENTRY *thread_p, const heap_oos_supplemental_copy_value &copy,
				   TDE_ALGORITHM tde_algo)
{
  if (copy.lob_type != DB_TYPE_NULL)
    {
      return heap_oos_append_supplemental_lob_copy (thread_p, copy, tde_algo);
    }

  const oos_chain_ref &ref = copy.ref;
  const int header_size = HEAP_OOS_SUPPLEMENTAL_COPY_HEADER_SIZE;
  const int length = oos_get_length (thread_p, ref.head_oid);
  if (length <= 0)
    {
      int error_code;
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

  std::vector<char> value;
  std::vector<char> piece;
  try
    {
      value.resize ((std::size_t) length);
      piece.resize ((std::size_t) header_size + MIN (length, DB_PAGESIZE));
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) length);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  int error_code = oos_read (thread_p, ref, oos_buffer (value.data (), value.size ()));
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }

  const INT64 total_length = length;
  for (INT64 offset = 0; offset < total_length;)
    {
      const int piece_length = (int) MIN ((INT64) DB_PAGESIZE, total_length - offset);

      memcpy (piece.data () + header_size, value.data () + offset, piece_length);
      heap_oos_append_supplemental_copy_piece (thread_p, ref, total_length, offset, piece_length, piece, tde_algo);
      offset += piece_length;
    }

  return NO_ERROR;
}

/*
 * heap_oos_append_supplemental_values () - Log, just before the supplemental record of an INSERT, UPDATE or DELETE,
 *   every OOS value of its row images, so that cdc and flashback read them from the log and never from the OOS file:
 *   a chain the DML inserted by the LSA of its head chunk's RVOOS_INSERT (LOG_SUPPLEMENT_OOS_REF), and any other
 *   chain - an UPDATE's old or reused value, a deleted value - by a copy of its bytes (LOG_SUPPLEMENT_OOS_COPY).
 *   The chains are still alive here: the row is locked and any reclaim the DML decided waits for its commit.
 *   return: NO_ERROR or error code
 *   owner_oid(in): the row
 *   new_recdes(in): the row image the DML wrote; NULL for a DELETE
 *   replaces_old_version(in): true for an UPDATE or DELETE, whose old version heap_oos_capture_supplemental_old_refs
 *                             remembered
 */
int
heap_oos_append_supplemental_values (THREAD_ENTRY *thread_p, const OID *class_oid, const OID *owner_oid,
				     const RECDES *new_recdes, bool replaces_old_version)
{
  const int ref_entry_size = (int) (sizeof (OID) + sizeof (LOG_LSA) + sizeof (LOG_LSA));
  HEAP_OOS_REFERENCE_VECTOR new_refs;
  std::vector<heap_oos_supplemental_copy_value> copies;
  std::vector<char> ref_payload;
  int ref_count = 0;
  int error_code = NO_ERROR;

  scope_exit forget_old_refs ([&] () noexcept
  {
    heap_oos_reset_supplemental_old_refs (thread_p);
  });

  if (new_recdes != NULL && heap_recdes_contains_oos (new_recdes))
    {
      error_code = heap_recdes_get_oos_references (thread_p, new_recdes, new_refs);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return error_code;
	}
    }

  try
    {
      const auto add_copy = [&copies] (const OID &oid, const LOG_LSA &identity_stamp, DB_TYPE lob_type,
				       DB_BIGINT lob_length)
      {
	for (const heap_oos_supplemental_copy_value &copy : copies)
	  {
	    if (OID_EQ (&copy.ref.head_oid, &oid) && LSA_EQ (&copy.ref.identity_stamp, &identity_stamp))
	      {
		return;
	      }
	  }
	copies.push_back ({ { oid, identity_stamp }, lob_type, lob_length });
      };

      if (replaces_old_version && OID_EQ (&thread_p->supp_oos_old_owner, owner_oid))
	{
	  for (const cubthread::entry::supp_oos_old_ref &old_ref : thread_p->supp_oos_old_refs)
	    {
	      add_copy (old_ref.oid, old_ref.identity_stamp, (DB_TYPE) old_ref.lob_type, old_ref.lob_length);
	    }
	}

      ref_payload.resize (sizeof (int));
      for (const HEAP_OOS_REFERENCE &reference : new_refs)
	{
	  const oos_chain_ref &ref = reference.ref;
	  /* an Internal LOB chain is one the DML inserted like any other: the RVOOS_INSERT of its head chunk is
	   * published with the chunks of the chain */
	  const DB_TYPE lob_type = TP_IS_LOB_TYPE (reference.type) ? reference.type : DB_TYPE_NULL;
	  const DB_BIGINT lob_length = TP_IS_LOB_TYPE (reference.type) ? reference.disk_length : 0;

	  const cubthread::entry::oos_published_ref *inserted = NULL;
	  for (const cubthread::entry::oos_published_ref &published : thread_p->oos_oids)
	    {
	      if (!published.reused && OID_EQ (&published.oid, &ref.head_oid)
		  && LSA_EQ (&published.identity_stamp, &ref.identity_stamp) && !LSA_ISNULL (&published.log_lsa))
		{
		  inserted = &published;
		  break;
		}
	    }

	  if (inserted == NULL)
	    {
	      /* reused by an UPDATE, or written without a log record of its own */
	      add_copy (ref.head_oid, ref.identity_stamp, lob_type, lob_length);
	      continue;
	    }

	  const std::size_t pos = ref_payload.size ();
	  ref_payload.resize (pos + ref_entry_size);
	  memcpy (ref_payload.data () + pos, &ref.head_oid, sizeof (OID));
	  memcpy (ref_payload.data () + pos + sizeof (OID), &ref.identity_stamp, sizeof (LOG_LSA));
	  memcpy (ref_payload.data () + pos + sizeof (OID) + sizeof (LOG_LSA), &inserted->log_lsa, sizeof (LOG_LSA));
	  ref_count++;
	}
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, ref_payload.size () + ref_entry_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  if (ref_count > 0)
    {
      memcpy (ref_payload.data (), &ref_count, sizeof (int));
      log_append_supplemental_info (thread_p, LOG_SUPPLEMENT_OOS_REF, (int) ref_payload.size (), ref_payload.data ());
    }

  /* a copy holds the value itself, so it is logged encrypted like the OOS file and the RVOOS_INSERT it comes from */
  TDE_ALGORITHM tde_algo = TDE_ALGORITHM_NONE;
  if (!copies.empty () && heap_get_class_tde_algorithm (thread_p, class_oid, &tde_algo) != NO_ERROR)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

  for (const heap_oos_supplemental_copy_value &copy : copies)
    {
      error_code = heap_oos_append_supplemental_copy (thread_p, copy, tde_algo);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }

  return NO_ERROR;
}

#if defined(CUBRID_UNIT_TEST_ENABLED)
int
heap_oos_test_skipped_cleanup_notifications ()
{
  return heap_Oos_test_skipped_cleanup_diagnostics.load (std::memory_order_relaxed);
}

int
heap_oos_test_last_skipped_cleanup_outcome ()
{
  return heap_Oos_test_last_skipped_cleanup_outcome.load (std::memory_order_relaxed);
}

int
heap_oos_test_last_skipped_cleanup_count ()
{
  return heap_Oos_test_last_skipped_cleanup_count.load (std::memory_order_relaxed);
}

void
heap_oos_test_reset_skipped_cleanup_diagnostics ()
{
  heap_Oos_test_skipped_cleanup_diagnostics.store (0, std::memory_order_relaxed);
  heap_Oos_test_last_skipped_cleanup_outcome.store (-1, std::memory_order_relaxed);
  heap_Oos_test_last_skipped_cleanup_count.store (0, std::memory_order_relaxed);
}
#endif

/*
 * heap_oos_next_scan () - next scan function for
 *                         'show (all) heap oos'
 *   return: NO_ERROR, or ER_code
 *   thread_p(in):
 *   cursor(in):
 *   out_values(in/out):
 *   out_cnt(in):
 *   ptr(in): 'show heap' context
 */
SCAN_CODE
heap_oos_next_scan (THREAD_ENTRY *thread_p, int cursor, DB_VALUE **out_values, int out_cnt, void *ptr)
{
  int error = NO_ERROR;
  HEAP_SHOW_SCAN_CTX *ctx = NULL;
  HFID *hfid_p = NULL;
  FILE_DESCRIPTORS fdes;
  OOS_STATS_INFO stats;
  VFID oos_vfid;
  char *classname = NULL;
  char class_oid_str[64] = { 0 };
  INT64 oos_physical_bytes = 0;
  INT64 oos_unused_bytes = 0;
  int idx = 0;

  ctx = (HEAP_SHOW_SCAN_CTX *) ptr;

  if (cursor >= ctx->hfids_count)
    {
      return S_END;
    }

  hfid_p = &ctx->hfids[cursor];

  error = file_descriptor_get (thread_p, &hfid_p->vfid, &fdes);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto cleanup;
    }

  if (OID_ISNULL (&fdes.heap.class_oid))
    {
      error = ER_HEAP_UNKNOWN_OBJECT;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 3, NULL_VOLID, NULL_PAGEID, NULL_SLOTID);
      goto cleanup;
    }

  error = heap_get_class_name (thread_p, &fdes.heap.class_oid, &classname);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR_AND_SET (error);
      goto cleanup;
    }

  if (classname == NULL)
    {
      error = ER_HEAP_UNKNOWN_OBJECT;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 3, fdes.heap.class_oid.volid, fdes.heap.class_oid.pageid,
	      fdes.heap.class_oid.slotid);
      goto cleanup;
    }

  memset (&stats, 0, sizeof (stats));
  stats.page_size = DB_PAGESIZE;
  VFID_SET_NULL (&stats.oos_vfid);

  VFID_SET_NULL (&oos_vfid);
  if (!heap_oos_find_vfid (thread_p, hfid_p, &oos_vfid, false))
    {
      ASSERT_ERROR_AND_SET (error);
      goto cleanup;
    }

  if (!VFID_ISNULL (&oos_vfid))
    {
      error = oos_get_stats_by_vfid (thread_p, oos_vfid, &stats);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto cleanup;
	}
    }

  oos_physical_bytes = (INT64) stats.num_user_pages * (INT64) stats.page_size;
  oos_unused_bytes = oos_physical_bytes - stats.recs_sumlen;
  if (oos_unused_bytes < 0)
    {
      oos_unused_bytes = 0;
    }

  error = db_make_string_copy (out_values[idx], classname);
  idx++;
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  oid_to_string (class_oid_str, sizeof (class_oid_str), &fdes.heap.class_oid);
  error = db_make_string_copy (out_values[idx], class_oid_str);
  idx++;
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  db_make_int (out_values[idx], hfid_p->vfid.volid);
  idx++;

  db_make_int (out_values[idx], hfid_p->vfid.fileid);
  idx++;

  db_make_int (out_values[idx], hfid_p->hpgid);
  idx++;

  db_make_int (out_values[idx], stats.has_oos_file);
  idx++;

  if (stats.has_oos_file)
    {
      db_make_int (out_values[idx], stats.oos_vfid.volid);
    }
  else
    {
      db_make_null (out_values[idx]);
    }
  idx++;

  if (stats.has_oos_file)
    {
      db_make_int (out_values[idx], stats.oos_vfid.fileid);
    }
  else
    {
      db_make_null (out_values[idx]);
    }
  idx++;

  db_make_int (out_values[idx], stats.num_user_pages);
  idx++;

  db_make_int (out_values[idx], stats.page_size);
  idx++;

  db_make_int (out_values[idx], stats.num_recs);
  idx++;

  db_make_bigint (out_values[idx], stats.recs_sumlen);
  idx++;

  db_make_bigint (out_values[idx], oos_physical_bytes);
  idx++;

  db_make_bigint (out_values[idx], oos_unused_bytes);
  idx++;

  assert (idx == out_cnt);

cleanup:

  if (classname != NULL)
    {
      free_and_init (classname);
    }

  return (error == NO_ERROR) ? S_SUCCESS : S_ERROR;
}

bool
heap_oos_is_read_ahead_attr (const HEAP_ATTRVALUE &val, bool eager_only)
{
  if (eager_only && !val.lazy_always_eager)
    {
      return false;
    }
  return (val.attr_type != HEAP_SHARED_ATTR && val.attr_type != HEAP_CLASS_ATTR && val.last_attrepr != NULL
	  && val.last_attrepr->is_fixed == 0 && !TP_IS_LOB_TYPE (val.last_attrepr->type));
}

static void
heap_oos_try_append_attr_vpid (const RECDES *recdes, int location, VPID *vpids_out, int max_vpids, int *count_in_out)
{
  int vot_entry = 0;
  int next_entry = 0;

  if (*count_in_out >= max_vpids)
    {
      return;
    }
  if (heap_recdes_get_var_offset_pair (recdes, location, &vot_entry, &next_entry) != NO_ERROR)
    {
      return;
    }
  if (OR_GET_VAR_OFFSET (vot_entry) == OR_GET_VAR_OFFSET (next_entry) || !OR_IS_OOS (vot_entry))
    {
      return;
    }

  oos_chain_ref oos_ref;
  DB_BIGINT oos_len = 0;
  if (heap_oos_decode_inline_ref (recdes, location, &oos_ref, &oos_len) != NO_ERROR)
    {
      /* Read-ahead is advisory; let the regular scan path report stub corruption. */
      return;
    }

  vpids_out[*count_in_out].pageid = oos_ref.head_oid.pageid;
  vpids_out[*count_in_out].volid = oos_ref.head_oid.volid;
  (*count_in_out)++;
}

static void
heap_oos_collect_record_vpids_slow (const RECDES *recdes, const HEAP_CACHE_ATTRINFO *attr_info, bool eager_only,
				    bool use_last, VPID *vpids_out, int max_vpids, int *count_in_out)
{
  for (int i = 0; i < attr_info->num_values && *count_in_out < max_vpids; i++)
    {
      const HEAP_ATTRVALUE &val = attr_info->values[i];
      if (!heap_oos_is_read_ahead_attr (val, eager_only))
	{
	  continue;
	}

      OR_ATTRIBUTE *attrepr = use_last ? val.last_attrepr : val.read_attrepr;
      if (attrepr != NULL && attrepr->is_fixed == 0)
	{
	  heap_oos_try_append_attr_vpid (recdes, attrepr->location, vpids_out, max_vpids, count_in_out);
	}
    }
}

static void
heap_oos_collect_record_vpids (RECDES *recdes, const HEAP_CACHE_ATTRINFO *attr_info, bool eager_only,
			       REPR_ID last_reprid, const int *fast_locs, int n_fast_locs, bool overflow_fast_locs,
			       VPID *vpids_out, int max_vpids, int *count_in_out)
{
  REPR_ID reprid = or_rep_id (recdes);
  if (reprid == NULL_REPRID)
    {
      return;
    }

  if (reprid == last_reprid && !overflow_fast_locs)
    {
      for (int k = 0; k < n_fast_locs && *count_in_out < max_vpids; k++)
	{
	  heap_oos_try_append_attr_vpid (recdes, fast_locs[k], vpids_out, max_vpids, count_in_out);
	}
      return;
    }

  bool use_last = (reprid == last_reprid);
  bool use_read = (!use_last && attr_info->read_classrepr != NULL && attr_info->read_classrepr->id == reprid);
  if (!use_last && !use_read)
    {
      /* Never fix catalog/repr pages from a look-ahead pass while holding a heap page latch. */
      return;
    }

  heap_oos_collect_record_vpids_slow (recdes, attr_info, eager_only, use_last, vpids_out, max_vpids, count_in_out);
}

void
heap_oos_collect_page_vpids (PAGE_PTR page_ptr, const HEAP_CACHE_ATTRINFO *attr_info, bool eager_only,
			     REPR_ID last_reprid, const int *fast_locs, int n_fast_locs, bool overflow_fast_locs,
			     VPID *vpids_out, int max_vpids, int *count_in_out)
{
  if (page_ptr == NULL || attr_info == nullptr || vpids_out == nullptr || count_in_out == nullptr || max_vpids <= 0
      || *count_in_out >= max_vpids)
    {
      return;
    }

  PGSLOTID slotid = HEAP_HEADER_AND_CHAIN_SLOTID;
  RECDES rec = RECDES_INITIALIZER;

  while (*count_in_out < max_vpids && spage_next_record (page_ptr, &slotid, &rec, PEEK) == S_SUCCESS)
    {
      if (slotid == HEAP_HEADER_AND_CHAIN_SLOTID || spage_get_record_type (page_ptr, slotid) != REC_HOME)
	{
	  continue;
	}
      if (rec.data == NULL || rec.length <= 0 || !heap_recdes_contains_oos (&rec))
	{
	  continue;
	}
      heap_oos_collect_record_vpids (&rec, attr_info, eager_only, last_reprid, fast_locs, n_fast_locs,
				     overflow_fast_locs, vpids_out, max_vpids, count_in_out);
    }
}

int
heap_oos_read_ahead_vpids (THREAD_ENTRY *thread_p, VPID *vpids, int count)
{
  if (vpids == nullptr || count <= 0)
    {
      return 0;
    }

  VPID *end = vpids + count;
  std::sort (vpids, end, [] (const VPID &a, const VPID &b)
  {
    if (a.volid != b.volid)
      {
	return a.volid < b.volid;
      }
    return a.pageid < b.pageid;
  });
  end = std::unique (vpids, end, [] (const VPID &a, const VPID &b)
  {
    return a.volid == b.volid && a.pageid == b.pageid;
  });

  int n = (int) (end - vpids);
  if (vpids[0].volid == vpids[n - 1].volid && vpids[n - 1].pageid - vpids[0].pageid == n - 1)
    {
      /* One contiguous run, or one page: the kernel's own readahead serves a run, and a hint for a single page gains
       * less than the look-ahead costs.  No hint, so the caller counts the window as idle. */
      return 0;
    }
  return pgbuf_read_ahead (thread_p, vpids, n);
}
