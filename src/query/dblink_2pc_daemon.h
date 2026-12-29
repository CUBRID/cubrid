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
 * dblink_2pc_daemon.h - send_2pc_decision_daemon for coordinator recovery
 *
 * Daemon thread that:
 * 1) On startup: recovery - read _db_global_tran (state 'P'/'A'/'C'), send abort/commit decision, delete on success.
 * 2) Then: wait on global_tran_queue for participant data from coordinator.
 * 3) When data received: persist to _db_global_tran (insert 'P' or update 'A'/'C'), then send decision for 'A'/'C'.
 */

#ifndef _DBLINK_2PC_DAEMON_H_
#define _DBLINK_2PC_DAEMON_H_

#ident "$Id$"

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif

#include "thread_compat.hpp"

#ifdef CCI_XA

#include "dblink_scan.h"

#include <pthread.h>

/* State for _db_global_tran: 'P' = before Prepare, 'A' = Abort decision, 'C' = Commit decision */
#define DBLINK_2PC_STATE_PREPARE   'P'
#define DBLINK_2PC_STATE_ABORT    'A'
#define DBLINK_2PC_STATE_COMMIT   'C'
#define DBLINK_2PC_STATE_EMPTY    ' '

/* Fallback bound for how long the commit path waits for the 2PC daemon to deliver its decisions
 * before answering the client.  The wait is what makes the remote changes visible to the next
 * statement of the same session; the bound is what keeps an unresponsive participant from stalling
 * the commit response.
 *
 * It is the floor for every session.  A client that stated a longer deadline of its own gets that
 * instead - see log_2pc_commit_first_phase() - but nothing waits less than this, including everything
 * that does not come through a CAS, since csql and the utilities connect to the server directly and
 * carry no deadline at all.
 *
 * Deliberately generous: a safety net for a participant that stopped responding, not a knob for
 * trimming a slow one.  Tightening it makes healthy-but-busy transactions fall back, which brings
 * the visibility gap back. */
#define DBLINK_2PC_DECISION_WAIT_MSEC 1000

/* An abort for a participant that did not answer the XA prepare is sent again for this long after the first one it
 * accepted, this often. The first one may have found no branch only because the prepare was not over yet. */
#define DBLINK_2PC_ABORT_RESEND_MSEC (60 * 1000)
#define DBLINK_2PC_ABORT_RESEND_INTERVAL_MSEC (5 * 1000)

/* Size of the message kept of the last failed delivery of a decision */
#define DBLINK_2PC_ERROR_MSG_SIZE 256

/*
 * Decision completion: one per coordinator transaction, shared by that transaction's queue entries.
 *
 * The commit path creates it with remaining = number of participants, enqueues one entry per
 * participant that has an XA decision coming, each carrying a pointer to it, then waits for
 * remaining to reach 0.  The daemon calls dblink_2pc_completion_settle() once per entry, right
 * after the decision is actually delivered; the commit path settles the share of a participant it
 * did not enqueue.
 *
 * Lifetime is refcounted because neither side reliably outlives the other: the commit path may give
 * up on the bound while entries are still queued, and an entry may be retried long after.  refcount
 * starts at 1 for the commit path; each queue entry adds one.  The last release frees it.
 *
 * A reference is never released on its own: an entry's goes with its _settle(), and the commit
 * path's goes with the wait that used it, in _wait_and_release().  That is deliberate - the commit
 * path's reference is what keeps the mutex and the condition variable alive while it waits on them,
 * so the release cannot be allowed to drift away from the wait it protects.
 */
typedef struct dblink_2pc_completion DBLINK_2PC_COMPLETION;
struct dblink_2pc_completion
{
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  int remaining;		/* participants whose decision is not delivered yet */
  int refcount;			/* commit path (1) + entries still referencing this completion */
};

typedef struct global_tran_queue_entry GLOBAL_TRAN_QUEUE_ENTRY;
struct global_tran_queue_entry
{
  int gtrid;
  char state;			/* DBLINK_2PC_STATE_PREPARE / ABORT / COMMIT */
  DBLINK_CONN_INFO participant;	/* single participant (embedded) */
  DBLINK_2PC_COMPLETION *completion;	/* commit path waiting on this decision, NULL if nobody waits */
  /* an abort for a prepare that was not answered (DBLINK_CONN_INFO.prepare_unanswered), once it was delivered: it is
   * sent again until resend_until, not before next_send_time (log_get_clock_msec ()). Both are 0 for the others */
  INT64 resend_until;
  INT64 next_send_time;
  /* delivery history, shown by tranlist --global */
  INT64 queued_time;		/* wall clock msec the decision was first queued (in this server run) */
  INT64 last_try_time;		/* wall clock msec of the last failed delivery, 0 if none failed yet */
  int fail_count;		/* failed deliveries so far */
  int last_error;		/* error code of the last failed delivery */
  char last_error_msg[DBLINK_2PC_ERROR_MSG_SIZE];	/* its message */
};

/* An undelivered decision, as tranlist --global shows it (no password). */
typedef struct dblink_2pc_pending DBLINK_2PC_PENDING;
struct dblink_2pc_pending
{
  int gtrid;
  int bqual;
  char state;			/* DBLINK_2PC_STATE_PREPARE / ABORT / COMMIT */
  bool in_flight;		/* the daemon is delivering it right now */
  char conn_url[MAX_LEN_CONNECTION_URL + 1];
  char user_name[DB_MAX_USER_LENGTH + 1];
  INT64 queued_time;
  INT64 last_try_time;
  int fail_count;
  int last_error;
  char last_error_msg[DBLINK_2PC_ERROR_MSG_SIZE];
};

