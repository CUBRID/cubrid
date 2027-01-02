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

/*
 * test_oos_server_crash_recovery.cpp - SERVER_MODE crash in the middle of an UPDATE commit's postpones
 *
 * ADR-0008 (A'): a committed MVCC UPDATE publishes the chains it dropped with one RVOOS_UPDATE_DROP_POSTPONE per
 * row; the commit's postpone appends RVOOS_NOTIFY_VACUUM under the UPDATE's MVCCID, and vacuum reclaims the
 * chains. A crash after some of those postpones ran leaves the rest to restart recovery, which appends the
 * remaining notifications before vacuum is booted, and vacuum then rebuilds the lost log blocks from the log.
 *
 * Each step runs in its own child process, so a process that boots the database is the only one that has it
 * open: this process never boots it.
 *   1. A child loads rows with two OOS values, updates every row to a new first value while the second keeps its
 *      stub, as an UPDATE that does not assign that column does (CBRD-27230), and commits; the commit stops the
 *      process after the second drop postpone appended its notification (the log is flushed up to it).
 *   2. A second child boots: restart recovery reruns the remaining drop postpones, vacuum rebuilds the lost
 *      blocks, and vacuum must reclaim every chain the UPDATE dropped and none it wrote or reused.
 *
 * CBRD-27925: the growth reuses an emptied OOS page in place; when the page's dead ANCHORED slots leave no room
 * for the record it reinitializes the page first, logged redo-only (RVPGBUF_NEW_PAGE). A crash after that log
 * record is flushed, with the inserting transaction still open, must replay the reinitialization, undo the
 * insert, and leave the page an empty OOS page that the next growth reuses.
 *
 * OosServerVacuumCrashRecovery: vacuum removes a deleted row with OOS values in a sysop whose commit runs the OOS
 * reclaim as a postpone, and releases the row's heap pages once LOG_SYSOP_START_POSTPONE is appended, before the
 * reclaim runs (CBRD-28022). Another transaction may then reuse the row's slot.
 *   1. A child deletes such a row of a heap that reuses slots, holds vacuum's reclaim, inserts a row into the freed
 *      slot, commits, and stops while the vacuum sysop is still unfinished.
 *   2. A second child boots: restart recovery must finish the reclaim, and must not write the removed row back over
 *      the committed row.
 *
 * OosServerVacuumRestart: vacuum keeps the wait before it runs an interrupted log block again only in memory
 * (CBRD-28276).
 *   1. A child deletes a row with OOS values and holds its heap header, so the OOS file lookup of each vacuum run of
 *      the delete's log block fails. It stops after two such runs.
 *   2. A second child boots: vacuum must run the block again and reclaim the row's OOS values.
 *
 * HeapServerRedistributeCrashRecovery: partition redistribution inserts a row with the MVCC header of its source
 * (UPDATE_INPLACE_OLD_MVCCID). The header can have flags without a value (CBRD-28463): INSID = MVCCID_ALL_VISIBLE,
 * which no insert log record stores, or DELID = MVCCID_NULL, which redo of RVHF_MVCC_INSERT does not accept.
 *   1. A child inserts such rows, commits, and stops before the heap page is written.
 *   2. A second child boots: restart recovery must finish and rebuild each row with the flags, INSID, DELID, length,
 *      and data it had before the stop, and only a valid DELID may be left in the header. The CHN is not compared:
 *      redo of a row with a valid DELID stores NULL_CHN.
 * Vacuum is disabled in both children, so that it cannot change or remove a row before the comparison. The heap is not
 * destroyed: with vacuum disabled the drop is not registered in the dropped files, and vacuum in a later test would
 * follow the log of these inserts to pages that do not exist.
 */

#include "test_oos_server_common.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <thread>

#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "disk_manager.h"
#include "mvcc.h"
#include "file_manager.h"
#include "page_buffer.h"
#include "slotted_page.h"
#include "object_representation.h"
#include "object_representation_sr.h"
#include "vacuum.h"
#include "xserver_interface.h"

#include "memory_wrapper.hpp"

/* bridge functions to access static functions in oos_file.cpp */
int bridge_oos_get_max_chunk_size_within_page ();
void bridge_oos_debug_counters_reset ();
oos_debug_counters bridge_oos_debug_counters_get ();
int bridge_oos_stats_del_bestspace_by_vfid (THREAD_ENTRY *thread_p, const VFID *vfid);
OOS_HDR_STATS *bridge_oos_get_header_stats_ptr (THREAD_ENTRY *thread_p, PAGE_PTR page_header);

namespace
{
  const char *const DB_NAME = "oosservercrashdb";
  const int NUM_ROWS = 4;
  const int CRASH_AFTER_NOTIFICATIONS = 2;
  const int VALUE_SIZE = 4096;

  /* Exit codes of the children. */
  const int EXIT_CRASHED_IN_POSTPONE = 42;
  const int EXIT_COMMIT_RETURNED = 43;
  const int EXIT_BOOT_FAILED = 11;
  const int EXIT_SETUP_FAILED = 12;
  const int EXIT_OLD_CHAIN_LEFT = 21;
  const int EXIT_NEW_CHAIN_LOST = 22;
  const int EXIT_REUSED_CHAIN_LOST = 23;
  const int EXIT_CRASHED_AFTER_REINIT = 44;
  const int EXIT_PAGE_NOT_OOS = 31;
  const int EXIT_PAGE_NOT_EMPTY = 32;
  const int EXIT_FILE_PAGES_CHANGED = 33;
  const int EXIT_REUSE_FAILED = 34;
  const int EXIT_VALUE_LOST = 35;
  const int EXIT_FILE_GREW = 36;
  const int EXIT_PAGE_NOT_REINITIALIZED = 37;
  const int EXIT_OTHER_UNDO_FAILED = 38;
  const int EXIT_CRASHED_BETWEEN_REINIT_AND_INSERT = 45;
  const int EXIT_INSERT_RETURNED = 46;

  struct crash_layout
  {
    HFID hfid;
    OID class_oid;
    OID heap_oids[NUM_ROWS];
    OID old_oos_oids[NUM_ROWS];
    OID new_oos_oids[NUM_ROWS];
    OID reused_oos_oids[NUM_ROWS];
  };

  const int HEAP_HDR_SIZE = 8;	/* OR_MVCC_REP_SIZE + OR_CHN_SIZE */
  const int VOT_ENTRY_SZ = 4;	/* OR_INT_SIZE (4-byte offset mode) */
  const int MVCC_HEADER_SPARE = 2 * OR_MVCCID_SIZE + OR_MVCC_PREV_VERSION_LSA_SIZE;

  /* SERVER_MODE boot of DB_NAME, as ServerModeEnv does for unittestdb. */
  int
  boot_server ()
  {
    int err = er_init (NULL, ER_NEVER_EXIT);
    if (err != NO_ERROR)
      {
	return err;
      }
    cubthread::initialize (thread_p);
    if (thread_p == nullptr || msgcat_init () != NO_ERROR || tz_load () != NO_ERROR)
      {
	return ER_FAILED;
      }
    (void) sysprm_load_and_init (DB_NAME, NULL, SYSPRM_LOAD_ALL);
    if (sync_initialize_sync_stats () != NO_ERROR || csect_initialize_static_critical_sections () != NO_ERROR)
      {
	return ER_FAILED;
      }
    CHECK_ARGS check_args = { true, true };
    err = boot_restart_server (thread_p, false, DB_NAME, false, &check_args, NULL, true);
    if (err != NO_ERROR)
      {
	return err;
      }
    TRAN_STATE tran_state;
    int tran_index = logtb_assign_tran_index (thread_p, NULL_TRANID, TRAN_ACTIVE, NULL, &tran_state,
		     TRAN_LOCK_INFINITE_WAIT, TRAN_READ_COMMITTED);
    return tran_index == NULL_TRAN_INDEX ? ER_FAILED : NO_ERROR;
  }

  void
  shutdown_server ()
  {
    int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
    if (tran_index > LOG_SYSTEM_TRAN_INDEX)
      {
	(void) log_commit (thread_p, tran_index, false);
	logtb_release_tran_index (thread_p, tran_index);
      }
    (void) xboot_shutdown_server (thread_p, ER_THREAD_FINAL);
  }

  bool
  commit_current_tran ()
  {
    return xtran_server_commit (thread_p, false) == TRAN_UNACTIVE_COMMITTED;
  }

