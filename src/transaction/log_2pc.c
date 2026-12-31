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
 * log_2pc.c -
 */

#ident "$Id$"

#include "log_2pc.h"

#include "config.h"
#if defined(SERVER_MODE)
#include "connection_error.h"
#endif /* SERVER_MODE */
#include "error_manager.h"
#include "dblink_scan.h"
#include "dblink_2pc.h"
#ifdef CCI_XA
#include "dblink_2pc_daemon.h"
#include "dblink_global_tran_catalog.h"
#endif
#include "lock_manager.h"
#include "log_append.hpp"
#include "log_comm.h"
#include "log_impl.h"
#include "log_lsa.hpp"
#include "log_reader.hpp"
#include "log_manager.h"
#if defined (SERVER_MODE)
#include "server_support.h"
#endif /* SERVER_MODE */
#include "memory_alloc.h"
#include "object_representation.h"
#include "page_buffer.h"
#include "scope_exit.hpp"
#include "slotted_page.h"
#include "storage_common.h"
#include "system_parameter.h"
#include "fault_injection.h"
#include "xserver_interface.h"

#if !defined(WINDOWS)
#include "tcp.h"		/* for css_gethostid */
#else /* !WINDOWS */
#include "wintcp.h"
#include "porting.h"
#endif /* !WINDOWS */

#include <stddef.h>
#include <string.h>
#include <limits.h>
#include <assert.h>

/* The following two are for getpid */
#include <sys/types.h>
#include <pthread.h>
/* XID, which the CAS stores as the global transaction information (src/broker/xa.h includes the same) */
#include "xa_xid.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if !defined(SERVER_MODE)
#define	CSS_ENABLE_INTERRUPTS
#endif /* !SERVER_MODE */

/* Entries replayed per batch from the prepare record's lock array, bounding the working buffer no matter how many
 * locks the transaction held. */
#define LOG_2PC_LOCK_CHUNK 512

/* Guards the gtrinfo and coord pointers of every tdes against being freed while tranlist --global copies them from
 * another thread. Taken last (it is a leaf): nothing else is acquired while it is held. */
static pthread_mutex_t log_2pc_Gtrinfo_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Variables */
struct log_2pc_global_data
{
  int (*get_participants) (THREAD_ENTRY * thread_p, int *particp_id_length, void **block_particps_ids);
  int (*lookup_participant) (void *particp_id, int num_particps, void *block_particps_ids);
  void (*dump_participants) (FILE * fp, int block_length, void *block_particps_id);
    bool (*send_prepare) (THREAD_ENTRY * thread_p, int gtrid, int num_particps, void *block_particps_ids,
			  bool one_phase_allowed);
  void (*send_commit) (THREAD_ENTRY * thread_p, int gtrid, int num_particps, bool is_commit, void *block_particps_ids);
  void (*send_abort) (THREAD_ENTRY * thread_p, int gtrid, int num_particps, bool is_abort, void *block_particps_ids);
};

#ifdef CCI_XA
struct log_2pc_global_data log_2pc_Userfun =
  { dblink_2pc_get_participants, NULL, dblink_2pc_dump_participants, dblink_2pc_send_prepare,
  dblink_2pc_end_tran,
  dblink_2pc_end_tran
};
#else
struct log_2pc_global_data log_2pc_Userfun = { NULL, NULL, NULL, NULL, NULL, NULL };
#endif

static void log_2pc_restore_mvccid_from_locks (log_tdes * tdes, const LK_ACQUIRED_LOCKS * acq_locks);
static void log_2pc_set_xa_gtrid (LOG_TDES * tdes);
static bool log_2pc_is_same_global_tran (const LOG_TDES * tdes1, const LOG_TDES * tdes2);
static LOG_2PC_PREPARED_SLOT_KIND log_2pc_get_prepared_slot (const LOG_TDES * tdes);
static int log_2pc_reserve_prepared_slot (THREAD_ENTRY * thread_p, LOG_TDES * tdes, int gtrid);
static void log_2pc_release_prepared_slot (THREAD_ENTRY * thread_p, LOG_TDES * tdes);
static int log_2pc_reacquire_lock_chunk (THREAD_ENTRY * thread_p, log_tdes * tdes, LK_ACQ_LOCK * locks,
					 unsigned int nlocks);
static int log_2pc_get_num_participants (int *partid_len, void **block_particps_ids);
static int log_2pc_make_global_tran_id (TRANID tranid);
static bool log_2pc_check_duplicate_global_tran_id (int gtrid);
#ifdef CCI_XA
static void log_2pc_dblink_deliver_decision (THREAD_ENTRY * thread_p, LOG_TDES * tdes, int gtrid, bool decision,
					     int num_particps, DBLINK_CONN_INFO * participants);
#endif
static int log_2pc_commit_first_phase (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_2PC_EXECUTE execute_2pc_type,
				       bool * decision, TRAN_STATE * state);
static TRAN_STATE log_2pc_commit_second_phase (THREAD_ENTRY * thread_p, LOG_TDES * tdes, bool * decision);
static void log_2pc_append_start (THREAD_ENTRY * thread_p, LOG_TDES * tdes);
static void log_2pc_append_decision (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_RECTYPE decsion);
static int log_2pc_log_saved_spaces (THREAD_ENTRY * thread_p, LOG_TDES * tdes);
static LOG_TDES *log_2pc_find_tran_descriptor (int gtrid);
static int log_2pc_attach_client (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_TDES * client_tdes);
static void log_2pc_recovery_prepare (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_LSA * log_lsa,
				      LOG_PAGE * log_page_p);
static int log_2pc_recovery_start (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_LSA * log_lsa, LOG_PAGE * log_page_p,
				   int *ack_list, int *ack_count);
static int *log_2pc_expand_ack_list (THREAD_ENTRY * thread_p, int *ack_list, int *ack_count, int *size_ack_list);
static void log_2pc_recovery_recv_ack (THREAD_ENTRY * thread_p, LOG_LSA * log_lsa, LOG_PAGE * log_page_p, int *ack_list,
				       int *ack_count);
static int log_2pc_recovery_analysis_record (THREAD_ENTRY * thread_p, LOG_RECTYPE record_type, LOG_TDES * tdes,
					     LOG_LSA * log_lsa, LOG_PAGE * log_page_p, int **ack_list, int *ack_count,
					     int *size_ack_list, bool * search_2pc_prepare, bool * search_2pc_start);
static void log_2pc_recovery_collecting_participant_votes (THREAD_ENTRY * thread_p, LOG_TDES * tdes);
static void log_2pc_recovery_abort_decision (THREAD_ENTRY * thread_p, LOG_TDES * tdes);
static void log_2pc_recovery_commit_decision (THREAD_ENTRY * thread_p, LOG_TDES * tdes);
static void log_2pc_recovery_committed_informing_participants (THREAD_ENTRY * thread_p, LOG_TDES * tdes);
static void log_2pc_recovery_aborted_informing_participants (THREAD_ENTRY * thread_p, LOG_TDES * tdes);

/*
 *     FUNCTIONS RELATED TO COMMUNICATION BETWEEN THIS MODULE AND YOUR
 *      APPLICATION (I.E, BETWEEN COORDINATOR AND PARTICIPANTS OR VICE VERSA)
 */

/*
 * log_2pc_find_particps - Find all participants
 *
 * return:  number of participants
 *
 *   partid_len(in): Length of each participant (Set as a side effect)
 *   block_particps_ids(in): An array of participant ids where each participant id
 *                        is of length "partid_len" (Set as a side effect)
 *
 * NOTE:Find the participants of the current transaction. If the
 *              the transaction was not distributed one, the number of
 *              participants is set to zero.
 */
static int
log_2pc_get_num_participants (int *partid_len, void **block_particps_ids)
{
  int num_particps;
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();

  if (log_2pc_Userfun.get_participants == NULL)
    {
      partid_len = 0;
      block_particps_ids = NULL;
      return 0;
    }

  num_particps = (*log_2pc_Userfun.get_participants) (thread_p, partid_len, block_particps_ids);

  return num_particps;
}

/*
 * log_2pc_dump_participants - Dump all participants
 *
 * return: nothing..
 *
 *   block_length(in): Length of each participant.
 *   block_particps_ids(in): An array of particpant ids. The length of each
 *                        element should be known by the callee.
 *
 * Note:Print all participants in a readable form. The particpant
 *              length is used to find out the number of participants.
 */
void
log_2pc_dump_participants (FILE * fp, int block_length, void *block_particps_ids)
{
  (*log_2pc_Userfun.dump_participants) (fp, block_length, block_particps_ids);

  return;
}

/*
 * log_2pc_send_prepare - SEND A PREPARE MESSAGE TO PARTICIPANTS
 *
 * return:
 *
 *   gtrid(in): Global/distributed transaction identifier
 *   num_particps(in): Number of participants at block_particps_ids
 *   block_particps_ids(in): An array of particpant ids. The length of each
 *                        element should be known by the callee.
 *
 * NOTE: Send a prepare to commit message to all participants, then
 *              collects the votes and retruns true if all participants are
 *              willing to commit, otherwise, false is returned.
 *
 *              Currently, our communication subsystem does not provide an
 *              asynchronous capabilities for multicasting. Once this is
 *              provided, the jobs of this function will change. For example,
 *              the collecting of votes will be done through interrupts, and
 *              so on.
 */
bool
log_2pc_send_prepare (THREAD_ENTRY * thread_p, int gtrid, int num_particps, void *block_particps_ids,
		      bool one_phase_allowed)
{
  return (*log_2pc_Userfun.send_prepare) (thread_p, gtrid, num_particps, block_particps_ids, one_phase_allowed);
}

/*
 * log_2pc_send_commit_decision - SEND A COMMIT TO PARTICIPANTS
 *
 * return:
 *
 *   gtrid(in): Global/distributed transaction identifier
 *   num_particps(in): Number of participants at block_particps_ids
 *   particps_indices(in): Participant indices
 *   block_particps_ids(in): An array of particpant ids. The length of each
 *                        element should be known by the callee.
 *
 * NOTE:Send the commit decision to participants which have not
 *              received the commit decision. This is found by looking to the
 *              particps_indices array. If the ith element of the array is 0,
 *              the ith participant needs to be informed, otherwise, it does
 *              not have to. The particps_indices cannot be NULL. When a
 *              participant acknowledge for receiving the decisions, the
 *              function log_2pc_append_recv_ack must be called indicating the index
 *              number.
 *
 *              Currently, our communication subsystem does not provide an
 *              asynchronous capabilities for multicasting. Once this is
 *              provided, the jobs of this function will change. For example,
 *              the collecting of votes will be done through interrupts, and
 *              so on.
 */
void
log_2pc_send_commit_decision (THREAD_ENTRY * thread_p, int gtrid, int num_particps, void *block_particps_ids)
{
  (*log_2pc_Userfun.send_commit) (thread_p, gtrid, num_particps, true /* commit */ , block_particps_ids);

  return;
}

/*
 * log_2pc_send_abort_decision - SEND AN ABORT TO PARTICIPANTS
 *
 * return:
 *
 *   gtrid(in): Global/distributed transaction identifier
 *   num_particps(in): Number of participants at block_particps_ids
 *   particps_indices(in):  Participant indices
 *   block_particps_ids(in): An array of particpant ids. The length of each
 *                        element should be known by the callee.
 *   collect(in): Wheater or not acks should be collected
 *
 * NOTE:Send the abort decision to participants which have not received
 *              the abort decision and that they were willing to commit. This
 *              is found by looking to the particps_indices array. If the ith
 *              element of the array is 0, the ith participant needs to be
 *              informed, otherwise, it does not have to. If the
 *              particps_indices is NULL, we must sent to all participants.
 *              If collect ack is used to indicate to participants if an ack
 *              is needed. An acks is not needed if the abort was decided
 *              before entering 2PC. When collect is true and when a
 *              participant acknowledge for receiving the decisonis received,
 *              the function log_2pc_append_recv_ack must be called indicating the
 *              index number.
 *
 *              Currently, our communication subsystem does not provide an
 *              asynchronous capabilities for multicasting. Once this is
 *              provided, the jobs of this function will change. For example,
 *              the collecting of votes will be done through interrupts, and
 *              so on.
 */
void
log_2pc_send_abort_decision (THREAD_ENTRY * thread_p, int gtrid, int num_particps, void *block_particps_ids)
{
  (*log_2pc_Userfun.send_abort) (thread_p, gtrid, num_particps, false /* abort */ , block_particps_ids);

  return;
}

/*
 *
 *       	      THE REST OF SUPPORTING 2PC FUNCTIONS
 *
 */

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * log_get_global_tran_id - FIND CURRENT GLOBAL TRANID
 *
 * return: gtrid
 *
 * NOTE:Find current gloabl transaction identifier.
 */
int
log_get_global_tran_id (THREAD_ENTRY * thread_p)
{
  int tran_index;
  LOG_TDES *tdes;		/* Transaction descriptor */
  int gtrid = LOG_2PC_NULL_GTRID;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  TR_TABLE_CS_ENTER (thread_p);

  tdes = LOG_FIND_TDES (tran_index);
  if (tdes != NULL)
    {
      if (tdes->gtrid == LOG_2PC_NULL_GTRID && log_2pc_is_tran_distributed (tdes) == true)
	{
	  tdes->gtrid = log_2pc_make_global_tran_id (tdes->trid);
	}

      gtrid = tdes->gtrid;
    }

  TR_TABLE_CS_EXIT (thread_p);

  return gtrid;
}
#endif

/*
 * log_2pc_make_global_tran_id - Make a global transaction identifier for
 *                       2pc purposes
 *
 * return:
 *
 *   tranid(in): Transaction identifier
 *
 * NOTE:Build a global transaction identifier based on the host
 *              identifier, the process identifier and the transaction
 *              identifier.
 */
static int
log_2pc_make_global_tran_id (TRANID tranid)
{
  unsigned char *ptr;
  unsigned int hash;
  unsigned int value;
  unsigned int unsig_gtrid;
  int gtrid;
  unsigned int i;

  unsig_gtrid = 0;

  /* HASH THE HOST IDENTIFIER INTO ONE BYTE */
  value = css_gethostid ();
  hash = 0;
  ptr = (unsigned char *) &value;
  for (i = 0; i < sizeof (value); i++)
    {
      hash = (hash << 5) - hash + *ptr++;
    }
  /* Don't use more than one byte */
  /* set the MSB to zero */
  unsig_gtrid = unsig_gtrid + ((hash % UCHAR_MAX) & 0x7F);

  /* HASH THE PROCESS IDENTIFIER INTO ONE BYTE */
  value = (unsigned int) getpid ();
  hash = 0;
  ptr = (unsigned char *) &value;
  for (i = 0; i < sizeof (value); i++)
    {
      hash = (hash << 5) - hash + *ptr++;
    }
  /* Don't use more than one byte */
  unsig_gtrid = (unsig_gtrid << 8) + (hash % UCHAR_MAX);


  /* FOLD the TRANSACTION IDENTIFIER INTO TWO */
  unsigned short ushort_one;
  unsigned short ushort_two;
  memcpy (&ushort_one, &tranid, sizeof (unsigned short));
  memcpy (&ushort_two, (char *) (&tranid) + sizeof (unsigned short), sizeof (unsigned short));
  hash = ushort_one;
  hash = (hash << 5) - hash + ushort_two;

  /* Don't use more than two byte */
  unsig_gtrid = (unsig_gtrid << 16) + (hash % SHRT_MAX);


  /*
   * Make sure that another 2PC transaction does not have this identifier.
   * If there is one, subtract one and check again. Note that the identifier
   * may be duplicated in a remote site, we do not have control about this.
   */

  gtrid = (int) unsig_gtrid;

  value = 1;
  if (gtrid == LOG_2PC_NULL_GTRID)
    {
      gtrid--;
    }

  while (log_2pc_check_duplicate_global_tran_id (gtrid))
    {
      gtrid--;

      if (gtrid == LOG_2PC_NULL_GTRID)
	{
	  gtrid--;
	}
    }

  return (int) gtrid;
}

/*
 * log_2pc_check_duplicate_global_tran_id
 *
 * return:
 *
 *   gtrid(in): Global transaction identifier
 *
 * Note:
 */
static bool
log_2pc_check_duplicate_global_tran_id (int gtrid)
{
  LOG_TDES *tdes;		/* Transaction descriptor */
  int i;

  for (i = 0; i < log_Gl.trantable.num_total_indices; i++)
    {
      if (i != LOG_SYSTEM_TRAN_INDEX)
	{
	  tdes = LOG_FIND_TDES (i);
	  if (tdes != NULL && tdes->trid != NULL_TRANID && tdes->gtrid != LOG_2PC_NULL_GTRID && gtrid == tdes->gtrid)
	    {
	      return true;
	    }
	}
    }

  return false;
}

#ifdef CCI_XA
/*
 * log_2pc_dblink_deliver_decision - hand the decision of a global transaction to the 2PC daemon, one entry per
 *				     participant, and wait until it is delivered
 *
 * return: nothing; a decision not delivered stays in _db_global_tran for the daemon (or the next restart) to retry
 *
 *   tdes(in): transaction that decided; already committed or aborted locally
 *   gtrid(in): global transaction id the participants were prepared with
 *   decision(in): true to commit
 *   num_particps(in): number of participants
 *   participants(in): the participants
 *
 * Note: the caller has already made the decision durable: a committed local transaction whose 'C' rows are on disk,
 *	 or 'P' rows that recovery turns into an abort.
 */
static void
log_2pc_dblink_deliver_decision (THREAD_ENTRY * thread_p, LOG_TDES * tdes, int gtrid, bool decision,
				 int num_particps, DBLINK_CONN_INFO * participants)
{
  int i;
  char new_state = decision ? DBLINK_2PC_STATE_COMMIT : DBLINK_2PC_STATE_ABORT;
#ifdef SERVER_MODE
  DBLINK_2PC_COMPLETION *completion = NULL;
  int wait_msec;
#else
  int error;
#endif

#ifdef SERVER_MODE
  /* Wait, further down, until the daemon has delivered these decisions, so that the remote
   * changes are already visible when this statement's response reaches the client.  A NULL
   * completion simply means we do not wait - the daemon still delivers, as it does today. */
  completion = dblink_2pc_completion_create (num_particps);
#endif
  /* Enqueue one entry per participant for daemon (only failed participants are retried).
   * Participants settled with a plain end-tran have no XA branch to deliver a decision
   * to (log_2pc_commit_first_phase () already removed their _db_global_tran rows) - skip them. */
  for (i = 0; i < num_particps; i++)
    {
      if (participants[i].xa_unsupported)
	{
#ifdef SERVER_MODE
	  /* No XA decision is coming for it, so nothing else would settle its share
	   * of the wait below. */
	  dblink_2pc_completion_ref (completion);
	  dblink_2pc_completion_settle (completion);
#endif
	  continue;
	}
#ifdef SERVER_MODE
      dblink_2pc_completion_ref (completion);
      if (dblink_2pc_daemon_enqueue (gtrid, new_state, &participants[i], completion) != NO_ERROR)
	{
	  /* Not queued, so nothing will ever settle this entry: release it here instead of
	   * letting the wait below sit out its whole bound on a decision that is not coming. */
	  dblink_2pc_completion_settle (completion);
	}
#else
      /* SA mode: no daemon/queue; run send decision and _db_global_tran delete in a system transaction */
      log_sysop_start (thread_p);
      error = dblink_2pc_send_decision_one_participant (gtrid, &participants[i], decision, NULL, 0);
      if (error == NO_ERROR)
	{
	  int del_err = dblink_global_tran_delete_row (thread_p, &participants[i].global_tran_oid, gtrid,
						       participants[i].conn_handle);
	  if (del_err == NO_ERROR)
	    {
	      log_sysop_commit (thread_p);
	    }
	  else
	    {
	      log_sysop_abort (thread_p);
	    }
	}
      else
	{
	  log_sysop_abort (thread_p);
	}
#endif
    }

#ifdef SERVER_MODE
  /* Wait once here rather than inside the loop above: every entry reaches the queue first, so the
   * decisions go out at the same time, each from a worker of its own (dblink_2pc_daemon.c).
   *
   * The spot is deliberate.  log_commit_local() has already released the local locks, and waiting
   * touches no data, so no MVCCID is acquired - which is what keeps the invariant checked in
   * logtb_clear_tdes() intact (see the log_complete() of the caller).
   *
   * Extend the wait when the client said it is willing to wait longer than the built-in bound, but
   * never shorten it below that bound.  The deadline carried here is not this commit's own budget:
   * an explicit COMMIT arrives as its own request with no timeout, so what is left belongs to an
   * earlier statement and may be short or already gone.  Shortening on that basis would hand the
   * visibility gap back to exactly the sessions that set a tight timeout, while extending on it
   * only costs a longer hold in a situation where delivery is already stuck. */
  wait_msec = DBLINK_2PC_DECISION_WAIT_MSEC;
  if (tdes->last_query_deadline > 0)
    {
      INT64 remaining = tdes->last_query_deadline - log_get_clock_msec ();

      if (remaining > wait_msec)
	{
	  wait_msec = (remaining > INT_MAX) ? INT_MAX : (int) remaining;
	}
    }

  (void) dblink_2pc_completion_wait_and_release (completion, wait_msec);
  completion = NULL;
#endif
}
#endif /* CCI_XA */

#ifdef CCI_XA
/*
 * log_2pc_dblink_abort_after_prepare - abort a transaction whose first phase failed after its XA prepares went out
 *
 * return: state of the transaction after the local abort
 *
 *   tdes(in/out): the coordinator transaction
 *   participants(in): its participants
 *
 * NOTE: Some participants may have prepared, and only the decision delivered to them ends their branches: their
 *       rows of _db_global_tran are on disk at 'P' (the local abort undoes an update of this transaction), which
 *       only a restart of this server would read. An interrupt (cubrid killtran, the client's cancel) gets here
 *       too, by failing the page fix of the update of the rows. Hand the abort to the 2PC daemon now, as the
 *       ordinary abort does, so that the participants do not stay in doubt, holding their locks, until a restart.
 */
