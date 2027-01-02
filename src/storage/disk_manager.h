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
 * disk_manager.h - Disk management module (at server)
 */

#ifndef _DISK_MANAGER_H_
#define _DISK_MANAGER_H_

#ident "$Id$"

#include "config.h"
#include "error_manager.h"
#include "log_lsa.hpp"
#include "recovery.h"
#include "storage_common.h"
#include "thread_compat.hpp"

#define DISK_VOLHEADER_PAGE      0	/* Page of the volume header */

/* Storage format revision that disk_format () stamps into every volume header, and that boot requires on the
 * first volume. It is not a disk compatibility level: it rejects databases of unreleased builds of the same level
 * whose storage format differs, and offers no upgrade path. Volumes formatted before the stamp hold 0.
 * Bump it when an unreleased change makes existing databases unreadable.
 * 1: out-of-row overflow storage (CBRD-26357).
 * 2: the bestspace map in the heap header and map pages (CBRD-27761).
 * 3: the LOB chunk format of out-of-row overflow storage: 64-bit total length, stub kind bits (CBRD-26780).
 * 4: an internal LOB chain holds its value as units, each a header and LZ4 or plain bytes. */
#define DISK_STORAGE_FORMAT_REVISION 4

/*
 * Disk sectors
 */

#define VSID_SET_NULL(vsidp) (vsidp)->sectid = NULL_SECTID; (vsidp)->volid = NULL_VOLID
#define VSID_IS_NULL(vsidp) ((vsidp)->sectid == NULL_SECTID || (vsidp)->volid == NULL_VOLID)
#define VSID_COPY(dest, src) *((VSID *) dest) = *((VSID *) src)
#define VSID_EQ(first, second) ((first)->volid == (second)->volid && (first)->sectid == (second)->sectid)

typedef enum
{
  DISK_DONT_FLUSH,
  DISK_FLUSH,
  DISK_FLUSH_AND_INVALIDATE
} DISK_FLUSH_TYPE;

typedef enum
{
  DISK_INVALID,
  DISK_VALID,
  DISK_ERROR
} DISK_ISVALID;

typedef struct disk_volume_space_info DISK_VOLUME_SPACE_INFO;
struct disk_volume_space_info
{
  INT32 n_max_sects;
  INT32 n_total_sects;
  INT32 n_free_sects;
};
#define DISK_VOLUME_SPACE_INFO_INITIALIZER { 0, 0, 0 }

#define DISK_SECTS_SIZE(nsects)  ((INT64) (nsects) * IO_SECTORSIZE)
#define DISK_SECTS_NPAGES(nsects) ((nsects) * DISK_SECTOR_NPAGES)
#define DISK_PAGES_TO_SECTS(npages) (CEIL_PTVDIV (npages, DISK_SECTOR_NPAGES))

/*
 * Smallest first volume of a new database, in sectors. Every file reserves at least one sector, so the system catalog
 * that createdb makes takes about 75 sectors whatever the page size. Volume sizes are rounded up to a multiple of 64
 * sectors (one allocation table unit), and 64 sectors cannot hold the catalog: a generic volume would be added at once.
 */
#define DISK_MIN_FIRST_VOLUME_SECTS 128

/* structure used to clone disk sector bitmaps to cross check against file tables */
typedef struct disk_volmap_clone DISK_VOLMAP_CLONE;
struct disk_volmap_clone
{
  int size_map;
  char *map;
};

/* whether a permanent volume can be deleted by delvoldb */
typedef enum
{
  DISK_DELVOL_OK = 0,		/* can be deleted */
  DISK_DELVOL_FIRST_VOLUME,	/* volume 0 holds the system pages */
  DISK_DELVOL_NOT_EXIST,	/* not a permanent volume of the database */
  DISK_DELVOL_NOT_LAST,		/* only the last permanent volume can be deleted */
  DISK_DELVOL_NOT_EMPTY		/* some sectors are in use */
} DISK_DELVOL_STATUS;

