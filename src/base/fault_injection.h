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

  /* FILE IO (100100 ~ 100199) */
  FI_TEST_FILE_IO_FORMAT = 100100,
  FI_TEST_FILE_IO_WRITE_PARTS1 = 100101,
  FI_TEST_FILE_IO_WRITE_PARTS2 = 100102,

  /* FILE MANAGER */
  FI_TEST_FILE_MANAGER_UNDO_TRACKER_REGISTER = 200000,	/* unused */
  FI_TEST_FILE_MANAGER_DESTROY_HOLD = 200001,	/* hold a destroy after its pages are discarded, before its sectors are freed */
  FI_TEST_FILE_MANAGER_REUSED_FTAB_PAGE_FAIL = 200002,	/* fail an allocation that reused the first partial table page,
							 * after the init of the page */
  FI_TEST_FILE_MANAGER_REUSED_FTAB_PAGE_HOLD = 200003,	/* hold that allocation after the init, its log flushed */
  FI_TEST_FILE_MANAGER_REUSED_MERGED_FTAB_PAGE_HOLD = 200004,	/* hold a deallocation that wrote a new partial table
								 * page over the merged table page it had deallocated,
								 * its log flushed */

  /* BTREE MANAGER */
  FI_TEST_BTREE_MANAGER_RANDOM_EXIT = 300000,
  FI_TEST_BTREE_MANAGER_PAGE_DEALLOC_FAIL = 300001,
  FI_TEST_BTREE_LOAD_NO_LOGGING_HOLD = 300002,	/* hold a registered no-logging index build before it writes pages */
  FI_TEST_BTREE_LOAD_NO_LOGGING_GATE_WRITE_HOLD = 300003,	/* leave a page of a no-logging index build dirty, and
								 * hold the write of it that a checkpoint starts before
								 * the gate of the build */
  FI_TEST_BTREE_LOAD_ONLINE_INSERT_FAIL = 300004,	/* fail the first key insert of each online index load task */
  FI_TEST_BTREE_LOAD_ONLINE_PROMOTE_HOLD = 300005,	/* (FI_INSERTED only) hold an online index build before it
							 * promotes its class lock, until another transaction writes
							 * to the class */

  /* QUERY MANAGER (start number is 400000) */
  FI_TEST_QUERY_DELETE_SUBCLASS_LOB_READ_HOLD = 400000,	/* hold a DELETE between the read of a subclass row's LOB
							 * values and their decoding */

  /* LOG MANAGER */
  FI_TEST_LOG_MANAGER_RANDOM_EXIT_AT_RUN_POSTPONE = 500000,
  FI_TEST_LOG_MANAGER_RANDOM_EXIT_AT_END_SYSTEMOP = 500001,
  FI_TEST_LOG_MANAGER_CHECKPOINT_HOLD = 500002,	/* hold a checkpoint after its start LSA is fixed */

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
  FI_TEST_VACUUM_BOOT_FAIL_IN_NEXT_BLOCK = 800001,	/* (FI_INSERTED only) vacuum_boot fails the boot before the
							 * master has run. If the log header caches a block, it first
							 * appends empty records until the block goes to the block
							 * buffer */

  /* HEAP MANAGER */
  FI_TEST_HEAP_PREV_VERSION_WALK_HOLD = 900000,	/* hold a version walk under a non-transaction snapshot */
  FI_TEST_HEAP_OLD_REPR_FETCH_REFIX_HOLD = 900001,	/* let go of the thread's heap pages, hold, and fix them again when
							 * the read of a record fetches an old representation */

  /* OOS */
  FI_TEST_OOS_RECLAIM_HEAD_FIX_TIMEOUT = 1000000,	/* the OOS reclaimer's fix of a chain head for its delete fails as
							 * a wait for a free buffer that timed out, on every fix while
							 * the code is listed and for every caller: vacuum's
							 * notification consumer defers its block, and a reclaim
							 * postpone stops the server */

  /* QUERY MANAGER */
  FI_TEST_QMGR_EXECUTE_INTERRUPT_CLEARED = 1100000,	/* (FI_INSERTED only) a client half sets an interrupt and clears it
							 * right before it asks to execute a query, as a path that swallows
							 * the error would (CBRD-27549) */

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

#if defined (CUBRID_UNIT_TEST_ENABLED)
#include <pthread.h>

/* Model steps of a unit test that drives the code along a path of a TLA+ spec (cubrid-unit-test skill). A step site
 * calls UNIT_TEST_STEP at the end of a model step's atomic section, or where the code waits; the test's hook parks the
 * thread there until the path lets it go on. UNIT_TEST_STEP_UNLOCKED parks with the given mutex released, at a site
 * where the code releases it anyway (around a condition wait). UNIT_TEST_CHOICE lets the test decide a branch the
 * model leaves open (a time threshold); it returns the computed value until a test installs a hook. */
typedef void (*UNIT_TEST_STEP_HOOK) (const char *site);
typedef bool (*UNIT_TEST_CHOICE_HOOK) (const char *choice, const void *subject, bool computed);

extern void unit_test_set_step_hook (UNIT_TEST_STEP_HOOK hook);
extern void unit_test_set_choice_hook (UNIT_TEST_CHOICE_HOOK hook);
extern void unit_test_step (const char *site);
extern void unit_test_step_unlocked (const char *site, pthread_mutex_t * mutex);
extern bool unit_test_choice (const char *choice, const void *subject, bool computed);

#define UNIT_TEST_STEP(site) unit_test_step (site)
#define UNIT_TEST_STEP_UNLOCKED(site, mutex) unit_test_step_unlocked (site, mutex)
#define UNIT_TEST_CHOICE(choice, subject, computed) unit_test_choice (choice, subject, computed)
#else
#define UNIT_TEST_STEP(site) ((void) 0)
#define UNIT_TEST_STEP_UNLOCKED(site, mutex) ((void) 0)
#define UNIT_TEST_CHOICE(choice, subject, computed) (computed)
#endif /* CUBRID_UNIT_TEST_ENABLED */

#endif /* _FAULT_INJECTION_H_ */