static TRAN_STATE
log_2pc_dblink_abort_after_prepare (THREAD_ENTRY * thread_p, LOG_TDES * tdes, DBLINK_CONN_INFO * participants)
{
  TRAN_STATE state = log_abort_local (thread_p, tdes, false);

  log_2pc_dblink_deliver_decision (thread_p, tdes, tdes->gtrid, false, tdes->coord->num_particps, participants);

  return state;
}

/*
 * log_2pc_dblink_end_after_prepare - end a transaction whose first phase failed after its XA prepares went out
 *
 * return: nothing
 *
 *   tdes(in/out): the coordinator transaction
 *   participants(in): its participants
 *   decision(out): false
 *   state(out): state of the transaction after it ended
 *
 * NOTE: log_2pc_dblink_abort_after_prepare () only aborts locally and hands the abort to the daemon. The transaction
 *       must also end here, as the abort of the first phase does: the caller of a PREPARE TO COMMIT goes on with a
 *       true decision to write the prepare record, and a COMMIT leaves the descriptor ABORTED for the next statement.
 */
static void
log_2pc_dblink_end_after_prepare (THREAD_ENTRY * thread_p, LOG_TDES * tdes, DBLINK_CONN_INFO * participants,
				  bool * decision, TRAN_STATE * state)
{
  (void) log_2pc_dblink_abort_after_prepare (thread_p, tdes, participants);
  *decision = false;
  *state = log_complete (thread_p, tdes, LOG_ABORT, LOG_NEED_NEWTRID, LOG_NEED_TO_WRITE_EOT_LOG);
}
#endif /* CCI_XA */

/*
 * log_2pc_commit_first_phase
 *
 * return:
 *
 *   tdes(in):
 *
 * Note:
 */
static int
log_2pc_commit_first_phase (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_2PC_EXECUTE execute_2pc_type, bool * decision,
			    TRAN_STATE * state)
{
#ifdef CCI_XA
  if (tdes->coord == NULL)
    {
      assert (tdes->coord != NULL);
      return ER_FAILED;
    }

  int i, error;
  DBLINK_CONN_INFO *participants = (DBLINK_CONN_INFO *) tdes->coord->block_particps_ids;
  TRAN_STATE expected_state;
  LOG_RECTYPE complete_type;
  char new_state;
  bool has_xa_unsupported = false;
  bool is_committed_outside_xa = false;
  bool save_check_interrupt = true;
#endif

  /* Start the first phase of 2PC. Prepare to commit or voting phase */
  if (tdes->state == TRAN_ACTIVE)
    {
      /*
       * Start prepare to commit at coordinator site
       * Note: that the transient classnames table entries should have
       * already been taken care of.
       */

      /*
       * Release share locks types and record that the 2PC has started.
       * NOTE: that log_2pc_append_start flushes the log and change the state
       *       of the transaction 2PC collecting votes
       */

      /*
       * Start the 2PC for this coordinator
       * NOTE: When CCI_XA is enabled, _db_global_tran handles recovery instead of LOG_2PC_START log.
       */
#ifndef CCI_XA
      log_2pc_append_start (thread_p, tdes);
#endif

      if (execute_2pc_type == LOG_2PC_EXECUTE_FULL)
	{
	  /*
	   * This is the coordinatoor root
	   */
	  lock_unlock_all_shared_get_all_exclusive (thread_p, NULL);
	}

#ifdef LOG_2PC_ACK_RECV_REQUIRED
      tdes->coord->ack_received = (bool *) calloc (i);
      if (tdes->coord->ack_received == NULL)
	{
	  /* Out of memory */
	  logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_commit");
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
#endif

#ifdef CCI_XA
      /* P1: Crash before (1) _db_global_tran INSERT - recovery: participant self rollback */
      FI_TEST (thread_p, FI_TEST_DBLINK_2PC_CRASH_BEFORE_1, 0);
      /* Persist participant rows to _db_global_tran (state 'P') before prepare, using server transaction */
      log_sysop_start (thread_p);
      for (i = 0; i < tdes->coord->num_particps; i++)
	{
	  error = dblink_global_tran_insert_row (thread_p, tdes->gtrid, participants[i].conn_handle,
						 participants[i].conn_url, participants[i].user_name,
						 participants[i].password, DBLINK_2PC_STATE_PREPARE,
						 &participants[i].global_tran_oid);
	  if (error != NO_ERROR)
	    {
	      log_sysop_abort (thread_p);
	      *state = tdes->state;
	      return error;
	    }
	}
      log_sysop_commit (thread_p);
      /* Recovery aborts a participant this coordinator prepared only through its 'P' row, so the rows must be on
       * disk before the first XA prepare goes out.  The sysop commit above only appends its log record: a crash
       * right after the prepare would lose the rows and leave the prepared participants in doubt, holding their
       * locks.  Flush up to that record regardless of async_commit. */
      logpb_flush_log_for_wal (thread_p, &tdes->tail_lsa);
      /* P2: Crash after (1) before (2) SEND XA PREPARE - recovery: daemon ABORT then DELETE */
      FI_TEST (thread_p, FI_TEST_DBLINK_2PC_CRASH_BETWEEN_1_2, 0);
#endif

      /* A participant without XA prepare may be committed as the last one only when this server decides the outcome
       * now; a PREPARE leaves it to an outside coordinator, and its rollback could not reach such a participant. */
      *decision =
	log_2pc_send_prepare (thread_p, tdes->gtrid, tdes->coord->num_particps, tdes->coord->block_particps_ids,
			      execute_2pc_type == LOG_2PC_EXECUTE_FULL);

#ifdef CCI_XA
      /* A participant without XA prepare has been committed already: from here an interrupt or a kill, which may have
       * come while its answer was waited for, must not turn the commit into an abort. With none, it still does. */
      for (i = 0; *decision && !is_committed_outside_xa && i < tdes->coord->num_particps; i++)
	{
	  is_committed_outside_xa = participants[i].xa_unsupported;
	}
      if (is_committed_outside_xa)
	{
	  save_check_interrupt = logtb_set_check_interrupt (thread_p, false);
	}
      // *INDENT-OFF*
      scope_exit restore_check_interrupt ([thread_p, save_check_interrupt, is_committed_outside_xa] ()
      {
	if (is_committed_outside_xa)
	  {
	    (void) logtb_set_check_interrupt (thread_p, save_check_interrupt);
	  }
      });
      // *INDENT-ON*

      new_state = (*decision) ? DBLINK_2PC_STATE_COMMIT : DBLINK_2PC_STATE_ABORT;
      /* P3: Crash after (2) before (4) UPDATE state - recovery: daemon ABORT then DELETE */
      FI_TEST (thread_p, FI_TEST_DBLINK_2PC_CRASH_BETWEEN_2_4, 0);

      /* Remove the rows of participants settled with a plain end-tran during send_prepare
       * (committed on success, rolled back on abort).  No XA-prepared branch exists on
       * them, so a leftover row would only make recovery deliver an undeliverable XA
       * decision.  A system operation makes the removal permanent regardless of the local
       * commit/abort outcome, mirroring the sysop used for the 'P' inserts above.
       * More than one participant can be marked here, because this loop runs even when
       * send_prepare refused the transaction: it refuses only after marking every
       * XA-incapable participant it found.  Clear all of them, not just the first.
       * has_xa_unsupported keeps that single sysop no matter how many are marked; a
       * transaction with none never reaches the body, so it pays nothing. */
      for (i = 0; i < tdes->coord->num_particps; i++)
	{
	  if (!participants[i].xa_unsupported)
	    {
	      continue;
	    }
	  if (!has_xa_unsupported)
	    {
	      log_sysop_start (thread_p);
	      has_xa_unsupported = true;
	    }
	  error = dblink_global_tran_delete_row (thread_p, &participants[i].global_tran_oid, tdes->gtrid,
						 participants[i].conn_handle);
	  if (error != NO_ERROR)
	    {
	      log_sysop_abort (thread_p);
	      log_2pc_dblink_end_after_prepare (thread_p, tdes, participants, decision, state);
	      return error;
	    }
	}
      if (has_xa_unsupported)
	{
	  log_sysop_commit (thread_p);
	}

      /* Update _db_global_tran state based on decision */
      for (i = 0; i < tdes->coord->num_particps; i++)
	{
	  if (participants[i].xa_unsupported)
	    {
	      continue;
	    }
	  error = dblink_global_tran_update_state (thread_p, &participants[i].global_tran_oid, tdes->gtrid,
						   participants[i].conn_handle, new_state);
	  if (error != NO_ERROR)
	    {
	      log_2pc_dblink_end_after_prepare (thread_p, tdes, participants, decision, state);
	      return error;
	    }
	}

      if (execute_2pc_type == LOG_2PC_EXECUTE_PREPARE && *decision)
	{
	  /* Every participant is prepared, and the transaction goes on to prepare itself for the outside coordinator
	   * (log_2pc_prepare_global_tran ()). The decision is that coordinator's to take: neither commit locally nor
	   * tell the participants anything yet. The rows now read 'C' only inside this transaction, so they turn
	   * into a commit for recovery exactly when the transaction commits; until then a crash leaves the
	   * transaction in doubt and its rows alone (dblink_2pc_recovery_callback ()), and a rollback undoes the
	   * update back to the 'P' that recovery turns into an abort. The commit or rollback hands the decision to
	   * the participants (log_2pc_dblink_end_prepared ()). */
	  *state = tdes->state;
	  return NO_ERROR;
	}

      /* Perform local commit/abort after updating _db_global_tran; on failure return error, catalog update is aborted (will be rolled back) */
      if (*decision)
	{
	  complete_type = LOG_COMMIT;
	  expected_state = TRAN_UNACTIVE_COMMITTED;
	  *state = log_commit_local (thread_p, tdes, false, true);
	  if (*state != TRAN_UNACTIVE_COMMITTED)
	    {
	      return ER_FAILED;
	    }
	  /* The daemon delivers COMMIT as soon as it is queued below.  With async_commit the commit log may not be on
	   * disk yet, and a crash then rolls this transaction back - the 'C' rows with it - while the participants
	   * have committed.  Flush up to the commit log first; with a synchronous commit it is already there.  An
	   * abort needs no flush: recovery aborts the transaction anyway. */
	  logpb_flush_log_for_wal (thread_p, &tdes->tail_lsa);
	}
      else
	{
	  complete_type = LOG_ABORT;
	  expected_state = TRAN_UNACTIVE_ABORTED;
	  *state = log_abort_local (thread_p, tdes, false);
	  if (*state != TRAN_UNACTIVE_ABORTED)
	    {
	      return ER_FAILED;
	    }
	}

      /* P4: Crash after (4),(3) before (5) enqueue and wait - recovery: daemon sends decision then DELETE */
      FI_TEST (thread_p, FI_TEST_DBLINK_2PC_CRASH_BETWEEN_4_6, 0);
      log_2pc_dblink_deliver_decision (thread_p, tdes, tdes->gtrid, *decision, tdes->coord->num_particps, participants);

      *state =
	log_complete (thread_p, tdes, complete_type, LOG_NEED_NEWTRID,
		      (*decision) ? LOG_ALREADY_WROTE_EOT_LOG : LOG_NEED_TO_WRITE_EOT_LOG);

      if (*state != expected_state)
	{
	  return ER_FAILED;
	}
#endif
    }
  else
    {
      /*
       * We are not in the right mode for the prepare to commit phase
       */
      *decision = false;

      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * log_2pc_commit_second_phase
 *
 * return:
 *
 *   tdes(in):
 *
 * Note:
 */
static TRAN_STATE
log_2pc_commit_second_phase (THREAD_ENTRY * thread_p, LOG_TDES * tdes, bool * decision)
{
  TRAN_STATE state;

  if (*decision == true)
    {
      /*
       * DECISION is COMMIT
       * The coordinator and all participants of distributed transaction
       * have agreed to commit the transaction. The commit decision is
       * forced to the log to find out the decision in the case of a crash.
       */

      log_2pc_append_decision (thread_p, tdes, LOG_2PC_COMMIT_DECISION);

      /*
       * The transaction has been declared as 2PC commit. We could execute the
       * LOCAL COMMIT AND THE REMOTE COMMITS IN PARALLEL, however our
       * communication subsystem does not support asynchronous communication
       * types. The commitment of the participants is done after the local
       * commitment is completed.
       */

      /* Save the state.. so it can be reverted to the 2pc state .. */
      state = tdes->state;
      /* 2PC protocol does not support RETAIN LOCK */
      (void) log_commit_local (thread_p, tdes, false, false);

      tdes->state = state;	/* Revert to 2PC state... */
      /*
       * If the following function fails, the transaction will be dangling
       * and we need to retry sending the decision at another point.
       * We have already decided and log the decision in the log file.
       */
      (void) log_2pc_send_commit_decision (thread_p, tdes->gtrid, tdes->coord->num_particps,
					   tdes->coord->block_particps_ids);
      /* Check if all the acknowledgments have been received */
      state = log_complete_for_2pc (thread_p, tdes, LOG_COMMIT, LOG_NEED_NEWTRID);
    }
  else
    {
      /*
       * DECISION is ABORT
       * The coordinator and/or some of the participants of distributed
       * transaction could not agree to commit the transaction. The abort
       * decision is logged. We do not need to forced since the default is
       * abort. It does not matter whether this is a root coordinator or not
       * the current site has decide to abort.
       */

      /*
       * If the transaction is active and there are not acknowledgments
       * needed, the abort for the distributed transaction was decided
       * without using the 2PC
       */
#ifdef LOG_2PC_ACK_RECV_REQUIRED
      if (tdes->state != TRAN_ACTIVE || tdes->coord->ack_received != NULL)
#endif
	{
	  log_2pc_append_decision (thread_p, tdes, LOG_2PC_ABORT_DECISION);
	}
      /*
       * The transaction has been declared as 2PC abort. We could execute the
       * LOCAL ABORT AND THE REMOTE ABORTS IN PARALLEL, however our
       * communication subsystem does not support asynchronous communication
       * types. The abort of the participants is done after the local abort
       * is completed.
       */

      /* Save the state.. so it can be reverted to the 2pc state .. */
      state = tdes->state;
      /* 2PC protocol does not support RETAIN LOCK */
      (void) log_abort_local (thread_p, tdes, false);

      if (tdes->state == TRAN_UNACTIVE_ABORTED)
	{
	  tdes->state = state;	/* Revert to 2PC state... */
	}
      /*
       * Execute the abort at participants sites at this time.
       */
#ifdef LOG_2PC_ACK_RECV_REQUIRED
      if (tdes->coord->ack_received)
	{
	  /*
	   * Current site was also a coordinator site (of course not the root
	   * coordinator). Thus, we need to collect acknowledgments.
	   *
	   * If the following function fails, the transaction will be dangling
	   * and we need to retry sending the decision at another point.
	   * We have already decided and log the decision in the log file.
	   */
	  /* _db_global_tran update and enqueue already done in first_phase */
	  (void) log_2pc_send_abort_decision (thread_p, tdes->gtrid, tdes->coord->num_particps,
					      tdes->coord->block_particps_ids);
	}
      else
#endif
	{
	  /*
	   * Abort was decided without using the 2PC protocol at this site.
	   * That is, the participants are not prepare to commit). Therefore,
	   * there is no need to collect acknowledgments.
	   *
	   * If the following function fails, the transaction will be dangling
	   * and we need to retry sending the decision at another point.
	   * We have already decided and log the decision in the log file.
	   */
	  /* _db_global_tran update and enqueue already done in first_phase */
	  (void) log_2pc_send_abort_decision (thread_p, tdes->gtrid, tdes->coord->num_particps,
					      tdes->coord->block_particps_ids);
	}
      /* Check if all the acknowledgments have been received */
      state = log_complete_for_2pc (thread_p, tdes, LOG_ABORT, LOG_NEED_NEWTRID);
    }

  return state;
}

/*
 * log_2pc_commit - Follow two phase commit protocol (coordinator's algorithm)
 *
 * return: TRAN_STATE
 *
 *   tdes(in): State structure of transaction of the log record
 *   execute_2pc_type(in): Phase of two phase commit to execute
 *   decision(in/out): Wheater coordinator and its participants agree to
 *                       commit or abort the transaction
 *
 */
TRAN_STATE
log_2pc_commit (THREAD_ENTRY * thread_p, log_tdes * tdes, LOG_2PC_EXECUTE execute_2pc_type, bool * decision)
{
  TRAN_STATE state = tdes->state;

  if (tdes->gtrid == LOG_2PC_NULL_GTRID)
    {
      TR_TABLE_CS_ENTER (thread_p);
      tdes->gtrid = log_2pc_make_global_tran_id (tdes->trid);
      TR_TABLE_CS_EXIT (thread_p);
    }

  /*
   * PHASE I of 2PC: Guarantee commitment (i.e., coordinator and participants
   *                 are Voting)
   */

  /* If the transaction is ready to commit, the first phase of the 2PC has already been completed, so skip it here */

  if (execute_2pc_type == LOG_2PC_EXECUTE_FULL || execute_2pc_type == LOG_2PC_EXECUTE_PREPARE)
    {
      if (log_2pc_commit_first_phase (thread_p, tdes, execute_2pc_type, decision, &state) != NO_ERROR)
	{
	  return state;
	}
    }
  else
    {
      /*
       * We are currently not executing the first phase of 2PC. The decsion is
       * already known
       */
      if (execute_2pc_type == LOG_2PC_EXECUTE_COMMIT_DECISION)
	{
	  *decision = true;
	}
      else
	{
	  *decision = false;
	}

      state = tdes->state;
    }

#ifdef CCI_XA
  /*
   * CCI_XA: FULL/PREPARE flows are completed entirely in phase 1 via log_complete().
   * log_complete() calls logtb_get_new_tran_id() → logtb_clear_tdes() which resets
   * tdes->state to TRAN_ACTIVE for the next transaction.  The terminal state
   * (TRAN_UNACTIVE_COMMITTED or TRAN_UNACTIVE_ABORTED) is captured inside
   * log_complete() before the reset and returned via the &state out-parameter of
   * log_2pc_commit_first_phase().  Do NOT read tdes->state here; it no longer holds
   * the terminal state and would silently return TRAN_ACTIVE to the caller.
   *
   * COMMIT_DECISION/ABORT_DECISION arrive when CUBRID acts as an XA resource manager
   * (e.g. JDBC XA), not as the DBLink coordinator.  Phase 1 was never entered for
   * those types, so phase 2 must still execute.
   */
  if (execute_2pc_type == LOG_2PC_EXECUTE_COMMIT_DECISION || execute_2pc_type == LOG_2PC_EXECUTE_ABORT_DECISION)
    {
      state = log_2pc_commit_second_phase (thread_p, tdes, decision);
    }
  /* else: FULL/PREPARE — state already holds the correct terminal value from
   *       log_2pc_commit_first_phase(); leave it unchanged. */
#else
  /*
   * PHASE II of 2PC: Inform decision to participants (i.e., either commit or
   *                  abort)
   */
  if (execute_2pc_type != LOG_2PC_EXECUTE_PREPARE || *decision == false)
    {
      state = log_2pc_commit_second_phase (thread_p, tdes, decision);
    }
  else
    {
      state = tdes->state;
    }
#endif

  return state;
}

/*
 * log_set_global_tran_info - SET GLOBAL TRANSACTION INFORMATION
 *
 * return:
 *
 *   gtrid(in): global transaction identifier
 *   info(in): pointer to the user information to be set
 *   size(in): size of the user information to be set
 *
 * NOTE:Set the user information related with the global transaction.
 *              The global transaction identified by the 'gtrid' should exist
 *              and should be the value returned by 'db_2pc_start_transaction'
 *              You can use this function to set the longer format of global
 *              transaction identifier such as XID of XA interface.
 */
int
log_2pc_set_global_tran_info (THREAD_ENTRY * thread_p, int gtrid, void *info, int size)
{
  LOG_TDES *tdes;
  int i;

  if (gtrid != LOG_2PC_NULL_GTRID)
    {
      TR_TABLE_CS_ENTER (thread_p);

      for (i = 0; i < log_Gl.trantable.num_total_indices; i++)
	{
	  tdes = LOG_FIND_TDES (i);
	  if (tdes != NULL && tdes->trid != NULL_TRANID && tdes->gtrid == gtrid)
	    {
	      /* The transaction is in the middle of the 2PC protocol, we cannot set. */
	      if (LOG_ISTRAN_2PC (tdes))
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_CANNOT_SET_GTRINFO, 2, gtrid,
			  log_state_string (tdes->state));

		  TR_TABLE_CS_EXIT (thread_p);
		  return ER_LOG_CANNOT_SET_GTRINFO;
		}

	      /* Set the global transaction information. If already set, overwrite it. */
	      void *new_info = malloc (size);
	      void *old_info;

	      if (new_info == NULL)
		{
		  TR_TABLE_CS_EXIT (thread_p);
		  return ER_OUT_OF_VIRTUAL_MEMORY;
		}
	      (void) memcpy (new_info, info, size);

	      log_2pc_gtrinfo_lock ();
	      old_info = tdes->gtrinfo.info_data;
	      tdes->gtrinfo.info_data = new_info;
	      tdes->gtrinfo.info_length = size;
	      log_2pc_gtrinfo_unlock ();

	      if (old_info != NULL)
		{
		  free_and_init (old_info);
		}

	      TR_TABLE_CS_EXIT (thread_p);
	      return NO_ERROR;
	    }
	}

      TR_TABLE_CS_EXIT (thread_p);
    }

  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_UNKNOWN_GTID, 1, gtrid);
  return ER_LOG_2PC_UNKNOWN_GTID;
}

