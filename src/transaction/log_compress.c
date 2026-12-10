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

/* the words log_diff_recdes_split_lengths probes before the tail */
#define LOG_DIFF_PROBE_COUNT 8
/* the least tail that log_diff_recdes_split_lengths takes when the headers have the same length: the tail must save
 * more than the lengths after the redo data and the record type and flags that are not XORed */
#define LOG_DIFF_SPLIT_MIN_SUFFIX_LENGTH (2 * LOG_DIFF_SPLIT_LENGTHS_SIZE)

/*
 * log_diff_count_equal_backward - count the bytes that two ranges have in common, going back from their ends
 *   return: number of bytes, at most max_length
 *   p_end(in): end of the first range
 *   q_end(in): end of the second range
 *   max_length(in): the most bytes to look at
 *
 * Note: It compares 8 bytes at a time while they are equal, and then the bytes one by one.
 */
static LOG_ZIP_SIZE_T
log_diff_count_equal_backward (const unsigned char *p_end, const unsigned char *q_end, LOG_ZIP_SIZE_T max_length)
{
  LOG_ZIP_SIZE_T length = 0;
  UINT64 x, y;

  while (length + (LOG_ZIP_SIZE_T) sizeof (UINT64) <= max_length)
    {
      memcpy (&x, p_end - length - sizeof (UINT64), sizeof (UINT64));
      memcpy (&y, q_end - length - sizeof (UINT64), sizeof (UINT64));
      if (x != y)
	{
	  break;
	}
      length += (LOG_ZIP_SIZE_T) sizeof (UINT64);
    }
  while (length < max_length && *(p_end - length - 1) == *(q_end - length - 1))
    {
      length++;
    }

  return length;
}

/*
 * log_diff_recdes_split_lengths - find how the diff of two record images must be made
 *   return: true if log_diff_recdes_split must be used with the lengths it gives, false if log_diff must be used
 *   undo_length(in): length of undo data
 *   undo_data(in): undo log data, the image of the record before the change
 *   redo_length(in): length of redo data
 *   redo_data(in): redo log data, the image of the record after the change
 *   suffix_length(out): length of the tail that the two records end with
 *   middle_length(out): length of the part before the tail that is at the same offsets in both records
 *
 * Note: An update changes a record in the columns it sets. The bytes before the first change are at the same
 *       distance from the start of the body in both records, and the bytes after the last change at the same
 *       distance from the end. log_diff XORs from the first byte, so it makes both parts zero only when the
 *       header and the record keep their lengths. An MVCC update of a record that vacuum cleaned adds the insert
 *       MVCCID and the previous version LSA to the header, so the body moves, and a column that changes its length
 *       moves the bytes after it.
 *       The tail is counted from the ends of the records until the first byte that differs.
 *       When an update changes two places, the bytes between them have moved by the length change of the first
 *       place and of the header. If the two cancel out (the header grows by 16 bytes and the first column shrinks
 *       by 16 bytes), those bytes are at the same offsets in both records, where log_diff finds them. So a few words
 *       before the tail are probed: if more of them are at the same offsets than at the same distances from the
 *       start of the body, the body before the tail is XORed at the same offsets (the middle), else from the start
 *       of the body.
 *       The probes lie where both records hold the words, at the same offsets and at the same distances from the
 *       start of the body.
 *       log_diff is kept when the two records have the same layout (headers and records of the same lengths), when
 *       the headers have the same length and the tail is too short to pay for the lengths that log_diff_recdes_split
 *       adds, and when the probes do not find more words at the same distances from the start of the body than at
 *       the same offsets while the records have the same length (log_diff_recdes_split would make the same zeros as
 *       log_diff) or the redo body before the tail is longer than the undo record (no middle fits in the undo).
 */