/*
 * Ownership rule for the two counters.  Attaching the completion to a queue entry takes a reference
 * with _ref(); that entry is then settled with exactly one _settle(), which drops both remaining and
 * the reference.  An entry is settled once it can no longer be retried - which is every case below
 * except the second:
 *
 *   decision delivered      the daemon calls _settle()
 *   delivery failed, and    nothing is called - the entry keeps its reference and its slot in
 *   the retry is queued     remaining, and is re-enqueued for retry as it is today
 *   delivery failed, and    the daemon calls _settle(): the entry is gone from the queue and nothing
 *   the retry is refused    else will ever release what it holds.  The decision is not lost - its
 *                           _db_global_tran row is still there for recovery to replay
 *   never enqueued          the caller that took the reference calls _settle() itself, so a queue
 *                           that refused the entry does not leave the commit path waiting for it
 *
 * Every function tolerates a NULL completion, so callers do not need to branch on allocation failure.
 *
 * Create a completion for num_participants decisions.  Returns NULL on allocation failure; that is not
 * an error condition - the caller simply does not wait, and the daemon still delivers the decision.
 */
extern DBLINK_2PC_COMPLETION *dblink_2pc_completion_create (int num_participants);

/* Take a reference before attaching the completion to a queue entry. */
extern void dblink_2pc_completion_ref (DBLINK_2PC_COMPLETION * completion);

/*
 * Settle one entry - the Ownership rule above says when it is called.  Signals the completion when none
 * are left, then consumes that entry's reference, so the caller must not touch the completion afterwards.
 */
extern void dblink_2pc_completion_settle (DBLINK_2PC_COMPLETION * completion);

/*
 * Wait until every participant's decision has been settled or timeout_msec elapses, then release the
 * commit path's reference - so the caller must not touch the completion afterwards.
 * Returns true if all were settled - which means there is nothing left to wait for, not that every
 * decision reached its participant: server shutdown settles the entries it drops.  A false return
 * is not an error either: the decisions remain queued and the daemon keeps delivering them.  Either
 * way the caller just stops waiting, which is why callers ignore the result.
 * A timeout_msec of 0 or less polls - it reports whether everything is already settled without
 * blocking.
 */
extern bool dblink_2pc_completion_wait_and_release (DBLINK_2PC_COMPLETION * completion, int timeout_msec);

/*
 * Enqueue one participant for daemon to persist to _db_global_tran and/or send decision.
 * Call once per participant (per gtrid/state) for efficiency: only failed participants are retried.
 * - Before prepare: state = DBLINK_2PC_STATE_PREPARE -> daemon inserts (gtrid, bqual, conn_url, user, password, 'P').
 * - After prepare (decision phase): state = DBLINK_2PC_STATE_ABORT or DBLINK_2PC_STATE_COMMIT
 *   -> daemon sends abort/commit decision to this participant.
 * participant is copied by the function; caller can free after return.
 * completion may be NULL.  When it is not, the caller must already hold a reference for this entry
 * (dblink_2pc_completion_ref); on failure the entry is not queued, so the caller settles that reference
 * itself with dblink_2pc_completion_settle.
 * Returns NO_ERROR on success, ER_* on failure (e.g. queue full).
 */
extern int dblink_2pc_daemon_enqueue (int gtrid, char state, const DBLINK_CONN_INFO * participant,
				      DBLINK_2PC_COMPLETION * completion);
extern int dblink_2pc_daemon_dequeue (GLOBAL_TRAN_QUEUE_ENTRY * e);

/*
 * Copy the decisions not delivered yet - queued, or being delivered - for tranlist --global.
 * *pending_p is malloc'ed (NULL when there is none) and the caller frees it.
 */
extern int dblink_2pc_daemon_get_pending (DBLINK_2PC_PENDING ** pending_p, int *count_p);

/*
 * Stop delivering the decision for (gtrid, bqual), for cubrid killtran --forget: take it off the queue and delete its
 * _db_global_tran row in a sub-transaction of thread_p that commits by itself (the transaction of thread_p does not
 * have to commit). Refused while the decision is being delivered.
 */
extern int dblink_2pc_daemon_forget (THREAD_ENTRY * thread_p, int gtrid, int bqual);

/* Start the send_2pc_decision daemon thread. Called during server boot.
 * Returns NO_ERROR on success, ER_OUT_OF_VIRTUAL_MEMORY if queue alloc failed,
 * ER_FAILED if thread creation failed. On failure, caller should not proceed (e.g. fatal error).
 */
extern void dblink_2pc_daemon_init (void);

/* Stop the daemon thread. Called during server shutdown. */
extern void dblink_2pc_daemon_stop (void);

/*
 * Replay undelivered decisions using thread_p (catalog access). Called once by boot_restart_server () on every
 * server start (normal or after crash recovery), after dblink_2pc_daemon_init ().
 * Scans _db_global_tran for state 'P'/'A'/'C' and enqueues each row to the daemon ('P' is sent as abort);
 * the daemon sends the decision to the participant and deletes the row on success.
 */
extern void dblink_2pc_daemon_recovery_with_thread (THREAD_ENTRY * thread_p);

#endif /* CCI_XA */

#endif /* _DBLINK_2PC_DAEMON_H_ */