/*
 * log_get_global_tran_info - Get global transaction information
 *
 * return: NO_ERROR or error code
 *
 *   gtrid(in): global transaction identifier
 *   buffer(in): pointer to the buffer into which the user information is stored
 *   size(in): size of the buffer
 *
 * NOTE:Get the user information of the global transaction identified
 *              by the 'gtrid'.
 *              You can use this function to get the longer format of global
 *              transaction identifier such as XID of XA interface. This
 *              function is designed to use if you want to get XID after
 *              calling 'db_2pc_prepared_transactions' to support xa_recover()
 */
int
log_2pc_get_global_tran_info (THREAD_ENTRY * thread_p, int gtrid, void *buffer, int size)
{
  LOG_TDES *tdes;
  int i;

  assert (buffer != NULL);
  assert (size >= 0);

  if (gtrid != LOG_2PC_NULL_GTRID)
    {

      TR_TABLE_CS_ENTER (thread_p);

      for (i = 0; i < log_Gl.trantable.num_total_indices; i++)
	{
	  tdes = LOG_FIND_TDES (i);
	  if (tdes != NULL && tdes->trid != NULL_TRANID && tdes->gtrid == gtrid)
	    {
	      /* If the global transation information is not set (e.g. PREPARE TO COMMIT of csql), error. */
	      if (tdes->gtrinfo.info_data == NULL)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_CANNOT_GET_GTRINFO, 1, gtrid);

		  TR_TABLE_CS_EXIT (thread_p);
		  return ER_LOG_CANNOT_GET_GTRINFO;
		}

	      /* Copy the global transaction information to the buffer. */
	      if (size > tdes->gtrinfo.info_length)
		{
		  size = tdes->gtrinfo.info_length;
		}
	      (void) memcpy (buffer, tdes->gtrinfo.info_data, size);

	      TR_TABLE_CS_EXIT (thread_p);
	      return NO_ERROR;
	    }
	}

      TR_TABLE_CS_EXIT (thread_p);
    }

  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_UNKNOWN_GTID, 1, gtrid);
  return ER_LOG_2PC_UNKNOWN_GTID;
}

/*
 * log_2pc_start - START TRANSACTION AS A PART OF GLOBAL TRANSACTION
 *
 * return: return global transaction identifier
 *
 * NOTE:Make current transaction as a part of a global transaction by
 *              assigning a global transaction identifier(gtrid).
 *              It is recommended to call this function just after the end of
 *              a transaction(commit or abort) before executing other works.
 *              This function is one way of getting gtrid of the transaction.
 *              The other way is to use 'db_2pc_prepare_to_commit_transaction'
 *              The function 'db_2pc_prepare_transaction' should be used if
 *              this function is called.
 */
int
log_2pc_start (THREAD_ENTRY * thread_p)
{
  LOG_TDES *tdes;
  int tran_index;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      return LOG_2PC_NULL_GTRID;
    }

  if (!LOG_ISTRAN_ACTIVE (tdes))
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_CANNOT_START, 1, log_state_string (tdes->state));
      return LOG_2PC_NULL_GTRID;
    }

  if (tdes->gtrid == LOG_2PC_NULL_GTRID)
    {
      TR_TABLE_CS_ENTER (thread_p);
      tdes->gtrid = log_2pc_make_global_tran_id (tdes->trid);
      TR_TABLE_CS_EXIT (thread_p);
    }

  return tdes->gtrid;
}

/*
 * log_2pc_prepare - PREPARE TRANSACTION TO COMMIT
 *
 * return: TRAN_STATE
 *
 * NOTE: Prepare the current transaction for commitment in 2PC. The
 *              transaction should be made as a part of a global transaction
 *              before by 'db_2pc_start_transaction', a pair one of this
 *              function.
 *              The system promises not to unilaterally abort the transaction.
 *              After this function call, the only API functions that should
 *              be executed are 'db_commit_transaction' &
 *              'db_abort_transaction'.
 */
TRAN_STATE
log_2pc_prepare (THREAD_ENTRY * thread_p)
{
  LOG_TDES *tdes;
  int tran_index;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      return TRAN_UNACTIVE_UNKNOWN;
    }

  if (tdes->gtrid == LOG_2PC_NULL_GTRID)
    {
      /* Transaction is not started by 'log_2pc_start', cannot be prepared. */
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_NOT_STARTED, 1, tdes->trid);
      return tdes->state;
    }

  return log_2pc_prepare_global_tran (thread_p, tdes->gtrid);
}

/*
 * log_2pc_recovery_prepared - OBTAIN LIST OF PREPARED TRANSACTIONS
 *
 * return:  the number of ids copied into 'gtrids[]'
 *
 *   gtrids(in): array into which global transaction identifiers are copied
 *   size(in): size of 'gtrids[]' array
 *
 * NOTE:For restart recovery of global transactions, this function
 *              returns gtrids of transactions in prepared state, which was
 *              a part of a global transaction.
 *              If the return value is less than the 'size', there's no more
 *              transactions to recover.
 */
int
log_2pc_recovery_prepared (THREAD_ENTRY * thread_p, int gtrids[], int size)
{
  LOG_TDES *tdes;
  int i, count = 0;

  assert (size >= 0);

  TR_TABLE_CS_ENTER (thread_p);

  for (i = 0; i < log_Gl.trantable.num_total_indices; i++)
    {
      tdes = LOG_FIND_TDES (i);
      if (tdes != NULL && tdes->trid != NULL_TRANID && tdes->gtrid != LOG_2PC_NULL_GTRID
	  && LOG_ISTRAN_2PC_PREPARE (tdes))
	{
	  if (size <= count)
	    {
	      break;
	    }
	  gtrids[count++] = tdes->gtrid;
	}
    }

  TR_TABLE_CS_EXIT (thread_p);
  return count;
}

/*
 * log_2pc_find_tran_descriptor -
 *
 * return:
 *
 *   gtrid(in): global transaction identifier
 *
 * Note:
 */
static LOG_TDES *
log_2pc_find_tran_descriptor (int gtrid)
{
  LOG_TDES *tdes;
  int i;

  /*
   * Check if the client_user has a 2PC prepare index. If it does, attach
   * this index to the given user.
   */
  for (i = 0; i < log_Gl.trantable.num_total_indices; i++)
    {
      tdes = LOG_FIND_TDES (i);
      if (tdes != NULL && tdes->trid != NULL_TRANID && tdes->gtrid != LOG_2PC_NULL_GTRID
	  && LOG_ISTRAN_2PC_PREPARE (tdes) && (tdes->gtrid == gtrid))
	{
	  return tdes;
	}
    }

  return NULL;
}

/*
 * log_2pc_attach_client -
 *
 * return:
 *
 *   gtrid(in): global transaction identifier
 *
 * Note:
 */
static int
log_2pc_attach_client (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_TDES * client_tdes)
{
  /*
   * Abort the current client transaction, then attach to the desired
   * transaction.
   */
  (void) log_abort (thread_p, NULL_TRAN_INDEX);

  /*
   * Copy the contents of the 2PC transaction descriptor over the
   * client transaction index.
   */
  tdes->isloose_end = false;
  tdes->isolation = client_tdes->isolation;
  tdes->wait_msecs = client_tdes->wait_msecs;
  /* Transfer the connection-level client_id to the prepared slot so that
   * xboot_unregister_client() matches and properly releases this slot when
   * the attaching client (daemon or recovery CAS) disconnects. */
  tdes->client_id = client_tdes->client_id;

  /* Return the table entry that is not going to be used anymore */
  logtb_free_tran_index (thread_p, client_tdes->tran_index);
  logtb_exec_switch (thread_p, tdes);
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, tdes->tran_index);
#if defined (SERVER_MODE)
  /* the connection now runs under the attached index */
  if (thread_p->conn_entry != NULL)
    {
      thread_p->conn_entry->assign_tran_index (tdes->tran_index);
    }
#endif /* SERVER_MODE */

  /* Reduce the number of loose end transactions by one */
  log_Gl.trantable.num_prepared_loose_end_indices--;

  return NO_ERROR;
}

/*
 * log_2pc_attach_global_tran - Join coordinator to 2pc transaction
 *
 * return:  New transaction index..
 *
 *   gtrid(in): Global transaction identifier
 *
 * NOTE:The current client index is freed and the one with the given
 *              2PC loose end (i.e., transaction waiting for decision)
 *              transaction is returned. The old client transaction is aborted
 *              before the attachement, the old client transaction must not be
 *              in the middle of a 2PC.
 *              It is recommended to attach a client to a 2PC loose end
 *              transaction just after the client restart or after a commit
 *              or abort.
 *              The attachment is done by copying some information of the
 *              current transaction client index over the 2PC loose end index
 *              and the previous assigned client index is freed.
 *              The attachment may fail if the current client user is not the
 *              same that the original user due to recovery client issues.
 */
int
log_2pc_attach_global_tran (THREAD_ENTRY * thread_p, int gtrid)
{
  LOG_TDES *client_tdes;	/* The current (client) transaction descriptor */
  LOG_TDES *tdes;		/* Transaction descriptor */
  int tran_index;

  assert (gtrid != LOG_2PC_NULL_GTRID);

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  client_tdes = LOG_FIND_TDES (tran_index);
  if (client_tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      return NULL_TRAN_INDEX;
    }

  if (LOG_ISTRAN_2PC (client_tdes))
    {
#ifdef CCI_XA
      /*
       * The current transaction is in the middle of the 2PC protocol, we
       * don't need to attach it.
       */
      return tran_index;
#else
      /*
       * The current transaction is in the middle of the 2PC protocol, we
       * cannot attach at this moment
       */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_CANNOT_ATTACH, 2, client_tdes->trid, gtrid);
      return NULL_TRAN_INDEX;
#endif
    }

  TR_TABLE_CS_ENTER (thread_p);

#ifdef CCI_XA
  /*
   * CCI_XA: The 2PC daemon may arrive before xboot_unregister_client() has promoted
   * the participant's prepared transaction to a loose-end (i.e., before
   * net_server_conn_down() runs after the participant CAS closes its TCP socket).
   * In that window num_prepared_loose_end_indices is still 0, so the normal guard
   * would falsely return ER_LOG_2PC_UNKNOWN_GTID.  dblink_2pc_send_decision_one_participant()
   * treats that error as idempotent success (deletes the _db_global_tran row) without
   * ever committing the participant — the data is silently lost.
   *
   * Fix: skip the counter guard and search directly.  If the prepared tdes is found
   * but not yet marked as a loose-end, promote it now (incrementing the counter) so
   * that log_2pc_attach_client() can safely decrement it.  When xboot_unregister_client()
   * eventually fires for the old CAS connection it will see tdes->client_id != conn->client_id
   * (log_2pc_attach_client updates client_id to the daemon's id) and return early,
   * so the counter stays balanced.
   */
  tdes = log_2pc_find_tran_descriptor (gtrid);
  if (tdes != NULL)
    {
      /* before promoting it: a request of the client that prepared it may still run it */
      if (!logtb_exec_try_take (thread_p, tdes))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_CANNOT_ATTACH, 2, gtrid, client_tdes->trid);

	  TR_TABLE_CS_EXIT (thread_p);
	  return NULL_TRAN_INDEX;
	}
      if (!tdes->isloose_end)
	{
	  tdes->isloose_end = true;
	  log_Gl.trantable.num_prepared_loose_end_indices++;
	}

      if (log_2pc_attach_client (thread_p, tdes, client_tdes) != NO_ERROR)
	{
	  logtb_exec_untake (thread_p, tdes);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_CANNOT_ATTACH, 2, gtrid, client_tdes->trid);

	  TR_TABLE_CS_EXIT (thread_p);
	  return NULL_TRAN_INDEX;
	}

      TR_TABLE_CS_EXIT (thread_p);
      return (tdes->tran_index);
    }
#else
  if (log_Gl.trantable.num_prepared_loose_end_indices > 0)
    {
      tdes = log_2pc_find_tran_descriptor (gtrid);
      if (tdes == NULL)
	{
	  goto error;
	}
      if (!logtb_exec_try_take (thread_p, tdes))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_CANNOT_ATTACH, 2, gtrid, client_tdes->trid);

	  TR_TABLE_CS_EXIT (thread_p);
	  return NULL_TRAN_INDEX;
	}

      if (log_2pc_attach_client (thread_p, tdes, client_tdes) != NO_ERROR)
	{
	  logtb_exec_untake (thread_p, tdes);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_CANNOT_ATTACH, 2, gtrid, client_tdes->trid);

	  TR_TABLE_CS_EXIT (thread_p);
	  return NULL_TRAN_INDEX;
	}

      TR_TABLE_CS_EXIT (thread_p);
      return (tdes->tran_index);
    }
#endif

error:

  TR_TABLE_CS_EXIT (thread_p);

  /* There is no such transaction to attach to */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_UNKNOWN_GTID, 1, gtrid);
  return NULL_TRAN_INDEX;

}

/*
 * log_2pc_set_xa_gtrid - Copy the global transaction of the XA XID in the global transaction information
 *
 * return: nothing
 *
 *   tdes(in/out): Transaction descriptor of the transaction that is about to prepare; only its own thread calls this
 *
 * NOTE: The CAS of an XA branch (DBLink 2PC, CCI XA) stores the XID of the branch as its global transaction
 *       information (fn_xa_prepare ()); both include the XID of xa_xid.h.
 *       Information of another size is not an XID and gets no global transaction (xa_format_id -1).
 *       The copy lets log_2pc_reserve_prepared_slot () compare other transactions: their gtrinfo can be freed under it.
 */
static void
log_2pc_set_xa_gtrid (LOG_TDES * tdes)
{
  static_assert (LOG_2PC_XA_MAX_GTRID_SIZE == MAXGTRIDSIZE, "the copy in LOG_TDES holds the longest gtrid");
  const XID *xid;

  tdes->xa_format_id = -1;
  tdes->xa_gtrid_length = 0;

  if (tdes->gtrinfo.info_length != (int) sizeof (XID) || tdes->gtrinfo.info_data == NULL)
    {
      return;
    }

  xid = (const XID *) tdes->gtrinfo.info_data;
  if (xid->formatID == -1 || xid->gtrid_length <= 0 || xid->gtrid_length > LOG_2PC_XA_MAX_GTRID_SIZE)
    {
      return;
    }

  memcpy (tdes->xa_gtrid, xid->data, (size_t) xid->gtrid_length);
  tdes->xa_gtrid_length = (int) xid->gtrid_length;
  tdes->xa_format_id = (int) xid->formatID;
}

/*
 * log_2pc_is_same_global_tran - Do two transaction branches carry the same XA global transaction?
 *
 * return: true when both carry an XA XID with the same format and global transaction id
 *
 *   tdes1(in): Transaction descriptor of the transaction that is about to prepare
 *   tdes2(in): Transaction descriptor of another transaction; read under TR_TABLE_CS
 *
 * NOTE: Two branches of one global transaction differ only in their branch qualifier. The converse does not hold:
 *       the global transaction id of DBLink (log_2pc_make_global_tran_id ()) repeats, within one coordinator every
 *       1057 transactions and across coordinators by chance, and an XA client may reuse one. So a match is only a
 *       likely relation, and the slots it gives are limited (NUM_PREPARED_SAME_GLOBAL_TRANS).
 *       logtb_clear_tdes () clears the fields of tdes2 without TR_TABLE_CS; reading them while it does gives a wrong
 *       answer for a transaction that is ending, never a read of freed memory.
 */
static bool
log_2pc_is_same_global_tran (const LOG_TDES * tdes1, const LOG_TDES * tdes2)
{
  int length = tdes1->xa_gtrid_length;

  if (tdes1->xa_format_id == -1 || length <= 0 || length > LOG_2PC_XA_MAX_GTRID_SIZE)
    {
      return false;
    }

  return (tdes2->xa_format_id == tdes1->xa_format_id && tdes2->xa_gtrid_length == length
	  && memcmp (tdes2->xa_gtrid, tdes1->xa_gtrid, (size_t) length) == 0);
}

/*
 * log_2pc_get_prepared_slot - The prepared slot a transaction holds
 *
 * return: LOG_2PC_NO_PREPARED_SLOT when it holds none
 *
 *   tdes(in): Transaction descriptor; read under TR_TABLE_CS
 *
 * NOTE: A transaction holds its slot from log_2pc_reserve_prepared_slot () until its decision: while it is still
 *       active (preparing) or prepared. A transaction that recovery restored as prepared holds a regular slot.
 */
static LOG_2PC_PREPARED_SLOT_KIND
log_2pc_get_prepared_slot (const LOG_TDES * tdes)
{
  if (tdes->trid == NULL_TRANID)
    {
      return LOG_2PC_NO_PREPARED_SLOT;
    }

  if (LOG_ISTRAN_2PC_PREPARE (tdes))
    {
      return (tdes->prepared_slot == LOG_2PC_PREPARED_SAME_GLOBAL_SLOT
	      ? LOG_2PC_PREPARED_SAME_GLOBAL_SLOT : LOG_2PC_PREPARED_SLOT);
    }

  if (LOG_ISTRAN_ACTIVE (tdes))
    {
      return (LOG_2PC_PREPARED_SLOT_KIND) tdes->prepared_slot;
    }

  return LOG_2PC_NO_PREPARED_SLOT;
}

/*
 * log_2pc_reserve_prepared_slot - Check the global transaction id, and take one of the transaction indices kept for
 *                                 prepared transactions
 *
 * return: NO_ERROR, ER_LOG_2PC_NON_UNIQUE_GTID, ER_LOG_UNKNOWN_TRANINDEX, or ER_LOG_2PC_TOO_MANY_PREPARED when every
 *         slot is taken
 *
 *   tdes(in/out): Transaction descriptor of the transaction that is about to prepare
 *   gtrid(in): Its global transaction id, which no other transaction may use
 *
 * NOTE: A prepared transaction keeps its transaction index until its decision arrives, also after its client leaves,
 *       and the connection limit does not count it. The transaction table has NUM_PREPARED_TRANS indices on top of
 *       the connections for such transactions, so the number of prepared transactions must stay within it.
 *       Otherwise they could take every index and leave none for the connection that delivers their decision, and
 *       the database would refuse every connection for good.
 *
 *       When every slot is taken, the prepare fails at once instead of waiting for a slot. The decision that frees a
 *       slot comes only after the coordinator has prepared all the branches of its transaction, so a prepare that
 *       waits can wait for itself: for a branch of its own global transaction prepared here before it, or for a
 *       transaction that waits, on another participant, for a slot this one would get.
 *
 *       A branch of a global transaction that already holds a slot here takes one of the NUM_PREPARED_SAME_GLOBAL_TRANS
 *       slots kept for this, so that a transaction with two connections to this database is not aborted. Those slots
 *       have a limit of their own, so the transaction table holds every prepared transaction in any case.
 *
 *       The slot is marked in tdes, so a transaction counts once, whether it is preparing or prepared, and from one
 *       scan of the table under one TR_TABLE_CS. The caller gives the slot back with log_2pc_release_prepared_slot ()
 *       if the prepare fails; otherwise the transaction holds it until its decision (log_2pc_get_prepared_slot ()).
 */
static int
log_2pc_reserve_prepared_slot (THREAD_ENTRY * thread_p, LOG_TDES * tdes, int gtrid)
{
  const int max_prepared = NUM_PREPARED_TRANS;
  const int max_same_global = NUM_PREPARED_SAME_GLOBAL_TRANS;
  int num_prepared = 0;
  int num_same_global = 0;
  bool same_global_tran_prepared = false;
  LOG_2PC_PREPARED_SLOT_KIND slot;
  LOG_TDES *other_tdes;
  int i;

  /* only this thread writes the fields of tdes */
  log_2pc_set_xa_gtrid (tdes);

  /* Check if the given global transaction identifier is unique. Perform a linear search on the transaction table and
   * make sure that the given identifier is not being used by another transaction. Since the number of entries in the
   * transaction table is expected to be reasonably small, there is no need to use a hashing mechanism here. */

  TR_TABLE_CS_ENTER (thread_p);

  for (i = 0; i < log_Gl.trantable.num_total_indices; i++)
    {
      other_tdes = LOG_FIND_TDES (i);
      if (other_tdes == NULL)
	{
	  TR_TABLE_CS_EXIT (thread_p);
	  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1,
		  LOG_FIND_THREAD_TRAN_INDEX (thread_p));
	  return ER_LOG_UNKNOWN_TRANINDEX;
	}

      if (other_tdes == tdes || other_tdes->trid == NULL_TRANID)
	{
	  continue;
	}

      if (other_tdes->gtrid != LOG_2PC_NULL_GTRID && other_tdes->gtrid == gtrid)
	{
	  /* This gtrid is not unique; It is already been used */
	  TR_TABLE_CS_EXIT (thread_p);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_NON_UNIQUE_GTID, 1, gtrid);
	  return ER_LOG_2PC_NON_UNIQUE_GTID;
	}

      slot = log_2pc_get_prepared_slot (other_tdes);
      if (slot == LOG_2PC_NO_PREPARED_SLOT)
	{
	  continue;
	}

      if (slot == LOG_2PC_PREPARED_SAME_GLOBAL_SLOT)
	{
	  num_same_global++;
	}
      else
	{
	  num_prepared++;
	}
      if (!same_global_tran_prepared && log_2pc_is_same_global_tran (tdes, other_tdes))
	{
	  same_global_tran_prepared = true;
	}
    }

  if (same_global_tran_prepared && num_same_global < max_same_global)
    {
      slot = LOG_2PC_PREPARED_SAME_GLOBAL_SLOT;
    }
  else if (num_prepared < max_prepared)
    {
      slot = LOG_2PC_PREPARED_SLOT;
    }
  else
    {
      TR_TABLE_CS_EXIT (thread_p);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_TOO_MANY_PREPARED, 1, num_prepared + num_same_global);
      return ER_LOG_2PC_TOO_MANY_PREPARED;
    }

  tdes->prepared_slot = slot;
  TR_TABLE_CS_EXIT (thread_p);

  return NO_ERROR;
}