bool
log_diff_recdes_split_lengths (LOG_ZIP_SIZE_T undo_length, const void *undo_data, LOG_ZIP_SIZE_T redo_length,
			       const void *redo_data, LOG_ZIP_SIZE_T * suffix_length, LOG_ZIP_SIZE_T * middle_length)
{
  LOG_ZIP_SIZE_T undo_offset, redo_offset, rest, body_start, probe_end, pos, k, same_offset, same_body;
  const unsigned char *undo_p, *redo_p;

  assert (undo_length > 0 && undo_data != NULL);
  assert (redo_length > 0 && redo_data != NULL);
  assert (suffix_length != NULL && middle_length != NULL);

  undo_offset = log_recdes_image_body_offset (undo_length, undo_data);
  redo_offset = log_recdes_image_body_offset (redo_length, redo_data);
  if (undo_offset <= 0 || redo_offset <= 0)
    {
      return false;
    }

  if (undo_offset == redo_offset && undo_length == redo_length)
    {
      return false;
    }

  undo_p = (const unsigned char *) undo_data;
  redo_p = (const unsigned char *) redo_data;

  *suffix_length = log_diff_count_equal_backward (undo_p + undo_length, redo_p + redo_length,
						  MIN (undo_length - undo_offset, redo_length - redo_offset));
  *middle_length = 0;

  if (undo_offset == redo_offset)
    {
      /* the same offsets are the same distances from the start of the body */
      return *suffix_length > LOG_DIFF_SPLIT_MIN_SUFFIX_LENGTH;
    }

  /* the redo body before the tail ends at rest; the probes must lie in both records, at the same offsets and at
   * the same distances from the start of the body */
  rest = redo_length - *suffix_length;
  body_start = MAX (undo_offset, redo_offset);
  probe_end = MIN (rest, MIN (undo_length, redo_offset + (undo_length - undo_offset)));
  if (probe_end - body_start < (LOG_ZIP_SIZE_T) sizeof (UINT64))
    {
      return true;
    }

  /* probe a few words before the tail: are they at the same offsets, or at the same distances from the body? */
  same_offset = 0;
  same_body = 0;
  for (k = 1; k <= LOG_DIFF_PROBE_COUNT; k++)
    {
      pos = body_start + (probe_end - body_start - (LOG_ZIP_SIZE_T) sizeof (UINT64)) * k / (LOG_DIFF_PROBE_COUNT + 1);
      same_offset += (memcmp (undo_p + pos, redo_p + pos, sizeof (UINT64)) == 0);
      same_body += (memcmp (undo_p + undo_offset + (pos - redo_offset), redo_p + pos, sizeof (UINT64)) == 0);
    }
  if (same_offset < same_body)
    {
      return true;
    }

  if (undo_length == redo_length || rest > undo_length)
    {
      /* records of the same length: the tail by the ends is the tail by the offsets, and log_diff makes the same
       * zeros without the lengths; a redo body longer than the undo: no middle fits in the undo, and log_diff keeps
       * the bytes at the same offsets */
      return false;
    }

  if (same_offset == same_body)
    {
      return true;
    }

  /* the bytes before the tail are XORed at the same offsets, as log_diff does */
  *middle_length = rest - body_start;

  return true;
}

/*
 * log_diff_recdes_split - make log diff of two record images - the front XORed by the starts of the bodies,
 *                         the middle by the offsets, the tail by the ends of the records
 *   return: true, or false if the data are not images of home records that the lengths fit
 *   undo_length(in): length of undo data
 *   undo_data(in): undo log data, the image of the record before the change
 *   redo_length(in): length of redo data
 *   redo_data(in/out): redo log data, the image of the record after the change; set as side effect
 *   suffix_length(in): length of the tail, from log_diff_recdes_split_lengths
 *   middle_length(in): length of the middle, from log_diff_recdes_split_lengths
 *
 * Note: The redo data is cut in parts, and each is XORed with the undo data:
 *       - the header after the representation id and its flags, with the same bytes of the undo header, as far as
 *         the shorter of the two headers goes;
 *       - the body up to the middle, with the undo body from its first byte;
 *       - the middle, the middle_length bytes before the tail, with the undo bytes at the same offsets;
 *       - the tail, the last suffix_length bytes, with the last suffix_length bytes of the undo data.
 *       The record type and the representation id with its flags are left as they are: they give the length of the
 *       header to the reader. A redo byte is XORed at most once, with an undo byte that depends only on the lengths,
 *       so the same call on the result gives the redo data back: it is used both to make the diff and to read it.
 *       The writer puts the two lengths after the redo data, and LOG_DIFF_SPLIT_LEN_FLAG on the redo length tells
 *       the reader to take them from there (log_diff_restore_redo).
 */
