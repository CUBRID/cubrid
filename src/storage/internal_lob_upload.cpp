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

#include "config.h"

#include "internal_lob_upload.hpp"

#include "error_manager.h"
#include "file_manager.h"
#include "heap_file.h"
#include "internal_lob_file.hpp"
#include "internal_lob_stream_kind.h"
#include <iterator>
#include <new>
#include "system_parameter.h"
#include "thread_manager.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

internal_lob_upload_store::internal_lob_upload_store (cubmem::heap_id heap_id)
  : m_heap_id (heap_id)
  , m_next_token (1)
  , m_payloads (heap_id)
  , m_shared (heap_id)
  , m_shared_writer (0)
  , m_staged_bytes (0)
{
}

internal_lob_upload_store::~internal_lob_upload_store ()
{
}

internal_lob_upload_store::payload_map::iterator
internal_lob_upload_store::erase (payload_map::iterator it)
{
  /* a reader pins its payload through use_count, so no consume () reads the spool given back here */
  leave_shared (it);
  m_staged_bytes -= it->second.spool.size ();
  it->second.spool.destroy (thread_get_thread_entry_info ());
  return m_payloads.erase (it);
}

/* Drops a payload's range from its shared spool, and the spool with its last range.  Caller holds m_mutex. */
void
internal_lob_upload_store::leave_shared (payload_map::iterator it)
{
  shared_list::iterator shared;

  if (!it->second.in_shared)
    {
      return;
    }
  shared = it->second.shared;
  it->second.in_shared = false;
  if (it->first == m_shared_writer)
    {
      m_shared_writer = 0;
    }
  if (--shared->live == 0)
    {
      m_staged_bytes -= shared->spool.size ();
      shared->spool.destroy (thread_get_thread_entry_info ());
      m_shared.erase (shared);
    }
}

/* Appends to one of the spools and counts what it grew by, a part written before a failure too.  Caller holds
 * m_mutex. */
int
internal_lob_upload_store::append_to (internal_lob_temp_spool &spool, const char *data, int size)
{
  DB_BIGINT before = spool.size ();
  int error = spool.append (thread_get_thread_entry_info (), data, size);

  m_staged_bytes += spool.size () - before;
  return error;
}

/* Plain bytes of each block of a query's value but the last */
static const int INTERNAL_LOB_UPLOAD_BLOCK_SIZE = 8 * IO_MAX_PAGE_SIZE;

/*
 * append_blocks () - Stage the whole value of a query as blocks.  A CLOB is compressed, as it would be in the list
 *   file of the query, so it takes about the same temp space.
 *
 * The caller does not hold m_mutex: workers of the query compress at the same time and take it to write a block.
 */
int
internal_lob_upload_store::append_blocks (payload &staged, const char *data, int size)
{
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  const int room = cubcompress::bound<cubcompress::LZ4> (INTERNAL_LOB_UPLOAD_BLOCK_SIZE);
  char *compressed = NULL;
  int done, count;
  int error = NO_ERROR;

  assert (staged.owner != 0 && staged.in_shared && staged.blocks.empty ());

  try
    {
      staged.blocks.reserve (size / INTERNAL_LOB_UPLOAD_BLOCK_SIZE + 1);
    }
  catch (std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size / INTERNAL_LOB_UPLOAD_BLOCK_SIZE + 1) * sizeof (block));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  if (staged.type == DB_TYPE_CLOB && prm_get_bool_value (PRM_ID_ENABLE_STRING_COMPRESSION))
    {
      compressed = (char *) db_private_alloc (thread_p, room);
      if (compressed == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
    }

  for (done = 0; done < size && error == NO_ERROR; done += count)
    {
      const char *stored = data + done;
      block piece;

      count = MIN (size - done, INTERNAL_LOB_UPLOAD_BLOCK_SIZE);
      piece.header.plain_length = count;
      piece.header.stored_length = count;
      piece.header.compressed = false;
      if (compressed != NULL)
	{
	  int length = cubcompress::compress<cubcompress::LZ4> (stored, count, compressed, room);

	  if (length <= 0)
	    {
	      /* the output room is the bound of the block, so this fails only on a broken input */
	      ASSERT_ERROR_AND_SET (error);
	      break;
	    }
	  if (length < count)
	    {
	      stored = compressed;
	      piece.header.stored_length = length;
	      piece.header.compressed = true;
	    }
	}

      std::lock_guard<std::mutex> guard (m_mutex);
      piece.start = staged.shared->spool.size ();
      error = append_to (staged.shared->spool, stored, piece.header.stored_length);
      staged.blocks.push_back (piece);
    }

  if (compressed != NULL)
    {
      db_private_free_and_init (thread_p, compressed);
    }
  return error;
}