typedef struct disk_delvol_info DISK_DELVOL_INFO;
struct disk_delvol_info
{
  VOLID volid;
  DISK_VOLPURPOSE purpose;
  DKNPAGES npages_total;
  DKNPAGES npages_free;
  char vol_fullname[PATH_MAX];
};

extern int disk_manager_init (THREAD_ENTRY * thread_p, bool load_form_disk);
extern int disk_stab_cache_load_all_volumes (THREAD_ENTRY * thread_p);
extern void disk_manager_final (void);

extern int disk_format_first_volume (THREAD_ENTRY * thread_p, const char *full_dbname, const char *dbcomments,
				     DKNPAGES npages);
extern int disk_add_volume_extension (THREAD_ENTRY * thread_p, DB_VOLPURPOSE purpose, DB_VOLTYPE voltype,
				      DKNPAGES npages, const char *path, const char *name, const char *comments,
				      int max_write_size_in_sec, bool overwrite, VOLID * volid_out);
extern void disk_lock_extend (void);
extern void disk_unlock_extend (void);
extern int disk_unformat (THREAD_ENTRY * thread_p, const char *vol_fullname);
extern int disk_set_creation (THREAD_ENTRY * thread_p, INT16 volid, const char *new_vol_fullname,
			      const INT64 * new_dbcreation, const LOG_LSA * new_chkptlsa, bool logchange,
			      DISK_FLUSH_TYPE flush_page);
extern int disk_set_link (THREAD_ENTRY * thread_p, INT16 volid, INT16 next_volid, const char *next_volext_fullname,
			  bool logchange, DISK_FLUSH_TYPE flush);
extern int disk_set_checkpoint (THREAD_ENTRY * thread_p, INT16 volid, const LOG_LSA * log_chkpt_lsa);
extern bool disk_is_temporary_purpose_volume (VOLID volid);
extern int disk_sync_if_temporary_purpose (THREAD_ENTRY * thread_p, VOLID volid);
extern int disk_set_boot_hfid (THREAD_ENTRY * thread_p, INT16 volid, const HFID * hfid);

extern int disk_reserve_sectors (THREAD_ENTRY * thread_p, DB_VOLPURPOSE purpose, VOLID volid_hint, int n_sectors,
				 VSID * reserved_sectors);
extern int disk_unreserve_ordered_sectors (THREAD_ENTRY * thread_p, DB_VOLPURPOSE purpose, int nsects, VSID * vsids);
extern DISK_ISVALID disk_is_page_sector_reserved (THREAD_ENTRY * thread_p, VOLID volid, PAGEID pageid);
extern DISK_ISVALID disk_is_page_sector_reserved_with_debug_crash (THREAD_ENTRY * thread_p, VOLID volid, PAGEID pageid,
								   bool debug_crash);
extern DISK_ISVALID disk_check_sectors_are_reserved (THREAD_ENTRY * thread_p, VSID * vsids, int nsects);

extern INT16 xdisk_get_purpose_and_sys_lastpage (THREAD_ENTRY * thread_p, INT16 volid, DISK_VOLPURPOSE * vol_purpose,
						 INT32 * sys_lastpage);
extern int disk_get_checkpoint (THREAD_ENTRY * thread_p, INT16 volid, LOG_LSA * vol_lsa);
extern int disk_get_db_creation (THREAD_ENTRY * thread_p, INT16 volid, INT64 * db_creation);
extern INT32 disk_get_total_numsectors (THREAD_ENTRY * thread_p, INT16 volid);
extern HFID *disk_get_boot_hfid (THREAD_ENTRY * thread_p, INT16 volid, HFID * hfid);
extern int disk_check_storage_format (THREAD_ENTRY * thread_p, INT16 volid);
extern char *disk_get_link (THREAD_ENTRY * thread_p, INT16 volid, INT16 * next_volid, char *next_volext_fullname);
extern DISK_ISVALID disk_check (THREAD_ENTRY * thread_p, bool repair);
extern int disk_dump_all (THREAD_ENTRY * thread_p, FILE * fp);
extern int disk_spacedb (THREAD_ENTRY * thread_p, SPACEDB_ALL * spaceall, SPACEDB_ONEVOL ** spacevols);