  int
  put_oos_stub (char *stub, const OID &oos_oid, INT64 oos_length)
  {
    LOG_LSA identity_stamp = NULL_LSA;
    int err = oos_get_identity_stamp (thread_p, oos_oid, &identity_stamp);
    if (err != NO_ERROR)
      {
	return err;
      }
    OR_PUT_OID (stub, &oos_oid);
    OR_PUT_BIGINT (stub + OR_OID_SIZE, &oos_length);
    INT64 packed_identity_stamp = oos_pack_identity_stamp (identity_stamp);
    OR_PUT_BIGINT (stub + OR_OID_SIZE + OR_BIGINT_SIZE, &packed_identity_stamp);
    return NO_ERROR;
  }

  /* A heap record of db_user's representation whose first two variable attributes are OOS stubs for first_oid and
   * second_oid, the layout test_oos_real_vacuum_server.cpp builds. */
  int
  build_heap_recdes_with_oos (const OID &class_oid, const OID &first_oid, const OID &second_oid, INT64 oos_length,
			      RECDES &rec_out)
  {
    int cache_index = -1;
    OR_CLASSREP *repr = heap_classrepr_get (thread_p, &class_oid, nullptr, NULL_REPRID, &cache_index);
    if (repr == nullptr)
      {
	return ER_FAILED;
      }
    const int n_var = repr->n_variable;
    const int repr_id = repr->id;
    heap_classrepr_free_and_init (repr, &cache_index);
    if (n_var < 2)
      {
	return ER_FAILED;
      }

    const int vot_bytes = (n_var + 1) * VOT_ENTRY_SZ;
    const int total = HEAP_HDR_SIZE + vot_bytes + 2 * OR_OOS_INLINE_SIZE;
    int err = recdes_allocate_data_area (&rec_out, total + MVCC_HEADER_SPARE);
    if (err != NO_ERROR)
      {
	return err;
      }
    rec_out.type = REC_HOME;
    rec_out.length = total;
    std::memset (rec_out.data, 0, total);

    char *base = rec_out.data;
    OR_PUT_INT (base + OR_REP_OFFSET, repr_id | (OR_RECORD_FLAG_HAS_OOS << OR_RECORD_FLAG_SHIFT_BITS)
		| OR_OFFSET_SIZE_4BYTE);
    char *vot = base + HEAP_HDR_SIZE;
    OR_PUT_INT (vot, OR_SET_VAR_OOS (vot_bytes));
    OR_PUT_INT (vot + VOT_ENTRY_SZ, OR_SET_VAR_OOS (vot_bytes + OR_OOS_INLINE_SIZE));
    for (int i = 2; i <= n_var; ++i)
      {
	const int offset = vot_bytes + 2 * OR_OOS_INLINE_SIZE;
	OR_PUT_INT (vot + i * VOT_ENTRY_SZ, i == n_var ? OR_SET_VAR_LAST_ELEMENT (offset) : offset);
      }

    char *slot = vot + vot_bytes;
    err = put_oos_stub (slot, first_oid, oos_length);
    if (err == NO_ERROR)
      {
	err = put_oos_stub (slot + OR_OOS_INLINE_SIZE, second_oid, oos_length);
      }
    if (err != NO_ERROR)
      {
	recdes_free_data_area (&rec_out);
      }
    return err;
  }

  int
  build_plain_heap_recdes (int data_size, RECDES &rec_out)
  {
    const int total = HEAP_HDR_SIZE + data_size;
    int err = recdes_allocate_data_area (&rec_out, total + MVCC_HEADER_SPARE);
    if (err != NO_ERROR)
      {
	return err;
      }
    rec_out.type = REC_HOME;
    rec_out.length = total;
    std::memset (rec_out.data, 0, total);
    OR_PUT_INT (rec_out.data + OR_REP_OFFSET, OR_OFFSET_SIZE_4BYTE);
    return NO_ERROR;
  }

  void
  start_scan_cache (HEAP_SCANCACHE &scan_cache, HFID &hfid, const OID &class_oid)
  {
    heap_scancache_quick_start_with_class_hfid (thread_p, &scan_cache, &hfid);
    COPY_OID (&scan_cache.node.class_oid, &class_oid);
    scan_cache.file_type = FILE_HEAP;
    scan_cache.mvcc_disabled_class = false;
    scan_cache.page_latch = PGBUF_LATCH_WRITE;
    scan_cache.cache_last_fix_page = false;
  }

