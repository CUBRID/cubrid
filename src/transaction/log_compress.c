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
 * log_compress.c - log compression functions
 *
 * Note: Using lz4 library
 */

#ident "$Id$"

#include <string.h>
#include <assert.h>

#include "log_compress.h"
#include "error_manager.h"
#include "object_representation.h"
#include "storage_common.h"
#include "memory_alloc.h"
#include "perf_monitor.h"
#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/*
 * log_zip - compress(zip) log data into LOG_ZIP
 *   return: true on success, false on failure
 *   log_zip(in/out): LOG_ZIP structure allocated by log_zip_alloc
 *   length(in): length of given data
 *   data(in): log data to be compressed
 */
bool
log_zip (LOG_ZIP * log_zip, LOG_ZIP_SIZE_T length, const void *data)
{
  int zip_len = 0;
  LOG_ZIP_SIZE_T buf_size;
  bool compressed;
#if defined (SERVER_MODE) || defined (SA_MODE)
  PERF_UTIME_TRACKER time_track;
#endif

  assert (length > 0 && data != NULL);
  assert (log_zip != NULL);

  if (length > LZ4_MAX_INPUT_SIZE)
    {
      /* Can't compress beyonds max LZ4 max input size. */
      return false;
    }

  log_zip->data_length = 0;

  buf_size = LOG_ZIP_BUF_SIZE (LZ4, length);

  if (!log_zip_realloc_if_needed (*log_zip, buf_size))
    {
      return false;
    }

#if defined (SERVER_MODE) || defined (SA_MODE)
  PERF_UTIME_TRACKER_START (NULL, &time_track);
#endif

  compressed = false;

  /* save original data length */
  memcpy (log_zip->log_data, &length, sizeof (LOG_ZIP_SIZE_T));

  // *INDENT-OFF*
  zip_len =
    cubcompress::compress<cubcompress::LZ4> (data, length, log_zip->log_data + sizeof (LOG_ZIP_SIZE_T),
					     buf_size - sizeof (LOG_ZIP_SIZE_T));
  // *INDENT-ON*

  if (zip_len > 0)
    {
      log_zip->data_length = (LOG_ZIP_SIZE_T) zip_len + sizeof (LOG_ZIP_SIZE_T);
      /* if the compressed data length >= orginal length, then it means that compression failed */
      if (log_zip->data_length < length)
	{
	  compressed = true;
	}
    }

#if defined (SERVER_MODE) || defined (SA_MODE)
  PERF_UTIME_TRACKER_TIME (NULL, &time_track, PSTAT_LOG_LZ4_COMPRESS_TIME_COUNTERS);
#endif

  return compressed;
}

/*
 * log_unzip - decompress(unzip) log data into LOG_ZIP
 *   return: true on success, false on failure
 *   log_unzip(out): LOG_ZIP structure allocated by log_zip_alloc
 *   length(in): length of given data
 *   data(in): compressed log data
 */
bool
log_unzip (LOG_ZIP * log_unzip, LOG_ZIP_SIZE_T length, const void *data)
{
  int unzip_len;
  LOG_ZIP_SIZE_T buf_size;
  bool decompressed;
#if defined (SERVER_MODE) || defined (SA_MODE)
  PERF_UTIME_TRACKER time_track;
#endif

  assert (length > 0 && data != NULL);
  assert (log_unzip != NULL);

  /* get original legnth from the compressed data */
  memcpy (&buf_size, data, sizeof (LOG_ZIP_SIZE_T));

  if (buf_size <= 0)
    {
      return false;
    }

  length -= sizeof (LOG_ZIP_SIZE_T);

  if (!log_zip_realloc_if_needed (*log_unzip, buf_size))
    {
      return false;
    }

#if defined (SERVER_MODE) || defined (SA_MODE)
  PERF_UTIME_TRACKER_START (NULL, &time_track);
#endif

  decompressed = false;

  // *INDENT-OFF*
  unzip_len =
    cubcompress::decompress<cubcompress::LZ4> ((const char *) data + sizeof (LOG_ZIP_SIZE_T), length,
					       (char *) log_unzip->log_data, buf_size);
  // *INDENT-ON*
  if (unzip_len >= 0)
    {
      log_unzip->data_length = (LOG_ZIP_SIZE_T) unzip_len;
      /* if the uncompressed data length != original length, then it means that uncompression failed */
      if (unzip_len == buf_size)
	{
	  decompressed = true;
	}
    }

#if defined (SERVER_MODE) || defined (SA_MODE)
  PERF_UTIME_TRACKER_TIME (NULL, &time_track, PSTAT_LOG_LZ4_DECOMPRESS_TIME_COUNTERS);
#endif

  return decompressed;
}

