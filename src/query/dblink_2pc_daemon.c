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
 * dblink_2pc_daemon.c - send_2pc_decision_daemon for coordinator recovery
 *
 * global_tran_queue: coordinator -> daemon (participant data for _db_global_tran insert/update).
 * Daemon: 1) recovery from _db_global_tran (state 'A'/'C'); 2) wait on queue; 3) process: persist and send decision.
 */

#ident "$Id$"

#ifdef CCI_XA

#include "dblink_2pc_daemon.h"
#include "dblink_2pc.h"
#include "dblink_global_tran_catalog.h"
#include "dblink_scan.h"
#include "error_manager.h"
#include "log_impl.h"
#include "log_manager.h"
#include "memory_alloc.h"
#ifndef SA_MODE
#include "thread_daemon.hpp"
#endif
#include "thread_entry_task.hpp"
#include "thread_looper.hpp"
#include "thread_manager.hpp"
#include "xserver_interface.h"
#include "fault_injection.h"

#include <assert.h>
#include <atomic>
#include <chrono>
#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

#include <pthread.h>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#ifdef SERVER_MODE

/* Initial and increment size for dynamic queue */
#define GLOBAL_TRAN_QUEUE_INIT_SIZE  64
#define GLOBAL_TRAN_QUEUE_GROW_SIZE  64

/* The deliveries of the first lane whose rows are deleted together (dblink_2pc_daemon_delete_rows ()) */
#define DBLINK_2PC_DELIVER_BATCH  64

/*
 * The daemon threads, by the decisions they deliver. The first lane takes the decisions never tried yet, as soon as
 * they are queued. The retry lane takes those that failed before, each once a second. A participant that fails or does
 * not answer holds up only its own decisions, not the commit of a transaction with healthy participants.
 */
enum
{
  DBLINK_2PC_LANE_FIRST = 0,
  DBLINK_2PC_LANE_RETRY,
  DBLINK_2PC_LANE_COUNT
};

/* Dynamic circular queue */
static GLOBAL_TRAN_QUEUE_ENTRY *global_tran_queue = NULL;
static int global_tran_queue_size = GLOBAL_TRAN_QUEUE_INIT_SIZE;	/* allocated size */
static int global_tran_queue_head = 0;
static int global_tran_queue_tail = 0;
static int global_tran_queue_count = 0;
static pthread_mutex_t global_tran_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
/* The entry each lane took off the queue and is delivering; kept so that tranlist --global still shows it */
static GLOBAL_TRAN_QUEUE_ENTRY global_tran_in_flight[DBLINK_2PC_LANE_COUNT];
static bool global_tran_in_flight_valid[DBLINK_2PC_LANE_COUNT] = { false, false };

static int global_tran_queue_push (const GLOBAL_TRAN_QUEUE_ENTRY * entry, int end_in_flight_lane);
static void global_tran_end_in_flight (int lane);
static void global_tran_queue_remove_at (int i);
static bool dblink_2pc_daemon_dequeue (GLOBAL_TRAN_QUEUE_ENTRY * e, int lane);
static int dblink_2pc_daemon_count (int lane);

/* *INDENT-OFF* */
class dblink_2pc_daemon_context_manager:public cubthread::daemon_entry_manager
{
private:
  void on_daemon_retire (cubthread::entry & context) final
  {
    if (context.get_system_tdes () != NULL)
      {
	context.retire_system_worker ();
      }
  }
};

static cubthread::daemon * dblink_2pc_Daemon[DBLINK_2PC_LANE_COUNT] = { NULL, NULL };
static dblink_2pc_daemon_context_manager * dblink_2pc_Daemon_context_manager[DBLINK_2PC_LANE_COUNT] = { NULL, NULL };
/* set when the server stops the daemons: a run takes no more decisions then (see dblink_2pc_daemon_deliver) */
static std::atomic_bool dblink_2pc_Daemon_stopping (false);
/* *INDENT-ON* */

/*
 * Decision completion
 *
 * Lets the commit path wait until the daemon has delivered this transaction's decisions, so that
 * the remote changes are visible to the next statement of the same session.  See the contract in
 * dblink_2pc_daemon.h; the whole implementation is kept together here on purpose.
 */

/*
 * dblink_2pc_completion_create - Create a completion for num_participants decisions.
 *
 * return: the completion, or NULL if it could not be created
 */
DBLINK_2PC_COMPLETION *
dblink_2pc_completion_create (int num_participants)
{
  DBLINK_2PC_COMPLETION *completion;

  assert (num_participants > 0);

  completion = (DBLINK_2PC_COMPLETION *) malloc (sizeof (DBLINK_2PC_COMPLETION));
  if (completion == NULL)
    {
      return NULL;
    }

  if (pthread_mutex_init (&completion->mutex, NULL) != 0)
    {
      free (completion);
      return NULL;
    }

  if (pthread_cond_init (&completion->cond, NULL) != 0)
    {
      (void) pthread_mutex_destroy (&completion->mutex);
      free (completion);
      return NULL;
    }

  completion->remaining = num_participants;
  completion->refcount = 1;	/* the commit path; each queue entry adds its own */

  return completion;
}

/*
 * dblink_2pc_completion_ref - Take a reference before attaching the completion to a queue entry.
 */
