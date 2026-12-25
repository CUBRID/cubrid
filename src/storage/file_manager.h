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
 * file_manager.h - interface for file manager
 */

#ifndef _FILE_MANAGER_H_
#define _FILE_MANAGER_H_

#ident "$Id$"

#include "config.h"

#include "storage_common.h"
#include "disk_manager.h"
#include "log_manager.h"
#include "oid.h"
#include "page_buffer.h"
#include "tde.h"

typedef enum
{
  FILE_TRACKER,
  FILE_HEAP,
  FILE_HEAP_REUSE_SLOTS,
  FILE_MULTIPAGE_OBJECT_HEAP,
  FILE_BTREE,
  FILE_BTREE_OVERFLOW_KEY,
  FILE_EXTENDIBLE_HASH,
  FILE_EXTENDIBLE_HASH_DIRECTORY,
  FILE_CATALOG,
  FILE_DROPPED_FILES,
  FILE_VACUUM_DATA,
  FILE_QUERY_AREA,
  FILE_TEMP,
  FILE_OOS,
  FILE_INTERNAL_LOB,
  FILE_UNKNOWN_TYPE,
  FILE_LAST = FILE_UNKNOWN_TYPE
} FILE_TYPE;

/* What file_probe_heap_header () finds for a file id that may no longer be a heap's */
typedef enum
{
  FILE_HEAP_HEADER_FOUND,	/* a permanent heap file with its header page */
  FILE_HEAP_HEADER_GONE,	/* no such file any more (destroyed), or not a permanent heap file */
  FILE_HEAP_HEADER_UNKNOWN	/* cannot tell now: no header page yet, or the file header is latched by someone else */
} FILE_HEAP_HEADER_STATE;

/* What file_probe_heap_sectors () finds for the file of a heap whose page the caller holds */
typedef enum
{
  FILE_HEAP_SECTORS_BUSY,	/* cannot tell now: the file header is latched by someone else, or no header page yet */
  FILE_HEAP_SECTORS_GONE,	/* the file id names no permanent heap file with this header page any more (dropped) */
  FILE_HEAP_SECTORS_COLLECTED	/* the sectors with an allocated page are collected */
} FILE_HEAP_SECTORS_STATE;

/* What file_probe_heap_page () finds for a page and a heap file */
typedef enum
{
  FILE_HEAP_PAGE_OWNED,		/* the page is one of the heap file's user pages */
  FILE_HEAP_PAGE_NOT_OWNED,	/* it is not, or the file id names no permanent heap file any more */
  FILE_HEAP_PAGE_BUSY		/* cannot tell now: the file header is latched by someone else */
} FILE_HEAP_PAGE_STATE;

/* Set a vfid with values of volid and fileid */
#define VFID_SET(vfid_ptr, volid_value, fileid_value) \
  do { \
    (vfid_ptr)->volid  = (volid_value); \
    (vfid_ptr)->fileid = (fileid_value); \
  } while (0)

/* Set the vpid to an invalid one */
#define VFID_SET_NULL(vfid_ptr) \
  VFID_SET (vfid_ptr, NULL_VOLID, NULL_FILEID)

/* Copy a vfid1 with the values of another vfid2 */
#define VFID_COPY(vfid_ptr1, vfid_ptr2) \
  *(vfid_ptr1) = *(vfid_ptr2)

#define VFID_ISNULL(vfid_ptr) \
  ((vfid_ptr)->fileid == NULL_FILEID)

#define VFID_EQ(vfid_ptr1, vfid_ptr2) \
  ((vfid_ptr1) == (vfid_ptr2) \
   || ((vfid_ptr1)->fileid == (vfid_ptr2)->fileid \
       && (vfid_ptr1)->volid  == (vfid_ptr2)->volid))

/* Heap file descriptor */
typedef struct file_heap_des FILE_HEAP_DES;
struct file_heap_des
{
  OID class_oid;
  HFID hfid;
};