/*
 * log_recdes_image_body_offset - offset of the record body in a logged record image
 *   return: offset of the body, or -1 if the data is not the image of a home record
 *   length(in): length of the data
 *   data(in): the record type (INT16) followed by the record, as log_append_undoredo_recdes logs it
 *
 * Note: The body is what follows the record header. The length of the header depends on its MVCC flags.
 */
static LOG_ZIP_SIZE_T
log_recdes_image_body_offset (LOG_ZIP_SIZE_T length, const void *data)
{
  INT16 type;
  int repid_and_flag_bits;
  LOG_ZIP_SIZE_T offset;

  if (length < (LOG_ZIP_SIZE_T) (sizeof (INT16) + OR_MVCC_REP_SIZE))
    {
      return -1;
    }

  memcpy (&type, data, sizeof (INT16));
  if (type != REC_HOME && type != REC_NEWHOME)
    {
      return -1;
    }

  /* the record follows the 2 bytes of its type, so its header is not aligned: read the flags from a copy */
  memcpy (&repid_and_flag_bits, (const char *) data + sizeof (INT16), OR_MVCC_REP_SIZE);
  offset = (LOG_ZIP_SIZE_T) sizeof (INT16) + OR_HEADER_SIZE (&repid_and_flag_bits);
  if (length < offset)
    {
      return -1;
    }

  return offset;
}

/*
 * log_diff - make log diff - redo data XORed with undo data
 *   return: true if the redo data was XORed, false if it was left as it is: the writer then logs it without the
 *           diff, and a reader takes it for a corrupted log
 *   rcvindex(in): recovery index of the log record
 *   undo_length(in): length of undo data
 *   undo_data(in): undo log data
 *   redo_length(in): length of redo data
 *   redo_data(in/out) redo log data; set as side effect
 *
 * Note: The same call on the result gives the redo data back: it is used both to make the diff and to read it.
 *
 *       A heap update logs the images of the record before and after the change. When the update changes the length
 *       of the record header (it adds the insert MVCCID and the previous version LSA to a record that vacuum
 *       cleaned), the whole body moves, and XORed from the first byte no byte of the body meets its old value. So
 *       when the undo data is the image of a home record, the record type and the header of the redo data are left
 *       as they are and the bodies are XORed from their first bytes. A reader finds the same offsets: the undo data
 *       is given as it is, and the header of the redo data was not XORed.
 */
bool
log_diff (LOG_RCVINDEX rcvindex, LOG_ZIP_SIZE_T undo_length, const void *undo_data, LOG_ZIP_SIZE_T redo_length,
	  void *redo_data)
{
  LOG_ZIP_SIZE_T i, size, undo_offset = 0, redo_offset = 0;
  unsigned char *p, *q;

  assert (undo_length > 0 && undo_data != NULL);
  assert (redo_length > 0 && redo_data != NULL);

  if (rcvindex == RVHF_UPDATE || rcvindex == RVHF_UPDATE_NOTIFY_VACUUM)
    {
      LOG_ZIP_SIZE_T undo_body_offset = log_recdes_image_body_offset (undo_length, undo_data);

      if (undo_body_offset > 0)
	{
	  redo_offset = log_recdes_image_body_offset (redo_length, redo_data);
	  if (redo_offset <= 0)
	    {
	      /* The new record is not a home record, so it has no body to XOR with. Such a record is the OID of the
	       * record moved elsewhere, too short to be diffed: the writer never gets here. A reader that gets here
	       * reads a corrupted log. */
	      return false;
	    }
	  undo_offset = undo_body_offset;
	}
    }

  size = MIN (undo_length - undo_offset, redo_length - redo_offset);

  /* redo = redo xor undo */
  p = (unsigned char *) redo_data + redo_offset;
  q = (unsigned char *) undo_data + undo_offset;
  for (i = 0; i < size; i++)
    {
      *(p++) ^= *(q++);
    }

  return true;
}

/* log_zip_realloc_if_needed - re-alloc the internal buffer, if needed, and adjust members
 *  return: true if operation succeeded regardless of whether the allocation was needed or not
 *  log_zip(in/out): structure to allocate members of
 *  new_size(in): new buffer to allocate, if the value is greater than the current buffer size, the buffer is re
 */
