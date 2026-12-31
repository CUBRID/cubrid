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

#ifndef _INTERNAL_LOB_FILE_HPP_
#define _INTERNAL_LOB_FILE_HPP_

#include <cstdio>
#include <limits.h>
#include <string>
#include <vector>

#include "dbtype_def.h"
#include "internal_lob_marker.h"
#include "memory_private_allocator.hpp"
#include "oos_file.hpp"
#include "object_domain.h"
#include "oid.h"

struct internal_lob_locator
{
  OID oid;                     /* head chunk OID; NULL only for empty LOB */
  LOG_LSA identity_stamp = NULL_LSA;	/* the head chunk's identity stamp, stored in the OOS inline stub with oid */
  DB_BIGINT length;            /* CLOB: byte length; BLOB: bit length */
  bool adopted = false;        /* loaddb/load-session token already owns storage */
  OID class_oid = OID_INITIALIZER;	/* owner class, carried by a client-facing locator only */
};
using INTERNAL_LOB_LOCATOR = struct internal_lob_locator;

/*
 * Bounded reverse-order writer: the only way internal LOB chains are written.  An internal LOB is ONE ordinary
 * OOS chunk chain in the heap's FILE_INTERNAL_LOB whose payload is a run of units (internal_lob_unit.hpp); its
 * logical length lives in the heap record's inline field.  Ranges are appended from the end toward offset zero with
 * ONE unit buffered, so chunks come out tail-first and each knows the OID of the chunk it links to.
 */
struct internal_lob_reverse_writer
{
  /* A writer that a session keeps outlives its request, and another thread can free it: its buffers are shared memory.
   * One that lives in a single call gives the heap of the request (cubmem::req_heap_id ()). */
  internal_lob_reverse_writer ()
    : internal_lob_reverse_writer (shmem_heap_id_unlimited (SHMEM_ID_COMM_BUF))
  {
  }
  explicit internal_lob_reverse_writer (cubmem::heap_id heap_id)
    : unit_buffer (heap_id)
    , encoded (heap_id)
  {
  }

  VFID lob_vfid {};
  cubmem::string unit_buffer;		/* the unit being received */
  int unit_capacity = 0;		/* plain bytes of a full unit */
  int chunk_payload = 0;		/* payload bytes of one OOS chunk */
  bool compress = false;		/* enable_string_compression when the value began */
  cubmem::string encoded;		/* the unit as stored: header, stored bytes */
  DB_BIGINT total_bytes = 0;
  DB_BIGINT logical_length = 0;
  DB_BIGINT expected_offset = 0;
  DB_BIGINT unit_start = 0;		/* where that unit is in the value */
  DB_BIGINT unit_end = 0;
  DB_BIGINT unit_received = 0;		/* its bytes received so far */
  int unit_index = 0;			/* its place from the head unit (0), which gives its chunk indexes */
  DB_TYPE lob_type = DB_TYPE_NULL;
  OOS_CHAIN_WRITER chain {};
  INTERNAL_LOB_LOCATOR locator {};
  bool initialized = false;
  bool finished = false;
};
using INTERNAL_LOB_REVERSE_WRITER = struct internal_lob_reverse_writer;

struct internal_lob_reader
{
  /* the heap: as for internal_lob_reverse_writer */
  internal_lob_reader ()
    : internal_lob_reader (shmem_heap_id_unlimited (SHMEM_ID_COMM_BUF))
  {
  }
  explicit internal_lob_reader (cubmem::heap_id heap_id)
    : unit_plain (heap_id)
    , unit_stored (heap_id)
  {
  }

  OOS_READER oos_reader {};       /* streaming reader over the value's single OOS chunk chain */
  DB_BIGINT logical_length = 0;
  DB_BIGINT total_bytes = 0;   /* physical payload bytes to expose */
  DB_BIGINT total_read = 0;
  bool opened = false;
  cubmem::string unit_plain;	/* the unit being handed out, decoded */
  cubmem::string unit_stored;	/* its stored bytes while they are decoded */
  int unit_length = 0;
  int unit_position = 0;
};
using INTERNAL_LOB_READER = struct internal_lob_reader;

struct file_find_nth_cursor;

/* Bytes of LOB values waiting to be stored, kept in a temporary file of the database (temp_volume_path) rather than in
 * an OS temporary file: temp_file_max_size_in_pages bounds it and no descriptor is held.  Appends are sequential. */