/* read_blocks () context: a reader of one payload, which use_count pins */
struct internal_lob_upload_store::block_reader
{
  const payload *source;
  FILE_FIND_NTH_CURSOR *cursor;
  char *plain;			/* room for a plain block and the stored one, or NULL until a compressed one is read */
  int current;			/* the block in plain, or -1 */
};

/* heap_internal_lob_insert_stream () reader over the blocks of a query's value.  It is asked for the value from its end,
 * so a range over two blocks is filled from its end too: each block is decoded once. */
int
internal_lob_upload_store::read_blocks (void *ctx, DB_BIGINT offset, char *buf, int size)
{
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  block_reader *reader = (block_reader *) ctx;
  const internal_lob_temp_spool &spool = reader->source->shared->spool;
  int error = NO_ERROR;

  if (buf == NULL || size <= 0 || offset < 0 || offset > reader->source->received - size)
    {
      return stream_session_set_error ("invalid LOB staged range read");
    }

  while (size > 0)
    {
      const int index = (int) ((offset + size - 1) / INTERNAL_LOB_UPLOAD_BLOCK_SIZE);
      const DB_BIGINT block_offset = (DB_BIGINT) index * INTERNAL_LOB_UPLOAD_BLOCK_SIZE;
      const int in_block = (int) (MAX (offset, block_offset) - block_offset);
      const int count = (int) (offset + size - block_offset) - in_block;
      const block &piece = reader->source->blocks[index];
      char *out = buf + size - count;

      if (!piece.header.compressed)
	{
	  error = spool.read (thread_p, piece.start + in_block, out, count, reader->cursor);
	}
      else
	{
	  if (reader->plain == NULL)
	    {
	      reader->plain = (char *) db_private_alloc (thread_p, 2 * INTERNAL_LOB_UPLOAD_BLOCK_SIZE);
	      if (reader->plain == NULL)
		{
		  ASSERT_ERROR_AND_SET (error);
		  return error;
		}
	    }
	  if (reader->current != index)
	    {
	      char *stored = reader->plain + INTERNAL_LOB_UPLOAD_BLOCK_SIZE;

	      reader->current = -1;
	      error = spool.read (thread_p, piece.start, stored, piece.header.stored_length, reader->cursor);
	      if (error == NO_ERROR)
		{
		  error = internal_lob_unit_decode (piece.header, stored, reader->plain);
		}
	      if (error == NO_ERROR)
		{
		  reader->current = index;
		}
	    }
	  if (error == NO_ERROR)
	    {
	      memcpy (out, reader->plain + in_block, count);
	    }
	}
      if (error != NO_ERROR)
	{
	  return error;
	}
      size -= count;
    }
  return NO_ERROR;
}

/* An upload of unknown length that reaches a sector in a shared spool goes on in a spool of its own.  Caller holds
 * m_mutex. */
