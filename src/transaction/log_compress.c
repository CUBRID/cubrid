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
      /* a zipped length is stored with flags in its highest bits, see LOG_ZIP_LEN_MAX */
      if (log_zip->data_length < length && log_zip->data_length <= LOG_ZIP_LEN_MAX)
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
 * log_diff - make log diff - redo data XORed with undo data
 *   return: true
 *   undo_length(in): length of undo data
 *   undo_data(in): undo log data
 *   redo_length(in): length of redo data
 *   redo_data(in/out) redo log data; set as side effect
 */
bool
log_diff (LOG_ZIP_SIZE_T undo_length, const void *undo_data, LOG_ZIP_SIZE_T redo_length, void *redo_data)
{
  LOG_ZIP_SIZE_T i, size;
  unsigned char *p, *q;

  assert (undo_length > 0 && undo_data != NULL);
  assert (redo_length > 0 && redo_data != NULL);

  size = MIN (undo_length, redo_length);

  /* redo = redo xor undo */
  p = (unsigned char *) redo_data;
  q = (unsigned char *) undo_data;
  for (i = 0; i < size; i++)
    {
      *(p++) ^= *(q++);
    }

  return true;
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
 * log_diff_count_words - count the 8 byte words in which two byte ranges differ
 *   return: number of words that differ; the bytes after the last whole word count as one word
 *   p(in): first range
 *   q(in): second range
 *   length(in): length of both ranges
 *
 * Note: It tells how much of an XOR of the two ranges would not be zero. It runs for every update that changes the
 *       length of the record header, so it compares a word at a time and does not count the bytes.
 */
static LOG_ZIP_SIZE_T
log_diff_count_words (const unsigned char *p, const unsigned char *q, LOG_ZIP_SIZE_T length)
{
  LOG_ZIP_SIZE_T i, count = 0;
  UINT64 x, y;

  for (i = 0; i + (LOG_ZIP_SIZE_T) sizeof (UINT64) <= length; i += (LOG_ZIP_SIZE_T) sizeof (UINT64))
    {
      memcpy (&x, p + i, sizeof (UINT64));
      memcpy (&y, q + i, sizeof (UINT64));
      count += (x != y);
    }
  if (i < length && memcmp (p + i, q + i, length - i) != 0)
    {
      count++;
    }

  return count;
}

/*
 * log_diff_can_align_recdes_body - tell whether the diff of two record images must be made body to body
 *   return: true if log_diff_recdes_body must be used, false if log_diff must be used
 *   undo_length(in): length of undo data
 *   undo_data(in): undo log data, the image of the record before the change
 *   redo_length(in): length of redo data
 *   redo_data(in): redo log data, the image of the record after the change
 *
 * Note: Both must be images of a home record, and their headers must differ in length. With headers of the same
 *       length log_diff already XORs body to body.
 *       Headers of different lengths do not always mean that body to body is the better way. When the update also
 *       changes the length of a variable column by the opposite amount (the header grows by 16 bytes and the column
 *       shrinks by 16 bytes), the columns after it stay where they were and log_diff makes them zero. So what each
 *       way would leave is counted, in words of 8 bytes, and body to body is taken only if it leaves less. With the
 *       same count log_diff is taken, the redo data is then what it was before body to body existed.
 *       The redo bytes that a way does not XOR (the record type and the header for body to body, and for both the
 *       bytes after the end of the undo data) are counted as left, whatever they hold.
 */
bool
log_diff_can_align_recdes_body (LOG_ZIP_SIZE_T undo_length, const void *undo_data, LOG_ZIP_SIZE_T redo_length,
				const void *redo_data)
{
  LOG_ZIP_SIZE_T size, undo_offset, redo_offset;
  LOG_ZIP_SIZE_T left_first_byte, left_body;
  const unsigned char *undo_p, *redo_p;
  const LOG_ZIP_SIZE_T word_size = (LOG_ZIP_SIZE_T) sizeof (UINT64);

  assert (undo_length > 0 && undo_data != NULL);
  assert (redo_length > 0 && redo_data != NULL);

  undo_offset = log_recdes_image_body_offset (undo_length, undo_data);
  redo_offset = log_recdes_image_body_offset (redo_length, redo_data);

  if (undo_offset <= 0 || redo_offset <= 0 || undo_offset == redo_offset)
    {
      return false;
    }

  undo_p = (const unsigned char *) undo_data;
  redo_p = (const unsigned char *) redo_data;

  /* log_diff: XOR from the first byte */
  size = MIN (undo_length, redo_length);
  left_first_byte = log_diff_count_words (undo_p, redo_p, size) + (redo_length - size + word_size - 1) / word_size;

  /* log_diff_recdes_body: the record type and the header stay as they are, the body is XORed with the undo body */
  size = MIN (undo_length - undo_offset, redo_length - redo_offset);
  left_body = (log_diff_count_words (undo_p + undo_offset, redo_p + redo_offset, size)
	       + (redo_length - size + word_size - 1) / word_size);

  return left_body < left_first_byte;
}

/*
 * log_diff_recdes_body - make log diff of two record images - redo body XORed with undo body
 *   return: true
 *   undo_length(in): length of undo data
 *   undo_data(in): undo log data, the image of the record before the change
 *   redo_length(in): length of redo data
 *   redo_data(in/out): redo log data, the image of the record after the change; set as side effect
 *
 * Note: An update that changes the length of the record header (it adds the insert MVCCID and the previous version
 *       LSA to a record that vacuum cleaned) moves the whole body. XORed from the first byte, as log_diff does, no
 *       byte of the body meets its old value and the redo data does not shrink. Here the record type and the header
 *       of the redo data are left as they are, and the body is XORed with the undo body from their first bytes.
 *       The header of the redo data is not XORed, so the same call on the result gives the redo data back: it is used
 *       both to make the diff and to read it. A redo length with LOG_DIFF_BODY_ALIGNED_LEN_FLAG tells it was used.
 */
bool
log_diff_recdes_body (LOG_ZIP_SIZE_T undo_length, const void *undo_data, LOG_ZIP_SIZE_T redo_length, void *redo_data)
{
  LOG_ZIP_SIZE_T i, size, undo_offset, redo_offset;
  unsigned char *p, *q;

  assert (undo_length > 0 && undo_data != NULL);
  assert (redo_length > 0 && redo_data != NULL);

  undo_offset = log_recdes_image_body_offset (undo_length, undo_data);
  redo_offset = log_recdes_image_body_offset (redo_length, redo_data);
  if (undo_offset <= 0 || redo_offset <= 0)
    {
      assert (false);
      return false;
    }

  size = MIN (undo_length - undo_offset, redo_length - redo_offset);

  /* redo body = redo body xor undo body */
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

      log_zip.log_data = (char *) realloc (log_zip.log_data, buf_size);
      if (log_zip.log_data == nullptr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) buf_size);
	}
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
 * log_zip_alloc - allocate LOG_ZIP structure
 *   return: LOG_ZIP structure or NULL if error
 *   length(in): log_zip data buffer to be allocated
 *
 * Note:
 */
LOG_ZIP *
log_zip_alloc (LOG_ZIP_SIZE_T size)
{
  LOG_ZIP *log_zip = NULL;

  assert (size <= LZ4_MAX_INPUT_SIZE);

  log_zip = (LOG_ZIP *) malloc (sizeof (LOG_ZIP));
  if (log_zip == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (LOG_ZIP));

      return NULL;
    }
  log_zip->data_length = 0;
  log_zip->buf_size = 0;
  log_zip->log_data = nullptr;

  if (!log_zip_realloc_if_needed (*log_zip, size))
    {
      free_and_init (log_zip);
      return nullptr;
    }

  return log_zip;
}

void
log_zip_free_data (LOG_ZIP & log_zip)
{
  if (log_zip.log_data != nullptr)
    {
      free_and_init (log_zip.log_data);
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
  log_zip_free_data (*log_zip);
  free_and_init (log_zip);
}