/*
 * log_2pc_release_prepared_slot - Give back the slot taken by log_2pc_reserve_prepared_slot () when the prepare fails
 *
 * return: nothing
 *
 *   tdes(in/out): Transaction descriptor of the transaction whose prepare failed
 */
static void
log_2pc_release_prepared_slot (THREAD_ENTRY * thread_p, LOG_TDES * tdes)
{
  TR_TABLE_CS_ENTER (thread_p);
  assert (tdes->prepared_slot != LOG_2PC_NO_PREPARED_SLOT);
  tdes->prepared_slot = LOG_2PC_NO_PREPARED_SLOT;
  TR_TABLE_CS_EXIT (thread_p);
}

/*
 * log_2pc_log_saved_spaces - log the space the transaction saved for its undo, just before it prepares
 *
 * return: error code or NO_ERROR
 *
 *   tdes(in): transaction about to log its 2PC prepare
 *
 * Note: Other transactions cannot take the space a transaction freed on a page until it ends, so that its rollback
 *       can put the old records back (spage_save_space). The saved space lives only in memory. A prepared transaction
 *       may be rolled back after a restart, so restart recovery reads the space back from this record
 *       (log_recovery_2pc_restore_saved_spaces).
 */
static int
log_2pc_log_saved_spaces (THREAD_ENTRY * thread_p, LOG_TDES * tdes)
{
  char *data;
  int length;
  int error_code;
  LOG_DATA_ADDR addr = LOG_DATA_ADDR_INITIALIZER;
  LOG_CRUMB redo_crumb;
  LOG_PRIOR_NODE *node;

  error_code = spage_pack_saved_spaces_for_2pc (thread_p, tdes->first_save_entry, &data, &length);
  if (error_code != NO_ERROR || data == NULL)
    {
      return error_code;
    }

  /* Append directly rather than through log_append_redo_data2, which returns nothing when it cannot allocate the
   * record: a prepare record without this one loses the saved space. */
  redo_crumb.data = data;
  redo_crumb.length = length;
  node = prior_lsa_alloc_and_copy_crumbs (thread_p, LOG_REDO_DATA, RVSP_2PC_SAVED_SPACES, &addr, 0, NULL, 1,
					  &redo_crumb, MVCCID_NULL, LOG_PRIOR_WAIT_OR_FAIL);
  if (node == NULL)
    {
      ASSERT_ERROR_AND_SET (error_code);
    }
  else
    {
      (void) prior_lsa_next_record (thread_p, node, tdes);
    }

  db_private_free_and_init (thread_p, data);
  return error_code;
}

/*
 * log_2pc_prepare_global_tran_fail - end a PREPARE TO COMMIT that failed locally
 *
 * return: state of the transaction
 *
 *   tdes(in/out): the transaction
 *   has_prepared_particps(in): its DBLink participants were prepared by the nested 2PC
 *
 * NOTE: Without prepared participants the transaction stays active. With them it cannot: their connections are
 *       gone, so a retried PREPARE TO COMMIT cannot prepare them again, and a commit of new work would leave them in
 *       doubt, holding their locks, while it commits the rest. Abort the transaction, and hand the abort to the 2PC
 *       daemon (log_2pc_dblink_abort_after_prepare ()).
 */
static TRAN_STATE
log_2pc_prepare_global_tran_fail (THREAD_ENTRY * thread_p, LOG_TDES * tdes, bool has_prepared_particps)
{
  TRAN_STATE state = TRAN_UNACTIVE_UNKNOWN;

#ifdef CCI_XA
  if (has_prepared_particps)
    {
      (void) log_2pc_dblink_abort_after_prepare (thread_p, tdes, (DBLINK_CONN_INFO *) tdes->coord->block_particps_ids);
      /* the nested 2PC left the transaction to this function: complete it as log_abort () does */
      state = log_complete (thread_p, tdes, LOG_ABORT, LOG_NEED_NEWTRID, LOG_NEED_TO_WRITE_EOT_LOG);
      /* the client is told that the whole transaction is gone, not only that the statement failed */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK_TRAN, 1,
	      "PREPARE TO COMMIT failed after the remote participants prepared, so the transaction was rolled back");
    }
#else
  assert (!has_prepared_particps);
#endif /* CCI_XA */

  if (tdes->prepared_slot != LOG_2PC_NO_PREPARED_SLOT)
    {
      log_2pc_release_prepared_slot (thread_p, tdes);
    }

  return state;
}

/*
 * log_2pc_prepare_global_tran - Prepare the transaction to commit
 *
 * return: TRAN_STATE
 *
 *   gtrid(in): Identifier of the global transaction. The coordinator is
 *             responsible for generating the global transaction identifier.
 *
 * NOTE:This function prepares the transaction identified by "gtrid"
 *              for commitment. Any objects and data that the transaction held
 *              or modified are placed in a state that can be guarantee the
 *              the commintment of the transaction by coordinator request
 *              regardless of failures. The shared type locks (IS, S) acquired
 *              by the transaction are released (SIX is demoted to IX lock)
 *              and the exclusive type locks (IX, X) acquired by the
 *              transaction are saved in the log as part of the prepare to
 *              commit log record. This is needed since, we must guarantee the
 *              consistency of the updated data until the transaction is
 *              either committed or aborted by the coordinator regardless of
 *              failures. If the transaction cannot be committed, it was
 *              previously aborted, and the coordinator is notified of such
 *              state.
 */
TRAN_STATE
log_2pc_prepare_global_tran (THREAD_ENTRY * thread_p, int gtrid)
{
  LOG_TDES *tdes;		/* Transaction descriptor */
  LOG_REC_2PC_PREPCOMMIT *prepared;	/* A prepare to commit log record */
  LK_ACQUIRED_LOCKS acq_locks;	/* List of acquired locks */
  bool decision;		/* The decision: success or failure */
  TRAN_STATE state;		/* The state of the transaction */
  int size;
  int tran_index;
  LOG_PRIOR_NODE *node;
  LOG_LSA start_lsa;
  int error_code;
  bool has_prepared_particps = false;	/* its DBLink participants are prepared */
#if !defined (NDEBUG)
  LOG_LSA stats_lsa;
#endif

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      return TRAN_UNACTIVE_UNKNOWN;
    }

  if (!LOG_ISTRAN_ACTIVE (tdes))
    {
      /*
       * May be a system error since transaction is not active.. cannot be
       * prepared to committed
       */
#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE,
		    "log_2pc_prepare: Transaction %d " "(index = %d) is not active for prepare to commit."
		    " Its state is %s\n", tdes->trid, tdes->tran_index, log_state_string (tdes->state));
#endif /* CUBRID_DEBUG */
      return tdes->state;
    }

  if (tdes->topops.last >= 0)
    {
      /*
       * This is likely a system error since the transaction is being prepared
       * to commit when there are system permanent operations attached to it.
       * We assume that the transaction finished those top actions and that a
       * commit is required on them.
       */

#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE,
		    "log_2pc_prepare: May be a system error.\n" "Prepare to commit requested on the transaction = %d"
		    " (index = %d) which has permanent operations attached"
		    " to it.\n Will attach those system operations to the" " transaction\n", tdes->trid,
		    tdes->tran_index);
#endif /* CUBRID_DEBUG */
      assert (false);
      while (tdes->topops.last >= 0)
	{
	  log_sysop_attach_to_outer (thread_p);
	}
    }

#if defined (SA_MODE)
  /* A prepared transaction finds its DBLink participants again by the rows it inserted in _db_global_tran, and it
   * tells them from the rows of another transaction with the same gtrid by their insert MVCCID
   * (log_2pc_dblink_collect_prepared ()). SA_MODE has no MVCCID: the transaction has none and the rows are stored
   * without an MVCC header. Refuse before anything changes, so the transaction stays active and its commit or
   * rollback ends the participants as usual. */
  if (log_2pc_is_tran_distributed (tdes))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NOT_IN_STANDALONE, 1,
	      "PREPARE TO COMMIT of a transaction with DBLink participants");
      return tdes->state;
    }
#endif /* SA_MODE */

#if !defined (NDEBUG)
  {
    /* past the 60 s for which a DBLink coordinator sends again the abort of a prepare it got no answer for */
    int hold_seconds = 80;

    (void) FI_TEST_ARG (thread_p, FI_TEST_DBLINK_2PC_PREPARE_HOLD, &hold_seconds, FI_INIT_STATE);
  }
#endif /* !NDEBUG */

  /* Check that the global transaction id is unique, and take a prepared slot, in one scan of the table */
  error_code = log_2pc_reserve_prepared_slot (thread_p, tdes, gtrid);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code == ER_LOG_UNKNOWN_TRANINDEX ? TRAN_UNACTIVE_UNKNOWN : tdes->state;
    }

  /*
   * Check if the current site is not only a participant but also a
   * coordinator for some other participants. If the current site is a
   * coordinator of the transaction,its participants must prepare to commit
   * before we can proceed with the prepare to commit. If not all the
   * participants are willing to commit, the prepare to commit cannot be
   * guaranteed; thus, the transaction is aborted at this site and its
   * participants that were willing to commit teh transaction.
   */

  tdes->gtrid = gtrid;
  if (log_2pc_is_tran_distributed (tdes))
    {
      /*
       * Site is also a coordinator, so we need to execute a nested 2PC
       */
      state = log_2pc_commit (thread_p, tdes, LOG_2PC_EXECUTE_PREPARE, &decision);
      if (decision == false)
	{
	  /* With CCI_XA the nested 2PC completes the transaction in phase 1 (log_complete ()), and logtb_clear_tdes ()
	   * has given the slot back already. */
	  if (tdes->prepared_slot != LOG_2PC_NO_PREPARED_SLOT)
	    {
	      log_2pc_release_prepared_slot (thread_p, tdes);
	    }
	  return state;
	}

      /* Now proceed as participant of the distributed transaction. The DBLink participants are prepared, and their
       * connections are gone: from here a failure aborts the transaction (log_2pc_prepare_global_tran_fail ()). */
      has_prepared_particps = true;
      if (FI_TEST (thread_p, FI_TEST_DBLINK_2PC_PREPARE_LOCAL_FAIL, 0) != NO_ERROR)
	{
	  return log_2pc_prepare_global_tran_fail (thread_p, tdes, has_prepared_particps);
	}
    }

  /* Restart finds the record of the saved space before the unique statistics record, or before the prepare record
   * when the transaction logs no statistics. */
  if (log_2pc_log_saved_spaces (thread_p, tdes) != NO_ERROR)
    {
      return log_2pc_prepare_global_tran_fail (thread_p, tdes, has_prepared_particps);
    }

  /* The commit applies the unique statistics the transaction collected in memory. Restart reads them back from this
   * record to commit an in-doubt transaction. It finds the record as the one before the prepare record in the
   * transaction's chain (prev_tranlsa), so the transaction must log nothing between the two; the lock release below
   * logs nothing. Logging before the release keeps the shared locks when it fails. */
  if (logtb_tran_log_unique_stats_for_2pc (thread_p, tdes) != NO_ERROR)
    {
      return log_2pc_prepare_global_tran_fail (thread_p, tdes, has_prepared_particps);
    }
#if !defined (NDEBUG)
  stats_lsa = tdes->tail_lsa;
#endif

  lock_unlock_all_shared_get_all_exclusive (thread_p, &acq_locks);

  /*
   * Indicate that we are willing to commit the transaction
   */

  size = 0;
  if (acq_locks.locks != NULL)
    {
      size = acq_locks.nlocks * sizeof (LK_ACQ_LOCK);
    }

  /* The gathered list already carries the self-lock that keeps this transaction's appended rows serialized until the
   * 2PC decision. Sub-transactions complete by prepare time, so no sub-id self-lock can still be held. */
  assert (tdes->mvccinfo.sub_ids.empty ());

  node =
    prior_lsa_alloc_and_copy_data (thread_p, LOG_2PC_PREPARE, RV_NOT_DEFINED, NULL, tdes->gtrinfo.info_length,
				   (char *) tdes->gtrinfo.info_data, size, (char *) acq_locks.locks,
				   LOG_PRIOR_WAIT_OR_FAIL);
  if (node == NULL)
    {
      if (acq_locks.locks != NULL)
	{
	  free_and_init (acq_locks.locks);
	}

      return log_2pc_prepare_global_tran_fail (thread_p, tdes, has_prepared_particps);
    }

  prepared = (LOG_REC_2PC_PREPCOMMIT *) node->data_header;

  memcpy (prepared->user_name, tdes->client.get_db_user (), DB_MAX_USER_LENGTH);
  /* The copy stops one byte short of the field; a max-length name would be left unterminated. */
  prepared->user_name[DB_MAX_USER_LENGTH] = '\0';
  prepared->gtrid = gtrid;
  prepared->gtrinfo_length = tdes->gtrinfo.info_length;
  prepared->num_locks = acq_locks.nlocks;
  /* Dead field, but the header is malloc'd: unassigned means indeterminate bytes in the log. */
  prepared->num_page_locks = 0;

#if !defined (NDEBUG)
  /* the prepare record must follow the statistics record in the transaction's chain */
  assert (LSA_EQ (&tdes->tail_lsa, &stats_lsa));
#endif
  /* set before the append makes the state prepared, so that tranlist does not show this branch prepared without its
   * time */
  tdes->prepare_time = (INT64) time (NULL) * 1000;
  tdes->prepare_restored = false;
  start_lsa = prior_lsa_next_record (thread_p, node, tdes);

  {
    /* lets a test run a checkpoint between the append of the prepare record and its flush */
    int hold_seconds = 30;
    (void) FI_TEST_ARG (thread_p, FI_TEST_LOG_2PC_PREPARE_HOLD, &hold_seconds, FI_INIT_STATE);
  }

  if (acq_locks.locks != NULL)
    {
      free_and_init (acq_locks.locks);
    }

  /*
   * END append. The log need to be flushed since we need to guarantee
   * the commitment of the transaction if the coordinator requests commit
   */

  /* prior_lsa_next_record set the state together with the append, so that no checkpoint sees one without the other.
   * it holds its prepared slot until its decision */
  assert (tdes->state == TRAN_UNACTIVE_2PC_PREPARE);
  logpb_flush_pages (thread_p, &start_lsa);
  /* The coordinator decides on this answer, so the prepare record must be on disk before it goes, whatever
   * async_commit says: logpb_flush_pages () does not wait for the flush with async_commit. */
  logpb_flush_log_for_wal (thread_p, &start_lsa);

  return tdes->state;
}

/*
 * log_2pc_restore_mvccid_from_locks - Restore an in-doubt transaction's MVCCID from its re-read lock list
 *
 * return: nothing
 *
 *   tdes(in/out): Transaction descriptor of the in-doubt transaction
 *   acq_locks(in): Locks read back from the 2PC prepare log record
 *
 * Note: Recovery rebuilds a prepared tdes without MVCC info, so take the id back from the self-lock's key;
 *       log_recovery_2pc_reactivate_mvccids re-marks it active afterwards. At most one such entry exists.
 */
static void
log_2pc_restore_mvccid_from_locks (log_tdes * tdes, const LK_ACQUIRED_LOCKS * acq_locks)
{
  unsigned int i;

  for (i = 0; i < acq_locks->nlocks; i++)
    {
      if (acq_locks->locks[i].key.type == LOCK_RESOURCE_TRANSACTION)
	{
	  assert (!MVCCID_IS_VALID (tdes->mvccinfo.id));
	  tdes->mvccinfo.id = acq_locks->locks[i].key.mvccid;
	}
    }
}

/*
 * log_2pc_reacquire_lock_chunk - Re-acquire one batch of the prepare record's lock array
 *
 * return: LK_GRANTED, or the failing lock_reacquire_crash_locks status
 *
 *   tdes(in/out): Transaction descriptor of the in-doubt transaction
 *   locks(in): Batch of lock entries already read from the log
 *   nlocks(in): Number of entries in the batch
 */
static int
log_2pc_reacquire_lock_chunk (THREAD_ENTRY * thread_p, log_tdes * tdes, LK_ACQ_LOCK * locks, unsigned int nlocks)
{
  LK_ACQUIRED_LOCKS acq_locks;

  acq_locks.locks = locks;
  acq_locks.nlocks = nlocks;

  log_2pc_restore_mvccid_from_locks (tdes, &acq_locks);

  return lock_reacquire_crash_locks (thread_p, &acq_locks, tdes->tran_index);
}

/*
 * log_2pc_read_prepare - READ PREPARE_TO_COMMIT LOG RECORD
 *
 * return: nothing
 *
 *   acquire_locks(in): specify if list of locks needs to be read from the log
 *                record and the listed locks needs to be acquired.
 *   tdes(in): Transaction descriptor
 *   log_lsa(in): Log address identifier containing the log record
 *   log_pgptr(in): the buffer containing the log page
 *
 * NOTE:This function is used to read the prepared log record from the
 *              system log at the specified location. If "acquire_locks"
 *              parameter is off only the global transaction identifier is
 *              read. If this parameter is on, on the other hand, the list of
 *              update-type locks that the transaction had acquired at the
 *              time of crash is also read from the log record, and the listed
 *              locks aqcuired.
 *              Note that the parameters specifying the location of the log
 *              record to be read are updated to point to the end of the
 *              record.
 */
void
log_2pc_read_prepare (THREAD_ENTRY * thread_p, int acquire_locks, log_tdes * tdes, LOG_LSA * log_lsa,
		      LOG_PAGE * log_page_p)
{
  LOG_REC_2PC_PREPCOMMIT *prepared;	/* A 2PC prepare to commit log record */
  LK_ACQ_LOCK *locks;		/* One batch of the acquired locks held before the system crash */
  unsigned int remaining;	/* Entries of the lock array still to replay */

  LOG_READ_ADVANCE_WHEN_DOESNT_FIT (thread_p, sizeof (*prepared), log_lsa, log_page_p);

  prepared = (LOG_REC_2PC_PREPCOMMIT *) ((char *) log_page_p->area + log_lsa->offset);

  tdes->client.set_system_internal_with_user (prepared->user_name);

  tdes->gtrid = prepared->gtrid;
  /* restored in doubt: the prepare happened before the restart, at a time the log does not keep */
  tdes->prepare_time = (INT64) time (NULL) * 1000;
  tdes->prepare_restored = true;
  tdes->gtrinfo.info_length = prepared->gtrinfo_length;
  /* Read before the first advance: it may refetch the page prepared points into. */
  remaining = prepared->num_locks;

  LOG_READ_ADD_ALIGN (thread_p, sizeof (*prepared), log_lsa, log_page_p);

  if (tdes->gtrinfo.info_length > 0)
    {
      tdes->gtrinfo.info_data = malloc (tdes->gtrinfo.info_length);
      if (tdes->gtrinfo.info_data == NULL)
	{
	  logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_read_prepare");

	  return;
	}

      /* Read the global transaction user information data */
      LOG_READ_ALIGN (thread_p, log_lsa, log_page_p);

      logpb_copy_from_log (thread_p, (char *) tdes->gtrinfo.info_data, tdes->gtrinfo.info_length, log_lsa, log_page_p);
    }

  /* If the update-type locks that the transaction had obtained before the crash needs to be aqcuired, read them from
   * the log record and obtain the locks at this time. */

  if (acquire_locks != false)
    {
      /* Read in the list of locks to acquire */

      LOG_READ_ALIGN (thread_p, log_lsa, log_page_p);

      if (remaining > 0)
	{
	  /* Read and re-acquire in batches: the array is as large as the transaction's lock set, which is not bounded
	   * by anything the record itself carries. */
	  locks = (LK_ACQ_LOCK *) malloc (MIN (remaining, LOG_2PC_LOCK_CHUNK) * sizeof (LK_ACQ_LOCK));
	  if (locks == NULL)
	    {
	      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_read_prepare");
	      return;
	    }

	  while (remaining > 0)
	    {
	      unsigned int nlocks = MIN (remaining, LOG_2PC_LOCK_CHUNK);

	      logpb_copy_from_log (thread_p, (char *) locks, nlocks * sizeof (LK_ACQ_LOCK), log_lsa, log_page_p);

	      if (log_2pc_reacquire_lock_chunk (thread_p, tdes, locks, nlocks) != LK_GRANTED)
		{
		  free_and_init (locks);
		  logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_read_prepare");
		  return;
		}
	      remaining -= nlocks;
	    }

	  free_and_init (locks);
	}
    }
}

