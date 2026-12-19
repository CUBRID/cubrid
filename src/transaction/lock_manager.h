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
 * 	Overview: LOCK MANAGMENT MODULE (AT THE SERVER) -- Interface --
 *
 */

#ifndef _LOCK_MANAGER_H_
#define _LOCK_MANAGER_H_

#ident "$Id$"

#include "config.h"
#if defined(SERVER_MODE)
#include "connection_error.h"
#endif /* SERVER_MODE */
#include "error_manager.h"
#include "locator.h"
#include "log_comm.h"
#include "oid.h"
#include "storage_common.h"
#include "thread_compat.hpp"

#include <time.h>
#include <stdio.h>

enum
{
  LK_GRANTED = 1,
  LK_NOTGRANTED = 2,
  LK_NOTGRANTED_DUE_ABORTED = 3,
  LK_NOTGRANTED_DUE_TIMEOUT = 4,
  LK_NOTGRANTED_DUE_ERROR = 5,
  LK_GRANTED_PUSHINSET_LOCKONE = 6,
  LK_GRANTED_PUSHINSET_RELOCKALL = 7,
  LK_NOTGRANTED_HELD_BY_WRITERS = 8,	/* by lock_object_ahead_of_waiters (), locator_lock_object_unless_ours () */
  LK_NOTGRANTED_DUE_RECHECK = 9	/* lock_wait_transaction_mvccid () only: read the stamp again */
};

enum
{
/* Value to timeout immediately.. not wait */
  LK_ZERO_WAIT = 0,
/* Value to wait forever */
  LK_INFINITE_WAIT = -1,
/* Value to force a timeout without setting errors */
  LK_FORCE_ZERO_WAIT = -2,
/* Not a waiting time: a thread without an override of its own waits as its transaction does
 * (see logtb_set_thread_wait_msecs) */
  LK_WAIT_NOT_OVERRIDDEN = -3
};

enum
{ LK_UNCOND_LOCK, LK_COND_LOCK };

/* the row a self-lock wait is about, for the lock wait diagnostics: the row whose stamp named the owner */
typedef struct lk_wait_target LK_WAIT_TARGET;
struct lk_wait_target
{
  OID oid;
  OID class_oid;
  LOCK mode;			/* the lock the statement asks for on that row */
};

/* what a self-lock waiter saw: the owner a stamp named, the wake generation read with that stamp, and the row it was
 * on */
typedef struct lk_stamp_seen LK_STAMP_SEEN;
struct lk_stamp_seen
{
  MVCCID owner;			/* the MVCCID to wait out, or MVCCID_NULL */
  UINT64 wake_gen;		/* lock_get_tran_wake_generation (), read as that function says */
  LK_WAIT_TARGET target;
};

/* the row a self-lock waiter holds X while it waits: the owner may be handed it (lock_wait_transaction_mvccid ()) */
typedef struct lk_held_row LK_HELD_ROW;
struct lk_held_row
{
  const OID *oid;
  const OID *class_oid;
  bool transient;		/* the row lock request was counted transient */
  bool lost;			/* out: handed to the owner and not had back */
};

typedef enum
{
  NO_KEY_LOCK_ESCALATION = 0,
  NEED_KEY_LOCK_ESCALATION = 1,
  KEY_LOCK_ESCALATED = 2
} KEY_LOCK_ESCALATION;

/*****************************/
/* Lock Heap Entry Structure */
/*****************************/
typedef struct lk_entry LK_ENTRY;
struct lk_entry
{
#if defined(SERVER_MODE)
  struct lk_res *res_head;	/* back to resource entry */
  THREAD_ENTRY *thrd_entry;	/* thread entry pointer */
  int tran_index;		/* transaction table index */
  LOCK granted_mode;		/* granted lock mode */
  LOCK blocked_mode;		/* blocked lock mode */
  int count;			/* number of lock requests */
  UINT64 del_id;		/* delete transaction ID (for latch free) */
  LK_ENTRY *stack;		/* pointer to retired stack */
  LK_ENTRY *next;		/* next entry */
  LK_ENTRY *tran_next;		/* list of locks that trans. holds */
  LK_ENTRY *tran_prev;		/* list of locks that trans. holds */
  LK_ENTRY *class_entry;	/* ptr. to class lk_entry */
  int ngranules;		/* number of finer granules */
  int bind_index_in_tran;
  XASL_ID xasl_id;
  int transient_count;		/* requests on this entry the scope at transient_scope gives up when it ends */
  int transient_scope;		/* depth of the statement scope that counted them, 0 when none did */
  bool shared_requested;	/* a request on this entry asked for S: the holder read the object and decided */
  LOCK escalated_from;		/* class mode before this statement's escalation, to lower back to; else NULL_LOCK */
  OID key_oid;			/* a class or root class entry: the class, also while the entry has no resource */
  bool is_fastpath;		/* a weak class lock kept only in its transaction's hold list: res_head is NULL */
  bool holds_close_count;	/* the entry holds one count of its class in lk_Fp_close_count */
#else				/* not SERVER_MODE */
  int dummy;
#endif				/* not SERVER_MODE */
};

