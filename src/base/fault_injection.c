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
 * fault_injection.c :
 *
 */

#ident "$Id$"

#include "fault_injection.h"

#if defined (SERVER_MODE) || defined (SA_MODE)
#include "log_impl.h"
#endif /* defined (SERVER_MODE) || defined (SA_MODE) */
#include "porting.h"
#include "system_parameter.h"
#if defined (SERVER_MODE) || defined (SA_MODE)
#include "thread_manager.hpp"	// for thread_get_thread_entry_info
#endif /* defined (SERVER_MODE) || defined (SA_MODE) */

#include <assert.h>
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if !defined(NDEBUG)

static int fi_handler_exit (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line);
static int fi_handler_random_exit (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line);
static int fi_handler_random_fail (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line);
static int fi_handler_fail (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line);
static int fi_handler_hang (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line);
static int fi_handler_hold (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line);
#if defined (SERVER_MODE) || defined (SA_MODE)
static int fi_handler_page_latch_timeout (THREAD_ENTRY * thread_p, void *arg, const char *caller_file,
					  const int caller_line);
#endif /* SERVER_MODE || SA_MODE */
static int fi_handler_buffer_wait_timeout (THREAD_ENTRY * thread_p, void *arg, const char *caller_file,
					   const int caller_line);
static int fi_handler_out_of_memory (THREAD_ENTRY * thread_p, void *arg, const char *caller_file,
				     const int caller_line);

/* how long fi_handler_hold stays in place when the caller passes no argument */
#define FI_HOLD_DEFAULT_SECONDS 3

static FI_TEST_ITEM *fi_code_item (THREAD_ENTRY * thread_p, FI_TEST_CODE code);

/******************************************************************************
 *
 * FI test scenario array
 *
 * Register new scenario in here with new FI_TEST_CODE & handler function
 *
 *******************************************************************************/