int
internal_lob_upload_store::move_to_own_spool (payload_map::iterator it)
{
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  FILE_FIND_NTH_CURSOR cursor = FILE_FIND_NTH_CURSOR_INITIALIZER;
  char *buffer = NULL;
  payload &moved = it->second;
  DB_BIGINT done;
  int count;
  int error = NO_ERROR;

  if (moved.received > 0)
    {
      buffer = (char *) db_private_alloc (thread_p, DB_PAGESIZE);
      if (buffer == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	}
    }
  for (done = 0; done < moved.received && error == NO_ERROR; done += count)
    {
      DB_BIGINT left = moved.received - done;

      count = (left > (DB_BIGINT) DB_PAGESIZE) ? DB_PAGESIZE : (int) left;
      error = moved.shared->spool.read (thread_p, moved.base + done, buffer, count, &cursor);
      if (error == NO_ERROR)
	{
	  error = append_to (moved.spool, buffer, count);
	}
    }
  if (buffer != NULL)
    {
      db_private_free_and_init (thread_p, buffer);
    }
  leave_shared (it);
  return error;
}

/* Uploads a session may keep staged without binding them to a statement; past these a client that uploads and never
 * executes is refused instead of growing temp space for the session's lifetime.  A batch keeps every row's uploads
 * until it runs, so the count is set for batches: an upload under a sector costs its bytes in a shared spool. */
static const size_t INTERNAL_LOB_UPLOAD_MAX_PENDING = 65536;
static const DB_BIGINT INTERNAL_LOB_UPLOAD_MAX_STAGED_BYTES = 4 * DB_MAX_INTERNAL_LOB_LENGTH;

int
internal_lob_upload_store::begin (DB_TYPE type, DB_BIGINT data_length, DB_BIGINT logical_length, INT64 &token,
				  INT64 owner)
{
  payload_map::iterator entry;
  shared_list::iterator spool;
  char error_message[192];
  bool shared;
  bool added_shared = false;

  token = 0;
  if ((type != DB_TYPE_BLOB && type != DB_TYPE_CLOB) || data_length < -1
      || data_length > DB_MAX_INTERNAL_LOB_LENGTH || logical_length < -1)
    {
      return stream_session_set_error ("invalid LOB upload metadata");
    }
  if ((data_length < 0) != (logical_length < 0)
      || (data_length >= 0 && type == DB_TYPE_CLOB && logical_length != data_length)
      || (data_length >= 0 && type == DB_TYPE_BLOB && ((logical_length + 7) / 8) != data_length))
    {
      snprintf (error_message, sizeof (error_message),
		"inconsistent LOB upload lengths (type=%d, data=%lld, logical=%lld)", (int) type,
		(long long) data_length, (long long) logical_length);
      return stream_session_set_error (error_message);
    }

  std::lock_guard<std::mutex> guard (m_mutex);
  /* the query that owns a payload drops it when it ends (abort_owner), so only client uploads are limited */
  if (owner == 0 && (m_payloads.size () >= INTERNAL_LOB_UPLOAD_MAX_PENDING
		     || (data_length > 0 && m_staged_bytes > INTERNAL_LOB_UPLOAD_MAX_STAGED_BYTES - data_length)))
    {
      return stream_session_set_error ("too many LOB uploads pending in this session; execute or close them");
    }

  /* a query's value: the spool of the query.  Another one under a sector or of unknown length: the last shared spool,
   * unless an upload is still writing at its end */
  shared = owner != 0 || (data_length < DB_SECTORSIZE && m_shared_writer == 0);
  token = m_next_token++;
  try
    {
      if (owner != 0)
	{
	  spool = m_shared.begin ();
	  while (spool != m_shared.end () && spool->owner != 0 && spool->owner != owner)
	    {
	      ++spool;
	    }
	  if (spool == m_shared.end () || spool->owner != owner)
	    {
	      spool = m_shared.emplace (m_shared.begin ());
	      spool->owner = owner;
	      added_shared = true;
	    }
	}
      else if (shared)
	{
	  if (m_shared.empty () || m_shared.back ().owner != 0 || m_shared.back ().spool.size () >= DB_SECTORSIZE)
	    {
	      m_shared.emplace_back ();
	      added_shared = true;
	    }
	  spool = std::prev (m_shared.end ());
	}
      entry = m_payloads.try_emplace (token, m_heap_id).first;
    }
  catch (std::bad_alloc &)
    {
      if (added_shared)
	{
	  m_shared.erase (spool);
	}
      /* Called from a C request handler: convert instead of letting the exception terminate the server. */
      token = 0;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (payload));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  entry->second.type = type;
  entry->second.owner = owner;
  entry->second.data_length = data_length;
  entry->second.logical_length = logical_length;
  if (shared)
    {
      entry->second.in_shared = true;
      entry->second.shared = spool;
      entry->second.base = spool->spool.size ();
      spool->live++;
      if (owner == 0)
	{
	  m_shared_writer = token;
	}
    }
  return NO_ERROR;
}