class internal_lob_temp_spool
{
  public:
    internal_lob_temp_spool ();
    ~internal_lob_temp_spool ();
    internal_lob_temp_spool (const internal_lob_temp_spool &) = delete;
    internal_lob_temp_spool &operator= (const internal_lob_temp_spool &) = delete;

    int append (THREAD_ENTRY *thread_p, const char *data, int size);
    int read (THREAD_ENTRY *thread_p, DB_BIGINT offset, char *buf, int size, file_find_nth_cursor *cursor) const;
    void destroy (THREAD_ENTRY *thread_p);
    DB_BIGINT size () const
    {
      return m_size;
    }

  private:
    VFID m_vfid;
    DB_BIGINT m_size;
    VPID m_tail_vpid;		/* page holding the end while it is partly filled */
    int m_tde_algo;		/* TDE_ALGORITHM of the file */
};

/* heap_internal_lob_insert_stream () reader over [base, base + length) of a spool */
struct internal_lob_spool_range
{
  internal_lob_temp_spool *spool;
  DB_BIGINT base;
  DB_BIGINT length;
  file_find_nth_cursor *cursor = NULL;	/* this reader's page table position; NULL searches from the start */
};
extern int internal_lob_spool_range_reader (void *ctx, DB_BIGINT offset, char *buf, int size);

struct internal_lob_pending
{
  DB_TYPE lob_type;
  DB_BIGINT size;
  char locator[PATH_MAX + 16];
};
using INTERNAL_LOB_PENDING = struct internal_lob_pending;

struct internal_lob_upload_token
{
  DB_TYPE lob_type;
  INT64 token;
  DB_BIGINT data_length;
  DB_BIGINT logical_length;
};
using INTERNAL_LOB_UPLOAD_TOKEN = struct internal_lob_upload_token;

struct internal_lob_dml_slot
{
  int slot;
};
using INTERNAL_LOB_DML_SLOT = struct internal_lob_dml_slot;

/* Batch-local slot of an Internal LOB payload that a loaddb worker already wrote (see load_session.cpp). */
struct internal_lob_load_slot
{
  INT64 slot;
};
using INTERNAL_LOB_LOAD_SLOT = struct internal_lob_load_slot;

extern int internal_lob_create_file (THREAD_ENTRY *thread_p, const HFID &heap_hfid, const OID &class_oid,
				     VFID &lob_vfid);
#if defined (CUBRID_UNIT_TEST_ENABLED)
/* Storage-level tests create Internal LOB files with a synthetic owner descriptor. */
extern int internal_lob_create_file (THREAD_ENTRY *thread_p, VFID &lob_vfid);
#endif /* CUBRID_UNIT_TEST_ENABLED */
extern int internal_lob_remove_file (THREAD_ENTRY *thread_p, const VFID &lob_vfid);
extern int internal_lob_reverse_insert_begin (THREAD_ENTRY *thread_p, const VFID &lob_vfid, DB_TYPE lob_type,
    DB_BIGINT total_bytes, DB_BIGINT logical_length,
    INTERNAL_LOB_REVERSE_WRITER &writer);
extern int internal_lob_reverse_insert_append (THREAD_ENTRY *thread_p, INTERNAL_LOB_REVERSE_WRITER &writer,
    DB_BIGINT offset, oos_buffer chunk);
extern int internal_lob_reverse_insert_end (THREAD_ENTRY *thread_p, INTERNAL_LOB_REVERSE_WRITER &writer,
    INTERNAL_LOB_LOCATOR &locator);
extern void internal_lob_reverse_insert_abort (INTERNAL_LOB_REVERSE_WRITER &writer);
extern int internal_lob_clone (THREAD_ENTRY *thread_p, const VFID &target_lob_vfid, DB_TYPE lob_type,
			       const INTERNAL_LOB_LOCATOR &source_locator, INTERNAL_LOB_LOCATOR &target_locator);
extern int internal_lob_read (THREAD_ENTRY *thread_p, const INTERNAL_LOB_LOCATOR &locator, oos_buffer dest);
extern int internal_lob_read_small_values_bytes (int count, const char *const *texts, const int *text_sizes);
extern int internal_lob_read_small_values (THREAD_ENTRY *thread_p, int count, const char *const *texts,
    const int *text_sizes, char *contents, int contents_size, int *sizes);