FI_TEST_ITEM fi_Test_array[] = {
  {FI_TEST_HANG, fi_handler_hang, FI_INIT_STATE},
  {FI_TEST_DISK_MANAGER_VOLUME_ADD, fi_handler_random_exit, FI_INIT_STATE},
  {FI_TEST_DISK_MANAGER_VOLUME_EXPAND, fi_handler_random_exit, FI_INIT_STATE},
  {FI_TEST_DISK_MANAGER_VOLHEADER_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_DISK_MANAGER_VOLUME_ADD_EXIT_BEFORE_COMMIT, fi_handler_exit, FI_INIT_STATE},
  {FI_TEST_FILE_IO_FORMAT, fi_handler_random_exit, FI_INIT_STATE},
  {FI_TEST_FILE_IO_WRITE_PARTS1, fi_handler_random_exit, FI_INIT_STATE},
  {FI_TEST_FILE_IO_WRITE_PARTS2, fi_handler_random_exit, FI_INIT_STATE},
  {FI_TEST_FILE_IO_BACKUP_READ_TASK_ALLOC_FAIL, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_FILE_IO_BACKUP_KEYS_FILE_AFTER_HEADER_FAIL, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_PAGE_BUFFER_PAGE_FLUSH_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_FILE_MANAGER_UNDO_TRACKER_REGISTER, fi_handler_exit, FI_INIT_STATE},
  {FI_TEST_FILE_MANAGER_DESTROY_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_FILE_MANAGER_REUSED_FTAB_PAGE_FAIL, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_FILE_MANAGER_REUSED_FTAB_PAGE_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_FILE_MANAGER_REUSED_MERGED_FTAB_PAGE_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_FILE_MANAGER_TRACKER_ITEM_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_FILE_MANAGER_OWNER_CLASS_READ_FAIL, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_BTREE_MANAGER_RANDOM_EXIT, fi_handler_random_exit, FI_INIT_STATE},
  {FI_TEST_QUERY_DELETE_SUBCLASS_LOB_READ_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_QUERY_PARALLEL_SCAN_WORKER_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_QUERY_REQUEST_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_QUERY_REPLY_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_QUERY_RLIKE_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_QUERY_SUBQUERY_TASK_ALLOC_FAIL, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_QUERY_REQUEST_TASK_ALLOC_FAIL, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_LOG_MANAGER_RANDOM_EXIT_AT_RUN_POSTPONE, fi_handler_random_exit, FI_INIT_STATE},
  {FI_TEST_LOG_MANAGER_RANDOM_EXIT_AT_END_SYSTEMOP, fi_handler_random_exit, FI_INIT_STATE},
  {FI_TEST_LOG_MANAGER_CHECKPOINT_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_LOG_2PC_PREPARE_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_LOG_MANAGER_ABORT_PREPARED_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_BTREE_MANAGER_PAGE_DEALLOC_FAIL, fi_handler_random_fail, FI_INIT_STATE},
  {FI_TEST_BTREE_LOAD_ONLINE_INSERT_FAIL, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_BTREE_SORT_FTAB_SET_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_BTREE_SORT_RUN_TASK_ALLOC_FAIL, fi_handler_out_of_memory, FI_INIT_STATE},
  {FI_TEST_BTREE_SORT_RUN_WORKER_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_BTREE_SORT_SHARD_TASK_ALLOC_FAIL, fi_handler_out_of_memory, FI_INIT_STATE},
  {FI_TEST_BTREE_SORT_SHARD_WORKER_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_BTREE_LOAD_ONLINE_POOL_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_BTREE_LOAD_ONLINE_TASK_ALLOC_FAIL, fi_handler_out_of_memory, FI_INIT_STATE},
  {FI_TEST_BTREE_LOAD_ONLINE_KEY_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_BTREE_LOAD_ONLINE_PREPARE_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_BTREE_CAPACITY_TASK_ALLOC_FAIL, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_BTREE_CAPACITY_WORKER_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_BTREE_LOAD_ONLINE_EXPR_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  /* DBLINK 2PC recovery test: deterministic exit at specific protocol step */
  {FI_TEST_DBLINK_2PC_CRASH_BEFORE_1, fi_handler_exit, FI_INIT_STATE},
  {FI_TEST_DBLINK_2PC_CRASH_BETWEEN_1_2, fi_handler_exit, FI_INIT_STATE},
  {FI_TEST_DBLINK_2PC_CRASH_BETWEEN_2_4, fi_handler_exit, FI_INIT_STATE},
  {FI_TEST_DBLINK_2PC_CRASH_BETWEEN_4_6, fi_handler_exit, FI_INIT_STATE},
  {FI_TEST_DBLINK_2PC_CRASH_BETWEEN_6_7, fi_handler_exit, FI_INIT_STATE},
  {FI_TEST_DBLINK_2PC_PREPARE_LOCAL_FAIL, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_DBLINK_2PC_CRASH_BEFORE_ABORT_DELIVERY, fi_handler_exit, FI_INIT_STATE},
  {FI_TEST_CONNECTION_WORKER_NEW_CLIENT_REGISTER_FAIL, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_CONNECTION_WORKER_TAKEOVER_REGISTER_FAIL, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_CONNECTION_WORKER_QUEUE_TIMER_STOP_FAIL, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_CONNECTION_WORKER_CLOSE_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_SERIAL_DDL_UNDO_HOLD_AFTER_CLR, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_SERIAL_REPL_APPLY_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_SERIAL_APPLIER_DDL_WRITE_HOLD, fi_handler_hold, FI_INIT_STATE},
#if defined (SERVER_MODE) || defined (SA_MODE)
  {FI_TEST_VACUUM_OOS_HEADER_WAIT_TIMEOUT, fi_handler_page_latch_timeout, FI_INIT_STATE},
#endif /* SERVER_MODE || SA_MODE */
  {FI_TEST_VACUUM_OOS_RECLAIM_INTENT_FAIL, fi_handler_out_of_memory, FI_INIT_STATE},
  {FI_TEST_HEAP_PREV_VERSION_WALK_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_HEAP_OLD_REPR_FETCH_REFIX_HOLD, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_HEAP_OLD_REPR_FETCH_REFIX_MOVE, fi_handler_hold, FI_INIT_STATE},
  {FI_TEST_HEAP_CAPACITY_SLICE_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_HEAP_CAPACITY_TASK_ALLOC_FAIL, fi_handler_out_of_memory, FI_INIT_STATE},
  {FI_TEST_HEAP_CAPACITY_WORKER_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_OOS_RECLAIM_HEAD_FIX_TIMEOUT, fi_handler_buffer_wait_timeout, FI_INIT_STATE},
  {FI_TEST_SORT_RUN_TASK_ALLOC_FAIL, fi_handler_out_of_memory, FI_INIT_STATE},
  {FI_TEST_SORT_RUN_WORKER_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_SORT_MERGE_TASK_ALLOC_FAIL, fi_handler_out_of_memory, FI_INIT_STATE},
  {FI_TEST_SORT_MERGE_TASK_ALLOC_FAIL_IN_WORKER, fi_handler_out_of_memory, FI_INIT_STATE},
  {FI_TEST_SORT_MERGE_WORKER_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
  {FI_TEST_SORT_PUT_TASK_ALLOC_FAIL, fi_handler_out_of_memory, FI_INIT_STATE},
  {FI_TEST_SORT_PUT_WORKER_BAD_ALLOC, fi_handler_fail, FI_INIT_STATE},
};

const FI_TEST_CODE fi_Group_none[] = {
  FI_TEST_NONE
};

const FI_TEST_CODE fi_Group_recovery[] = {
  FI_TEST_LOG_MANAGER_RANDOM_EXIT_AT_RUN_POSTPONE,
  FI_TEST_LOG_MANAGER_RANDOM_EXIT_AT_END_SYSTEMOP,
  FI_TEST_BTREE_MANAGER_RANDOM_EXIT,
  FI_TEST_BTREE_MANAGER_PAGE_DEALLOC_FAIL,
  FI_TEST_DBLINK_2PC_CRASH_BEFORE_1,
  FI_TEST_DBLINK_2PC_CRASH_BETWEEN_1_2,
  FI_TEST_DBLINK_2PC_CRASH_BETWEEN_2_4,
  FI_TEST_DBLINK_2PC_CRASH_BETWEEN_4_6,
  FI_TEST_DBLINK_2PC_CRASH_BETWEEN_6_7,
  FI_TEST_NONE
};

const FI_TEST_CODE *const fi_Groups[FI_GROUP_MAX + 1] = {
  fi_Group_none,
  fi_Group_recovery
};

/*
 * fi_thread_init -
 *
 * return: NO_ERROR or ER_FAILED
 *
 *   thread_p(in):
 */
int
fi_thread_init (THREAD_ENTRY * thread_p)
{
  FI_TEST_ITEM *fi_test_array = NULL;
  unsigned int i;


#if defined (SERVER_MODE)
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  if (thread_p == NULL)
    {
      assert (thread_p != NULL);

      return ER_FAILED;
    }

  if (thread_p->fi_test_array == NULL)
    {
      thread_p->fi_test_array = (FI_TEST_ITEM *) malloc (sizeof (fi_Test_array));
      if (thread_p->fi_test_array == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (fi_Test_array));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  fi_test_array = thread_p->fi_test_array;

  memcpy (fi_test_array, fi_Test_array, sizeof (fi_Test_array));

#else
  fi_test_array = fi_Test_array;
#endif

  for (i = 0; i < DIM (fi_Test_array); i++)
    {
      fi_test_array[i].state = FI_INIT_STATE;
    }

  return NO_ERROR;
}

/*
 * fi_thread_final -
 *
 * return: NO_ERROR or ER_FAILED
 *
 *   thread_p(in):
 */
int
fi_thread_final (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  if (thread_p == NULL)
    {
      assert (thread_p != NULL);

      return ER_FAILED;
    }

  if (thread_p->fi_test_array != NULL)
    {
      free_and_init (thread_p->fi_test_array);
    }
#endif

  return NO_ERROR;
}

/*
 * fi_code_item -
 *
 * return: NO_ERROR or ER_FAILED
 *
 *   code(in):
 *   state(in):
 */
static FI_TEST_ITEM *
fi_code_item (THREAD_ENTRY * thread_p, FI_TEST_CODE code)
{
  FI_TEST_ITEM *fi_test_array;
  FI_TEST_ITEM *item;
  unsigned int i;

#if defined(SERVER_MODE)
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  if (thread_p == NULL)
    {
      assert (thread_p != NULL);

      return NULL;
    }

  fi_test_array = thread_p->fi_test_array;
#else
  fi_test_array = fi_Test_array;
#endif

  item = NULL;
  for (i = 0; i < DIM (fi_Test_array); i++)
    {
      if (fi_test_array[i].code == code)
	{
	  item = &fi_test_array[i];
	  break;
	}
    }

  assert (item != NULL);
  return item;
}

/*
 * fi_set -
 *
 * return: NO_ERROR or ER_FAILED
 *
 *   code(in):
 *   state(in):
 */
int
fi_set (THREAD_ENTRY * thread_p, FI_TEST_CODE code, int state)
{
  FI_TEST_ITEM *item = NULL;


  if (sysprm_find_fi_code_in_integer_list (PRM_ID_FAULT_INJECTION_IDS, (int) code) == false)
    {
      return NO_ERROR;
    }

  item = fi_code_item (thread_p, code);
  if (item == NULL)
    {
      assert (item != NULL);
      return ER_FAILED;
    }

  if (item->state == state - 1)
    {
      item->state = state;
    }

  return NO_ERROR;
}

/*
 * fi_set_force -
 *
 * return: NO_ERROR or error code
 *
 *   code(in):
 *   state(in):
 */
int
fi_set_force (THREAD_ENTRY * thread_p, FI_TEST_CODE code, int state)
{
  FI_TEST_ITEM *item = NULL;

  if (sysprm_find_fi_code_in_integer_list (PRM_ID_FAULT_INJECTION_IDS, (int) code) == false)
    {
      return NO_ERROR;
    }

  item = fi_code_item (thread_p, code);
  if (item == NULL)
    {
      assert (item != NULL);
      return ER_FAILED;
    }

  item->state = state;

  return NO_ERROR;
}

/*
 * fi_reset -
 *
 * return:
 *
 *   code(in):
 */
void
fi_reset (THREAD_ENTRY * thread_p, FI_TEST_CODE code)
{
  FI_TEST_ITEM *item = NULL;

  item = fi_code_item (thread_p, code);
  item->state = FI_INIT_STATE;
}

/*
 * fi_test -
 *
 * return: NO_ERROR or error code
 *
 *   code(in):
 *   arg(in):
 *   state(in):
 */
int
fi_test (THREAD_ENTRY * thread_p, FI_TEST_CODE code, void *arg, int state, const char *caller_file,
	 const int caller_line)
{
  FI_TEST_ITEM *item = NULL;

  if (sysprm_find_fi_code_in_integer_list (PRM_ID_FAULT_INJECTION_IDS, (int) code) == false)
    {
      return NO_ERROR;
    }

  item = fi_code_item (thread_p, code);
  if (item == NULL)
    {
      assert (item != NULL);
      return ER_FAILED;
    }

  if (item->state == state)
    {
      return (*item->func) (thread_p, arg, caller_file, caller_line);
    }

  return NO_ERROR;
}

/*
 * fi_state -
 *
 * return:
 *
 *   code(in):
 */
int
fi_state (THREAD_ENTRY * thread_p, FI_TEST_CODE code)
{
  FI_TEST_ITEM *item = NULL;

  if (sysprm_find_fi_code_in_integer_list (PRM_ID_FAULT_INJECTION_IDS, (int) code) == false)
    {
      return FI_INIT_STATE;
    }

  item = fi_code_item (thread_p, code);
  assert (item != NULL);

  return item->state;
}

/*
 * fi_test_on -
 *
 * return: true or false
 *
 *   code(in):
 */
bool
fi_test_on (FI_TEST_CODE code)
{
  return sysprm_find_fi_code_in_integer_list (PRM_ID_FAULT_INJECTION_IDS, (int) code);
}


/*
 * fi_handler_exit -
 *
 * return: NO_ERROR
 *
 *   arg(in):
 */
static int
fi_handler_exit (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line)
{
  /* _exit, not exit: exit runs the atexit handlers, and boot_shutdown_server_at_exit () would shut the server
   * down from inside this thread while the other threads and this transaction are still running. */
  _exit (0);

  return NO_ERROR;
}

/*
 * fi_handler_hang -
 *
 * return: NO_ERROR
 *
 *   arg(in):
 */
static int
fi_handler_hang (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line)
{
  while (true)
    {
      sleep (1);
    }

  return NO_ERROR;
}

/*
 * fi_handler_hold - stay in place for a while, holding whatever the caller holds
 *
 * return: NO_ERROR
 *
 *   arg(in): seconds to hold, or NULL for the default
 *
 * Note: Unlike fi_handler_hang this one returns, so the caller keeps running afterwards. It is meant to widen a
 *       contention window that is otherwise microseconds long, which makes a race deterministic enough to test.
 */
static int
fi_handler_hold (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line)
{
  int seconds = (arg == NULL) ? FI_HOLD_DEFAULT_SECONDS : *((int *) arg);

  if (seconds > 0)
    {
      sleep ((unsigned int) seconds);
    }

  return NO_ERROR;
}

static int
fi_handler_random_exit (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line)
{
  static bool init = false;
  int r;
  int mod_factor;

  if (arg == NULL)
    {
      mod_factor = 20000;
    }
  else
    {
      mod_factor = *((int *) arg);
    }

  if (init == false)
    {
      srand ((unsigned int) time (NULL));
      init = true;
    }
  r = rand ();

#if 0
  if ((r % 10) == 0)
    {
      /* todo: what is the purpose of this? */
      LOG_CS_ENTER (thread_p);
      logpb_flush_pages_direct (thread_p);
      LOG_CS_EXIT (thread_p);
    }
#endif
  if ((r % mod_factor) == 0)
    {
      er_print_callstack (ARG_FILE_LINE, "FAULT INJECTION: RANDOM EXIT\n");
      er_set (ER_NOTIFICATION_SEVERITY, caller_file, caller_line, ER_FAILED_ASSERTION, 1,
	      "fault injection: random exit");

      if (prm_get_bool_value (PRM_ID_FAULT_INJECTION_ACTION_PREFER_ABORT_TO_EXIT))
	{
	  abort ();
	}
      else
	{
	  _exit (0);
	}
    }

  return NO_ERROR;
}

static int
fi_handler_random_fail (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line)
{
  static bool init = false;
  int r;
  int mod_factor;

  if (arg == NULL)
    {
      mod_factor = 20000;
    }
  else
    {
      mod_factor = *((int *) arg);
    }

  if (init == false)
    {
      srand ((unsigned int) time (NULL));
      init = true;
    }
  r = rand ();

  if ((r % mod_factor) == 0)
    {
      er_set (ER_NOTIFICATION_SEVERITY, caller_file, caller_line, ER_FAILED_ASSERTION, 1,
	      "fault injection: random fail");

      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * fi_handler_fail - fail every call; the caller decides how often it gets here
 *
 * return: ER_FAILED
 */
static int
fi_handler_fail (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line)
{
  er_set (ER_NOTIFICATION_SEVERITY, caller_file, caller_line, ER_FAILED_ASSERTION, 1, "fault injection: fail");

  return ER_FAILED;
}

#if defined (SERVER_MODE) || defined (SA_MODE)
/*
 * Note: Leaves the errors that pgbuf_timed_sleep leaves when an active transaction with an infinite wait times out
 *       on the page in arg (a VPID), without its debug assert.
 */
static int
fi_handler_page_latch_timeout (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line)
{
  const VPID *vpid = (const VPID *) arg;
  const char *client_prog_name, *client_user_name, *client_host_name;
  int client_pid;
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  er_set (ER_ERROR_SEVERITY, caller_file, caller_line, ER_PAGE_LATCH_TIMEDOUT, 2, vpid->volid, vpid->pageid);
  (void) logtb_find_client_name_host_pid (tran_index, &client_prog_name, &client_user_name, &client_host_name,
					  &client_pid);
  er_set (ER_ERROR_SEVERITY, caller_file, caller_line, ER_LK_UNILATERALLY_ABORTED, 4, tran_index, client_user_name,
	  client_host_name, client_pid);

  return ER_LK_UNILATERALLY_ABORTED;
}
#endif /* SERVER_MODE || SA_MODE */

/*
 * fi_handler_buffer_wait_timeout - fail as a wait for a free page buffer that timed out
 *
 * return: ER_CSS_PTHREAD_COND_TIMEDOUT
 *
 * Note: Leaves the error that pgbuf_allocate_bcb leaves when no buffer is freed within the page latch timeout,
 *       without its debug assert.
 */
static int
fi_handler_buffer_wait_timeout (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line)
{
  er_set (ER_ERROR_SEVERITY, caller_file, caller_line, ER_CSS_PTHREAD_COND_TIMEDOUT, 0);

  return ER_CSS_PTHREAD_COND_TIMEDOUT;
}

/*
 * fi_handler_out_of_memory - fail as a memory allocation that failed
 *
 * return: ER_OUT_OF_VIRTUAL_MEMORY
 */
static int
fi_handler_out_of_memory (THREAD_ENTRY * thread_p, void *arg, const char *caller_file, const int caller_line)
{
  er_set (ER_ERROR_SEVERITY, caller_file, caller_line, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 1);

  return ER_OUT_OF_VIRTUAL_MEMORY;
}
#endif