/* During delete and update operation,
 * if the number of objects to be deleted or updated is larger than
 * lock escalation threshold, we should acquire a lock on the class
 * instead of acquiring a lock on each instance.
 */

/* composite locking for delete and update operation */
typedef struct lk_lockcomp_class LK_LOCKCOMP_CLASS;
struct lk_lockcomp_class
{
  OID class_oid;
  LK_ENTRY *class_lock_ptr;
  int num_inst_oids;
  int max_inst_oids;
  OID *inst_oid_space;
  LK_LOCKCOMP_CLASS *next;
};

typedef struct lk_lockcomp LK_LOCKCOMP;
struct lk_lockcomp
{
  int tran_index;
  int wait_msecs;
  LK_ENTRY *root_class_ptr;
  LK_LOCKCOMP_CLASS *class_list;
};

typedef struct lk_composite_lock LK_COMPOSITE_LOCK;
struct lk_composite_lock
{
  LK_LOCKCOMP lockcomp;
};

/* type of locking resource */
typedef enum
{
  LOCK_RESOURCE_INSTANCE,	/* An instance resource */
  LOCK_RESOURCE_CLASS,		/* A class resource */
  LOCK_RESOURCE_ROOT_CLASS,	/* A root class resource */
  LOCK_RESOURCE_TRANSACTION	/* A transaction self-lock keyed by the inserter's MVCCID */
} LOCK_RESOURCE_TYPE;

/*
 * Lock Resource key structure
 */
typedef struct lk_res_key LK_RES_KEY;
struct lk_res_key
{
  LOCK_RESOURCE_TYPE type;	/* type of resource: class, instance, root_class or transaction */
  /* Payload selected by type: object resources (INSTANCE/CLASS/ROOT_CLASS) use the OID pair; a TRANSACTION
   * self-lock uses mvccid. The payload is a fixed 16-byte union; reserved pads the mvccid member to that size
   * (asserted below) so the key has no partial member. lock_res_key_* hash/compare/copy read only the member
   * selected by type. */
  union
  {
    struct
    {
      OID oid;
      OID class_oid;
    };
    struct
    {
      MVCCID mvccid;
      UINT64 reserved;		/* unused padding; no MVCC meaning */
    };
  };
};

/* The key payload is a fixed 16-byte union; both members must fill it (no partial overlay). */
static_assert (sizeof (OID) * 2 == 16, "LK_RES_KEY: OID pair must be 16 bytes");
static_assert (sizeof (MVCCID) + sizeof (UINT64) == 16, "LK_RES_KEY: mvccid + reserved must be 16 bytes");

/* One held lock, gathered for the 2PC prepare record and re-acquired at restart. Carries the whole key rather than an
 * OID pair, so object locks and the MVCCID-keyed transaction self-lock share one path; key.type discriminates. */
typedef struct lk_acq_lock LK_ACQ_LOCK;
struct lk_acq_lock
{
  LK_RES_KEY key;		/* lock resource key; key.type selects the payload */
  LOCK lock;			/* lock mode */
};

/* The entry goes into the 2PC prepare record verbatim, so its layout is a log format. */
static_assert (sizeof (LK_ACQ_LOCK) == 32, "LK_ACQ_LOCK: size is the 2PC prepare record's lock array stride");

typedef struct lk_acquired_locks LK_ACQUIRED_LOCKS;
struct lk_acquired_locks
{
  LK_ACQ_LOCK *locks;		/* The list of acquired locks */
  unsigned int nlocks;		/* Number of actual locks */
};

/*
 * Lock Resource Entry Structure
 */