extern int internal_lob_read_open (THREAD_ENTRY *thread_p, const INTERNAL_LOB_LOCATOR &locator,
				   INTERNAL_LOB_READER &reader);
extern int internal_lob_read_skip (THREAD_ENTRY *thread_p, INTERNAL_LOB_READER &reader, DB_BIGINT count);
extern int internal_lob_read_pull (THREAD_ENTRY *thread_p, INTERNAL_LOB_READER &reader, oos_buffer dest, int &nread);
extern int xinternal_lob_upload_release (THREAD_ENTRY *thread_p, INT64 token);
/* at_commit: a delete inside a user transaction, reclaimed when it commits (oos_log_reclaim_intent);
 * otherwise oos_delete, which only a unit that already committed the decision may call.
 * outcome_out (optional): what the delete did with the chain, see oos_delete_outcome. */
extern int internal_lob_delete (THREAD_ENTRY *thread_p, const VFID &lob_vfid, const INTERNAL_LOB_LOCATOR &locator,
				bool at_commit, oos_delete_outcome *outcome_out = NULL);

extern bool internal_lob_parse_locator_string (const char *data, int size, INTERNAL_LOB_LOCATOR *locator);
extern bool internal_lob_db_value_is_locator (const DB_VALUE *value, INTERNAL_LOB_LOCATOR *locator);
extern bool internal_lob_db_value_is_pending (const DB_VALUE *value, INTERNAL_LOB_PENDING *pending);
extern bool internal_lob_db_value_is_upload (const DB_VALUE *value, INTERNAL_LOB_UPLOAD_TOKEN *upload);
extern bool internal_lob_db_value_is_dml_slot (const DB_VALUE *value, INTERNAL_LOB_DML_SLOT *dml_slot);
extern bool internal_lob_db_value_is_load_slot (const DB_VALUE *value, INTERNAL_LOB_LOAD_SLOT *load_slot);
extern int internal_lob_make_load_slot_db_value (DB_VALUE *value, DB_TYPE lob_type, INT64 slot);
extern int internal_lob_format_locator (const INTERNAL_LOB_LOCATOR &locator, char *buf, size_t buf_size);
extern int internal_lob_lock_locator_class (THREAD_ENTRY *thread_p, const INTERNAL_LOB_LOCATOR &locator);
extern void internal_lob_unlock_locator_class (THREAD_ENTRY *thread_p, const INTERNAL_LOB_LOCATOR &locator);
extern int internal_lob_lock_class_for_write (THREAD_ENTRY *thread_p, const OID &class_oid);
extern void internal_lob_unlock_class_for_write (THREAD_ENTRY *thread_p, const OID &class_oid);
inline bool
internal_lob_is_valid_blob_bit_length (DB_BIGINT data_length, DB_BIGINT bit_length)
{
  if (data_length < 0 || bit_length < 0)
    {
      return false;
    }

  if (data_length == 0)
    {
      return bit_length == 0;
    }

  if (data_length > DB_BIGINT_MAX / 8)
    {
      return false;
    }

  return bit_length > (data_length - 1) * 8 && bit_length <= data_length * 8;
}
extern int internal_lob_encode_disk_length (const INTERNAL_LOB_LOCATOR &locator, DB_BIGINT &disk_length);
extern int internal_lob_decode_disk_length (INTERNAL_LOB_LOCATOR &locator, DB_BIGINT disk_length);
extern int internal_lob_make_locator_db_value (DB_VALUE *value, DB_TYPE lob_type, const INTERNAL_LOB_LOCATOR &locator);
extern int internal_lob_make_adopt_locator_db_value (DB_VALUE *value, DB_TYPE lob_type,
    const INTERNAL_LOB_LOCATOR &locator);
extern bool internal_lob_fits_db_value (DB_BIGINT logical_length);
/* stored byte count of a value of this logical length (bits for BLOB, bytes for CLOB) */
extern int internal_lob_physical_bytes (DB_TYPE lob_type, DB_BIGINT logical_length, DB_BIGINT &payload_bytes);
extern int internal_lob_read_db_value (THREAD_ENTRY *thread_p, const INTERNAL_LOB_LOCATOR &locator, DB_TYPE lob_type,
				       DB_VALUE *value, TP_DOMAIN *domain);

#endif /* _INTERNAL_LOB_FILE_HPP_ */