/* Overflow heap file descriptor */
typedef struct file_ovf_heap_des FILE_OVF_HEAP_DES;
struct file_ovf_heap_des
{
  HFID hfid;
  OID class_oid;
};

/* OOS file descriptor */
typedef struct file_oos_des FILE_OOS_DES;
struct file_oos_des
{
  HFID hfid;
  OID class_oid;
};

/* Btree file descriptor */
typedef struct file_btree_des FILE_BTREE_DES;
struct file_btree_des
{
  OID class_oid;
  int attr_id;
};

/* Overflow key file descriptor */
typedef struct file_ovf_btree_des FILE_OVF_BTREE_DES;
struct file_ovf_btree_des
{
  BTID btid;
  OID class_oid;
};

/* Extensible Hash file descriptor */
typedef struct file_ehash_des FILE_EHASH_DES;
struct file_ehash_des
{
  OID class_oid;
  int attr_id;
};

/* Vacuum data file descriptor */
typedef struct file_vacuum_data_des FILE_VACUUM_DATA_DES;
struct file_vacuum_data_des
{
  VPID vpid_first;
};

/* note: if you change file descriptors size, make sure to change disk compatibility version too! */
#define FILE_DESCRIPTORS_SIZE 64
typedef union file_descriptors FILE_DESCRIPTORS;
union file_descriptors
{
  FILE_HEAP_DES heap;
  FILE_OVF_HEAP_DES heap_overflow;
  FILE_OOS_DES heap_oos;
  FILE_BTREE_DES btree;
  FILE_OVF_BTREE_DES btree_key_overflow;	/* TODO: rename FILE_OVF_BTREE_DES */
  FILE_EHASH_DES ehash;
  FILE_VACUUM_DATA_DES vacuum_data;
  char dummy_align[FILE_DESCRIPTORS_SIZE];
};

/* FILE_TABLESPACE: defines the space usage and extensions for files */
typedef struct file_tablespace FILE_TABLESPACE;
struct file_tablespace
{
  INT64 initial_size;
  float expand_ratio;
  int expand_min_size;
  int expand_max_size;
};

/* FILE_ALLOC_BITMAP -
 * Type used to store allocation bitmap for sectors.  */
typedef UINT64 FILE_ALLOC_BITMAP;
#define FILE_FULL_PAGE_BITMAP	    0xFFFFFFFFFFFFFFFF	/* Full allocation bitmap */
#define FILE_EMPTY_PAGE_BITMAP	    0x0000000000000000	/* Empty allocation bitmap */

#define FILE_ALLOC_BITMAP_NBITS ((int) (sizeof (FILE_ALLOC_BITMAP) * CHAR_BIT))

/* FILE_PARTIAL_SECTOR -
 * Structure used by partially allocated sectors table. Store sector VSID and its allocation bitmap. */
typedef struct file_partial_sector FILE_PARTIAL_SECTOR;
struct file_partial_sector
{
  VSID vsid;			/* Important - VSID must be first member of FILE_PARTIAL_SECTOR. Sometimes, the
				 * FILE_PARTIAL_SECTOR pointers in file table are reinterpreted as VSID. */
  FILE_ALLOC_BITMAP page_bitmap;
};
#define FILE_PARTIAL_SECTOR_INITIALIZER { VSID_INITIALIZER, 0 }

typedef struct file_ftab_collector FILE_FTAB_COLLECTOR;
struct file_ftab_collector
{
  int npages;
  int nsects;
  FILE_PARTIAL_SECTOR *partsect_ftab;
};
#define FILE_FTAB_COLLECTOR_INITIALIZER { 0, 0, NULL }

typedef int (*FILE_INIT_PAGE_FUNC) (THREAD_ENTRY * thread_p, PAGE_PTR page, void *args);
typedef int (*FILE_MAP_PAGE_FUNC) (THREAD_ENTRY * thread_p, PAGE_PTR * page, bool * stop, void *args);