void
dblink_2pc_completion_ref (DBLINK_2PC_COMPLETION * completion)
{
  if (completion == NULL)
    {
      return;
    }

  pthread_mutex_lock (&completion->mutex);
  assert (completion->refcount > 0);
  completion->refcount++;
  pthread_mutex_unlock (&completion->mutex);
}

/*
 * dblink_2pc_completion_unref - Drop one reference, freeing the completion with the last one.
 *
 * Note: internal on purpose.  Every reference is released by the operation that used it -
 *       dblink_2pc_completion_settle() for an entry's, dblink_2pc_completion_wait_and_release()
 *       for the commit path's - so no caller outside this file has to get the pairing right.
 */
static void
dblink_2pc_completion_unref (DBLINK_2PC_COMPLETION * completion)
{
  int refcount;

  if (completion == NULL)
    {
      return;
    }

  pthread_mutex_lock (&completion->mutex);
  assert (completion->refcount > 0);
  refcount = --completion->refcount;
  pthread_mutex_unlock (&completion->mutex);

  if (refcount == 0)
    {
      (void) pthread_cond_destroy (&completion->cond);
      (void) pthread_mutex_destroy (&completion->mutex);
      free (completion);
    }
}

/*
 * dblink_2pc_completion_settle - Settle one entry and consume its reference.
 *
 * Note: the signal is sent while the mutex is held; the completion cannot be freed underneath us
 *       because this call still owns a reference until it releases one at the end.
 */
void
dblink_2pc_completion_settle (DBLINK_2PC_COMPLETION * completion)
{
  if (completion == NULL)
    {
      return;
    }

  pthread_mutex_lock (&completion->mutex);
  assert (completion->remaining > 0);
  if (completion->remaining > 0)
    {
      if (--completion->remaining == 0)
	{
	  pthread_cond_signal (&completion->cond);
	}
    }
  pthread_mutex_unlock (&completion->mutex);

  dblink_2pc_completion_unref (completion);
}

/*
 * dblink_2pc_completion_wait_and_release - Wait for every decision to be settled, up to
 *                                          timeout_msec, then release the commit path's reference.
 *
 * return: true if all were settled, false on timeout
 *
 * Note: waiting and releasing are one call because the reference is what keeps the completion -
 *       and the mutex waited on below - alive for the duration of the wait.  Settling the last
 *       entry can otherwise drop the final reference, and with it destroy the mutex and the
 *       condition variable, right after it signals them.  Holding them apart would leave that
 *       ordering to every caller; here it cannot be got wrong.
 *
 *       A timeout_msec of 0 or less yields a deadline in the past, so the loop below polls once
 *       rather than blocking.
 */
bool
dblink_2pc_completion_wait_and_release (DBLINK_2PC_COMPLETION * completion, int timeout_msec)
{
  struct timespec deadline;
  bool settled;

  if (completion == NULL)
    {
      return false;
    }

  /* pthread_cond_timedwait takes an absolute CLOCK_REALTIME deadline, so compute it once and let
   * the loop below re-check it on every wakeup - that absorbs spurious wakeups and keeps the total
   * wait at the bound however many times we wake, which recomputing a relative timeout would not. */
  clock_gettime (CLOCK_REALTIME, &deadline);
  deadline.tv_sec += timeout_msec / 1000;
  deadline.tv_nsec += (long) (timeout_msec % 1000) * 1000000L;
  if (deadline.tv_nsec >= 1000000000L)
    {
      deadline.tv_sec++;
      deadline.tv_nsec -= 1000000000L;
    }

  pthread_mutex_lock (&completion->mutex);
  while (completion->remaining > 0)
    {
      if (pthread_cond_timedwait (&completion->cond, &completion->mutex, &deadline) == ETIMEDOUT)
	{
	  break;
	}
    }
  settled = (completion->remaining == 0);
  pthread_mutex_unlock (&completion->mutex);

  /* the reference taken by create() for this commit path, held across the wait above */
  dblink_2pc_completion_unref (completion);

  return settled;
}

/*
 * global_tran_queue_expand - Expand queue by GLOBAL_TRAN_QUEUE_GROW_SIZE entries
 * Must be called with mutex held.
 * Returns: NO_ERROR on success, ER_OUT_OF_VIRTUAL_MEMORY on failure.
 *
 * Note: We use malloc + copy instead of realloc because the circular buffer
 * may have wrapped around (head > tail). In this case, we need to linearize
 * the data anyway, so realloc would not save any copying. This approach also
 * resets head to 0, making subsequent accesses more cache-friendly.
 */