void
log_2pc_read_prepare (THREAD_ENTRY * thread_p, int acquire_locks, log_tdes * tdes, log_reader & log_pgptr_reader)
{
  LOG_REC_2PC_PREPCOMMIT *prepared;	/* A 2PC prepare to commit log record */
  LK_ACQ_LOCK *locks;		/* One batch of the acquired locks held before the system crash */
  unsigned int remaining;	/* Entries of the lock array still to replay */

  log_pgptr_reader.advance_when_does_not_fit (sizeof (*prepared));

  // *INDENT-OFF*
  prepared = const_cast<LOG_REC_2PC_PREPCOMMIT*> (log_pgptr_reader.reinterpret_cptr<LOG_REC_2PC_PREPCOMMIT> ());
  // *INDENT-ON*

  tdes->client.set_system_internal_with_user (prepared->user_name);

  tdes->gtrid = prepared->gtrid;
  /* restored in doubt: the prepare happened before the restart, at a time the log does not keep */
  tdes->prepare_time = (INT64) time (NULL) * 1000;
  tdes->prepare_restored = true;
  tdes->gtrinfo.info_length = prepared->gtrinfo_length;
  /* Read before the first advance: it may refetch the page prepared points into. */
  remaining = prepared->num_locks;

  log_pgptr_reader.add_align (sizeof (*prepared));

  if (tdes->gtrinfo.info_length > 0)
    {
      tdes->gtrinfo.info_data = malloc (tdes->gtrinfo.info_length);
      if (tdes->gtrinfo.info_data == NULL)
	{
	  logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_read_prepare");

	  return;
	}

      /* Read the global transaction user information data */
      log_pgptr_reader.align ();

      log_pgptr_reader.copy_from_log ((char *) tdes->gtrinfo.info_data, tdes->gtrinfo.info_length);
    }

  /* If the update-type locks that the transaction had obtained before the crash needs to be aqcuired, read them from
   * the log record and obtain the locks at this time. */

  if (acquire_locks != false)
    {
      /* Read in the list of locks to acquire */

      log_pgptr_reader.align ();

      if (remaining > 0)
	{
	  /* Read and re-acquire in batches: the array is as large as the transaction's lock set, which is not bounded
	   * by anything the record itself carries. */
	  locks = (LK_ACQ_LOCK *) malloc (MIN (remaining, LOG_2PC_LOCK_CHUNK) * sizeof (LK_ACQ_LOCK));
	  if (locks == NULL)
	    {
	      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_read_prepare");
	      return;
	    }

	  while (remaining > 0)
	    {
	      unsigned int nlocks = MIN (remaining, LOG_2PC_LOCK_CHUNK);

	      log_pgptr_reader.copy_from_log ((char *) locks, nlocks * sizeof (LK_ACQ_LOCK));

	      if (log_2pc_reacquire_lock_chunk (thread_p, tdes, locks, nlocks) != LK_GRANTED)
		{
		  free_and_init (locks);
		  logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_read_prepare");
		  return;
		}
	      remaining -= nlocks;
	    }

	  free_and_init (locks);
	}
    }
}

/*
 * log_2pc_dump_gtrinfo - DUMP GLOBAL TRANSACTION USER INFORMATION
 *
 * return: nothing
 *
 *   length(in): Length to dump in bytes
 *   data(in): The data being logged
 *
 * NOTE:Dump global transaction user information
 */
void
log_2pc_dump_gtrinfo (FILE * fp, int length, void *data)
{
}

/*
 * log_2pc_dump_acq_locks - DUMP THE ACQUIRED LOCKS
 *
 * return: nothing
 *
 *   length(in): Length to dump in bytes
 *   data(in): The data being logged
 *
 * NOTE: Dump the acquired lock structure. Covers every resource type the key can carry, not just objects.
 */
void
log_2pc_dump_acq_locks (FILE * fp, int length, void *data)
{
  LK_ACQUIRED_LOCKS acq_locks;

  acq_locks.nlocks = length / sizeof (LK_ACQ_LOCK);
  acq_locks.locks = (LK_ACQ_LOCK *) data;
  lock_dump_acquired (fp, &acq_locks);
}

/*
 * log_2pc_append_start - APPEND A VOTING LOG RECORD FOR THE 2PC PROTOCOL
 *
 * return: nothing
 *
 *   tdes(in/out): State structure of transaction
 *
 * NOTE:A LOG_2PC_START log record is appended to the log to start
 *              the 2PC protocol (i.e., its atomic commitment). The
 *              transaction is declared as collecting votes. This function is
 *              used by the coordinator site of a distributed transaction.
 */
static void
log_2pc_append_start (THREAD_ENTRY * thread_p, LOG_TDES * tdes)
{
  LOG_REC_2PC_START *start_2pc;	/* Start 2PC log record */
  LOG_PRIOR_NODE *node;
  LOG_LSA start_lsa;

  node =
    prior_lsa_alloc_and_copy_data (thread_p, LOG_2PC_START, RV_NOT_DEFINED, NULL,
				   (tdes->coord->particp_id_length * tdes->coord->num_particps),
				   (char *) tdes->coord->block_particps_ids, 0, NULL);
  if (node == NULL)
    {
      return;
    }

  start_2pc = (LOG_REC_2PC_START *) node->data_header;

  memcpy (start_2pc->user_name, tdes->client.get_db_user (), DB_MAX_USER_LENGTH);
  start_2pc->gtrid = tdes->gtrid;
  start_2pc->num_particps = tdes->coord->num_particps;
  start_2pc->particp_id_length = tdes->coord->particp_id_length;

  start_lsa = prior_lsa_next_record (thread_p, node, tdes);

  /*
   * END append
   * We need to flush the log so that we can find the participants of the
   * 2PC in the event of a crash. This is needed since the participants do
   * not know about the coordinator or other participants. Participants will
   * always wait for the coordinators. We do not have a full 2PC in which
   * participants know about each other and the coordinator.
   */
  tdes->state = TRAN_UNACTIVE_2PC_COLLECTING_PARTICIPANT_VOTES;
  logpb_flush_pages (thread_p, &start_lsa);
}

/*
 * log_2pc_append_decision - THE DECISION FOR THE DISTRIBUTED TRANSACTION HAS
 *                          BEEN TAKEN
 *
 * return: nothing
 *
 *   tdes(in/out): State structure of transaction
 *   decision(in): Either LOG_2PC_COMMIT_DECISION or LOG_2PC_ABORT_DECISION
 *
 * NOTE:A decision was taken to either commit or abort the distributed
 *              transaction. If a commit decsion was taken all participants
 *              and the coordinator have agreed to commit the transaction. On
 *              the other hand, if an abort decsion wasd taken, the
 *              coordinator and all participants did not reach a agreement to
 *              commit the transaction. It is likely that the distributed
 *              transaction was aborted at a remote site for circunstances
 *              beyond our control. A LOG_2PC_ABORT_DECISION log record is
 *              appended to the log. The second phase of the 2PC starts after
 *              the function finishes.
 */
static void
log_2pc_append_decision (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_RECTYPE decision)
{
  LOG_PRIOR_NODE *node;
  LOG_LSA start_lsa;

  node = prior_lsa_alloc_and_copy_data (thread_p, decision, RV_NOT_DEFINED, NULL, 0, NULL, 0, NULL);
  if (node == NULL)
    {
      return;
    }

  start_lsa = prior_lsa_next_record (thread_p, node, tdes);

  if (decision == LOG_2PC_COMMIT_DECISION)
    {
      tdes->state = TRAN_UNACTIVE_2PC_COMMIT_DECISION;

      /*
       * END append
       * We need to flush the log so that we can find the decision if a
       * participant needed in the event of a crash. If the decision is not
       * found in the log, we will assume abort
       */
      logpb_flush_pages (thread_p, &start_lsa);
    }
  else
    {
      tdes->state = TRAN_UNACTIVE_2PC_ABORT_DECISION;

      /*
       * END append
       * We do not need to flush the log since if the decision is not found in
       * the log, abort is assumed.
       */
    }

}

/*
 * log_2pc_alloc_coord_info - ALLOCATE COORDINATOR RELATED INFORMATION
 *
 * return: tdes or NULL
 *
 *   tdes(in): Transaction descriptor
 *   num_particps(in): Number of participating sites
 *   particp_id_length(in): Length of particp_ids block
 *   block_particps_ids(in): A block of information about the participants
 *
 * NOTE:This function is used to allocate and initialize coordinator
 *              related information about participants.
 */
log_tdes *
log_2pc_alloc_coord_info (log_tdes * tdes, int num_particps, int particp_id_length, void *block_particps_ids)
{
  LOG_2PC_COORDINATOR *coord;

  /* Initialize the coordinator information */
  coord = (LOG_2PC_COORDINATOR *) malloc (sizeof (LOG_2PC_COORDINATOR));
  if (coord == NULL)
    {
      return NULL;
    }

  coord->num_particps = num_particps;
  coord->particp_id_length = particp_id_length;
  coord->block_particps_ids = block_particps_ids;
#ifdef LOG_2PC_ACK_RECV_REQUIRED
  coord->ack_received = NULL;
#endif

  /* publish it whole: tranlist --global reads it from another thread */
  log_2pc_gtrinfo_lock ();
  tdes->coord = coord;
  log_2pc_gtrinfo_unlock ();

  return tdes;
}

/*
 * log_2pc_free_coord_info -  FREE COORDINATOR RELATED INFORMATION
 *
 * return: nothing
 *
 *   tdes(in): Transaction descriptor
 *
 * NOTE:This function is used to free coordinator related information
 *              about participants.
 */
void
log_2pc_free_coord_info (log_tdes * tdes)
{
  LOG_2PC_COORDINATOR *coord;

  if (tdes->coord == NULL)
    {
      /* only the owner sets it: nothing to free, and no need for the lock */
      return;
    }

  /* unpublish it first: tranlist --global reads it from another thread */
  log_2pc_gtrinfo_lock ();
  coord = tdes->coord;
  tdes->coord = NULL;
  log_2pc_gtrinfo_unlock ();

  if (coord != NULL)
    {
#ifdef LOG_2PC_ACK_RECV_REQUIRED
      if (coord->ack_received != NULL)
	{
	  free_and_init (coord->ack_received);
	}
#endif

      if (coord->block_particps_ids != NULL)
	{
	  free_and_init (coord->block_particps_ids);
	}

      free_and_init (coord);
    }
}

/*
 * log_2pc_gtrinfo_lock - lock the gtrinfo and coord pointers of all tdes
 *
 * Note: a leaf lock; acquire nothing while holding it.
 */
void
log_2pc_gtrinfo_lock (void)
{
  pthread_mutex_lock (&log_2pc_Gtrinfo_mutex);
}

/*
 * log_2pc_gtrinfo_unlock - unlock what log_2pc_gtrinfo_lock locked
 */
void
log_2pc_gtrinfo_unlock (void)
{
  pthread_mutex_unlock (&log_2pc_Gtrinfo_mutex);
}

/*
 * log_2pc_recovery_prepare -
 *
 * return:
 *
 *   tdes(in/out):
 *   lsa(in/out):
 *   log_page_p(in/out):
 *
 * Note:
 */
static void
log_2pc_recovery_prepare (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_LSA * log_lsa, LOG_PAGE * log_page_p)
{
  /*
   * This is a particpant of the distributed transaction. We
   * need to continue looking since this participant may be
   * a non root coordinator
   */

  /* Get the DATA HEADER */
  LOG_READ_ADD_ALIGN (thread_p, sizeof (LOG_RECORD_HEADER), log_lsa, log_page_p);

  /* The transaction was in prepared_to_commit state at the time of crash. So, read the global transaction identifier
   * and list of locks from the log record, and acquire all of the locks. */
  if (tdes->state == TRAN_UNACTIVE_2PC_PREPARE)
    {
      log_2pc_read_prepare (thread_p, LOG_2PC_OBTAIN_LOCKS, tdes, log_lsa, log_page_p);
    }
  else
    {
      log_2pc_read_prepare (thread_p, LOG_2PC_DONT_OBTAIN_LOCKS, tdes, log_lsa, log_page_p);
    }
}

/*
 * log_2pc_recovery_start -
 *
 * return:
 *
 *   tdes(in/out):
 *   lsa(in/out):
 *   log_page_p(in/out):
 *   ack_list(in/out):
 *   ack_count(in/out):
 *
 * Note:
 */
static int
log_2pc_recovery_start (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_LSA * log_lsa, LOG_PAGE * log_page_p,
			int *ack_list, int *ack_count)
{
  LOG_REC_2PC_START *start_2pc;	/* A 2PC start log record */
  void *block_particps_ids;	/* A block of participant identifiers */
  int num_particps;
  int particp_id_length;
  int i;

  /* Obtain the coordinator information */
  LOG_READ_ADD_ALIGN (thread_p, sizeof (LOG_RECORD_HEADER), log_lsa, log_page_p);
  LOG_READ_ADVANCE_WHEN_DOESNT_FIT (thread_p, sizeof (*start_2pc), log_lsa, log_page_p);

  start_2pc = ((LOG_REC_2PC_START *) ((char *) log_page_p->area + log_lsa->offset));
  /*
   * Obtain the participant information for this coordinator
   */
  tdes->client.set_system_internal_with_user (start_2pc->user_name);
  tdes->gtrid = start_2pc->gtrid;

  num_particps = start_2pc->num_particps;
  particp_id_length = start_2pc->particp_id_length;

  block_particps_ids = malloc (particp_id_length * num_particps);
  if (block_particps_ids == NULL)
    {
      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_recovery_analysis_info");
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  LOG_READ_ADD_ALIGN (thread_p, sizeof (*start_2pc), log_lsa, log_page_p);
  LOG_READ_ALIGN (thread_p, log_lsa, log_page_p);

  /* Read in the participants info. block from the log */
  logpb_copy_from_log (thread_p, (char *) block_particps_ids, particp_id_length * num_particps, log_lsa, log_page_p);

  /* Initialize the coordinator information */
  if (log_2pc_alloc_coord_info (tdes, num_particps, particp_id_length, block_particps_ids) == NULL)
    {
      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_recovery_analysis_info");
      return ER_FAILED;
    }

  /* Initialize the Acknowledgement vector to false since we do not know what acknowledgments have already been
   * received. we need to continue reading the log */
#ifdef LOG_2PC_ACK_RECV_REQUIRED
  i = sizeof (bool) * tdes->coord->num_particps;
  tdes->coord->ack_received = (bool *) calloc (i);
  if (tdes->coord->ack_received == NULL)
    {
      log_2pc_free_coord_info (tdes);
      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_recovery_analysis_info");
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  if (*ack_count > 0 && ack_list != NULL)
    {
      /*
       * Some participant acknowledgements have already been
       * received. Copy this acknowledgement into the transaction
       * descriptor.
       */
      for (i = 0; i < *ack_count; i++)
	{
	  if (ack_list[i] > tdes->coord->num_particps)
	    {
	      er_log_debug (ARG_FILE_LINE, "log_2pc_recovery_analysis_info:" " SYSTEM ERROR for log located at %lld|%d",
			    log_lsa->pageid, log_lsa->offset);
	    }
	  else
	    {
	      tdes->coord->ack_received[ack_list[i]] = true;
	    }
	}
      free_and_init (ack_list);
      *ack_count = 0;
    }
#endif

  return NO_ERROR;
}

/*
 * log_2pc_expand_ack_list -
 *
 * return:
 *
 *   ack_list(in/out):
 *   ack_count(in/out):
 *   size_ack_list(in/out):
 *
 * Note:
 */
static int *
log_2pc_expand_ack_list (THREAD_ENTRY * thread_p, int *ack_list, int *ack_count, int *size_ack_list)
{
  int size;

  if ((*ack_count + 1) > (*size_ack_list))
    {
      /* allocate space */
      if (*size_ack_list == 0)
	{
	  /*
	   * Initialize the temporary area. Assume no more than 10
	   * participants
	   */
	  *ack_count = 0;
	  *size_ack_list = 10;

	  size = (*size_ack_list) * sizeof (int);
	  ack_list = (int *) malloc (size);
	  if (ack_list == NULL)
	    {
	      /* Out of memory */
	      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_recovery_analysis_info");
	      return NULL;
	    }
	}
      else
	{
	  /* expand ack list by 30% */
	  *size_ack_list = ((int) (((float) (*size_ack_list) * 1.30) + 0.5));
	  size = (*size_ack_list) * sizeof (int);
	  ack_list = (int *) realloc (ack_list, size);
	  if (ack_list == NULL)
	    {
	      /* Out of memory */
	      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_recovery_analysis_info");
	      return NULL;
	    }
	}
    }

  return ack_list;
}

/*
 * log_2pc_recovery_recv_ack -
 *
 * return:
 *
 *   lsa(in/out):
 *   log_page_p(in/out):
 *   ack_list(in/out):
 *   ack_count(in/out):
 *
 * Note:
 */
static void
log_2pc_recovery_recv_ack (THREAD_ENTRY * thread_p, LOG_LSA * log_lsa, LOG_PAGE * log_page_p, int *ack_list,
			   int *ack_count)
{
  LOG_REC_2PC_PARTICP_ACK *received_ack;	/* A 2PC recv decision ack */

  LOG_READ_ADD_ALIGN (thread_p, sizeof (LOG_RECORD_HEADER), log_lsa, log_page_p);
  LOG_READ_ADVANCE_WHEN_DOESNT_FIT (thread_p, sizeof (*received_ack), log_lsa, log_page_p);
  received_ack = ((LOG_REC_2PC_PARTICP_ACK *) ((char *) log_page_p->area + log_lsa->offset));

  ack_list[*ack_count] = received_ack->particp_index;
  (*ack_count)++;
}

/*
 * log_2pc_recovery_analysis_record -
 *
 * return:
 *
 *   record_type(in):
 *   tdes(in/out):
 *   lsa(in/out):
 *   log_page_p(in/out):
 *   ack_list(in/out):
 *   ack_count(in/out):
 *   size_ack_list(in/out):
 *   search_2pc_prepare(in/out):
 *   search_2pc_start(in/out):
 *
 * Note:
 */
static int
log_2pc_recovery_analysis_record (THREAD_ENTRY * thread_p, LOG_RECTYPE record_type, LOG_TDES * tdes, LOG_LSA * log_lsa,
				  LOG_PAGE * log_page_p, int **ack_list, int *ack_count, int *size_ack_list,
				  bool * search_2pc_prepare, bool * search_2pc_start)
{
  switch (record_type)
    {
    case LOG_2PC_PREPARE:
      if (*search_2pc_prepare)
	{
	  log_2pc_recovery_prepare (thread_p, tdes, log_lsa, log_page_p);
	  *search_2pc_prepare = false;
	}
      break;

    case LOG_2PC_START:
      if (*search_2pc_start)
	{
	  if (log_2pc_recovery_start (thread_p, tdes, log_lsa, log_page_p, *ack_list, ack_count) == NO_ERROR)
	    {
	      *search_2pc_start = false;
	    }
	}
      break;

    case LOG_2PC_RECV_ACK:
      /*
       * Coordiantor site: The distributed transaction is in the
       * second phase of the 2PC, that is, coordinator has notfied
       * the decision to participants and some of them as acknowledge
       * the execution of the decsion.
       */
      if (*search_2pc_start && LOG_ISTRAN_2PC_IN_SECOND_PHASE (tdes))
	{
	  *ack_list = log_2pc_expand_ack_list (thread_p, *ack_list, ack_count, size_ack_list);
	  log_2pc_recovery_recv_ack (thread_p, log_lsa, log_page_p, *ack_list, ack_count);
	}
      break;

    case LOG_COMPENSATE:
    case LOG_RUN_POSTPONE:
    case LOG_COMMIT_WITH_POSTPONE:
    case LOG_COMMIT_WITH_POSTPONE_OBSOLETE:
    case LOG_2PC_COMMIT_DECISION:
    case LOG_2PC_ABORT_DECISION:
    case LOG_2PC_COMMIT_INFORM_PARTICPS:
    case LOG_2PC_ABORT_INFORM_PARTICPS:
      /* Skip over this log record types */
      break;

    case LOG_SYSOP_ATOMIC_START:
    case LOG_DUMMY_OVF_RECORD:
    case LOG_DUMMY_GENERIC:
    case LOG_SUPPLEMENTAL_INFO:
    case LOG_DUMMY_OOS_RECORD:
    case LOG_DUMMY_WSET_LABEL:
      /* Skip over these too. A prepared branch that crashed in the middle of its rollback has such records after its
       * LOG_2PC_PREPARE: for instance, undoing a page allocation logs LOG_SYSOP_ATOMIC_START. */
      break;

    case LOG_UNDOREDO_DATA:
    case LOG_DIFF_UNDOREDO_DATA:
    case LOG_UNDO_DATA:
    case LOG_REDO_DATA:
    case LOG_MVCC_UNDOREDO_DATA:
    case LOG_MVCC_DIFF_UNDOREDO_DATA:
    case LOG_MVCC_UNDO_DATA:
    case LOG_MVCC_REDO_DATA:
    case LOG_DBEXTERN_REDO_DATA:
    case LOG_DUMMY_HEAD_POSTPONE:
    case LOG_POSTPONE:
    case LOG_SAVEPOINT:
    case LOG_COMMIT:
    case LOG_ABORT:
    case LOG_SYSOP_START_POSTPONE:
    case LOG_SYSOP_END:
    case LOG_START_CHKPT:
    case LOG_END_CHKPT:
    case LOG_DUMMY_CRASH_RECOVERY:
    case LOG_REPLICATION_DATA:
    case LOG_REPLICATION_STATEMENT:
    case LOG_END_OF_LOG:
      /*
       * Either the prepare to commit or start 2PC record should
       * have already been found by now. Otherwise, it is likely that the
       * transaction is not a distributed transaction that has loose end
       * client actions
       */
      if (*search_2pc_start == false)
	{
	  *search_2pc_prepare = false;
	}
      else if (*search_2pc_prepare == false)
	{
	  *search_2pc_start = false;
	}

      break;

    case LOG_SMALLER_LOGREC_TYPE:
    case LOG_LARGER_LOGREC_TYPE:
    default:
#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE, "log_2pc_recovery_analysis_info:" " Unknown record type = %d May be a system error",
		    log_rec->type);
#endif /* CUBRID_DEBUG */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, log_lsa->pageid);
      return ER_LOG_PAGE_CORRUPTED;
    }

  return NO_ERROR;
}

/*
 * log_2pc_recovery_analysis_info - FIND 2PC information of given transaction
 *                                 upto the given lsa address of transaction
 *
 * return: nothing
 *
 *   tdes(in/out): State structure of transaction of the log record
 *   upto_chain_lsa(in): Stop at this lsa of the transaction (This lsa MUST
 *                  be of the given transaction
 *
 * NOTE:Obtain 2PC information of the given transaction up to the
 *              given lsa address. This function is needed at the end of the
 *              recovery analysis phase for transaction that were active at
 *              the time of the crash and at the time of a checkpoint log
 *              record. The upto_chain_lsa address is the undo_tail address of
 *              the transaction at the moment of the checkpoint log record.
 *              We should point out that a checkpoint log record does not
 *              contain all information related to 2PC due to the big space
 *              overhead (e.g., locks) and the closenest to the end of the
 *              transaction. The rest of the 2PC information of this
 *              transaction is read by the redo phase of the recovery process.
 */
void
log_2pc_recovery_analysis_info (THREAD_ENTRY * thread_p, log_tdes * tdes, LOG_LSA * upto_chain_lsa)
{
  LOG_RECORD_HEADER *log_rec;	/* Pointer to log record */
  char log_pgbuf[IO_MAX_PAGE_SIZE + MAX_ALIGNMENT], *aligned_log_pgbuf;
  LOG_PAGE *log_page_p = NULL;	/* Log page pointer where LSA is located */
  LOG_LSA lsa;
  LOG_LSA prev_tranlsa;		/* prev LSA of transaction */
  bool search_2pc_prepare = false;
  bool search_2pc_start = false;
  int ack_count = 0;
  int *ack_list = NULL;
  int size_ack_list = 0;

  aligned_log_pgbuf = PTR_ALIGN (log_pgbuf, MAX_ALIGNMENT);

  if (!LOG_ISTRAN_2PC (tdes))
    {
      return;
    }

  /* For a transaction that was prepared to commit at the time of the crash, make sure that its global transaction
   * identifier is obtained from the log and that the update_type locks that were acquired before the time of the crash
   * are reacquired. */

  if (tdes->gtrid == LOG_2PC_NULL_GTRID)
    {
      search_2pc_prepare = true;
    }

  /* If this is a coordinator transaction performing 2PC and voting record has not been read from the log in the
   * recovery redo phase, read the voting record and any acknowledgement records logged for this transaction */

  if (tdes->coord == NULL)
    {
      search_2pc_start = true;
    }

  /*
   * Follow the undo tail chain starting at upto_chain_tail finding all
   * 2PC related information
   */
  log_page_p = (LOG_PAGE *) aligned_log_pgbuf;

  LSA_COPY (&prev_tranlsa, upto_chain_lsa);
  while (!LSA_ISNULL (&prev_tranlsa) && (search_2pc_prepare || search_2pc_start))
    {
      LSA_COPY (&lsa, &prev_tranlsa);
      if ((logpb_fetch_page (thread_p, &lsa, LOG_CS_FORCE_USE, log_page_p)) != NO_ERROR)
	{
	  logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_2pc_recovery_analysis_info");
	  break;
	}

      while (prev_tranlsa.pageid == lsa.pageid && (search_2pc_prepare || search_2pc_start))
	{
	  lsa.offset = prev_tranlsa.offset;

	  log_rec = LOG_GET_LOG_RECORD_HEADER (log_page_p, &lsa);
	  LSA_COPY (&prev_tranlsa, &log_rec->prev_tranlsa);

	  if (log_2pc_recovery_analysis_record
	      (thread_p, log_rec->type, tdes, &lsa, log_page_p, &ack_list, &ack_count, &size_ack_list,
	       &search_2pc_prepare, &search_2pc_start) != NO_ERROR)
	    {
	      LSA_SET_NULL (&prev_tranlsa);
	    }
	  free_and_init (ack_list);
	}			/* while */
    }				/* while */

  /* Check for error conditions */
  if (tdes->state == TRAN_UNACTIVE_2PC_PREPARE && tdes->gtrid == LOG_2PC_NULL_GTRID)
    {
#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE,
		    "log_2pc_recovery_analysis_info:" " SYSTEM ERROR... Either the LOG_2PC_PREPARE/LOG_2PC_START\n"
		    " log record was not found for participant of distributed" " trid = %d with state = %s", tdes->trid,
		    log_state_string (tdes->state));
#endif /* CUBRID_DEBUG */
    }

  /*
   * Now the client should attach to this prepared transaction and
   * provide the decision (commit/abort). Until then this thread
   * is suspended.
   */

  if (search_2pc_start)
    {
      /*
       * A 2PC start log record was not found for the coordinator
       */
      if (tdes->state != TRAN_UNACTIVE_2PC_PREPARE)
	{
#if defined(CUBRID_DEBUG)
	  er_log_debug (ARG_FILE_LINE,
			"log_2pc_recovery_analysis_info:" " SYSTEM ERROR... The LOG_2PC_START log record was"
			" not found for coordinator of distributed trid = %d" " with state = %s", tdes->trid,
			log_state_string (tdes->state));
#endif /* CUBRID_DEBUG */
	}
    }
}