bool
log_zip_realloc_if_needed (LOG_ZIP & log_zip, LOG_ZIP_SIZE_T new_size)
{
  assert (new_size <= LZ4_MAX_INPUT_SIZE);

  if (new_size > 0 && new_size > log_zip.buf_size)
    {
      const LOG_ZIP_SIZE_T buf_size = LOG_ZIP_BUF_SIZE (LZ4, new_size);
      assert (buf_size <= LZ4_MAX_INPUT_SIZE);

#if defined (SERVER_MODE)
      const UINTPTR heap_id = (log_zip.heap_id != 0) ? log_zip.heap_id : shmem_heap_id_unlimited (SHMEM_ID_LOG_MGR);
#if !defined (NDEBUG)
      assert (workmem_thread_heap_owned_by_self (heap_id));
#endif
      char *log_data = (char *) memseg_realloc (heap_id, log_zip.log_data, buf_size);
      if (log_data == nullptr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) buf_size);
	  if (log_zip.log_data != nullptr)
	    {
	      memseg_free (heap_id, log_zip.log_data);
	    }
	}
#else
      char *log_data = (char *) shmem_realloc_unlimited (SHMEM_ID_LOG_MGR, log_zip.log_data, buf_size);
      if (log_data == nullptr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) buf_size);
	  shmem_free (log_zip.log_data);
	}
#endif
      log_zip.log_data = log_data;
      log_zip.buf_size = buf_size;
    }

  if (new_size > 0 && log_zip.log_data == nullptr)
    {
      log_zip.data_length = 0;
      log_zip.buf_size = 0;
      return false;
    }

  return true;
}

/*
 * log_zip_alloc_on - allocate LOG_ZIP structure on the given heap
 *   return: LOG_ZIP structure or NULL if error
 *   heap_id(in): owning heap id in SERVER_MODE (0 defaults to SHMEM_ID_LOG_MGR)
 *   size(in): log_zip data buffer to be allocated
 */
LOG_ZIP *
log_zip_alloc_on (UINTPTR heap_id, LOG_ZIP_SIZE_T size)
{
  LOG_ZIP *log_zip = NULL;

  assert (size <= LZ4_MAX_INPUT_SIZE);

#if defined (SERVER_MODE)
  const UINTPTR owner_heap = (heap_id != 0) ? heap_id : shmem_heap_id_unlimited (SHMEM_ID_LOG_MGR);
  log_zip = (LOG_ZIP *) memseg_alloc (owner_heap, sizeof (LOG_ZIP));
#else
  (void) heap_id;
  const UINTPTR owner_heap = 0;
  log_zip = (LOG_ZIP *) shmem_alloc_unlimited (SHMEM_ID_LOG_MGR, sizeof (LOG_ZIP));
#endif
  if (log_zip == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (LOG_ZIP));

      return NULL;
    }
  placement_new (log_zip);
  log_zip->heap_id = owner_heap;

  if (!log_zip_realloc_if_needed (*log_zip, size))
    {
      log_zip_free (log_zip);
      return nullptr;
    }

  return log_zip;
}

/*
 * log_zip_alloc - allocate LOG_ZIP structure on shared LOG_MGR heap
 *   return: LOG_ZIP structure or NULL if error
 *   size(in): log_zip data buffer to be allocated
 */
LOG_ZIP *
log_zip_alloc (LOG_ZIP_SIZE_T size)
{
  return log_zip_alloc_on (shmem_heap_id_unlimited (SHMEM_ID_LOG_MGR), size);
}

void
log_zip_free_data (LOG_ZIP & log_zip)
{
  if (log_zip.log_data != nullptr)
    {
#if defined (SERVER_MODE)
      const UINTPTR heap_id = (log_zip.heap_id != 0) ? log_zip.heap_id : shmem_heap_id_unlimited (SHMEM_ID_LOG_MGR);
#if !defined (NDEBUG)
      assert (workmem_thread_heap_owned_by_self (heap_id));
#endif
      memseg_free (heap_id, log_zip.log_data);
      log_zip.log_data = nullptr;
#else
      shmem_free_and_init (log_zip.log_data);
#endif
      log_zip.buf_size = 0;
      log_zip.data_length = 0;
    }
}

/*
 * log_zip_free - free LOG_ZIP structure
 *   return: none
 *   log_zip(in): LOG_ZIP structure to be freed
 */
void
log_zip_free (LOG_ZIP * log_zip)
{
  assert (log_zip != NULL);
#if defined (SERVER_MODE)
  const UINTPTR heap_id = (log_zip->heap_id != 0) ? log_zip->heap_id : shmem_heap_id_unlimited (SHMEM_ID_LOG_MGR);
  log_zip_free_data (*log_zip);
  // *INDENT-OFF*
  log_zip->~log_zip ();
  // *INDENT-ON*
#if !defined (NDEBUG)
  assert (workmem_thread_heap_owned_by_self (heap_id));
#endif
  memseg_free (heap_id, log_zip);
#else
  log_zip_free_data (*log_zip);
  // *INDENT-OFF*
  log_zip->~log_zip ();
  // *INDENT-ON*
  shmem_free_and_init (log_zip);
#endif
}