static int
global_tran_queue_expand (void)
{
  GLOBAL_TRAN_QUEUE_ENTRY *new_queue;
  int new_size, i, j;

  new_size = global_tran_queue_size + GLOBAL_TRAN_QUEUE_GROW_SIZE;
  new_queue = (GLOBAL_TRAN_QUEUE_ENTRY *) malloc (new_size * sizeof (GLOBAL_TRAN_QUEUE_ENTRY));
  if (new_queue == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* Copy existing entries to new queue (linearize circular buffer) */
  for (i = 0, j = global_tran_queue_head; i < global_tran_queue_count; i++)
    {
      new_queue[i] = global_tran_queue[j];
      j = (j + 1) % global_tran_queue_size;
    }

  /* Initialize remaining entries */
  for (i = global_tran_queue_count; i < new_size; i++)
    {
      memset (&new_queue[i], 0, sizeof (GLOBAL_TRAN_QUEUE_ENTRY));
    }

  assert (global_tran_queue != NULL);

  /* Free old queue and update pointers */
  free (global_tran_queue);

  global_tran_queue = new_queue;
  global_tran_queue_size = new_size;
  global_tran_queue_head = 0;
  global_tran_queue_tail = global_tran_queue_count;

  return NO_ERROR;
}

/* Callback for dblink_global_tran_scan_for_recovery: enqueue participant data to daemon */
static bool
dblink_2pc_recovery_callback (const DBLINK_GLOBAL_TRAN_ROW * row_data, void *arg)
{
  THREAD_ENTRY *thread_p = (THREAD_ENTRY *) arg;
  DBLINK_CONN_INFO participant;
  char state;

  /* The participants of a transaction that recovery left prepared (in doubt) wait for the decision of its outside
   * coordinator, which the commit or rollback of that transaction delivers (log_2pc_dblink_end_prepared ()). Its
   * rows read 'P', or 'C' if the snapshot sees its update: neither is a decision yet. Its rows are the ones it wrote,
   * not every row of its gtrid: an earlier transaction with the same gtrid may have left rows whose decision is
   * here to deliver. */
  if (log_2pc_is_prepared_mvccid (thread_p, row_data->insert_mvccid))
    {
      return true;
    }

  /* For 'P' state (before decision), use ABORT for recovery */
  if (row_data->state == DBLINK_2PC_STATE_PREPARE)
    {
      state = DBLINK_2PC_STATE_ABORT;
    }
  else
    {
      state = row_data->state;
    }

  /* Build participant info from row data */
  memset (&participant, 0, sizeof (participant));
  participant.conn_handle = row_data->bqual;
  participant.global_tran_oid = row_data->oid;
  snprintf (participant.conn_url, sizeof (participant.conn_url), "%s", row_data->conn_url);
  snprintf (participant.user_name, sizeof (participant.user_name), "%s", row_data->user_name);
  snprintf (participant.password, sizeof (participant.password), "%s", row_data->password);

  /* Enqueue to daemon for processing (one entry per participant) */
  /* Recovery replays decisions nobody is waiting for - the sessions that produced them are gone. */
  (void) dblink_2pc_daemon_enqueue (row_data->gtrid, state, &participant, NULL);

  return true;			/* continue to next row */
}

void
dblink_2pc_daemon_recovery_with_thread (THREAD_ENTRY * thread_p)
{
  int tran_index, error;

  if (thread_p == NULL)
    {
      return;
    }

  /* Run the recovery scan under its own transaction (rather than the caller's system/recovery
   * tran index) so that the class lock taken by the heap scan is released via the normal
   * commit/abort path. The system tran index is never committed/aborted or unlocked, so a scan
   * performed directly on it would leak its class lock until server shutdown. */
  tran_index = logtb_assign_tran_index (thread_p, NULL_TRANID, TRAN_ACTIVE, NULL, NULL,
					TRAN_LOCK_INFINITE_WAIT, TRAN_READ_COMMITTED);
  if (tran_index == NULL_TRAN_INDEX)
    {
      return;
    }

  error = dblink_global_tran_scan_for_recovery (thread_p, dblink_2pc_recovery_callback, thread_p);
  if (error == NO_ERROR)
    {
      xtran_server_commit (thread_p, false);
    }
  else
    {
      (void) xtran_server_abort (thread_p);
    }
  logtb_free_tran_index (thread_p, tran_index);
}

/*
 * dblink_2pc_daemon_delete_rows - delete the _db_global_tran rows of delivered decisions
 *
 * return: nothing
 *
 *   thread_p(in): the daemon thread
 *   delivered(in): the delivered decisions
 *   count(in): their number
 *
 * Note: One transaction for all of them: its commit waits for the group commit, and a commit for each decision would
 *       make the decisions of one transaction reach its participants one group commit interval apart. When the batch
 *       fails, each row is deleted in a transaction of its own. A row left behind is replayed by the next restart, and
 *       a participant that has ended its branch takes the decision as delivered.
 */
static void
dblink_2pc_daemon_delete_rows (THREAD_ENTRY * thread_p, const GLOBAL_TRAN_QUEUE_ENTRY * delivered, int count)
{
  int tran_index, error = NO_ERROR;
  int i, from, to;
  bool is_batch = (count > 1);

  if (count <= 0)
    {
      return;
    }

  /* P5: Crash after (6) send decision, before (7) DELETE - recovery: daemon resends decision then DELETE */
  FI_TEST (thread_p, FI_TEST_DBLINK_2PC_CRASH_BETWEEN_6_7, 0);

  for (from = 0; from < count; from = to)
    {
      to = is_batch ? count : from + 1;

      /* Use a regular (worker) transaction so that delete runs with normal lock/MVCC semantics. */
      tran_index = logtb_assign_tran_index (thread_p, NULL_TRANID, TRAN_ACTIVE, NULL, NULL, TRAN_LOCK_INFINITE_WAIT,
					    TRAN_READ_COMMITTED);
      if (tran_index == NULL_TRAN_INDEX)
	{
	  return;
	}

      for (i = from, error = NO_ERROR; i < to && error == NO_ERROR; i++)
	{
	  error =
	    dblink_global_tran_delete_row (thread_p, &delivered[i].participant.global_tran_oid, delivered[i].gtrid,
					   delivered[i].participant.conn_handle);
	}

      if (error == NO_ERROR)
	{
	  xtran_server_commit (thread_p, false);
	}
      else
	{
	  (void) xtran_server_abort (thread_p);
	}
      logtb_free_tran_index (thread_p, tran_index);

      if (error != NO_ERROR && is_batch)
	{
	  /* again, one row at a time */
	  is_batch = false;
	  to = from;
	}
    }
}

/*
 * dblink_2pc_daemon_deliver - deliver decisions of one lane
 *
 * return: the number of decisions taken off the queue
 *
 *   thread_ref(in): the daemon thread
 *   lane(in): DBLINK_2PC_LANE_FIRST or DBLINK_2PC_LANE_RETRY
 *   max_count(in): the most decisions to take
 *
 * Note: A decision that fails goes back on the queue for the retry lane, and the next one is delivered.
 *       Once the server stops the daemons, no more decisions are taken: destroy_daemon () waits for the run to end,
 *       and a run of the retry lane would otherwise try every queued decision of an unresponsive participant, each
 *       until its connect or request timeout. The decisions left on the queue are settled by
 *       dblink_2pc_daemon_stop (), and the next server start delivers them from _db_global_tran.
 */
static int
dblink_2pc_daemon_deliver (cubthread::entry & thread_ref, int lane, int max_count)
{
  GLOBAL_TRAN_QUEUE_ENTRY e;
  GLOBAL_TRAN_QUEUE_ENTRY *delivered = NULL;
  int ret, num_taken = 0, num_delivered = 0;
  char send_state;

  if (max_count <= 0)
    {
      return 0;
    }

  delivered = (GLOBAL_TRAN_QUEUE_ENTRY *) malloc (max_count * sizeof (GLOBAL_TRAN_QUEUE_ENTRY));
  if (delivered == NULL)
    {
      /* their rows are deleted one by one below */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) max_count * sizeof (GLOBAL_TRAN_QUEUE_ENTRY));
    }

  while (num_taken < max_count && !dblink_2pc_Daemon_stopping && dblink_2pc_daemon_dequeue (&e, lane))
    {
      num_taken++;

      /* Determine decision state */
      if (e.state == DBLINK_2PC_STATE_PREPARE)
	{
	  send_state = DBLINK_2PC_STATE_ABORT;
	}
      else
	{
	  send_state = e.state;
	}

      /* Send decision to this single participant */
      ret = dblink_2pc_send_decision_one_participant (e.gtrid, &e.participant, (send_state == DBLINK_2PC_STATE_COMMIT),
						      e.last_error_msg, (int) sizeof (e.last_error_msg));

      if (ret != NO_ERROR)
	{
	  /* keep the history of the failure with the entry for tranlist --global */
	  e.state = send_state;
	  e.last_try_time = (INT64) time (NULL) * 1000;
	  e.fail_count++;
	  e.last_error = ret;
	  if (e.last_error_msg[0] == '\0' && er_errid () != NO_ERROR && er_msg () != NULL)
	    {
	      snprintf (e.last_error_msg, sizeof (e.last_error_msg), "%s", er_msg ());
	    }

	  /* Error: re-enqueue this single participant for the retry lane, and go on with the next one.  The
	   * completion travels with the entry and keeps its slot, so the commit path stays blocked until the
	   * retry succeeds or its bound expires - it must not be woken by a decision that was not delivered.
	   *
	   * If the entry cannot go back on the queue, settle it here instead: it took a reference and a
	   * slot when it was queued, and it no longer exists to release them.  Leaving them behind would
	   * make the commit path wait out its whole bound and leak the completion.  The decision itself is
	   * not lost - its _db_global_tran row is still there for recovery to replay. */
	  if (global_tran_queue_push (&e, lane) != NO_ERROR)
	    {
	      global_tran_end_in_flight (lane);
	      dblink_2pc_completion_settle (e.completion);
	    }
	  continue;
	}

      if (e.participant.prepare_unanswered && send_state == DBLINK_2PC_STATE_ABORT)
	{
	  INT64 now = log_get_clock_msec ();

	  /* The prepare that got no answer may finish after this abort and leave the branch prepared, with nobody to
	   * decide it. Keep the row, and send the abort again for a while on the retry lane, which does not hold up
	   * the new decisions (dblink_2pc_is_entry_of_lane ()). The commit path does not wait for that. Not delivered
	   * yet, so not in delivered[], whose rows are deleted. */
	  if (e.resend_until == 0)
	    {
	      e.resend_until = now + DBLINK_2PC_ABORT_RESEND_MSEC;
	      dblink_2pc_completion_settle (e.completion);
	      e.completion = NULL;
	    }
	  if (now < e.resend_until)
	    {
	      e.state = send_state;
	      e.next_send_time = now + DBLINK_2PC_ABORT_RESEND_INTERVAL_MSEC;
	      if (global_tran_queue_push (&e, lane) != NO_ERROR)
		{
		  /* its row stays for the next restart */
		  global_tran_end_in_flight (lane);
		}
	      continue;
	    }
	}

      global_tran_end_in_flight (lane);

      /* Delivered: the remote changes are visible now, so release the commit path before doing the
       * catalog cleanup.  That cleanup is recovery bookkeeping and nobody waits on it. */
      dblink_2pc_completion_settle (e.completion);
      e.completion = NULL;

      if (delivered != NULL)
	{
	  delivered[num_delivered++] = e;
	}
      else
	{
	  dblink_2pc_daemon_delete_rows (&thread_ref, &e, 1);
	}
    }

  if (delivered != NULL)
    {
      dblink_2pc_daemon_delete_rows (&thread_ref, delivered, num_delivered);
      free (delivered);
    }

  return num_taken;
}

