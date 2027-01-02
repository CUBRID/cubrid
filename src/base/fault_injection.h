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
 * fault_injection.h :
 *
 */

#ifndef _FAULT_INJECTION_H_
#define _FAULT_INJECTION_H_

#ident "$Id$"

#include "error_manager.h"
#include "thread_compat.hpp"

#if !defined(NDEBUG)
#define FI_INSERTED(code) 		fi_test_on(code)
#define FI_SET(th, code, state)		fi_set(th, code, state)
#define FI_RESET(th, code)		fi_reset(th, code)
#define FI_TEST(th, code, state) 	fi_test(th, code, NULL, state, ARG_FILE_LINE)
#define FI_TEST_ARG(th, code, arg, state) fi_test(th, code, arg, state, ARG_FILE_LINE)
#else
#define FI_INSERTED(code) 0
#define FI_SET(th, code, state)
#define FI_RESET(th, code)
#define FI_TEST(th, code, state) (NO_ERROR)
#define FI_TEST_ARG(th, code, arg, state) (NO_ERROR)
#endif


typedef enum
{
  /* todo: if we want to do regression tests with fault-injection, we shouldn't set codes in system parameter.
   *       it's better to have a string that we can parse and offers us more flexibility into changing/extending
   *       functionality without worrying of backward compatibility.
   */

  FI_TEST_NONE = 0,

  /* common */
  FI_TEST_HANG = 1,

  /* IO & DISK MANAGER
   * each module in this block reserves a range of 100 codes, so a new entry is appended to its own module
   * without renumbering the others.
   */
  /* DISK MANAGER (100000 ~ 100099) */
  FI_TEST_DISK_MANAGER_VOLUME_ADD = 100000,
  FI_TEST_DISK_MANAGER_VOLUME_EXPAND = 100001,
  FI_TEST_DISK_MANAGER_VOLHEADER_HOLD = 100002,	/* keep the volume header latched, to make contention observable */
  FI_TEST_DISK_MANAGER_VOLUME_ADD_EXIT_BEFORE_COMMIT = 100006,	/* exit after boot_Db_parm counts a new permanent volume,
								 * before the addition commits */

  /* FILE IO (100100 ~ 100199) */
  FI_TEST_FILE_IO_FORMAT = 100100,
  FI_TEST_FILE_IO_WRITE_PARTS1 = 100101,
  FI_TEST_FILE_IO_WRITE_PARTS2 = 100102,
  FI_TEST_FILE_IO_BACKUP_READ_TASK_ALLOC_FAIL = 100103,	/* fail the allocation of the last backup read task */
  FI_TEST_FILE_IO_BACKUP_KEYS_FILE_AFTER_HEADER_FAIL = 100104,	/* fail the backup of the keys file after its header */

  /* PAGE BUFFER (100200 ~ 100299) */
  FI_TEST_PAGE_BUFFER_PAGE_FLUSH_HOLD = 100200,	/* hold the first write of a heap page by the page flush thread, after
						 * it took the page's oldest unflushed LSA and before it writes */

  /* DOUBLE WRITE BUFFER (100300 ~ 100399) */
  FI_TEST_DWB_FLUSH_BLOCK_WRITE_FAIL = 100300,	/* (FI_INSERTED only) the first write of a block to the double write
						 * volume after the code is set fails as an I/O error, once in
						 * the process */

  /* FILE MANAGER */
  FI_TEST_FILE_MANAGER_UNDO_TRACKER_REGISTER = 200000,	/* unused */
  FI_TEST_FILE_MANAGER_DESTROY_HOLD = 200001,	/* hold a destroy after its pages are discarded, before its sectors are freed */
  FI_TEST_FILE_MANAGER_REUSED_FTAB_PAGE_FAIL = 200002,	/* fail an allocation that reused the first partial table page,
							 * after the init of the page */
  FI_TEST_FILE_MANAGER_REUSED_FTAB_PAGE_HOLD = 200003,	/* hold that allocation after the init, its log flushed */
  FI_TEST_FILE_MANAGER_REUSED_MERGED_FTAB_PAGE_HOLD = 200004,	/* hold a deallocation that wrote a new partial table
								 * page over the merged table page it had deallocated,
								 * its log flushed */
  FI_TEST_FILE_MANAGER_TRACKER_ITEM_BAD_ALLOC = 200005,	/* throw std::bad_alloc where a file tracker walk adds an
							 * item to its sets, the tracker pages latched */
  FI_TEST_FILE_MANAGER_OWNER_CLASS_READ_FAIL = 200006,	/* make cleanfiledb fail to read the class record of a file */

  /* BTREE MANAGER */
  FI_TEST_BTREE_MANAGER_RANDOM_EXIT = 300000,
  FI_TEST_BTREE_MANAGER_PAGE_DEALLOC_FAIL = 300001,
  FI_TEST_BTREE_LOAD_ONLINE_INSERT_FAIL = 300004,	/* fail the first key insert of each online index load task */
  FI_TEST_BTREE_LOAD_ONLINE_PROMOTE_HOLD = 300005,	/* (FI_INSERTED only) hold an online index build before it
							 * promotes its class lock, until another transaction writes
							 * to the class */
  /* the next codes fail an allocation (ALLOC_FAIL), or throw std::bad_alloc (BAD_ALLOC) */
  FI_TEST_BTREE_SORT_FTAB_SET_BAD_ALLOC = 300060,	/* where a parallel index build splits the heap among its workers */
  FI_TEST_BTREE_SORT_RUN_TASK_ALLOC_FAIL = 300061,	/* the last task that sorts a part of the heap */
  FI_TEST_BTREE_SORT_RUN_WORKER_BAD_ALLOC = 300062,	/* in each worker that runs such a task */
  FI_TEST_BTREE_SORT_SHARD_TASK_ALLOC_FAIL = 300063,	/* the last task that builds a shard of the leaf level */
  FI_TEST_BTREE_SORT_SHARD_WORKER_BAD_ALLOC = 300064,	/* in each worker that runs such a task */
  FI_TEST_BTREE_LOAD_ONLINE_POOL_BAD_ALLOC = 300065,	/* where an online index build creates its worker pool */
  FI_TEST_BTREE_LOAD_ONLINE_TASK_ALLOC_FAIL = 300066,	/* the task of the second batch of keys */
  FI_TEST_BTREE_LOAD_ONLINE_KEY_BAD_ALLOC = 300067,	/* where a key is added to a batch */
  FI_TEST_BTREE_LOAD_ONLINE_PREPARE_BAD_ALLOC = 300068,	/* where a task sorts its batch */
  FI_TEST_BTREE_CAPACITY_TASK_ALLOC_FAIL = 300069,	/* every task of a parallel index capacity but the first */
  FI_TEST_BTREE_CAPACITY_WORKER_BAD_ALLOC = 300070,	/* in each worker, at the first child it takes */
  FI_TEST_BTREE_LOAD_ONLINE_EXPR_BAD_ALLOC = 300071,	/* where the main thread evaluates the filter, or without one makes
							 * the key, while workers run */

  /* QUERY MANAGER (start number is 400000) */
  FI_TEST_QUERY_DELETE_SUBCLASS_LOB_READ_HOLD = 400000,	/* hold a DELETE between the read of a subclass row's LOB
							 * values and their decoding */
  FI_TEST_QUERY_PARALLEL_SCAN_WORKER_BAD_ALLOC = 400020,	/* throw std::bad_alloc in each worker of a parallel
								 * scan, at the first page it gets */
  FI_TEST_QUERY_REQUEST_BAD_ALLOC = 400021,	/* throw std::bad_alloc in the request task that is to execute a
						 * query, before the query starts */
  FI_TEST_QUERY_REPLY_BAD_ALLOC = 400022,	/* throw std::bad_alloc in the request task that executed a query, before
						 * it sends the reply */
  FI_TEST_QUERY_RLIKE_BAD_ALLOC = 400023,	/* throw std::bad_alloc where RLIKE is evaluated for a row */
  FI_TEST_QUERY_SUBQUERY_TASK_ALLOC_FAIL = 400024,	/* fail to allocate the task that runs subqueries in parallel */
  FI_TEST_QUERY_REQUEST_TASK_ALLOC_FAIL = 400025,	/* fail to allocate the task of a request, once in each thread that
							 * receives requests */

  /* LOG MANAGER */
  FI_TEST_LOG_MANAGER_RANDOM_EXIT_AT_RUN_POSTPONE = 500000,
  FI_TEST_LOG_MANAGER_RANDOM_EXIT_AT_END_SYSTEMOP = 500001,
  FI_TEST_LOG_MANAGER_CHECKPOINT_HOLD = 500002,	/* hold a checkpoint after its start LSA is fixed */
  FI_TEST_LOG_2PC_PREPARE_HOLD = 500003,	/* hold an XA prepare between its LOG_2PC_PREPARE append and flush */
  FI_TEST_LOG_MANAGER_ABORT_PREPARED_HOLD = 500004,	/* hold a rollback of a prepared XA branch before its undo */
  FI_TEST_LOG_WRITER_ARCHIVE_NULL_PAGE_ID = 500006,	/* (FI_INSERTED only) copylogdb starts every archive with the
							 * current page id of its background archive file NULL */

  /* DBLINK 2PC RECOVERY */
  FI_TEST_DBLINK_2PC_CRASH_BEFORE_1 = 600000,	/* before _db_global_tran INSERT (state 'P') */
  FI_TEST_DBLINK_2PC_CRASH_BETWEEN_1_2 = 600001,	/* after (1) before (2) SEND XA PREPARE */
  FI_TEST_DBLINK_2PC_CRASH_BETWEEN_2_4 = 600002,	/* after (2) before (4) UPDATE state to C/A */
  FI_TEST_DBLINK_2PC_CRASH_BETWEEN_4_6 = 600003,	/* after (4),(3) before (5) enqueue to daemon */
  FI_TEST_DBLINK_2PC_CRASH_BETWEEN_6_7 = 600004,	/* after (6) send decision, before (7) DELETE row */
  FI_TEST_DBLINK_2PC_PREPARE_LOCAL_FAIL = 600005,	/* PREPARE TO COMMIT fails locally after the participants prepared */
  FI_TEST_DBLINK_2PC_CRASH_BEFORE_ABORT_DELIVERY = 600006,	/* rollback of a prepared tran: abort logged, not delivered */

  /* CONNECTION WORKER: each fires once per worker, the first time the worker reaches it after the code is set */
  FI_TEST_CONNECTION_WORKER_NEW_CLIENT_REGISTER_FAIL = 700000,	/* epoll registration of a new connection */
  FI_TEST_CONNECTION_WORKER_TAKEOVER_REGISTER_FAIL = 700001,	/* epoll registration of a connection moved in */
  FI_TEST_CONNECTION_WORKER_QUEUE_TIMER_STOP_FAIL = 700002,	/* disarming the queue timer */
  FI_TEST_CONNECTION_WORKER_CLOSE_HOLD = 700003,	/* hold a close before it drains the worker's queue */

  /* SERIAL */
  FI_TEST_SERIAL_DDL_UNDO_HOLD_AFTER_CLR = 700010,	/* flush the compensation of a serial row undo, then hold */
  FI_TEST_SERIAL_DDL_UNDO_FALLBACK = 700011,	/* (FI_INSERTED only) the serial row undo restores the replaced row */
  FI_TEST_SERIAL_REPL_APPLY_HOLD = 700012,	/* hold the log applier's serial row image before its write */
  FI_TEST_SERIAL_APPLIER_DDL_WRITE_HOLD = 700013,	/* hold the serial row write of a DDL the log applier runs */

  /* VACUUM */
  FI_TEST_VACUUM_OOS_HEADER_WAIT_TIMEOUT = 800000,	/* vacuum's wait for a busy heap header fails at once as a latch
							 * timeout; arg is the header VPID */
  FI_TEST_VACUUM_BOOT_FAIL_IN_NEXT_BLOCK = 800001,	/* (FI_INSERTED only) vacuum_boot fails the boot of a server
							 * or a stand-alone process before vacuum has run. If the log
							 * header caches a block, it first appends empty records
							 * until the block goes to the block buffer */
  FI_TEST_VACUUM_OOS_RECLAIM_INTENT_FAIL = 800002,	/* vacuum fails to log the OOS reclaim intent of a removed row as
							 * out of memory, once per thread entry */

  /* HEAP MANAGER */
  FI_TEST_HEAP_PREV_VERSION_WALK_HOLD = 900000,	/* hold a version walk under a non-transaction snapshot */
  FI_TEST_HEAP_OLD_REPR_FETCH_REFIX_HOLD = 900001,	/* a representation the cache misses: the class record's
							 * ordered fix finds its page busy, lets go of the thread's
							 * heap pages, holds and fixes them again */
  FI_TEST_HEAP_OLD_REPR_FETCH_REFIX_MOVE = 900002,	/* as 900001, and the buffer replaces the pages let go
							 * meanwhile: they come back in other frames, their LSAs
							 * unchanged */
  FI_TEST_HEAP_CAPACITY_SLICE_BAD_ALLOC = 900060,	/* throw std::bad_alloc where a parallel heap capacity splits the
							 * heap among its workers */
  FI_TEST_HEAP_CAPACITY_TASK_ALLOC_FAIL = 900061,	/* fail the allocation of its last task */
  FI_TEST_HEAP_CAPACITY_WORKER_BAD_ALLOC = 900062,	/* throw std::bad_alloc in each worker, at its first page */

  /* OOS */
  FI_TEST_OOS_RECLAIM_HEAD_FIX_TIMEOUT = 1000000,	/* the OOS reclaimer's fix of a chain head for its delete fails as
							 * a wait for a free buffer that timed out, on every fix while
							 * the code is listed and for every caller: vacuum's
							 * notification consumer defers its block, and a reclaim
							 * postpone stops the server */

  /* PAGE BUFFER */
  FI_TEST_PAGE_BUFFER_SIMPLE_FIX_TRYLOCK_FAIL = 1100000,	/* (FI_INSERTED, SERVER_MODE) every pgbuf_simple_fix ()
								 * that finds the page treats it as if the BCB mutex
								 * trylock of the search failed, while the code is
								 * listed */

  /* MASTER */
  FI_TEST_MASTER_MONITOR_UNREGISTER_JOB_HOLD = 1200000,	/* (FI_INSERTED only) the server monitor thread of cub_master
							 * holds an UNREGISTER_SERVER job until the main thread stops
							 * the monitor thread */

  /* EXTERNAL SORT: fail an allocation (ALLOC_FAIL), or throw std::bad_alloc (BAD_ALLOC), in a parallel sort */
  FI_TEST_SORT_RUN_TASK_ALLOC_FAIL = 1300060,	/* the last task that sorts a part of the input */
  FI_TEST_SORT_RUN_WORKER_BAD_ALLOC = 1300061,	/* in each worker that runs such a task */
  FI_TEST_SORT_MERGE_TASK_ALLOC_FAIL = 1300062,	/* a merge task the main thread creates while another merge runs */
  FI_TEST_SORT_MERGE_TASK_ALLOC_FAIL_IN_WORKER = 1300063,	/* a merge task a worker creates when its merge ends */
  FI_TEST_SORT_MERGE_WORKER_BAD_ALLOC = 1300064,	/* in each worker that runs a merge task */
  FI_TEST_SORT_PUT_TASK_ALLOC_FAIL = 1300065,	/* the last task that writes a part of the result */
  FI_TEST_SORT_PUT_WORKER_BAD_ALLOC = 1300066,	/* in each worker that runs such a task */

  /* etc .... */

} FI_TEST_CODE;