bool
log_diff_recdes_split (LOG_ZIP_SIZE_T undo_length, const void *undo_data, LOG_ZIP_SIZE_T redo_length,
		       void *redo_data, LOG_ZIP_SIZE_T suffix_length, LOG_ZIP_SIZE_T middle_length)
{
  LOG_ZIP_SIZE_T i, front_length, middle_start, undo_offset, redo_offset, undo_body_length, redo_body_length;
  const LOG_ZIP_SIZE_T flags_end = (LOG_ZIP_SIZE_T) (sizeof (INT16) + OR_MVCC_REP_SIZE);
  unsigned char *p;
  const unsigned char *q;

  assert (undo_length > 0 && undo_data != NULL);
  assert (redo_length > 0 && redo_data != NULL);

  undo_offset = log_recdes_image_body_offset (undo_length, undo_data);
  redo_offset = log_recdes_image_body_offset (redo_length, redo_data);
  if (undo_offset <= 0 || redo_offset <= 0)
    {
      return false;
    }

  undo_body_length = undo_length - undo_offset;
  redo_body_length = redo_length - redo_offset;
  if (suffix_length < 0 || suffix_length > MIN (undo_body_length, redo_body_length) || middle_length < 0
      || middle_length > redo_body_length - suffix_length
      || (middle_length > 0 && redo_length - suffix_length > undo_length))
    {
      return false;
    }

  p = (unsigned char *) redo_data;
  q = (const unsigned char *) undo_data;

  /* the header, after the flags that give its length */
  for (i = flags_end; i < MIN (undo_offset, redo_offset); i++)
    {
      p[i] ^= q[i];
    }

  /* the body up to the middle, by the starts of the bodies */
  front_length = MIN (redo_body_length - suffix_length - middle_length, undo_body_length);
  for (i = 0; i < front_length; i++)
    {
      p[redo_offset + i] ^= q[undo_offset + i];
    }

  /* the middle, by the offsets */
  middle_start = redo_length - suffix_length - middle_length;
  for (i = middle_start; i < middle_start + middle_length; i++)
    {
      p[i] ^= q[i];
    }

  /* the tail, by the ends of the records */
  p += redo_length - suffix_length;
  q += undo_length - suffix_length;
  for (i = 0; i < suffix_length; i++)
    {
      p[i] ^= q[i];
    }

  return true;
}

/*
 * log_diff_restore_redo - give back the redo data of a diff undoredo record
 *   return: the length of the redo data, or -1 if the data does not hold what the writer put there
 *   undo_length(in): length of undo data
 *   undo_data(in): undo log data
 *   redo_length(in): length of the unzipped redo data
 *   redo_data(in/out): the unzipped redo data; the redo data as it was before the diff, as side effect
 *   is_split(in): the redo length had LOG_DIFF_SPLIT_LEN_FLAG (DIFF_SPLIT_CHECK)
 */
LOG_ZIP_SIZE_T
log_diff_restore_redo (LOG_ZIP_SIZE_T undo_length, const void *undo_data, LOG_ZIP_SIZE_T redo_length,
		       void *redo_data, bool is_split)
{
  INT32 lengths[2];

  if (!is_split)
    {
      (void) log_diff (undo_length, undo_data, redo_length, redo_data);
      return redo_length;
    }

  if (redo_length <= (LOG_ZIP_SIZE_T) LOG_DIFF_SPLIT_LENGTHS_SIZE)
    {
      assert (false);
      return -1;
    }

  /* the length of the tail and of the middle follow the redo data */
  redo_length -= (LOG_ZIP_SIZE_T) LOG_DIFF_SPLIT_LENGTHS_SIZE;
  memcpy (lengths, (char *) redo_data + redo_length, LOG_DIFF_SPLIT_LENGTHS_SIZE);

  if (!log_diff_recdes_split (undo_length, undo_data, redo_length, redo_data, lengths[0], lengths[1]))
    {
      assert (false);
      return -1;
    }

  return redo_length;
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