static void
dblink_2pc_daemon_execute (cubthread::entry & thread_ref, int lane)
{
  if (thread_ref.get_system_tdes () == NULL)
    {
      if (!LOG_ISRESTARTED ())
	{
	  return;
	}
      thread_ref.claim_system_worker ();
    }

  if (lane == DBLINK_2PC_LANE_RETRY)
    {
      /* each once: one that fails again goes back to the end of the queue, and waits for the next run */
      (void) dblink_2pc_daemon_deliver (thread_ref, lane, dblink_2pc_daemon_count (lane));
      return;
    }

  /* while there are any: those queued meanwhile too */
  while (dblink_2pc_daemon_deliver (thread_ref, lane, DBLINK_2PC_DELIVER_BATCH) > 0)
    {
      ;
    }
}

static void
dblink_2pc_daemon_execute_first (cubthread::entry & thread_ref)
{
  dblink_2pc_daemon_execute (thread_ref, DBLINK_2PC_LANE_FIRST);
}

static void
dblink_2pc_daemon_execute_retry (cubthread::entry & thread_ref)
{
  dblink_2pc_daemon_execute (thread_ref, DBLINK_2PC_LANE_RETRY);
}

/*
 * dblink_2pc_is_entry_of_lane - the lane that delivers an entry: the retry lane once a delivery of it failed, and for
 *				 an abort sent again for a prepare without an answer (resend_until), which must not
 *				 hold up the new decisions either
 */
