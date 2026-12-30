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
 * es_posix.h - header for posix fs supports (at server)
 */

#ifndef _ES_POSIX_H_
#define _ES_POSIX_H_

#include <sys/types.h>

#include "es_common.h"

#if defined (WINDOWS)
#define ES_PATH_SEPARATOR    "\\"
#else
#define ES_PATH_SEPARATOR    "/"
#endif

#define ES_POSIX_HASH1		(769)
#define ES_POSIX_HASH2		(381)

/*
 * Directory layout under the lob base path:
 *   ces_temp_NNN/ces_temp.<key>              new files; swept at boot/shutdown
 *   <h>_<v>_<f>_<attr>/ces_NNN/<meta>.<key>  files written through the server heap path (per table attribute)
 *   ces_NNN/<meta>.<key>                     permanent files migrated from older versions, and files written through
 *                                            the client (e.g. a table with a trigger) until the server puts them into
 *                                            the directory of the table attribute (heap_relocate_workspace_lobs ())
 * The transient dir prefix must not be a prefix of any permanent dir name, because the sweep removes every
 * base-level dir that starts with it.
 */
#define ES_POSIX_TEMP_DIR_PREFIX	"ces_temp_"
#define ES_POSIX_TEMP_FILE_PREFIX	"ces_temp"
#define ES_POSIX_DIR_PREFIX		"ces_"

extern int es_posix_init (const char *base_path);
extern void es_posix_final (void);

#if defined (SA_MODE) || defined (SERVER_MODE)
extern char es_base_dir[PATH_MAX];

extern int xes_posix_create_file (char *new_path);
extern ssize_t xes_posix_write_file (const char *path, const void *buf, size_t count, off_t offset);
extern ssize_t xes_posix_read_file (const char *path, void *buf, size_t count, off_t offset);
extern int xes_posix_delete_file (const char *path);
extern int xes_posix_delete_file_if_exists (const char *path);
extern int xes_posix_copy_file (const char *src_path, char *metaname, char *new_path);
extern int xes_posix_copy_file_with_prefix (const char *src_path, char *metaname, const char *prefix, char *new_path);
extern int xes_posix_rename_file (const char *src_path, const char *metaname, char *new_path);
extern int xes_posix_move_file (const char *src_path, const char *dest_path);
extern int xes_posix_move_file_with_prefix (const char *src_path, const char *metaname, const char *prefix,
					    char *new_path);
extern int es_make_lob_dir_name (char *buf, size_t size, int hpgid, int volid, int fileid, int attrid);
extern off_t xes_posix_get_file_size (const char *path);
#endif /* SA_MODE || SERVER_MODE */

extern int es_local_read_file (const char *path, void *buf, size_t count, off_t offset);
extern off_t es_local_get_file_size (const char *path);
extern int es_make_dirs (const char *dirname1, const char *dirname2);

#endif /* _ES_POSIX_H_ */