typedef struct lk_res LK_RES;
struct lk_res
{
  LK_RES_KEY key;		/* lock resource's hash key */
  LOCK total_holders_mode;	/* total mode of the holders */
  LOCK total_waiters_mode;	/* total mode of the waiters */
  LK_ENTRY *holder;		/* lock holder list */
  LK_ENTRY *waiter;		/* lock waiter list */
  LK_ENTRY *non2pl;		/* non2pl list */
  pthread_mutex_t res_mutex;	/* resource mutex */
  LK_RES *hash_next;		/* for hash chain */
  LK_RES *stack;		/* for freelist */
  UINT64 del_id;		/* delete transaction ID (for latch free) */

  // *INDENT-OFF*
  lk_res ();
  ~lk_res ();
  // *INDENT-ON*
};

#if defined(SERVER_MODE)
extern void lock_remove_all_inst_locks (THREAD_ENTRY * thread_p, int tran_index, const OID * class_oid, LOCK lock);
#endif /* SERVER_MODE */
extern int lock_initialize (void);
extern int lock_expand_tran_lock_table (int total_indices);
extern int lock_get_tran_index_capacity (void);
extern void lock_finalize (void);
extern int lock_hold_object_instant (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock);
extern int lock_object_wait_msecs (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock,
				   int cond_flag, int wait_msecs);
extern int lock_object (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock, int cond_flag);
extern int lock_object_transient (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock,
				  int cond_flag);
extern int lock_object_ahead_of_waiters (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock,
					 bool transient);
extern void lock_unlock_object_transient (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock);
extern bool lock_transient_scope_is_outermost (THREAD_ENTRY * thread_p);
extern bool lock_transient_scope_start (THREAD_ENTRY * thread_p);
extern void lock_transient_scope_end (THREAD_ENTRY * thread_p, bool release);
extern int lock_transaction_mvccid (THREAD_ENTRY * thread_p, MVCCID mvccid, LOCK lock, int cond_flag);
extern void lock_unlock_transaction_mvccid (THREAD_ENTRY * thread_p, MVCCID mvccid, LOCK lock);
extern int lock_has_lock_on_transaction_mvccid (THREAD_ENTRY * thread_p, MVCCID mvccid, LOCK lock);
extern bool lock_is_transaction_mvccid_held (THREAD_ENTRY * thread_p, MVCCID mvccid);
extern UINT64 lock_get_tran_wake_generation (void);
extern int lock_wait_transaction_mvccid (THREAD_ENTRY * thread_p, const LK_STAMP_SEEN * seen, LK_HELD_ROW * held);
extern void lock_reset_request_state (THREAD_ENTRY * thread_p);
extern void lock_deferred_wake_mark (THREAD_ENTRY * thread_p, int tran_index);
extern void lock_deferred_wake_clear (THREAD_ENTRY * thread_p, int tran_index);
extern void lock_deferred_wake_on_row_write (THREAD_ENTRY * thread_p);
extern void lock_deferred_wake_on_request_end (THREAD_ENTRY * thread_p);
extern void lock_nested_request_begin (THREAD_ENTRY * thread_p);
extern void lock_nested_request_end (THREAD_ENTRY * thread_p);
extern void lock_end_parallel_task (THREAD_ENTRY * thread_p, THREAD_ENTRY * reserver_p);
#if defined (SERVER_MODE) && defined (CUBRID_UNIT_TEST_ENABLED)
extern bool bridge_lock_wakeup_deadlock_victim_aborted (int tran_index);
extern void bridge_lock_deferred_wake_epochs (int tran_index, UINT64 * due, UINT64 * last);
extern void bridge_lock_recheck_add_waited (THREAD_ENTRY * thread_p, MVCCID mvccid);
extern int bridge_lock_fp_partition (const OID * class_oid);
extern const void *bridge_lock_fp_tran_lock (int tran_index);
extern void bridge_lock_fp_state (const OID * class_oid, int n, const int *tran_index, THREAD_ENTRY * const *threads,
				  LOCK * fp, LOCK * shg, LOCK * shb, LOCK * wm, int *wpos, LOCK * n2, bool * flag,
				  int *count, int *cnt);
#endif
extern bool lock_has_xlock_or_self_lock (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid);
extern int lock_subclass (THREAD_ENTRY * thread_p, const OID * subclass_oid, const OID * superclass_oid, LOCK lock,
			  int cond_flag);
extern int lock_scan (THREAD_ENTRY * thread_p, const OID * class_oid, int cond_flag, LOCK class_lock);
extern int lock_classes_lock_hint (THREAD_ENTRY * thread_p, LC_LOCKHINT * lockhint);
extern void lock_unlock_object_donot_move_to_non2pl (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid,
						     LOCK lock);