  int
  insert_oos_value (const VFID &oos_vfid, char fill, OID &oos_oid_out)
  {
    RECDES oos_rec {};
    int err = test_oos_utils::from_string_into_recdes (std::string (VALUE_SIZE, fill), oos_rec);
    if (err != NO_ERROR)
      {
	return err;
      }
    err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, oos_rec, oos_oid_out);
    recdes_free_data_area (&oos_rec);
    return err;
  }

  bool
  oos_unreadable (const OID &oos_oid)
  {
    RECDES out {};
    int err = test_oos_utils::oos_read_with_alloc (thread_p, oos_oid, out);
    if (out.data != nullptr)
      {
	recdes_free_data_area (&out);
      }
    er_clear ();
    return err != NO_ERROR;
  }

  /* Step 1: load, update, and commit; the commit stops the process in its postpones. */
  void
  crash_in_update_commit (int layout_fd)
  {
    crash_layout layout {};
    if (boot_server () != NO_ERROR)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }
    if (!bridge_disk_stab_cache_is_ready (0) || disk_check (thread_p, false) != DISK_VALID)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }
    if (xlocator_find_class_oid (thread_p, "db_user", &layout.class_oid, NULL_LOCK) != LC_CLASSNAME_EXIST
	|| xheap_create (thread_p, &layout.hfid, &layout.class_oid, false) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    VFID oos_vfid = VFID_INITIALIZER;
    if (!heap_oos_find_vfid (thread_p, &layout.hfid, &oos_vfid, true) || !commit_current_tran ())
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    HEAP_SCANCACHE scan_cache;
    start_scan_cache (scan_cache, layout.hfid, layout.class_oid);
    for (int i = 0; i < NUM_ROWS; i++)
      {
	RECDES heap_rec {};
	if (insert_oos_value (oos_vfid, 'a' + i, layout.old_oos_oids[i]) != NO_ERROR
	    || insert_oos_value (oos_vfid, '0' + i, layout.reused_oos_oids[i]) != NO_ERROR
	    || build_heap_recdes_with_oos (layout.class_oid, layout.old_oos_oids[i], layout.reused_oos_oids[i],
					   VALUE_SIZE, heap_rec) != NO_ERROR)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
	HEAP_OPERATION_CONTEXT ctx;
	heap_create_insert_context (&ctx, &layout.hfid, &layout.class_oid, &heap_rec, &scan_cache);
	int err = heap_insert_logical (thread_p, &ctx, NULL);
	layout.heap_oids[i] = ctx.res_oid;
	recdes_free_data_area (&heap_rec);
	if (err != NO_ERROR)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
      }
    if (!commit_current_tran ())
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    for (int i = 0; i < NUM_ROWS; i++)
      {
	RECDES heap_rec {};
	if (insert_oos_value (oos_vfid, 'A' + i, layout.new_oos_oids[i]) != NO_ERROR
	    || build_heap_recdes_with_oos (layout.class_oid, layout.new_oos_oids[i], layout.reused_oos_oids[i],
					   VALUE_SIZE, heap_rec) != NO_ERROR)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
	HEAP_OPERATION_CONTEXT ctx;
	heap_create_update_context (&ctx, &layout.hfid, &layout.heap_oids[i], &layout.class_oid, &heap_rec,
				    &scan_cache, UPDATE_INPLACE_NONE);
	int err = heap_update_logical (thread_p, &ctx);
	recdes_free_data_area (&heap_rec);
	if (err != NO_ERROR)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
      }
    (void) heap_scancache_end (thread_p, &scan_cache);

    if (write (layout_fd, &layout, sizeof (layout)) != (ssize_t) sizeof (layout))
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    oos_test_exit_after_update_drop_notifications (CRASH_AFTER_NOTIFICATIONS, EXIT_CRASHED_IN_POSTPONE);
    (void) commit_current_tran ();
    std::_Exit (EXIT_COMMIT_RETURNED);
  }

  /* Step 2: restart, let vacuum drain, and check which chains are left. */
  void
  recover_and_vacuum (const crash_layout &layout_in)
  {
    crash_layout layout = layout_in;
    if (boot_server () != NO_ERROR)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }
    if (!bridge_disk_stab_cache_is_ready (0) || disk_check (thread_p, false) != DISK_VALID)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }

    HEAP_SCANCACHE scan_cache;
    start_scan_cache (scan_cache, layout.hfid, layout.class_oid);

    /* Vacuum takes a block only once the log moved two blocks past it. */
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (40);
    const VACUUM_LOG_BLOCKID start_block = vacuum_get_log_blockid (log_Gl.prior_info.prior_lsa.load ().pageid);
    auto all_old_gone = [&layout] ()
    {
      for (int i = 0; i < NUM_ROWS; i++)
	{
	  if (!oos_unreadable (layout.old_oos_oids[i]))
	    {
	      return false;
	    }
	}
      return true;
    };
    while (!all_old_gone () && std::chrono::steady_clock::now () < deadline)
      {
	if (vacuum_get_log_blockid (log_Gl.prior_info.prior_lsa.load ().pageid) <= start_block + 2)
	  {
	    RECDES filler {};
	    OID dummy = OID_INITIALIZER;
	    if (build_plain_heap_recdes (4096, filler) != NO_ERROR)
	      {
		std::_Exit (EXIT_SETUP_FAILED);
	      }
	    HEAP_OPERATION_CONTEXT ctx;
	    heap_create_insert_context (&ctx, &layout.hfid, &layout.class_oid, &filler, &scan_cache);
	    int err = heap_insert_logical (thread_p, &ctx, NULL);
	    recdes_free_data_area (&filler);
	    if (err != NO_ERROR || !commit_current_tran ())
	      {
		std::_Exit (EXIT_SETUP_FAILED);
	      }
	  }
	else
	  {
	    (void) vacuum_wakeup_master_daemon ();
	    std::this_thread::sleep_for (std::chrono::milliseconds (100));
	  }
      }
    (void) heap_scancache_end (thread_p, &scan_cache);

    if (!all_old_gone ())
      {
	std::_Exit (EXIT_OLD_CHAIN_LEFT);
      }
    for (int i = 0; i < NUM_ROWS; i++)
      {
	if (oos_unreadable (layout.new_oos_oids[i]))
	  {
	    std::_Exit (EXIT_NEW_CHAIN_LOST);
	  }
	if (oos_unreadable (layout.reused_oos_oids[i]))
	  {
	    std::_Exit (EXIT_REUSED_CHAIN_LOST);
	  }
      }

    (void) xheap_destroy (thread_p, &layout.hfid, &layout.class_oid);
    if (!commit_current_tran () || disk_check (thread_p, false) != DISK_VALID
	|| !oos_unreadable (layout.new_oos_oids[0]))
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    shutdown_server ();
    std::_Exit (0);
  }

  /* Layout the reinit crash child hands to the restarting child. */
  struct reinit_layout
  {
    VFID oos_vfid;
    VPID dead_slot_vpid;
    int user_pages;
    bool has_other_insert;
    VFID other_oos_vfid;
    OID other_oid;
  };

  const int NUM_DEAD_SLOTS = 3;	/* three dead ANCHORED slots leave no room for a maximum-size chunk */

  int
  count_user_pages (const VFID &oos_vfid)
  {
    OOS_STATS_INFO info;
    if (oos_get_stats_by_vfid (thread_p, oos_vfid, &info) != NO_ERROR)
      {
	return -1;
      }
    return info.num_user_pages;
  }

  /* The set of emptied pages and the bestspace hints die with the process, so only the in-process state of the
   * crashing child needs clearing: without it the insert takes the page through the hint and not the growth. */
  bool
  clear_bestspace_hints (const VFID &oos_vfid)
  {
    (void) bridge_oos_stats_del_bestspace_by_vfid (thread_p, &oos_vfid);

    VPID hdr_vpid = VPID_INITIALIZER;
    if (file_get_sticky_first_page (thread_p, &oos_vfid, &hdr_vpid) != NO_ERROR)
      {
	return false;
      }
    PAGE_PTR hdr_page = pgbuf_fix (thread_p, &hdr_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
    if (hdr_page == nullptr)
      {
	return false;
      }
    OOS_HDR_STATS *oos_hdr = bridge_oos_get_header_stats_ptr (thread_p, hdr_page);
    if (oos_hdr == nullptr)
      {
	pgbuf_unfix_and_init (thread_p, hdr_page);
	return false;
      }
    for (int i = 0; i < OOS_NUM_BEST_SPACESTATS; i++)
      {
	VPID_SET_NULL (&oos_hdr->estimates.best[i].vpid);
	oos_hdr->estimates.best[i].freespace = 0;
	VPID_SET_NULL (&oos_hdr->estimates.second_best[i]);
      }
    oos_hdr->estimates.num_second_best = 0;
    oos_hdr->estimates.head_second_best = 0;
    oos_hdr->estimates.tail_second_best = 0;
    oos_hdr->estimates.num_other_high_best = 0;
    LOG_DATA_ADDR addr;
    addr.vfid = NULL;
    addr.pgptr = hdr_page;
    addr.offset = 0;
    log_skip_logging (thread_p, &addr);
    pgbuf_set_dirty (thread_p, hdr_page, FREE);
    return true;
  }

  /* A string that stores exactly one chunk of the maximum size. */
  std::string
  largest_chunk_string ()
  {
    return test_oos_utils::make_repeated_pattern_string (bridge_oos_get_max_chunk_size_within_page () - 1);
  }

  /* Step 1: empty a page that keeps dead slots, then let an open transaction's growth reinitialize it and insert
   * into it, and stop the process with the log flushed through the insert and the transaction uncommitted. */
  void
  crash_after_reinit_before_commit (int layout_fd)
  {
    reinit_layout layout {};
    if (boot_server () != NO_ERROR || oos_create_file (thread_p, layout.oos_vfid) != NO_ERROR)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }

    OID small_oids[NUM_DEAD_SLOTS + 1];
    for (OID &oid : small_oids)
      {
	RECDES rec {};
	if (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (100), rec)
	    != NO_ERROR)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
	int err = test_oos_utils::oos_insert_from_recdes (thread_p, layout.oos_vfid, rec, oid);
	recdes_free_data_area (&rec);
	if (err != NO_ERROR || oid.pageid != small_oids[0].pageid)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
      }
    for (const OID &oid : small_oids)
      {
	if (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, layout.oos_vfid, oid) != NO_ERROR)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
      }
    layout.dead_slot_vpid.volid = small_oids[0].volid;
    layout.dead_slot_vpid.pageid = small_oids[0].pageid;
    layout.user_pages = count_user_pages (layout.oos_vfid);
    if (!commit_current_tran () || layout.user_pages != 2 || !clear_bestspace_hints (layout.oos_vfid))
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    const std::string largest = largest_chunk_string ();
    RECDES rec {};
    if (test_oos_utils::from_string_into_recdes (largest, rec) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    bridge_oos_debug_counters_reset ();
    OID large_oid = OID_INITIALIZER;
    if (test_oos_utils::oos_insert_from_recdes (thread_p, layout.oos_vfid, rec, large_oid) != NO_ERROR
	|| bridge_oos_debug_counters_get ().reclaim_growth_reinit_pages != 1ULL
	|| large_oid.pageid != layout.dead_slot_vpid.pageid || count_user_pages (layout.oos_vfid) != 2)
      {
	/* The scenario did not reach the reinitialization of the dead-slot page. */
	std::_Exit (EXIT_SETUP_FAILED);
      }
    recdes_free_data_area (&rec);

    if (write (layout_fd, &layout, sizeof (layout)) != (ssize_t) sizeof (layout))
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    /* The reinitialization and the insert are in the log on disk; the transaction never commits and no data page
     * is written by this process. */
    logpb_force_flush_pages (thread_p);
    std::_Exit (EXIT_CRASHED_AFTER_REINIT);
  }

  /* Step 1 (gap case): crash immediately after oos_reinit_empty_page flushes RVPGBUF_NEW_PAGE (redo-only),
   * before oos_insert_record_in_fixed_page logs RVOOS_INSERT. When with_active_undo is true, the crashing
   * transaction also holds an uncommitted RVOOS_INSERT in another OOS file so restart recovery runs its UNDO
   * phase against this transaction. */
  void
  crash_between_reinit_and_insert (int layout_fd, bool with_active_undo)
  {
    reinit_layout layout {};
    if (boot_server () != NO_ERROR || oos_create_file (thread_p, layout.oos_vfid) != NO_ERROR)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }
    if (with_active_undo)
      {
	if (oos_create_file (thread_p, layout.other_oos_vfid) != NO_ERROR)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
	layout.has_other_insert = true;
      }

    OID small_oids[NUM_DEAD_SLOTS + 1];
    for (OID &oid : small_oids)
      {
	RECDES rec {};
	if (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (100), rec)
	    != NO_ERROR)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
	int err = test_oos_utils::oos_insert_from_recdes (thread_p, layout.oos_vfid, rec, oid);
	recdes_free_data_area (&rec);
	if (err != NO_ERROR || oid.pageid != small_oids[0].pageid)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
      }
    for (const OID &oid : small_oids)
      {
	if (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, layout.oos_vfid, oid) != NO_ERROR)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
      }
    layout.dead_slot_vpid.volid = small_oids[0].volid;
    layout.dead_slot_vpid.pageid = small_oids[0].pageid;
    layout.user_pages = count_user_pages (layout.oos_vfid);
    if (!commit_current_tran () || layout.user_pages != 2 || !clear_bestspace_hints (layout.oos_vfid))
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    if (with_active_undo)
      {
	RECDES other_rec {};
	if (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (100), other_rec)
	    != NO_ERROR)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
	int err = test_oos_utils::oos_insert_from_recdes (thread_p, layout.other_oos_vfid, other_rec, layout.other_oid);
	recdes_free_data_area (&other_rec);
	if (err != NO_ERROR)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
      }

    const std::string largest = largest_chunk_string ();
    RECDES rec {};
    if (test_oos_utils::from_string_into_recdes (largest, rec) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    if (write (layout_fd, &layout, sizeof (layout)) != (ssize_t) sizeof (layout))
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    oos_test_exit_after_empty_page_reinit (EXIT_CRASHED_BETWEEN_REINIT_AND_INSERT);
    OID large_oid = OID_INITIALIZER;
    (void) test_oos_utils::oos_insert_from_recdes (thread_p, layout.oos_vfid, rec, large_oid);
    oos_test_exit_after_empty_page_reinit (0);
    recdes_free_data_area (&rec);
    std::_Exit (EXIT_INSERT_RETURNED);
  }

  /* Step 2: recovery has replayed the reinitialization and undone the insert. The page must be an empty OOS page,
   * and the next maximum-size insert must take it instead of growing the file. */
  void
  recover_and_reuse_reinitialized_page (const reinit_layout &layout, bool verify_reinitialized)
  {
    if (boot_server () != NO_ERROR)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }

    if (layout.has_other_insert && !oos_unreadable (layout.other_oid))
      {
	std::_Exit (EXIT_OTHER_UNDO_FAILED);
      }

    PAGE_PTR page = pgbuf_fix (thread_p, &layout.dead_slot_vpid, OLD_PAGE, PGBUF_LATCH_READ,
			       PGBUF_UNCONDITIONAL_LATCH);
    if (page == nullptr || pgbuf_get_page_ptype (thread_p, page) != PAGE_OOS)
      {
	std::_Exit (EXIT_PAGE_NOT_OOS);
      }
    const int records = spage_number_of_records (page);
    const int max_space = spage_max_space_for_new_record (thread_p, page);
    pgbuf_unfix_and_init (thread_p, page);
    if (records != 0)
      {
	std::_Exit (EXIT_PAGE_NOT_EMPTY);
      }
    if (verify_reinitialized
	&& max_space < bridge_oos_get_max_chunk_size_within_page () - 1 + OOS_RECORD_HEADER_SIZE)
      {
	std::_Exit (EXIT_PAGE_NOT_REINITIALIZED);
      }
    if (count_user_pages (layout.oos_vfid) != layout.user_pages)
      {
	std::_Exit (EXIT_FILE_PAGES_CHANGED);
      }

    const std::string largest = largest_chunk_string ();
    RECDES rec {};
    if (test_oos_utils::from_string_into_recdes (largest, rec) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    bridge_oos_debug_counters_reset ();
    OID reuse_oid = OID_INITIALIZER;
    if (test_oos_utils::oos_insert_from_recdes (thread_p, layout.oos_vfid, rec, reuse_oid) != NO_ERROR)
      {
	std::_Exit (EXIT_REUSE_FAILED);
      }
    recdes_free_data_area (&rec);
    if (count_user_pages (layout.oos_vfid) != layout.user_pages || reuse_oid.pageid != layout.dead_slot_vpid.pageid)
      {
	std::_Exit (EXIT_FILE_GREW);
      }
    if (verify_reinitialized && bridge_oos_debug_counters_get ().reclaim_growth_reinit_pages != 0ULL)
      {
	std::_Exit (EXIT_PAGE_NOT_REINITIALIZED);
      }
    RECDES out {};
    if (test_oos_utils::oos_read_with_alloc (thread_p, reuse_oid, out) != NO_ERROR
	|| std::string (out.data) != largest)
      {
	std::_Exit (EXIT_VALUE_LOST);
      }
    recdes_free_data_area (&out);

    VFID oos_vfid = layout.oos_vfid;
    (void) oos_remove_file (thread_p, oos_vfid);
    if (layout.has_other_insert)
      {
	VFID other_vfid = layout.other_oos_vfid;
	(void) oos_remove_file (thread_p, other_vfid);
      }
    (void) commit_current_tran ();
    shutdown_server ();
    std::_Exit (0);
  }

  /* OosServerVacuumCrashRecovery */

  const int EXIT_CRASHED_IN_RECLAIM = 44;
  const int EXIT_RECLAIM_NOT_REACHED = 13;
  const int EXIT_SLOT_NOT_REUSED = 14;
  const int EXIT_REUSED_ROW_LOST = 24;
  const int EXIT_RECLAIM_LEFT_CHAIN = 25;
  const int REUSED_ROW_DATA_SIZE = 64;
  const char REUSED_ROW_MARK = 'R';

  struct reuse_layout
  {
    HFID hfid;
    HFID filler_hfid;
    OID class_oid;
    OID removed_oid;
    OID oos_oids[2];
  };

  std::mutex reclaim_mutex;
  std::condition_variable reclaim_cv;
  bool reclaim_reached = false;

  /* Holds the vacuum worker in the reclaim postpone until the process stops. */
  void
  hold_reclaim_until_exit (THREAD_ENTRY *worker_thread_p)
  {
    if (!vacuum_is_thread_vacuum_worker (worker_thread_p))
      {
	return;
      }
    std::unique_lock<std::mutex> lock (reclaim_mutex);
    reclaim_reached = true;
    reclaim_cv.notify_all ();
    reclaim_cv.wait (lock, [] { return false; });
  }

  bool
  wait_for_reclaim_reached (int timeout_sec)
  {
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (timeout_sec);
    while (std::chrono::steady_clock::now () < deadline)
      {
	{
	  std::lock_guard<std::mutex> lock (reclaim_mutex);
	  if (reclaim_reached)
	    {
	      return true;
	    }
	}
	(void) vacuum_wakeup_master_daemon ();
	std::this_thread::sleep_for (std::chrono::milliseconds (100));
      }
    return false;
  }

  /* Vacuum takes a block only once the log moved two blocks past it. */
  bool
  close_log_block (HFID &filler_hfid, const OID &class_oid, VACUUM_LOG_BLOCKID blockid)
  {
    HEAP_SCANCACHE scan_cache;
    start_scan_cache (scan_cache, filler_hfid, class_oid);
    bool ok = true;
    while (ok && vacuum_get_log_blockid (log_Gl.prior_info.prior_lsa.load ().pageid) <= blockid + 1)
      {
	RECDES filler {};
	ok = build_plain_heap_recdes (4096, filler) == NO_ERROR;
	if (ok)
	  {
	    HEAP_OPERATION_CONTEXT ctx;
	    heap_create_insert_context (&ctx, &filler_hfid, (OID *) &class_oid, &filler, &scan_cache);
	    ok = heap_insert_logical (thread_p, &ctx, NULL) == NO_ERROR;
	    recdes_free_data_area (&filler);
	  }
      }
    (void) heap_scancache_end (thread_p, &scan_cache);
    return ok && commit_current_tran ();
  }

  /* Step 1: delete the row, hold vacuum's reclaim, reuse the freed slot, commit, and stop. */
  void
  crash_after_reusing_vacuumed_slot (int layout_fd)
  {
    reuse_layout layout {};
    if (boot_server () != NO_ERROR)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }
    VFID oos_vfid = VFID_INITIALIZER;
    if (xlocator_find_class_oid (thread_p, "db_user", &layout.class_oid, NULL_LOCK) != LC_CLASSNAME_EXIST
	|| xheap_create (thread_p, &layout.hfid, &layout.class_oid, true) != NO_ERROR
	|| xheap_create (thread_p, &layout.filler_hfid, &layout.class_oid, false) != NO_ERROR
	|| !heap_oos_find_vfid (thread_p, &layout.hfid, &oos_vfid, true) || !commit_current_tran ())
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    /* the row lives on the heap header page */
    HEAP_SCANCACHE scan_cache;
    start_scan_cache (scan_cache, layout.hfid, layout.class_oid);
    RECDES heap_rec {};
    if (insert_oos_value (oos_vfid, 'a', layout.oos_oids[0]) != NO_ERROR
	|| insert_oos_value (oos_vfid, 'b', layout.oos_oids[1]) != NO_ERROR
	|| build_heap_recdes_with_oos (layout.class_oid, layout.oos_oids[0], layout.oos_oids[1], VALUE_SIZE,
				       heap_rec) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    HEAP_OPERATION_CONTEXT insert_ctx;
    heap_create_insert_context (&insert_ctx, &layout.hfid, &layout.class_oid, &heap_rec, &scan_cache);
    int err = heap_insert_logical (thread_p, &insert_ctx, NULL);
    layout.removed_oid = insert_ctx.res_oid;
    recdes_free_data_area (&heap_rec);
    if (err != NO_ERROR || !commit_current_tran () || layout.removed_oid.pageid != layout.hfid.hpgid)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    oos_test_set_reclaim_postpone_hook (hold_reclaim_until_exit);
    HEAP_OPERATION_CONTEXT delete_ctx;
    heap_create_delete_context (&delete_ctx, &layout.hfid, &layout.removed_oid, &layout.class_oid, &scan_cache);
    if (heap_delete_logical (thread_p, &delete_ctx) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    const VACUUM_LOG_BLOCKID delete_block = vacuum_get_log_blockid (log_Gl.prior_info.prior_lsa.load ().pageid);
    if (!commit_current_tran () || !close_log_block (layout.filler_hfid, layout.class_oid, delete_block))
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    if (!wait_for_reclaim_reached (40))
      {
	std::_Exit (EXIT_RECLAIM_NOT_REACHED);
      }

    /* Vacuum released the header page at LOG_SYSOP_START_POSTPONE: insert into it, which reuses the freed slot. */
    RECDES reused_rec {};
    if (build_plain_heap_recdes (REUSED_ROW_DATA_SIZE, reused_rec) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    std::memset (reused_rec.data + HEAP_HDR_SIZE, REUSED_ROW_MARK, REUSED_ROW_DATA_SIZE);
    const VPID header_vpid = { layout.hfid.hpgid, layout.hfid.vfid.volid };
    PGBUF_WATCHER header_watcher;
    PGBUF_INIT_WATCHER (&header_watcher, PGBUF_ORDERED_HEAP_HDR, &layout.hfid);
    if (pgbuf_ordered_fix (thread_p, &header_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &header_watcher) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    HEAP_OPERATION_CONTEXT reuse_ctx;
    heap_create_insert_context (&reuse_ctx, &layout.hfid, &layout.class_oid, &reused_rec, &scan_cache);
    err = heap_insert_logical (thread_p, &reuse_ctx, &header_watcher);
    if (header_watcher.pgptr != NULL)
      {
	pgbuf_ordered_unfix (thread_p, &header_watcher);
      }
    recdes_free_data_area (&reused_rec);
    (void) heap_scancache_end (thread_p, &scan_cache);
    if (err != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    if (!OID_EQ (&reuse_ctx.res_oid, &layout.removed_oid))
      {
	std::_Exit (EXIT_SLOT_NOT_REUSED);
      }
    /* the commit flushes the log through its commit record, which follows vacuum's LOG_SYSOP_START_POSTPONE */
    if (!commit_current_tran ())
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    if (write (layout_fd, &layout, sizeof (layout)) != (ssize_t) sizeof (layout))
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    std::_Exit (EXIT_CRASHED_IN_RECLAIM);
  }

  /* Step 2: restart, then check the row in the reused slot and the chain of the removed row. */
  void
  recover_reused_slot (const reuse_layout &layout_in)
  {
    reuse_layout layout = layout_in;
    if (boot_server () != NO_ERROR)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }

    bool row_kept = false;
    const VPID header_vpid = { layout.hfid.hpgid, layout.hfid.vfid.volid };
    PAGE_PTR header_page = pgbuf_fix (thread_p, &header_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
    if (header_page != NULL)
      {
	RECDES peeked {};
	if (spage_get_record (thread_p, header_page, layout.removed_oid.slotid, &peeked, PEEK) == S_SUCCESS
	    && peeked.type == REC_HOME && peeked.length >= REUSED_ROW_DATA_SIZE)
	  {
	    row_kept = true;
	    for (int i = 1; i <= REUSED_ROW_DATA_SIZE; i++)
	      {
		row_kept = row_kept && peeked.data[peeked.length - i] == REUSED_ROW_MARK;
	      }
	  }
	pgbuf_unfix_and_init (thread_p, header_page);
      }
    er_clear ();
    if (!row_kept)
      {
	std::_Exit (EXIT_REUSED_ROW_LOST);
      }
    if (!oos_unreadable (layout.oos_oids[0]) || !oos_unreadable (layout.oos_oids[1]))
      {
	std::_Exit (EXIT_RECLAIM_LEFT_CHAIN);
      }

    (void) xheap_destroy (thread_p, &layout.hfid, &layout.class_oid);
    (void) xheap_destroy (thread_p, &layout.filler_hfid, &layout.class_oid);
    shutdown_server ();
    std::_Exit (0);
  }

  /* OosServerVacuumRestart */

  const int EXIT_STOPPED_WHILE_BLOCK_WAITS = 45;
  const int EXIT_BLOCK_NOT_INTERRUPTED = 15;
  const int EXIT_VACUUMED_WHILE_HELD = 27;
  const int EXIT_RESTART_LEFT_CHAIN = 28;
  const int EXIT_RESTART_KEPT_WAIT = 29;

  struct restart_layout
  {
    HFID hfid;
    OID class_oid;
    OID heap_oid;
    OID oos_oids[2];
    VACUUM_LOG_BLOCKID delete_block;
  };

  std::string
  read_server_log (size_t from)
  {
    std::ifstream in (er_get_msglog_filename ());
    std::string text ((std::istreambuf_iterator<char> (in)), std::istreambuf_iterator<char> ());
    return text.size () >= from ? text.substr (from) : text;
  }

  /* Interrupted runs of a log block that the vacuum master logged since the server log had from_size bytes. */
  int
  interrupted_runs (VACUUM_LOG_BLOCKID block, size_t from_size)
  {
    const std::string log = read_server_log (from_size);
    const std::string line = "Processing log block " + std::to_string (block) + " is interrupted (";
    int n = 0;
    for (size_t pos = log.find (line); pos != std::string::npos; pos = log.find (line, pos + line.size ()))
      {
	n++;
      }
    return n;
  }

  /* Step 1: delete a row, hold its heap header through two interrupted vacuum runs of the delete's block, and stop. */
  void
  stop_while_interrupted_block_waits (int layout_fd)
  {
    /* The heap header wait of vacuum fails at once in a debug build, and after 2 seconds in a release build. */
    if (setenv ("CUBRID_FAULT_INJECTION_IDS", "800000", 1) != 0
	|| setenv ("CUBRID_PAGE_LATCH_TIMEOUT_IN_MSECS", "2000", 1) != 0 || boot_server () != NO_ERROR)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }
    restart_layout layout {};
    VFID oos_vfid = VFID_INITIALIZER;
    if (xlocator_find_class_oid (thread_p, "db_user", &layout.class_oid, NULL_LOCK) != LC_CLASSNAME_EXIST
	|| xheap_create (thread_p, &layout.hfid, &layout.class_oid, true) != NO_ERROR
	|| !heap_oos_find_vfid (thread_p, &layout.hfid, &oos_vfid, true) || !commit_current_tran ())
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    /* The row goes to a new page, so that vacuum needs the heap header only for the OOS file lookup. */
    HEAP_SCANCACHE scan_cache;
    start_scan_cache (scan_cache, layout.hfid, layout.class_oid);
    RECDES heap_rec {};
    if (insert_oos_value (oos_vfid, 'a', layout.oos_oids[0]) != NO_ERROR
	|| insert_oos_value (oos_vfid, 'b', layout.oos_oids[1]) != NO_ERROR
	|| build_heap_recdes_with_oos (layout.class_oid, layout.oos_oids[0], layout.oos_oids[1], VALUE_SIZE,
				       heap_rec) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    VPID home_vpid = VPID_INITIALIZER;
    PGBUF_WATCHER home_watcher;
    int err = heap_alloc_new_pages (thread_p, &layout.hfid, 1, &home_vpid, &home_watcher, NULL);
    HEAP_OPERATION_CONTEXT insert_ctx;
    if (err == NO_ERROR)
      {
	heap_create_insert_context (&insert_ctx, &layout.hfid, &layout.class_oid, &heap_rec, &scan_cache);
	err = heap_insert_logical (thread_p, &insert_ctx, &home_watcher);
	layout.heap_oid = insert_ctx.res_oid;
      }
    recdes_free_data_area (&heap_rec);
    if (err != NO_ERROR || !commit_current_tran () || layout.heap_oid.pageid != home_vpid.pageid)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    HEAP_OPERATION_CONTEXT delete_ctx;
    heap_create_delete_context (&delete_ctx, &layout.hfid, &layout.heap_oid, &layout.class_oid, &scan_cache);
    if (heap_delete_logical (thread_p, &delete_ctx) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    (void) heap_scancache_end (thread_p, &scan_cache);
    layout.delete_block = vacuum_get_log_blockid (log_Gl.prior_info.prior_lsa.load ().pageid);
    if (!commit_current_tran ())
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    const size_t log_start = read_server_log (0).size ();
    const VPID header_vpid = { layout.hfid.hpgid, layout.hfid.vfid.volid };
    PGBUF_WATCHER header_watcher;
    PGBUF_INIT_WATCHER (&header_watcher, PGBUF_ORDERED_HEAP_HDR, &layout.hfid);
    if (pgbuf_ordered_fix (thread_p, &header_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &header_watcher) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    /* A transaction must hold no pages when it ends, so OOS inserts, which are no vacuum work, and a log flush move
     * the log two blocks past the delete. */
    for (int guard = 0;
	 vacuum_get_log_blockid (log_Gl.prior_info.prior_lsa.load ().pageid) <= layout.delete_block + 1; guard++)
      {
	OID filler_oid = OID_INITIALIZER;
	if (guard >= 20000 || insert_oos_value (oos_vfid, 'f', filler_oid) != NO_ERROR)
	  {
	    std::_Exit (EXIT_SETUP_FAILED);
	  }
      }
    LOG_LSA flush_lsa = log_Gl.prior_info.prev_lsa;
    logpb_flush_pages (thread_p, &flush_lsa);

    const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (30);
    while (interrupted_runs (layout.delete_block, log_start) < 2 && std::chrono::steady_clock::now () < deadline)
      {
	(void) vacuum_wakeup_master_daemon ();
	std::this_thread::sleep_for (std::chrono::milliseconds (100));
      }
    if (interrupted_runs (layout.delete_block, log_start) < 2)
      {
	std::_Exit (EXIT_BLOCK_NOT_INTERRUPTED);
      }
    if (oos_unreadable (layout.oos_oids[0]) || oos_unreadable (layout.oos_oids[1]))
      {
	std::_Exit (EXIT_VACUUMED_WHILE_HELD);
      }

    if (write (layout_fd, &layout, sizeof (layout)) != (ssize_t) sizeof (layout))
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    /* The block now waits 2 seconds; stop while it waits and the header is held. */
    std::_Exit (EXIT_STOPPED_WHILE_BLOCK_WAITS);
  }

  /* Step 2: restart, then vacuum must run the interrupted block again, without the wait it had before the stop, and
   * reclaim the deleted row's OOS values. */
  void
  restart_and_vacuum_waiting_block (const restart_layout &layout_in)
  {
    restart_layout layout = layout_in;
    if (boot_server () != NO_ERROR)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }
    const auto booted = std::chrono::steady_clock::now ();
    const auto deadline = booted + std::chrono::seconds (30);
    while ((!oos_unreadable (layout.oos_oids[0]) || !oos_unreadable (layout.oos_oids[1]))
	   && std::chrono::steady_clock::now () < deadline)
      {
	(void) vacuum_wakeup_master_daemon ();
	std::this_thread::sleep_for (std::chrono::milliseconds (20));
      }
    const long long reclaimed_ms = (long long) std::chrono::duration_cast<std::chrono::milliseconds>
				   (std::chrono::steady_clock::now () - booted).count ();
    printf ("[CBRD-28276] restart: OOS values of block %lld reclaimed %lld ms after the boot\n",
	    (long long) layout.delete_block, reclaimed_ms);
    fflush (stdout);
    if (!oos_unreadable (layout.oos_oids[0]) || !oos_unreadable (layout.oos_oids[1]))
      {
	std::_Exit (EXIT_RESTART_LEFT_CHAIN);
      }
    if (reclaimed_ms >= 2000)
      {
	/* The block waited 2 seconds when the server stopped. */
	std::_Exit (EXIT_RESTART_KEPT_WAIT);
      }

    (void) xheap_destroy (thread_p, &layout.hfid, &layout.class_oid);
    shutdown_server ();
    std::_Exit (0);
  }

  const int EXIT_STOPPED_AFTER_REDISTRIBUTE = 49;
  const int EXIT_ROW_HEADER_CHANGED = 61;
  const int EXIT_ROW_LOST = 62;
  const int EXIT_ROW_DATA_CHANGED = 63;
  const int EXIT_INSID_DROPPED = 64;
  /* The flags of the source headers. The third row has all flags, as a header that was set to the maximum size. */
  const int REDISTRIBUTED_FLAGS[] =
  {
    OR_MVCC_FLAG_VALID_INSID,
    OR_MVCC_FLAG_VALID_INSID | OR_MVCC_FLAG_VALID_DELID,
    OR_MVCC_FLAG_VALID_INSID | OR_MVCC_FLAG_VALID_DELID | OR_MVCC_FLAG_VALID_PREV_VERSION,
    OR_MVCC_FLAG_VALID_DELID
  };
  const int NUM_REDISTRIBUTED_ROWS = sizeof (REDISTRIBUTED_FLAGS) / sizeof (REDISTRIBUTED_FLAGS[0]);
  const int REDISTRIBUTED_DATA_SIZE = 64;

  struct redistribute_layout
  {
    HFID hfid;
    OID class_oid;
    MVCCID delid;			/* the DELID of the rows with a DELID flag */
    OID heap_oids[NUM_REDISTRIBUTED_ROWS];
    int lengths[NUM_REDISTRIBUTED_ROWS];
    MVCC_REC_HEADER headers[NUM_REDISTRIBUTED_ROWS];
  };

  char
  redistributed_data_byte (int row, int pos)
  {
    return (char) (row * 71 + pos + 1);
  }

  /* The header and the length of the record of the row stored at oid, and whether its data is what was inserted. */
  bool
  read_stored_row (const OID &oid, int row, MVCC_REC_HEADER &header, int &length, bool &is_data_same)
  {
    const VPID vpid = { oid.pageid, oid.volid };
    PAGE_PTR page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
    if (page == NULL)
      {
	return false;
      }
    RECDES stored {};
    const bool ok = spage_get_record (thread_p, page, oid.slotid, &stored, PEEK) == S_SUCCESS
		    && stored.type == REC_HOME && or_mvcc_get_header (&stored, &header) == NO_ERROR;
    length = stored.length;
    is_data_same = ok && length >= HEAP_HDR_SIZE + REDISTRIBUTED_DATA_SIZE;
    for (int pos = 0; is_data_same && pos < REDISTRIBUTED_DATA_SIZE; pos++)
      {
	is_data_same = stored.data[length - REDISTRIBUTED_DATA_SIZE + pos] == redistributed_data_byte (row, pos);
      }
    pgbuf_unfix_and_init (thread_p, page);
    return ok;
  }

  /* Inserts a row as redistribution does, from a source with these header flags and values, and reads it back. */
  void
  insert_redistributed_row (const redistribute_layout &layout, HEAP_SCANCACHE &scan_cache, int row, int flags,
			    MVCCID insid, OID &oid, MVCC_REC_HEADER &stored_header, int &stored_length)
  {
    RECDES heap_rec {};
    MVCC_REC_HEADER header = MVCC_REC_HEADER_INITIALIZER;
    MVCC_SET_FLAG (&header, flags);
    MVCC_SET_INSID (&header, insid);
    MVCC_SET_DELID (&header, layout.delid);
    if (build_plain_heap_recdes (REDISTRIBUTED_DATA_SIZE, heap_rec) != NO_ERROR
	|| or_mvcc_set_header (&heap_rec, &header) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    for (int pos = 0; pos < REDISTRIBUTED_DATA_SIZE; pos++)
      {
	heap_rec.data[heap_rec.length - REDISTRIBUTED_DATA_SIZE + pos] = redistributed_data_byte (row, pos);
      }
    HEAP_OPERATION_CONTEXT ctx;
    heap_create_insert_context (&ctx, const_cast<HFID *> (&layout.hfid), const_cast<OID *> (&layout.class_oid),
				&heap_rec, &scan_cache);
    ctx.update_in_place = UPDATE_INPLACE_OLD_MVCCID;
    const int err = heap_insert_logical (thread_p, &ctx, NULL);
    oid = ctx.res_oid;
    recdes_free_data_area (&heap_rec);
    bool is_data_same = false;
    if (err != NO_ERROR || !read_stored_row (oid, row, stored_header, stored_length, is_data_same) || !is_data_same)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
  }

  /* Step 1: insert rows as redistribution does, commit, and stop before the heap page is written. An INSID is
   * MVCCID_ALL_VISIBLE, a previous version LSA is null, and a DELID is MVCCID_NULL or the MVCCID of a committed
   * transaction. One more row has an INSID with a value, which the insert must keep. That row is checked only here:
   * redo gives it the MVCCID of the inserting transaction. */
  void
  stop_after_redistribute_insert (int layout_fd, bool with_null_delid)
  {
    if (setenv ("CUBRID_VACUUM_DISABLE", "yes", 1) != 0 || boot_server () != NO_ERROR)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }
    redistribute_layout layout {};
    if (xlocator_find_class_oid (thread_p, "db_user", &layout.class_oid, NULL_LOCK) != LC_CLASSNAME_EXIST
	|| xheap_create (thread_p, &layout.hfid, &layout.class_oid, false) != NO_ERROR)
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    const MVCCID committed_mvccid = logtb_get_current_mvccid (thread_p);
    layout.delid = with_null_delid ? MVCCID_NULL : committed_mvccid;
    if (!commit_current_tran ())
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }

    HEAP_SCANCACHE scan_cache;
    start_scan_cache (scan_cache, layout.hfid, layout.class_oid);
    for (int i = 0; i < NUM_REDISTRIBUTED_ROWS; i++)
      {
	insert_redistributed_row (layout, scan_cache, i, REDISTRIBUTED_FLAGS[i], MVCCID_ALL_VISIBLE,
				  layout.heap_oids[i], layout.headers[i], layout.lengths[i]);
      }
    OID valued_oid = OID_INITIALIZER;
    MVCC_REC_HEADER valued_header = MVCC_REC_HEADER_INITIALIZER;
    int valued_length = 0;
    insert_redistributed_row (layout, scan_cache, NUM_REDISTRIBUTED_ROWS, OR_MVCC_FLAG_VALID_INSID, committed_mvccid,
			      valued_oid, valued_header, valued_length);
    if (valued_header.mvcc_flag != OR_MVCC_FLAG_VALID_INSID || MVCC_GET_INSID (&valued_header) != committed_mvccid
	|| valued_length != HEAP_HDR_SIZE + OR_MVCCID_SIZE + REDISTRIBUTED_DATA_SIZE)
      {
	std::_Exit (EXIT_INSID_DROPPED);
      }
    (void) heap_scancache_end (thread_p, &scan_cache);

    if (!commit_current_tran () || write (layout_fd, &layout, sizeof (layout)) != (ssize_t) sizeof (layout))
      {
	std::_Exit (EXIT_SETUP_FAILED);
      }
    std::_Exit (EXIT_STOPPED_AFTER_REDISTRIBUTE);
  }

  /* Step 2: restart; the rows must be as they were before the stop, with no flag but that of a valid DELID. */
  void
  recover_redistributed_rows (const redistribute_layout &layout)
  {
    if (setenv ("CUBRID_VACUUM_DISABLE", "yes", 1) != 0 || boot_server () != NO_ERROR)
      {
	std::_Exit (EXIT_BOOT_FAILED);
      }
    int result = 0;
    for (int i = 0; i < NUM_REDISTRIBUTED_ROWS; i++)
      {
	const MVCC_REC_HEADER &before = layout.headers[i];
	MVCC_REC_HEADER after = MVCC_REC_HEADER_INITIALIZER;
	int length = 0;
	bool is_data_same = false;
	if (!read_stored_row (layout.heap_oids[i], i, after, length, is_data_same))
	  {
	    std::_Exit (EXIT_ROW_LOST);
	  }
	printf ("[CBRD-28463] row %d: flags %d -> %d, INSID %llu -> %llu, DELID %llu -> %llu, length %d -> %d\n", i,
		(int) before.mvcc_flag, (int) after.mvcc_flag, (unsigned long long) MVCC_GET_INSID (&before),
		(unsigned long long) MVCC_GET_INSID (&after), (unsigned long long) MVCC_GET_DELID (&before),
		(unsigned long long) MVCC_GET_DELID (&after), layout.lengths[i], length);
	if (after.mvcc_flag != before.mvcc_flag || MVCC_GET_INSID (&after) != MVCC_GET_INSID (&before)
	    || MVCC_GET_DELID (&after) != MVCC_GET_DELID (&before) || length != layout.lengths[i])
	  {
	    result = EXIT_ROW_HEADER_CHANGED;
	  }
	const bool has_delid = (REDISTRIBUTED_FLAGS[i] & OR_MVCC_FLAG_VALID_DELID) != 0 && layout.delid != MVCCID_NULL;
	if (after.mvcc_flag != (has_delid ? OR_MVCC_FLAG_VALID_DELID : 0)
	    || MVCC_GET_DELID (&after) != (has_delid ? layout.delid : MVCCID_NULL)
	    || length != HEAP_HDR_SIZE + (has_delid ? OR_MVCCID_SIZE : 0) + REDISTRIBUTED_DATA_SIZE)
	  {
	    result = EXIT_ROW_HEADER_CHANGED;
	  }
	if (!is_data_same)
	  {
	    std::_Exit (EXIT_ROW_DATA_CHANGED);
	  }
      }
    fflush (stdout);
    if (result != 0)
      {
	std::_Exit (result);
      }

    shutdown_server ();
    std::_Exit (0);
  }

  /* Waits for the child at most 50 seconds, so that a hung child fails the case within the ctest timeout. */
  int
  wait_child (pid_t pid)
  {
    int status = -1;
    if (pid < 0)
      {
	return -1;
      }
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (50);
    pid_t waited = 0;
    while ((waited = waitpid (pid, &status, WNOHANG)) == 0 && std::chrono::steady_clock::now () < deadline)
      {
	std::this_thread::sleep_for (std::chrono::milliseconds (100));
      }
    if (waited == 0)
      {
	(void) kill (pid, SIGKILL);
	(void) waitpid (pid, &status, 0);
	return -2;
      }
    if (waited != pid)
      {
	return -1;
      }
    if (WIFSIGNALED (status))
      {
	return 128 + WTERMSIG (status);
      }
    return WIFEXITED (status) ? WEXITSTATUS (status) : -1;
  }
  void
  run_reinit_gap_recovery_test (bool with_active_undo)
  {
    int fds[2];
    ASSERT_EQ (pipe (fds), 0);

    fflush (NULL);
    pid_t pid = fork ();
    if (pid == 0)
      {
	close (fds[0]);
	crash_between_reinit_and_insert (fds[1], with_active_undo);
      }
    close (fds[1]);
    const int crashed = wait_child (pid);
    reinit_layout layout {};
    const ssize_t got = read (fds[0], &layout, sizeof (layout));
    close (fds[0]);
    ASSERT_EQ (crashed, EXIT_CRASHED_BETWEEN_REINIT_AND_INSERT)
	<< "the child did not stop between empty-page reinitialization and OOS insert (" << EXIT_BOOT_FAILED
	<< ": boot; " << EXIT_SETUP_FAILED << ": setup; " << EXIT_INSERT_RETURNED
	<< ": insert returned without triggering reinit exit)";
    ASSERT_EQ (got, (ssize_t) sizeof (layout));

    fflush (NULL);
    pid = fork ();
    if (pid == 0)
      {
	recover_and_reuse_reinitialized_page (layout, true);
      }
    const int recovered = wait_child (pid);
    EXPECT_EQ (recovered, 0) << "restart: " << EXIT_BOOT_FAILED << ": boot (recovery) failed; " << EXIT_PAGE_NOT_OOS
			     << ": the page is not an OOS page; " << EXIT_PAGE_NOT_EMPTY << ": the page is not empty; "
			     << EXIT_PAGE_NOT_REINITIALIZED << ": the page was not reinitialized by redo; "
			     << EXIT_OTHER_UNDO_FAILED << ": active undo of prior insert did not run; "
			     << EXIT_FILE_PAGES_CHANGED << ": the file's page count changed; " << EXIT_REUSE_FAILED
			     << ": the insert failed; " << EXIT_FILE_GREW << ": the insert did not reuse the page; "
			     << EXIT_VALUE_LOST << ": the value read back differs; 134: abort (assert)";
  }

  void
  run_redistribute_recovery_test (bool with_null_delid)
  {
    int fds[2];
    ASSERT_EQ (pipe (fds), 0);

    fflush (NULL);
    pid_t pid = fork ();
    if (pid == 0)
      {
	close (fds[0]);
	stop_after_redistribute_insert (fds[1], with_null_delid);
      }
    close (fds[1]);
    const int stopped = wait_child (pid);
    redistribute_layout layout {};
    const ssize_t got = read (fds[0], &layout, sizeof (layout));
    close (fds[0]);
    ASSERT_EQ (stopped, EXIT_STOPPED_AFTER_REDISTRIBUTE)
	<< "the child did not stop after the inserts (" << EXIT_BOOT_FAILED << ": boot; " << EXIT_SETUP_FAILED
	<< ": setup; " << EXIT_INSID_DROPPED << ": the insert did not keep an INSID with a value)";
    ASSERT_EQ (got, (ssize_t) sizeof (layout));

    fflush (NULL);
    pid = fork ();
    if (pid == 0)
      {
	recover_redistributed_rows (layout);
      }
    const int recovered = wait_child (pid);
    EXPECT_EQ (recovered, 0) << "restart: " << EXIT_BOOT_FAILED << ": boot (recovery) failed; " << EXIT_ROW_LOST
			     << ": a committed row was lost; " << EXIT_ROW_HEADER_CHANGED
			     << ": the header of a row is wrong; " << EXIT_ROW_DATA_CHANGED
			     << ": the data of a row changed; 134: abort (assert); -2: hung, killed";
  }
}

TEST (OosServerCrashRecovery, CrashInUpdateCommitPostponesThenRestartReclaimsOnlyTheDroppedChains)
{
  int fds[2];
  ASSERT_EQ (pipe (fds), 0);

  fflush (NULL);
  pid_t pid = fork ();
  if (pid == 0)
    {
      close (fds[0]);
      crash_in_update_commit (fds[1]);
    }
  close (fds[1]);
  const int crashed = wait_child (pid);
  crash_layout layout {};
  const ssize_t got = read (fds[0], &layout, sizeof (layout));
  close (fds[0]);
  ASSERT_EQ (crashed, EXIT_CRASHED_IN_POSTPONE)
      << "the committing child did not stop in its drop postpones (" << EXIT_COMMIT_RETURNED
      << ": the commit returned; " << EXIT_BOOT_FAILED << ": boot; " << EXIT_SETUP_FAILED << ": setup)";
  ASSERT_EQ (got, (ssize_t) sizeof (layout));

  fflush (NULL);
  pid = fork ();
  if (pid == 0)
    {
      recover_and_vacuum (layout);
    }
  const int recovered = wait_child (pid);
  EXPECT_EQ (recovered, 0) << "restart and vacuum: " << EXIT_BOOT_FAILED << ": boot (recovery) failed; "
			   << EXIT_OLD_CHAIN_LEFT << ": a dropped chain was not reclaimed; " << EXIT_NEW_CHAIN_LOST
			   << ": a chain the UPDATE wrote was lost; " << EXIT_REUSED_CHAIN_LOST
			   << ": a chain the UPDATE reused was lost; 134: abort (assert)";
}

TEST (OosServerCrashRecovery, CrashAfterEmptyPageReinitBeforeCommitThenRestartKeepsTheEmptyPageForReuse)
{
  int fds[2];
  ASSERT_EQ (pipe (fds), 0);

  fflush (NULL);
  pid_t pid = fork ();
  if (pid == 0)
    {
      close (fds[0]);
      crash_after_reinit_before_commit (fds[1]);
    }
  close (fds[1]);
  const int crashed = wait_child (pid);
  reinit_layout layout {};
  const ssize_t got = read (fds[0], &layout, sizeof (layout));
  close (fds[0]);
  ASSERT_EQ (crashed, EXIT_CRASHED_AFTER_REINIT)
      << "the child did not reach the reinitialization of the dead-slot page (" << EXIT_BOOT_FAILED << ": boot; "
      << EXIT_SETUP_FAILED << ": setup or the insert did not reinitialize the page)";
  ASSERT_EQ (got, (ssize_t) sizeof (layout));

  fflush (NULL);
  pid = fork ();
  if (pid == 0)
    {
      recover_and_reuse_reinitialized_page (layout, false);
    }
  const int recovered = wait_child (pid);
  EXPECT_EQ (recovered, 0) << "restart: " << EXIT_BOOT_FAILED << ": boot (recovery) failed; " << EXIT_PAGE_NOT_OOS
			   << ": the page is not an OOS page; " << EXIT_PAGE_NOT_EMPTY << ": the page is not empty; "
			   << EXIT_FILE_PAGES_CHANGED << ": the file's page count changed; " << EXIT_REUSE_FAILED
			   << ": the insert failed; " << EXIT_FILE_GREW << ": the insert did not reuse the page; "
			   << EXIT_VALUE_LOST << ": the value read back differs; 134: abort (assert)";
}

TEST (OosServerCrashRecovery, CrashBetweenEmptyPageReinitAndInsertThenRestartKeepsTheEmptyPageForReuse)
{
  run_reinit_gap_recovery_test (false);
}

TEST (OosServerCrashRecovery, CrashBetweenEmptyPageReinitAndInsertWithActiveUndoThenRestartKeepsTheEmptyPageForReuse)
{
  run_reinit_gap_recovery_test (true);
}

TEST (OosServerVacuumCrashRecovery, CrashAfterAnInsertReusedTheSlotDuringTheReclaimKeepsTheRowAndEndsTheReclaim)
{
  int fds[2];
  ASSERT_EQ (pipe (fds), 0);

  fflush (NULL);
  pid_t pid = fork ();
  if (pid == 0)
    {
      close (fds[0]);
      crash_after_reusing_vacuumed_slot (fds[1]);
    }
  close (fds[1]);
  const int crashed = wait_child (pid);
  reuse_layout layout {};
  const ssize_t got = read (fds[0], &layout, sizeof (layout));
  close (fds[0]);
  ASSERT_EQ (crashed, EXIT_CRASHED_IN_RECLAIM)
      << "the child did not stop after reusing the slot (" << EXIT_BOOT_FAILED << ": boot; " << EXIT_SETUP_FAILED
      << ": setup; " << EXIT_RECLAIM_NOT_REACHED << ": vacuum never reached the reclaim; " << EXIT_SLOT_NOT_REUSED
      << ": the INSERT did not take the freed slot)";
  ASSERT_EQ (got, (ssize_t) sizeof (layout));

  fflush (NULL);
  pid = fork ();
  if (pid == 0)
    {
      recover_reused_slot (layout);
    }
  const int recovered = wait_child (pid);
  EXPECT_EQ (recovered, 0) << "restart: " << EXIT_BOOT_FAILED << ": boot (recovery) failed; " << EXIT_REUSED_ROW_LOST
			   << ": the committed row in the reused slot was lost; " << EXIT_RECLAIM_LEFT_CHAIN
			   << ": the reclaim of the removed row's chains did not finish; 134: abort (assert); -2: hung, killed";
}

TEST (OosServerVacuumRestart, RestartRunsTheInterruptedBlockAgainAndReclaimsItsChains)
{
  int fds[2];
  ASSERT_EQ (pipe (fds), 0);

  fflush (NULL);
  pid_t pid = fork ();
  if (pid == 0)
    {
      close (fds[0]);
      stop_while_interrupted_block_waits (fds[1]);
    }
  close (fds[1]);
  const int stopped = wait_child (pid);
  restart_layout layout {};
  const ssize_t got = read (fds[0], &layout, sizeof (layout));
  close (fds[0]);
  ASSERT_EQ (stopped, EXIT_STOPPED_WHILE_BLOCK_WAITS)
      << "the child did not stop while the interrupted block waited (" << EXIT_BOOT_FAILED << ": boot; "
      << EXIT_SETUP_FAILED << ": setup; " << EXIT_BLOCK_NOT_INTERRUPTED << ": vacuum did not run the delete's block "
      << "twice; " << EXIT_VACUUMED_WHILE_HELD << ": vacuum reclaimed the OOS values while the header was held)";
  ASSERT_EQ (got, (ssize_t) sizeof (layout));

  fflush (NULL);
  pid = fork ();
  if (pid == 0)
    {
      restart_and_vacuum_waiting_block (layout);
    }
  const int restarted = wait_child (pid);
  EXPECT_EQ (restarted, 0) << "restart: " << EXIT_BOOT_FAILED << ": boot (recovery) failed; "
			   << EXIT_RESTART_LEFT_CHAIN << ": vacuum did not reclaim the deleted row's OOS values; "
			   << EXIT_RESTART_KEPT_WAIT << ": vacuum reclaimed them 2 seconds or more after the boot; "
			   << "134: abort (assert); -2: hung, killed";
}

TEST (HeapServerRedistributeCrashRecovery, RowsWithValidDelidKeepTheirMvccIds)
{
  run_redistribute_recovery_test (false);
}

TEST (HeapServerRedistributeCrashRecovery, RowsWithNullDelidKeepTheirMvccIds)
{
  run_redistribute_recovery_test (true);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  return RUN_ALL_TESTS ();
}
