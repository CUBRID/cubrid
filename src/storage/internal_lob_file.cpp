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

#include "internal_lob_file.hpp"

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <vector>

#include "dbtype.h"
#include "error_manager.h"
#include "file_manager.h"
#include "heap_file.h"
#include "internal_lob_marker.h"
#include "internal_lob_stream_kind.h"
#include "internal_lob_unit.hpp"
#include "lock_manager.h"
#include "log_impl.h"
#include "memory_alloc.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "session.h"
#include "system_parameter.h"
#include "thread_manager.hpp"

#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"


static int internal_lob_make_locator_db_value_internal (DB_VALUE *value, DB_TYPE lob_type,
    const INTERNAL_LOB_LOCATOR &locator, bool adopted);

static int
internal_lob_set_generic_error (void)
{
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
  return ER_GENERIC_ERROR;
}

static int
internal_lob_set_value_gone (void)
{
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERNAL_LOB_VALUE_GONE, 0);
  return ER_INTERNAL_LOB_VALUE_GONE;
}

/*
 * internal_lob_physical_bytes () - stored byte count of a value with this logical length.
 *   CLOB: logical length is already a byte count.  BLOB: it is a bit count.
 */
int
internal_lob_physical_bytes (DB_TYPE lob_type, DB_BIGINT logical_length, DB_BIGINT &payload_bytes)
{
  if (logical_length < 0)
    {
      return internal_lob_set_generic_error ();
    }

  if (lob_type == DB_TYPE_BLOB)
    {
      if (logical_length > DB_BIGINT_MAX - 7)
	{
	  return internal_lob_set_generic_error ();
	}
      payload_bytes = (logical_length + 7) / 8;
      return NO_ERROR;
    }

  if (lob_type == DB_TYPE_CLOB)
    {
      payload_bytes = logical_length;
      return NO_ERROR;
    }

  return internal_lob_set_generic_error ();
}

/*
 * internal_lob_length_matches_stored () - a locator's logical length must agree with the chain's byte count
 *   under either LOB reading, as the chain does not record its type.  The locator token and chunk_index
 *   checks remain the primary guards against a forged OID.
 */
static bool
internal_lob_length_matches_stored (DB_BIGINT logical_length, DB_BIGINT stored_bytes)
{
  if (logical_length < 0 || stored_bytes < 0)
    {
      return false;
    }
  if (logical_length == stored_bytes)
    {
      return true;			/* CLOB reading */
    }
  return logical_length <= DB_BIGINT_MAX - 7 && (logical_length + 7) / 8 == stored_bytes;
}

static void
internal_lob_reverse_writer_clear (INTERNAL_LOB_REVERSE_WRITER &writer)
{
  if (writer.unit_buffer != NULL)
    {
      shmem_free_and_init (writer.unit_buffer);
    }

  VFID_SET_NULL (&writer.lob_vfid);
  writer.unit_capacity = 0;
  writer.chunk_payload = 0;
  writer.compress = false;
  decltype (writer.encoded) (writer.encoded.get_heap_id ()).swap (writer.encoded);
  writer.total_bytes = 0;
  writer.logical_length = 0;
  writer.expected_offset = 0;
  writer.unit_start = 0;
  writer.unit_end = 0;
  writer.unit_received = 0;
  writer.unit_index = 0;
  writer.lob_type = DB_TYPE_NULL;
  writer.chain = OOS_CHAIN_WRITER ();
  OID_SET_NULL (&writer.locator.oid);
  writer.locator.length = 0;
  writer.locator.adopted = false;
  writer.initialized = false;
  writer.finished = false;
}

/* One implementation of the locator token, shared with CAS and the client primitives so every reader
 * classifies a locator text the same way. See internal_lob_marker_locator_token (). */
static unsigned long long
internal_lob_locator_token (const INTERNAL_LOB_LOCATOR &locator, bool adopted)
{
  return internal_lob_marker_locator_token (locator.oid.volid, locator.oid.pageid, locator.oid.slotid,
	 locator.length, oos_pack_identity_stamp (locator.identity_stamp), adopted);
}

static int
internal_lob_format_locator_string (const INTERNAL_LOB_LOCATOR &locator, char *buf, size_t buf_size, bool adopted)
{
  return internal_lob_marker_format_locator (buf, buf_size, locator.oid.volid, locator.oid.pageid, locator.oid.slotid,
	 locator.length, oos_pack_identity_stamp (locator.identity_stamp), adopted,
	 locator.class_oid.volid, locator.class_oid.pageid, locator.class_oid.slotid);
}

/*
 * internal_lob_format_locator () - Format a client-facing locator text; it names the class when one is known.
 */
int
internal_lob_format_locator (const INTERNAL_LOB_LOCATOR &locator, char *buf, size_t buf_size)
{
  return internal_lob_format_locator_string (locator, buf, buf_size, false);
}

/* The LOB file of a locked class a client locator names; a class that is gone (dropped, or without a LOB file since it
 * was truncated) is reported as a vanished value. */
static int
internal_lob_find_locator_class_file (THREAD_ENTRY *thread_p, const OID &class_oid, VFID &lob_vfid)
{
  HFID hfid;
  bool found = false;
  int err;

  /* class_oid comes from a client locator and is not covered by the token; confirm it is a real class before
   * reading its heap, so a corrupted or forged OID is refused instead of faulting heap_get_class_info (). */
  if (!heap_does_exist (thread_p, oid_Root_class_oid, &class_oid))
    {
      return internal_lob_set_value_gone ();
    }

  err = heap_get_class_info (thread_p, &class_oid, &hfid, NULL, &found);
  if (err != NO_ERROR)
    {
      return err;
    }
  if (!found)
    {
      /* a class without a heap has no LOB file */
      return internal_lob_set_value_gone ();
    }
  if (!heap_oos_find_vfid_by_type (thread_p, &hfid, FILE_INTERNAL_LOB, &lob_vfid, false))
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }
  if (VFID_ISNULL (&lob_vfid))
    {
      return internal_lob_set_value_gone ();
    }
  return NO_ERROR;
}

/* The chain's head page must still be in that file: not so when the class was dropped and its OID reused, or
 * truncated, or the page was reclaimed after a delete, since the locator was issued. */
static int
internal_lob_check_head_in_file (THREAD_ENTRY *thread_p, const VFID &lob_vfid, const VPID &head_vpid)
{
  DISK_ISVALID owned = file_is_vpid_in_file (thread_p, &lob_vfid, &head_vpid);
  int err;

  if (owned == DISK_ERROR)
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }
  if (owned != DISK_VALID)
    {
      return internal_lob_set_value_gone ();
    }
  return NO_ERROR;
}

/* the locked class must still be a class whose LOB file holds the chain */
static int
internal_lob_check_locator_class (THREAD_ENTRY *thread_p, const INTERNAL_LOB_LOCATOR &locator)
{
  VFID lob_vfid;
  VPID head_vpid;
  int err = internal_lob_find_locator_class_file (thread_p, locator.class_oid, lob_vfid);

  if (err != NO_ERROR)
    {
      return err;
    }
  VPID_GET_FROM_OID (&head_vpid, &locator.oid);
  return internal_lob_check_head_in_file (thread_p, lob_vfid, head_vpid);
}

/*
 * internal_lob_lock_locator_class () - IS-lock a client-supplied locator's class until the transaction ends.
 *   The SELECT that issued the locator may have committed and released its own lock (autocommit), so without this
 *   a DROP/TRUNCATE could free the chain under the reader.  A chain no longer in that class's file is refused.
 */
