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
 * log_compress.h - log compression functions
 *
 * Note: Using lz4 library
 */

#ifndef _LOG_COMPRESS_H_
#define _LOG_COMPRESS_H_

#ident "$Id$"

#include "compressor.hpp"

/*
 * The length of zipped log data is stored with flags in its two highest bits:
 *   LOG_ZIP_LEN_FLAG - the data is zipped.
 *   LOG_DIFF_SPLIT_LEN_FLAG - only on the redo length of a diff undoredo record, together with LOG_ZIP_LEN_FLAG:
 *     the redo data was XORed with the undo data by log_diff_recdes_split, not from the first byte (log_diff),
 *     and the lengths of the tail and of the middle it used follow the redo data, as two INT32
 *     (LOG_DIFF_SPLIT_LENGTHS_SIZE).
 * log_zip does not zip data whose zipped length would not fit under the flags.
 */
#define LOG_ZIP_LEN_FLAG                  0x80000000
#define LOG_DIFF_SPLIT_LEN_FLAG           0x40000000
#define LOG_ZIP_LEN_MAX                   0x3FFFFFFF
#define LOG_DIFF_SPLIT_LENGTHS_SIZE       ((int) (2 * sizeof (INT32)))

#define MAKE_ZIP_LEN(length)                                                  \
         ((length) | LOG_ZIP_LEN_FLAG)

#define GET_ZIP_LEN(length)                                                   \
         ((length) & ~(LOG_ZIP_LEN_FLAG | LOG_DIFF_SPLIT_LEN_FLAG))

#define ZIP_CHECK(length)                                                     \
         (((length) & LOG_ZIP_LEN_FLAG) ? true : false)

#define MAKE_DIFF_SPLIT_ZIP_LEN(length)                                       \
         ((length) | LOG_ZIP_LEN_FLAG | LOG_DIFF_SPLIT_LEN_FLAG)

#define DIFF_SPLIT_CHECK(length)                                              \
         ((((length) & (LOG_ZIP_LEN_FLAG | LOG_DIFF_SPLIT_LEN_FLAG))         \
           == (LOG_ZIP_LEN_FLAG | LOG_DIFF_SPLIT_LEN_FLAG)) ? true : false)

/* plus compression overhead to log_zip data size */
#define LOG_ZIP_BUF_SIZE(type, length) \
        (cubcompress::bound<cubcompress::type> (length) + sizeof (LOG_ZIP_SIZE_T))

#define LOG_ZIP_SIZE_T int

/*
 * Compressed(zipped) log structure
 */
typedef struct log_zip LOG_ZIP;

struct log_zip
{
  LOG_ZIP_SIZE_T data_length = 0;	/* length of stored (compressed/uncompressed)log_zip data */
  LOG_ZIP_SIZE_T buf_size = 0;	/* size of log_zip data buffer */
  char *log_data = nullptr;	/* compressed/uncompressed log_zip data (used as data buffer) */

  // *INDENT-OFF*
  log_zip () = default;
  log_zip (const log_zip &) = delete;
  log_zip (log_zip &&) = delete;

  log_zip & operator= (const log_zip &) = delete;
  log_zip & operator= (log_zip &&) = delete;
  // *INDENT-ON*
};

extern LOG_ZIP *log_zip_alloc (LOG_ZIP_SIZE_T size);
extern bool log_zip_realloc_if_needed (LOG_ZIP & log_zip, LOG_ZIP_SIZE_T new_size);
extern void log_zip_free_data (LOG_ZIP & log_zip);
extern void log_zip_free (LOG_ZIP * log_zip);

extern bool log_zip (LOG_ZIP * log_zip, LOG_ZIP_SIZE_T length, const void *data);
extern bool log_unzip (LOG_ZIP * log_unzip, LOG_ZIP_SIZE_T length, const void *data);
extern bool log_diff (LOG_ZIP_SIZE_T undo_length, const void *undo_data, LOG_ZIP_SIZE_T redo_length, void *redo_data);
extern bool log_diff_recdes_split_lengths (LOG_ZIP_SIZE_T undo_length, const void *undo_data,
					   LOG_ZIP_SIZE_T redo_length, const void *redo_data,
					   LOG_ZIP_SIZE_T * suffix_length, LOG_ZIP_SIZE_T * middle_length);
extern bool log_diff_recdes_split (LOG_ZIP_SIZE_T undo_length, const void *undo_data, LOG_ZIP_SIZE_T redo_length,
				   void *redo_data, LOG_ZIP_SIZE_T suffix_length, LOG_ZIP_SIZE_T middle_length);
extern LOG_ZIP_SIZE_T log_diff_restore_redo (LOG_ZIP_SIZE_T undo_length, const void *undo_data,
					     LOG_ZIP_SIZE_T redo_length, void *redo_data, bool is_split);

#endif /* _LOG_COMPRESS_H_ */