/* FILE_FIND_NTH_CURSOR -
 * Caller owned search position for file_numerable_find_nth_cursor ().
 *
 * The usual access pattern on external sort temporary files is find nth, find nth+1, find nth+2 and so on. Remembering
 * where the previous search landed in the user page table turns each search from a walk of the whole extensible data
 * list into a lookup inside a single page.
 *
 * The position used to be cached in the file header, updated under a read latch and without setting the page dirty,
 * which meant it could only be used while a single thread accessed the file. Parallel sort broke that assumption, so
 * the position lives here instead: every reader keeps its own cursor and no shared page is written. A cursor is a pure
 * hint. If it cannot be used, the search simply starts over from the beginning of the user page table.
 *
 * A cursor must be reset (see file_find_nth_cursor_reset) whenever the slot holding it is handed a different file.
 * The cursor names the file it belongs to, but a temporary file identifier is handed out again after the previous
 * file was retired, so the name alone cannot tell the two apart. In external sort every assignment to a temp file
 * identifier is paired with a reset of the cursor sitting beside it; keep that pairing when adding new ones.
 */
typedef struct file_find_nth_cursor FILE_FIND_NTH_CURSOR;
struct file_find_nth_cursor
{
  VFID vfid;			/* file this position belongs to */
  VPID vpid_extdata;		/* user page table page the previous search landed in */
  int first_index;		/* index of the first entry of that page */
};
#define FILE_FIND_NTH_CURSOR_INITIALIZER { VFID_INITIALIZER, VPID_INITIALIZER, 0 }

extern int file_manager_init (void);
extern int file_manager_expand_tran_entries (int total_indices);
extern int file_manager_get_tran_index_capacity (void);
extern void file_manager_final (void);

extern int file_create (THREAD_ENTRY * thread_p, FILE_TYPE file_type, FILE_TABLESPACE * tablespace,
			FILE_DESCRIPTORS * des, bool is_temp, bool is_numerable, VFID * vfid);
extern int file_create_with_npages (THREAD_ENTRY * thread_p, FILE_TYPE file_type, int npages, FILE_DESCRIPTORS * des,
				    VFID * vfid);
extern int file_create_heap (THREAD_ENTRY * thread_p, bool reuse_oid, const OID * class_oid, VFID * vfid);
extern int file_create_temp (THREAD_ENTRY * thread_p, int npages, VFID * vfid);
extern int file_create_temp_numerable (THREAD_ENTRY * thread_p, int npages, VFID * vfid);
extern int file_create_query_area (THREAD_ENTRY * thread_p, VFID * vfid);
extern int file_create_ehash (THREAD_ENTRY * thread_p, int npages, bool is_tmp, FILE_EHASH_DES * des_ehash,
			      VFID * vfid);
extern int file_create_ehash_dir (THREAD_ENTRY * thread_p, int npages, bool is_tmp, FILE_EHASH_DES * des_ehash,
				  VFID * vfid);

extern void file_postpone_destroy (THREAD_ENTRY * thread_p, const VFID * vfid);
extern int file_destroy (THREAD_ENTRY * thread_p, const VFID * vfid, bool is_temp);
extern int file_temp_retire (THREAD_ENTRY * thread_p, const VFID * vfid);
extern int file_temp_retire_preserved (THREAD_ENTRY * thread_p, const VFID * vfid);
extern int file_temp_truncate (THREAD_ENTRY * thread_p, const VFID * vfid);

extern int file_init_page_type (THREAD_ENTRY * thread_p, PAGE_PTR page, void *args);
extern int file_init_temp_page_type (THREAD_ENTRY * thread_p, PAGE_PTR page, void *args);
extern int file_alloc (THREAD_ENTRY * thread_p, const VFID * vfid, FILE_INIT_PAGE_FUNC f_init, void *f_init_args,
		       VPID * vpid_out, PAGE_PTR * page_out);
extern int file_alloc_multiple (THREAD_ENTRY * thread_p, const VFID * vfid, FILE_INIT_PAGE_FUNC f_init,
				void *f_init_args, int npages, VPID * vpids_out);