typedef enum
{
  FI_GROUP_NONE = 0,
  FI_GROUP_RECOVERY = 1,
  FI_GROUP_MAX = FI_GROUP_RECOVERY
} FI_GROUP_CODE;

#define FI_INIT_STATE 0


typedef int (*FI_HANDLER_FUNC) (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line);

typedef struct fi_test_item FI_TEST_ITEM;
struct fi_test_item
{
  FI_TEST_CODE code;
  FI_HANDLER_FUNC func;
  int state;
};

extern int fi_thread_init (THREAD_ENTRY * thread_p);
extern int fi_thread_final (THREAD_ENTRY * thread_p);
extern int fi_set (THREAD_ENTRY * thread_p, FI_TEST_CODE code, int state);
extern int fi_set_force (THREAD_ENTRY * thread_p, FI_TEST_CODE code, int state);
extern void fi_reset (THREAD_ENTRY * thread_p, FI_TEST_CODE code);
extern int fi_test (THREAD_ENTRY * thread_p, FI_TEST_CODE code, void *arg, int state, const char *caller_file,
		    const int caller_line);
extern int fi_state (THREAD_ENTRY * thread_p, FI_TEST_CODE code);
extern bool fi_test_on (FI_TEST_CODE code);

extern const FI_TEST_CODE *const fi_Groups[FI_GROUP_MAX + 1];

#endif /* _FAULT_INJECTION_H_ */