int
internal_lob_upload_store::append (INT64 token, const char *data, int data_size)
{
  std::unique_lock<std::mutex> guard (m_mutex);
  auto found = m_payloads.find (token);
  bool move;
  int error = NO_ERROR;

  if (token <= 0 || data_size < 0 || (data == NULL && data_size > 0) || found == m_payloads.end ()
      || found->second.complete
      || found->second.received > DB_MAX_INTERNAL_LOB_LENGTH - data_size
      || (found->second.data_length >= 0 && found->second.received > found->second.data_length - data_size))
    {
      return stream_session_set_error ("invalid LOB upload chunk or token");
    }
  if (found->second.owner != 0)
    {
      /* one append () brings the whole value; use_count keeps the payload while m_mutex is free */
      payload &staged = found->second;

      if (staged.received > 0)
	{
	  return stream_session_set_error ("invalid LOB upload chunk or token");
	}
      staged.use_count++;
      guard.unlock ();
      error = append_blocks (staged, data, data_size);
      guard.lock ();
      staged.use_count--;
      if (error == NO_ERROR && staged.pending_erase)
	{
	  error = stream_session_set_error ("LOB upload was dropped while it was staged");
	}
      if (error != NO_ERROR)
	{
	  erase (m_payloads.find (token));
	  return error;
	}
      staged.received = data_size;
      return NO_ERROR;
    }
  /* only an upload of unknown length grows to a sector in a shared spool; it is copied out first */
  move = found->second.in_shared && found->second.received + data_size >= DB_SECTORSIZE;
  if (m_staged_bytes > INTERNAL_LOB_UPLOAD_MAX_STAGED_BYTES - data_size - (move ? found->second.received : 0))
    {
      return stream_session_set_error ("too many LOB uploads pending in this session; execute or close them");
    }

  if (move)
    {
      error = move_to_own_spool (found);
    }
  else if (found->second.in_shared
	   && found->second.base + found->second.received != found->second.shared->spool.size ())
    {
      error = stream_session_set_error ("non-contiguous LOB upload payload");
    }
  if (error == NO_ERROR)
    {
      error = append_to (found->second.in_shared ? found->second.shared->spool : found->second.spool, data, data_size);
    }
  if (error != NO_ERROR)
    {
      /* the part of the chunk already written goes with the payload's spool, or with its shared one later */
      erase (found);
      return error;
    }
  found->second.received += data_size;
  return NO_ERROR;
}

int
internal_lob_upload_store::end (INT64 token)
{
  std::lock_guard<std::mutex> guard (m_mutex);
  auto found = m_payloads.find (token);

  if (token <= 0 || found == m_payloads.end ()
      || (found->second.data_length >= 0 && found->second.received != found->second.data_length))
    {
      return stream_session_set_error ("cannot finish incomplete LOB upload");
    }
  if (found->second.data_length < 0)
    {
      found->second.data_length = found->second.received;
      found->second.logical_length = (found->second.type == DB_TYPE_BLOB)
				     ? found->second.received * 8 : found->second.received;
    }

  if (token == m_shared_writer)
    {
      m_shared_writer = 0;
    }
  found->second.complete = true;
  return NO_ERROR;
}

int
internal_lob_upload_store::abort (INT64 token)
{
  std::lock_guard<std::mutex> guard (m_mutex);
  auto found = m_payloads.find (token);

  if (token <= 0 || found == m_payloads.end ())
    {
      return stream_session_set_error ("cannot abort unknown LOB upload token");
    }
  if (found->second.use_count > 0)
    {
      /* A consume () for this token is reading its range on another thread; the erase waits for
       * it (pending_erase). */
      found->second.pending_erase = true;
      return NO_ERROR;
    }
  erase (found);
  return NO_ERROR;
}