extern void lock_unlock_object (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock, bool force);
extern void lock_unlock_objects_lock_set (THREAD_ENTRY * thread_p, LC_LOCKSET * lockset);
extern void lock_unlock_classes_lock_hint (THREAD_ENTRY * thread_p, LC_LOCKHINT * lockhint);
extern void lock_unlock_all (THREAD_ENTRY * thread_p);
#if defined (SERVER_MODE)
extern bool lock_is_tran_waited_for (int tran_index);
#endif /* SERVER_MODE */
extern LOCK lock_get_object_lock (const OID * oid, const OID * class_oid);
extern bool lock_has_xlock (THREAD_ENTRY * thread_p);
extern bool lock_is_deadlock_victim (const THREAD_ENTRY * thread_p);
#if defined (ENABLE_UNUSED_FUNCTION)
extern bool lock_has_lock_transaction (int tran_index);
#endif
extern bool lock_is_waiting_transaction (int tran_index);
extern LK_ENTRY *lock_get_class_lock (THREAD_ENTRY * thread_p, const OID * class_oid);
extern void lock_notify_isolation_incons (THREAD_ENTRY * thread_p,
					  bool (*fun) (const OID * class_oid, const OID * oid, void *args), void *args);
extern int lock_reacquire_crash_locks (THREAD_ENTRY * thread_p, LK_ACQUIRED_LOCKS * acqlocks, int tran_index);
extern void lock_unlock_all_shared_get_all_exclusive (THREAD_ENTRY * thread_p, LK_ACQUIRED_LOCKS * acqlocks);
extern void lock_dump_acquired (FILE * fp, LK_ACQUIRED_LOCKS * acqlocks);
extern void lock_clear_deadlock_victim (int tran_index);
extern void lock_set_never_victim (int tran_index, bool never_victim);
extern unsigned int lock_get_number_object_locks (void);
extern int lock_initialize_composite_lock (THREAD_ENTRY * thread_p, LK_COMPOSITE_LOCK * comp_lock);
extern int lock_add_composite_lock (THREAD_ENTRY * thread_p, LK_COMPOSITE_LOCK * comp_lock, const OID * oid,
				    const OID * class_oid);
extern int lock_finalize_composite_lock (THREAD_ENTRY * thread_p, LK_COMPOSITE_LOCK * comp_lock);
extern void lock_abort_composite_lock (LK_COMPOSITE_LOCK * comp_lock);
extern int lock_get_lock_holder_tran_index (THREAD_ENTRY * thread_p, char **out_buf, int waiter_index, LK_RES * res);
extern int lock_has_lock_on_object (const OID * oid, const OID * class_oid, LOCK lock);
extern bool lock_is_held_only_by_writers (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid);
extern bool lock_has_other_tran_on_object (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid);
extern bool lock_class_has_other_writer (THREAD_ENTRY * thread_p, const OID * class_oid);
extern bool lock_class_has_conflicting_holder (THREAD_ENTRY * thread_p, const OID * class_oid, LOCK lock);
extern int lock_rep_read_tran (THREAD_ENTRY * thread_p, LOCK lock, int cond_flag);
extern int lock_demote_class_lock (THREAD_ENTRY * thread_p, const OID * oid, LOCK lock, LOCK * ex_lock);
extern void lock_demote_read_class_lock_for_checksumdb (THREAD_ENTRY * thread_p, int tran_index, const OID * class_oid);
extern const char *lock_wait_state_to_string (int state);
extern void lock_force_thread_timeout_lock (THREAD_ENTRY * thread_p);
extern void lock_group_section_begin (int tran_index);
extern void lock_group_section_end (int tran_index);
extern void lock_group_clear (int tran_index);
extern bool lock_group_has_open_section (int tran_index);
extern bool lock_group_defer_abort (THREAD_ENTRY * thread_p, int tran_index);
extern void lock_group_set_error_for_own_wait (THREAD_ENTRY * thread_p, const OID * oid, LOCK lock);

#if defined (SERVER_MODE)
extern void lock_deadlock_detect_daemon_get_stats (UINT64 * statsp);
extern bool lock_is_tran_deadlock_victim (int tran_index);
extern void lock_set_error_for_aborted (int tran_index);
#endif // SERVER_MODE
#endif /* _LOCK_MANAGER_H_ */