static bool
dblink_2pc_is_entry_of_lane (const GLOBAL_TRAN_QUEUE_ENTRY * e, int lane)
{
  return (e->fail_count > 0 || e->resend_until != 0) == (lane == DBLINK_2PC_LANE_RETRY);
}

/*
 * dblink_2pc_daemon_count - the number of queued entries of a lane
 */
static int
dblink_2pc_daemon_count (int lane)
{
  int i, n = 0;

  pthread_mutex_lock (&global_tran_queue_mutex);
  for (i = 0; global_tran_queue != NULL && i < global_tran_queue_count; i++)
    {
      if (dblink_2pc_is_entry_of_lane (&global_tran_queue[(global_tran_queue_head + i) % global_tran_queue_size], lane))
	{
	  n++;
	}
    }
  pthread_mutex_unlock (&global_tran_queue_mutex);

  return n;
}

/*
 * dblink_2pc_daemon_dequeue - take the first queued entry of a lane off the queue; it is in flight until the lane ends it
 *
 * return: true when one was taken
 *
 * Note: an entry whose next_send_time has not come yet (an abort sent again) is left on the queue
 */
static bool
dblink_2pc_daemon_dequeue (GLOBAL_TRAN_QUEUE_ENTRY * e, int lane)
{
  INT64 now = log_get_clock_msec ();
  int i;
  bool is_taken = false;

  assert (e != NULL);

  pthread_mutex_lock (&global_tran_queue_mutex);

  for (i = 0; global_tran_queue != NULL && i < global_tran_queue_count; i++)
    {
      const GLOBAL_TRAN_QUEUE_ENTRY *src = &global_tran_queue[(global_tran_queue_head + i) % global_tran_queue_size];

      if (!dblink_2pc_is_entry_of_lane (src, lane) || src->next_send_time > now)
	{
	  continue;
	}

      *e = *src;
      global_tran_queue_remove_at (i);

      /* only its lane dequeues, one entry at a time */
      assert (!global_tran_in_flight_valid[lane]);
      global_tran_in_flight[lane] = *e;
      global_tran_in_flight_valid[lane] = true;
      is_taken = true;
      break;
    }

  pthread_mutex_unlock (&global_tran_queue_mutex);

  return is_taken;
}

/*
 * global_tran_queue_remove_at - take the i-th queued entry out; the entries after it move one place towards the head
 *
 * Note: under global_tran_queue_mutex
 */
static void
global_tran_queue_remove_at (int i)
{
  int j;

  for (j = i; j < global_tran_queue_count - 1; j++)
    {
      global_tran_queue[(global_tran_queue_head + j) % global_tran_queue_size] =
	global_tran_queue[(global_tran_queue_head + j + 1) % global_tran_queue_size];
    }
  global_tran_queue_tail = (global_tran_queue_tail - 1 + global_tran_queue_size) % global_tran_queue_size;
  global_tran_queue_count--;
  memset (&global_tran_queue[global_tran_queue_tail], 0, sizeof (GLOBAL_TRAN_QUEUE_ENTRY));
}

int
dblink_2pc_daemon_enqueue (int gtrid, char state, const DBLINK_CONN_INFO * participant,
			   DBLINK_2PC_COMPLETION * completion)
{
  GLOBAL_TRAN_QUEUE_ENTRY entry;

  assert (participant != NULL);

  memset (&entry, 0, sizeof (entry));
  entry.gtrid = gtrid;
  entry.state = state;
  entry.participant = *participant;
  entry.completion = completion;
  entry.queued_time = (INT64) time (NULL) * 1000;

  return global_tran_queue_push (&entry, -1);
}