extern int file_alloc_sticky_first_page (THREAD_ENTRY * thread_p, const VFID * vfid, FILE_INIT_PAGE_FUNC f_init,
					 void *f_init_args, VPID * vpid_out, PAGE_PTR * page_out);
extern int file_get_sticky_first_page (THREAD_ENTRY * thread_p, const VFID * vfid, VPID * vpid_out);
extern int file_probe_heap_header (THREAD_ENTRY * thread_p, const VFID * vfid, PGBUF_LATCH_CONDITION latch_condition,
				   FILE_HEAP_HEADER_STATE * state, VPID * vpid_out);
extern int file_rv_set_tde_algorithm (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_get_tde_algorithm (THREAD_ENTRY * thread_p, const VFID * vfid, PGBUF_LATCH_CONDITION fix_head_cond,
				   TDE_ALGORITHM * tde_algo);
extern int file_apply_tde_algorithm (THREAD_ENTRY * thread_p, const VFID * vfid, const TDE_ALGORITHM tde_algo);
extern int file_dealloc (THREAD_ENTRY * thread_p, const VFID * vfid, const VPID * vpid, FILE_TYPE file_type_hint);

extern int file_get_num_user_pages (THREAD_ENTRY * thread_p, const VFID * vfid, int *n_user_pages_out);
extern int file_get_num_total_user_pages (THREAD_ENTRY * thread_p, OID * class_oid, int *n_data_pages_out);
extern DISK_ISVALID file_check_vpid (THREAD_ENTRY * thread_p, const VFID * vfid, const VPID * vpid_lookup);
extern DISK_ISVALID file_is_vpid_in_file (THREAD_ENTRY * thread_p, const VFID * vfid, const VPID * vpid_lookup);
extern int file_probe_heap_page (THREAD_ENTRY * thread_p, const VFID * vfid, const VPID * vpid,
				 FILE_HEAP_PAGE_STATE * state);
extern int file_get_type (THREAD_ENTRY * thread_p, const VFID * vfid, FILE_TYPE * ftype_out);
extern int file_get_type_if_exists (THREAD_ENTRY * thread_p, const VFID * vfid, FILE_TYPE * ftype_out, bool * exists);
extern int file_is_temp (THREAD_ENTRY * thread_p, const VFID * vfid, bool * is_temp);
extern int file_map_pages (THREAD_ENTRY * thread_p, const VFID * vfid, PGBUF_LATCH_MODE latch_mode,
			   PGBUF_LATCH_CONDITION latch_cond, FILE_MAP_PAGE_FUNC func, void *args);
extern int file_dump (THREAD_ENTRY * thread_p, const VFID * vfid, FILE * fp);
extern int file_spacedb (THREAD_ENTRY * thread_p, SPACEDB_FILES * spacedb);

extern int file_numerable_find_nth (THREAD_ENTRY * thread_p, const VFID * vfid, int nth, bool auto_alloc,
				    FILE_INIT_PAGE_FUNC f_init, void *f_init_args, VPID * vpid_nth);
extern int file_numerable_find_nth_cursor (THREAD_ENTRY * thread_p, const VFID * vfid, int nth, bool auto_alloc,
					   FILE_INIT_PAGE_FUNC f_init, void *f_init_args,
					   FILE_FIND_NTH_CURSOR * cursor, VPID * vpid_nth);
extern void file_find_nth_cursor_reset (FILE_FIND_NTH_CURSOR * cursor);
extern int file_numerable_truncate (THREAD_ENTRY * thread_p, const VFID * vfid, DKNPAGES npages);

extern void file_tempcache_drop_tran_temp_files (THREAD_ENTRY * thread_p);

extern void file_temp_preserve (THREAD_ENTRY * thread_p, const VFID * vfid);
extern int file_get_tran_num_temp_files (THREAD_ENTRY * thread_p);

extern int file_tracker_create (THREAD_ENTRY * thread_p, VFID * vfid_tracker_out);
extern int file_tracker_load (THREAD_ENTRY * thread_p, const VFID * vfid);
extern int file_tracker_reuse_heap (THREAD_ENTRY * thread_p, const OID * class_oid, HFID * hfid_out);
extern int file_tracker_interruptable_iterate (THREAD_ENTRY * thread_p, FILE_TYPE desired_ftype, VFID * vfid,
					       OID * class_oid);
extern DISK_ISVALID file_tracker_check (THREAD_ENTRY * thread_p);
extern int file_tracker_dump (THREAD_ENTRY * thread_p, FILE * fp);
extern int file_tracker_dump_all_capacities (THREAD_ENTRY * thread_p, FILE * fp);
extern int file_tracker_dump_all_heap (THREAD_ENTRY * thread_p, FILE * fp, bool dump_records);
extern int file_tracker_dump_all_heap_capacities (THREAD_ENTRY * thread_p, FILE * fp);
extern int file_tracker_dump_all_btree_capacities (THREAD_ENTRY * thread_p, FILE * fp);
#if defined (SA_MODE)
extern int file_tracker_reclaim_marked_deleted (THREAD_ENTRY * thread_p);
#endif /* SA_MODE */

extern int file_descriptor_get (THREAD_ENTRY * thread_p, const VFID * vfid, FILE_DESCRIPTORS * desc_out);
extern int file_descriptor_update (THREAD_ENTRY * thread_p, const VFID * vfid, void *des_new);
extern int file_descriptor_dump (THREAD_ENTRY * thread_p, const VFID * vfid, FILE * fp);

extern const char *file_type_to_string (FILE_TYPE fstruct_type);

/* Recovery stuff */
extern int file_rv_destroy (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_perm_expand_redo (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_perm_expand_undo (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_partsect_set (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_partsect_clear (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_extdata_set_next (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_extdata_add (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_extdata_remove (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_fhead_set_last_user_page_ftab (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_fhead_alloc (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_fhead_dealloc (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_fhead_convert_ftab_to_user_page (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_fhead_convert_user_to_ftab_page (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_user_page_mark_delete (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_user_page_unmark_delete_logical (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_user_page_unmark_delete_physical (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_extdata_merge (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_dealloc_on_undo (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_dealloc_on_postpone (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_header_update_mark_deleted (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_fhead_sticky_page (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_tracker_unregister_undo (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_tracker_mark_heap_deleted (THREAD_ENTRY * thread_p, LOG_RCV * rcv, bool is_undo);
extern int file_rv_tracker_mark_heap_deleted_compensate_or_run_postpone (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int file_rv_tracker_reuse_heap (THREAD_ENTRY * thread_p, LOG_RCV * rcv);

/* Recovery dump stuff */
extern void file_rv_dump_vfid_and_vpid (FILE * fp, int length, void *data);
extern void file_rv_dump_extdata_set_next (FILE * fp, int length, void *data);
extern void file_rv_dump_extdata_add (FILE * fp, int length, void *data);
extern void file_rv_dump_extdata_remove (FILE * fp, int length, void *data);

/* partial file scan stuff */
extern int file_get_all_data_sectors (THREAD_ENTRY * thread_p, const VFID * vfid, FILE_FTAB_COLLECTOR * collector_out);
extern int file_get_all_data_sectors_full_first (THREAD_ENTRY * thread_p, const VFID * vfid,
						 FILE_FTAB_COLLECTOR * collector_out);
extern int file_get_num_data_sectors (THREAD_ENTRY * thread_p, const VFID * vfid, int *n_sectors_out);
extern int file_probe_heap_sectors (THREAD_ENTRY * thread_p, const VFID * vfid, const VPID * hdr_vpid,
				    FILE_HEAP_SECTORS_STATE * state, int *n_sectors_out,
				    FILE_FTAB_COLLECTOR * collector_out);

#endif /* _FILE_MANAGER_H_ */
