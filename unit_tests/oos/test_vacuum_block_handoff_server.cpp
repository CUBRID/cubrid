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
 * test_vacuum_block_handoff_server.cpp - log blocks reach vacuum also when the vacuum master is late (CBRD-28863)
 *
 * The log appender hands each finished log block to the vacuum master through a buffer. The tests hold the master, so
 * that the buffer (a ring of RING_CAPACITY blocks here, 1024 in a server) runs full, and delete one row per log block.
 * Every deleted row must be removed in the end.
 *
 * VacuumBlockHandoff.LateMasterLosesNoBlock: the blocks that do not fit wait in the overflow list.
 *
 * VacuumBlockHandoff.*Restart*: the overflow list cannot grow. Vacuum then takes no new blocks, tells so repeatedly in
 * the server log and in the vacuum dump, and the next boot finds the refused blocks in the log.
 *
 * Every boot runs in its own child process, because a process can boot the server only once. A child checks with
 * require (), which prints what failed and ends the child.
 */

#include "test_oos_server_common.hpp"
#include "test_oos_error_log.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <thread>

#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "object_representation.h"
#include "vacuum.h"
#include "xserver_interface.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace
{
  const char *const DB_NAME = "vacuumhandoffdb";
  const int RING_CAPACITY = 8;
  /* One deleted row per log block: more blocks than the ring and the first allocation of the overflow list hold. */
  const int NUM_ROWS = 48;
  const int ALERT_INTERVAL_MSEC = 200;
  const int HEAP_HDR_SIZE = 8;	/* OR_MVCC_REP_SIZE + OR_CHN_SIZE */
  const int MVCC_HEADER_SPARE = 2 * OR_MVCCID_SIZE;

  const int EXIT_CHECK_FAILED = 1;
  const int EXIT_CRASHED_AS_PLANNED = 42;

  enum class stop_kind
  {
    SHUTDOWN,
    CRASH
  };

  struct handoff_layout
  {
    HFID hfid;
    HFID filler_hfid;
    OID class_oid;
    OID rows[NUM_ROWS];
  };

  void
  require (bool condition, const char *what)
  {
    if (!condition)
      {
	fprintf (stderr, "child check failed: %s (last error %d: %s)\n", what, er_errid (), er_msg ());
	fflush (NULL);
	std::_Exit (EXIT_CHECK_FAILED);
      }
  }

  /* SERVER_MODE boot of DB_NAME, as ServerModeEnv does for unittestdb. */
  void
  boot_server ()
  {
    vacuum_test_set_block_data_buffer_capacity (RING_CAPACITY);
    vacuum_test_set_handoff_stopped_alert_interval (ALERT_INTERVAL_MSEC);
    /* the tests read the text of a notification */
    require (setenv ("CUBRID_MSG_LANG", "en_US.utf8", 1) == 0, "message language");

    require (er_init (NULL, ER_NEVER_EXIT) == NO_ERROR, "er_init");
    cubthread::initialize (thread_p);
    require (thread_p != nullptr && msgcat_init () == NO_ERROR && tz_load () == NO_ERROR, "thread, message, tz init");
    (void) sysprm_load_and_init (DB_NAME, NULL, SYSPRM_LOAD_ALL);
    require (sync_initialize_sync_stats () == NO_ERROR && csect_initialize_static_critical_sections () == NO_ERROR,
	     "critical section init");
    CHECK_ARGS check_args = { true, true };
    require (boot_restart_server (thread_p, false, DB_NAME, false, &check_args, NULL, true) == NO_ERROR, "boot");
    TRAN_STATE tran_state;
    require (logtb_assign_tran_index (thread_p, NULL_TRANID, TRAN_ACTIVE, NULL, &tran_state, TRAN_LOCK_INFINITE_WAIT,
				      TRAN_READ_COMMITTED) != NULL_TRAN_INDEX, "transaction");
  }

  void
  shutdown_server ()
  {
    const int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
    (void) log_commit (thread_p, tran_index, false);
    logtb_release_tran_index (thread_p, tran_index);
    (void) xboot_shutdown_server (thread_p, ER_THREAD_FINAL);
  }

  void
  commit ()
  {
    require (xtran_server_commit (thread_p, false) == TRAN_UNACTIVE_COMMITTED, "commit");
  }

  /* The borrowed class OID has no heap of its own to look up, so the scan cache gets the heap directly. */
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

  OID
  insert_row (HFID &hfid, OID &class_oid, int data_size)
  {
    const int length = HEAP_HDR_SIZE + data_size;
    RECDES recdes {};
    require (recdes_allocate_data_area (&recdes, length + MVCC_HEADER_SPARE) == NO_ERROR, "record allocation");
    recdes.type = REC_HOME;
    recdes.length = length;
    std::memset (recdes.data, 0, length);
    OR_PUT_INT (recdes.data + OR_REP_OFFSET, OR_OFFSET_SIZE_4BYTE);

    HEAP_SCANCACHE scan_cache;
    start_scan_cache (scan_cache, hfid, class_oid);
    HEAP_OPERATION_CONTEXT context;
    heap_create_insert_context (&context, &hfid, &class_oid, &recdes, &scan_cache);
    require (heap_insert_logical (thread_p, &context, NULL) == NO_ERROR, "insert");
    (void) heap_scancache_end (thread_p, &scan_cache);
    recdes_free_data_area (&recdes);
    return context.res_oid;
  }

  void
  delete_row (HFID &hfid, OID &class_oid, OID &oid)
  {
    HEAP_SCANCACHE scan_cache;
    start_scan_cache (scan_cache, hfid, class_oid);
    HEAP_OPERATION_CONTEXT context;
    heap_create_delete_context (&context, &hfid, &oid, &class_oid, &scan_cache);
    require (heap_delete_logical (thread_p, &context) == NO_ERROR, "delete");
    (void) heap_scancache_end (thread_p, &scan_cache);
  }

  VACUUM_LOG_BLOCKID
  current_log_block ()
  {
    return vacuum_get_log_blockid (log_Gl.prior_info.prior_lsa.load ().pageid);
  }

  /* Moves the log at least count blocks on, with rows of a heap that the tests do not look at. */
  void
  advance_log_blocks (handoff_layout &layout, int count)
  {
    const VACUUM_LOG_BLOCKID target = current_log_block () + count;
    while (current_log_block () < target)
      {
	(void) insert_row (layout.filler_hfid, layout.class_oid, 4096);
      }
    commit ();
  }

  /* Deletes the row and ends its log block, so that each row depends on a block of its own. */
  void
  delete_row_in_own_block (handoff_layout &layout, int row)
  {
    delete_row (layout.hfid, layout.class_oid, layout.rows[row]);
    commit ();
    advance_log_blocks (layout, 1);
  }

  bool
  is_row_removed (const OID &oid)
  {
    VPID vpid;
    VPID_GET_FROM_OID (&vpid, &oid);
    PAGE_PTR page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
    require (page != NULL, "page of the row");
    const SPAGE_SLOT *slot = spage_get_slot (page, oid.slotid);
    const int type = slot != NULL ? (int) slot->record_type : (int) REC_UNKNOWN;
    pgbuf_unfix_and_init (thread_p, page);
    return type == REC_UNKNOWN || type == REC_MARKDELETED || type == REC_DELETED_WILL_REUSE;
  }

  /* Vacuum removes the insert MVCCID of a row that every transaction can see. */
  bool
  is_insert_vacuumed (const OID &oid)
  {
    VPID vpid;
    VPID_GET_FROM_OID (&vpid, &oid);
    PAGE_PTR page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
    require (page != NULL, "page of the row");
    RECDES recdes {};
    MVCC_REC_HEADER header = MVCC_REC_HEADER_INITIALIZER;
    require (spage_get_record (thread_p, page, oid.slotid, &recdes, PEEK) == S_SUCCESS
	     && or_mvcc_get_header (&recdes, &header) == NO_ERROR, "record of the row");
    pgbuf_unfix_and_init (thread_p, page);
    return !MVCC_IS_FLAG_SET (&header, OR_MVCC_FLAG_VALID_INSID);
  }

  bool
  wait_until (const std::function<bool ()> &is_done)
  {
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (20);
    while (!is_done ())
      {
	if (std::chrono::steady_clock::now () >= deadline)
	  {
	    return false;
	  }
	(void) vacuum_wakeup_master_daemon ();
	std::this_thread::sleep_for (std::chrono::milliseconds (20));
      }
    return true;
  }

  void
  create_rows (handoff_layout &layout)
  {
    /* The class OID of a system class, for the reason test_oos_real_vacuum_server.cpp gives. */
    require (xlocator_find_class_oid (thread_p, "db_user", &layout.class_oid, NULL_LOCK) == LC_CLASSNAME_EXIST, "class");
    require (xheap_create (thread_p, &layout.hfid, &layout.class_oid, false) == NO_ERROR, "heap");
    require (xheap_create (thread_p, &layout.filler_hfid, &layout.class_oid, false) == NO_ERROR, "filler heap");
    commit ();
    for (int i = 0; i < NUM_ROWS; i++)
      {
	layout.rows[i] = insert_row (layout.hfid, layout.class_oid, 64);
      }
    commit ();

    /* Vacuum of a row's insert also removes the row if it is deleted by then, which would hide a lost delete. */
    advance_log_blocks (layout, 3);
    require (wait_until ([&layout]
    {
      for (const OID &oid : layout.rows)
	{
	  if (!is_insert_vacuumed (oid))
	    {
	      return false;
	    }
	}
      return true;
    }), "vacuum of the inserts");
  }

  int
  count_removed_rows (const handoff_layout &layout)
  {
    int count = 0;
    for (const OID &oid : layout.rows)
      {
	count += is_row_removed (oid) ? 1 : 0;
      }
    return count;
  }

  int
  count_error_lines (long log_offset, int error_code)
  {
    const std::string log = test_oos_error_log::error_log_tail (log_offset);
    const std::string line = "CODE = " + std::to_string (error_code);
    int count = 0;
    for (std::size_t at = log.find (line); at != std::string::npos; at = log.find (line, at + line.size ()))
      {
	count++;
      }
    return count;
  }

  std::string
  vacuum_dump_text ()
  {
    FILE *fp = std::tmpfile ();
    require (fp != NULL, "temporary file");
    xvacuum_dump (thread_p, fp);
    std::rewind (fp);
    std::string dump;
    char buffer[1024];
    std::size_t length;
    while ((length = std::fread (buffer, 1, sizeof (buffer), fp)) > 0)
      {
	dump.append (buffer, length);
      }
    std::fclose (fp);
    return dump;
  }

  /* Child: the ring overflows while the master is held, and all rows are removed once it runs. */
  void
  run_late_master ()
  {
    handoff_layout layout {};
    boot_server ();
    test_oos_error_log::notification_log_scope notification_log;
    create_rows (layout);

    const long log_offset = test_oos_error_log::error_log_size ();
    require (log_offset >= 0, "server log");
    vacuum_test_hold_master (true);
    for (int i = 0; i < NUM_ROWS; i++)
      {
	delete_row_in_own_block (layout, i);
      }
    advance_log_blocks (layout, 2);
    require (!vacuum_is_block_handoff_stopped (), "the handoff must not stop while there is memory");
    require (count_removed_rows (layout) < NUM_ROWS - RING_CAPACITY, "the held master must be late");

    vacuum_test_hold_master (false);
    const bool all_removed = wait_until ([&layout] { return count_removed_rows (layout) == NUM_ROWS; });
    fprintf (stderr, "late master: %d of %d rows removed\n", count_removed_rows (layout), NUM_ROWS);
    require (all_removed, "every deleted row must be removed");
    require (count_error_lines (log_offset, ER_VACUUM_BLOCK_BUFFER_OVERFLOW) == 1, "one notification per overflow");
    require (count_error_lines (log_offset, ER_VACUUM_BLOCK_HANDOFF_STOPPED) == 0, "no notification of a stop");
    require (vacuum_dump_text ().find ("stopped taking new log blocks") == std::string::npos, "dump without a stop");

    shutdown_server ();
    std::_Exit (0);
  }

  /* Child: the overflow list cannot grow, so blocks are refused. The server goes on, reports it, and stops. */
  void
  run_out_of_memory (int layout_fd, stop_kind kind)
  {
    handoff_layout layout {};
    boot_server ();
    test_oos_error_log::notification_log_scope notification_log;
    create_rows (layout);

    const long log_offset = test_oos_error_log::error_log_size ();
    require (log_offset >= 0, "server log");
    vacuum_test_hold_master (true);
    vacuum_test_fail_overflow_allocation (true);
    int row = 0;
    while (row < NUM_ROWS / 2 || (row < NUM_ROWS - 4 && !vacuum_is_block_handoff_stopped ()))
      {
	delete_row_in_own_block (layout, row++);
      }
    require (vacuum_is_block_handoff_stopped (), "the handoff must stop when the overflow list cannot grow");

    /* Memory is back and the master runs, but a block is missing: no later one may be taken. */
    vacuum_test_fail_overflow_allocation (false);
    vacuum_test_hold_master (false);
    for (; row < NUM_ROWS; row++)
      {
	delete_row_in_own_block (layout, row);
      }
    advance_log_blocks (layout, 2);
    require (wait_until ([&layout] { return is_row_removed (layout.rows[0]); }),
	     "blocks taken before the stop are vacuumed");
    require (wait_until ([log_offset]
    {
      return count_error_lines (log_offset, ER_VACUUM_BLOCK_HANDOFF_STOPPED) >= 3;
    }), "the notification of the stop must repeat");
    require (test_oos_error_log::error_log_tail (log_offset).find ("Vacuum stopped taking new log blocks at block")
	     != std::string::npos, "text of the notification");
    require (vacuum_dump_text ().find ("Vacuum stopped taking new log blocks at block") != std::string::npos,
	     "the vacuum dump must show the stop");
    require (!is_row_removed (layout.rows[NUM_ROWS - 1]), "a refused block must wait for the restart");
    fprintf (stderr, "out of memory: %d of %d rows removed before the restart\n", count_removed_rows (layout), NUM_ROWS);

    require (write (layout_fd, &layout, sizeof (layout)) == (ssize_t) sizeof (layout), "layout");
    if (kind == stop_kind::CRASH)
      {
	std::_Exit (EXIT_CRASHED_AS_PLANNED);
      }
    shutdown_server ();
    std::_Exit (0);
  }

  /* Child: the boot finds the refused blocks, and vacuum works as before the stop. */
  void
  run_after_restart (handoff_layout layout)
  {
    boot_server ();
    require (!vacuum_is_block_handoff_stopped (), "a restart ends the stop");
    advance_log_blocks (layout, 2);
    const bool all_removed = wait_until ([&layout] { return count_removed_rows (layout) == NUM_ROWS; });
    fprintf (stderr, "after the restart: %d of %d rows removed\n", count_removed_rows (layout), NUM_ROWS);
    require (all_removed, "every deleted row must be removed after the restart");

    OID new_row = insert_row (layout.hfid, layout.class_oid, 64);
    commit ();
    delete_row (layout.hfid, layout.class_oid, new_row);
    commit ();
    advance_log_blocks (layout, 3);
    require (wait_until ([&new_row] { return is_row_removed (new_row); }), "vacuum must take new blocks again");

    shutdown_server ();
    std::_Exit (0);
  }

  /* Exit code of the child, 128 + signal, or -1 if it did not end in time. */
  int
  run_child (const std::function<void ()> &body)
  {
    fflush (NULL);
    const pid_t pid = fork ();
    if (pid == 0)
      {
	body ();
	std::_Exit (EXIT_CHECK_FAILED);
      }
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (50);
    pid_t waited = 0;
    while (pid > 0 && (waited = waitpid (pid, &status, WNOHANG)) == 0 && std::chrono::steady_clock::now () < deadline)
      {
	std::this_thread::sleep_for (std::chrono::milliseconds (20));
      }
    if (waited != pid)
      {
	if (pid > 0)
	  {
	    (void) kill (pid, SIGKILL);
	    (void) waitpid (pid, &status, 0);
	  }
	return -1;
      }
    return WIFSIGNALED (status) ? 128 + WTERMSIG (status) : WEXITSTATUS (status);
  }

  void
  run_restart_test (stop_kind kind)
  {
    int fds[2];
    ASSERT_EQ (pipe (fds), 0);
    const int stopped = run_child ([&fds, kind] { run_out_of_memory (fds[1], kind); });
    close (fds[1]);
    handoff_layout layout {};
    const ssize_t got = read (fds[0], &layout, sizeof (layout));
    close (fds[0]);
    ASSERT_EQ (stopped, kind == stop_kind::CRASH ? EXIT_CRASHED_AS_PLANNED : 0);
    ASSERT_EQ (got, (ssize_t) sizeof (layout));

    EXPECT_EQ (run_child ([&layout] { run_after_restart (layout); }), 0);
  }
}

TEST (VacuumBlockHandoff, LateMasterLosesNoBlock)
{
  EXPECT_EQ (run_child (run_late_master), 0);
}

TEST (VacuumBlockHandoff, RestartAfterShutdownFindsRefusedBlocks)
{
  run_restart_test (stop_kind::SHUTDOWN);
}

TEST (VacuumBlockHandoff, RestartAfterCrashFindsRefusedBlocks)
{
  run_restart_test (stop_kind::CRASH);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  return RUN_ALL_TESTS ();
}