/*
 * global_tran_queue_push - Append an entry to the queue and wake up the daemon.
 *
 * return: NO_ERROR, or an error if the queue does not exist or cannot grow
 *
 *   entry(in): the entry to append
 *   end_in_flight_lane(in): the lane that puts back the entry it failed to deliver, or -1; it stops being
 *                           in flight in the same critical section, so tranlist --global always sees it
 */
static int
global_tran_queue_push (const GLOBAL_TRAN_QUEUE_ENTRY * entry, int end_in_flight_lane)
{
  assert (entry != NULL);

  pthread_mutex_lock (&global_tran_queue_mutex);

  if (global_tran_queue == NULL)
    {
      pthread_mutex_unlock (&global_tran_queue_mutex);
      assert (global_tran_queue != NULL);
      return ER_FAILED;
    }

  /* check: queue is full */
  if (global_tran_queue_count >= global_tran_queue_size)
    {
      if (global_tran_queue_expand () != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  (size_t) GLOBAL_TRAN_QUEUE_GROW_SIZE * sizeof (GLOBAL_TRAN_QUEUE_ENTRY));
	  pthread_mutex_unlock (&global_tran_queue_mutex);
	  assert (false);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  global_tran_queue[global_tran_queue_tail] = *entry;
  global_tran_queue_tail = (global_tran_queue_tail + 1) % global_tran_queue_size;
  global_tran_queue_count++;

  if (end_in_flight_lane >= 0)
    {
      global_tran_in_flight_valid[end_in_flight_lane] = false;
    }

  pthread_mutex_unlock (&global_tran_queue_mutex);

  /* a decision that failed, or an abort sent again, waits for the next run of the retry lane */
  if (dblink_2pc_is_entry_of_lane (entry, DBLINK_2PC_LANE_FIRST) && dblink_2pc_Daemon[DBLINK_2PC_LANE_FIRST] != NULL)
    {
      dblink_2pc_Daemon[DBLINK_2PC_LANE_FIRST]->wakeup ();
    }

  return NO_ERROR;
}

/*
 * global_tran_end_in_flight - The entry the lane was delivering is done with (delivered or dropped).
 */
static void
global_tran_end_in_flight (int lane)
{
  pthread_mutex_lock (&global_tran_queue_mutex);
  global_tran_in_flight_valid[lane] = false;
  pthread_mutex_unlock (&global_tran_queue_mutex);
}

/*
 * dblink_2pc_daemon_get_pending - Copy the decisions not delivered yet, for tranlist --global.
 *
 * return: NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 *
 *   pending_p(out): malloc'ed array (NULL if there is none); the caller frees it
 *   count_p(out): number of entries
 *
 * Note: the ones being delivered come first, then the queue. The password is not copied.
 */
int
dblink_2pc_daemon_get_pending (DBLINK_2PC_PENDING ** pending_p, int *count_p)
{
  DBLINK_2PC_PENDING *pending = NULL;
  const GLOBAL_TRAN_QUEUE_ENTRY *src;
  int count, i, lane, n = 0;

  assert (pending_p != NULL && count_p != NULL);

  *pending_p = NULL;
  *count_p = 0;

  pthread_mutex_lock (&global_tran_queue_mutex);

  if (global_tran_queue == NULL)
    {
      pthread_mutex_unlock (&global_tran_queue_mutex);
      return NO_ERROR;
    }

  count = global_tran_queue_count;
  for (lane = 0; lane < DBLINK_2PC_LANE_COUNT; lane++)
    {
      count += global_tran_in_flight_valid[lane] ? 1 : 0;
    }
  if (count == 0)
    {
      pthread_mutex_unlock (&global_tran_queue_mutex);
      return NO_ERROR;
    }

  pending = (DBLINK_2PC_PENDING *) malloc (count * sizeof (DBLINK_2PC_PENDING));
  if (pending == NULL)
    {
      pthread_mutex_unlock (&global_tran_queue_mutex);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, count * sizeof (DBLINK_2PC_PENDING));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  for (i = -DBLINK_2PC_LANE_COUNT; i < global_tran_queue_count; i++)
    {
      if (i < 0)
	{
	  lane = i + DBLINK_2PC_LANE_COUNT;
	  if (!global_tran_in_flight_valid[lane])
	    {
	      continue;
	    }
	  src = &global_tran_in_flight[lane];
	}
      else
	{
	  src = &global_tran_queue[(global_tran_queue_head + i) % global_tran_queue_size];
	}

      pending[n].gtrid = src->gtrid;
      pending[n].bqual = src->participant.conn_handle;
      /* a 'P' entry is delivered as an abort */
      pending[n].state = (src->state == DBLINK_2PC_STATE_PREPARE) ? DBLINK_2PC_STATE_ABORT : src->state;
      pending[n].in_flight = (i < 0);
      snprintf (pending[n].conn_url, sizeof (pending[n].conn_url), "%s", src->participant.conn_url);
      snprintf (pending[n].user_name, sizeof (pending[n].user_name), "%s", src->participant.user_name);
      pending[n].queued_time = src->queued_time;
      pending[n].last_try_time = src->last_try_time;
      pending[n].fail_count = src->fail_count;
      pending[n].last_error = src->last_error;
      snprintf (pending[n].last_error_msg, sizeof (pending[n].last_error_msg), "%s", src->last_error_msg);
      n++;
    }

  pthread_mutex_unlock (&global_tran_queue_mutex);

  assert (n == count);
  *pending_p = pending;
  *count_p = n;

  return NO_ERROR;
}

/*
 * dblink_2pc_daemon_forget - Stop delivering a decision: take it off the queue and delete its _db_global_tran row
 *
 * return: NO_ERROR, ER_LOG_2PC_DECISION_IN_FLIGHT, ER_LOG_2PC_FORGET_NOT_FOUND or the error of the delete
 *
 *   thread_p(in): the thread of a client request
 *   gtrid(in), bqual(in): the decision for the participant bqual of the global transaction gtrid
 *
 * Note: cubrid killtran --forget --xid <gtrid>:<bqual>, for a participant that is gone for good or whose branch the DBA
 *       ended by hand. The decision being delivered right now is not taken. A row without a queue entry (one whose
 *       retry could not be queued again) is deleted all the same, so that the next restart does not replay it.
 *       When the delete fails, the entry goes back on the queue.
 *       (gtrid, bqual) may name more than one transaction (dblink_global_tran_delete_row ()): the entry taken is the
 *       first one queued, and its own row is deleted. A row without an entry is deleted only when no other live row
 *       has the pair (ER_LOG_2PC_FORGET_AMBIGUOUS otherwise).
 *       The delete is a sub-transaction of the request that commits by itself, as the entry it pairs with leaves
 *       the queue for good here: the client that asked for it may end its transaction either way, or disconnect.
 */
int
dblink_2pc_daemon_forget (THREAD_ENTRY * thread_p, int gtrid, int bqual)
{
  GLOBAL_TRAN_QUEUE_ENTRY removed;
  LOG_TDES *tdes;
  bool in_queue = false, row_not_found = false;
  char what[MAX_LEN_CONNECTION_URL + 128];
  int i, lane, error;

  memset (&removed, 0, sizeof (removed));

  pthread_mutex_lock (&global_tran_queue_mutex);

  if (global_tran_queue != NULL)
    {
      for (lane = 0; lane < DBLINK_2PC_LANE_COUNT; lane++)
	{
	  if (global_tran_in_flight_valid[lane] && global_tran_in_flight[lane].gtrid == gtrid
	      && global_tran_in_flight[lane].participant.conn_handle == bqual)
	    {
	      char state = global_tran_in_flight[lane].state;

	      pthread_mutex_unlock (&global_tran_queue_mutex);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_DECISION_IN_FLIGHT, 3,
		      (state == DBLINK_2PC_STATE_COMMIT) ? "commit" : "abort", gtrid, bqual);
	      return ER_LOG_2PC_DECISION_IN_FLIGHT;
	    }
	}

      for (i = 0; i < global_tran_queue_count; i++)
	{
	  int nth = (global_tran_queue_head + i) % global_tran_queue_size;

	  if (global_tran_queue[nth].gtrid != gtrid || global_tran_queue[nth].participant.conn_handle != bqual)
	    {
	      continue;
	    }

	  removed = global_tran_queue[nth];
	  in_queue = true;
	  global_tran_queue_remove_at (i);
	  break;
	}
    }

  pthread_mutex_unlock (&global_tran_queue_mutex);

  tdes = LOG_FIND_CURRENT_TDES (thread_p);
  assert (tdes != NULL);

  log_sysop_start (thread_p);
  logtb_get_new_subtransaction_mvccid (thread_p, &tdes->mvccinfo);
  /* the row of the entry taken, by its OID: another transaction may have a row with the same (gtrid, bqual)
   * (dblink_global_tran_delete_row ()). Without an entry, the only live row of the pair */
  error =
    dblink_global_tran_delete_row_ex (thread_p, in_queue ? &removed.participant.global_tran_oid : NULL, gtrid, bqual,
				      &row_not_found);
  if (error == NO_ERROR)
    {
      log_sysop_commit (thread_p);
      /* nothing else asks for a flush (cubrid killtran ends without a commit): a crash would bring the row back, and
       * recovery would deliver the decision the DBA gave up. Flush up to the commit as the insert of the row does. */
      logpb_flush_log_for_wal (thread_p, &tdes->tail_lsa);
    }
  else
    {
      log_sysop_abort (thread_p);
    }
  logtb_complete_sub_mvcc (thread_p, tdes);

  if (error != NO_ERROR && !row_not_found)
    {
      if (er_errid () == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	}
      error = er_errid ();

      /* keep delivering it; its row is still there */
      if (in_queue && global_tran_queue_push (&removed, -1) != NO_ERROR)
	{
	  dblink_2pc_completion_settle (removed.completion);
	}
      return error;
    }

  if (!in_queue && row_not_found)
    {
      snprintf (what, sizeof (what), "GTRID %d, BQUAL %d", gtrid, bqual);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_FORGET_NOT_FOUND, 1, what);
      return ER_LOG_2PC_FORGET_NOT_FOUND;
    }

  if (in_queue)
    {
      /* nobody delivers it any more: a commit path still waiting for it stops waiting */
      dblink_2pc_completion_settle (removed.completion);
      snprintf (what, sizeof (what), "the undelivered %s decision for GTRID %d, BQUAL %d to %s",
		(removed.state == DBLINK_2PC_STATE_COMMIT) ? "commit" : "abort", gtrid, bqual,
		removed.participant.conn_url);
    }
  else
    {
      snprintf (what, sizeof (what), "the undelivered decision for GTRID %d, BQUAL %d", gtrid, bqual);
    }
  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_FORGOTTEN, 1, what);
  er_clear ();

  return NO_ERROR;
}