/*
 * log_2pc_recovery_collecting_participant_votes -
 *
 * return: nothing
 *
 *   tdes(in/out): State structure of transaction of the log record
 *
 * Note:
 */
static void
log_2pc_recovery_collecting_participant_votes (THREAD_ENTRY * thread_p, LOG_TDES * tdes)
{
  /*
   * This is a participant which has not decided the fate of the
   * distributed transaction. Abort the transaction
   */
  log_2pc_append_decision (thread_p, tdes, LOG_2PC_ABORT_DECISION);

  /* Let it fall thru the TRAN_UNACTIVE_2PC_ABORT_DECISION case */
  log_2pc_recovery_abort_decision (thread_p, tdes);
}

/*
 * log_2pc_recovery_abort_decision -
 *
 * return: nothing
 *
 *   tdes(in/out): State structure of transaction of the log record
 *
 * Note:
 */
static void
log_2pc_recovery_abort_decision (THREAD_ENTRY * thread_p, LOG_TDES * tdes)
{
  TRAN_STATE state;

  /*
   * An abort decision has already been taken and the system crash
   * during the local abort. Retry it
   */

  /*
   * The transaction has been declared as 2PC abort. We can execute
   * the LOCAL ABORT AND THE REMOTE ABORTS IN PARALLEL, however our
   * communication subsystem does not support asynchronous communication
   * types. The abort of the participants is done after the local
   * abort is completed.
   */

  /* Save the state.. so it can be reverted to the 2pc state .. */
  state = tdes->state;

  /* 2PC protocol does not support RETAIN LOCK */
  (void) log_abort_local (thread_p, tdes, false);

  if (tdes->state == TRAN_UNACTIVE_ABORTED)
    {
      tdes->state = state;	/* Revert to 2PC state... */
    }

  /* Try to reconnect to participants that have not sent ACK. yet */

  /*
   * If the following function fails, the transaction will be dangling and we
   * need to retry sending the decision at another point.
   * We have already decided and log the decision in the log file.
   * Note: In CCI_XA, recovery is done via _db_global_tran catalog; this function is not called.
   */
  (void) log_2pc_send_abort_decision (thread_p, tdes->gtrid, tdes->coord->num_particps,
				      tdes->coord->block_particps_ids);
  /* Check if all the acknowledgements have been received */
  (void) log_complete_for_2pc (thread_p, tdes, LOG_ABORT, LOG_DONT_NEED_NEWTRID);
}

/*
 * log_2pc_recovery_commit_decision -
 *
 * return: nothing
 *
 *   tdes(in/out): State structure of transaction of the log record
 *
 * Note:
 */
static void
log_2pc_recovery_commit_decision (THREAD_ENTRY * thread_p, LOG_TDES * tdes)
{
  TRAN_STATE state;


  /* Save the state.. so it can be reverted to the 2pc state .. */
  state = tdes->state;

  /* First perform local commit; 2PC protocol does not support RETAIN LOCK */
  (void) log_commit_local (thread_p, tdes, false, false);
  tdes->state = state;		/* Revert to 2PC state... */

  /*
   * If the following function fails, the transaction will be dangling and we
   * need to retry sending the decision at another point.
   * We have already decided and log the decision in the log file.
   */

  (void) log_2pc_send_commit_decision (thread_p, tdes->gtrid, tdes->coord->num_particps,
				       tdes->coord->block_particps_ids);
  /* Check if all the acknowledgments have been received */
  (void) log_complete_for_2pc (thread_p, tdes, LOG_COMMIT, LOG_DONT_NEED_NEWTRID);
}

/*
 * log_2pc_recovery_committed_informing_participants -
 *
 * return: nothing
 *
 *   tdes(in/out): State structure of transaction of the log record
 *
 * Note:
 */
static void
log_2pc_recovery_committed_informing_participants (THREAD_ENTRY * thread_p, LOG_TDES * tdes)
{
  /*
   * Broadcast the commit to the participants that has not sent an
   * acknowledgement yet.
   *
   * If the following function fails, the transaction will be
   * dangling and we need to retry sending the decision at another
   * point.
   * We have already decided and log the decision in the log file.
   */
  (void) log_2pc_send_commit_decision (thread_p, tdes->gtrid, tdes->coord->num_particps,
				       tdes->coord->block_particps_ids);
  (void) log_complete_for_2pc (thread_p, tdes, LOG_COMMIT, LOG_DONT_NEED_NEWTRID);
}

/*
 * log_2pc_recovery_aborted_informing_participants -
 *
 * return: nothing
 *
 *   tdes(in/out): State structure of transaction of the log record
 *
 * Note:
 */
static void
log_2pc_recovery_aborted_informing_participants (THREAD_ENTRY * thread_p, LOG_TDES * tdes)
{
  /*
   * Broadcast the abort to the participants that has not sent an
   * acknowledgement yet.
   *
   * If the following function fails, the transaction will be
   * dangling and we need to retry sending the decision at another
   * point.
   * We have already decided and log the decision in the log file.
   * Note: In CCI_XA, recovery is done via _db_global_tran catalog; catalog update is not done here.
   */
  (void) log_2pc_send_abort_decision (thread_p, tdes->gtrid, tdes->coord->num_particps,
				      tdes->coord->block_particps_ids);
  (void) log_complete_for_2pc (thread_p, tdes, LOG_ABORT, LOG_DONT_NEED_NEWTRID);
}

/*
 * log_2pc_recovery - TRY TO FINISH TRANSACTIONS THAT WERE IN THE 2PC PROTOCOL
 *                   AT THE TIME OF CRASH
 *
 * return: nothing
 *
 * NOTE:This function tries to finish up the transactions that were
 *              in the two phase commit protocol at the time of the crash.
 */
void
log_2pc_recovery (THREAD_ENTRY * thread_p)
{
  LOG_TDES *tdes;		/* Transaction descriptor */
  int i;

  /*
   * Try to finish distributed transaction that are in the uncertain phase
   * of the two phase commit
   */

  for (i = 0; i < log_Gl.trantable.num_total_indices; i++)
    {
      tdes = LOG_FIND_TDES (i);

      if (tdes == NULL || tdes->trid == NULL_TRANID || !LOG_ISTRAN_2PC (tdes))
	{
	  continue;
	}

      LOG_SET_CURRENT_TRAN_INDEX (thread_p, i);

      /* a recovered transaction does not tell which catalogs it changed, so its commit moves the authorization epoch */
      tdes->auth_modified = true;

      switch (tdes->state)
	{
	case TRAN_UNACTIVE_2PC_COLLECTING_PARTICIPANT_VOTES:
#ifndef CCI_XA
	  log_2pc_recovery_collecting_participant_votes (thread_p, tdes);
#endif
	  break;

	case TRAN_UNACTIVE_2PC_ABORT_DECISION:
#ifndef CCI_XA
	  log_2pc_recovery_abort_decision (thread_p, tdes);
#endif
	  break;

	case TRAN_UNACTIVE_2PC_COMMIT_DECISION:
#ifndef CCI_XA
	  log_2pc_recovery_commit_decision (thread_p, tdes);
#endif
	  break;

	case TRAN_UNACTIVE_WILL_COMMIT:
	case TRAN_UNACTIVE_COMMITTED_WITH_POSTPONE:
	  /*
	   * All the local postpone actions had been completed; there are
	   * not any client postpone actions. Thus, we can inform the
	   * participants at this time.
	   */

	  tdes->state = TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS;
	  /*
	   * Let it fall thru the
	   * TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS case
	   */

	  [[fallthrough]];

	case TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS:
	  log_2pc_recovery_committed_informing_participants (thread_p, tdes);
	  break;

	case TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS:
	  log_2pc_recovery_aborted_informing_participants (thread_p, tdes);
	  break;

	case TRAN_RECOVERY:
	case TRAN_ACTIVE:
	case TRAN_UNACTIVE_COMMITTED:
	case TRAN_UNACTIVE_TOPOPE_COMMITTED_WITH_POSTPONE:
	case TRAN_UNACTIVE_ABORTED:
	case TRAN_UNACTIVE_UNILATERALLY_ABORTED:
	case TRAN_UNACTIVE_2PC_PREPARE:
	case TRAN_UNACTIVE_UNKNOWN:
	  break;
	}
    }
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * log_is_tran_in_2pc - IS TRANSACTION IN THE MIDDLE OF 2PC ?
 *
 * return:
 *
 * NOTE: This function finds if the transaction indicated by tran_index
 *              is in prepare to commit state (i.e., it is waiting for either
 *              commit or abort from its coordiantor).
 */
bool
log_is_tran_in_2pc (THREAD_ENTRY * thread_p)
{
  LOG_TDES *tdes;		/* Transaction descriptor */
  int tran_index;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      return false;
    }

  return (LOG_ISTRAN_2PC (tdes));
}
#endif

/*
 * log_2pc_is_tran_distributed - IS THIS A COORDINATOR OF A DISTRIBUTED TRANSACTION
 *
 * return:
 *
 *   tdes(in): Transaction descriptor
 *
 * NOTE:Is this the coordinator of a distributed transaction ? If it
 *              is, coordinator information is initialized by this function.
 */
bool
log_2pc_is_tran_distributed (log_tdes * tdes)
{
  int num_particps = 0;		/* Number of participating sites */
  int particp_id_length;	/* Length of a particp_id */
  void *block_particps_ids;	/* A block of participant identifiers */

  if (tdes->coord != NULL)
    {
      return true;
    }

  num_particps = log_2pc_get_num_participants (&particp_id_length, &block_particps_ids);
  if (num_particps > 0)
    {
      /* This is a distributed transaction and our site is the coordinator */

      /* If the coordinator info has not been recorded in the tdes, do it now */
      (void) log_2pc_alloc_coord_info (tdes, num_particps, particp_id_length, block_particps_ids);
    }

  return (tdes->coord != NULL);
}

/*
 * log_2pc_clear_and_is_tran_distributed - FIND IF TRANSACTION IS DISTRIBUTED AFTER
 *                               CLEARING OLD COORDINATOR INFORMATION.
 *
 * return:
 *
 *   tdes(in): Transaction descriptor
 *
 * NOTE: Clear coordinator information about participants. Then, check
 *              if the transaction is distributed..and cache any related
 *              information.
 *              This function is used during commit/abort time to make sure
 *              we have all participants. This is needed since CUBRID does
 *              not inform me of new participants.
 */
bool
log_2pc_clear_and_is_tran_distributed (log_tdes * tdes)
{
  log_2pc_free_coord_info (tdes);
  return log_2pc_is_tran_distributed (tdes);
}

#ifdef CCI_XA
/*
 *       	 DBLink participants of a prepared transaction (CBRD-28901)
 *
 * A transaction with DBLink participants that prepares for an outside coordinator (PREPARE TO COMMIT, xa_prepare)
 * prepares its participants first and keeps their _db_global_tran rows (log_2pc_commit_first_phase ()). Its commit or
 * rollback, which may come after a restart and from another session, finds them in those rows and hands them the
 * decision.
 */

/* dblink_global_tran_scan_gtrid () callback: add the participant of a row to a LOG_2PC_DBLINK_PREPARED */
static bool
log_2pc_dblink_collect_row (const DBLINK_GLOBAL_TRAN_ROW * row_data, void *arg)
{
  LOG_2PC_DBLINK_PREPARED *prepared = (LOG_2PC_DBLINK_PREPARED *) arg;
  DBLINK_CONN_INFO *participants = (DBLINK_CONN_INFO *) prepared->participants;
  DBLINK_CONN_INFO *participant;

  if (prepared->count == prepared->capacity)
    {
      int capacity = (prepared->capacity == 0) ? 4 : prepared->capacity * 2;

      participants = (DBLINK_CONN_INFO *) realloc (participants, capacity * sizeof (DBLINK_CONN_INFO));
      if (participants == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, capacity * sizeof (DBLINK_CONN_INFO));
	  prepared->error = ER_OUT_OF_VIRTUAL_MEMORY;
	  return false;
	}
      prepared->participants = participants;
      prepared->capacity = capacity;
    }

  participant = &participants[prepared->count++];
  memset (participant, 0, sizeof (DBLINK_CONN_INFO));
  participant->conn_handle = row_data->bqual;
  participant->global_tran_oid = row_data->oid;
  snprintf (participant->conn_url, sizeof (participant->conn_url), "%s", row_data->conn_url);
  snprintf (participant->user_name, sizeof (participant->user_name), "%s", row_data->user_name);
  snprintf (participant->password, sizeof (participant->password), "%s", row_data->password);

  return true;
}

/*
 * log_2pc_dblink_collect_prepared - read the DBLink participants of a prepared transaction that is about to end
 *
 * return: nothing; prepared->count is 0 when there is none, or when they cannot be read
 *
 *   tdes(in): the transaction, before its local commit or abort
 *   prepared(out): its participants; give it to log_2pc_dblink_end_prepared () afterwards
 *
 * Note: Read before the transaction ends: its rows read 'C' only inside it, and the abort turns them back into 'P'.
 *	 Rows that cannot be read are not lost: the next restart delivers what they read then (a 'C' of a committed
 *	 transaction, or the abort of a 'P').
 *	 A transaction whose own prepare failed after its participants prepared (log_2pc_prepare_global_tran ()) is
 *	 still active, and its participants have left its DBLink list already: it is read the same way.
 *	 Only the rows the transaction wrote itself are read, not every row of its gtrid: the rows of an earlier
 *	 transaction with the same gtrid may still wait for their decision (dblink_global_tran_scan_own_rows ()).
 *	 A transaction that wrote no row (no DBLink participant, or log_2pc_commit_first_phase () ended its rows)
 *	 reads none.
 */
void
log_2pc_dblink_collect_prepared (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_2PC_DBLINK_PREPARED * prepared)
{
  memset (prepared, 0, sizeof (LOG_2PC_DBLINK_PREPARED));
  prepared->gtrid = LOG_2PC_NULL_GTRID;

  if (tdes->gtrid == LOG_2PC_NULL_GTRID || !(LOG_ISTRAN_2PC_PREPARE (tdes) || LOG_ISTRAN_ACTIVE (tdes))
      || !MVCCID_IS_VALID (tdes->mvccinfo.id))
    {
      /* without an MVCCID the transaction wrote no row. An SA_MODE transaction has no MVCCID, and SA_MODE refuses
       * to prepare a transaction with DBLink participants (log_2pc_prepare_global_tran ()). */
      return;
    }

  prepared->gtrid = tdes->gtrid;
  if (dblink_global_tran_scan_own_rows (thread_p, tdes->gtrid, tdes->mvccinfo.id, log_2pc_dblink_collect_row,
					prepared) != NO_ERROR || prepared->error != NO_ERROR)
    {
      er_log_debug (ARG_FILE_LINE, "log_2pc_dblink_collect_prepared: gtrid = %d, the participants are left to the"
		    " next restart: error %d\n", tdes->gtrid, er_errid ());
      prepared->count = 0;
      /* the commit or abort itself goes on */
      er_clear ();
    }
}

/*
 * log_2pc_dblink_end_prepared - hand the outcome of a prepared transaction to its DBLink participants
 *
 * return: nothing
 *
 *   tdes(in): the transaction, after its local commit and before log_complete (), or after log_complete () of its
 *	       abort
 *   prepared(in/out): from log_2pc_dblink_collect_prepared (); freed here
 *   state(in): what the local commit or abort ended with
 *
 * Note: The decision must be durable before a participant gets it. A commit is, once its commit record is flushed.
 *	 An abort is only once its abort record is: before, a crash brings the transaction back prepared, and the
 *	 outside coordinator could still commit it while the participants have rolled back. log_complete () writes the
 *	 abort record, so the abort comes here after it.
 */
void
log_2pc_dblink_end_prepared (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_2PC_DBLINK_PREPARED * prepared,
			     TRAN_STATE state)
{
  if (prepared->count > 0)
    {
      if (state == TRAN_UNACTIVE_COMMITTED)
	{
	  /* The daemon delivers COMMIT as soon as it is queued. With async_commit a crash could still roll the
	   * transaction back, and the 'C' rows with it, while the participants have committed: flush the commit
	   * first, as log_2pc_commit_first_phase () does. */
	  logpb_flush_log_for_wal (thread_p, &tdes->tail_lsa);
	  log_2pc_dblink_deliver_decision (thread_p, tdes, prepared->gtrid, true, prepared->count,
					   (DBLINK_CONN_INFO *) prepared->participants);
	}
      else if (state == TRAN_UNACTIVE_ABORTED)
	{
	  /* the abort record of log_complete (): a crash after this point finds the transaction aborted, and its rows
	   * back at 'P', which the restart turns into an abort */
	  logpb_force_flush_pages (thread_p);
	  FI_TEST (thread_p, FI_TEST_DBLINK_2PC_CRASH_BEFORE_ABORT_DELIVERY, 0);
	  log_2pc_dblink_deliver_decision (thread_p, tdes, prepared->gtrid, false, prepared->count,
					   (DBLINK_CONN_INFO *) prepared->participants);
	}
      /* else: the transaction did not end; its rows stay for the outcome it gets later */
    }

  if (prepared->participants != NULL)
    {
      free_and_init (prepared->participants);
    }
  prepared->count = 0;
  prepared->capacity = 0;
}