int
internal_lob_upload_store::consume (THREAD_ENTRY *thread_p, INT64 token, const OID *class_oid, DB_TYPE expected_type,
				    INTERNAL_LOB_LOCATOR &locator)
{
  FILE_FIND_NTH_CURSOR cursor = FILE_FIND_NTH_CURSOR_INITIALIZER;
  internal_lob_spool_range range = { NULL, 0, 0, &cursor };
  block_reader blocks = { NULL, &cursor, NULL, -1 };
  DB_BIGINT data_length, logical_length;
  int error;

  {
    std::lock_guard<std::mutex> guard (m_mutex);
    auto found = m_payloads.find (token);
    if (token <= 0 || class_oid == NULL)
      {
	return stream_session_set_error ("invalid LOB upload consume arguments");
      }
    if (found == m_payloads.end ())
      {
	return stream_session_set_error ("LOB upload token does not belong to this session");
      }
    if (!found->second.complete)
      {
	return stream_session_set_error ("LOB upload is not complete");
      }
    if (found->second.type != expected_type)
      {
	return stream_session_set_error ("LOB upload type does not match the target value");
      }
    /* The staged payload stays: one token can be bound to several records of the same statement (UPDATE of
     * many rows, one value in two columns). */
    data_length = found->second.data_length;
    logical_length = found->second.logical_length;
    range.spool = found->second.in_shared ? &found->second.shared->spool : &found->second.spool;
    range.base = found->second.in_shared ? found->second.base : 0;
    range.length = found->second.received;
    if (found->second.owner != 0)
      {
	blocks.source = &found->second;
      }
    found->second.use_count++;
  }

  error = heap_internal_lob_insert_stream (thread_p, class_oid,
	  blocks.source != NULL ? read_blocks : internal_lob_spool_range_reader,
	  blocks.source != NULL ? (void *) &blocks : (void *) &range, data_length,
	  expected_type == DB_TYPE_BLOB ? logical_length : -1, &locator);
  if (blocks.plain != NULL)
    {
      db_private_free_and_init (thread_p, blocks.plain);
    }

  {
    std::lock_guard<std::mutex> guard (m_mutex);
    auto found = m_payloads.find (token);

    /* use_count kept this node pinned for the whole read above: a concurrent abort () or
     * release () could only have set pending_erase, never erased its staged range while it was being read. */
    if (found != m_payloads.end ())
      {
	found->second.use_count--;
	if (found->second.use_count == 0 && found->second.pending_erase)
	  {
	    erase (found);
	  }
      }
  }

  return error;
}

/*
 * abort_owner () - The query that staged payloads for its own rows ends: drop every one of them, consumed or not.
 */
void
internal_lob_upload_store::abort_owner (INT64 owner)
{
  std::lock_guard<std::mutex> guard (m_mutex);

  for (auto it = m_payloads.begin (); it != m_payloads.end ();)
    {
      if (owner == 0 || it->second.owner != owner)
	{
	  ++it;
	}
      else if (it->second.use_count > 0)
	{
	  it->second.pending_erase = true;
	  ++it;
	}
      else
	{
	  it = erase (it);
	}
    }
}

/*
 * release () - The statement that bound this token is closed: drop its payload now rather than with the next upload.
 *   A token already purged, or never staged, is not an error.
 */
int
internal_lob_upload_store::release (INT64 token)
{
  std::lock_guard<std::mutex> guard (m_mutex);
  auto found = m_payloads.find (token);

  if (token <= 0 || found == m_payloads.end ())
    {
      return NO_ERROR;
    }
  if (found->second.use_count > 0)
    {
      /* same deferred erase as abort () */
      found->second.pending_erase = true;
      return NO_ERROR;
    }
  erase (found);
  return NO_ERROR;
}