extern int disk_volume_header_start_scan (THREAD_ENTRY * thread_p, int type, DB_VALUE ** arg_values, int arg_cnt,
					  void **ctx);
extern int disk_volume_header_end_scan (THREAD_ENTRY * thread_p, void **ctx);
extern SCAN_CODE disk_volume_header_next_scan (THREAD_ENTRY * thread_p, int cursor, DB_VALUE ** out_values, int out_cnt,
					       void *ctx);

extern int disk_compare_vsids (const void *a, const void *b);

#if defined (SA_MODE)
extern int disk_map_clone_create (THREAD_ENTRY * thread_p, DISK_VOLMAP_CLONE ** disk_map_clone);
extern void disk_map_clone_free (DISK_VOLMAP_CLONE ** disk_map_clone);
extern DISK_ISVALID disk_map_clone_clear (VSID * vsid, DISK_VOLMAP_CLONE * disk_map_clone);
extern DISK_ISVALID disk_map_clone_check_leaks (DISK_VOLMAP_CLONE * disk_map_clone);
#endif /* SA_MODE */

extern int disk_check_delete_volume (THREAD_ENTRY * thread_p, VOLID volid, DISK_DELVOL_STATUS * status,
				     DISK_DELVOL_INFO * info);
extern int disk_delete_volume_extension (THREAD_ENTRY * thread_p, VOLID volid);
extern int disk_rv_redo_delete_volume (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int disk_rv_undo_unlink_volume (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern void disk_rv_dump_delete_volume (FILE * fp, int length_ignore, void *data);
extern void disk_rv_exclude_pending_delete_volume (THREAD_ENTRY * thread_p);
extern void disk_rv_complete_delete_volume (THREAD_ENTRY * thread_p);

extern int disk_rv_redo_dboutside_newvol (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int disk_rv_undo_format (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int disk_rv_redo_format (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern void disk_rv_dump_hdr (FILE * fp, int length_ignore, void *data);
extern int disk_rv_redo_init_map (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern void disk_rv_dump_init_map (FILE * fp, int length_ignore, void *data);
extern int disk_rv_undoredo_set_creation_time (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int disk_rv_undo_set_creation_time (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern void disk_rv_dump_set_creation_time (FILE * fp, int length_ignore, void *data);
extern int disk_rv_undoredo_set_boot_hfid (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern void disk_rv_dump_set_boot_hfid (FILE * fp, int length_ignore, void *data);
extern int disk_rv_undoredo_link (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int disk_rv_undo_link (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern void disk_rv_dump_link (FILE * fp, int length_ignore, void *data);
extern int disk_rv_redo_volume_expand (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern void disk_rv_dump_volume_expand (FILE * fp, int length_ignore, void *data);
extern int disk_rv_reserve_sectors (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int disk_rv_unreserve_sectors (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern void disk_rv_note_unreserved_sectors (const VPID * stab_vpid, int unit_offset, const char *data,
					     const LOG_LSA * unreserve_lsa);
extern int disk_rv_volhead_extend_redo (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int disk_rv_volhead_extend_undo (THREAD_ENTRY * thread_p, LOG_RCV * rcv);

#if !defined (NDEBUG)
extern void disk_volheader_check_magic (THREAD_ENTRY * thread_p, const PAGE_PTR page_volheader);
#endif /* !NDEBUG */

extern int disk_sectors_to_extend_npages (const int num_pages);

#if defined (CUBRID_UNIT_TEST_ENABLED)
extern bool bridge_disk_stab_cache_is_ready (VOLID volid);
extern DISK_ISVALID bridge_disk_is_page_sector_reserved_uncached (THREAD_ENTRY * thread_p, VOLID volid, PAGEID pageid);
#endif /* CUBRID_UNIT_TEST_ENABLED */

#endif /* _DISK_MANAGER_H_ */