REGISTER_DAEMON (dblink_2pc_daemon);

void
dblink_2pc_daemon_init (void)
{
  dblink_2pc_Daemon_stopping = false;
  global_tran_queue_head = 0;
  global_tran_queue_tail = 0;
  global_tran_queue_count = 0;
  global_tran_queue_size = 0;
  global_tran_queue = NULL;

  global_tran_queue =
    (GLOBAL_TRAN_QUEUE_ENTRY *) malloc (GLOBAL_TRAN_QUEUE_INIT_SIZE * sizeof (GLOBAL_TRAN_QUEUE_ENTRY));
  if (global_tran_queue == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      GLOBAL_TRAN_QUEUE_INIT_SIZE * sizeof (GLOBAL_TRAN_QUEUE_ENTRY));
      /* falls through to exit/abort below */
    }
  else
    {
      global_tran_queue_size = GLOBAL_TRAN_QUEUE_INIT_SIZE;
      memset (global_tran_queue, 0, global_tran_queue_size * sizeof (GLOBAL_TRAN_QUEUE_ENTRY));

      int lane;

      for (lane = 0; lane < DBLINK_2PC_LANE_COUNT; lane++)
	{
	  bool is_first = (lane == DBLINK_2PC_LANE_FIRST);
	  cubthread::looper looper = cubthread::looper (std::chrono::seconds (1));
	  cubthread::entry_callable_task * daemon_task =
	    new cubthread::entry_callable_task (is_first ? dblink_2pc_daemon_execute_first :
						dblink_2pc_daemon_execute_retry);

	  dblink_2pc_Daemon_context_manager[lane] = new dblink_2pc_daemon_context_manager ();
	  dblink_2pc_Daemon[lane] =
	    cubthread::get_manager ()->create_daemon (looper, daemon_task,
						      is_first ? "dblink_2pc_daemon" : "dblink_2pc_retry_daemon",
						      dblink_2pc_Daemon_context_manager[lane]);
	  if (dblink_2pc_Daemon[lane] == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
	      delete daemon_task;
	      delete dblink_2pc_Daemon_context_manager[lane];
	      dblink_2pc_Daemon_context_manager[lane] = NULL;
	      break;
	    }
	}
    }

  if (dblink_2pc_Daemon[DBLINK_2PC_LANE_FIRST] == NULL || dblink_2pc_Daemon[DBLINK_2PC_LANE_RETRY] == NULL)
    {
#if defined(NDEBUG)
      exit (EXIT_FAILURE);
#else
      abort ();
#endif
    }
}