/*
 * log_2pc_is_prepared_mvccid - is the transaction of this MVCCID prepared on this server ?
 *
 * return: true if so
 *
 *   mvccid(in): the MVCCID of the transaction that wrote a _db_global_tran row
 *
 * Note: Asks by MVCCID, not by gtrid: a row of an earlier transaction with the same gtrid as a prepared one is not
 *	 that transaction's, and waits for nothing (see dblink_global_tran_scan_own_rows ()). Recovery gives a
 *	 prepared transaction its MVCCID back (log_2pc_restore_mvccid_from_locks ()).
 */
bool
log_2pc_is_prepared_mvccid (THREAD_ENTRY * thread_p, MVCCID mvccid)
{
  LOG_TDES *tdes;
  int i;
  bool found = false;

  if (!MVCCID_IS_VALID (mvccid))
    {
      return false;
    }

  TR_TABLE_CS_ENTER (thread_p);
  for (i = 0; i < log_Gl.trantable.num_total_indices; i++)
    {
      tdes = LOG_FIND_TDES (i);
      if (tdes != NULL && tdes->trid != NULL_TRANID && tdes->mvccinfo.id == mvccid && LOG_ISTRAN_2PC_PREPARE (tdes))
	{
	  found = true;
	  break;
	}
    }
  TR_TABLE_CS_EXIT (thread_p);

  return found;
}
#endif /* CCI_XA */

/*
 *       		 tranlist --global
 */

/* Text of a gtrid or bqual of an XID: decimal for a 4-byte value (what DBLink sends), "0x" + hex otherwise */
#define LOG_2PC_XID_TEXT_SIZE (2 + 2 * 64 + 1)
#define LOG_2PC_PROGRAM_NAME_SIZE 256

/* A transaction in 2PC on this server, copied under the transaction table critical section */
typedef struct log_2pc_branch_snapshot LOG_2PC_BRANCH_SNAPSHOT;
struct log_2pc_branch_snapshot
{
  int tran_index;
  int state;
  int gtrid;			/* local global transaction id of the branch */
  int loose_end;
  int restored;
  int process_id;
  int format_id;		/* XID format id; valid only if gtrid_text is not empty */
  int heuristic_decision;	/* 'C' or 'A' while killtran ends it, 0 otherwise */
  INT64 prepare_time;
  char gtrid_text[LOG_2PC_XID_TEXT_SIZE];
  char bqual_text[LOG_2PC_XID_TEXT_SIZE];
  char db_user[DB_MAX_USER_LENGTH + 1];
  char host_name[CUB_MAXHOSTNAMELEN];
  char program_name[LOG_2PC_PROGRAM_NAME_SIZE];
};

/* A participant of a transaction this server coordinates, while the transaction runs its 2PC */
typedef struct log_2pc_coord_snapshot LOG_2PC_COORD_SNAPSHOT;
struct log_2pc_coord_snapshot
{
  int tran_index;
  int state;
  int gtrid;
  int bqual;
  char conn_url[MAX_LEN_CONNECTION_URL + 1];
  char user_name[DB_MAX_USER_LENGTH + 1];
};

/*
 * log_2pc_is_branch_tdes - Is the transaction a branch of a global transaction in 2PC?
 *
 *   tdes(in): transaction descriptor
 *
 * NOTE: a local commit also passes TRAN_UNACTIVE_WILL_COMMIT (and TRAN_UNACTIVE_COMMITTED_WITH_POSTPONE), which
 *       LOG_ISTRAN_2PC () counts as 2PC; a branch always has a gtrid (prepare refuses a transaction without one).
 */
static bool
log_2pc_is_branch_tdes (const log_tdes * tdes)
{
  return tdes->gtrid != LOG_2PC_NULL_GTRID && LOG_ISTRAN_2PC (tdes);
}

/*
 * log_2pc_format_xid - Read the XID that the broker (CAS) stores as the global transaction information of an XA
 *                      branch: formatID, gtrid_length and bqual_length as longs, then the gtrid and bqual bytes.
 *
 *   info(in), length(in): the global transaction information
 *   branch(out): format_id, gtrid_text and bqual_text; gtrid_text stays empty if the information is not an XID
 *                (a 0-byte part of an XID is "0x", so an XID never leaves it empty)
 */
static void
log_2pc_format_xid (const char *info, int length, LOG_2PC_BRANCH_SNAPSHOT * branch)
{
  long header[3];		/* formatID, gtrid_length, bqual_length */
  long gtrid_length, bqual_length;

  branch->format_id = -1;
  branch->gtrid_text[0] = '\0';
  branch->bqual_text[0] = '\0';

  if (info == NULL || length < (int) sizeof (header))
    {
      return;
    }

  memcpy (header, info, sizeof (header));
  gtrid_length = header[1];
  bqual_length = header[2];
  if (gtrid_length < 0 || gtrid_length > 64 || bqual_length < 0 || bqual_length > 64
      || (long) sizeof (header) + gtrid_length + bqual_length > length)
    {
      return;
    }

  branch->format_id = (int) header[0];
  log_2pc_xid_part_text (info + sizeof (header), (int) gtrid_length, branch->gtrid_text, LOG_2PC_XID_TEXT_SIZE);
  log_2pc_xid_part_text (info + sizeof (header) + gtrid_length, (int) bqual_length, branch->bqual_text,
			 LOG_2PC_XID_TEXT_SIZE);
}

/*
 *       		 heuristic decisions (cubrid killtran)
 */

/* "<format id>:<gtrid>:<bqual>", each part as tranlist --global shows it */
#define LOG_2PC_XID_FULL_TEXT_SIZE (12 + 2 * LOG_2PC_XID_TEXT_SIZE)

/* Heuristic decisions kept until the coordinator's decision for the branch arrives or the DBA forgets them. Beyond
 * this many, the oldest one is dropped (and the drop is logged). */
#define LOG_2PC_MAX_HEURISTICS 256

/* A prepared branch that the DBA ended with cubrid killtran --commit-prepared or --rollback-prepared */
typedef struct log_2pc_heuristic LOG_2PC_HEURISTIC;
struct log_2pc_heuristic
{
  XID xid;
  char decision;		/* 'C' committed, 'A' rolled back */
  int tran_index;		/* the transaction index the branch had */
  INT64 decided_time;		/* msec */
  int conflict_count;		/* opposite decisions of the coordinator refused so far */
  INT64 last_conflict_time;	/* msec; 0 if none */
};

/* The heuristic decisions of this server run. They are kept in memory only: what the branch did (commit or rollback)
 * is logged as any other commit or rollback and survives a restart, but the record that compares it with the decision
 * of the coordinator does not. */
static LOG_2PC_HEURISTIC log_2pc_Heuristics[LOG_2PC_MAX_HEURISTICS];
static int log_2pc_Num_heuristics = 0;
static pthread_mutex_t log_2pc_Heuristic_mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * log_2pc_get_xid - Read the XID that the global transaction information of a branch holds
 *
 * return: true when it holds an XID
 *
 *   info(in), length(in): the global transaction information
 *   xid(out): the XID; data past the gtrid and bqual is zero
 */
static bool
log_2pc_get_xid (const void *info, int length, XID * xid)
{
  long header[3];		/* formatID, gtrid_length, bqual_length */

  memset (xid, 0, sizeof (XID));

  if (info == NULL || length < (int) sizeof (header))
    {
      return false;
    }

  memcpy (header, info, sizeof (header));
  if (header[1] < 0 || header[1] > MAXGTRIDSIZE || header[2] < 0 || header[2] > MAXBQUALSIZE
      || (long) sizeof (header) + header[1] + header[2] > length)
    {
      return false;
    }

  xid->formatID = header[0];
  xid->gtrid_length = header[1];
  xid->bqual_length = header[2];
  memcpy (xid->data, (const char *) info + sizeof (header), (size_t) (header[1] + header[2]));

  return true;
}

/*
 * log_2pc_is_same_xid - Are two XIDs the same branch?
 */
static bool
log_2pc_is_same_xid (const XID * xid1, const XID * xid2)
{
  return (xid1->formatID == xid2->formatID && xid1->gtrid_length == xid2->gtrid_length
	  && xid1->bqual_length == xid2->bqual_length
	  && memcmp (xid1->data, xid2->data, (size_t) (xid1->gtrid_length + xid1->bqual_length)) == 0);
}

/*
 * log_2pc_xid_text - Format an XID as "<format id>:<gtrid>:<bqual>", the notation of tranlist --global and of
 *                    cubrid killtran --xid
 */
static const char *
log_2pc_xid_text (const XID * xid, char *text, int text_size)
{
  char gtrid_text[LOG_2PC_XID_TEXT_SIZE], bqual_text[LOG_2PC_XID_TEXT_SIZE];

  log_2pc_xid_part_text (xid->data, (int) xid->gtrid_length, gtrid_text, (int) sizeof (gtrid_text));
  log_2pc_xid_part_text (xid->data + xid->gtrid_length, (int) xid->bqual_length, bqual_text, (int) sizeof (bqual_text));
  snprintf (text, text_size, "%ld:%s:%s", xid->formatID, gtrid_text, bqual_text);

  return text;
}

/*
 * log_2pc_decision_name - "commit" or "rollback"
 */
static const char *
log_2pc_decision_name (char decision)
{
  return (decision == 'C') ? "commit" : "rollback";
}

/*
 * log_2pc_remove_heuristic - Remove the nth heuristic decision; call it under log_2pc_Heuristic_mutex
 */
static void
log_2pc_remove_heuristic (int nth)
{
  assert (nth >= 0 && nth < log_2pc_Num_heuristics);

  memmove (&log_2pc_Heuristics[nth], &log_2pc_Heuristics[nth + 1],
	   (log_2pc_Num_heuristics - nth - 1) * sizeof (LOG_2PC_HEURISTIC));
  log_2pc_Num_heuristics--;
}

/*
 * log_2pc_add_heuristic - Keep the heuristic decision for an XID, before the branch ends
 *
 * Note: it is added before the branch commits or rolls back, so that a decision of the coordinator that arrives
 *       right after the branch ended finds it. The oldest decision makes room when there are too many.
 *       Every branch keeps a record of its own, also when another one has the same XID: branches of different
 *       coordinators can carry one XID, and the record of one must not hide the decision of the other
 *       (xlog_2pc_check_heuristic ()).
 */
static void
log_2pc_add_heuristic (const XID * xid, char decision, int tran_index)
{
  LOG_2PC_HEURISTIC *heuristic;
  char xid_text[LOG_2PC_XID_FULL_TEXT_SIZE], what[LOG_2PC_XID_FULL_TEXT_SIZE + 128];

  pthread_mutex_lock (&log_2pc_Heuristic_mutex);

  if (log_2pc_Num_heuristics >= LOG_2PC_MAX_HEURISTICS)
    {
      heuristic = &log_2pc_Heuristics[0];
      snprintf (what, sizeof (what), "the heuristic %s record of XID %s (the oldest of %d)",
		log_2pc_decision_name (heuristic->decision),
		log_2pc_xid_text (&heuristic->xid, xid_text, (int) sizeof (xid_text)), LOG_2PC_MAX_HEURISTICS);
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_FORGOTTEN, 1, what);
      log_2pc_remove_heuristic (0);
    }

  heuristic = &log_2pc_Heuristics[log_2pc_Num_heuristics++];
  heuristic->xid = *xid;
  heuristic->decision = decision;
  heuristic->tran_index = tran_index;
  heuristic->decided_time = (INT64) time (NULL) * 1000;
  heuristic->conflict_count = 0;
  heuristic->last_conflict_time = 0;

  pthread_mutex_unlock (&log_2pc_Heuristic_mutex);
}

/*
 * log_2pc_drop_heuristic - Remove the heuristic decision log_2pc_add_heuristic () added last for a branch
 */
static void
log_2pc_drop_heuristic (const XID * xid, int tran_index)
{
  int i;

  pthread_mutex_lock (&log_2pc_Heuristic_mutex);
  for (i = log_2pc_Num_heuristics - 1; i >= 0; i--)
    {
      if (log_2pc_Heuristics[i].tran_index == tran_index && log_2pc_is_same_xid (&log_2pc_Heuristics[i].xid, xid))
	{
	  log_2pc_remove_heuristic (i);
	  break;
	}
    }
  pthread_mutex_unlock (&log_2pc_Heuristic_mutex);
}

/*
 * xlog_2pc_heuristic_end - End a prepared transaction branch with a decision of the DBA (heuristic commit or rollback)
 *
 * return: NO_ERROR or error code
 *
 *   tran_index(in): transaction index of the branch, or NULL_TRAN_INDEX to find it by xid
 *   xid(in): XID of the branch, when tran_index is NULL_TRAN_INDEX
 *   gtrid(in): with tran_index, the global transaction id the branch must have (the one cubrid killtran showed
 *              before asking), or LOG_2PC_NULL_GTRID; a freed index can be taken by another branch meanwhile
 *   commit(in): commit the branch if true, roll it back if false
 *   new_tran_index(out): the transaction index the client runs under afterwards
 *
 * Note: cubrid killtran --commit-prepared / --rollback-prepared. The branch must be prepared and have no client: the
 *       client of an attached branch can still deliver the decision itself.
 *       The client of the request takes the branch over the way a coordinator delivering its decision does
 *       (log_2pc_attach_global_tran ()): its own transaction is rolled back and its transaction index freed, then the
 *       branch commits or rolls back as any XA branch, and the client goes on with the transaction index of the
 *       branch.
 *       A branch with an XID keeps the decision as a heuristic record (log_2pc_add_heuristic ()), so that a
 *       decision of the coordinator that disagrees with it is refused (xlog_2pc_check_heuristic ()) instead of
 *       being taken as delivered.
 */
int
xlog_2pc_heuristic_end (THREAD_ENTRY * thread_p, int tran_index, const XID * xid, int gtrid, bool commit,
			int *new_tran_index)
{
  LOG_TDES *client_tdes, *tdes, *target = NULL;
  XID tdes_xid, target_xid;
  bool target_has_xid = false;
  char target_text[LOG_2PC_XID_FULL_TEXT_SIZE + 32], xid_text[LOG_2PC_XID_FULL_TEXT_SIZE];
  char decision = commit ? 'C' : 'A';
  int num_matches = 0, client_tran_index, i;
  TRAN_STATE state;

  assert (new_tran_index != NULL);
  assert (tran_index != NULL_TRAN_INDEX || xid != NULL);

  *new_tran_index = NULL_TRAN_INDEX;

  if (tran_index != NULL_TRAN_INDEX)
    {
      snprintf (target_text, sizeof (target_text), "transaction index %d", tran_index);
    }
  else
    {
      snprintf (target_text, sizeof (target_text), "XID %s", log_2pc_xid_text (xid, xid_text, (int) sizeof (xid_text)));
    }

  client_tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  client_tdes = LOG_FIND_TDES (client_tran_index);
  if (client_tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, client_tran_index);
      return ER_LOG_UNKNOWN_TRANINDEX;
    }
  if (LOG_ISTRAN_2PC (client_tdes))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_CANNOT_ATTACH, 2, client_tdes->trid, LOG_2PC_NULL_GTRID);
      return ER_LOG_2PC_CANNOT_ATTACH;
    }

  TR_TABLE_CS_ENTER (thread_p);

  /* gtrinfo of other transactions is read under its lock */
  log_2pc_gtrinfo_lock ();
  for (i = 0; i < log_Gl.trantable.num_total_indices; i++)
    {
      tdes = log_Gl.trantable.all_tdes[i];
      if (tdes == NULL || tdes->trid == NULL_TRANID || tdes->tran_index == LOG_SYSTEM_TRAN_INDEX
	  || tdes->gtrid == LOG_2PC_NULL_GTRID || tdes->coord != NULL || !LOG_ISTRAN_2PC_PREPARE (tdes))
	{
	  continue;
	}

      if (tran_index != NULL_TRAN_INDEX)
	{
	  if (tdes->tran_index != tran_index || (gtrid != LOG_2PC_NULL_GTRID && tdes->gtrid != gtrid))
	    {
	      continue;
	    }
	  target_has_xid = log_2pc_get_xid (tdes->gtrinfo.info_data, tdes->gtrinfo.info_length, &target_xid);
	}
      else
	{
	  if (!log_2pc_get_xid (tdes->gtrinfo.info_data, tdes->gtrinfo.info_length, &tdes_xid)
	      || !log_2pc_is_same_xid (&tdes_xid, xid))
	    {
	      continue;
	    }
	  target_xid = tdes_xid;
	  target_has_xid = true;
	}

      num_matches++;
      target = tdes;
    }
  log_2pc_gtrinfo_unlock ();

  if (num_matches == 0)
    {
      TR_TABLE_CS_EXIT (thread_p);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_BRANCH_NOT_FOUND, 1, target_text);
      return ER_LOG_2PC_BRANCH_NOT_FOUND;
    }
  if (num_matches > 1)
    {
      /* only by XID: branches of different coordinators can carry the same one */
      TR_TABLE_CS_EXIT (thread_p);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_BRANCH_AMBIGUOUS, 2, num_matches, xid_text);
      return ER_LOG_2PC_BRANCH_AMBIGUOUS;
    }

  /* A branch with a client is not taken: that client can deliver the decision itself, and its connection would go on
   * with the transaction index taken from it. A request of a client is still running if it cannot be taken. */
  if (!target->isloose_end || !logtb_exec_try_take (thread_p, target))
    {
      int in_use_index = target->tran_index;

      TR_TABLE_CS_EXIT (thread_p);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_BRANCH_IN_USE, 2, target_text, in_use_index);
      return ER_LOG_2PC_BRANCH_IN_USE;
    }

  /* before the branch ends: a decision of the coordinator that comes right after it must find the record */
  if (target_has_xid)
    {
      log_2pc_add_heuristic (&target_xid, decision, target->tran_index);
      (void) log_2pc_xid_text (&target_xid, xid_text, (int) sizeof (xid_text));
    }
  else
    {
      snprintf (xid_text, sizeof (xid_text), "-");
    }

  tdes = target;
  tdes->heuristic_decision = decision;

  /* in the server error log, whatever the outcome; before the attach, so that it names the client of killtran */
  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_HEURISTIC_DECISION, 3, log_2pc_decision_name (decision),
	  xid_text, tdes->tran_index);
  er_clear ();

  (void) log_2pc_attach_client (thread_p, tdes, client_tdes);

  TR_TABLE_CS_EXIT (thread_p);

  *new_tran_index = tdes->tran_index;

  if (commit)
    {
      state = xtran_server_commit (thread_p, false);
      if (state == TRAN_UNACTIVE_COMMITTED || state == TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS)
	{
	  return NO_ERROR;
	}
      if (state == TRAN_UNACTIVE_ABORTED || state == TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS)
	{
	  /* The branch ended, but rolled back instead. xtran_server_commit () no longer does that for a prepared branch
	   * whose DBLink connection failed to end, but keep what the branch did as the heuristic record anyway, so that
	   * a commit of the coordinator for it is still refused, and report the failure to killtran. */
	  if (target_has_xid)
	    {
	      log_2pc_drop_heuristic (&target_xid, tdes->tran_index);
	      log_2pc_add_heuristic (&target_xid, 'A', tdes->tran_index);
	    }
	  if (er_errid () == NO_ERROR)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	    }
	  return er_errid ();
	}
    }
  else
    {
      state = xtran_server_abort (thread_p);
      if (state == TRAN_UNACTIVE_ABORTED || state == TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS)
	{
	  return NO_ERROR;
	}
    }

  /* the branch did not end as the DBA decided: do not refuse the decision of the coordinator for it */
  if (target_has_xid)
    {
      log_2pc_drop_heuristic (&target_xid, tdes->tran_index);
    }
  if (er_errid () == NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
    }
  return er_errid ();
}

/*
 * log_2pc_is_branch_ending - Does a transaction with the XID still go towards its end?
 *
 * return: true if a transaction other than the one of the caller has the XID and is not active
 *
 *   xid(in): XID of the branch
 *
 * Note: a branch leaves the list of prepared transactions (log_2pc_recovery_prepared ()) as soon as it starts to
 *       commit or to roll back, long before its end is durable: the commit log record is waited for after the state
 *       is TRAN_UNACTIVE_COMMITTED (log_change_tran_as_completed ()), and a rollback undoes the changes after the
 *       state is TRAN_UNACTIVE_ABORTED (log_abort_local ()). A crash until then brings the branch back prepared.
 *       The XID stays with the transaction until its end is complete: logtb_clear_tdes () clears it, together with
 *       the state, once the transaction gets a new transaction id (log_complete ()). So a transaction that still
 *       has the XID and is not active is a branch that has not ended yet: being prepared, prepared after the list
 *       was taken, or committing or rolling back.
 */