int
internal_lob_lock_locator_class (THREAD_ENTRY *thread_p, const INTERNAL_LOB_LOCATOR &locator)
{
  int err;

  if (OID_ISNULL (&locator.oid))
    {
      /* an empty LOB has no chain */
      return NO_ERROR;
    }
  if (OID_ISNULL (&locator.class_oid))
    {
      return internal_lob_set_generic_error ();
    }

  if (lock_object (thread_p, &locator.class_oid, oid_Root_class_oid, IS_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }

  err = internal_lob_check_locator_class (thread_p, locator);
  if (err != NO_ERROR)
    {
      internal_lob_unlock_locator_class (thread_p, locator);
    }
  return err;
}

/*
 * internal_lob_unlock_locator_class () - Drop the IS lock one internal_lob_lock_locator_class () call took; a lock
 *   the transaction held before stays.  A failed stream open has no statement end to release it.
 */
void
internal_lob_unlock_locator_class (THREAD_ENTRY *thread_p, const INTERNAL_LOB_LOCATOR &locator)
{
  if (OID_ISNULL (&locator.oid) || OID_ISNULL (&locator.class_oid))
    {
      return;
    }
  lock_unlock_object_donot_move_to_non2pl (thread_p, &locator.class_oid, oid_Root_class_oid, IS_LOCK);
}

/*
 * internal_lob_lock_class_for_write () - IX-lock the class a direct DML slot writes into, until the transaction ends.
 *   The slot writes its chain before the statement runs; the lock the statement would take is taken here instead, so
 *   no DDL can drop the class's LOB file under the writer.  The OID comes from the client and must name a class.
 */
int
internal_lob_lock_class_for_write (THREAD_ENTRY *thread_p, const OID &class_oid)
{
  int err;

  if (OID_ISNULL (&class_oid))
    {
      return internal_lob_set_generic_error ();
    }
  if (lock_object (thread_p, &class_oid, oid_Root_class_oid, IX_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }
  if (!heap_does_exist (thread_p, oid_Root_class_oid, &class_oid))
    {
      internal_lob_unlock_class_for_write (thread_p, class_oid);
      return internal_lob_set_generic_error ();
    }
  return NO_ERROR;
}

/* Drop the IX lock one internal_lob_lock_class_for_write () call took; a lock the transaction held before stays. */
void
internal_lob_unlock_class_for_write (THREAD_ENTRY *thread_p, const OID &class_oid)
{
  if (OID_ISNULL (&class_oid))
    {
      return;
    }
  lock_unlock_object_donot_move_to_non2pl (thread_p, &class_oid, oid_Root_class_oid, IX_LOCK);
}

int
internal_lob_create_file (THREAD_ENTRY *thread_p, const HFID &heap_hfid, const OID &class_oid, VFID &lob_vfid)
{
  return oos_create_file_with_type (thread_p, FILE_INTERNAL_LOB, heap_hfid, class_oid, lob_vfid);
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
int
internal_lob_create_file (THREAD_ENTRY *thread_p, VFID &lob_vfid)
{
  const HFID test_owner_hfid = { { 1, 1 }, 1 };
  const OID test_owner_class_oid = { 1, 1, 1 };

  return internal_lob_create_file (thread_p, test_owner_hfid, test_owner_class_oid, lob_vfid);
}
#endif /* CUBRID_UNIT_TEST_ENABLED */

int
internal_lob_remove_file (THREAD_ENTRY *thread_p, const VFID &lob_vfid)
{
  return oos_remove_file (thread_p, lob_vfid);
}

static int
internal_lob_reverse_allocate_unit (INTERNAL_LOB_REVERSE_WRITER &writer)
{
  DB_BIGINT payload_size;

  payload_size = writer.unit_end - writer.unit_start;
  if (payload_size <= 0 || payload_size > (DB_BIGINT) writer.unit_capacity)
    {
      return internal_lob_set_generic_error ();
    }

  if (writer.unit_buffer != NULL)
    {
      return NO_ERROR;
    }

  /* The first unit is the tail, a full one unless the value is shorter, so the buffers sized for it serve every
   * unit until the head is written.
   * Not db_private_alloc (request-thread scoped): the writer survives across STREAM_SEND_DATA requests and a
   * later request may free this buffer on another thread. */
  writer.unit_buffer = (char *) shmem_alloc_unlimited (SHMEM_ID_FILE_IO, (std::size_t) payload_size);
  if (writer.unit_buffer == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (std::size_t) payload_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  try
    {
      writer.encoded.resize ((std::size_t) INTERNAL_LOB_UNIT_HEADER_SIZE
			     + (std::size_t) cubcompress::bound<cubcompress::LZ4> ((int) payload_size));
    }
  catch (std::bad_alloc &)
    {
      shmem_free_and_init (writer.unit_buffer);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (std::size_t) INTERNAL_LOB_UNIT_HEADER_SIZE + (std::size_t) cubcompress::bound<cubcompress::LZ4> ((int) payload_size));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  return NO_ERROR;
}

/* The chain reference a locator names: its head chunk OID and the identity stamp that chunk was written with. */
static oos_chain_ref
internal_lob_chain_ref (const INTERNAL_LOB_LOCATOR &locator)
{
  return oos_chain_ref { locator.oid, locator.identity_stamp };
}

/* True when a head chunk header carries the locator's identity stamp (a reused slot carries another one).  Stamps of
 * one slot can repeat only under SA loaddb --no-logging, the documented OOS limitation (oos_file.cpp). */
static bool
internal_lob_head_matches (const OOS_RECORD_HEADER &header, const INTERNAL_LOB_LOCATOR &locator)
{
  return header.chunk_index == 0 && LSA_EQ (&header.identity_stamp, &locator.identity_stamp);
}

/* Inserts the next chunk of the chain (tail-first); the chain head becomes the value's locator. */
static int
internal_lob_reverse_insert_chunk (THREAD_ENTRY *thread_p, INTERNAL_LOB_REVERSE_WRITER &writer, char *data, int size)
{
  const bool was_head = oos_chain_insert_is_head_next (writer.chain);
  OID current_oid;
  LOG_LSA current_identity_stamp = NULL_LSA;
  int error;

  error = oos_chain_insert_next (thread_p, writer.chain, oos_buffer (data, (std::size_t) size), current_oid,
				 &current_identity_stamp);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (was_head)
    {
      writer.locator.oid = current_oid;
      writer.locator.identity_stamp = current_identity_stamp;
      writer.locator.length = writer.logical_length;
      writer.locator.adopted = false;
      writer.finished = true;
    }
  return NO_ERROR;
}

/*
 * internal_lob_reverse_flush_unit () - store the buffered unit (internal_lob_unit.hpp) as its chunks.
 *   Chunks are produced tail-first, so the chain writer already knows the OID each one links to: the unit's stored
 *   bytes from the last chunk, numbered from the unit's first index on.  The last chunk of the head unit is the
 *   chain head and its OID becomes the value's locator.
 */
static int
internal_lob_reverse_flush_unit (THREAD_ENTRY *thread_p, INTERNAL_LOB_REVERSE_WRITER &writer)
{
  const DB_BIGINT plain_length = writer.unit_end - writer.unit_start;
  const bool is_head = writer.unit_start == 0;
  char *encoded = writer.encoded.data ();
  internal_lob_unit_header header;
  int encoded_length;
  int chunks;
  int error = NO_ERROR;

  if (writer.unit_buffer == NULL || plain_length <= 0 || writer.unit_received != plain_length)
    {
      return internal_lob_set_generic_error ();
    }

  header.plain_length = (int) plain_length;
  header.stored_length = 0;
  if (writer.compress)
    {
      /* the output room is the bound of the unit, so this fails only on a broken input */
      header.stored_length =
	      cubcompress::compress<cubcompress::LZ4> (writer.unit_buffer, header.plain_length,
		  encoded + INTERNAL_LOB_UNIT_HEADER_SIZE,
		  (int) writer.encoded.size () - INTERNAL_LOB_UNIT_HEADER_SIZE);
      if (header.stored_length <= 0)
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
    }
  header.compressed = header.stored_length > 0 && header.stored_length < header.plain_length;
  if (!header.compressed)
    {
      memcpy (encoded + INTERNAL_LOB_UNIT_HEADER_SIZE, writer.unit_buffer, (std::size_t) header.plain_length);
      header.stored_length = header.plain_length;
    }
  encoded_length = INTERNAL_LOB_UNIT_HEADER_SIZE + header.stored_length;
  chunks = (encoded_length + writer.chunk_payload - 1) / writer.chunk_payload;
  internal_lob_unit_put_header (encoded, header);

  /* the indexes a compressed unit does not need stay unused (internal_lob_unit.hpp) */
  error = oos_chain_insert_skip_to (writer.chain, writer.unit_index * INTERNAL_LOB_UNIT_CHUNKS + chunks - 1);
  for (int c = chunks - 1; c >= 0 && error == NO_ERROR; c--)
    {
      const int start = c * writer.chunk_payload;

      error = internal_lob_reverse_insert_chunk (thread_p, writer, encoded + start,
	      MIN (writer.chunk_payload, encoded_length - start));
    }
  if (error != NO_ERROR)
    {
      return error;
    }
  writer.unit_received = 0;

  /* the chain head is the last chunk of the head unit, and only of it */
  if (writer.finished != is_head)
    {
      return internal_lob_set_generic_error ();
    }
  if (is_head)
    {
      shmem_free_and_init (writer.unit_buffer);
      decltype (writer.encoded) (writer.encoded.get_heap_id ()).swap (writer.encoded);
      return NO_ERROR;
    }

  writer.unit_end = writer.unit_start;
  writer.unit_start = writer.unit_end > (DB_BIGINT) writer.unit_capacity
		      ? writer.unit_end - (DB_BIGINT) writer.unit_capacity : 0;
  writer.unit_index--;
  return NO_ERROR;
}

int
internal_lob_reverse_insert_begin (THREAD_ENTRY *thread_p, const VFID &lob_vfid, DB_TYPE lob_type,
				   DB_BIGINT total_bytes, DB_BIGINT logical_length,
				   INTERNAL_LOB_REVERSE_WRITER &writer)
{
  DB_BIGINT expected_bytes;
  DB_BIGINT unit_count;
  int chunk_payload;
  int error;

  (void) thread_p;
  internal_lob_reverse_writer_clear (writer);

  if (VFID_ISNULL (&lob_vfid) || total_bytes < 0 || total_bytes > DB_MAX_INTERNAL_LOB_LENGTH
      || logical_length < 0)
    {
      return internal_lob_set_generic_error ();
    }

  error = internal_lob_physical_bytes (lob_type, logical_length, expected_bytes);
  if (error != NO_ERROR || expected_bytes != total_bytes)
    {
      return error != NO_ERROR ? error : internal_lob_set_generic_error ();
    }

  chunk_payload = oos_chain_max_chunk_payload ();
  if (chunk_payload <= INTERNAL_LOB_UNIT_HEADER_SIZE)
    {
      return internal_lob_set_generic_error ();
    }

  /* An empty value still occupies one chunk: the heap record must point at a non-null OID. */
  unit_count = total_bytes == 0 ? 0 : internal_lob_unit_count (total_bytes, chunk_payload);
  if (unit_count > (DB_BIGINT) (INT_MAX / INTERNAL_LOB_UNIT_CHUNKS))
    {
      return internal_lob_set_generic_error ();
    }

  writer.lob_vfid = lob_vfid;
  writer.unit_capacity = internal_lob_unit_span (chunk_payload);
  writer.chunk_payload = chunk_payload;
  writer.compress = prm_get_bool_value (PRM_ID_ENABLE_STRING_COMPRESSION);
  writer.total_bytes = total_bytes;
  writer.logical_length = logical_length;
  writer.expected_offset = total_bytes;
  writer.unit_end = total_bytes;
  writer.unit_start = total_bytes > (DB_BIGINT) writer.unit_capacity
		      ? total_bytes - (DB_BIGINT) writer.unit_capacity : 0;
  writer.unit_index = (int) unit_count - 1;
  writer.lob_type = lob_type;
  oos_chain_insert_begin (lob_vfid, total_bytes, total_bytes == 0 ? 1 : (int) unit_count * INTERNAL_LOB_UNIT_CHUNKS,
			  writer.chain);
  OID_SET_NULL (&writer.locator.oid);
  writer.locator.length = logical_length;
  writer.locator.adopted = false;
  writer.initialized = true;
  return NO_ERROR;
}

int
internal_lob_reverse_insert_append (THREAD_ENTRY *thread_p, INTERNAL_LOB_REVERSE_WRITER &writer,
				    DB_BIGINT offset, oos_buffer chunk)
{
  DB_BIGINT range_end;
  int error;

  if (!writer.initialized || writer.finished || writer.total_bytes == 0 || chunk.data () == NULL
      || chunk.size () == 0 || chunk.size () > (std::size_t) DB_BIGINT_MAX
      || offset < 0 || offset > DB_BIGINT_MAX - (DB_BIGINT) chunk.size ())
    {
      return internal_lob_set_generic_error ();
    }

  range_end = offset + (DB_BIGINT) chunk.size ();
  if (range_end != writer.expected_offset)
    {
      return internal_lob_set_generic_error ();
    }

  while (range_end > offset)
    {
      DB_BIGINT piece_start;
      DB_BIGINT piece_size;
      DB_BIGINT payload_offset;
      DB_BIGINT source_offset;

      if (writer.unit_end <= writer.unit_start || range_end > writer.unit_end
	  || range_end <= writer.unit_start)
	{
	  return internal_lob_set_generic_error ();
	}

      error = internal_lob_reverse_allocate_unit (writer);
      if (error != NO_ERROR)
	{
	  return error;
	}

      piece_start = offset > writer.unit_start ? offset : writer.unit_start;
      piece_size = range_end - piece_start;
      payload_offset = piece_start - writer.unit_start;
      source_offset = piece_start - offset;

      memcpy (writer.unit_buffer + (std::size_t) payload_offset,
	      chunk.data () + (std::size_t) source_offset, (std::size_t) piece_size);
      writer.unit_received += piece_size;
      range_end = piece_start;

      if (range_end == writer.unit_start)
	{
	  error = internal_lob_reverse_flush_unit (thread_p, writer);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
    }

  writer.expected_offset = offset;
  return NO_ERROR;
}

int
internal_lob_reverse_insert_end (THREAD_ENTRY *thread_p, INTERNAL_LOB_REVERSE_WRITER &writer,
				 INTERNAL_LOB_LOCATOR &locator)
{
  if (!writer.initialized || writer.expected_offset != 0)
    {
      return internal_lob_set_generic_error ();
    }

  if (writer.total_bytes == 0 && !writer.finished)
    {
      OID head_oid;
      LOG_LSA head_identity_stamp = NULL_LSA;
      int error;

      /* Empty value: a single header-only chunk, so the heap record still points at a real OID. */
      error = oos_chain_insert_next (thread_p, writer.chain, oos_buffer (NULL, 0), head_oid, &head_identity_stamp);
      if (error != NO_ERROR)
	{
	  return error;
	}
      writer.locator.oid = head_oid;
      writer.locator.identity_stamp = head_identity_stamp;
      writer.locator.length = writer.logical_length;
      writer.locator.adopted = false;
      writer.finished = true;
    }

  if (!writer.finished || OID_ISNULL (&writer.locator.oid) || writer.unit_buffer != NULL
      || !oos_chain_insert_done (writer.chain))
    {
      return internal_lob_set_generic_error ();
    }

  locator = writer.locator;
  return NO_ERROR;
}

void
internal_lob_reverse_insert_abort (INTERNAL_LOB_REVERSE_WRITER &writer)
{
  internal_lob_reverse_writer_clear (writer);
}

/*
 * internal_lob_clone () - copy a value's chain into another heap's internal LOB file (a locator of one class
 *   stored into another: the target class must own its own copy).
 *
 *   The chain is written tail-first but the source walks head-first, so pass 1 records each chunk's OID and index
 *   (headers only) and pass 2 re-reads the chunks in reverse into the OOS chain writer, one chunk in memory.
 *   The chunks are copied as stored, with their indexes: their units (internal_lob_unit.hpp) are not decoded.
 */
int
internal_lob_clone (THREAD_ENTRY *thread_p, const VFID &target_lob_vfid, DB_TYPE lob_type,
		    const INTERNAL_LOB_LOCATOR &source_locator, INTERNAL_LOB_LOCATOR &target_locator)
{
  cubmem::vector<oos_chain_ref> chunks (cubmem::req_heap_id (
      SHMEM_ID_FILE_MGR));	/* each chunk's OID and its own identity stamp */
  cubmem::vector<int> chunk_indexes (cubmem::req_heap_id (SHMEM_ID_FILE_MGR));	/* and its chunk_index */
  DB_BIGINT expected_payload_bytes;
  DB_BIGINT index_count;
  OOS_CHAIN_WRITER chain;
  OID source_oid;
  OID target_next_oid;
  LOG_LSA target_identity_stamp = NULL_LSA;
  LOG_LSA next_chunk_stamp = NULL_LSA;	/* the stamp the link of the chunk before names */
  char *payload = NULL;
  int chunk_capacity;
  int error;

  OID_SET_NULL (&target_locator.oid);
  LSA_SET_NULL (&target_locator.identity_stamp);
  target_locator.length = 0;
  target_locator.adopted = false;

  if (thread_p == NULL || VFID_ISNULL (&target_lob_vfid) || source_locator.length < 0
      || (lob_type != DB_TYPE_BLOB && lob_type != DB_TYPE_CLOB))
    {
      return internal_lob_set_generic_error ();
    }

  error = internal_lob_physical_bytes (lob_type, source_locator.length, expected_payload_bytes);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (OID_ISNULL (&source_locator.oid))
    {
      INTERNAL_LOB_REVERSE_WRITER empty_writer;

      if (expected_payload_bytes != 0)
	{
	  return internal_lob_set_generic_error ();
	}
      error = internal_lob_reverse_insert_begin (thread_p, target_lob_vfid, lob_type, 0, source_locator.length,
	      empty_writer);
      if (error != NO_ERROR)
	{
	  return error;
	}
      return internal_lob_reverse_insert_end (thread_p, empty_writer, target_locator);
    }

  chunk_capacity = oos_chain_max_chunk_payload ();
  if (chunk_capacity <= INTERNAL_LOB_UNIT_HEADER_SIZE)
    {
      return internal_lob_set_generic_error ();
    }
  /* The value's length gives its chain's chunk indexes: they grow from the head and stay below index_count, which
   * caps the walk, and the tail is in the last unit. */
  index_count = expected_payload_bytes <= 0 ? 1
		: internal_lob_unit_count (expected_payload_bytes, chunk_capacity) * INTERNAL_LOB_UNIT_CHUNKS;
  if (index_count > (DB_BIGINT) INT_MAX)
    {
      return internal_lob_set_generic_error ();
    }

  /* Pass 1: walk the source chain, headers only, recording each chunk's OID and index in chain order. */
  source_oid = source_locator.oid;
  while (!OID_ISNULL (&source_oid))
    {
      OOS_RECORD_HEADER header;
      int payload_len = 0;
      const bool at_head = chunks.empty ();

      if ((DB_BIGINT) chunks.size () >= index_count)
	{
	  return internal_lob_set_generic_error ();
	}

      error = oos_chain_read_chunk (thread_p, source_oid, oos_buffer (NULL, 0), payload_len, header);
      if (error == NO_ERROR && at_head && !internal_lob_head_matches (header, source_locator))
	{
	  return internal_lob_set_value_gone ();
	}
      if (error == NO_ERROR && !at_head)
	{
	  /* the chunk read is this chain's only if it carries the stamp the link before it names (CBRD-27981) and the
	   * one before still links to it (a reused slot otherwise) */
	  if (!LSA_EQ (&header.identity_stamp, &next_chunk_stamp))
	    {
	      return internal_lob_set_value_gone ();
	    }
	  error = oos_chain_check_link (thread_p, chunks.back ().head_oid, chunks.back ().identity_stamp, source_oid);
	}
      if (error == ER_HEAP_OOS_CORRUPTED_RECORD)
	{
	  return internal_lob_set_value_gone ();
	}
      if (error != NO_ERROR)
	{
	  return error;
	}
      if ((!at_head && header.chunk_index <= chunk_indexes.back ()) || (DB_BIGINT) header.chunk_index >= index_count
	  || payload_len < 0 || payload_len > chunk_capacity || (payload_len == 0 && !at_head))
	{
	  return internal_lob_set_generic_error ();
	}
      if (at_head && header.total_data_length != expected_payload_bytes)
	{
	  return internal_lob_set_generic_error ();
	}

      try
	{
	  chunks.push_back (oos_chain_ref { source_oid, header.identity_stamp });
	  chunk_indexes.push_back (header.chunk_index);
	}
      catch (std::bad_alloc &)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (oos_chain_ref));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      source_oid = header.next_chunk_oid;
      next_chunk_stamp = header.next_chunk_stamp;
    }

  if (chunks.empty () || (DB_BIGINT) chunk_indexes.back () < index_count - INTERNAL_LOB_UNIT_CHUNKS)
    {
      /* a chain that ends before its last unit */
      return internal_lob_set_generic_error ();
    }

#if defined (SERVER_MODE)
  payload = (char *) db_private_alloc (thread_p, (std::size_t) chunk_capacity);
#else
  payload = (char *) malloc ((std::size_t) chunk_capacity);
#endif
  if (payload == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (std::size_t) chunk_capacity);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* Pass 2: re-read the chunks tail-first and rebuild the chain in the target file. */
  oos_chain_insert_begin (target_lob_vfid, expected_payload_bytes, (int) index_count, chain);
  OID_SET_NULL (&target_next_oid);
  for (std::size_t reverse_index = chunks.size (); reverse_index > 0; reverse_index--)
    {
      const std::size_t index = reverse_index - 1;
      OOS_RECORD_HEADER header;
      OID target_current_oid;
      int payload_len = 0;

      error = oos_chain_read_chunk (thread_p, chunks[index].head_oid,
				    oos_buffer (payload, (std::size_t) chunk_capacity), payload_len, header);
      if (error != NO_ERROR || !LSA_EQ (&header.identity_stamp, &chunks[index].identity_stamp))
	{
	  /* a chunk pass 1 proved is the same one only while it carries the same stamp */
#if defined (SERVER_MODE)
	  db_private_free_and_init (thread_p, payload);
#else
	  free_and_init (payload);
#endif
	  return (error == NO_ERROR || error == ER_HEAP_OOS_CORRUPTED_RECORD) ? internal_lob_set_value_gone () : error;
	}
      if (header.chunk_index != chunk_indexes[index] || payload_len < 0 || payload_len > chunk_capacity)
	{
#if defined (SERVER_MODE)
	  db_private_free_and_init (thread_p, payload);
#else
	  free_and_init (payload);
#endif
	  return internal_lob_set_generic_error ();
	}

      error = oos_chain_insert_skip_to (chain, header.chunk_index);
      if (error != NO_ERROR)
	{
#if defined (SERVER_MODE)
	  db_private_free_and_init (thread_p, payload);
#else
	  free_and_init (payload);
#endif
	  return error;
	}
      error = oos_chain_insert_next (thread_p, chain, oos_buffer (payload_len > 0 ? payload : NULL,
				     (std::size_t) payload_len), target_current_oid, &target_identity_stamp);
      if (error != NO_ERROR)
	{
#if defined (SERVER_MODE)
	  db_private_free_and_init (thread_p, payload);
#else
	  free_and_init (payload);
#endif
	  return error;
	}
      target_next_oid = target_current_oid;
    }

#if defined (SERVER_MODE)
  db_private_free_and_init (thread_p, payload);
#else
  free_and_init (payload);
#endif

  if (!oos_chain_insert_done (chain))
    {
      return internal_lob_set_generic_error ();
    }

  target_locator.oid = target_next_oid;
  target_locator.identity_stamp = target_identity_stamp;
  target_locator.length = source_locator.length;
  target_locator.adopted = false;
  return NO_ERROR;
}

int
internal_lob_read (THREAD_ENTRY *thread_p, const INTERNAL_LOB_LOCATOR &locator, oos_buffer dest)
{
  INTERNAL_LOB_READER reader;
  std::size_t total_read = 0;
  int err;

  err = internal_lob_read_open (thread_p, locator, reader);
  if (err != NO_ERROR)
    {
      return err;
    }

  if (reader.total_bytes != (DB_BIGINT) dest.size ())
    {
      return internal_lob_set_generic_error ();
    }

  while (total_read < dest.size ())
    {
      int nread = 0;
      err = internal_lob_read_pull (thread_p, reader, dest.subspan (total_read), nread);
      if (err != NO_ERROR)
	{
	  return err;
	}
      if (nread <= 0)
	{
	  return internal_lob_set_generic_error ();
	}
      total_read += (std::size_t) nread;
    }

  return NO_ERROR;
}

/* one value of internal_lob_read_small_values (): its bytes go to dest; size stays -1 when it is not given */
static int
internal_lob_read_small_value (THREAD_ENTRY *thread_p, const INTERNAL_LOB_LOCATOR &locator, oos_buffer dest, int &size)
{
  INTERNAL_LOB_READER reader;
  int nread = 0;
  int err = internal_lob_read_open (thread_p, locator, reader);

  if (err != NO_ERROR)
    {
      return err;
    }
  if (reader.total_bytes > INTERNAL_LOB_NO_STREAM_MAX || reader.total_bytes > (DB_BIGINT) dest.size ())
    {
      return NO_ERROR;
    }
  if (reader.total_bytes > 0)
    {
      err = internal_lob_read_pull (thread_p, reader, dest.subspan (0, (std::size_t) reader.total_bytes), nread);
      if (err != NO_ERROR)
	{
	  return err;
	}
      if (nread != (int) reader.total_bytes)
	{
	  return internal_lob_set_generic_error ();
	}
    }
  size = nread;
  return NO_ERROR;
}

/* an error that ends the whole request; any other is the value's own, and its stream read reports it */
static bool
internal_lob_read_error_ends_request (int err)
{
  return err == ER_INTERRUPTED || err == ER_LK_UNILATERALLY_ABORTED || err == ER_OUT_OF_VIRTUAL_MEMORY;
}

/*
 * internal_lob_read_small_values_bytes () - What the values of internal_lob_read_small_values () take at most:
 *   the locators' lengths, each up to INTERNAL_LOB_NO_STREAM_MAX, and INTERNAL_LOB_READ_MAX_BYTES in all.
 *   A BLOB's length is in bits, so it is more than its bytes.
 */
int
internal_lob_read_small_values_bytes (int count, const char *const *texts, const int *text_sizes)
{
  DB_BIGINT total = 0;

  for (int i = 0; i < count && total < INTERNAL_LOB_READ_MAX_BYTES; i++)
    {
      INTERNAL_LOB_LOCATOR locator;

      if (internal_lob_parse_locator_string (texts[i], text_sizes[i], &locator) && locator.length > 0)
	{
	  total += MIN (locator.length, (DB_BIGINT) INTERNAL_LOB_NO_STREAM_MAX);
	}
    }
  return (int) MIN (total, (DB_BIGINT) INTERNAL_LOB_READ_MAX_BYTES);
}

/*
 * internal_lob_read_small_values () - Read the values client locators name, whole and without a stream.
 *   return: NO_ERROR, or the error that stopped the request
 *   count(in), texts(in), text_sizes(in): the locator texts
 *   contents(out), contents_size(in): the bytes of the values given, one after the other
 *   sizes(out): the bytes of each value, or -1 for one not given: gone, too big, past contents_size, of a class
 *               locked by another transaction, or that failed.  The client reads that one with a stream, which waits
 *               for the lock or reports why the value cannot be read.
 *
 * The class of a value given stays IS-locked until the transaction ends, as after a stream open.  The lock is not
 * waited for: the application reads one value, and the others of the request may be of other tables.
 */
int
internal_lob_read_small_values (THREAD_ENTRY *thread_p, int count, const char *const *texts, const int *text_sizes,
				char *contents, int contents_size, int *sizes)
{
  INTERNAL_LOB_LOCATOR locked;	/* names the class locked last; no class when locked.oid is null */
  bool locked_given = false;	/* a value of that class was given: its lock stays */
  VFID lob_vfid = VFID_INITIALIZER;
  VPID checked_vpid = VPID_INITIALIZER;
  int used = 0;
  int err = NO_ERROR;

  OID_SET_NULL (&locked.oid);
  OID_SET_NULL (&locked.class_oid);

  /* without a snapshot vacuum can reclaim a chain while it is read */
  if (logtb_get_mvcc_snapshot (thread_p) == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }

  for (int i = 0; i < count; i++)
    {
      INTERNAL_LOB_LOCATOR locator;
      VPID head_vpid;
      int granted;

      sizes[i] = -1;
      if (!internal_lob_parse_locator_string (texts[i], text_sizes[i], &locator) || locator.adopted)
	{
	  continue;
	}
      if (!OID_ISNULL (&locator.oid))
	{
	  if (OID_ISNULL (&locator.class_oid))
	    {
	      continue;
	    }
	  if (OID_ISNULL (&locked.oid) || !OID_EQ (&locked.class_oid, &locator.class_oid))
	    {
	      if (!locked_given)
		{
		  internal_lob_unlock_locator_class (thread_p, locked);
		}
	      OID_SET_NULL (&locked.oid);
	      locked_given = false;
	      VPID_SET_NULL (&checked_vpid);
	      granted = lock_object (thread_p, &locator.class_oid, oid_Root_class_oid, IS_LOCK, LK_COND_LOCK);
	      if (granted == LK_NOTGRANTED_DUE_TIMEOUT || granted == LK_NOTGRANTED)
		{
		  continue;
		}
	      if (granted != LK_GRANTED)
		{
		  ASSERT_ERROR_AND_SET (err);
		  break;
		}
	      locked = locator;
	      err = internal_lob_find_locator_class_file (thread_p, locator.class_oid, lob_vfid);
	      if (err != NO_ERROR)
		{
		  /* none of the class's values is given */
		  VFID_SET_NULL (&lob_vfid);
		}
	    }
	  if (err == NO_ERROR && VFID_ISNULL (&lob_vfid))
	    {
	      /* the class was found gone for an earlier value */
	      continue;
	    }
	  VPID_GET_FROM_OID (&head_vpid, &locator.oid);
	  if (err == NO_ERROR && !VPID_EQ (&checked_vpid, &head_vpid))
	    {
	      err = internal_lob_check_head_in_file (thread_p, lob_vfid, head_vpid);
	      if (err == NO_ERROR)
		{
		  checked_vpid = head_vpid;
		}
	    }
	}

      if (err == NO_ERROR)
	{
	  err = internal_lob_read_small_value (thread_p, locator,
					       oos_buffer (contents + used, (std::size_t) (contents_size - used)), sizes[i]);
	}
      if (err != NO_ERROR)
	{
	  if (internal_lob_read_error_ends_request (err))
	    {
	      break;
	    }
	  er_clear ();
	  err = NO_ERROR;
	  sizes[i] = -1;
	}
      if (sizes[i] >= 0 && !OID_ISNULL (&locator.oid))
	{
	  locked_given = true;
	}
      if (sizes[i] > 0)
	{
	  used += sizes[i];
	}
    }

  if (!locked_given)
    {
      internal_lob_unlock_locator_class (thread_p, locked);
    }
  return err;
}

/*
 * internal_lob_read_skip () - Advance an open reader by count bytes.
 *
 * The chain is a linked list of chunks, so moving forward means pulling them; what this avoids is carrying
 * those bytes any further than the buffer they land in.
 */
int
internal_lob_read_skip (THREAD_ENTRY *thread_p, INTERNAL_LOB_READER &reader, DB_BIGINT count)
{
  /* walks the chunk headers before the offset without copying their payload; the chain has no offset index */
  while (count > 0)
    {
      int skipped = 0;
      int skip_size = (count > (DB_BIGINT) INT_MAX) ? INT_MAX : (int) count;
      int err = internal_lob_read_pull (thread_p, reader, oos_buffer (NULL, (std::size_t) skip_size), skipped);

      if (err != NO_ERROR)
	{
	  return err;
	}
      if (skipped <= 0)
	{
	  return internal_lob_set_generic_error ();
	}
      count -= (DB_BIGINT) skipped;
    }

  return NO_ERROR;
}

int
internal_lob_read_open (THREAD_ENTRY *thread_p, const INTERNAL_LOB_LOCATOR &locator, INTERNAL_LOB_READER &reader)
{
  oos_chain_ref ref;
  OOS_RECORD_HEADER header;
  DB_BIGINT unit_plain_size;
  int payload_len = 0;
  int err;

  reader = INTERNAL_LOB_READER ();
  reader.logical_length = locator.length;

  if (locator.length < 0)
    {
      return internal_lob_set_generic_error ();
    }

  if (locator.length == 0 && OID_ISNULL (&locator.oid))
    {
      return NO_ERROR;
    }

  if (OID_ISNULL (&locator.oid))
    {
      return internal_lob_set_generic_error ();
    }

  /* The head chunk header holds the stored byte count and the identity stamp.  A head that is gone (row deleted and
   * vacuumed), that carries another stamp (slot reused by another value) or whose length disagrees with the locator
   * is reported as a vanished value, never read as another one. */
  err = oos_chain_read_chunk (thread_p, locator.oid, oos_buffer (NULL, 0), payload_len, header);
  if (err == ER_HEAP_OOS_CORRUPTED_RECORD
      || (err == NO_ERROR && (!internal_lob_head_matches (header, locator)
			      || !internal_lob_length_matches_stored (locator.length, header.total_data_length))))
    {
      return internal_lob_set_value_gone ();
    }
  if (err != NO_ERROR)
    {
      return err;
    }

  ref = internal_lob_chain_ref (locator);
  err = oos_read_open (thread_p, ref, reader.oos_reader);
  if (err != NO_ERROR)
    {
      return err;
    }

  reader.total_bytes = (DB_BIGINT) header.total_data_length;
  /* a unit is decoded here unless it goes straight into the caller's buffer */
  unit_plain_size = MIN (reader.total_bytes, (DB_BIGINT) internal_lob_unit_span (oos_chain_max_chunk_payload ()));
  try
    {
      reader.unit_plain.resize ((std::size_t) unit_plain_size);
    }
  catch (std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (std::size_t) unit_plain_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  reader.opened = true;
  return NO_ERROR;
}

/* Pulls exactly size bytes of the chain's payload into dest; a NULL dest skips them. */
static int
internal_lob_read_payload (THREAD_ENTRY *thread_p, INTERNAL_LOB_READER &reader, char *dest, int size)
{
  int done = 0;

  while (done < size)
    {
      int pulled = 0;
      int err = oos_read_pull (thread_p, reader.oos_reader,
			       oos_buffer (dest == NULL ? NULL : dest + done, (std::size_t) (size - done)), pulled);

      /* A value deleted before the open can be reclaimed while it is read: a chunk is gone, taken by another value,
       * or the chain ends early.  Report that as the vanished value it is. */
      if (err == ER_SP_UNKNOWN_SLOTID || err == ER_HEAP_OOS_CORRUPTED_RECORD || (err == NO_ERROR && pulled <= 0))
	{
	  return internal_lob_set_value_gone ();
	}
      if (err != NO_ERROR)
	{
	  return err;
	}
      if (pulled > size - done)
	{
	  return internal_lob_set_generic_error ();
	}
      done += pulled;
    }
  return NO_ERROR;
}

/*
 * internal_lob_read_next_unit () - read the next unit of the chain.
 *   skip_limit(in): >= 0 when skipping: a unit whose plain bytes all fit in it is passed over without being decoded
 *   direct(in): when not NULL, room for direct_room bytes: a unit stored as its plain bytes that fits is read there
 *   consumed(out): the plain length of a unit passed over or read into direct; 0 when the unit is in unit_plain
 */
static int
internal_lob_read_next_unit (THREAD_ENTRY *thread_p, INTERNAL_LOB_READER &reader, DB_BIGINT skip_limit,
			     char *direct, std::size_t direct_room, int &consumed)
{
  char header_bytes[INTERNAL_LOB_UNIT_HEADER_SIZE];
  internal_lob_unit_header header;
  int err;

  consumed = 0;
  err = internal_lob_read_payload (thread_p, reader, header_bytes, INTERNAL_LOB_UNIT_HEADER_SIZE);
  if (err != NO_ERROR)
    {
      return err;
    }
  if (!internal_lob_unit_get_header (header_bytes, MIN (reader.total_bytes - reader.total_read,
				     (DB_BIGINT) reader.unit_plain.size ()), header))
    {
      return internal_lob_set_generic_error ();
    }

  if (skip_limit >= (DB_BIGINT) header.plain_length)
    {
      err = internal_lob_read_payload (thread_p, reader, NULL, header.stored_length);
      if (err == NO_ERROR)
	{
	  consumed = header.plain_length;
	}
      return err;
    }
  if (!header.compressed && direct != NULL && (std::size_t) header.plain_length <= direct_room)
    {
      err = internal_lob_read_payload (thread_p, reader, direct, header.stored_length);
      if (err == NO_ERROR)
	{
	  consumed = header.plain_length;
	}
      return err;
    }

  if (header.compressed)
    {
      if (reader.unit_stored.size () < (std::size_t) header.stored_length)
	{
	  try
	    {
	      reader.unit_stored.resize ((std::size_t) header.stored_length);
	    }
	  catch (std::bad_alloc &)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (std::size_t) header.stored_length);
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	}
      err = internal_lob_read_payload (thread_p, reader, reader.unit_stored.data (), header.stored_length);
      if (err == NO_ERROR)
	{
	  err = internal_lob_unit_decode (header, reader.unit_stored.data (), reader.unit_plain.data ());
	}
    }
  else
    {
      err = internal_lob_read_payload (thread_p, reader, reader.unit_plain.data (), header.stored_length);
    }
  if (err != NO_ERROR)
    {
      return err;
    }

  reader.unit_length = header.plain_length;
  reader.unit_position = 0;
  return NO_ERROR;
}

int
internal_lob_read_pull (THREAD_ENTRY *thread_p, INTERNAL_LOB_READER &reader, oos_buffer dest, int &nread)
{
  /* a dest with no buffer skips: whole units are passed over without being decoded.  A unit that fits in dest and
   * is stored as its plain bytes goes straight there; any other is decoded into unit_plain and handed out from it. */
  const bool skip = dest.data () == NULL;

  nread = 0;

  if (dest.size () == 0 || reader.total_read >= reader.total_bytes)
    {
      return NO_ERROR;
    }
  if (!reader.opened)
    {
      return internal_lob_set_generic_error ();
    }

  while ((std::size_t) nread < dest.size () && nread < INT_MAX && reader.total_read < reader.total_bytes)
    {
      std::size_t room = dest.size () - (std::size_t) nread;
      int count;

      if (room > (std::size_t) (INT_MAX - nread))
	{
	  room = (std::size_t) (INT_MAX - nread);
	}
      if (reader.unit_position == reader.unit_length)
	{
	  int consumed = 0;
	  int err = internal_lob_read_next_unit (thread_p, reader, skip ? (DB_BIGINT) room : -1,
						 skip ? NULL : dest.data () + nread, room, consumed);

	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	  if (consumed > 0)
	    {
	      reader.total_read += consumed;
	      nread += consumed;
	      continue;
	    }
	}

      count = reader.unit_length - reader.unit_position;
      if ((std::size_t) count > room)
	{
	  count = (int) room;
	}
      if (!skip)
	{
	  memcpy (dest.data () + nread, reader.unit_plain.data () + reader.unit_position, (std::size_t) count);
	}
      reader.unit_position += count;
      reader.total_read += count;
      nread += count;
    }

  return NO_ERROR;
}

/*
 * xinternal_lob_upload_release - Drop the staged payload of an upload whose statement was closed.
 *   return: error code
 */
int
xinternal_lob_upload_release (THREAD_ENTRY *thread_p, INT64 token)
{
  return session_internal_lob_upload_release (thread_p, token);
}

internal_lob_temp_spool::internal_lob_temp_spool ()
  : m_size (0)
  , m_tde_algo (TDE_ALGORITHM_NONE)
{
  VFID_SET_NULL (&m_vfid);
  VPID_SET_NULL (&m_tail_vpid);
}

internal_lob_temp_spool::~internal_lob_temp_spool ()
{
  destroy (thread_get_thread_entry_info ());
}

int
internal_lob_temp_spool::append (THREAD_ENTRY *thread_p, const char *data, int size)
{
  PAGE_PTR page;
  LOG_DATA_ADDR addr = LOG_DATA_ADDR_INITIALIZER;
  int error;

  assert (size >= 0 && (data != NULL || size == 0));

  if (VFID_ISNULL (&m_vfid))
    {
      error = file_create_temp_numerable (thread_p, 1, &m_vfid);
      if (error != NO_ERROR)
	{
	  VFID_SET_NULL (&m_vfid);
	  return error;
	}
      /* the target table is not known yet, so a loaded key encrypts every spool, as a TDE table's sort file is */
      m_tde_algo = tde_is_loaded ()? prm_get_integer_value (PRM_ID_TDE_DEFAULT_ALGORITHM) : TDE_ALGORITHM_NONE;
      if (m_tde_algo != TDE_ALGORITHM_NONE)
	{
	  error = file_apply_tde_algorithm (thread_p, &m_vfid, (TDE_ALGORITHM) m_tde_algo);
	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      file_temp_retire (thread_p, &m_vfid);
	      VFID_SET_NULL (&m_vfid);
	      return error;
	    }
	}
      /* retired by destroy (), not with the transaction: an upload is kept for a later statement */
      file_temp_preserve (thread_p, &m_vfid);
      m_size = 0;
    }

  while (size > 0)
    {
      int in_page = (int) (m_size % DB_PAGESIZE);
      int count = MIN (size, DB_PAGESIZE - in_page);

      if (in_page == 0)
	{
	  /* the file's next page: allocated without walking the page table */
	  error = file_numerable_find_nth (thread_p, &m_vfid, (int) (m_size / DB_PAGESIZE), true, NULL, NULL,
					   &m_tail_vpid);
	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      return error;
	    }
	}

      /* written in place: a page left by the last append is fixed with what is already in it */
      page = pgbuf_fix (thread_p, &m_tail_vpid, in_page == 0 ? NEW_PAGE : OLD_PAGE, PGBUF_LATCH_WRITE,
			PGBUF_UNCONDITIONAL_LATCH);
      if (page == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
      if (in_page == 0)
	{
	  pgbuf_set_page_ptype (thread_p, page, PAGE_AREA);
	  pgbuf_set_tde_algorithm (thread_p, page, (TDE_ALGORITHM) m_tde_algo, true);
	}
      memcpy (page + in_page, data, count);
      addr.pgptr = page;
      log_skip_logging (thread_p, &addr);
      pgbuf_set_dirty (thread_p, page, FREE);
      m_size += count;
      data += count;
      size -= count;
    }
  return NO_ERROR;
}

int
internal_lob_temp_spool::read (THREAD_ENTRY *thread_p, DB_BIGINT offset, char *buf, int size,
			       FILE_FIND_NTH_CURSOR *cursor) const
{
  FILE_FIND_NTH_CURSOR local_cursor = FILE_FIND_NTH_CURSOR_INITIALIZER;
  VPID vpid;
  int error;

  assert (!VFID_ISNULL (&m_vfid) && offset >= 0 && size >= 0);

  if (cursor == NULL)
    {
      cursor = &local_cursor;
    }
  while (size > 0)
    {
      int in_page = (int) (offset % DB_PAGESIZE);
      int count = MIN (size, DB_PAGESIZE - in_page);

      error = file_numerable_find_nth_cursor (thread_p, &m_vfid, (int) (offset / DB_PAGESIZE), false, NULL, NULL,
					      cursor, &vpid);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return error;
	}
      if (pgbuf_copy_to_area (thread_p, &vpid, in_page, count, buf, true) == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
      offset += count;
      buf += count;
      size -= count;
    }
  return NO_ERROR;
}

void
internal_lob_temp_spool::destroy (THREAD_ENTRY *thread_p)
{
  if (!VFID_ISNULL (&m_vfid))
    {
      if (m_size < DB_SECTORSIZE)
	{
	  (void) file_temp_retire_preserved (thread_p, &m_vfid);
	}
      else
	{
	  /* not left to the temp file cache, which would keep its sectors reserved (temp_file_max_size_in_pages) */
	  (void) file_destroy (thread_p, &m_vfid, true);
	}
      VFID_SET_NULL (&m_vfid);
    }
  m_size = 0;
}

int
internal_lob_spool_range_reader (void *ctx, DB_BIGINT offset, char *buf, int size)
{
  internal_lob_spool_range *range = (internal_lob_spool_range *) ctx;

  if (range == NULL || range->spool == NULL || buf == NULL || size <= 0 || offset < 0
      || offset > range->length - size)
    {
      return stream_session_set_error ("invalid LOB staged range read");
    }
  return range->spool->read (thread_get_thread_entry_info (), range->base + offset, buf, size, range->cursor);
}

int
internal_lob_delete (THREAD_ENTRY *thread_p, const VFID &lob_vfid, const INTERNAL_LOB_LOCATOR &locator,
		     bool at_commit, oos_delete_outcome *outcome_out)
{
  if (locator.length == 0 && OID_ISNULL (&locator.oid))
    {
      return NO_ERROR;
    }

  if (locator.length < 0 || OID_ISNULL (&locator.oid))
    {
      return internal_lob_set_generic_error ();
    }

  /* One ordinary OOS chain. In a user transaction it is reclaimed when the transaction commits (reclaim intent). */
  if (at_commit)
    {
      oos_chain_ref ref = internal_lob_chain_ref (locator);
      if (outcome_out != NULL)
	{
	  *outcome_out = OOS_DELETE_RECLAIMED;
	}
      return oos_log_reclaim_intent (thread_p, lob_vfid, oid_Null_oid, 0, "internal lob",
				     cubbase::span<const oos_chain_ref> (&ref, 1));
    }
  return oos_delete (thread_p, lob_vfid, internal_lob_chain_ref (locator), outcome_out);
}

bool
internal_lob_parse_locator_string (const char *data, int size, INTERNAL_LOB_LOCATOR *locator)
{
  INTERNAL_LOB_MARKER_LOCATOR_FIELDS fields;
  INTERNAL_LOB_LOCATOR parsed_locator;
  int consumed = 0;

  /* The whole text must be the locator: unlike internal_lob_marker_parse_locator (), no embedded NUL. */
  if (!internal_lob_marker_parse_locator_fields (data, size, &fields, &consumed) || consumed != size)
    {
      return false;
    }

  parsed_locator.oid.volid = (VOLID) fields.volid;
  parsed_locator.oid.pageid = (PAGEID) fields.pageid;
  parsed_locator.oid.slotid = (PGSLOTID) fields.slotid;
  parsed_locator.identity_stamp = oos_unpack_identity_stamp (fields.stamp);
  parsed_locator.length = fields.length;
  parsed_locator.adopted = fields.adopted;
  parsed_locator.class_oid.volid = (VOLID) fields.class_volid;
  parsed_locator.class_oid.pageid = (PAGEID) fields.class_pageid;
  parsed_locator.class_oid.slotid = (PGSLOTID) fields.class_slotid;

  if (locator != NULL)
    {
      *locator = parsed_locator;
    }
  return true;
}

bool
internal_lob_db_value_is_locator (const DB_VALUE *value, INTERNAL_LOB_LOCATOR *locator)
{
  const char *data = NULL;
  int size = 0;

  if (!db_get_internal_lob_marker_text (value, DB_VALUE_INTERNAL_LOB_MARKER_LOCATOR, NULL, &data, &size))
    {
      return false;
    }

  return internal_lob_parse_locator_string (data, size, locator);
}

bool
internal_lob_db_value_is_pending (const DB_VALUE *value, INTERNAL_LOB_PENDING *pending)
{
  DB_TYPE type;
  const char *data = NULL;
  int size = 0;
  char marker_buf[PATH_MAX + 64];
  char type_char;
  long long pending_size;
  const char *locator;
  size_t locator_len;

  if (!db_get_internal_lob_marker_text (value, DB_VALUE_INTERNAL_LOB_MARKER_PENDING, &type, &data, &size)
      || !internal_lob_marker_parse_pending (data, size, marker_buf, (int) sizeof (marker_buf), &type_char,
	  &pending_size, &locator))
    {
      return false;
    }

  if (pending_size < 0 || pending_size > DB_MAX_INTERNAL_LOB_LENGTH || (type_char == 'C' && type != DB_TYPE_CLOB)
      || (type_char == 'B' && type != DB_TYPE_BLOB))
    {
      return false;
    }

  locator_len = strlen (locator);
  if (locator_len == 0 || locator_len >= PATH_MAX + 16)
    {
      return false;
    }

  if (pending != NULL)
    {
      pending->lob_type = (type_char == 'C') ? DB_TYPE_CLOB : DB_TYPE_BLOB;
      pending->size = (DB_BIGINT) pending_size;
      memcpy (pending->locator, locator, locator_len + 1);
    }

  return true;
}

bool
internal_lob_db_value_is_upload (const DB_VALUE *value, INTERNAL_LOB_UPLOAD_TOKEN *upload)
{
  DB_TYPE type;
  const char *data = NULL;
  int size = 0;
  int prefix_len = (int) strlen (INTERNAL_LOB_UPLOAD_PREFIX);
  char marker_buf[160];
  char type_char;
  long long token;
  long long data_length;
  long long logical_length;
  int consumed = 0;

  if (!db_get_internal_lob_marker_text (value, DB_VALUE_INTERNAL_LOB_MARKER_UPLOAD, &type, &data, &size)
      || !internal_lob_marker_copy_text (data, size, INTERNAL_LOB_UPLOAD_PREFIX, marker_buf, (int) sizeof (marker_buf)))
    {
      return false;
    }

  if (sscanf (marker_buf + prefix_len, "%c:%lld:%lld:%lld%n", &type_char, &token, &data_length,
	      &logical_length, &consumed) != 4
      || marker_buf[prefix_len + consumed] != '\0' || token <= 0 || data_length < 0
      || data_length > DB_MAX_INTERNAL_LOB_LENGTH || logical_length < 0 || (type_char != 'B' && type_char != 'C')
      || (type_char == 'B' && type != DB_TYPE_BLOB) || (type_char == 'C' && type != DB_TYPE_CLOB))
    {
      return false;
    }

  if (upload != NULL)
    {
      upload->lob_type = type;
      upload->token = (INT64) token;
      upload->data_length = (DB_BIGINT) data_length;
      upload->logical_length = (DB_BIGINT) logical_length;
    }
  return true;
}

bool
internal_lob_db_value_is_dml_slot (const DB_VALUE *value, INTERNAL_LOB_DML_SLOT *dml_slot)
{
  const char *data = NULL;
  int size = 0;
  int prefix_len = (int) strlen (INTERNAL_LOB_DML_SLOT_PREFIX);
  char marker_buf[80];
  int slot;
  int consumed = 0;

  if (!db_get_internal_lob_marker_text (value, DB_VALUE_INTERNAL_LOB_MARKER_DML_SLOT, NULL, &data, &size)
      || !internal_lob_marker_copy_text (data, size, INTERNAL_LOB_DML_SLOT_PREFIX, marker_buf,
					 (int) sizeof (marker_buf)))
    {
      return false;
    }

  if (sscanf (marker_buf + prefix_len, "%d%n", &slot, &consumed) != 1
      || marker_buf[prefix_len + consumed] != '\0' || slot < 0)
    {
      return false;
    }

  if (dml_slot != NULL)
    {
      dml_slot->slot = slot;
    }
  return true;
}

/*
 * internal_lob_db_value_is_load_slot () - Is this value the load-slot envelope a loaddb worker builds for a row
 *                                         whose Internal LOB payload it already wrote?
 *   The envelope text is INTERNAL_LOB_LOAD_SLOT_PREFIX followed by the 1-based slot number.
 */
bool
internal_lob_db_value_is_load_slot (const DB_VALUE *value, INTERNAL_LOB_LOAD_SLOT *load_slot)
{
  const char *data = NULL;
  int size = 0;
  int prefix_len = (int) strlen (INTERNAL_LOB_LOAD_SLOT_PREFIX);
  char marker_buf[80];
  long long slot;
  int consumed = 0;

  if (!db_get_internal_lob_marker_text (value, DB_VALUE_INTERNAL_LOB_MARKER_LOAD_SLOT, NULL, &data, &size)
      || !internal_lob_marker_copy_text (data, size, INTERNAL_LOB_LOAD_SLOT_PREFIX, marker_buf,
					 (int) sizeof (marker_buf)))
    {
      return false;
    }

  if (sscanf (marker_buf + prefix_len, "%lld%n", &slot, &consumed) != 1
      || marker_buf[prefix_len + consumed] != '\0' || slot <= 0)
    {
      return false;
    }

  if (load_slot != NULL)
    {
      load_slot->slot = (INT64) slot;
    }
  return true;
}

/*
 * internal_lob_make_load_slot_db_value () - Build the load-slot envelope for a loaddb row value.
 *   The heap sink resolves it through session_internal_lob_load_consume () while the row is inserted, so the
 *   chunk chain's replication bookkeeping lands on the row that owns it.
 */
int
internal_lob_make_load_slot_db_value (DB_VALUE *value, DB_TYPE lob_type, INT64 slot)
{
  char marker_text[64];
  int marker_len;

  if (value == NULL || (lob_type != DB_TYPE_BLOB && lob_type != DB_TYPE_CLOB) || slot <= 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  marker_len = snprintf (marker_text, sizeof (marker_text), INTERNAL_LOB_LOAD_SLOT_PREFIX "%lld", (long long) slot);
  if (marker_len <= 0 || marker_len >= (int) sizeof (marker_text))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  return db_make_internal_lob_marker_value (value, lob_type, marker_text, marker_len,
	 DB_VALUE_INTERNAL_LOB_MARKER_LOAD_SLOT);
}

int
internal_lob_encode_disk_length (const INTERNAL_LOB_LOCATOR &locator, DB_BIGINT &disk_length)
{
  if (locator.length < 0)
    {
      return internal_lob_set_generic_error ();
    }

  disk_length = locator.length;
  return NO_ERROR;
}

int
internal_lob_decode_disk_length (INTERNAL_LOB_LOCATOR &locator, DB_BIGINT disk_length)
{
  if (disk_length < 0)
    {
      return internal_lob_set_generic_error ();
    }

  locator.length = disk_length;
  locator.adopted = false;
  return NO_ERROR;
}

int
internal_lob_make_locator_db_value (DB_VALUE *value, DB_TYPE lob_type, const INTERNAL_LOB_LOCATOR &locator)
{
  return internal_lob_make_locator_db_value_internal (value, lob_type, locator, false);
}

int
internal_lob_make_adopt_locator_db_value (DB_VALUE *value, DB_TYPE lob_type, const INTERNAL_LOB_LOCATOR &locator)
{
  return internal_lob_make_locator_db_value_internal (value, lob_type, locator, true);
}

static int
internal_lob_make_locator_db_value_internal (DB_VALUE *value, DB_TYPE lob_type, const INTERNAL_LOB_LOCATOR &locator,
    bool adopted)
{
  char stack_buf[128];
  int locator_len;

  locator_len = internal_lob_format_locator_string (locator, stack_buf, sizeof (stack_buf), adopted);
  if (locator_len <= 0 || locator_len >= (int) sizeof (stack_buf))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  return db_make_internal_lob_marker_value (value, lob_type, stack_buf, locator_len,
	 DB_VALUE_INTERNAL_LOB_MARKER_LOCATOR);
}

/*
 * internal_lob_fits_db_value () - Can the whole value become one DB_VALUE?  A DB_VALUE keeps its length (bits for
 *   BLOB, bytes for CLOB) in an int.
 */
bool
internal_lob_fits_db_value (DB_BIGINT logical_length)
{
  return logical_length >= 0 && logical_length <= (DB_BIGINT) INT_MAX;
}

int
internal_lob_read_db_value (THREAD_ENTRY *thread_p, const INTERNAL_LOB_LOCATOR &locator, DB_TYPE lob_type,
			    DB_VALUE *value, TP_DOMAIN *domain)
{
  char *raw_value = NULL;
  DB_BIGINT raw_length_bigint = 0;
  int raw_length;
  int precision;
  int err;

  if (locator.length < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  err = internal_lob_physical_bytes (lob_type, locator.length, raw_length_bigint);
  if (err != NO_ERROR)
    {
      return err;
    }

  if (!internal_lob_fits_db_value (locator.length))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  raw_length = (int) raw_length_bigint;
  raw_value = (char *) db_private_alloc (NULL, (size_t) (raw_length > 0 ? raw_length : 1));
  if (raw_value == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }

  if (raw_length > 0)
    {
      err = internal_lob_read (thread_p, locator, oos_buffer (raw_value, (std::size_t) raw_length));
      if (err != NO_ERROR)
	{
	  db_private_free_and_init (NULL, raw_value);
	  return err;
	}
    }

  precision = (domain != NULL) ? domain->precision : DB_MAX_LOB_PRECISION;
  if (lob_type == DB_TYPE_CLOB)
    {
      err = db_make_clob (value, precision, raw_value, raw_length);
    }
  else
    {
      err = db_make_blob (value, precision, (DB_CONST_C_BIT) raw_value, (int) locator.length);
    }

  if (err != NO_ERROR)
    {
      db_private_free_and_init (NULL, raw_value);
      return err;
    }

  value->need_clear = true;
  return NO_ERROR;
}