void
dblink_2pc_daemon_stop (void)
{
  int i, lane;

  dblink_2pc_Daemon_stopping = true;

  for (lane = 0; lane < DBLINK_2PC_LANE_COUNT; lane++)
    {
      if (dblink_2pc_Daemon[lane] != NULL)
	{
	  cubthread::get_manager ()->destroy_daemon (dblink_2pc_Daemon[lane]);
	}
      if (dblink_2pc_Daemon_context_manager[lane] != NULL)
	{
	  delete dblink_2pc_Daemon_context_manager[lane];
	  dblink_2pc_Daemon_context_manager[lane] = NULL;
	}
    }

  /* Settle whatever is still queued before the queue goes away.  These decisions were not delivered
   * and the next server start replays them from _db_global_tran (boot_restart_server), but their
   * completions must not be left counting entries that no longer exist: any commit path still blocked
   * here would otherwise sit out its full bound, and the completions themselves would never be freed.
   *
   * This depends on the ordering above: destroy_daemon() joins the daemon threads, so by now no entry
   * is in flight - the one being processed at stop time either completed (and settled itself) or
   * failed and went back on the queue, where the loop below finds it.  Draining before the join
   * would miss it.
   *
   * A completion settled here can wake its commit path with everything "settled" even though nothing was
   * delivered.  That is accepted: the caller ignores the result and treats it exactly like the
   * timeout, and the next server start redelivers.  Waking it is better than making it wait out the
   * bound while the server goes down. */
  if (global_tran_queue != NULL)
    {
      pthread_mutex_lock (&global_tran_queue_mutex);
      for (i = 0; i < global_tran_queue_count; i++)
	{
	  int nth = (global_tran_queue_head + i) % global_tran_queue_size;

	  dblink_2pc_completion_settle (global_tran_queue[nth].completion);
	  global_tran_queue[nth].completion = NULL;
	}
      for (lane = 0; lane < DBLINK_2PC_LANE_COUNT; lane++)
	{
	  global_tran_in_flight_valid[lane] = false;
	}
      pthread_mutex_unlock (&global_tran_queue_mutex);

      free_and_init (global_tran_queue);
    }
  global_tran_queue_size = 0;
  global_tran_queue_head = 0;
  global_tran_queue_tail = 0;
  global_tran_queue_count = 0;
}
#endif
#endif /* CCI_XA */