static bool
log_2pc_is_branch_ending (THREAD_ENTRY * thread_p, const XID * xid)
{
  LOG_TDES *tdes;
  XID tdes_xid;
  int my_tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  bool is_ending = false;
  int i;

  TR_TABLE_CS_ENTER_READ_MODE (thread_p);
  /* gtrinfo of other transactions is read under its lock */
  log_2pc_gtrinfo_lock ();
  for (i = 0; i < log_Gl.trantable.num_total_indices && !is_ending; i++)
    {
      tdes = log_Gl.trantable.all_tdes[i];
      if (tdes == NULL || tdes->tran_index == my_tran_index || tdes->tran_index == LOG_SYSTEM_TRAN_INDEX
	  || tdes->trid == NULL_TRANID || tdes->gtrid == LOG_2PC_NULL_GTRID || tdes->state == TRAN_ACTIVE)
	{
	  continue;
	}

      is_ending = (log_2pc_get_xid (tdes->gtrinfo.info_data, tdes->gtrinfo.info_length, &tdes_xid)
		   && log_2pc_is_same_xid (&tdes_xid, xid));
    }
  log_2pc_gtrinfo_unlock ();
  TR_TABLE_CS_EXIT (thread_p);

  return is_ending;
}

/*
 * xlog_2pc_check_heuristic - Check the decision of a coordinator for a branch that is no longer prepared here
 *
 * return: NO_ERROR, ER_LOG_2PC_DECISION_IN_FLIGHT or ER_LOG_2PC_HEURISTIC_MISMATCH
 *
 *   xid(in): XID of the branch
 *   commit(in): the decision of the coordinator
 *
 * Note: the CAS calls it when no prepared branch has the XID of a decision (fn_xa_end_tran ()). A branch that has
 *       not ended yet (log_2pc_is_branch_ending ()) is not past its decision: it comes back prepared after a crash,
 *       and the coordinator must keep the decision for it. It is refused with ER_LOG_2PC_DECISION_IN_FLIGHT, which
 *       the coordinator sends again later. That happens when the coordinator gave up waiting for the answer of the
 *       request that carries the decision (DBLINK_DECISION_WAIT_MSEC) and sends it again on a new connection.
 *       Without a heuristic
 *       decision for it the branch is past its decision, and the decision is taken as delivered, as before. With a
 *       heuristic decision that agrees, the decision is delivered and the record is no longer needed. One that
 *       disagrees is refused and the record kept: the coordinator keeps the decision and tries it again, which
 *       shows in its tranlist --global, until the DBA reconciles the data and forgets one of them.
 *       Branches with the same XID cannot be told apart by the decision: while any of their records disagrees, the
 *       decision is refused; when all of them agree, the oldest one takes it.
 */
int
xlog_2pc_check_heuristic (THREAD_ENTRY * thread_p, const XID * xid, bool commit)
{
  char decision = commit ? 'C' : 'A';
  char xid_text[LOG_2PC_XID_FULL_TEXT_SIZE];
  char heuristic_decision = 0;
  INT64 now = (INT64) time (NULL) * 1000;
  int first_agreeing = -1, i;

  if (log_2pc_is_branch_ending (thread_p, xid))
    {
      int gtrid = LOG_2PC_NULL_GTRID, bqual = LOG_2PC_NULL_GTRID;

      /* the XID of a DBLink participant is its gtrid and bqual (dblink_2pc_send_decision_one_participant ()) */
      if (xid->gtrid_length == (long) sizeof (int) && xid->bqual_length == (long) sizeof (int))
	{
	  memcpy (&gtrid, xid->data, sizeof (int));
	  memcpy (&bqual, xid->data + sizeof (int), sizeof (int));
	}
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_DECISION_IN_FLIGHT, 3, log_2pc_decision_name (decision),
	      gtrid, bqual);
      return ER_LOG_2PC_DECISION_IN_FLIGHT;
    }

  pthread_mutex_lock (&log_2pc_Heuristic_mutex);

  for (i = 0; i < log_2pc_Num_heuristics; i++)
    {
      LOG_2PC_HEURISTIC *heuristic = &log_2pc_Heuristics[i];

      if (!log_2pc_is_same_xid (&heuristic->xid, xid))
	{
	  continue;
	}
      if (heuristic->decision == decision)
	{
	  if (first_agreeing < 0)
	    {
	      first_agreeing = i;
	    }
	  continue;
	}
      heuristic->conflict_count++;
      heuristic->last_conflict_time = now;
      heuristic_decision = heuristic->decision;
    }

  if (heuristic_decision == 0)
    {
      if (first_agreeing >= 0)
	{
	  log_2pc_remove_heuristic (first_agreeing);
	}
      pthread_mutex_unlock (&log_2pc_Heuristic_mutex);
      return NO_ERROR;
    }

  pthread_mutex_unlock (&log_2pc_Heuristic_mutex);

  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_HEURISTIC_MISMATCH, 3, log_2pc_decision_name (decision),
	  log_2pc_xid_text (xid, xid_text, (int) sizeof (xid_text)), log_2pc_decision_name (heuristic_decision));
  return ER_LOG_2PC_HEURISTIC_MISMATCH;
}

/*
 * xlog_2pc_forget - Forget a heuristic decision of this participant, or an undelivered decision of this coordinator
 *
 * return: NO_ERROR or error code
 *
 *   xid(in): XID of a heuristic decision (cubrid killtran --forget --xid <format id>:<gtrid>:<bqual>), or NULL
 *   gtrid(in), bqual(in): when xid is NULL, the undelivered decision for a DBLink participant
 *                         (cubrid killtran --forget --xid <gtrid>:<bqual>)
 *
 * Note: a forgotten decision of the coordinator is not delivered any more: its _db_global_tran row is deleted in a
 *       sub-transaction of the request that commits by itself and is flushed (dblink_2pc_daemon_forget ()), whatever
 *       the client then does with its own transaction.
 */
int
xlog_2pc_forget (THREAD_ENTRY * thread_p, const XID * xid, int gtrid, int bqual)
{
  char xid_text[LOG_2PC_XID_FULL_TEXT_SIZE], what[LOG_2PC_XID_FULL_TEXT_SIZE + 128];
  int num_commits = 0, num_rollbacks = 0, i;

  if (xid == NULL)
    {
#if defined (CCI_XA) && defined (SERVER_MODE)
      LOG_TDES *tdes;
      bool in_2pc = false;
      int i;

      /* A transaction still in its 2PC holds the row locked, and its decision is not queued yet */
      TR_TABLE_CS_ENTER_READ_MODE (thread_p);
      log_2pc_gtrinfo_lock ();
      for (i = 0; i < log_Gl.trantable.num_total_indices && !in_2pc; i++)
	{
	  tdes = log_Gl.trantable.all_tdes[i];
	  in_2pc = (tdes != NULL && tdes->trid != NULL_TRANID && tdes->coord != NULL && tdes->gtrid == gtrid);
	}
      log_2pc_gtrinfo_unlock ();
      TR_TABLE_CS_EXIT (thread_p);

      if (in_2pc)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_DECISION_IN_FLIGHT, 3, "pending", gtrid, bqual);
	  return ER_LOG_2PC_DECISION_IN_FLIGHT;
	}

      return dblink_2pc_daemon_forget (thread_p, gtrid, bqual);
#else
      snprintf (what, sizeof (what), "GTRID %d, BQUAL %d", gtrid, bqual);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_FORGET_NOT_FOUND, 1, what);
      return ER_LOG_2PC_FORGET_NOT_FOUND;
#endif
    }

  (void) log_2pc_xid_text (xid, xid_text, (int) sizeof (xid_text));

  /* every record of the XID: the decisions for it cannot tell the branches apart (xlog_2pc_check_heuristic ()) */
  pthread_mutex_lock (&log_2pc_Heuristic_mutex);
  for (i = log_2pc_Num_heuristics - 1; i >= 0; i--)
    {
      if (log_2pc_is_same_xid (&log_2pc_Heuristics[i].xid, xid))
	{
	  if (log_2pc_Heuristics[i].decision == 'C')
	    {
	      num_commits++;
	    }
	  else
	    {
	      num_rollbacks++;
	    }
	  log_2pc_remove_heuristic (i);
	}
    }
  pthread_mutex_unlock (&log_2pc_Heuristic_mutex);

  if (num_commits + num_rollbacks == 0)
    {
      snprintf (what, sizeof (what), "XID %s", xid_text);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_FORGET_NOT_FOUND, 1, what);
      return ER_LOG_2PC_FORGET_NOT_FOUND;
    }

  snprintf (what, sizeof (what), "the heuristic records of XID %s (commit %d, rollback %d)", xid_text, num_commits,
	    num_rollbacks);
  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_LOG_2PC_FORGOTTEN, 1, what);
  er_clear ();

  return NO_ERROR;
}

/*
 * log_2pc_pack_time - Pack a wall clock time in msec as two ints; or_pack_int64 aligns to the absolute address,
 *                     which the reply buffer of the client does not share with this one.
 */
static char *
log_2pc_pack_time (char *ptr, INT64 msec)
{
  ptr = or_pack_int (ptr, (int) (msec >> 32));
  return or_pack_int (ptr, (int) (msec & 0xFFFFFFFF));
}

/*
 * xlog_2pc_get_pack_global_tran_info - Pack the distributed (2PC) transaction information for tranlist --global
 *
 * return: NO_ERROR or error code
 *
 *   buffer_p(out): malloc'ed buffer; the caller frees it
 *   size_p(out): its size
 *
 * Note: Four lists, each a count and its entries:
 *         - transactions in 2PC on this server that are not coordinated by it: XA branches prepared here,
 *           the participant side of DBLink 2PC, with their XID
 *         - one entry per participant of each transaction this server coordinates while it runs its 2PC
 *         - the decisions this server, as a DBLink coordinator, has not delivered yet (the 2PC daemon queue)
 *         - the heuristic decisions of cubrid killtran that wait for the decision of their coordinator
 *       No password is packed.
 */
int
xlog_2pc_get_pack_global_tran_info (THREAD_ENTRY * thread_p, char **buffer_p, int *size_p)
{
  LOG_2PC_BRANCH_SNAPSHOT *branches = NULL;
  LOG_2PC_COORD_SNAPSHOT *coords = NULL;
#if defined (CCI_XA) && defined (SERVER_MODE)
  DBLINK_2PC_PENDING *pending = NULL;
#endif
  LOG_2PC_HEURISTIC *heuristics = NULL;
  int num_branches = 0, num_coords = 0, num_pending = 0, num_heuristics = 0;
  int max_branches = 0, max_coords = 0;
  char gtrid_text[LOG_2PC_XID_TEXT_SIZE], bqual_text[LOG_2PC_XID_TEXT_SIZE];
  int i, size;
  char *buffer = NULL, *ptr;
  LOG_TDES *tdes;
  int error_code = NO_ERROR;
  INT64 now = (INT64) time (NULL) * 1000;

  *buffer_p = NULL;
  *size_p = 0;

  TR_TABLE_CS_ENTER_READ_MODE (thread_p);

  /* size the snapshot arrays; nothing below can add a tdes while we hold the table */
  log_2pc_gtrinfo_lock ();
  for (i = 0; i < log_Gl.trantable.num_total_indices; i++)
    {
      tdes = log_Gl.trantable.all_tdes[i];
      if (tdes == NULL || tdes->trid == NULL_TRANID || tdes->tran_index == LOG_SYSTEM_TRAN_INDEX)
	{
	  continue;
	}
      if (tdes->coord != NULL)
	{
	  max_coords += tdes->coord->num_particps;
	}
      else if (log_2pc_is_branch_tdes (tdes))
	{
	  max_branches++;
	}
    }
  log_2pc_gtrinfo_unlock ();

  if (max_branches > 0)
    {
      branches = (LOG_2PC_BRANCH_SNAPSHOT *) malloc (max_branches * sizeof (LOG_2PC_BRANCH_SNAPSHOT));
      if (branches == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  max_branches * sizeof (LOG_2PC_BRANCH_SNAPSHOT));
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  TR_TABLE_CS_EXIT (thread_p);
	  goto end;
	}
    }
  if (max_coords > 0)
    {
      coords = (LOG_2PC_COORD_SNAPSHOT *) malloc (max_coords * sizeof (LOG_2PC_COORD_SNAPSHOT));
      if (coords == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  max_coords * sizeof (LOG_2PC_COORD_SNAPSHOT));
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  TR_TABLE_CS_EXIT (thread_p);
	  goto end;
	}
    }

  /* The owners change state and coord without the table critical section: count again under the lock and never
   * go past what was allocated. */
  log_2pc_gtrinfo_lock ();
  for (i = 0; i < log_Gl.trantable.num_total_indices; i++)
    {
      tdes = log_Gl.trantable.all_tdes[i];
      if (tdes == NULL || tdes->trid == NULL_TRANID || tdes->tran_index == LOG_SYSTEM_TRAN_INDEX)
	{
	  continue;
	}

      if (tdes->coord != NULL)
	{
#if defined (CCI_XA)
	  const DBLINK_CONN_INFO *participants = (const DBLINK_CONN_INFO *) tdes->coord->block_particps_ids;
	  int j;

	  if (participants == NULL || tdes->coord->particp_id_length != (int) sizeof (DBLINK_CONN_INFO))
	    {
	      continue;
	    }
	  for (j = 0; j < tdes->coord->num_particps && num_coords < max_coords; j++)
	    {
	      LOG_2PC_COORD_SNAPSHOT *coord = &coords[num_coords++];

	      coord->tran_index = tdes->tran_index;
	      coord->state = (int) tdes->state;
	      coord->gtrid = tdes->gtrid;
	      coord->bqual = participants[j].conn_handle;
	      snprintf (coord->conn_url, sizeof (coord->conn_url), "%s", participants[j].conn_url);
	      snprintf (coord->user_name, sizeof (coord->user_name), "%s", participants[j].user_name);
	    }
#endif /* CCI_XA */
	  continue;
	}

      if (!log_2pc_is_branch_tdes (tdes) || num_branches >= max_branches)
	{
	  continue;
	}

      LOG_2PC_BRANCH_SNAPSHOT *branch = &branches[num_branches++];

      branch->tran_index = tdes->tran_index;
      branch->state = (int) tdes->state;
      branch->gtrid = tdes->gtrid;
      branch->loose_end = tdes->isloose_end ? 1 : 0;
      branch->restored = tdes->prepare_restored ? 1 : 0;
      branch->prepare_time = tdes->prepare_time;
      branch->heuristic_decision = (int) tdes->heuristic_decision;
      branch->process_id = tdes->client.process_id;
      log_2pc_format_xid ((const char *) tdes->gtrinfo.info_data, tdes->gtrinfo.info_length, branch);
      snprintf (branch->db_user, sizeof (branch->db_user), "%s", tdes->client.get_db_user ());
      snprintf (branch->host_name, sizeof (branch->host_name), "%s", tdes->client.get_host_name ());
      snprintf (branch->program_name, sizeof (branch->program_name), "%s", tdes->client.get_program_name ());
    }
  log_2pc_gtrinfo_unlock ();

  TR_TABLE_CS_EXIT (thread_p);

#if defined (CCI_XA) && defined (SERVER_MODE)
  error_code = dblink_2pc_daemon_get_pending (&pending, &num_pending);
  if (error_code != NO_ERROR)
    {
      goto end;
    }
#endif

  /* the heuristic decisions of killtran that the coordinator has not confirmed yet */
  pthread_mutex_lock (&log_2pc_Heuristic_mutex);
  if (log_2pc_Num_heuristics > 0)
    {
      heuristics = (LOG_2PC_HEURISTIC *) malloc (log_2pc_Num_heuristics * sizeof (LOG_2PC_HEURISTIC));
      if (heuristics == NULL)
	{
	  pthread_mutex_unlock (&log_2pc_Heuristic_mutex);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  log_2pc_Num_heuristics * sizeof (LOG_2PC_HEURISTIC));
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto end;
	}
      memcpy (heuristics, log_2pc_Heuristics, log_2pc_Num_heuristics * sizeof (LOG_2PC_HEURISTIC));
      num_heuristics = log_2pc_Num_heuristics;
    }
  pthread_mutex_unlock (&log_2pc_Heuristic_mutex);

  /* size */
  size = 2 * OR_INT_SIZE;	/* server time */
  size += OR_INT_SIZE;
  for (i = 0; i < num_branches; i++)
    {
      size += 8 * OR_INT_SIZE + 2 * OR_INT_SIZE;
      size += or_packed_string_length (branches[i].gtrid_text, NULL);
      size += or_packed_string_length (branches[i].bqual_text, NULL);
      size += or_packed_string_length (branches[i].db_user, NULL);
      size += or_packed_string_length (branches[i].host_name, NULL);
      size += or_packed_string_length (branches[i].program_name, NULL);
    }
  size += OR_INT_SIZE;
  for (i = 0; i < num_coords; i++)
    {
      size += 4 * OR_INT_SIZE;
      size += or_packed_string_length (coords[i].conn_url, NULL);
      size += or_packed_string_length (coords[i].user_name, NULL);
    }
  size += OR_INT_SIZE;
#if defined (CCI_XA) && defined (SERVER_MODE)
  for (i = 0; i < num_pending; i++)
    {
      size += 6 * OR_INT_SIZE + 4 * OR_INT_SIZE;
      size += or_packed_string_length (pending[i].conn_url, NULL);
      size += or_packed_string_length (pending[i].user_name, NULL);
      size += or_packed_string_length (pending[i].last_error_msg, NULL);
    }
#endif
  size += OR_INT_SIZE;
  for (i = 0; i < num_heuristics; i++)
    {
      const XID *xid = &heuristics[i].xid;

      log_2pc_xid_part_text (xid->data, (int) xid->gtrid_length, gtrid_text, (int) sizeof (gtrid_text));
      log_2pc_xid_part_text (xid->data + xid->gtrid_length, (int) xid->bqual_length, bqual_text,
			     (int) sizeof (bqual_text));
      size += 4 * OR_INT_SIZE + 4 * OR_INT_SIZE;
      size += or_packed_string_length (gtrid_text, NULL);
      size += or_packed_string_length (bqual_text, NULL);
    }

  buffer = (char *) malloc (size);
  if (buffer == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) size);
      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
      goto end;
    }

  ptr = log_2pc_pack_time (buffer, now);

  ptr = or_pack_int (ptr, num_branches);
  for (i = 0; i < num_branches; i++)
    {
      ptr = or_pack_int (ptr, branches[i].tran_index);
      ptr = or_pack_int (ptr, branches[i].state);
      ptr = or_pack_int (ptr, branches[i].gtrid);
      ptr = or_pack_int (ptr, branches[i].loose_end);
      ptr = or_pack_int (ptr, branches[i].restored);
      ptr = or_pack_int (ptr, branches[i].process_id);
      ptr = or_pack_int (ptr, branches[i].format_id);
      ptr = or_pack_int (ptr, branches[i].heuristic_decision);
      ptr = log_2pc_pack_time (ptr, branches[i].prepare_time);
      ptr = or_pack_string (ptr, branches[i].gtrid_text);
      ptr = or_pack_string (ptr, branches[i].bqual_text);
      ptr = or_pack_string (ptr, branches[i].db_user);
      ptr = or_pack_string (ptr, branches[i].host_name);
      ptr = or_pack_string (ptr, branches[i].program_name);
    }

  ptr = or_pack_int (ptr, num_coords);
  for (i = 0; i < num_coords; i++)
    {
      ptr = or_pack_int (ptr, coords[i].tran_index);
      ptr = or_pack_int (ptr, coords[i].state);
      ptr = or_pack_int (ptr, coords[i].gtrid);
      ptr = or_pack_int (ptr, coords[i].bqual);
      ptr = or_pack_string (ptr, coords[i].conn_url);
      ptr = or_pack_string (ptr, coords[i].user_name);
    }

  ptr = or_pack_int (ptr, num_pending);
#if defined (CCI_XA) && defined (SERVER_MODE)
  for (i = 0; i < num_pending; i++)
    {
      ptr = or_pack_int (ptr, pending[i].gtrid);
      ptr = or_pack_int (ptr, pending[i].bqual);
      ptr = or_pack_int (ptr, (int) pending[i].state);
      ptr = or_pack_int (ptr, pending[i].in_flight ? 1 : 0);
      ptr = or_pack_int (ptr, pending[i].fail_count);
      ptr = or_pack_int (ptr, pending[i].last_error);
      ptr = log_2pc_pack_time (ptr, pending[i].queued_time);
      ptr = log_2pc_pack_time (ptr, pending[i].last_try_time);
      ptr = or_pack_string (ptr, pending[i].conn_url);
      ptr = or_pack_string (ptr, pending[i].user_name);
      ptr = or_pack_string (ptr, pending[i].last_error_msg);
    }
#endif

  ptr = or_pack_int (ptr, num_heuristics);
  for (i = 0; i < num_heuristics; i++)
    {
      const XID *xid = &heuristics[i].xid;

      log_2pc_xid_part_text (xid->data, (int) xid->gtrid_length, gtrid_text, (int) sizeof (gtrid_text));
      log_2pc_xid_part_text (xid->data + xid->gtrid_length, (int) xid->bqual_length, bqual_text,
			     (int) sizeof (bqual_text));
      ptr = or_pack_int (ptr, (int) xid->formatID);
      ptr = or_pack_int (ptr, (int) heuristics[i].decision);
      ptr = or_pack_int (ptr, heuristics[i].tran_index);
      ptr = or_pack_int (ptr, heuristics[i].conflict_count);
      ptr = log_2pc_pack_time (ptr, heuristics[i].decided_time);
      ptr = log_2pc_pack_time (ptr, heuristics[i].last_conflict_time);
      ptr = or_pack_string (ptr, gtrid_text);
      ptr = or_pack_string (ptr, bqual_text);
    }

  assert (ptr == buffer + size);

  *buffer_p = buffer;
  *size_p = size;

end:
  if (branches != NULL)
    {
      free_and_init (branches);
    }
  if (coords != NULL)
    {
      free_and_init (coords);
    }
#if defined (CCI_XA) && defined (SERVER_MODE)
  if (pending != NULL)
    {
      free_and_init (pending);
    }
#endif
  if (heuristics != NULL)
    {
      free_and_init (heuristics);
    }

  return error_code;
}
