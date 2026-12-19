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
 * lock_manager.c - lock management module (at the server)
 */

#ident "$Id$"

#if !defined(WINDOWS)
#define __STDC_FORMAT_MACROS
#include <inttypes.h>
#endif

#include "config.h"

#include <array>
#include <assert.h>
#if defined(SOLARIS)
#include <netdb.h>
#endif /* SOLARIS */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <vector>

#include "boot_sr.h"
#include "critical_section.h"
#include "environment_variable.h"
#include "event_log.h"
#include "fault_injection.h"
#include "locator.h"
#include "lock_free.h"
#include "lock_manager.h"
#include "lock_group.hpp"
#include "log_impl.h"
#include "log_manager.h"
#include "memory_alloc.h"
#include "memory_hash.h"
#include "message_catalog.h"
#include "mvcc.h"
#include "object_representation_sr.h"
#include "oid.h"
#include "page_buffer.h"
#include "perf_monitor.h"
#include "porting.h"
#include "porting_inline.hpp"
#if defined(ENABLE_SYSTEMTAP)
#include "probes.h"
#endif /* ENABLE_SYSTEMTAP */
#include "query_manager.h"
#include "server_support.h"
#include "session.h"
#include "storage_common.h"
#include "system_parameter.h"
#if defined (SERVER_MODE)
#include "thread_daemon.hpp"
#endif
#include "thread_entry_task.hpp"
#include "thread_lockfree_hash_map.hpp"
#include "thread_manager.hpp"
#include "transaction_sr.h"
#include "tsc_timer.h"
#include "wait_for_graph.h"
#include "xserver_interface.h"
#include "xasl.h"

#include <array>
#include <vector>
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if defined (SERVER_MODE)
extern bool csc_in_method_dispatch (void);	/* client_session_context.cpp */
#else
#define csc_in_method_dispatch() false
#endif

#if defined (SERVER_MODE)
/* object lock hash function */
#define LK_OBJ_LOCK_HASH(oid,htsize)    \
  ((OID_ISTEMP(oid)) ? (unsigned int)(-((oid)->pageid) % htsize) :\
                       lock_get_hash_value(oid, htsize))

/* Object-lock hash bucket count = num_trans * k * lock_escalation, clamped to
 * [initial_object_locks, LK_OBJ_HASH_SIZE_MAX = 2^23 buckets = 64 MB at 8 B/slot].
 * k = 3/1000 reproduces the legacy num_trans * 300 at the default lock_escalation. */
#define LK_OBJ_HASH_SIZE_RATIO_NUM 3
#define LK_OBJ_HASH_SIZE_RATIO_DEN 1000
#define LK_OBJ_HASH_SIZE_MAX (1 << 23)

/* thread is lock-waiting ? */
#define LK_IS_LOCKWAIT_THREAD(thrd) \
  ((thrd)->lockwait != NULL \
   && (thrd)->lockwait_state == (int) LOCK_SUSPENDED)

/* transaction wait for only some msecs ? */
#define LK_CAN_TIMEOUT(msecs) ((msecs) != LK_INFINITE_WAIT)

/* is younger transaction ? */
#define LK_ISYOUNGER(young_tranid, old_tranid) (young_tranid > old_tranid)

/* Room for the longest resource phrase of a lock-timeout message: "instance v|p|s of class <name>". */
#define LK_RES_DESC_MAX (SM_MAX_IDENTIFIER_LENGTH + 128)

/* Defines for printing lock activity messages */
#define LK_MSG_LOCK_HELPER(entry, msgnum) \
  fprintf(stdout, \
      msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, msgnum)), \
      (entry)->tran_index, lock_to_lockmode_string((entry)->granted_mode), \
      (entry)->res_head->oid->volid, (entry)->res_head->oid->pageid, \
      (entry)->oid->slotid)

#define LK_MSG_LOCK_ACQUIRED(entry) \
  LK_MSG_LOCK_HELPER(entry, MSGCAT_LK_OID_LOCK_ACQUIRED)

#define LK_MSG_LOCK_CONVERTED(entry) \
  LK_MSG_LOCK_HELPER(entry, MSGCAT_LK_OID_LOCK_CONVERTED)

#define LK_MSG_LOCK_WAITFOR(entry) \
  LK_MSG_LOCK_HELPER(entry, MSGCAT_LK_OID_LOCK_WAITFOR)

#define LK_MSG_LOCK_RELEASE(entry) \
  LK_MSG_LOCK_HELPER(entry, MSGCAT_LK_OID_LOCK_RELEASE)

#define LK_MSG_LOCK_DEMOTE(entry) \
  LK_MSG_LOCK_HELPER(entry, MSGCAT_LK_OID_LOCK_DEMOTE)

typedef struct lk_config LK_CONFIG;
struct lk_config
{
  /* Transaction lock table sizing. */
  int num_trans;
  int tran_local_pool_max_size;

  /* Object lock hash table/freelist sizing. */
  int initial_object_locks;
  int object_res_block_count;
  int object_entry_block_count;
  float object_res_ratio;
  float object_entry_ratio;
  int object_res_block_size;
  int object_entry_block_size;

  /* Deadlock detector resources and daemon control. */
  bool start_deadlock_detector;
  int max_deadlock_victims;
  int min_twfg_edge_count;
  int mid_twfg_edge_count;
  int max_twfg_edge_count;

  /* Optional diagnostics toggled at initialization time. */
  bool verbose_mode;
#if defined(LK_DUMP)
  int dump_level;
#endif				/* LK_DUMP */
};

#define EXPAND_WAIT_FOR_ARRAY_IF_NEEDED() \
  do \
    { \
      if (nwaits == max_waits) \
        { \
          if (wait_for == wait_for_buf) \
            { \
              t = (int *) malloc (sizeof (int) * max_waits * 2); \
              if (t != NULL) \
                { \
                  memcpy (t, wait_for, sizeof (int) * max_waits); \
                } \
            } \
          else \
            { \
              t = (int *) realloc (wait_for, sizeof (int) * max_waits * 2); \
            } \
          if (t != NULL) \
            { \
              wait_for = t; \
              max_waits *= 2; \
            } \
          else \
            { \
              goto set_error; \
            } \
        } \
    } \
  while (0)

#define SET_EMULATE_THREAD_WITH_LOCK_ENTRY(th,lock_entry) \
  do \
    { \
      THREAD_ENTRY *locked_thread_entry_p; \
      assert ((th)->emulate_tid == thread_id_t ()); \
      locked_thread_entry_p = logtb_find_thread_by_tran_index ((lock_entry)->tran_index); \
      if (locked_thread_entry_p != NULL) \
	{ \
	  (th)->emulate_tid = locked_thread_entry_p->get_id (); \
	} \
    } \
   while (0)

#define CLEAR_EMULATE_THREAD(th) \
  do \
    { \
      (th)->emulate_tid = thread_id_t (); \
    } \
   while (0)

#endif /* SERVER_MODE */

#define RESOURCE_ALLOC_WAIT_TIME 10	/* 10 msec */
#define KEY_LOCK_ESCALATION_THRESHOLD 10	/* key lock escalation threshold */
#define MAX_NUM_LOCKS_DUMP_TO_EVENT_LOG 100

/* state of suspended threads */
typedef enum
{
  LOCK_SUSPENDED,		/* Thread has been suspended */
  LOCK_RESUMED,			/* Thread has been resumed */
  LOCK_RESUMED_TIMEOUT,		/* Thread has been resumed and notified of lock timeout */
  LOCK_RESUMED_DEADLOCK_TIMEOUT,	/* Thread has been resumed and notified of lock timeout because the current
					 * transaction is selected as a deadlock victim */
  LOCK_RESUMED_ABORTED,		/* Thread has been resumed, however it must be aborted because of a deadlock */
  LOCK_RESUMED_ABORTED_FIRST,	/* in case of the first aborted thread */
  LOCK_RESUMED_ABORTED_OTHER,	/* in case of other aborted threads */
  LOCK_RESUMED_INTERRUPT,
  LOCK_RESUMED_RECHECK		/* Thread has been resumed without the lock: read what it waited on again */
} LOCK_WAIT_STATE;

/*
 * Message id in the set MSGCAT_SET_LOCK
 * in the message catalog MSGCAT_CATALOG_CUBRID (file cubrid.msg).
 */
#define MSGCAT_LK_NEWLINE                       1
#define MSGCAT_LK_SUSPEND_TRAN                  2
#define MSGCAT_LK_RESUME_TRAN                   3
#define MSGCAT_LK_OID_LOCK_ACQUIRED             4
#define MSGCAT_LK_VPID_LOCK_ACQUIRED            5
#define MSGCAT_LK_OID_LOCK_CONVERTED            6
#define MSGCAT_LK_VPID_LOCK_CONVERTED           7
#define MSGCAT_LK_OID_LOCK_WAITFOR              8
#define MSGCAT_LK_VPID_LOCK_WAITFOR             9
#define MSGCAT_LK_OID_LOCK_RELEASE              10
#define MSGCAT_LK_VPID_LOCK_RELEASE             11
#define MSGCAT_LK_OID_LOCK_DEMOTE               12
#define MSGCAT_LK_VPID_LOCK_DEMOTE              13
#define MSGCAT_LK_RES_OID                       14
#define MSGCAT_LK_RES_ROOT_CLASS_TYPE           15
#define MSGCAT_LK_RES_CLASS_TYPE                16
#define MSGCAT_LK_RES_INSTANCE_TYPE             17
#define MSGCAT_LK_RES_UNKNOWN_TYPE              18
#define MSGCAT_LK_RES_TOTAL_MODE                19
#define MSGCAT_LK_RES_LOCK_COUNT                20
#define MSGCAT_LK_RES_NON_BLOCKED_HOLDER_HEAD   21
#define MSGCAT_LK_RES_BLOCKED_HOLDER_HEAD       22
#define MSGCAT_LK_RES_BLOCKED_WAITER_HEAD       23
#define MSGCAT_LK_RES_NON2PL_RELEASED_HEAD      24
#define MSGCAT_LK_RES_NON_BLOCKED_HOLDER_ENTRY  25
#define MSGCAT_LK_RES_NON_BLOCKED_HOLDER_ENTRY_WITH_GRANULE 26
#define MSGCAT_LK_RES_BLOCKED_HOLDER_ENTRY      27
#define MSGCAT_LK_RES_BLOCKED_HOLDER_ENTRY_WITH_GRANULE 28
#define MSGCAT_LK_RES_BLOCKED_WAITER_ENTRY      29
#define MSGCAT_LK_RES_NON2PL_RELEASED_ENTRY     30
#define MSGCAT_LK_RES_VPID                      31
#define MSGCAT_LK_DUMP_LOCK_TABLE               32
#define MSGCAT_LK_DUMP_TRAN_IDENTIFIERS         33
#define MSGCAT_LK_DUMP_TRAN_ISOLATION           34
#define MSGCAT_LK_DUMP_TRAN_STATE               35
#define MSGCAT_LK_DUMP_TRAN_TIMEOUT_PERIOD      36
#define MSGCAT_LK_DEADLOCK_ABORT_HDR            37
#define MSGCAT_LK_DEADLOCK_ABORT                38
#define MSGCAT_LK_DEADLOCK_TIMEOUT_HDR          39
#define MSGCAT_LK_DEADLOCK_TIMEOUT              40
#define MSGCAT_LK_DEADLOCK_FUN_HDR              41
#define MSGCAT_LK_DEADLOCK_FUN                  42
#define MSGCAT_LK_RES_INDEX_KEY_TYPE            43
#define MSGCAT_LK_INDEXNAME                     44
#define MSGCAT_LK_RES_RR_TYPE			45
#define MSGCAT_LK_MVCC_INFO			46
#define MSGCAT_LK_RES_DESC_OBJECT               47
#define MSGCAT_LK_RES_DESC_CLASS                48
#define MSGCAT_LK_RES_DESC_INSTANCE             49
#define MSGCAT_LK_RES_DESC_TRANSACTION          50
#define MSGCAT_LK_RES_DESC_TRANSACTION_ROW      51
#define MSGCAT_LK_RES_TRANSACTION_TYPE          52
#define MSGCAT_LK_RES_WAIT_FOR_ROW              53
#define MSGCAT_LK_LASTONE                       54

#if defined(SERVER_MODE)

typedef struct lk_lockinfo LK_LOCKINFO;
struct lk_lockinfo
{
  OID *org_oidp;
  OID oid;
  OID class_oid;
  LOCK lock;
};


/* TWFG (transaction wait-for graph) entry and edge */
typedef struct lk_WFG_node LK_WFG_NODE;
struct lk_WFG_node
{
  int first_edge;
  bool candidate;
  int current;
  int ancestor;
  INT64 thrd_wait_stime;
  int tran_edge_seq_num;
  bool checked_by_deadlock_detector;
  bool DL_victim;
  int holder_waits;		/* waits behind this transaction as a lock holder, counted by the last detection */
};

typedef struct lk_WFG_edge LK_WFG_EDGE;
struct lk_WFG_edge
{
  int to_tran_index;
  int edge_seq_num;
  int holder_flag;
  int next;
  INT64 edge_wait_stime;
  LK_ENTRY *holder;
  LK_ENTRY *waiter;
  LK_RES_KEY res_key;		/* the resource holder and waiter are on */
};

/* a lock of a deadlock cycle, for the event log */
typedef struct lk_deadlock_log_entry LK_DEADLOCK_LOG_ENTRY;
struct lk_deadlock_log_entry
{
  LK_ENTRY *entry;		/* followed only once found on the resource again: the owner may release it */
  int tran_index;
  LK_RES_KEY res_key;
};

typedef struct lk_deadlock_victim LK_DEADLOCK_VICTIM;
struct lk_deadlock_victim
{
  /* following two fields are used for only global deadlock detection */
  int (*cycle_fun) (int tran_index, void *args);
  void *args;			/* Arguments to be passed to cycle_fun */

  int tran_index;		/* Index of selected victim */
  TRANID tranid;		/* Transaction identifier */
  bool can_timeout;		/* Is abort or timeout */

  /* for event log */
  bool log_trunc;
  int log_num_entries;		/* # of entries */
  LK_DEADLOCK_LOG_ENTRY *log_entries;	/* entries that cause deadlock */
};

/* a cycle cut at a transaction whose wake is deferred, and the wake to send it */
typedef struct lk_deadlock_wake LK_DEADLOCK_WAKE;
struct lk_deadlock_wake
{
  int tran_index;
  TRANID trid;
  MVCCID mvccid;
  UINT64 epoch;
};

#define LK_MAX_DEADLOCK_WAKES 64

/* what a self-lock wait does after a recheck (lock_recheck_decide ()) */
typedef enum
{
  LK_RECHECK_READ,		/* read the stamp again */
  LK_RECHECK_REWAIT,		/* the owner's wake is deferred: wait again */
  LK_RECHECK_HAND		/* the owner asks for the row we hold: hand it over */
} LK_RECHECK_DECISION;

/* how a hand-off ended (lock_hand_row_to_owner ()) */
typedef enum
{
  LK_NOT_HANDED,		/* read the row again */
  LK_NOT_HANDED_STALE,		/* the owner no longer asks for the row: look at its wake again */
  LK_HANDED_REGAINED,		/* the row is ours again */
  LK_HANDED_LOST		/* timeout or interrupt while waiting to have it back */
} LK_HAND_RESULT;

/*
 * Lock Entry Block Structure
 */
typedef struct lk_entry_block LK_ENTRY_BLOCK;
struct lk_entry_block
{
  LK_ENTRY_BLOCK *next_block;	/* next lock entry block */
  LK_ENTRY *block;		/* lk_entry block */
  int count;			/* # of entries in lock entry block */
};

/*
 * Lock Resource Block Structure
 */
typedef struct lk_res_block LK_RES_BLOCK;
struct lk_res_block
{
  LK_RES_BLOCK *next_block;	/* next lock resource block */
  LK_RES *block;		/* lk_res block */
  int count;			/* # of entries in lock res block */
};

#if !defined (NDEBUG)
#define LK_TRANSIENT_SCOPE_OPENERS 8
#endif

/* what lock_report_corrupt_hold_list () tells of an entry, read before the release that may free it */
typedef struct lk_entry_before LK_ENTRY_BEFORE;
struct lk_entry_before
{
  LK_RES *res_head;
  int tran_index;
  LOCK granted_mode;
};

/* an outer scope's count on an entry an inner scope took over, put back when that inner scope ends */
typedef struct lk_transient_overlap LK_TRANSIENT_OVERLAP;
struct lk_transient_overlap
{
  OID oid;
  int scope;			/* the outer scope's depth */
  int count;			/* its transient_count */
  int taker;			/* the depth of the scope that took the entry over */
};

/* a transaction's statement-scoped row lock counts: written by the one thread inside (lock_group), reset when it ends */
typedef struct lk_tran_transient LK_TRAN_TRANSIENT;
struct lk_tran_transient
{
  int scope;			/* depth of the statement scopes now open, so nesting is visible */
  int total;			/* the current scope's counted requests, never below its entries' sum; ends walks */
  int *outer_total;		/* the outer scopes' totals; depth d keeps its outer one at d - 2 */
  int outer_size;
  int uncounted_from;		/* the depth from which nothing is counted, for want of memory; else 0 */
  LK_TRANSIENT_OVERLAP *overlap;	/* in the order of the takers' depths */
  int overlap_count;
  int overlap_size;
};

// *INDENT-OFF*
/*
 * the wake of a transaction's self-lock waiters that an undo deferred (lock_deferred_wake_mark ()), and the row the
 * transaction asks to be handed meanwhile (lock_ask_row_handoff ()); other transactions read both
 *
 * Note: no constructor, so the memset of the lock table zeroes it.
 */
class lk_tran_deferred_wake
{
  public:
    /* the epoch of the undo whose wake is due, or 0 */
    UINT64 due_epoch () const
    {
      return __atomic_load_n (&m_epoch, __ATOMIC_ACQUIRE);
    }

    /* an undo of ours is done; only our own thread marks */
    void mark ()
    {
      __atomic_store_n (&m_epoch, ++m_last_epoch, __ATOMIC_RELEASE);
    }

    /* clear the wake if epoch is still the one due: whether it was */
    bool take (UINT64 epoch)
    {
      UINT64 expected = epoch;

      return epoch != 0 && __atomic_compare_exchange_n (&m_epoch, &expected, (UINT64) 0, false, __ATOMIC_SEQ_CST,
							__ATOMIC_RELAXED);
    }

    /* the transaction ends: nothing is due and no row is asked for */
    void clear ()
    {
      __atomic_store_n (&m_epoch, (UINT64) 0, __ATOMIC_RELAXED);
      ask_row (0);
    }

    /* packed OID of the row we ask to be handed while the wake is deferred, or 0 */
    UINT64 asked_row () const
    {
      return __atomic_load_n (&m_asked_row, __ATOMIC_RELAXED);
    }

    void ask_row (UINT64 packed_row)
    {
      __atomic_store_n (&m_asked_row, packed_row, __ATOMIC_RELAXED);
    }

#if defined (CUBRID_UNIT_TEST_ENABLED)
    UINT64 bridge_last_epoch () const
    {
      return m_last_epoch;
    }
#endif

  private:
    UINT64 m_epoch;
    UINT64 m_last_epoch;	/* never reset: an epoch cleared and taken again would let a late take of the old wake
				 * drop the new one */
    UINT64 m_asked_row;
};
// *INDENT-ON*

/*
 * Transaction Lock Entry Structure
 */
typedef struct lk_tran_lock LK_TRAN_LOCK;
struct lk_tran_lock
{
  /* transaction lock hold lists */
  pthread_mutex_t hold_mutex;	/* mutex for hold lists */
  LK_ENTRY *inst_hold_list;	/* instance lock hold list */
  LK_ENTRY *class_hold_list;	/* class lock hold list */
  LK_ENTRY *root_class_hold;	/* root class lock hold */
  LK_ENTRY *lk_entry_pool;	/* local pool of lock entries, used only by the thread that set lk_entry_pool_busy
				 * (server start and shutdown fill and free it without the flag, on one thread) */
  int lk_entry_pool_count;	/* Current count of lock entries in local pool. */
  bool lk_entry_pool_busy;	/* a thread of the transaction is using lk_entry_pool and its count (atomic access) */
  bool is_waited_for;		/* another transaction waited for a lock of this one; stays set until this one ends
				 * (atomic access) */
  int inst_hold_count;		/* # of entries in inst_hold_list */
  int class_hold_count;		/* # of entries in class_hold_list */
  int fp_count;			/* # of fastpath entries in class_hold_list and root_class_hold */

  LK_TRAN_TRANSIENT transient;
  int escalated_count;		/* class entries with escalated_from set; written by the one thread inside (lock_group) */
#if !defined (NDEBUG)
  THREAD_ENTRY *transient_scope_opener[LK_TRANSIENT_SCOPE_OPENERS];	/* by depth, for the closer to match */
#endif
  bool reclaimed_only_transient;	/* the last reclaim of instance locks took only this statement's requests */

  LK_ENTRY *waiting;		/* waiting lock entry */

  /* the row our self-lock wait is about (lock_wait_transaction_mvccid ()), under hold_mutex: wait_target is set while
   * wait_target_mvccid, the owner's MVCCID, is not MVCCID_NULL */
  MVCCID wait_target_mvccid;
  LK_WAIT_TARGET wait_target;

  lk_tran_deferred_wake deferred_wake;

  /* non two phase lock list */
  pthread_mutex_t non2pl_mutex;	/* mutex for non2pl_list */
  LK_ENTRY *non2pl_list;	/* non2pl list */
  int num_incons_non2pl;	/* # of inconsistent non2pl */

  /* lock escalation related fields */
  bool lock_escalation_on;

  bool never_victim;		/* the deadlock detector chooses another transaction of a cycle (lock_set_never_victim ()) */

  lock_group group;		/* constructed in place: the table is malloc'd */
};

typedef struct lk_init_state LK_INIT_STATE;
struct lk_init_state
{
  bool tran_lock_table_initialized;
  int tran_lock_table_initialized_count;
  bool object_lock_structures_initialized;
  bool deadlock_detection_initialized;

  // *INDENT-OFF*
  lk_init_state ()
    : tran_lock_table_initialized (false)
    , tran_lock_table_initialized_count (0)
    , object_lock_structures_initialized (false)
    , deadlock_detection_initialized (false)
  {
  }
  // *INDENT-ON*
};

/*
 * Lock Manager Global Data Structure
 */
// *INDENT-OFF*
using lk_hashmap_type = cubthread::lockfree_hashmap<LK_RES_KEY, LK_RES>;
using lk_hashmap_iterator = lk_hashmap_type::iterator;
// *INDENT-ON*

typedef struct lk_global_data LK_GLOBAL_DATA;
struct lk_global_data
{
  LK_CONFIG config;
  LK_INIT_STATE init_state;

  /* object lock table including hash table */
  lk_hashmap_type m_obj_hash_table;
  LF_FREELIST obj_free_entry_list;

  /* transaction lock table */
  LK_TRAN_LOCK *tran_lock_table;	/* transaction lock hold table */
  /* indices tran_lock_table and TWFG_node hold: every index the transaction table can hand out, prepared 2PC
   * branches included. config.num_trans counts the transactions that work. */
  int num_tran_indices;

  /* deadlock detection related fields */
  pthread_mutex_t DL_detection_mutex;
  struct timeval last_deadlock_run;	/* last deadlock detection time */
  LK_WFG_NODE *TWFG_node;	/* transaction WFG node */
  LK_WFG_EDGE *TWFG_edge;	/* transaction WFG edge */
  LK_WFG_EDGE *TWFG_edge_storage;	/* reusable WFG edge storage */
  LK_DEADLOCK_VICTIM *victims;	/* deadlock victims selected in current detection */
  LK_DEADLOCK_WAKE deadlock_wakes[LK_MAX_DEADLOCK_WAKES];	/* wakes sent instead of victims */
  int n_deadlock_wakes;
  int max_TWFG_edge;
  int TWFG_free_edge_idx;
  int global_edge_seq_num;

  /* miscellaneous things */
  short no_victim_case_count;
  // *INDENT-OFF*
  std::atomic_int deadlock_and_timeout_detector;
  alignas (64) std::atomic<UINT64> tran_wake_generation;	/* bumped by every wake; not on the detector's line */
  // *INDENT-ON*

  // *INDENT-OFF*
  lk_global_data ()
    : config {}
    , init_state {}
    , m_obj_hash_table {}
    , obj_free_entry_list LF_FREELIST_INITIALIZER
    , tran_lock_table (NULL)
    , num_tran_indices (0)
    , DL_detection_mutex PTHREAD_MUTEX_INITIALIZER
    , last_deadlock_run { 0, 0 }
    , TWFG_node (NULL)
    , TWFG_edge (NULL)
    , TWFG_edge_storage (NULL)
    , victims (NULL)
    , deadlock_wakes {}
    , n_deadlock_wakes (0)
    , max_TWFG_edge (0)
    , TWFG_free_edge_idx (0)
    , global_edge_seq_num (0)
    , no_victim_case_count (0)
    , deadlock_and_timeout_detector { 0 }
    , tran_wake_generation { 0 }
  {
  }
  // *INDENT-ON*
};

LK_GLOBAL_DATA lk_Gl;

#if defined(SERVER_MODE)
/*
 * The fastpath of weak class locks (CBRD-27430).
 *
 * IS, IX and SCH_S are compatible with one another, so a transaction that takes one of them on a class no strong
 * lock is on need not enter the class resource's holder list: the entry stays in the transaction's own hold list
 * (is_fastpath, res_head == NULL), under hold_mutex alone.  A statement then takes no res_mutex for its class lock,
 * neither at the grant nor at the commit.
 *
 * lk_Fp_close_count[hash (class)] closes the fastpath of its classes while it is not 0.  It counts the requests for
 * another mode (S, SIX, X, SCH_M, BU) from before they take res_mutex until they fail or their entry is freed or
 * lowered to a weak mode, the non2pl entries of a class (a shared grant marks and removes them), and the readers of
 * a class's holder list.  A weak request reads it inside its hold_mutex; who raised it then takes res_mutex and
 * moves every transaction's fastpath entry of the class into the holder list, each under its hold_mutex
 * (lock_fp_transfer_all ()).  So either the entry was linked before the mover took that hold_mutex, or the weak
 * request sees the count.  Mutex order: res_mutex, then hold_mutex.
 */
#define LK_FP_CLOSE_PARTITIONS 1024

// *INDENT-OFF*
static std::atomic<int> lk_Fp_close_count[LK_FP_CLOSE_PARTITIONS];
// *INDENT-ON*

static inline bool
lock_fp_is_weak_mode (LOCK lock)
{
  return lock == IS_LOCK || lock == IX_LOCK || lock == SCH_S_LOCK;
}

// *INDENT-OFF*
static inline std::atomic<int> &
lock_fp_close_count (const OID * class_oid)
{
  unsigned int h = (unsigned int) class_oid->pageid * 2654435761u;

  h ^= (unsigned int) class_oid->slotid * 40503u;
  h ^= (unsigned int) class_oid->volid;
  return lk_Fp_close_count[h & (LK_FP_CLOSE_PARTITIONS - 1)];
}
// *INDENT-ON*

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* the class of a class entry, NULL for a row entry, whose key_oid is not set */
static inline const OID *
lock_fp_class_of (const LK_ENTRY * entry_ptr)
{
  return (entry_ptr->res_head == NULL || entry_ptr->res_head->key.type == LOCK_RESOURCE_CLASS
	  || entry_ptr->res_head->key.type == LOCK_RESOURCE_ROOT_CLASS) ? &entry_ptr->key_oid : NULL;
}

/* the end of a step of the fastpath model on the class a path test drives (unit_tests/tla_paths/CBRD-27430-fp684);
 * a scan of the hold lists stops after the hold list of each transaction the test drives */
#define LOCK_FP_STEP(site, class_oid) \
  do { if (UNIT_TEST_CHOICE ("lockfp.class", class_oid, false)) { UNIT_TEST_STEP (site); } } while (0)
#define LOCK_FP_ENTRY_STEP(site, entry_ptr) LOCK_FP_STEP (site, lock_fp_class_of (entry_ptr))
#define LOCK_FP_SCAN_STEP(tran_lock) \
  do { if (UNIT_TEST_CHOICE ("lockfp.scan", tran_lock, false)) { UNIT_TEST_STEP ("lockfp.scanned"); } } while (0)
#else
#define LOCK_FP_STEP(site, class_oid) ((void) 0)
#define LOCK_FP_ENTRY_STEP(site, entry_ptr) ((void) 0)
#define LOCK_FP_SCAN_STEP(tran_lock) ((void) 0)
#endif /* CUBRID_UNIT_TEST_ENABLED */

/* the read of a class's close count inside the transaction's hold_mutex */
static inline bool
lock_fp_reads_zero (const OID * class_oid)
{
  const bool is_zero = lock_fp_close_count (class_oid).load (std::memory_order_acquire) == 0;

  LOCK_FP_STEP ("lockfp.read", class_oid);
  return is_zero;
}

/* the part of an entry's initialization the fastpath reads: res is NULL for a fastpath entry, whose caller sets
 * key_oid */
static inline void
lock_fp_initialize_entry (LK_ENTRY * entry_ptr, const LK_RES * res)
{
  if (res != NULL && (res->key.type == LOCK_RESOURCE_CLASS || res->key.type == LOCK_RESOURCE_ROOT_CLASS))
    {
      entry_ptr->key_oid = res->key.oid;
    }
  entry_ptr->is_fastpath = false;
  entry_ptr->holds_close_count = false;
}

static bool lock_fp_try_grant (THREAD_ENTRY * thread_p, int tran_index, LF_TRAN_ENTRY * t_entry, const OID * oid,
			       LOCK lock, LK_ENTRY * class_entry, LK_ENTRY ** entry_out, bool * is_fastpath_out);
static void lock_fp_transfer_own (LK_RES * res_ptr, LK_ENTRY * entry_ptr);
static void lock_fp_transfer_all (LK_RES * res_ptr, const OID * class_oid);
static void lock_fp_self_transfer (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr);
static bool lock_fp_release_entry (THREAD_ENTRY * thread_p, LF_TRAN_ENTRY * t_entry, LK_ENTRY * entry_ptr);
static LK_RES *lock_fp_enter_class_res (THREAD_ENTRY * thread_p, const OID * class_oid);
static void lock_fp_leave_class_res (THREAD_ENTRY * thread_p, LK_RES * res_ptr, const OID * class_oid);
static void lock_fp_transfer_every_class (THREAD_ENTRY * thread_p);
#endif /* SERVER_MODE */

/* size of each data structure */
static const int SIZEOF_LK_LOCKINFO = sizeof (LK_LOCKINFO);
static const int SIZEOF_LK_DEADLOCK_VICTIM = sizeof (LK_DEADLOCK_VICTIM);
static const int SIZEOF_LK_WFG_NODE = sizeof (LK_WFG_NODE);
static const int SIZEOF_LK_WFG_EDGE = sizeof (LK_WFG_EDGE);
static const int SIZEOF_LK_TRAN_LOCK = sizeof (LK_TRAN_LOCK);

static const int SIZEOF_LK_RES = sizeof (LK_RES);
static const int SIZEOF_LK_ENTRY_BLOCK = sizeof (LK_ENTRY_BLOCK);
static const int SIZEOF_LK_RES_BLOCK = sizeof (LK_RES_BLOCK);
static const int SIZEOF_LK_ACQ_LOCK = sizeof (LK_ACQ_LOCK);

/* miscellaneous constants */
static const int LK_SLEEP_MAX_COUNT = 3;
#define LK_LOCKINFO_FIXED_COUNT	30
#define DEFAULT_WAIT_USERS	10
static const int LK_COMPOSITE_LOCK_OID_INCREMENT = 100;
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
static int victim_count;
#else /* !SERVER_MODE */
static int lk_Standalone_has_xlock = 0;
#define LK_SET_STANDALONE_XLOCK(lock)					      \
  do {									      \
    if ((lock) == SCH_M_LOCK || (lock) == X_LOCK || lock == IX_LOCK	      \
	|| lock == SIX_LOCK)						      \
      {									      \
	lk_Standalone_has_xlock = true;					      \
      }									      \
  } while (0)
#endif /* !SERVER_MODE */

const size_t DEFAULT_LOCK_WAITING_THREAD_ARRAY_SIZE = 10;
// *INDENT-OFF*
using tran_lock_waiters_array_type = std::array<THREAD_ENTRY *, DEFAULT_LOCK_WAITING_THREAD_ARRAY_SIZE>;
// *INDENT-ON*

#if defined(SERVER_MODE)
static LK_CONFIG lock_make_default_config (void);
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
static void lock_initialize_entry (LK_ENTRY * entry_ptr);
static void lock_initialize_entry_as_granted (LK_ENTRY * entry_ptr, int tran_index, LK_RES * res, LOCK lock);
static void lock_initialize_entry_as_blocked (LK_ENTRY * entry_ptr, THREAD_ENTRY * thread_p, int tran_index,
					      LK_RES * res, LOCK lock);
static void lock_initialize_entry_as_non2pl (LK_ENTRY * entry_ptr, int tran_index, LK_RES * res, LOCK lock);
static void lock_initialize_resource_as_allocated (LK_RES * res_ptr, LOCK lock);
static unsigned int lock_get_hash_value (const OID * oid, int htsize);
static LK_CONFIG lock_make_runtime_config (void);
static int lock_initialize_with_config (const LK_CONFIG * config);
static int lock_initialize_tran_lock_table (void);
static int lock_initialize_tran_lock_slot (LK_TRAN_LOCK * tran_lock, int tran_index);
static int lock_initialize_object_lock_structures (void);
static int lock_initialize_deadlock_detection (void);
static int lock_expand_tran_lock_slots (int total_indices);
static int lock_expand_twfg_node (int total_indices);
static int lock_remove_resource (THREAD_ENTRY * thread_p, LK_RES * res_ptr);
static void lock_finalize_tran_lock_table (void);
static void lock_finalize_object_lock_structures (void);
static void lock_finalize_deadlock_detection (void);
static void lock_insert_into_tran_hold_list (LK_ENTRY * entry_ptr, int owner_tran_index);
static int lock_delete_from_tran_hold_list (LK_ENTRY * entry_ptr, int owner_tran_index);
static void lock_move_to_head_of_tran_hold_list (LK_ENTRY * entry_ptr);
static void lock_insert_into_tran_non2pl_list (LK_ENTRY * non2pl, int owner_tran_index);
static int lock_delete_from_tran_non2pl_list (LK_ENTRY * non2pl, int owner_tran_index);
static LK_ENTRY *lock_find_tran_hold_entry (THREAD_ENTRY * thread_p, int tran_index, const OID * oid, bool is_class,
					    LOCK * granted_mode = NULL);
static LOCK lock_find_tran_hold_mode (THREAD_ENTRY * thread_p, int tran_index, const OID * oid, bool is_class);
static bool lock_force_timeout_expired_wait_transactions (void *thrd_entry);
static bool lock_is_local_deadlock_detection_interval_up (void);
static void lock_detect_local_deadlock (THREAD_ENTRY * thread_p);
static LK_ENTRY *lock_add_non2pl_lock (THREAD_ENTRY * thread_p, LK_RES * res_ptr, int tran_index, LOCK lock);
static void lock_position_holder_entry (LK_RES * res_ptr, LK_ENTRY * entry_ptr);
static const char *lock_res_desc_format (int msgnum);
static bool lock_describe_resource (THREAD_ENTRY * thread_p, const LK_RES * res_ptr, const LK_WAIT_TARGET * target,
				    char *desc, size_t desc_size);
static void lock_describe_instance (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, char *desc,
				    size_t desc_size);
static void lock_set_wait_target (int tran_index, MVCCID mvccid, const LK_WAIT_TARGET * target);
static bool lock_get_wait_target_locked (const LK_TRAN_LOCK * tran_lock, const LK_ENTRY * wait_entry,
					 LK_WAIT_TARGET * target);
static bool lock_get_wait_target (const LK_ENTRY * wait_entry, LK_WAIT_TARGET * target);
static MVCCID lock_get_row_wait_owner (int tran_index, const OID * oid);
static int lock_add_row_wait_owner (MVCCID * owners, int nowners, int tran_index, const OID * oid);
static void lock_set_error_for_timeout (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr);
static void lock_set_tran_abort_reason (int tran_index, TRAN_ABORT_REASON abort_reason);
static LOCK_WAIT_STATE lock_suspend (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr, int wait_msecs);
static void lock_resume (LK_ENTRY * entry_ptr, int state);
static bool lock_wakeup_deadlock_victim_timeout (int tran_index);
static bool lock_wakeup_deadlock_victim_aborted (int tran_index);
static void lock_grant_blocked_holder (THREAD_ENTRY * thread_p, LK_RES * res_ptr);
static int lock_grant_blocked_waiter (THREAD_ENTRY * thread_p, LK_RES * res_ptr);
static void lock_mark_holders_waited_for (const LK_RES * res_ptr);
static void lock_grant_blocked_waiter_partial (THREAD_ENTRY * thread_p, LK_RES * res_ptr, LK_ENTRY * from_whom);
static int lock_object_with_flag (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock,
				  int cond_flag, bool mark_transient, bool ahead_of_waiters);
static bool lock_check_escalate (THREAD_ENTRY * thread_p, LK_ENTRY * class_entry, LK_TRAN_LOCK * tran_lock);
static void lock_reset_transient_state (LK_TRAN_LOCK * tran_lock);
static int lock_current_transient_scope (const LK_TRAN_TRANSIENT * transient);
static void lock_count_transient (LK_TRAN_TRANSIENT * transient, LK_ENTRY * entry_ptr);
static void lock_end_transient_count (LK_TRAN_TRANSIENT * transient, LK_ENTRY * entry_ptr, int scope);
static void lock_check_transient_marks (const LK_TRAN_LOCK * tran_lock, int ended);
static void lock_release_transient_object_locks (THREAD_ENTRY * thread_p);
static void lock_forget_transient_object_locks (THREAD_ENTRY * thread_p);
static void lock_end_escalated_class_lock (THREAD_ENTRY * thread_p, bool lower);
static void lock_withdraw_escalation_record (THREAD_ENTRY * thread_p, LK_TRAN_LOCK * tran_lock, LK_ENTRY * class_entry);
static bool lock_grant_row_by_class_lock (THREAD_ENTRY * thread_p, int tran_index, LK_ENTRY * class_entry,
					  LOCK class_lock, LOCK lock, bool outlives_statement);
static LOCK lock_escalation_mode (LOCK class_mode);
static int lock_escalate_if_needed (THREAD_ENTRY * thread_p, LK_ENTRY * class_entry, int tran_index);
static int lock_internal_hold_lock_object_instant (THREAD_ENTRY * thread_p, int tran_index, const OID * oid,
						   const OID * class_oid, LOCK lock);
static int lock_internal_perform_lock_object (THREAD_ENTRY * thread_p, int tran_index, LK_RES_KEY search_key,
					      LOCK lock, int wait_msecs, LK_ENTRY ** entry_addr_ptr,
					      LK_ENTRY * class_entry, bool ahead_of_waiters = false,
					      bool outlives_statement = true);
static bool lock_res_held_only_by_writers (LK_RES * res_ptr);
static bool lock_holder_is_snapshot_exporter (int tran_index, const LK_RES * res_ptr, LOCK lock);
static bool lock_internal_unlock_entry (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr, bool release_flag,
					bool move_to_non2pl);
static void lock_internal_perform_unlock_object (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr, bool release_flag,
						 bool move_to_non2pl);
static void lock_unlock_all_hold_list (THREAD_ENTRY * thread_p, int tran_index, LK_ENTRY ** list, int count,
				       const char *name);
static void lock_unlock_all_non2pl_list (THREAD_ENTRY * thread_p, int tran_index, LK_TRAN_LOCK * tran_lock);
static void lock_report_corrupt_hold_list (THREAD_ENTRY * thread_p, int tran_index, const char *name, int count,
					   const char *corrupt, const LK_ENTRY * entry_ptr,
					   const LK_ENTRY_BEFORE * before, const char *key_note)
  __attribute__ ((noinline, cold));
static void lock_unlock_object_by_isolation (THREAD_ENTRY * thread_p, int tran_index, TRAN_ISOLATION isolation,
					     const OID * class_oid, const OID * oid);
static void lock_unlock_inst_locks_of_class_by_isolation (THREAD_ENTRY * thread_p, int tran_index,
							  TRAN_ISOLATION isolation, const OID * class_oid);
static int lock_internal_demote_class_lock (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr, LOCK to_be_lock,
					    LOCK * ex_lock);
static void lock_demote_all_shared_class_locks (THREAD_ENTRY * thread_p, int tran_index);
static void lock_unlock_shared_inst_lock (THREAD_ENTRY * thread_p, int tran_index, const OID * inst_oid);
static void lock_remove_all_class_locks (THREAD_ENTRY * thread_p, int tran_index, LOCK lock);
static void lock_remove_non2pl (THREAD_ENTRY * thread_p, LK_ENTRY * non2pl, int tran_index);
static void lock_update_non2pl_list (THREAD_ENTRY * thread_p, LK_RES * res_ptr, int tran_index, LOCK lock);
static int lock_add_WFG_edge (int from_tran_index, int to_tran_index, int holder_flag, INT64 edge_wait_stime);
static void lock_select_deadlock_victim (THREAD_ENTRY * thread_p, int s, int t);
static void lock_dump_deadlock_victims (THREAD_ENTRY * thread_p, FILE * outfile);
static int lock_compare_lock_info (const void *lockinfo1, const void *lockinfo2);
static float lock_wait_msecs_to_secs (int msecs);
static void lock_dump_resource (THREAD_ENTRY * thread_p, FILE * outfp, LK_RES * res_ptr);

static void lock_increment_class_granules (LK_ENTRY * class_entry);

static void lock_decrement_class_granules (LK_ENTRY * class_entry);
static LK_ENTRY *lock_find_class_entry (int tran_index, const OID * class_oid, LOCK * granted_mode = NULL);

static void lock_event_log_tran_locks (THREAD_ENTRY * thread_p, FILE * log_fp, int tran_index);
static void lock_event_log_deadlock_locks (THREAD_ENTRY * thread_p, FILE * log_fp, int tran_index, bool log_trunc,
					   int log_num_entries, LK_DEADLOCK_LOG_ENTRY * log_entries);
static bool lock_res_has_entry (const LK_RES * res_ptr, const LK_ENTRY * entry, int tran_index);
static void lock_event_log_blocked_lock (THREAD_ENTRY * thread_p, FILE * log_fp, LK_ENTRY * entry);
static void lock_event_log_blocking_locks (THREAD_ENTRY * thread_p, FILE * log_fp, LK_ENTRY * wait_entry);
static void lock_event_log_lock_info (THREAD_ENTRY * thread_p, FILE * log_fp, LK_ENTRY * entry,
				      const LK_WAIT_TARGET * target);
static void lock_event_log_table_name (THREAD_ENTRY * thread_p, FILE * log_fp, const OID * class_oid);
static void lock_event_log_self_lock_owner (THREAD_ENTRY * thread_p, FILE * log_fp, MVCCID mvccid, const OID * oid,
					    const OID * class_oid, int waiter_tran_index);
static void lock_event_set_tran_wait_entry (int tran_index, LK_ENTRY * entry);
static void lock_event_set_xasl_id_to_entry (int tran_index, LK_ENTRY * entry);
static LK_RES_KEY lock_create_mvccid_search_key (MVCCID mvccid);
#if defined (SERVER_MODE)
static bool lock_is_safe_lock_with_page (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr);
static bool lock_entry_is_prequeued (const LK_ENTRY * entry_ptr);
static bool lock_entry_is_asleep (const LK_ENTRY * entry_ptr);
static void lock_recompute_total_waiters_mode (LK_RES * res_ptr);
static void lock_grant_waiting_entry (THREAD_ENTRY * thread_p, LK_RES * res_ptr, LK_ENTRY * prev, LK_ENTRY * entry_ptr);
static bool lock_ask_row_handoff (THREAD_ENTRY * thread_p, int tran_index, LK_RES * res_ptr, LK_ENTRY * entry_ptr,
				  bool conversion, bool * asked);
static bool lock_resolve_cycle_by_wake (int s, int t);
static void lock_send_deadlock_wakes (THREAD_ENTRY * thread_p);
static bool lock_is_never_victim (int tran_index);
static int lock_transaction_mvccid_with_wait (THREAD_ENTRY * thread_p, MVCCID mvccid, LOCK lock, int wait_msecs);
static INT64 lock_monotonic_msecs (void);
static int lock_find_self_lock_owner (THREAD_ENTRY * thread_p, MVCCID mvccid);
static int lock_recheck_wait_left (const THREAD_ENTRY * thread_p, MVCCID mvccid, int trid, int wait_msecs,
				   INT64 * waited_msecs);
static void lock_recheck_add_waited (THREAD_ENTRY * thread_p, MVCCID mvccid, int trid, int wait_msecs,
				     INT64 waited_msecs, INT64 start_msecs);
static LK_RECHECK_DECISION lock_recheck_decide (THREAD_ENTRY * thread_p, MVCCID mvccid, const OID * held_row,
						UINT64 * wake_gen, int *owner_tran_index);
static bool lock_deferred_wake_send (THREAD_ENTRY * thread_p, int tran_index, MVCCID mvccid, UINT64 epoch);
static void lock_wake_mvccid_waiters (THREAD_ENTRY * thread_p, MVCCID mvccid, UINT64 packed_row);
static LK_ENTRY *lock_find_row_handoff_owner (LK_RES * res_ptr, int tran_index, int owner_tran_index,
					      MVCCID owner_mvccid, bool transient, LK_ENTRY ** mine, bool * stale);
static void lock_remove_row_holder (THREAD_ENTRY * thread_p, LK_RES * res_ptr, LK_ENTRY * mine, int tran_index,
				    bool transient);
static LK_HAND_RESULT lock_hand_row_to_owner (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid,
					      int owner_tran_index, MVCCID owner_mvccid, bool transient);
static LK_HAND_RESULT lock_wait_handed_row_back (THREAD_ENTRY * thread_p, LK_RES * res_ptr, LK_ENTRY * entry_ptr,
						 LK_ENTRY * class_entry, MVCCID owner_mvccid, bool transient);
#endif /* SERVER_MODE */

static LK_ENTRY *lock_get_new_entry (int tran_index, LF_TRAN_ENTRY * tran_entry, LF_FREELIST * freelist);
static void lock_free_entry (int tran_index, LF_TRAN_ENTRY * tran_entry, LF_FREELIST * freelist, LK_ENTRY * lock_entry);

static void lock_victimize_first_thread_mapfunc (THREAD_ENTRY & thread_ref, bool & stop_mapper, int core,
						 bool & victimized);
static void lock_check_timeout_expired_and_count_suspended_mapfunc (THREAD_ENTRY & thread_ref, bool & stop_mapper,
								    size_t & suspend_count);
static void lock_get_transaction_lock_waiting_threads_mapfunc (THREAD_ENTRY & thread_ref, bool & stop_mapper,
							       int tran_index,
							       tran_lock_waiters_array_type & tran_lock_waiters,
							       size_t & count);
static void lock_get_transaction_lock_waiting_threads (int tran_index, tran_lock_waiters_array_type & tran_lock_waiters,
						       size_t & count);

// *INDENT-OFF*
static cubthread::daemon *lock_Deadlock_detect_daemon = NULL;

static void lock_deadlock_detect_daemon_init ();
static void lock_deadlock_detect_daemon_destroy ();
// *INDENT-ON*

/* object lock entry */
static void *lock_alloc_entry (void);
static int lock_dealloc_entry (void *res);
static int lock_init_entry (void *res);
static int lock_uninit_entry (void *res);

LF_ENTRY_DESCRIPTOR obj_lock_entry_desc = {
  offsetof (LK_ENTRY, stack),
  offsetof (LK_ENTRY, next),
  offsetof (LK_ENTRY, del_id),
  0,				/* does not have a key, not used in a hash table */
  0,				/* does not have a mutex, protected by resource mutex */
  LF_EM_NOT_USING_MUTEX,
  LF_ENTRY_DESCRIPTOR_MAX_ALLOC,
  lock_alloc_entry,
  lock_dealloc_entry,
  lock_init_entry,
  lock_uninit_entry,
  NULL,
  NULL,
  NULL,				/* no key */
  NULL				/* no inserts */
};

/*
 * Object lock resource
 */
static void *lock_alloc_resource (void);
static int lock_dealloc_resource (void *res);
static int lock_init_resource (void *res);
static int lock_uninit_resource (void *res);
static int lock_res_key_copy (void *src, void *dest);
static unsigned int lock_res_key_hash (void *key, int htsize);

LF_ENTRY_DESCRIPTOR lk_Obj_lock_res_desc = {
  offsetof (LK_RES, stack),
  offsetof (LK_RES, hash_next),
  offsetof (LK_RES, del_id),
  offsetof (LK_RES, key),
  offsetof (LK_RES, res_mutex),
  LF_EM_USING_MUTEX,
  LF_ENTRY_DESCRIPTOR_MAX_ALLOC,
  lock_alloc_resource,
  lock_dealloc_resource,
  lock_init_resource,
  lock_uninit_resource,
  lock_res_key_copy,
  lock_res_key_compare,
  lock_res_key_hash,
  NULL				/* no inserts */
};
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
LK_RES_KEY
lock_create_search_key (const OID * oid, const OID * class_oid)
{
  LK_RES_KEY search_key;

  /* copy *IDs */
  if (oid != NULL)
    {
      COPY_OID (&search_key.oid, oid);
    }
  else
    {
      OID_SET_NULL (&search_key.oid);
    }

  if (class_oid != NULL)
    {
      COPY_OID (&search_key.class_oid, class_oid);
    }
  else
    {
      OID_SET_NULL (&search_key.class_oid);
    }

  /* set correct type (object-typed resources only; a transaction self-lock key is built explicitly by
   * lock_create_mvccid_search_key, never inferred here). */
  if (oid != NULL && OID_IS_ROOTOID (oid))
    {
      search_key.type = LOCK_RESOURCE_ROOT_CLASS;
    }
  else
    {
      if (class_oid == NULL || OID_IS_ROOTOID (class_oid))
	{
	  search_key.type = LOCK_RESOURCE_CLASS;
	}
      else
	{
	  search_key.type = LOCK_RESOURCE_INSTANCE;
	}
    }

  /* object-typed keys only; TRANSACTION keys come from lock_create_mvccid_search_key */
  assert (search_key.type != LOCK_RESOURCE_TRANSACTION);

  /* done! */
  return search_key;
}

/*
 * lock_create_mvccid_search_key - Build a TRANSACTION-typed lock resource key from an MVCCID.
 *
 *   mvccid(in): the inserter's MVCCID, stored natively (full 64-bit, no OID packing)
 *
 * Note: the transaction self-lock lets unique-key/FK checks wait for an in-progress inserter that takes
 *	 no per-row X-lock. lock_res_key_{hash,compare,copy} treat the MVCCID as the active key member.
 */
static LK_RES_KEY
lock_create_mvccid_search_key (MVCCID mvccid)
{
  /* Value-initialize (also zeroes reserved), then set mvccid; do not write the OID member afterwards.
   * lock_res_key_{hash,compare,copy} dispatch on type and read only mvccid for this key. */
  /* *INDENT-OFF* */
  LK_RES_KEY search_key = {};
  /* *INDENT-ON* */

  search_key.type = LOCK_RESOURCE_TRANSACTION;
  search_key.mvccid = mvccid;
  return search_key;
}

static void *
lock_alloc_entry (void)
{
  return malloc (sizeof (LK_ENTRY));
}

static int
lock_dealloc_entry (void *res)
{
  free (res);
  return NO_ERROR;
}

static int
lock_init_entry (void *entry)
{
  LK_ENTRY *entry_ptr = (LK_ENTRY *) entry;
  if (entry_ptr != NULL)
    {
      lock_fp_initialize_entry (entry_ptr, NULL);
      return NO_ERROR;
    }
  else
    {
      assert (false);
      return ER_FAILED;
    }
}

static int
lock_uninit_entry (void *entry)
{
  LK_ENTRY *entry_ptr = (LK_ENTRY *) entry;

  if (entry_ptr == NULL)
    {
      return ER_FAILED;
    }

  entry_ptr->tran_index = -1;
  entry_ptr->thrd_entry = NULL;
  entry_ptr->transient_count = 0;
  entry_ptr->transient_scope = 0;
  entry_ptr->escalated_from = NULL_LOCK;

  return NO_ERROR;
}

// *INDENT-OFF*
lk_res::lk_res ()
{
  pthread_mutex_init (&res_mutex, NULL);
}

lk_res::~lk_res ()
{
  pthread_mutex_destroy (&res_mutex);
}
// *INDENT-ON*

static void *
lock_alloc_resource (void)
{
  LK_RES *res_ptr = (LK_RES *) malloc (sizeof (LK_RES));
  if (res_ptr != NULL)
    {
      pthread_mutex_init (&(res_ptr->res_mutex), NULL);
    }
  return res_ptr;
}

static int
lock_dealloc_resource (void *res)
{
  LK_RES *res_ptr = (LK_RES *) res;
  if (res_ptr != NULL)
    {
      pthread_mutex_destroy (&res_ptr->res_mutex);
      free (res_ptr);
      return NO_ERROR;
    }
  else
    {
      assert (false);
      return ER_FAILED;
    }
}

static int
lock_init_resource (void *res)
{
  LK_RES *res_ptr = (LK_RES *) res;

  if (res_ptr == NULL)
    {
      return ER_FAILED;
    }

  res_ptr->total_holders_mode = NULL_LOCK;
  res_ptr->total_waiters_mode = NULL_LOCK;
  res_ptr->holder = NULL;
  res_ptr->waiter = NULL;
  res_ptr->non2pl = NULL;
  res_ptr->hash_next = NULL;

  return NO_ERROR;
}

static int
lock_uninit_resource (void *res)
{
  LK_RES *res_ptr = (LK_RES *) res;

  if (res == NULL)
    {
      return ER_FAILED;
    }

  assert (res_ptr->holder == NULL);
  assert (res_ptr->waiter == NULL);
  assert (res_ptr->non2pl == NULL);

  /* TO BE FILLED IN AS NECESSARY */

  return NO_ERROR;
}

static int
lock_res_key_copy (void *src, void *dest)
{
  LK_RES_KEY *src_k = (LK_RES_KEY *) src;
  LK_RES_KEY *dest_k = (LK_RES_KEY *) dest;

  if (src_k == NULL || dest_k == NULL)
    {
      return ER_FAILED;
    }

  dest_k->type = src_k->type;
  switch (src_k->type)
    {
    case LOCK_RESOURCE_INSTANCE:
      COPY_OID (&dest_k->oid, &src_k->oid);
      COPY_OID (&dest_k->class_oid, &src_k->class_oid);
      break;

    case LOCK_RESOURCE_CLASS:
    case LOCK_RESOURCE_ROOT_CLASS:
      COPY_OID (&dest_k->oid, &src_k->oid);
      OID_SET_NULL (&dest_k->class_oid);
      break;

    case LOCK_RESOURCE_TRANSACTION:
      /* transaction self-lock: the MVCCID is the active key member */
      dest_k->mvccid = src_k->mvccid;
      break;

    default:
      /* something is wrong */
      assert (false);
      return ER_FAILED;
    }

  return NO_ERROR;
}

int
lock_res_key_compare (void *k1, void *k2)
{
  LK_RES_KEY *k1_k = (LK_RES_KEY *) k1;
  LK_RES_KEY *k2_k = (LK_RES_KEY *) k2;

  if (k1_k == NULL || k2_k == NULL)
    {
      return 1;
    }

  if (k1_k->type != k2_k->type)
    {
      /* different resource types never alias (type is part of the key identity) */
      return 1;
    }

  switch (k1_k->type)
    {
    case LOCK_RESOURCE_INSTANCE:
    case LOCK_RESOURCE_CLASS:
    case LOCK_RESOURCE_ROOT_CLASS:
      /* fast and dirty oid comparison */
      return OID_EQ (&k1_k->oid, &k2_k->oid) ? 0 : 1;

    case LOCK_RESOURCE_TRANSACTION:
      /* transaction self-lock: compare the full 64-bit MVCCID */
      return (k1_k->mvccid == k2_k->mvccid) ? 0 : 1;

    default:
      /* unfortunately, there's no error reporting here, but an always-true comparison will generate errors early on
       * and is easier to spot */
      assert (false);
      return 0;
    }
}

static unsigned int
lock_res_key_hash (void *key, int htsize)
{
  LK_RES_KEY *key_k = (LK_RES_KEY *) key;

  if (key_k == NULL)
    {
      assert (false);
      return 0;
    }

  if (key_k->type == LOCK_RESOURCE_TRANSACTION)
    {
      /* transaction self-lock: hash the MVCCID (one LK_RES per MVCCID). Bucket collisions with other
       * keys/MVCCIDs are disambiguated by lock_res_key_compare. */
      return (unsigned int) (key_k->mvccid % (unsigned int) htsize);
    }

  return LK_OBJ_LOCK_HASH (&key_k->oid, htsize);
}

/* initialize lock entry as free state */
static void
lock_initialize_entry (LK_ENTRY * entry_ptr)
{
  entry_ptr->tran_index = -1;
  entry_ptr->thrd_entry = NULL;
  entry_ptr->res_head = NULL;
  entry_ptr->granted_mode = NULL_LOCK;
  entry_ptr->blocked_mode = NULL_LOCK;
  entry_ptr->next = NULL;
  entry_ptr->tran_next = NULL;
  entry_ptr->tran_prev = NULL;
  entry_ptr->class_entry = NULL;
  entry_ptr->ngranules = 0;
  entry_ptr->transient_count = 0;
  entry_ptr->transient_scope = 0;
  entry_ptr->escalated_from = NULL_LOCK;
  entry_ptr->shared_requested = false;
  entry_ptr->bind_index_in_tran = -1;
  XASL_ID_SET_NULL (&entry_ptr->xasl_id);
  lock_fp_initialize_entry (entry_ptr, NULL);
}

/* initialize lock entry as granted state */
static void
lock_initialize_entry_as_granted (LK_ENTRY * entry_ptr, int tran_index, LK_RES * res, LOCK lock)
{
  entry_ptr->tran_index = tran_index;
  entry_ptr->thrd_entry = NULL;
  entry_ptr->res_head = res;
  entry_ptr->granted_mode = lock;
  entry_ptr->blocked_mode = NULL_LOCK;
  entry_ptr->count = 1;
  entry_ptr->next = NULL;
  entry_ptr->tran_next = NULL;
  entry_ptr->tran_prev = NULL;
  entry_ptr->class_entry = NULL;
  entry_ptr->ngranules = 0;
  entry_ptr->transient_count = 0;
  entry_ptr->transient_scope = 0;
  entry_ptr->escalated_from = NULL_LOCK;
  entry_ptr->shared_requested = (lock == S_LOCK);
  lock_fp_initialize_entry (entry_ptr, res);

  lock_event_set_xasl_id_to_entry (tran_index, entry_ptr);
}

/* initialize lock entry as blocked state */
static void
lock_initialize_entry_as_blocked (LK_ENTRY * entry_ptr, THREAD_ENTRY * thread_p, int tran_index, LK_RES * res,
				  LOCK lock)
{
  entry_ptr->tran_index = tran_index;
  entry_ptr->thrd_entry = thread_p;
  entry_ptr->res_head = res;
  entry_ptr->granted_mode = NULL_LOCK;
  entry_ptr->blocked_mode = lock;
  entry_ptr->count = 1;
  entry_ptr->next = NULL;
  entry_ptr->tran_next = NULL;
  entry_ptr->tran_prev = NULL;
  entry_ptr->class_entry = NULL;
  entry_ptr->ngranules = 0;
  entry_ptr->transient_count = 0;
  entry_ptr->transient_scope = 0;
  entry_ptr->escalated_from = NULL_LOCK;
  entry_ptr->shared_requested = (lock == S_LOCK);
  lock_fp_initialize_entry (entry_ptr, res);

  lock_event_set_xasl_id_to_entry (tran_index, entry_ptr);
}

/* initialize lock entry as non2pl state */
static void
lock_initialize_entry_as_non2pl (LK_ENTRY * entry_ptr, int tran_index, LK_RES * res, LOCK lock)
{
  entry_ptr->tran_index = tran_index;
  entry_ptr->thrd_entry = NULL;
  entry_ptr->res_head = res;
  entry_ptr->granted_mode = lock;
  entry_ptr->blocked_mode = NULL_LOCK;
  entry_ptr->count = 0;
  entry_ptr->next = NULL;
  entry_ptr->tran_next = NULL;
  entry_ptr->tran_prev = NULL;
  entry_ptr->class_entry = NULL;
  entry_ptr->ngranules = 0;
  entry_ptr->transient_count = 0;
  entry_ptr->transient_scope = 0;
  entry_ptr->escalated_from = NULL_LOCK;
  entry_ptr->shared_requested = false;
  lock_fp_initialize_entry (entry_ptr, res);
  if (res->key.type == LOCK_RESOURCE_CLASS || res->key.type == LOCK_RESOURCE_ROOT_CLASS)
    {
      /* a grant on the fastpath would neither mark nor remove it: it closes the fastpath of its class */
      lock_fp_close_count (&entry_ptr->key_oid).fetch_add (1, std::memory_order_seq_cst);
      entry_ptr->holds_close_count = true;
    }
}

/* initialize lock resource as allocated state */
static void
lock_initialize_resource_as_allocated (LK_RES * res_ptr, LOCK lock)
{
  res_ptr->total_holders_mode = lock;
  res_ptr->total_waiters_mode = NULL_LOCK;
  res_ptr->holder = NULL;
  res_ptr->waiter = NULL;
  res_ptr->non2pl = NULL;
}

/*
 * lock_get_hash_value -
 *
 * return:
 *
 *   oid(in):
 */
static unsigned int
lock_get_hash_value (const OID * oid, int htsize)
{
  unsigned int next_base_slotid, addr;

  if (oid->slotid <= 0)
    {
      /* In an unique index, the OID and ClassOID of the last key are <root page's volid, root page's pageid, -1> and
       * <root page's volid, root page's pageid, 0>, recpectively. In a non-unique index, the OID of the last key is
       * <root page's volid, root page's pageid, -1> */
      addr = oid->pageid - oid->slotid;
    }
  else
    {
      next_base_slotid = 2;
      while (next_base_slotid <= (unsigned) oid->slotid)
	{
	  next_base_slotid = next_base_slotid * 2;
	}

      addr = oid->pageid + (htsize / next_base_slotid) * (2 * oid->slotid - next_base_slotid + 1);
    }

  return (addr % htsize);
}
#endif /* SERVER_MODE */

/*
 *  Private Functions Group: initialize/finalize major lock-manager structures
 *
 *   - lock_make_runtime_config()
 *   - lock_initialize_tran_lock_table()
 *   - lock_initialize_object_lock_structures()
 *   - lock_initialize_deadlock_detection()
 *   - lock_finalize_tran_lock_table()
 *   - lock_finalize_object_lock_structures()
 *   - lock_finalize_deadlock_detection()
 */

#if defined(SERVER_MODE)
/*
 * lock_reset_transient_state () - Put a transaction's statement-scoped bookkeeping back to its start state
 *   return: void
 *   tran_lock(in/out): the transaction's lock list
 *
 * Note: runs when the table is initialized and when a transaction ends.
 */
static void
lock_reset_transient_state (LK_TRAN_LOCK * tran_lock)
{
  tran_lock->transient.scope = 0;
  tran_lock->transient.total = 0;
  tran_lock->transient.uncounted_from = 0;
  tran_lock->escalated_count = 0;
  /* the outer totals are indexed by depth, so a transaction ending inside a scope leaves nothing to pop; overlaps
   * are rare, so their memory does not outlive the transaction */
  tran_lock->transient.overlap_count = 0;
  if (tran_lock->transient.overlap != NULL)
    {
      free_and_init (tran_lock->transient.overlap);
      tran_lock->transient.overlap_size = 0;
    }
}

/*
 * lock_initialize_tran_lock_table - Initialize the transaction lock hold table.
 *
 * return: error code
 *
 * Note:This function allocates the transaction lock hold table and
 *     initializes the table.
 */
static int
lock_initialize_tran_lock_table (void)
{
  int i;			/* loop variable */
  int error_code;

  /* allocate memory space for transaction lock table */
  lk_Gl.num_tran_indices = MAX_NTRAN_INDICES;
  lk_Gl.tran_lock_table = (LK_TRAN_LOCK *) malloc (SIZEOF_LK_TRAN_LOCK * lk_Gl.num_tran_indices);
  if (lk_Gl.tran_lock_table == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) (SIZEOF_LK_TRAN_LOCK * lk_Gl.num_tran_indices));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  lk_Gl.init_state.tran_lock_table_initialized = true;

  /* initialize all the entries of transaction lock table */
  for (i = 0; i < lk_Gl.num_tran_indices; i++)
    {
      error_code = lock_initialize_tran_lock_slot (&lk_Gl.tran_lock_table[i], i);
      if (error_code != NO_ERROR)
	{
	  lock_finalize_tran_lock_table ();
	  return error_code;
	}
      lk_Gl.init_state.tran_lock_table_initialized_count++;
    }

  return NO_ERROR;
}

/*
 * lock_initialize_tran_lock_slot - Set up the transaction lock hold entry of one transaction index
 *
 * return: error code
 *
 *   tran_lock(out): the slot
 *   tran_index(in): its transaction index
 *
 * Note: lock_initialize_tran_lock_table () and lock_expand_tran_lock_slots () set up their slots with this. The
 *     entry pool is built aside first, so a failure leaves the slot untouched and owning nothing; the caller counts
 *     the slot in tran_lock_table_initialized_count only once this succeeds.
 */
static int
lock_initialize_tran_lock_slot (LK_TRAN_LOCK * tran_lock, int tran_index)
{
  LK_ENTRY *pool = NULL;	/* entry pool built aside */
  LK_ENTRY *entry;
  int j;

  for (j = 0; j < lk_Gl.config.tran_local_pool_max_size; j++)
    {
      entry = (LK_ENTRY *) malloc (sizeof (LK_ENTRY));
      if (entry == NULL)
	{
	  while (pool != NULL)
	    {
	      entry = pool;
	      pool = pool->next;
	      free_and_init (entry);
	    }
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) (sizeof (LK_ENTRY)));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      lock_initialize_entry (entry);
      entry->next = pool;
      pool = entry;
    }

  memset ((void *) tran_lock, 0, SIZEOF_LK_TRAN_LOCK);
  lock_reset_transient_state (tran_lock);
  tran_lock->fp_count = 0;
  pthread_mutex_init (&tran_lock->hold_mutex, NULL);
  pthread_mutex_init (&tran_lock->non2pl_mutex, NULL);
  placement_new (&tran_lock->group, tran_index);
  tran_lock->lk_entry_pool = pool;
  tran_lock->lk_entry_pool_count = lk_Gl.config.tran_local_pool_max_size;

  return NO_ERROR;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_expand_tran_lock_slots - Grow the transaction lock hold table in place
 *
 * return: error code
 *
 *   total_indices(in): new number of transaction indices
 *
 * Note: Growing in place moves the existing slots. Two things make that safe, and
 *     both are properties of recovery: the expanding thread is the lock manager's
 *     only user, so no mutex in this table is held and none is waited on, and
 *     LK_ENTRY names its owner by tran_index rather than by a pointer into the
 *     table, so the hold lists lock_reacquire_crash_locks() has already rebuilt
 *     for the in-doubt 2PC branches still reach their slot.
 *
 *     Moving an initialized mutex is not portable - the Windows pthread_mutex_t
 *     carries a pointer to itself. qmgr_allocate_tran_entries() reallocs its own
 *     mutex-bearing table on this same notification path, so that limit belongs to
 *     the path rather than to this call.
 *
 *     The loop resumes from tran_lock_table_initialized_count and a slot is
 *     counted only once complete, so a call after a partial failure does not lay
 *     a second mutex and entry pool over a live slot.
 */
static int
lock_expand_tran_lock_slots (int total_indices)
{
  LK_TRAN_LOCK *new_table;	/* grown table */
  int i;			/* loop variable */
  int error_code;

  new_table = (LK_TRAN_LOCK *) realloc (lk_Gl.tran_lock_table, SIZEOF_LK_TRAN_LOCK * total_indices);
  if (new_table == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) (SIZEOF_LK_TRAN_LOCK * total_indices));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  lk_Gl.tran_lock_table = new_table;

  for (i = lk_Gl.init_state.tran_lock_table_initialized_count; i < total_indices; i++)
    {
      /* a failure leaves the slot untouched */
      error_code = lock_initialize_tran_lock_slot (&lk_Gl.tran_lock_table[i], i);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}

      /* lock_finalize_tran_lock_table() cleans up [0, count), so the slot is only
       * counted once it actually owns a mutex pair and an entry pool */
      lk_Gl.init_state.tran_lock_table_initialized_count++;
    }

  return NO_ERROR;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
static LK_CONFIG
lock_make_default_config (void)
{
  static const int DEFAULT_TRAN_LOCAL_POOL_MAX_SIZE = 10;
  LK_CONFIG config
  {
  };

  /* Transaction lock table sizing. */
  config.num_trans = MAX_NTRANS;
  config.tran_local_pool_max_size = DEFAULT_TRAN_LOCAL_POOL_MAX_SIZE;

  /* Object lock hash table/freelist sizing. */
  config.initial_object_locks = 10000;
  config.object_res_block_count = 2;
  config.object_entry_block_count = 1;
  config.object_res_ratio = 0.1f;
  config.object_entry_ratio = 0.1f;

  /* Deadlock detector resources and daemon control. */
  config.start_deadlock_detector = true;
  config.max_deadlock_victims = 300;
  config.min_twfg_edge_count = 200;
  config.mid_twfg_edge_count = 1000;
  /* an edge goes from a waiter, a transaction that works, to a holder, which may be a prepared 2PC branch */
  config.max_twfg_edge_count = config.num_trans * MAX_NTRAN_INDICES;

  /* Optional diagnostics toggled at initialization time. */
#if defined(CUBRID_DEBUG)
  config.verbose_mode = true;
#else
  config.verbose_mode = false;
#endif
#if defined(LK_DUMP)
  config.dump_level = 0;
#endif

  return config;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_make_runtime_config - Build lock-manager runtime config from defaults.
 *
 * Note: Organized as three passes over the config value.
 *   1. Start from defaults.
 *   2. Derive fields that depend on other fields (sizing based on num_trans etc.).
 *   3. Enforce invariants required by lock_add_WFG_edge to avoid heap overflow
 *      during 2-stage TWFG buffer expansion:
 *        min_twfg_edge_count < mid_twfg_edge_count <= max_twfg_edge_count
 *   4. Apply environment-variable overrides for diagnostics.
 */
static LK_CONFIG
lock_make_runtime_config (void)
{
  LK_CONFIG runtime_config = lock_make_default_config ();
  const char *env_value;

  /* Derived sizing. */
  runtime_config.max_twfg_edge_count = runtime_config.num_trans * MAX_NTRAN_INDICES;
  runtime_config.object_res_block_size =
    (int) MAX ((runtime_config.initial_object_locks * runtime_config.object_res_ratio) /
	       runtime_config.object_res_block_count, 1);
  runtime_config.object_entry_block_size =
    (int) MAX ((runtime_config.initial_object_locks * runtime_config.object_entry_ratio), 1);

  /* Enforce TWFG edge count invariants. */
  if (runtime_config.mid_twfg_edge_count <= runtime_config.min_twfg_edge_count)
    {
      runtime_config.mid_twfg_edge_count = runtime_config.min_twfg_edge_count + 1;
    }
  if (runtime_config.max_twfg_edge_count < runtime_config.mid_twfg_edge_count)
    {
      runtime_config.max_twfg_edge_count = runtime_config.mid_twfg_edge_count + 1;
    }

  /* Environment overrides for diagnostics. */
#if defined(CUBRID_DEBUG)
  runtime_config.verbose_mode = true;
#else /* !CUBRID_DEBUG */
  env_value = envvar_get ("LK_VERBOSE_SUSPENDED");
  if (env_value != NULL)
    {
      runtime_config.verbose_mode = (bool) atoi (env_value);
    }
#endif /* !CUBRID_DEBUG */

#if defined(LK_DUMP)
  env_value = envvar_get ("LK_DUMP_LEVEL");
  if (env_value != NULL)
    {
      runtime_config.dump_level = atoi (env_value);
      if (runtime_config.dump_level < 0 || runtime_config.dump_level > 3)
	{
	  runtime_config.dump_level = 0;
	}
    }
#endif /* LK_DUMP */

  return runtime_config;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_initialize_object_lock_structures - Initialize object lock hash table and entry freelist.
 *
 * return: error code
 */
static int
lock_initialize_object_lock_structures (void)
{
  /* Size the bucket array from lock_escalation (CBRD-26960); 64-bit intermediate avoids
   * overflow, the clamp keeps the result within int. Sized at boot only: changing
   * lock_escalation online does not resize this array. */
  const int lock_escalation = prm_get_integer_value (PRM_ID_LK_ESCALATION_AT);
  const INT64 scaled_buckets =
    (INT64) lk_Gl.config.num_trans * lock_escalation * LK_OBJ_HASH_SIZE_RATIO_NUM / LK_OBJ_HASH_SIZE_RATIO_DEN;
  const int obj_hash_size = (int) MAX (lk_Gl.config.initial_object_locks, MIN (scaled_buckets, LK_OBJ_HASH_SIZE_MAX));

  lk_Obj_lock_res_desc.max_alloc_cnt = lock_escalation;
  if (lk_Gl.m_obj_hash_table.init (obj_lock_res_Ts, THREAD_TS_OBJ_LOCK_RES, obj_hash_size,
				   lk_Gl.config.object_res_block_size, lk_Gl.config.object_res_block_count,
				   lk_Obj_lock_res_desc) != NO_ERROR)
    {
      ASSERT_ERROR ();
      return ER_FAILED;
    }

  obj_lock_entry_desc.max_alloc_cnt = lock_escalation;
  if (lf_freelist_init (&lk_Gl.obj_free_entry_list, lk_Gl.config.object_entry_block_count,
			lk_Gl.config.object_entry_block_size, &obj_lock_entry_desc, &obj_lock_ent_Ts) != NO_ERROR)
    {
      lk_Gl.m_obj_hash_table.destroy ();
      return ER_FAILED;
    }
  lk_Gl.init_state.object_lock_structures_initialized = true;

  return NO_ERROR;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_initialize_deadlock_detection - Initializes transaction wait-for graph.
 *
 * return: error code
 *
 * Note:This function initializes the transaction waif-for graph.
 */
static int
lock_initialize_deadlock_detection (void)
{
  int i;

  pthread_mutex_init (&lk_Gl.DL_detection_mutex, NULL);
  lk_Gl.init_state.deadlock_detection_initialized = true;
  gettimeofday (&lk_Gl.last_deadlock_run, NULL);

  /* allocate transaction WFG node table */
  lk_Gl.TWFG_node = (LK_WFG_NODE *) malloc (SIZEOF_LK_WFG_NODE * lk_Gl.num_tran_indices);
  if (lk_Gl.TWFG_node == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) (SIZEOF_LK_WFG_NODE * lk_Gl.num_tran_indices));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  /* initialize transaction WFG node table */
  for (i = 0; i < lk_Gl.num_tran_indices; i++)
    {
      lk_Gl.TWFG_node[i].DL_victim = false;
      lk_Gl.TWFG_node[i].checked_by_deadlock_detector = false;
      lk_Gl.TWFG_node[i].thrd_wait_stime = 0;
      lk_Gl.TWFG_node[i].holder_waits = 0;
    }

  lk_Gl.TWFG_edge_storage = (LK_WFG_EDGE *) malloc (SIZEOF_LK_WFG_EDGE * lk_Gl.config.mid_twfg_edge_count);
  if (lk_Gl.TWFG_edge_storage == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) (SIZEOF_LK_WFG_EDGE * lk_Gl.config.mid_twfg_edge_count));
      free_and_init (lk_Gl.TWFG_node);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  lk_Gl.victims = (LK_DEADLOCK_VICTIM *) malloc (SIZEOF_LK_DEADLOCK_VICTIM * lk_Gl.config.max_deadlock_victims);
  if (lk_Gl.victims == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) (SIZEOF_LK_DEADLOCK_VICTIM * lk_Gl.config.max_deadlock_victims));
      free_and_init (lk_Gl.TWFG_edge_storage);
      free_and_init (lk_Gl.TWFG_node);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (lk_Gl.victims, 0, SIZEOF_LK_DEADLOCK_VICTIM * lk_Gl.config.max_deadlock_victims);

  /* initialize other related fields */
  lk_Gl.TWFG_edge = NULL;
  lk_Gl.max_TWFG_edge = 0;
  lk_Gl.TWFG_free_edge_idx = -1;
  lk_Gl.global_edge_seq_num = 0;

  return NO_ERROR;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_expand_twfg_node - Grow the transaction wait-for graph node table
 *
 * return: error code
 *
 *   total_indices(in): new number of transaction indices
 *
 * Note: TWFG_node is indexed by tran_index like tran_lock_table, so it grows with
 *     it. realloc is the only failure point here, which is why the caller grows
 *     this table first. The new range gets the same three fields
 *     lock_initialize_deadlock_detection() sets; lock_detect_local_deadlock()
 *     lays the rest over [1, num_tran_indices) at the start of every run.
 *
 *     TWFG_edge_storage is not touched: it is not indexed by tran_index and grows
 *     on demand in lock_add_WFG_edge(). Only its ceiling follows num_tran_indices.
 */
static int
lock_expand_twfg_node (int total_indices)
{
  LK_WFG_NODE *new_node;	/* grown node table */
  int i;			/* loop variable */

  new_node = (LK_WFG_NODE *) realloc (lk_Gl.TWFG_node, SIZEOF_LK_WFG_NODE * total_indices);
  if (new_node == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) (SIZEOF_LK_WFG_NODE * total_indices));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  lk_Gl.TWFG_node = new_node;

  for (i = lk_Gl.num_tran_indices; i < total_indices; i++)
    {
      lk_Gl.TWFG_node[i].DL_victim = false;
      lk_Gl.TWFG_node[i].checked_by_deadlock_detector = false;
      lk_Gl.TWFG_node[i].thrd_wait_stime = 0;
    }

  return NO_ERROR;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_remove_resource - Remove lock resource entry
 *
 * return: error code
 *
 *   res_ptr(in):
 *
 * Note:This function removes the given lock resource entry from lock hash table.
 */
static int
lock_remove_resource (THREAD_ENTRY * thread_p, LK_RES * res_ptr)
{
  assert (res_ptr != NULL);

  if (!lk_Gl.m_obj_hash_table.erase_locked (thread_p, res_ptr->key, res_ptr))
    {
      /* this should not happen, as the hash entry is mutex protected and no clear operations are performed on the hash
       * table */
      pthread_mutex_unlock (&res_ptr->res_mutex);
      assert_release (false);
      return ER_FAILED;
    }
  else
    {
      return NO_ERROR;
    }
}
#endif /* SERVER_MODE */

/*
 *  Private Functions Group: transaction lock list related functios
 *   - lk_insert_into_tran_hold_list()
 *   - lk_delete_from_tran_hold_list()
 *   - lk_insert_into_tran_non2pl_list()
 *   - lk_delete_from_tran_non2pl_list()
 */

#if defined(SERVER_MODE)
/*
 * lock_insert_into_tran_hold_list - Insert the given lock entry
 *                      into the transaction lock hold list
 *
 * return: nothing
 *
 *   entry_ptr(in):
 *
 * Note:This function inserts the given lock entry into the transaction lock
 *     hold list. The given lock entry was included in the lock holder
 *     list. That is, The lock is held by the transaction.
 */
static void
lock_insert_into_tran_hold_list (LK_ENTRY * entry_ptr, int owner_tran_index)
{
  LK_TRAN_LOCK *tran_lock;
  int rv;

  /* The caller is holding a resource mutex */

  if (owner_tran_index != entry_ptr->tran_index)
    {
      assert (owner_tran_index == entry_ptr->tran_index);
      return;
    }

  tran_lock = &lk_Gl.tran_lock_table[entry_ptr->tran_index];
  rv = pthread_mutex_lock (&tran_lock->hold_mutex);

  switch (entry_ptr->res_head->key.type)
    {
    case LOCK_RESOURCE_ROOT_CLASS:
#if defined(CUBRID_DEBUG)
      if (tran_lock->root_class_hold != NULL)
	{
	  fprintf (stderr, "lk_insert_into_tran_hold_list() error.. (1)\n");
	}
#endif /* CUBRID_DEBUG */
      entry_ptr->tran_next = tran_lock->root_class_hold;
      tran_lock->root_class_hold = entry_ptr;
      break;

    case LOCK_RESOURCE_CLASS:
#if defined(CUBRID_DEBUG)
      if (tran_lock->class_hold_list != NULL)
	{
	  LK_ENTRY *_ptr;
	  _ptr = tran_lock->class_hold_list;
	  while (_ptr != NULL)
	    {
	      if (_ptr->res_head == entry_ptr->res_head)
		{
		  break;
		}
	      _ptr = _ptr->tran_next;
	    }
	  if (_ptr != NULL)
	    {
	      fprintf (stderr, "lk_insert_into_tran_hold_list() error.. (2)\n");
	    }
	}
#endif /* CUBRID_DEBUG */
      if (tran_lock->class_hold_list != NULL)
	{
	  tran_lock->class_hold_list->tran_prev = entry_ptr;
	}
      entry_ptr->tran_next = tran_lock->class_hold_list;
      tran_lock->class_hold_list = entry_ptr;
      tran_lock->class_hold_count++;
      break;

    case LOCK_RESOURCE_INSTANCE:
    case LOCK_RESOURCE_TRANSACTION:	/* Tracked like an instance lock */
#if defined(CUBRID_DEBUG)
      if (tran_lock->inst_hold_list != NULL)
	{
	  LK_ENTRY *_ptr;
	  _ptr = tran_lock->inst_hold_list;
	  while (_ptr != NULL)
	    {
	      if (_ptr->res_head == entry_ptr->res_head)
		{
		  break;
		}
	      _ptr = _ptr->tran_next;
	    }
	  if (_ptr != NULL)
	    {
	      fprintf (stderr, "lk_insert_into_tran_hold_list() error.. (3)\n");
	    }
	}
#endif /* CUBRID_DEBUG */
      if (tran_lock->inst_hold_list != NULL)
	{
	  tran_lock->inst_hold_list->tran_prev = entry_ptr;
	}
      entry_ptr->tran_next = tran_lock->inst_hold_list;
      tran_lock->inst_hold_list = entry_ptr;
      tran_lock->inst_hold_count++;
      break;

    default:
      break;
    }

  pthread_mutex_unlock (&tran_lock->hold_mutex);
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_delete_from_tran_hold_list - Delted the given lock entry
 *                      from the transaction lock hold list
 *
 * return: error code
 *
 *   entry_ptr(in):
 *
 * Note:This functions finds the given lock entry in the transaction
 *     lock hold list and then deletes it from the lock hold list.
 */
static int
lock_delete_from_tran_hold_list (LK_ENTRY * entry_ptr, int owner_tran_index)
{
  LK_TRAN_LOCK *tran_lock;
  int rv;
  int error_code = NO_ERROR;

  /* The caller is holding a resource mutex */

  if (owner_tran_index != entry_ptr->tran_index)
    {
      assert (owner_tran_index == entry_ptr->tran_index);
      return ER_FAILED;
    }

  tran_lock = &lk_Gl.tran_lock_table[entry_ptr->tran_index];
  rv = pthread_mutex_lock (&tran_lock->hold_mutex);

  switch (entry_ptr->res_head->key.type)
    {
    case LOCK_RESOURCE_ROOT_CLASS:
      if (entry_ptr != tran_lock->root_class_hold)
	{			/* does not exist */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_NOTFOUND_IN_TRAN_HOLD_LIST, 7,
		  lock_to_lockmode_string (entry_ptr->granted_mode), "ROOT CLASS", entry_ptr->res_head->key.oid.volid,
		  entry_ptr->res_head->key.oid.pageid, entry_ptr->res_head->key.oid.slotid, entry_ptr->tran_index,
		  (tran_lock->root_class_hold == NULL ? 0 : 1));
	  error_code = ER_LK_NOTFOUND_IN_TRAN_HOLD_LIST;
	}
      else
	{
	  tran_lock->root_class_hold = NULL;
	}
      break;

    case LOCK_RESOURCE_CLASS:
      if (tran_lock->class_hold_list == entry_ptr)
	{
	  tran_lock->class_hold_list = entry_ptr->tran_next;
	  if (entry_ptr->tran_next)
	    {
	      entry_ptr->tran_next->tran_prev = NULL;
	    }
	}
      else
	{
	  if (entry_ptr->tran_prev)
	    {
	      entry_ptr->tran_prev->tran_next = entry_ptr->tran_next;
	    }
	  if (entry_ptr->tran_next)
	    {
	      entry_ptr->tran_next->tran_prev = entry_ptr->tran_prev;
	    }
	}
      tran_lock->class_hold_count--;
      break;

    case LOCK_RESOURCE_INSTANCE:
    case LOCK_RESOURCE_TRANSACTION:	/* Tracked like an instance lock */
      if (tran_lock->inst_hold_list == entry_ptr)
	{
	  tran_lock->inst_hold_list = entry_ptr->tran_next;
	  if (entry_ptr->tran_next)
	    {
	      entry_ptr->tran_next->tran_prev = NULL;
	    }
	}
      else
	{
	  if (entry_ptr->tran_prev)
	    {
	      entry_ptr->tran_prev->tran_next = entry_ptr->tran_next;
	    }
	  if (entry_ptr->tran_next)
	    {
	      entry_ptr->tran_next->tran_prev = entry_ptr->tran_prev;
	    }
	}
      tran_lock->inst_hold_count--;
      break;

    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_INVALID_OBJECT_TYPE, 4, entry_ptr->res_head->key.type,
	      entry_ptr->res_head->key.oid.volid, entry_ptr->res_head->key.oid.pageid,
	      entry_ptr->res_head->key.oid.slotid);
      error_code = ER_LK_INVALID_OBJECT_TYPE;
      break;
    }

  pthread_mutex_unlock (&tran_lock->hold_mutex);

  return error_code;
}

/*
 * lock_move_to_head_of_tran_hold_list () - Move an instance lock entry to the head of its transaction's hold list
 *   return: void
 *   entry_ptr(in): an entry the transaction holds
 */
static void
lock_move_to_head_of_tran_hold_list (LK_ENTRY * entry_ptr)
{
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[entry_ptr->tran_index];

  pthread_mutex_lock (&tran_lock->hold_mutex);
  if (tran_lock->inst_hold_list != entry_ptr)
    {
      entry_ptr->tran_prev->tran_next = entry_ptr->tran_next;
      if (entry_ptr->tran_next != NULL)
	{
	  entry_ptr->tran_next->tran_prev = entry_ptr->tran_prev;
	}
      entry_ptr->tran_prev = NULL;
      entry_ptr->tran_next = tran_lock->inst_hold_list;
      tran_lock->inst_hold_list->tran_prev = entry_ptr;
      tran_lock->inst_hold_list = entry_ptr;
    }
  pthread_mutex_unlock (&tran_lock->hold_mutex);
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_insert_into_tran_non2pl_list - Insert the given lock entry
 *                        into the transaction non2pl list
 *
 * return: nothing
 *
 *   non2pl(in):
 *
 * Note:This function inserts the given lock entry into the transaction
 *     non2pl list.
 */
static void
lock_insert_into_tran_non2pl_list (LK_ENTRY * non2pl, int owner_tran_index)
{
  LK_TRAN_LOCK *tran_lock;
  int rv;

  /* The caller is holding a resource mutex */

  if (owner_tran_index != non2pl->tran_index)
    {
      assert (owner_tran_index == non2pl->tran_index);
      return;
    }

  tran_lock = &lk_Gl.tran_lock_table[non2pl->tran_index];
  rv = pthread_mutex_lock (&tran_lock->non2pl_mutex);

  non2pl->tran_next = tran_lock->non2pl_list;
  tran_lock->non2pl_list = non2pl;
  if (non2pl->granted_mode == INCON_NON_TWO_PHASE_LOCK)
    {
      tran_lock->num_incons_non2pl += 1;
    }

  pthread_mutex_unlock (&tran_lock->non2pl_mutex);
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_delete_from_tran_non2pl_list - Delete the given lock entry
 *                        from the transaction non2pl list
 *
 * return: error code
 *
 *   non2pl(in):
 *
 * Note:This function finds the given lock entry in the transaction
 *     non2pl list and then deletes it from the non2pl list.
 */
static int
lock_delete_from_tran_non2pl_list (LK_ENTRY * non2pl, int owner_tran_index)
{
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *prev, *curr;
  int rv;
  int error_code = NO_ERROR;

  /* The caller is holding a resource mutex */

  if (owner_tran_index != non2pl->tran_index)
    {
      assert (owner_tran_index == non2pl->tran_index);
      return ER_FAILED;
    }

  tran_lock = &lk_Gl.tran_lock_table[non2pl->tran_index];
  rv = pthread_mutex_lock (&tran_lock->non2pl_mutex);

  /* find the given non2pl entry in transaction non2pl list */
  prev = NULL;
  curr = tran_lock->non2pl_list;
  while (curr != NULL && curr != non2pl)
    {
      prev = curr;
      curr = curr->tran_next;
    }
  if (curr == NULL)
    {				/* not found */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_NOTFOUND_IN_TRAN_NON2PL_LIST, 5,
	      lock_to_lockmode_string (non2pl->granted_mode),
	      (non2pl->res_head != NULL ? non2pl->res_head->key.oid.volid : -2),
	      (non2pl->res_head != NULL ? non2pl->res_head->key.oid.pageid : -2),
	      (non2pl->res_head != NULL ? non2pl->res_head->key.oid.slotid : -2), non2pl->tran_index);
      error_code = ER_LK_NOTFOUND_IN_TRAN_NON2PL_LIST;
    }
  else
    {				/* found */
      /* delete it from the transaction non2pl list */
      if (prev == NULL)
	{
	  tran_lock->non2pl_list = curr->tran_next;
	}
      else
	{
	  prev->tran_next = curr->tran_next;
	}

      if (curr->granted_mode == INCON_NON_TWO_PHASE_LOCK)
	{
	  tran_lock->num_incons_non2pl -= 1;
	}
    }
  pthread_mutex_unlock (&tran_lock->non2pl_mutex);

  return error_code;
}
#endif /* SERVER_MODE */

/*
 *  Private Functions Group: lock entry addition related functions
 *   - lk_add_non2pl_lock()
 *   - lk_position_holder_entry()
 */

#if defined(SERVER_MODE)
/*
 * lock_find_class_entry - Find a class lock entry
 *                           in the transaction lock hold list
 *
 * return:
 *
 *   tran_index(in):
 *   class_oid(in):
 *
 * Note:This function finds a class lock entry, whose lock object id
 *     is the given class_oid, in the transaction lock hold list.
 */
static LK_ENTRY *
lock_find_class_entry (int tran_index, const OID * class_oid, LOCK * granted_mode)
{
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *entry_ptr;
  int rv;

  /* The caller is not holding any mutex */

  tran_lock = &lk_Gl.tran_lock_table[tran_index];
  rv = pthread_mutex_lock (&tran_lock->hold_mutex);

  if (OID_IS_ROOTOID (class_oid))
    {
      entry_ptr = tran_lock->root_class_hold;
    }
  else
    {
      entry_ptr = tran_lock->class_hold_list;
      while (entry_ptr != NULL)
	{
	  assert (tran_index == entry_ptr->tran_index);

	  if (OID_EQ (&entry_ptr->key_oid, class_oid))
	    {
	      break;
	    }
	  entry_ptr = entry_ptr->tran_next;
	}
    }

  if (granted_mode != NULL)
    {
      /* read before hold_mutex is released, for a reader that does not enter the lock_group: another thread of the
       * transaction may then give the entry back to the pool */
      *granted_mode = (entry_ptr != NULL) ? entry_ptr->granted_mode : NULL_LOCK;
    }
  pthread_mutex_unlock (&tran_lock->hold_mutex);

  return entry_ptr;		/* it might be NULL */
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_add_non2pl_lock - Add a release lock which has never been acquired
 *
 * return: pointer to the lock entry in non2pl list.
 *
 *   res_ptr(in): pointer to lock resource
 *   tran_index(in): transaction table index
 *   lock(in): the lock mode of non2pl lock
 *
 * Note:Cache a release lock (which has never been acquired) onto the list
 *     of non two phase lock to detect future serializable inconsistencies
 *
 */
static LK_ENTRY *
lock_add_non2pl_lock (THREAD_ENTRY * thread_p, LK_RES * res_ptr, int tran_index, LOCK lock)
{
  LF_TRAN_ENTRY *t_entry = thread_get_tran_entry (thread_p, THREAD_TS_OBJ_LOCK_ENT);
  LK_ENTRY *non2pl;
  LK_TRAN_LOCK *tran_lock;
  int rv;
  LOCK_COMPATIBILITY compat;

  assert (!OID_ISNULL (&res_ptr->key.oid));

  /* The caller is holding a resource mutex */

  /* find the non2pl entry of the given transaction */
  non2pl = res_ptr->non2pl;
  while (non2pl != NULL)
    {
      if (non2pl->tran_index == tran_index)
	{
	  break;
	}
      non2pl = non2pl->next;
    }

  if (non2pl != NULL)
    {
      /* 1. I have a non2pl entry on the lock resource */
      /* reflect the current lock acquisition into the non2pl entry */
      tran_lock = &lk_Gl.tran_lock_table[tran_index];
      rv = pthread_mutex_lock (&tran_lock->non2pl_mutex);

      if (non2pl->granted_mode != INCON_NON_TWO_PHASE_LOCK)
	{
	  if (lock == INCON_NON_TWO_PHASE_LOCK)
	    {
	      non2pl->granted_mode = INCON_NON_TWO_PHASE_LOCK;
	      tran_lock->num_incons_non2pl += 1;
	    }
	  else
	    {
	      assert (lock >= NULL_LOCK && non2pl->granted_mode >= NULL_LOCK);
	      compat = lock_compat (lock, non2pl->granted_mode);
	      if (compat == LOCK_COMPAT_NO)
		{
		  non2pl->granted_mode = INCON_NON_TWO_PHASE_LOCK;
		  tran_lock->num_incons_non2pl += 1;
		}
	      else
		{
		  non2pl->granted_mode = lock_conv (lock, non2pl->granted_mode);
		}
	    }
	}

      pthread_mutex_unlock (&tran_lock->non2pl_mutex);
    }
  else
    {				/* non2pl == (LK_ENTRY *)NULL */
      /* 2. I do not have a non2pl entry on the lock resource */
      /* allocate a lock entry, initialize it, and connect it */
      non2pl = lock_get_new_entry (tran_index, t_entry, &lk_Gl.obj_free_entry_list);
      if (non2pl != NULL)
	{
	  lock_initialize_entry_as_non2pl (non2pl, tran_index, res_ptr, lock);
	  non2pl->next = res_ptr->non2pl;
	  res_ptr->non2pl = non2pl;
	  lock_insert_into_tran_non2pl_list (non2pl, tran_index);
	  LOCK_FP_ENTRY_STEP ("lockfp.n2counted", non2pl);
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_ALLOC_RESOURCE, 1, "lock heap entry");
	}
    }
  return non2pl;		/* it might be NULL */
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_position_holder_entry - Position given lock entry in the lock
 *                                holder list of given lock resource
 *
 * return:
 *
 *   res_ptr(in):
 *   entry_ptr(in):
 *
 * Note:This function positions the given lock entry
 *     in the lock holder list of the given lock resource
 *     according to Upgrader Positioning Rule(UPR).
 *
 *     NOTE that the granted_mode and blocked_mode of the given lock
 *          entry must be set before this function is called.
 */
static void
lock_position_holder_entry (LK_RES * res_ptr, LK_ENTRY * entry_ptr)
{
  LK_ENTRY *prev, *i;
  LK_ENTRY *ta, *tap;
  LK_ENTRY *tb, *tbp;
  LK_ENTRY *tc, *tcp;
  LOCK_COMPATIBILITY compat1, compat2;

  /* find the position where the lock entry to be inserted */
  if (entry_ptr->blocked_mode == NULL_LOCK)
    {
      /* case 1: when block_mode is NULL_LOCK */
      prev = NULL;
      i = res_ptr->holder;
      while (i != NULL)
	{
	  if (i->blocked_mode == NULL_LOCK)
	    {
	      break;
	    }
	  prev = i;
	  i = i->next;
	}
    }
  else
    {
      /* case 2: when block_mode is not NULL_LOCK */
      /* find ta, tb, tc among other holders */
      ta = tb = tc = NULL;
      tap = tbp = tcp = NULL;

      prev = NULL;
      i = res_ptr->holder;
      while (i != NULL)
	{
	  if (i->blocked_mode != NULL_LOCK)
	    {
	      assert (entry_ptr->blocked_mode >= NULL_LOCK && entry_ptr->granted_mode >= NULL_LOCK);
	      assert (i->blocked_mode >= NULL_LOCK && i->granted_mode >= NULL_LOCK);

	      compat1 = lock_compat (entry_ptr->blocked_mode, i->blocked_mode);
	      if (ta == NULL && compat1 == LOCK_COMPAT_YES)
		{
		  ta = i;
		  tap = prev;
		}

	      compat1 = lock_compat (entry_ptr->blocked_mode, i->granted_mode);
	      compat2 = lock_compat (i->blocked_mode, entry_ptr->granted_mode);
	      if (ta == NULL && tb == NULL && compat1 == LOCK_COMPAT_YES && compat2 == LOCK_COMPAT_NO)
		{
		  tb = i;
		  tbp = prev;
		}
	    }
	  else
	    {
	      if (tc == NULL)
		{
		  tc = i;
		  tcp = prev;
		}
	    }
	  prev = i;
	  i = i->next;
	}
      if (ta != NULL)
	{
	  prev = tap;
	}
      else if (tb != NULL)
	{
	  prev = tbp;
	}
      else if (tc != NULL)
	{
	  prev = tcp;
	}
    }

  /* insert the given lock entry into the found position */
  if (prev == NULL)
    {
      entry_ptr->next = res_ptr->holder;
      res_ptr->holder = entry_ptr;
    }
  else
    {
      entry_ptr->next = prev->next;
      prev->next = entry_ptr;
    }
}
#endif /* SERVER_MODE */


/*
 *  Private Functions Group: timeout related functions
 *
 *   - lock_set_error_for_timeout()
 *   - lock_set_error_for_aborted()
 *   - lock_suspend(), lock_resume()
 *   - lock_wakeup_deadlock_victim_timeout()
 *   - lock_wakeup_deadlock_victim_aborted()
 */

#if defined(SERVER_MODE)
/*
 * lock_res_desc_format - Format string of a resource-description phrase, never NULL
 *
 * return: the phrase from MSGCAT_SET_LOCK, or "" if the message catalog cannot be opened
 *
 *   msgnum(in): one of MSGCAT_LK_RES_DESC_*
 *
 * Note: msgcat_message () returns NULL when the catalog cannot be opened, and a NULL format is undefined behavior
 *	 in snprintf (). An empty phrase loses nothing there: the message that embeds it comes from the same
 *	 catalog, so it cannot be rendered either.
 */
static const char *
lock_res_desc_format (int msgnum)
{
  const char *format = msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, msgnum);

  return (format != NULL) ? format : "";
}

/*
 * lock_describe_resource - Render a lock resource as the phrase the lock-timeout messages embed
 *
 * return: true if the resource kind has a description, false otherwise (caller then reports nothing)
 *
 *   thread_p(in):
 *   res_ptr(in): the resource being waited on
 *   target(in): for a transaction self-lock, the row the wait is about, or NULL
 *   desc(out): buffer receiving the phrase, e.g. "instance 1|641|1 of class dba.t"
 *   desc_size(in): size of desc in bytes
 *
 * Note: one phrase per resource kind keeps one pair of timeout error codes for all kinds. Per-kind codes would
 *	 have to be added to every place that enumerates them (ER_IS_LOCK_TIMEOUT_ERROR, LA_RETRY_ON_ERROR,
 *	 qexec_execute_selupd_list), and a kind missing from one of them changes behavior silently. A new kind adds
 *	 a MSGCAT_SET_LOCK phrase and a case here. The phrases sit in the catalog so locales can reorder them.
 */
static bool
lock_describe_resource (THREAD_ENTRY * thread_p, const LK_RES * res_ptr, const LK_WAIT_TARGET * target, char *desc,
			size_t desc_size)
{
  const OID *oid = &res_ptr->key.oid;
  const OID *name_oid = NULL;	/* OID to resolve a class name from; NULL when the kind carries no class */
  char *classname = NULL;
  bool is_classname_alloced = false;
  OID real_class_oid;
  OID *oid_rr;
  char tran_desc[LK_RES_DESC_MAX], row_desc[LK_RES_DESC_MAX];

  assert (res_ptr != NULL && desc != NULL && desc_size > 0);

  switch (res_ptr->key.type)
    {
    case LOCK_RESOURCE_TRANSACTION:
      /* The resource is the writer's MVCCID; key.oid would be those same bytes reinterpreted (LK_RES_KEY). */
      if (target == NULL)
	{
	  snprintf (desc, desc_size, lock_res_desc_format (MSGCAT_LK_RES_DESC_TRANSACTION),
		    (unsigned long long) res_ptr->key.mvccid);
	  return true;
	}
      snprintf (tran_desc, sizeof (tran_desc), lock_res_desc_format (MSGCAT_LK_RES_DESC_TRANSACTION),
		(unsigned long long) res_ptr->key.mvccid);
      lock_describe_instance (thread_p, &target->oid, &target->class_oid, row_desc, sizeof (row_desc));
      snprintf (desc, desc_size, lock_res_desc_format (MSGCAT_LK_RES_DESC_TRANSACTION_ROW), tran_desc,
		lock_to_lockmode_string (target->mode), row_desc);
      return true;

    case LOCK_RESOURCE_INSTANCE:
      lock_describe_instance (thread_p, oid, &res_ptr->key.class_oid, desc, desc_size);
      return true;

    case LOCK_RESOURCE_ROOT_CLASS:
    case LOCK_RESOURCE_CLASS:
      oid_rr = oid_get_rep_read_tran_oid ();
      if (oid_rr != NULL && OID_EQ (oid, oid_rr))
	{
	  classname = (char *) "Generic object for Repeatable Read consistency";
	}
      else
	{
	  name_oid = oid;
	}
      break;

    default:
      return false;
    }

  if (name_oid != NULL && !OID_ISTEMP (name_oid))
    {
      if (res_ptr->key.type != LOCK_RESOURCE_ROOT_CLASS && OID_IS_VIRTUAL_CLASS_OF_DIR_OID (name_oid))
	{
	  OID_GET_REAL_CLASS_OF_DIR_OID (name_oid, &real_class_oid);
	}
      else
	{
	  COPY_OID (&real_class_oid, name_oid);
	}
      if (heap_get_class_name (thread_p, &real_class_oid, &classname) != NO_ERROR)
	{
	  /* ignore: the object phrase names it by OID instead */
	  er_clear ();
	}
      is_classname_alloced = (classname != NULL);
    }

  if (classname == NULL)
    {
      snprintf (desc, desc_size, lock_res_desc_format (MSGCAT_LK_RES_DESC_OBJECT), oid->volid, oid->pageid,
		oid->slotid);
    }
  else
    {
      snprintf (desc, desc_size, lock_res_desc_format (MSGCAT_LK_RES_DESC_CLASS), classname);
    }

  if (is_classname_alloced)
    {
      free_and_init (classname);
    }

  return true;
}

/*
 * lock_describe_instance - Render a row as the instance phrase, or as the object phrase when its class name is not
 *			    known
 */
static void
lock_describe_instance (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, char *desc, size_t desc_size)
{
  char *classname = NULL;
  OID real_class_oid;

  if (!OID_ISTEMP (class_oid))
    {
      if (OID_IS_VIRTUAL_CLASS_OF_DIR_OID (class_oid))
	{
	  OID_GET_REAL_CLASS_OF_DIR_OID (class_oid, &real_class_oid);
	}
      else
	{
	  COPY_OID (&real_class_oid, class_oid);
	}
      if (heap_get_class_name (thread_p, &real_class_oid, &classname) != NO_ERROR)
	{
	  /* ignore: the object phrase names it by OID instead */
	  er_clear ();
	}
    }

  if (classname == NULL)
    {
      snprintf (desc, desc_size, lock_res_desc_format (MSGCAT_LK_RES_DESC_OBJECT), oid->volid, oid->pageid,
		oid->slotid);
      return;
    }
  snprintf (desc, desc_size, lock_res_desc_format (MSGCAT_LK_RES_DESC_INSTANCE), oid->volid, oid->pageid,
	    oid->slotid, classname);
  free_and_init (classname);
}

/*
 * lock_set_wait_target - Note the row our self-lock wait on mvccid's owner is about, or forget it (MVCCID_NULL)
 */
static void
lock_set_wait_target (int tran_index, MVCCID mvccid, const LK_WAIT_TARGET * target)
{
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[tran_index];

  pthread_mutex_lock (&tran_lock->hold_mutex);
  /* one self-lock wait per transaction at a time: it takes the entrance with no guest key (lock_group) */
  assert (target == NULL || tran_lock->wait_target_mvccid == MVCCID_NULL);
  if (target != NULL)
    {
      tran_lock->wait_target = *target;
    }
  tran_lock->wait_target_mvccid = mvccid;
  pthread_mutex_unlock (&tran_lock->hold_mutex);
}

/*
 * lock_get_wait_target_locked - The row a self-lock wait is about, with tran_lock->hold_mutex held
 *
 * return: true and *target when wait_entry is a self-lock request of a wait that noted its row
 */
static bool
lock_get_wait_target_locked (const LK_TRAN_LOCK * tran_lock, const LK_ENTRY * wait_entry, LK_WAIT_TARGET * target)
{
  if (wait_entry->res_head->key.type != LOCK_RESOURCE_TRANSACTION || tran_lock->wait_target_mvccid == MVCCID_NULL
      || tran_lock->wait_target_mvccid != wait_entry->res_head->key.mvccid)
    {
      return false;
    }
  *target = tran_lock->wait_target;
  return true;
}

/*
 * lock_get_wait_target - lock_get_wait_target_locked () for a caller that does not hold the transaction's hold_mutex
 *
 * Note: a resource mutex may be held; hold_mutex comes after it, as when a lock is granted.
 */
static bool
lock_get_wait_target (const LK_ENTRY * wait_entry, LK_WAIT_TARGET * target)
{
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[wait_entry->tran_index];
  bool found;

  pthread_mutex_lock (&tran_lock->hold_mutex);
  found = lock_get_wait_target_locked (tran_lock, wait_entry, target);
  pthread_mutex_unlock (&tran_lock->hold_mutex);
  return found;
}

/*
 * lock_get_row_wait_owner - The owner's MVCCID a transaction waits on for the row oid, or MVCCID_NULL
 *
 * Note: the first writer that reaches a stamped row holds the row's lock while it waits on the owner's self-lock, so
 *	 the writers behind it wait on the row and see only it; this names the owner behind it.
 */
static MVCCID
lock_get_row_wait_owner (int tran_index, const OID * oid)
{
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[tran_index];
  MVCCID owner_mvccid = MVCCID_NULL;

  pthread_mutex_lock (&tran_lock->hold_mutex);
  if (tran_lock->wait_target_mvccid != MVCCID_NULL && OID_EQ (&tran_lock->wait_target.oid, oid))
    {
      owner_mvccid = tran_lock->wait_target_mvccid;
    }
  pthread_mutex_unlock (&tran_lock->hold_mutex);
  return owner_mvccid;
}

/*
 * lock_add_row_wait_owner - Add to owners[] the owner tran_index waits on for the row oid, once
 *
 * return: the new count
 */
static int
lock_add_row_wait_owner (MVCCID * owners, int nowners, int tran_index, const OID * oid)
{
  MVCCID owner_mvccid = lock_get_row_wait_owner (tran_index, oid);
  int i;

  for (i = 0; i < nowners && owners[i] != owner_mvccid; i++)
    {
      ;
    }
  if (owner_mvccid != MVCCID_NULL && i == nowners)
    {
      owners[nowners++] = owner_mvccid;
    }
  return nowners;
}

/*
 * lock_set_error_for_timeout - Set error for lock timeout
 *
 * return:
 *
 *   entry_ptr(in): pointer to the lock entry for waiting
 *
 * Note:Set error code for lock timeout
 */
static void
lock_set_error_for_timeout (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr)
{
  const char *client_prog_name;	/* Client program name for transaction */
  const char *client_user_name;	/* Client user name for transaction */
  const char *client_host_name;	/* Client host for transaction */
  int client_pid;		/* Client process id for transaction */
  char *waitfor_client_users_default = (char *) "";
  char *waitfor_client_users;	/* Waitfor users */
  char resource_desc[LK_RES_DESC_MAX];	/* Phrase naming the resource being waited on */
  int n, i, nwaits, max_waits = DEFAULT_WAIT_USERS;
  int wait_for_buf[DEFAULT_WAIT_USERS];
  int *wait_for = wait_for_buf, *t;
  LK_ENTRY *entry;
  LK_RES *res_ptr = NULL;
  int unit_size = LOG_USERNAME_MAX + CUB_MAXHOSTNAMELEN + PATH_MAX + 20 + 4;
  char *ptr;
  int rv;
  bool free_mutex_flag = false;
  bool isdeadlock_timeout = false;
  int compat1, compat2;
  MVCCID owners[DEFAULT_WAIT_USERS];	/* the owners some holders of the row wait on for it */
  int nowners = 0, owner, j;
  LK_WAIT_TARGET target;

  /* Find the users that transaction is waiting for */
  waitfor_client_users = waitfor_client_users_default;
  nwaits = 0;

  assert (entry_ptr->granted_mode >= NULL_LOCK && entry_ptr->blocked_mode >= NULL_LOCK);

  /* Dump all the tran. info. which this tran. is waiting for */
  res_ptr = entry_ptr->res_head;
  wait_for[0] = NULL_TRAN_INDEX;

  rv = pthread_mutex_lock (&res_ptr->res_mutex);
  free_mutex_flag = true;
  for (entry = res_ptr->holder; entry != NULL; entry = entry->next)
    {
      if (entry == entry_ptr)
	{
	  continue;
	}

      assert (entry->granted_mode >= NULL_LOCK && entry->blocked_mode >= NULL_LOCK);
      compat1 = lock_compat (entry->granted_mode, entry_ptr->blocked_mode);
      compat2 = lock_compat (entry->blocked_mode, entry_ptr->blocked_mode);
      if (compat1 == LOCK_COMPAT_NO || compat2 == LOCK_COMPAT_NO)
	{
	  EXPAND_WAIT_FOR_ARRAY_IF_NEEDED ();
	  wait_for[nwaits++] = entry->tran_index;
	  if (res_ptr->key.type == LOCK_RESOURCE_INSTANCE && nowners < DEFAULT_WAIT_USERS)
	    {
	      nowners = lock_add_row_wait_owner (owners, nowners, entry->tran_index, &res_ptr->key.oid);
	    }
	}
    }

  for (entry = res_ptr->waiter; entry != NULL; entry = entry->next)
    {
      if (entry == entry_ptr)
	{
	  continue;
	}

      assert (entry->granted_mode >= NULL_LOCK && entry->blocked_mode >= NULL_LOCK);
      compat1 = lock_compat (entry->blocked_mode, entry_ptr->blocked_mode);
      if (compat1 == LOCK_COMPAT_NO)
	{
	  EXPAND_WAIT_FOR_ARRAY_IF_NEEDED ();
	  wait_for[nwaits++] = entry->tran_index;
	}
    }

  pthread_mutex_unlock (&res_ptr->res_mutex);
  free_mutex_flag = false;

  /* a holder waiting on an owner for this row: name the owner too, as the owner's row lock did */
  for (i = 0; i < nowners; i++)
    {
      owner = lock_find_self_lock_owner (thread_p, owners[i]);
      for (j = 0; j < nwaits && wait_for[j] != owner; j++)
	{
	  ;
	}
      if (owner != NULL_TRAN_INDEX && owner != entry_ptr->tran_index && j == nwaits)
	{
	  EXPAND_WAIT_FOR_ARRAY_IF_NEEDED ();
	  wait_for[nwaits++] = owner;
	}
    }

  if (nwaits == 0 || (waitfor_client_users = (char *) malloc (unit_size * nwaits)) == NULL)
    {
      waitfor_client_users = waitfor_client_users_default;
    }
  else
    {
      for (ptr = waitfor_client_users, i = 0; i < nwaits; i++)
	{
	  (void) logtb_find_client_name_host_pid (wait_for[i], &client_prog_name, &client_user_name, &client_host_name,
						  &client_pid);
	  n = sprintf (ptr, "%s%s@%s|%s(%d)", ((i == 0) ? "" : ", "), client_user_name, client_host_name,
		       client_prog_name, client_pid);
	  ptr += n;
	}
    }

set_error:

  if (wait_for != wait_for_buf)
    {
      free_and_init (wait_for);
    }

  if (free_mutex_flag)
    {
      pthread_mutex_unlock (&res_ptr->res_mutex);
      free_mutex_flag = false;
    }

  /* get the client information of current transaction */
  (void) logtb_find_client_name_host_pid (entry_ptr->tran_index, &client_prog_name, &client_user_name,
					  &client_host_name, &client_pid);

  if (entry_ptr->thrd_entry != NULL
      && ((entry_ptr->thrd_entry->lockwait_state == LOCK_RESUMED_DEADLOCK_TIMEOUT)
	  || (entry_ptr->thrd_entry->lockwait_state == LOCK_RESUMED_ABORTED_OTHER)))
    {
      isdeadlock_timeout = true;
    }

  if (lock_describe_resource (thread_p, entry_ptr->res_head,
			      lock_get_wait_target (entry_ptr, &target) ? &target : NULL, resource_desc,
			      sizeof (resource_desc)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
	      ((isdeadlock_timeout) ? ER_LK_OBJECT_DL_TIMEOUT_SIMPLE_MSG : ER_LK_OBJECT_TIMEOUT_SIMPLE_MSG), 7,
	      entry_ptr->tran_index, client_user_name, client_host_name, client_pid,
	      lock_to_lockmode_string (entry_ptr->blocked_mode), resource_desc, waitfor_client_users);
    }

  if (waitfor_client_users && waitfor_client_users != waitfor_client_users_default)
    {
      free_and_init (waitfor_client_users);
    }

  if (isdeadlock_timeout == false)
    {
      FILE *log_fp;

      log_fp = event_log_start (thread_p, "LOCK_TIMEOUT");
      if (log_fp == NULL)
	{
	  return;
	}

      lock_event_log_blocked_lock (thread_p, log_fp, entry_ptr);
      lock_event_log_blocking_locks (thread_p, log_fp, entry_ptr);

      event_log_end (thread_p);
    }
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_set_tran_abort_reason - Set tran_abort_reason for the tran_index
 *
 * return: void
 *   tran_index(in):
 *   abort_reason(in):
 */
static void
lock_set_tran_abort_reason (int tran_index, TRAN_ABORT_REASON abort_reason)
{
  LOG_TDES *tdes;

  tdes = LOG_FIND_TDES (tran_index);
  assert (tdes != NULL);

  tdes->tran_abort_reason = abort_reason;
}

/*
 * lock_set_error_for_aborted - Set error for unilaterally aborted
 *
 * return:
 *
 *   tran_index(in): the aborted transaction
 *
 * Note:set error code for unilaterally aborted deadlock victim
 */
void
lock_set_error_for_aborted (int tran_index)
{
  const char *client_prog_name;	/* Client user name for transaction */
  const char *client_user_name;	/* Client user name for transaction */
  const char *client_host_name;	/* Client host for transaction */
  int client_pid;		/* Client process id for transaction */

  (void) logtb_find_client_name_host_pid (tran_index, &client_prog_name, &client_user_name, &client_host_name,
					  &client_pid);
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_UNILATERALLY_ABORTED, 4, tran_index, client_user_name,
	  client_host_name, client_pid);
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/* the transaction's lock_group (lock_group.cpp) */
lock_group *
lock_get_tran_group (int tran_index)
{
  return &lk_Gl.tran_lock_table[tran_index].group;
}

/* the group a lock call's guard passes, inline; an index not above the system transaction's gets that one's */
static inline lock_group *
lock_guard_group (int tran_index)
{
  return &lk_Gl.tran_lock_table[(tran_index > LOG_SYSTEM_TRAN_INDEX) ? tran_index : LOG_SYSTEM_TRAN_INDEX].group;
}

/* whether the transaction lock table is initialized up to tran_index */
bool
lock_tran_lock_is_initialized (int tran_index)
{
  return (lk_Gl.init_state.tran_lock_table_initialized
	  && tran_index < lk_Gl.init_state.tran_lock_table_initialized_count);
}

bool
lock_is_tran_deadlock_victim (int tran_index)
{
  return lk_Gl.TWFG_node[tran_index].DL_victim;
}

/*
 * lock_is_never_victim () - is the transaction kept out of the deadlock victims (lock_set_never_victim ())?
 *
 * Note: a thread read without its entry lock can show NULL_TRAN_INDEX once its task ends, so the index is checked.
 */
static bool
lock_is_never_victim (int tran_index)
{
  if (tran_index < 0 || tran_index >= lk_Gl.config.num_trans)
    {
      return false;
    }
  return __atomic_load_n (&lk_Gl.tran_lock_table[tran_index].never_victim, __ATOMIC_ACQUIRE);
}

/* the transaction's wait start in the WFG, which lock_group::start_wait () keeps */
INT64 *
lock_get_wait_stime (int tran_index)
{
  return &lk_Gl.TWFG_node[tran_index].thrd_wait_stime;
}

/* a lock wait of the guest that the transaction's abort should have ended (lock_group::wait_guest_locked ()) */
void
lock_interrupt_lockwait (THREAD_ENTRY * guest, int tran_index)
{
  thread_lock_entry (guest);
  if (LK_IS_LOCKWAIT_THREAD (guest) && ((LK_ENTRY *) guest->lockwait)->tran_index == tran_index)
    {
      lock_resume ((LK_ENTRY *) guest->lockwait, LOCK_RESUMED_INTERRUPT);
    }
  else
    {
      thread_unlock_entry (guest);
    }
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_suspend_internal - Suspend current thread (transaction)
 *
 * return: LOCK_WAIT_STATE (state of resumption)
 *
 *   entry_ptr(in): lock entry for lock waiting
 *   wait_msecs(in): lock wait milliseconds
 */
static LOCK_WAIT_STATE
lock_suspend_internal (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr, int wait_msecs)
{
  THREAD_ENTRY *p;
  struct timeval tv;
  int client_id;
  LOG_TDES *tdes;
  lock_group *group = &lk_Gl.tran_lock_table[entry_ptr->tran_index].group;
  bool is_group_owner = group->is_owner (thread_p);
  int abort_error, group_depth;
  bool exec_yielded;
#if !defined (NDEBUG)
  int solo_depth;
#endif

  /* The threads must not hold a page latch to be blocked on a lock request.
   * shortcut: inside a folded session's method callback the fixes belong to the suspended outer executor (in CS the
   * callback ran on another thread, which held none), so the check is skipped there; scope it to the fixes taken
   * after the dispatch began if a nested executor needs it. */
  assert (lock_is_safe_lock_with_page (thread_p, entry_ptr) || !pgbuf_has_perm_pages_fixed (thread_p)
	  || csc_in_method_dispatch ());

  /* The caller is holding the thread entry mutex */

  /* a thread asleep with its entry flagged as queued would be granted without a resume */
  assert (entry_ptr->thrd_entry->deferred_wake.prequeued == NULL);

  if (group->is_inside (thread_p) && group->in_section ())
    {
      /* a sibling may have been made a victim, or interrupted, since this thread passed the entrance */
      abort_error = group->abort_reason ();
      if (abort_error != NO_ERROR)
	{
	  thread_unlock_entry (entry_ptr->thrd_entry);
	  lock_group_set_abort_error (entry_ptr->tran_index, abort_error);
	  return (abort_error == ER_INTERRUPTED) ? LOCK_RESUMED_INTERRUPT : LOCK_RESUMED_ABORTED;
	}
    }
  else if (logtb_is_current_active (thread_p) && group->abort_reason () == ER_LK_UNILATERALLY_ABORTED)
    {
      /* a sibling request run while the first victim waits for it to end, or a PL's further SQL while its abort is
       * deferred: its wait would be left out of the graph */
      thread_unlock_entry (entry_ptr->thrd_entry);
      lock_set_error_for_aborted (entry_ptr->tran_index);
      return LOCK_RESUMED_ABORTED;
    }

  if (lk_Gl.config.verbose_mode)
    {
      const char *__client_prog_name;	/* Client program name for transaction */
      const char *__client_user_name;	/* Client user name for transaction */
      const char *__client_host_name;	/* Client host for transaction */
      int __client_pid;		/* Client process id for transaction */

      fflush (stderr);
      fflush (stdout);
      logtb_find_client_name_host_pid (entry_ptr->tran_index, &__client_prog_name, &__client_user_name,
				       &__client_host_name, &__client_pid);
      fprintf (stdout, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_SUSPEND_TRAN),
	       entry_ptr->thrd_entry->index, entry_ptr->tran_index, __client_prog_name, __client_user_name,
	       __client_host_name, __client_pid);
      fflush (stdout);
    }

  /* register lock wait info. into the thread entry */
  entry_ptr->thrd_entry->lockwait = (void *) entry_ptr;
  gettimeofday (&tv, NULL);
  entry_ptr->thrd_entry->lockwait_stime = (tv.tv_sec * 1000000LL + tv.tv_usec) / 1000LL;
  entry_ptr->thrd_entry->lockwait_msecs = wait_msecs;
  entry_ptr->thrd_entry->lockwait_state = (int) LOCK_SUSPENDED;

  group->start_wait (thread_p, entry_ptr->thrd_entry->lockwait_stime);
  lk_Gl.deadlock_and_timeout_detector++;

  tdes = LOG_FIND_CURRENT_TDES (thread_p);

  /* I must not be a deadlock-victim thread */
  assert (tdes->tran_abort_reason == TRAN_NORMAL);

  if (tdes)
    {
      tdes->waiting_for_res = entry_ptr->res_head;
    }

  lock_event_set_tran_wait_entry (entry_ptr->tran_index, entry_ptr);

  if (is_group_owner)
    {
      group->owner_sleeps (&entry_ptr->res_head->key,
			   __atomic_load_n (&thread_p->deferred_wake.held_row, __ATOMIC_RELAXED));
    }

  /* suspend the worker thread (transaction) */
  thread_suspend_wakeup_and_unlock_entry (entry_ptr->thrd_entry, THREAD_LOCK_SUSPENDED);

  group->wakes (thread_p, entry_ptr->thrd_entry->resume_status != THREAD_LOCK_RESUMED
		|| entry_ptr->thrd_entry->lockwait_state == (int) LOCK_RESUMED_INTERRUPT);

  lk_Gl.deadlock_and_timeout_detector--;
  group->end_wait (thread_p);

  if (tdes)
    {
      tdes->waiting_for_res = NULL;
    }

  lock_event_set_tran_wait_entry (entry_ptr->tran_index, NULL);

  if (entry_ptr->thrd_entry->resume_status != THREAD_LOCK_RESUMED)
    {
      /* not woken by lock_resume (): end the wait as it would have, as the caller frees the entry and a later check of
       * this thread's lockwait (lock_force_timeout_expired_wait_transactions ()) must not reach it */
      thread_lock_entry (entry_ptr->thrd_entry);
      if (entry_ptr->thrd_entry->resume_status != THREAD_LOCK_RESUMED)
	{
	  entry_ptr->thrd_entry->lockwait = NULL;
	  entry_ptr->thrd_entry->lockwait_state = (int) LOCK_RESUMED_INTERRUPT;
	}
      thread_unlock_entry (entry_ptr->thrd_entry);
    }

  if (entry_ptr->thrd_entry->resume_status == THREAD_RESUME_DUE_TO_INTERRUPT)
    {
      /* a shutdown thread wakes me up */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
      return LOCK_RESUMED_INTERRUPT;
    }
  else if (entry_ptr->thrd_entry->resume_status != THREAD_LOCK_RESUMED)
    {
      /* wake up with other reason */
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
      return LOCK_RESUMED_INTERRUPT;
    }
  else
    {
      assert (entry_ptr->thrd_entry->resume_status == THREAD_LOCK_RESUMED);
    }

  thread_lock_entry (entry_ptr->thrd_entry);
  while (entry_ptr->thrd_entry->tran_next_wait)
    {
      p = entry_ptr->thrd_entry->tran_next_wait;
      entry_ptr->thrd_entry->tran_next_wait = p->tran_next_wait;
      p->tran_next_wait = NULL;
      thread_wakeup (p, THREAD_LOCK_RESUMED);
    }
  thread_unlock_entry (entry_ptr->thrd_entry);

  /* The thread has been awaken Before waking up the thread, the waker cleared the lockwait field of the thread entry
   * and set lockwait_state field of it to the resumed state while holding the thread entry mutex. After the wakeup, no
   * one can update the lockwait releated fields of the thread entry. Therefore, waken-up thread can read the values of
   * lockwait related fields of its own thread entry without holding thread entry mutex. */

  switch ((LOCK_WAIT_STATE) (entry_ptr->thrd_entry->lockwait_state))
    {
    case LOCK_RESUMED:
      /* The lock entry has already been moved to the holder list */
      return LOCK_RESUMED;

    case LOCK_RESUMED_ABORTED_FIRST:
      /* The lock entry does exist within the blocked holder list or blocked waiter list. Therefore, current thread
       * must disconnect it from the list. */
      if (logtb_is_current_active (thread_p))
	{
	  /* set error code */
	  lock_set_error_for_aborted (entry_ptr->tran_index);
	  lock_set_tran_abort_reason (entry_ptr->tran_index, TRAN_ABORT_DUE_DEADLOCK);

	  /* wait until other threads finish their works A css_server_thread is always running for this transaction.
	   * so, wait until css_count_transaction_worker_threads () becomes 1 (except me).
	   * Not a parallel pool thread, whose opener joins it before aborting, nor a PL callback, whose caller waits
	   * for its reply and so is left the abort (tran_server_unilaterally_abort_tran ()): woken by the interrupt,
	   * the caller would abort under this thread's open statement. */
	  if (!thread_is_px_worker (thread_p) && !session_is_pl_callback (thread_p)
	      && css_count_transaction_worker_threads (thread_p, entry_ptr->tran_index,
						       css_get_client_id (thread_p)) >= 1)
	    {
	      /* the threads waited for may need the entrance or the execution token to fail and end their requests:
	       * leave both meanwhile, and come back in whatever role is free, as the victim only cleans up. The
	       * interrupt first: a guest is waited for to leave on the way out. */
	      logtb_set_tran_index_interrupt (thread_p, entry_ptr->tran_index, true);
	      group->keep_interrupt ();
	      group_depth = group->step_out (thread_p);
#if !defined (NDEBUG)
	      solo_depth = group->solo_step_out (thread_p);
#endif
	      exec_yielded = logtb_exec_yield (thread_p);
	      while (true)
		{
		  thread_sleep (10);	/* sleep 10 msec */
		  logtb_wakeup_thread_with_tran_index (entry_ptr->tran_index, THREAD_RESUME_DUE_TO_INTERRUPT);

		  client_id = css_get_client_id (thread_p);
		  if (css_count_transaction_worker_threads (thread_p, entry_ptr->tran_index, client_id) == 0)
		    {
		      break;
		    }
		}
	      logtb_set_tran_index_interrupt (thread_p, entry_ptr->tran_index, false);
	      logtb_exec_resume (thread_p, exec_yielded);
#if !defined (NDEBUG)
	      group->solo_step_back (thread_p, solo_depth);
#endif
	      group->step_back (thread_p, group_depth);
	    }
	}
      else
	{
	  /* We are already aborting, fall through. Don't do double aborts that could cause an infinite loop. */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_ABORT_TRAN_TWICE, 1, entry_ptr->tran_index);
	  /* er_log_debug(ARG_FILE_LINE, "lk_suspend: Likely a system error. Trying to abort a transaction
	   * twice.\n"); */

	  /* Since we deadlocked during an abort, forcibly remove all page latches of this transaction and hope this
	   * transaction is the cause of the logjam. We are hoping that this frees things just enough to let other
	   * transactions continue. Note it is not be safe to unlock object locks this way. */
	  pgbuf_unfix_all (thread_p);
	}
      return LOCK_RESUMED_ABORTED;

    case LOCK_RESUMED_ABORTED_OTHER:
      /* The lock entry does exist within the blocked holder list or blocked waiter list. Therefore, current thread
       * must diconnect it from the list. */
      /* If two or more threads, which were executing for one transaction, are selected as deadlock victims, one of
       * them is charged of the transaction abortion and the other threads are notified of timeout. */
      (void) lock_set_error_for_timeout (thread_p, entry_ptr);
      return LOCK_RESUMED_DEADLOCK_TIMEOUT;

    case LOCK_RESUMED_DEADLOCK_TIMEOUT:
      (void) lock_set_error_for_timeout (thread_p, entry_ptr);
      return LOCK_RESUMED_DEADLOCK_TIMEOUT;

    case LOCK_RESUMED_TIMEOUT:
      /* The lock entry does exist within the blocked holder list or blocked waiter list. Therefore, current thread
       * must diconnect it from the list. An error is ONLY set when the caller was willing to wait.
       * entry_ptr->thrd_entry->lockwait_msecs > 0 */
      (void) lock_set_error_for_timeout (thread_p, entry_ptr);
      return LOCK_RESUMED_TIMEOUT;

    case LOCK_RESUMED_INTERRUPT:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
      return LOCK_RESUMED_INTERRUPT;

    case LOCK_RESUMED_RECHECK:
      return LOCK_RESUMED_RECHECK;

    case LOCK_SUSPENDED:
    default:
      /* Probabely, the waiting structure has not been removed from the waiting hash table. May be a system error. */
      (void) lock_set_error_for_timeout (thread_p, entry_ptr);
      return LOCK_RESUMED_TIMEOUT;
    }
}
#endif /* SERVER_MODE */

/*
 * lock_is_deadlock_victim () - Did the last lock wait of thread_p end with it chosen to abort its transaction?
 */
bool
lock_is_deadlock_victim (const THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  return thread_p->lockwait_state == LOCK_RESUMED_ABORTED_FIRST;
#else /* SERVER_MODE */
  return false;
#endif /* !SERVER_MODE */
}

#if defined(SERVER_MODE)
/*
 * lock_suspend - lock_suspend_internal (), then the entrance owner waits for a guest let in while it slept, on every
 *		  way out of the wait
 */
static LOCK_WAIT_STATE
lock_suspend (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr, int wait_msecs)
{
  lock_group *group = &lk_Gl.tran_lock_table[entry_ptr->tran_index].group;
  LOCK_WAIT_STATE state = lock_suspend_internal (thread_p, entry_ptr, wait_msecs);

  if (group->is_owner (thread_p))
    {
      group->wait_for_guest ();
    }
  return state;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lk_resume - Resume the thread (transaction)
 *
 * return:
 *
 *   entry_ptr(in):
 *   state(in): resume state
 */
static void
lock_resume (LK_ENTRY * entry_ptr, int state)
{
  /* The caller is holding the thread entry mutex */
  /* The caller has identified the fact that lockwait is not NULL. that is, the thread is suspended. */
  if (lk_Gl.config.verbose_mode == true)
    {
      const char *__client_prog_name;	/* Client program name for transaction */
      const char *__client_user_name;	/* Client user name for transaction */
      const char *__client_host_name;	/* Client host for transaction */
      int __client_pid;		/* Client process id for transaction */

      fflush (stderr);
      fflush (stdout);
      (void) logtb_find_client_name_host_pid (entry_ptr->tran_index, &__client_prog_name, &__client_user_name,
					      &__client_host_name, &__client_pid);
      fprintf (stdout, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RESUME_TRAN),
	       entry_ptr->tran_index, entry_ptr->tran_index, __client_prog_name, __client_user_name, __client_host_name,
	       __client_pid);
      fflush (stdout);
    }

  /* Before wake up the thread, clears lockwait field and set lockwait_state with the given state. */
  entry_ptr->thrd_entry->lockwait = NULL;
  entry_ptr->thrd_entry->lockwait_state = (int) state;

  /* wakes up the thread and release the thread entry mutex */
  entry_ptr->thrd_entry->resume_status = THREAD_LOCK_RESUMED;
  pthread_cond_signal (&entry_ptr->thrd_entry->wakeup_cond);
  thread_unlock_entry (entry_ptr->thrd_entry);
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_wakeup_deadlock_victim_timeout - Wake up the deadlock victim while notifying timeout
 *
 * return: true  if the transaction is treated as deadlock victim or
 *     false if the transaction is not treated as deadlock victim.
 *              in this case, the transaction has already been waken up
 *              by other threads with other purposes(ex. lock is granted)
 *
 *   tran_index(in): deadlock victim transaction
 *
 * Note:The given transaction was selected as a deadlock victim in the last
 *     deadlock detection. The deadlock victim is waked up and noitified of
 *     timeout by this function if the deadlock victim is still suspended.
 */
static bool
lock_wakeup_deadlock_victim_timeout (int tran_index)
{
  tran_lock_waiters_array_type tran_lock_waiters;
  THREAD_ENTRY **thrd_array;
  size_t thrd_count, i;
  THREAD_ENTRY *thrd_ptr;
  bool wakeup_first = false;

  thrd_count = 0;
  lock_get_transaction_lock_waiting_threads (tran_index, tran_lock_waiters, thrd_count);
  thrd_array = tran_lock_waiters.data ();

  for (i = 0; i < thrd_count; i++)
    {
      thrd_ptr = thrd_array[i];
      thread_lock_entry (thrd_ptr);
      if (thrd_ptr->tran_index == tran_index && LK_IS_LOCKWAIT_THREAD (thrd_ptr))
	{
	  /* wake up the thread while notifying timeout */
	  lock_resume ((LK_ENTRY *) thrd_ptr->lockwait, LOCK_RESUMED_DEADLOCK_TIMEOUT);
	  wakeup_first = true;
	}
      else
	{
	  if (thrd_ptr->lockwait != NULL || thrd_ptr->lockwait_state == (int) LOCK_SUSPENDED)
	    {
	      /* some strange lock wait state.. */
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LK_STRANGE_LOCK_WAIT, 5, thrd_ptr->lockwait,
		      thrd_ptr->lockwait_state, thrd_ptr->index, thrd_ptr->get_posix_id (), thrd_ptr->tran_index);
	    }
	  /* The current thread has already been waken up by other threads. The current thread might be granted the
	   * lock. or with any other reason....... even if it is a thread of the deadlock victim. */
	  /* release the thread entry mutex */
	  thread_unlock_entry (thrd_ptr);
	}
    }
  return wakeup_first;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_wakeup_deadlock_victim_aborted - Wake up the deadlock victim while notifying aborted
 *
 * return: true  if the transaction is treated as deadlock victim or
 *     false if the transaction is not treated as deadlock victim.
 *              in this case, the transaction has already been waken up
 *              by other threads with other purposes(ex. lock is granted)
 *
 *   tran_index(in): deadlock victim transaction
 *
 * Note:The given transaction was selected as a deadlock victim in the last
 *     deadlock detection. The deadlock victim is waked up and noitified of
 *     abortion by this function if the deadlock victim is still suspended.
 */
static bool
lock_wakeup_deadlock_victim_aborted (int tran_index)
{
  tran_lock_waiters_array_type tran_lock_waiters;
  THREAD_ENTRY **thrd_array;
  size_t thrd_count, i;
  THREAD_ENTRY *thrd_ptr;
  bool wakeup_first = false;

  thrd_count = 0;
  lock_get_transaction_lock_waiting_threads (tran_index, tran_lock_waiters, thrd_count);
  thrd_array = tran_lock_waiters.data ();

  for (i = 0; i < thrd_count; i++)
    {
      thrd_ptr = thrd_array[i];
      thread_lock_entry (thrd_ptr);
      if (thrd_ptr->tran_index == tran_index && LK_IS_LOCKWAIT_THREAD (thrd_ptr))
	{
	  /* wake up the thread while notifying deadlock victim */
	  if (wakeup_first == false)
	    {
	      /* The current transaction is really aborted. Therefore, other threads of the current transaction must
	       * quit their executions and return to client. Then the first waken-up thread must be charge of the
	       * rollback of the current transaction. */
	      /* set the transaction as deadlock victim */
	      lk_Gl.TWFG_node[tran_index].DL_victim = true;
	      lock_resume ((LK_ENTRY *) thrd_ptr->lockwait, LOCK_RESUMED_ABORTED_FIRST);
	      wakeup_first = true;
	    }
	  else
	    {
	      lock_resume ((LK_ENTRY *) thrd_ptr->lockwait, LOCK_RESUMED_ABORTED_OTHER);
	    }
	}
      else
	{
	  if (thrd_ptr->lockwait != NULL || thrd_ptr->lockwait_state == (int) LOCK_SUSPENDED)
	    {
	      /* some strange lock wait state.. */
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LK_STRANGE_LOCK_WAIT, 5, thrd_ptr->lockwait,
		      thrd_ptr->lockwait_state, thrd_ptr->index, thrd_ptr->get_posix_id (), thrd_ptr->tran_index);
	    }
	  /* The current thread has already been waken up by other threads. The current thread might have held the
	   * lock. or with any other reason....... even if it is a thread of the deadlock victim. */
	  /* release the thread entry mutex */
	  thread_unlock_entry (thrd_ptr);
	}
    }
  return wakeup_first;
}
#endif /* SERVER_MODE */


/*
 *  Private Functions Group: grant lock requests of blocked threads
 *   - lock_grant_blocked_holder()
 *   - lock_grant_blocked_waiter()
 *   - lock_grant_blocked_waiter_partial()
 */

#if defined(SERVER_MODE)
/*
 * lock_grant_blocked_holder - Grant blocked holders
 *
 * return:
 *
 *   res_ptr(in): This function grants blocked holders whose blocked lock mode is
 *     compatible with all the granted lock mode of non-blocked holders.
 */
static void
lock_grant_blocked_holder (THREAD_ENTRY * thread_p, LK_RES * res_ptr)
{
  LK_ENTRY *prev_holder;
  LK_ENTRY *holder, *h, *prev;
  LOCK mode;
  LOCK_COMPATIBILITY compat;

  /* The caller is holding a resource mutex */

  prev_holder = NULL;
  holder = res_ptr->holder;
  while (holder != NULL && holder->blocked_mode != NULL_LOCK)
    {
      /* there are some blocked holders */
      mode = NULL_LOCK;
      for (h = holder->next; h != NULL; h = h->next)
	{
	  assert (h->granted_mode >= NULL_LOCK && mode >= NULL_LOCK);
	  mode = lock_conv (h->granted_mode, mode);
	}

      assert (holder->blocked_mode >= NULL_LOCK);
      compat = lock_compat (holder->blocked_mode, mode);

      if (compat == LOCK_COMPAT_NO)
	{
	  break;		/* stop the granting */
	}

      /* compatible: grant it */

      /* hold the thread entry mutex */
      thread_lock_entry (holder->thrd_entry);

      /* check if the thread is still waiting on a lock */
      if (LK_IS_LOCKWAIT_THREAD (holder->thrd_entry))
	{
	  /* the thread is still waiting on a lock */

	  /* reposition the lock entry according to UPR */
	  for (prev = holder, h = holder->next; h != NULL; prev = h, h = h->next)
	    {
	      if (h->blocked_mode == NULL_LOCK)
		{
		  break;
		}
	    }
	  if (prev != holder)
	    {			/* reposition it */
	      /* remove it */
	      if (prev_holder == NULL)
		{
		  res_ptr->holder = holder->next;
		}
	      else
		{
		  prev_holder->next = holder->next;
		}
	      /* insert it */
	      holder->next = prev->next;
	      prev->next = holder;
	    }

	  /* change granted_mode and blocked_mode */
	  holder->granted_mode = holder->blocked_mode;
	  holder->blocked_mode = NULL_LOCK;

	  /* reflect the granted lock in the non2pl list */
	  lock_update_non2pl_list (thread_p, res_ptr, holder->tran_index, holder->granted_mode);

	  /* Record number of acquired locks */
	  perfmon_inc_stat (thread_p, PSTAT_LK_NUM_ACQUIRED_ON_OBJECTS);
#if defined(LK_TRACE_OBJECT)
	  LK_MSG_LOCK_ACQUIRED (entry_ptr);
#endif /* LK_TRACE_OBJECT */
	  /* wake up the blocked holder */
	  lock_resume (holder, LOCK_RESUMED);
	}
      else
	{
	  if (holder->thrd_entry->lockwait != NULL || holder->thrd_entry->lockwait_state == (int) LOCK_SUSPENDED)
	    {
	      /* some strange lock wait state.. */
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LK_STRANGE_LOCK_WAIT, 5, holder->thrd_entry->lockwait,
		      holder->thrd_entry->lockwait_state, holder->thrd_entry->index,
		      holder->thrd_entry->get_posix_id (), holder->thrd_entry->tran_index);
	    }
	  /* The thread is not waiting for a lock, currently. That is, the thread has already been waked up by timeout,
	   * deadlock victim or interrupt. In this case, we have nothing to do since the thread itself will remove this
	   * lock entry. */
	  thread_unlock_entry (holder->thrd_entry);
	  prev_holder = holder;
	}

      if (prev_holder == NULL)
	{
	  holder = res_ptr->holder;
	}
      else
	{
	  holder = prev_holder->next;
	}
    }

}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_mark_holders_waited_for - note on the transaction of each holder that another one waits for it
 *
 *   res_ptr(in): its mutex is held
 */
static void
lock_mark_holders_waited_for (const LK_RES * res_ptr)
{
  for (const LK_ENTRY * holder = res_ptr->holder; holder != NULL; holder = holder->next)
    {
      bool *is_waited_for = &lk_Gl.tran_lock_table[holder->tran_index].is_waited_for;

      if (!__atomic_load_n (is_waited_for, __ATOMIC_RELAXED))
	{
	  __atomic_store_n (is_waited_for, true, __ATOMIC_RELAXED);
	}
    }
}

/*
 * lock_is_tran_waited_for - does, or did, another transaction wait for a lock of this transaction?
 *
 * Note: a hint. It may miss a wait that starts now, and a wait that has ended still counts.
 */
bool
lock_is_tran_waited_for (int tran_index)
{
  return __atomic_load_n (&lk_Gl.tran_lock_table[tran_index].is_waited_for, __ATOMIC_RELAXED);
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_grant_blocked_waiter - Grant blocked waiters
 *
 * return:
 *
 *   res_ptr(in): This function grants blocked waiters whose blocked lock mode is
 *     compatible with the total mode of lock holders.
 */
static int
lock_grant_blocked_waiter (THREAD_ENTRY * thread_p, LK_RES * res_ptr)
{
  LK_ENTRY *prev_waiter;
  LK_ENTRY *waiter, *w;
  LOCK mode;
  bool change_total_waiters_mode = false;
  int error_code = NO_ERROR;
  LOCK_COMPATIBILITY compat;

  /* The caller is holding a resource mutex */

  prev_waiter = NULL;
  waiter = res_ptr->waiter;
  while (waiter != NULL)
    {
      assert (waiter->blocked_mode >= NULL_LOCK && res_ptr->total_holders_mode >= NULL_LOCK);
      compat = lock_compat (waiter->blocked_mode, res_ptr->total_holders_mode);

      if (compat == LOCK_COMPAT_NO)
	{
	  break;		/* stop the granting */
	}

      /* an entry queued but not asleep yet is granted by its own thread (lock_ask_row_handoff ()): stop as at an
       * incompatible one */
      if (lock_entry_is_prequeued (waiter))
	{
	  break;
	}

      /* compatible: grant it */
      /* hold the thread entry mutex */
      thread_lock_entry (waiter->thrd_entry);

      /* check if the thread is still waiting for a lock */
      if (LK_IS_LOCKWAIT_THREAD (waiter->thrd_entry))
	{
	  int owner_tran_index;

	  /* The thread is still waiting for a lock. */
	  change_total_waiters_mode = true;

	  /* remove the lock entry from the waiter */
	  if (prev_waiter == NULL)
	    {
	      res_ptr->waiter = waiter->next;
	    }
	  else
	    {
	      prev_waiter->next = waiter->next;
	    }

	  /* change granted_mode and blocked_mode of the entry */
	  waiter->granted_mode = waiter->blocked_mode;
	  waiter->blocked_mode = NULL_LOCK;

	  /* position the lock entry in the holder list */
	  lock_position_holder_entry (res_ptr, waiter);

	  /* change total_holders_mode */
	  assert (waiter->granted_mode >= NULL_LOCK && res_ptr->total_holders_mode >= NULL_LOCK);
	  res_ptr->total_holders_mode = lock_conv (waiter->granted_mode, res_ptr->total_holders_mode);

	  /* insert the lock entry into transaction hold list. */
	  owner_tran_index = LOG_FIND_THREAD_TRAN_INDEX (waiter->thrd_entry);
	  lock_insert_into_tran_hold_list (waiter, owner_tran_index);

	  /* reflect the granted lock in the non2pl list */
	  lock_update_non2pl_list (thread_p, res_ptr, waiter->tran_index, waiter->granted_mode);

	  /* Record number of acquired locks */
	  perfmon_inc_stat (thread_p, PSTAT_LK_NUM_ACQUIRED_ON_OBJECTS);
#if defined(LK_TRACE_OBJECT)
	  LK_MSG_LOCK_ACQUIRED (entry_ptr);
#endif /* LK_TRACE_OBJECT */

	  /* wake up the blocked waiter */
	  lock_resume (waiter, LOCK_RESUMED);
	}
      else
	{
	  if (waiter->thrd_entry->lockwait != NULL || waiter->thrd_entry->lockwait_state == (int) LOCK_SUSPENDED)
	    {
	      /* some strange lock wait state.. */
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LK_STRANGE_LOCK_WAIT, 5, waiter->thrd_entry->lockwait,
		      waiter->thrd_entry->lockwait_state, waiter->thrd_entry->index,
		      waiter->thrd_entry->get_posix_id (), waiter->thrd_entry->tran_index);
	      error_code = ER_LK_STRANGE_LOCK_WAIT;
	    }
	  /* The thread is not waiting on the lock, currently. That is, the thread has already been waken up by lock
	   * timeout, deadlock victim or interrupt. In this case, we have nothing to do since the thread itself will
	   * remove this lock entry. */
	  thread_unlock_entry (waiter->thrd_entry);
	  prev_waiter = waiter;
	}

      if (prev_waiter == NULL)
	{
	  waiter = res_ptr->waiter;
	}
      else
	{
	  waiter = prev_waiter->next;
	}
    }

  if (change_total_waiters_mode == true)
    {
      if (res_ptr->waiter != NULL)
	{
	  lock_mark_holders_waited_for (res_ptr);
	}

      mode = NULL_LOCK;
      for (w = res_ptr->waiter; w != NULL; w = w->next)
	{
	  assert (w->blocked_mode >= NULL_LOCK && mode >= NULL_LOCK);
	  mode = lock_conv (w->blocked_mode, mode);
	}
      res_ptr->total_waiters_mode = mode;
    }

  return error_code;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_grant_blocked_waiter_partial - Grant blocked waiters partially
 *
 * return:
 *
 *   res_ptr(in):
 *   from_whom(in):
 *
 * Note:This function grants blocked waiters that are located from from_whom
 *     to the end of waiter list whose blocked lock mode is compatible with
 *     all the blocked mode of the previous lock waiters and the total mode
 *     of lock holders.
 */
static void
lock_grant_blocked_waiter_partial (THREAD_ENTRY * thread_p, LK_RES * res_ptr, LK_ENTRY * from_whom)
{
  LK_ENTRY *prev_check;
  LK_ENTRY *check, *i;
  LOCK mode;
  LOCK_COMPATIBILITY compat;

  /* the caller is holding a resource mutex */

  mode = NULL_LOCK;
  prev_check = NULL;
  check = res_ptr->waiter;
  while (check != from_whom)
    {
      assert (check->blocked_mode >= NULL_LOCK && mode >= NULL_LOCK);
      mode = lock_conv (check->blocked_mode, mode);

      prev_check = check;
      check = check->next;
    }

  /* check = from_whom; */
  while (check != NULL)
    {
      assert (check->blocked_mode >= NULL_LOCK && mode >= NULL_LOCK);
      compat = lock_compat (check->blocked_mode, mode);

      if (compat != LOCK_COMPAT_YES)
	{
	  break;
	}

      assert (check->blocked_mode >= NULL_LOCK && res_ptr->total_holders_mode >= NULL_LOCK);
      compat = lock_compat (check->blocked_mode, res_ptr->total_holders_mode);

      if (compat == LOCK_COMPAT_NO)
	{
	  assert (check->blocked_mode >= NULL_LOCK && mode >= NULL_LOCK);
	  mode = lock_conv (check->blocked_mode, mode);

	  prev_check = check;
	  check = check->next;
	  continue;
	}

      /* compatible: grant it */
      thread_lock_entry (check->thrd_entry);
      if (LK_IS_LOCKWAIT_THREAD (check->thrd_entry))
	{
	  int owner_tran_index;

	  /* the thread is waiting on a lock */
	  /* remove the lock entry from the waiter */
	  if (prev_check == NULL)
	    {
	      res_ptr->waiter = check->next;
	    }
	  else
	    {
	      prev_check->next = check->next;
	    }

	  /* change granted_mode and blocked_mode of the entry */
	  check->granted_mode = check->blocked_mode;
	  check->blocked_mode = NULL_LOCK;

	  /* position the lock entry into the holder list */
	  lock_position_holder_entry (res_ptr, check);

	  /* change total_holders_mode */
	  assert (check->granted_mode >= NULL_LOCK && res_ptr->total_holders_mode >= NULL_LOCK);
	  res_ptr->total_holders_mode = lock_conv (check->granted_mode, res_ptr->total_holders_mode);

	  /* insert into transaction lock hold list */
	  owner_tran_index = LOG_FIND_THREAD_TRAN_INDEX (check->thrd_entry);
	  lock_insert_into_tran_hold_list (check, owner_tran_index);

	  /* reflect the granted lock in the non2pl list */
	  lock_update_non2pl_list (thread_p, res_ptr, check->tran_index, check->granted_mode);

	  /* Record number of acquired locks */
	  perfmon_inc_stat (thread_p, PSTAT_LK_NUM_ACQUIRED_ON_OBJECTS);
#if defined(LK_TRACE_OBJECT)
	  LK_MSG_LOCK_ACQUIRED (entry_ptr);
#endif /* LK_TRACE_OBJECT */

	  /* wake up the blocked waiter (correctness must be checked) */
	  lock_resume (check, LOCK_RESUMED);
	}
      else
	{
	  if (check->thrd_entry->lockwait != NULL || check->thrd_entry->lockwait_state == (int) LOCK_SUSPENDED)
	    {
	      /* some strange lock wait state.. */
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LK_STRANGE_LOCK_WAIT, 5, check->thrd_entry->lockwait,
		      check->thrd_entry->lockwait_state, check->thrd_entry->index, check->thrd_entry->get_posix_id (),
		      check->thrd_entry->tran_index);
	    }
	  /* The thread is not waiting on the lock. That is, the thread has already been waken up by lock timeout,
	   * deadlock victim or interrupt. In this case, we have nothing to do since the thread itself will remove this
	   * lock entry. */
	  thread_unlock_entry (check->thrd_entry);

	  /* change prev_check */
	  assert (check->blocked_mode >= NULL_LOCK && mode >= NULL_LOCK);
	  mode = lock_conv (check->blocked_mode, mode);

	  prev_check = check;
	}

      if (prev_check == NULL)
	{
	  check = res_ptr->waiter;
	}
      else
	{
	  check = prev_check->next;
	}
    }

  if (res_ptr->waiter != NULL)
    {
      lock_mark_holders_waited_for (res_ptr);
    }

  if (check == NULL)
    {
      res_ptr->total_waiters_mode = mode;
    }
  else
    {
      mode = NULL_LOCK;
      for (i = res_ptr->waiter; i != NULL; i = i->next)
	{
	  assert (i->blocked_mode >= NULL_LOCK && mode >= NULL_LOCK);
	  mode = lock_conv (i->blocked_mode, mode);
	}
      res_ptr->total_waiters_mode = mode;
    }

}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_entry_is_prequeued - the entry waits, but its thread has not gone to sleep on it yet (lock_ask_row_handoff ())
 */
static bool
lock_entry_is_prequeued (const LK_ENTRY * entry_ptr)
{
  return entry_ptr->thrd_entry != NULL && entry_ptr->thrd_entry->deferred_wake.prequeued == entry_ptr;
}

/*
 * lock_entry_is_asleep - the entry's thread sleeps on it; call holding the thread entry mutex
 */
static bool
lock_entry_is_asleep (const LK_ENTRY * entry_ptr)
{
  return LK_IS_LOCKWAIT_THREAD (entry_ptr->thrd_entry) && entry_ptr->thrd_entry->lockwait == (void *) entry_ptr;
}

/*
 * lock_recompute_total_waiters_mode - total_waiters_mode of the waiters as they are now
 */
static void
lock_recompute_total_waiters_mode (LK_RES * res_ptr)
{
  LK_ENTRY *e;

  res_ptr->total_waiters_mode = NULL_LOCK;
  for (e = res_ptr->waiter; e != NULL; e = e->next)
    {
      res_ptr->total_waiters_mode = lock_conv (e->blocked_mode, res_ptr->total_waiters_mode);
    }
}

/*
 * lock_grant_waiting_entry - grant a waiting entry (prev is the one before it, or NULL) as the common grant paths do;
 *			      the caller resumes its thread if it sleeps on it
 */
static void
lock_grant_waiting_entry (THREAD_ENTRY * thread_p, LK_RES * res_ptr, LK_ENTRY * prev, LK_ENTRY * entry_ptr)
{
  if (prev == NULL)
    {
      res_ptr->waiter = entry_ptr->next;
    }
  else
    {
      prev->next = entry_ptr->next;
    }
  entry_ptr->granted_mode = entry_ptr->blocked_mode;
  entry_ptr->blocked_mode = NULL_LOCK;
  lock_position_holder_entry (res_ptr, entry_ptr);
  res_ptr->total_holders_mode = lock_conv (entry_ptr->granted_mode, res_ptr->total_holders_mode);
  lock_recompute_total_waiters_mode (res_ptr);
  lock_insert_into_tran_hold_list (entry_ptr, LOG_FIND_THREAD_TRAN_INDEX (entry_ptr->thrd_entry));
  lock_update_non2pl_list (thread_p, res_ptr, entry_ptr->tran_index, entry_ptr->granted_mode);
  if (res_ptr->waiter != NULL)
    {
      lock_mark_holders_waited_for (res_ptr);
    }
  perfmon_inc_stat (thread_p, PSTAT_LK_NUM_ACQUIRED_ON_OBJECTS);
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_check_escalate- check if lcok counts over escalation limits or not
 *
 *   return: true if escalation is needed.
 *   thread_p(in):
 *   class_entry(in):
 *   tran_lock(in):
 *
 */
static bool
lock_check_escalate (THREAD_ENTRY * thread_p, LK_ENTRY * class_entry, LK_TRAN_LOCK * tran_lock)
{
  LK_ENTRY *superclass_entry = NULL;

  if (class_entry == NULL)
    {
      return false;
    }

  if (class_entry->granted_mode == BU_LOCK)
    {
      // disallow lock escalation for bulk updates
      return false;
    }

  if (tran_lock->lock_escalation_on == true)
    {
      /* An another thread of current transaction is doing lock escalation. Therefore, the current thread gives up
       * doing lock escalation. */
      return false;
    }

  /* It cannot do lock escalation if class_entry is NULL */
  if (class_entry == NULL)
    {
      return false;
    }

  superclass_entry = class_entry->class_entry;

  /* check if the lock escalation is needed. */
  if (superclass_entry != NULL && !OID_IS_ROOTOID (&superclass_entry->key_oid))
    {
      /* Superclass_entry points to a root class in a class hierarchy. Escalate locks only if the criteria for the
       * superclass is met. Superclass keeps a counter for all locks set in the hierarchy. */
      if (superclass_entry->ngranules < prm_get_integer_value (PRM_ID_LK_ESCALATION_AT))
	{
	  return false;
	}
    }
  else if (class_entry->ngranules < prm_get_integer_value (PRM_ID_LK_ESCALATION_AT))
    {
      return false;
    }

  return true;
}


/*
 * lock_escalation_mode () - The class lock mode an escalation raises a class lock to
 *   return: X_LOCK over IX or SIX, S_LOCK otherwise
 *   class_mode(in): the class lock mode before the escalation
 */
static LOCK
lock_escalation_mode (LOCK class_mode)
{
  return (class_mode == IX_LOCK || class_mode == SIX_LOCK) ? X_LOCK : S_LOCK;
}

/*
 * lock_end_escalated_class_lock () - Lower the class locks this statement's escalations raised
 *   return: void
 *   thread_p(in): thread entry
 *   lower(in): false only forgets the records
 *
 * Note: the rows a raise stood for are published by now, so a late arrival settles on the MVCCID lock as for any
 *	other row.  Lowered to escalated_from, not released: the DML's intention lock stays to commit.
 */
static void
lock_end_escalated_class_lock (THREAD_ENTRY * thread_p, bool lower)
{
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *entry_ptr;
  LOCK ex_lock;

  tran_lock = &lk_Gl.tran_lock_table[LOG_FIND_THREAD_TRAN_INDEX (thread_p)];
  assert (tran_lock->group.is_alone (thread_p));

  for (entry_ptr = tran_lock->class_hold_list; entry_ptr != NULL && tran_lock->escalated_count > 0;
       entry_ptr = entry_ptr->tran_next)
    {
      if (entry_ptr->escalated_from == NULL_LOCK)
	{
	  continue;
	}
      assert (thread_get_main_thread (thread_p) == thread_p);
      /* a further raise since is not this statement's to undo */
      if (lower && entry_ptr->granted_mode == lock_escalation_mode (entry_ptr->escalated_from))
	{
	  (void) lock_internal_demote_class_lock (thread_p, entry_ptr, entry_ptr->escalated_from, &ex_lock);
	}
      entry_ptr->escalated_from = NULL_LOCK;
      tran_lock->escalated_count--;
    }

  tran_lock->escalated_count = 0;
}

/*
 * lock_withdraw_escalation_record () - Withdraw the class's record, so its lock stays raised to commit
 *   return: void
 *   thread_p(in): thread entry
 *   tran_lock(in): the transaction's lock list
 *   class_entry(in): the transaction's lock entry of the class, or NULL
 */
static void
lock_withdraw_escalation_record (THREAD_ENTRY * thread_p, LK_TRAN_LOCK * tran_lock, LK_ENTRY * class_entry)
{
  if (class_entry != NULL && class_entry->escalated_from != NULL_LOCK)
    {
      assert (thread_get_main_thread (thread_p) == thread_p);
      assert (tran_lock->escalated_count > 0);
      class_entry->escalated_from = NULL_LOCK;
      tran_lock->escalated_count--;
    }
}

/*
 * lock_grant_row_by_class_lock () - Grant a row request the class lock covers; one that stays withdraws the record
 *   return: true if granted, with no row lock
 *   thread_p(in): thread entry
 *   tran_index(in): transaction index
 *   class_entry(in): the transaction's lock entry of the class, or NULL when the request does not stay
 *   class_lock(in): the transaction's lock mode on the class
 *   lock(in): the row request's mode
 *   outlives_statement(in): the request stays after its statement ends
 *
 * Note: the grant takes no row lock; if the request stays, the class lock alone protects the row and stays raised.
 */
static bool
lock_grant_row_by_class_lock (THREAD_ENTRY * thread_p, int tran_index, LK_ENTRY * class_entry, LOCK class_lock,
			      LOCK lock, bool outlives_statement)
{
  if ((class_lock < lock && !IS_WRITE_EXCLUSIVE_LOCK (class_lock)) || (class_lock == IX_LOCK && lock == S_LOCK))
    {
      return false;
    }
  if (outlives_statement)
    {
      assert (class_entry != NULL);
      lock_withdraw_escalation_record (thread_p, &lk_Gl.tran_lock_table[tran_index], class_entry);
    }
  return true;
}

/*
 * lock_escalate_if_needed -
 *
 * return: one of following values
 *     LK_GRANTED
 *     LK_NOTGRANTED_DUE_ABORTED
 *     LK_NOTGRANTED_DUE_TIMEOUT
 *     LK_NOTGRANTED_DUE_ERROR
 *
 *   class_entry(in):
 *   tran_index(in):
 *
 * Note:This function check if lock escalation is needed at first.
 *     If lock escalation is needed, that is, an escalation threshold is over,
 *     this function converts instance lock(s) to a class lock and
 *     releases unnecessary instance locks.
 */
static int
lock_escalate_if_needed (THREAD_ENTRY * thread_p, LK_ENTRY * class_entry, int tran_index)
{
  LK_TRAN_LOCK *tran_lock;
  LOCK max_class_lock = NULL_LOCK;	/* escalated class lock mode */
  int granted;
  int wait_msecs;
  int rv;
  LOCK pre_escalation_mode = NULL_LOCK;

  /* check lock escalation count */
  tran_lock = &lk_Gl.tran_lock_table[tran_index];
  rv = pthread_mutex_lock (&tran_lock->hold_mutex);

  if (lock_check_escalate (thread_p, class_entry, tran_lock) == false)
    {
      pthread_mutex_unlock (&tran_lock->hold_mutex);
      return LK_NOTGRANTED;
    }

  /* abort lock escalation if lock_escalation_abort = yes */
  if (prm_get_bool_value (PRM_ID_LK_ROLLBACK_ON_LOCK_ESCALATION) == true)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_ROLLBACK_ON_LOCK_ESCALATION, 1,
	      prm_get_integer_value (PRM_ID_LK_ESCALATION_AT));

      lock_set_error_for_aborted (class_entry->tran_index);
      lock_set_tran_abort_reason (class_entry->tran_index, TRAN_ABORT_DUE_ROLLBACK_ON_ESCALATION);

      pthread_mutex_unlock (&tran_lock->hold_mutex);
      return LK_NOTGRANTED_DUE_ABORTED;
    }

  /* lock escalation should be performed */
  tran_lock->lock_escalation_on = true;

  if (class_entry->granted_mode == NULL_LOCK || class_entry->granted_mode == S_LOCK
      || class_entry->granted_mode == X_LOCK || class_entry->granted_mode == SCH_M_LOCK)
    {
      /* The class has no instance lock. */
      tran_lock->lock_escalation_on = false;
      pthread_mutex_unlock (&tran_lock->hold_mutex);
      return LK_GRANTED;
    }

  /* class_entry->granted_mode : IS_LOCK, IX_LOCK or SIX_LOCK */

  /* Because to count the shared and exclusive instance locks may cause high CPU usage, we used a simple rule to decide
   * the escalated class lock mode */
  max_class_lock = lock_escalation_mode (class_entry->granted_mode);

  /* the reclaim inside the raise answers whether everything it takes is this statement's; a failed raise walks nothing */
  pre_escalation_mode = class_entry->granted_mode;
  tran_lock->reclaimed_only_transient = false;

  pthread_mutex_unlock (&tran_lock->hold_mutex);

  if (max_class_lock != NULL_LOCK)
    {
      /*
       * lock escalation is performed
       * 1. hold a lock on the class with the escalated lock mode
       */
      wait_msecs = LK_FORCE_ZERO_WAIT;	/* Conditional Locking */
      granted =
	lock_internal_perform_lock_object (thread_p, tran_index,
					   lock_create_search_key (&class_entry->key_oid, NULL),
					   max_class_lock, wait_msecs, &class_entry, NULL);
      if (granted != LK_GRANTED)
	{
	  /* The reason of the lock request failure: 1. interrupt 2. shortage of lock resource entries 3. shortage of
	   * lock entries */
	  /* reset lock_escalation_on */
	  rv = pthread_mutex_lock (&tran_lock->hold_mutex);
	  tran_lock->lock_escalation_on = false;
	  pthread_mutex_unlock (&tran_lock->hold_mutex);
	  return granted;
	}

      /* 2. release original class lock only one time in order to maintain original class lock count */
      lock_internal_perform_unlock_object (thread_p, class_entry, false, true);

      if (tran_lock->transient.scope > 0 && tran_lock->reclaimed_only_transient
	  && class_entry->escalated_from == NULL_LOCK && thread_get_main_thread (thread_p) == thread_p)
	{
	  /* written after the raise: as a class grant escalated_from does not cover, the raise would withdraw it.  A raise
	   * that reclaimed nothing (a partition counted by its partitioned class) covers only the requests after it.  A
	   * parallel worker's raise writes none, so that class stays raised. */
	  class_entry->escalated_from = pre_escalation_mode;
	  tran_lock->escalated_count++;
	}
    }

  /* reset lock_escalation_on */
  rv = pthread_mutex_lock (&tran_lock->hold_mutex);
  tran_lock->lock_escalation_on = false;
  pthread_mutex_unlock (&tran_lock->hold_mutex);

  return LK_GRANTED;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_fp_try_grant () - Find the transaction's entry of a class and grant a weak request on the fastpath
 *   return: true if granted, with *entry_out the entry
 *   oid(in): the class
 *   lock(in): the mode asked for
 *   class_entry(in): the root class entry, for the granules
 *   entry_out(out): the transaction's entry of the class, or NULL
 *   is_fastpath_out(out): the entry was a fastpath one when hold_mutex was released
 *
 * Note: the search, the read of the close count and the grant are one hold_mutex section (see lk_Fp_close_count).
 */
static bool
lock_fp_try_grant (THREAD_ENTRY * thread_p, int tran_index, LF_TRAN_ENTRY * t_entry, const OID * oid, LOCK lock,
		   LK_ENTRY * class_entry, LK_ENTRY ** entry_out, bool * is_fastpath_out)
{
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[tran_index];
  const bool is_root = OID_IS_ROOTOID (oid);
  const bool is_weak = lock_fp_is_weak_mode (lock);
  LK_ENTRY *entry_ptr;
  LOCK new_mode;

  pthread_mutex_lock (&tran_lock->hold_mutex);
  LOCK_FP_STEP ("lockfp.locked", oid);

  if (is_root)
    {
      entry_ptr = tran_lock->root_class_hold;
    }
  else
    {
      for (entry_ptr = tran_lock->class_hold_list; entry_ptr != NULL; entry_ptr = entry_ptr->tran_next)
	{
	  assert (tran_index == entry_ptr->tran_index);
	  if (OID_EQ (&entry_ptr->key_oid, oid))
	    {
	      break;
	    }
	}
    }

  *entry_out = entry_ptr;
  *is_fastpath_out = (entry_ptr != NULL && entry_ptr->is_fastpath);

  if (entry_ptr == NULL)
    {
      if (is_weak && lock_fp_reads_zero (oid)
	  && (entry_ptr = (UNIT_TEST_CHOICE ("lockfp.fp_no_entry", oid, false) ? NULL
			   : lock_get_new_entry (tran_index, t_entry, &lk_Gl.obj_free_entry_list))) != NULL)
	{
	  lock_initialize_entry_as_granted (entry_ptr, tran_index, NULL, lock);
	  entry_ptr->key_oid = *oid;
	  entry_ptr->is_fastpath = true;

	  /* to manage granules */
	  entry_ptr->class_entry = class_entry;
	  lock_increment_class_granules (class_entry);

	  if (is_root)
	    {
	      tran_lock->root_class_hold = entry_ptr;
	    }
	  else
	    {
	      if (tran_lock->class_hold_list != NULL)
		{
		  tran_lock->class_hold_list->tran_prev = entry_ptr;
		}
	      entry_ptr->tran_next = tran_lock->class_hold_list;
	      tran_lock->class_hold_list = entry_ptr;
	      tran_lock->class_hold_count++;
	    }
	  tran_lock->fp_count++;

	  pthread_mutex_unlock (&tran_lock->hold_mutex);

	  perfmon_inc_stat (thread_p, PSTAT_LK_NUM_ACQUIRED_ON_OBJECTS);
#if defined(LK_TRACE_OBJECT)
	  LK_MSG_LOCK_ACQUIRED (entry_ptr);
#endif /* LK_TRACE_OBJECT */
	  *entry_out = entry_ptr;
	  return true;
	}
    }
  else if (entry_ptr->is_fastpath && is_weak)
    {
      new_mode = lock_conv (lock, entry_ptr->granted_mode);
      assert (lock_fp_is_weak_mode (new_mode));

      /* every other holder is weak while the count is 0, so a raise to another weak mode is granted here too */
      if (new_mode == entry_ptr->granted_mode || lock_fp_reads_zero (oid))
	{
	  const bool converted = (new_mode != entry_ptr->granted_mode);
	  entry_ptr->granted_mode = new_mode;
	  entry_ptr->count += 1;

	  pthread_mutex_unlock (&tran_lock->hold_mutex);

	  if (!converted)
	    {
	      perfmon_inc_stat (thread_p, PSTAT_LK_NUM_RE_REQUESTED_ON_OBJECTS);
	    }
	  else if (!is_root)
	    {
	      perfmon_inc_stat (thread_p, PSTAT_LK_NUM_CONVERTED_ON_OBJECTS);
	    }
	  return true;
	}
    }

  pthread_mutex_unlock (&tran_lock->hold_mutex);
  LOCK_FP_STEP ("lockfp.refused", oid);
  return false;
}

/*
 * lock_fp_transfer_one () - Move a fastpath entry into its resource's holder list
 *   res_ptr(in): the class's resource; the caller holds its res_mutex and the owner's hold_mutex
 *
 * Note: the entry itself stays, so the pointers its owner keeps to it (class_entry of its row locks) stay valid.
 */
static void
lock_fp_transfer_one (LK_RES * res_ptr, LK_ENTRY * entry_ptr, LK_TRAN_LOCK * tran_lock)
{
  assert (entry_ptr->is_fastpath && entry_ptr->res_head == NULL && entry_ptr->blocked_mode == NULL_LOCK);
  assert (OID_EQ (&res_ptr->key.oid, &entry_ptr->key_oid));

  entry_ptr->res_head = res_ptr;
  entry_ptr->next = NULL;
  lock_position_holder_entry (res_ptr, entry_ptr);
  res_ptr->total_holders_mode = lock_conv (entry_ptr->granted_mode, res_ptr->total_holders_mode);
  assert (res_ptr->total_holders_mode != NA_LOCK);

  tran_lock->fp_count--;
  assert (tran_lock->fp_count >= 0);

  /* the owner's release reads is_fastpath with no mutex and must then see res_head */
  __atomic_store_n (&entry_ptr->is_fastpath, false, __ATOMIC_RELEASE);
}

/* lock_fp_transfer_own () - Move an entry of the caller's transaction if it is still a fastpath one; res_mutex held */
static void
lock_fp_transfer_own (LK_RES * res_ptr, LK_ENTRY * entry_ptr)
{
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[entry_ptr->tran_index];

  pthread_mutex_lock (&tran_lock->hold_mutex);
  if (entry_ptr->is_fastpath)
    {
      lock_fp_transfer_one (res_ptr, entry_ptr, tran_lock);
    }
  pthread_mutex_unlock (&tran_lock->hold_mutex);
  LOCK_FP_SCAN_STEP (tran_lock);
}

/*
 * lock_fp_transfer_all () - Move every transaction's fastpath entry of a class into its resource's holder list
 *   res_ptr(in): the class's resource; the caller holds its res_mutex and has raised the class's close count
 *
 * Note: a hold_mutex pair per transaction, paid only by who raises the count.
 */
static void
lock_fp_transfer_all (LK_RES * res_ptr, const OID * class_oid)
{
  const bool is_root = OID_IS_ROOTOID (class_oid);
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *entry_ptr;
  int i;

  /* every index: prepared 2PC branches can take the low ones, so a working transaction may sit above num_trans */
  for (i = 0; i < lk_Gl.num_tran_indices; i++)
    {
      tran_lock = &lk_Gl.tran_lock_table[i];

      /* fp_count is read under hold_mutex: a request that read a count of 0 may be linking its entry */
      pthread_mutex_lock (&tran_lock->hold_mutex);
      if (tran_lock->fp_count > 0)
	{
	  if (is_root)
	    {
	      entry_ptr = tran_lock->root_class_hold;
	      if (entry_ptr != NULL && entry_ptr->is_fastpath)
		{
		  lock_fp_transfer_one (res_ptr, entry_ptr, tran_lock);
		}
	    }
	  else
	    {
	      for (entry_ptr = tran_lock->class_hold_list; entry_ptr != NULL; entry_ptr = entry_ptr->tran_next)
		{
		  if (entry_ptr->is_fastpath && OID_EQ (&entry_ptr->key_oid, class_oid))
		    {
		      lock_fp_transfer_one (res_ptr, entry_ptr, tran_lock);
		      break;
		    }
		}
	    }
	}
      pthread_mutex_unlock (&tran_lock->hold_mutex);
      LOCK_FP_SCAN_STEP (tran_lock);
    }
}

/* lock_fp_self_transfer () - Move a fastpath entry of the caller's transaction, for a caller that needs its resource */
static void
lock_fp_self_transfer (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr)
{
  LK_RES_KEY search_key = lock_create_search_key (&entry_ptr->key_oid, NULL);
  LK_RES *res_ptr = NULL;

  (void) lk_Gl.m_obj_hash_table.find_or_insert (thread_p, search_key, res_ptr);
  if (res_ptr == NULL)
    {
      assert (false);
      return;
    }
  /* find_or_insert leaves res_mutex locked */
  if (res_ptr->holder == NULL && res_ptr->waiter == NULL && res_ptr->non2pl == NULL)
    {
      lock_initialize_resource_as_allocated (res_ptr, NULL_LOCK);
    }
  lock_fp_transfer_own (res_ptr, entry_ptr);
  assert (entry_ptr->res_head == res_ptr);
  pthread_mutex_unlock (&res_ptr->res_mutex);
}

/*
 * lock_fp_release_entry () - Release a fastpath entry: off its transaction's hold list, with no resource
 *   return: false if the entry was moved into its resource meanwhile; the caller releases it there
 */
static bool
lock_fp_release_entry (THREAD_ENTRY * thread_p, LF_TRAN_ENTRY * t_entry, LK_ENTRY * entry_ptr)
{
  const int tran_index = entry_ptr->tran_index;
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[tran_index];

  pthread_mutex_lock (&tran_lock->hold_mutex);
  if (!entry_ptr->is_fastpath)
    {
      pthread_mutex_unlock (&tran_lock->hold_mutex);
      LOCK_FP_ENTRY_STEP ("lockfp.ugone", entry_ptr);
      return false;
    }

  if (OID_IS_ROOTOID (&entry_ptr->key_oid))
    {
      assert (tran_lock->root_class_hold == entry_ptr);
      tran_lock->root_class_hold = NULL;
    }
  else
    {
      if (tran_lock->class_hold_list == entry_ptr)
	{
	  tran_lock->class_hold_list = entry_ptr->tran_next;
	  if (entry_ptr->tran_next != NULL)
	    {
	      entry_ptr->tran_next->tran_prev = NULL;
	    }
	}
      else
	{
	  if (entry_ptr->tran_prev != NULL)
	    {
	      entry_ptr->tran_prev->tran_next = entry_ptr->tran_next;
	    }
	  if (entry_ptr->tran_next != NULL)
	    {
	      entry_ptr->tran_next->tran_prev = entry_ptr->tran_prev;
	    }
	}
      tran_lock->class_hold_count--;
    }
  tran_lock->fp_count--;
  assert (tran_lock->fp_count >= 0);
  entry_ptr->is_fastpath = false;
  pthread_mutex_unlock (&tran_lock->hold_mutex);
  LOCK_FP_ENTRY_STEP ("lockfp.ugone", entry_ptr);

  /* to manage granules */
  lock_decrement_class_granules (entry_ptr->class_entry);

  lock_free_entry (tran_index, t_entry, &lk_Gl.obj_free_entry_list, entry_ptr);
  return true;
}

/*
 * lock_fp_enter_class_res () - The resource of a class with every holder in its holder list
 *   return: the resource, its res_mutex held; lock_fp_leave_class_res () ends the read
 *
 * Note: for a reader of the holder list that is not a lock request.  The count is raised over the read, so the
 *	 list is whole while res_mutex is held.
 */
static LK_RES *
lock_fp_enter_class_res (THREAD_ENTRY * thread_p, const OID * class_oid)
{
  LK_RES_KEY search_key = lock_create_search_key (class_oid, NULL);
  LK_RES *res_ptr = NULL;

  lock_fp_close_count (class_oid).fetch_add (1, std::memory_order_seq_cst);
  LOCK_FP_STEP ("lockfp.kraised", class_oid);

  (void) lk_Gl.m_obj_hash_table.find_or_insert (thread_p, search_key, res_ptr);
  if (res_ptr == NULL)
    {
      assert (false);
      lock_fp_close_count (class_oid).fetch_sub (1, std::memory_order_seq_cst);
      return NULL;
    }
  LOCK_FP_STEP ("lockfp.kres", class_oid);
  if (res_ptr->holder == NULL && res_ptr->waiter == NULL && res_ptr->non2pl == NULL)
    {
      lock_initialize_resource_as_allocated (res_ptr, NULL_LOCK);
    }
  lock_fp_transfer_all (res_ptr, class_oid);
  return res_ptr;
}

static void
lock_fp_leave_class_res (THREAD_ENTRY * thread_p, LK_RES * res_ptr, const OID * class_oid)
{
  if (res_ptr->holder == NULL && res_ptr->waiter == NULL && res_ptr->non2pl == NULL)
    {
      (void) lock_remove_resource (thread_p, res_ptr);
    }
  else
    {
      pthread_mutex_unlock (&res_ptr->res_mutex);
    }
  LOCK_FP_STEP ("lockfp.kread", class_oid);
  lock_fp_close_count (class_oid).fetch_sub (1, std::memory_order_seq_cst);
}

/* lock_fp_transfer_every_class () - Move every fastpath entry into its resource, for a dump of the lock table */
static void
lock_fp_transfer_every_class (THREAD_ENTRY * thread_p)
{
  // *INDENT-OFF*
  std::vector<OID> classes;
  // *INDENT-ON*
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *entry_ptr;
  LK_RES *res_ptr;
  int i;

  for (i = 0; i < lk_Gl.num_tran_indices; i++)
    {
      tran_lock = &lk_Gl.tran_lock_table[i];
      classes.clear ();

      pthread_mutex_lock (&tran_lock->hold_mutex);
      if (tran_lock->fp_count > 0)
	{
	  if (tran_lock->root_class_hold != NULL && tran_lock->root_class_hold->is_fastpath)
	    {
	      classes.push_back (tran_lock->root_class_hold->key_oid);
	    }
	  for (entry_ptr = tran_lock->class_hold_list; entry_ptr != NULL; entry_ptr = entry_ptr->tran_next)
	    {
	      if (entry_ptr->is_fastpath)
		{
		  classes.push_back (entry_ptr->key_oid);
		}
	    }
	}
      pthread_mutex_unlock (&tran_lock->hold_mutex);

      // *INDENT-OFF*
      for (const OID &class_oid : classes)
	{
	  res_ptr = lock_fp_enter_class_res (thread_p, &class_oid);
	  if (res_ptr != NULL)
	    {
	      lock_fp_leave_class_res (thread_p, res_ptr, &class_oid);
	    }
	}
      // *INDENT-ON*
    }
}
#endif /* SERVER_MODE */

/*
 *  Private Functions Group: major functions for locking and unlocking
 *
 *   - lk_internal_lock_object_instant()
 *   - lk_internal_lock_object()
 *   - lk_internal_unlock_object()
 */

#if defined(SERVER_MODE)
/*
 * lock_internal_hold_lock_object_instant - Hold object lock with instant duration
 *
 * return: LK_GRANTED/LK_NOTGRANTED/LK_NOTGRANTED_DUE_ERROR
 *
 *   tran_index(in):
 *   oid(in):
 *   class_oid(in):
 *   lock(in):
 *
 * Note:hold a lock on the given object with instant duration.
 */
static int
lock_internal_hold_lock_object_instant (THREAD_ENTRY * thread_p, int tran_index, const OID * oid, const OID * class_oid,
					LOCK lock)
{
  LK_RES_KEY search_key;
  LK_RES *res_ptr;
  LK_ENTRY *entry_ptr, *i;
  LOCK new_mode;
  LOCK group_mode;
  int compat1, compat2;

#if defined(LK_DUMP)
  if (lk_Gl.config.dump_level >= 1)
    {
      fprintf (stderr,
	       "LK_DUMP::lk_internal_lock_object_instant()\n"
	       "  tran(%2d) : oid(%2d|%3d|%3d), class_oid(%2d|%3d|%3d), LOCK(%7s)\n", tran_index, oid->volid,
	       oid->pageid, oid->slotid, class_oid ? class_oid->volid : -1, class_oid ? class_oid->pageid : -1,
	       class_oid ? class_oid->slotid : -1, lock_to_lockmode_string (lock));
    }
#endif /* LK_DUMP */

  if (class_oid != NULL && !OID_IS_ROOTOID (class_oid))
    {
      /* instance lock request */
      /* check if an implicit lock has been acquired; an instant hold never outlives the statement */
      if (lock_grant_row_by_class_lock (thread_p, tran_index, NULL,
					lock_get_object_lock (class_oid, oid_Root_class_oid), lock, false))
	{
	  return LK_GRANTED;
	}
    }

  /* search hash table */
  search_key = lock_create_search_key ((OID *) oid, (OID *) class_oid);
  res_ptr = lk_Gl.m_obj_hash_table.find (thread_p, search_key);
  if (res_ptr == NULL)
    {
      /* the lockable object is NOT in the hash chain */
      /* the request can be granted */
      return LK_GRANTED;
    }

  /* the lockable object exists in the hash chain */
  /* So, check whether I am a holder of the object. */
  /* find the lock entry of current transaction */
  for (entry_ptr = res_ptr->holder; entry_ptr != NULL; entry_ptr = entry_ptr->next)
    {
      if (entry_ptr->tran_index == tran_index)
	{
	  break;
	}
    }

  /* I am not a lock holder of the lockable object. */
  if (entry_ptr == NULL)
    {
      assert (lock >= NULL_LOCK && res_ptr->total_waiters_mode >= NULL_LOCK
	      && res_ptr->total_holders_mode >= NULL_LOCK);

      compat1 = lock_compat (lock, res_ptr->total_waiters_mode);
      compat2 = lock_compat (lock, res_ptr->total_holders_mode);
      if (compat1 == LOCK_COMPAT_YES && compat2 == LOCK_COMPAT_YES)
	{
	  pthread_mutex_unlock (&res_ptr->res_mutex);
	  return LK_GRANTED;
	}
      else
	{
	  pthread_mutex_unlock (&res_ptr->res_mutex);
	  return LK_NOTGRANTED;
	}
    }

  /* I am a lock holder of the lockable object. */
  assert (lock >= NULL_LOCK && entry_ptr->granted_mode >= NULL_LOCK);
  new_mode = lock_conv (lock, entry_ptr->granted_mode);

  if (new_mode == entry_ptr->granted_mode)
    {
      /* a request with either a less exclusive or an equal mode of lock */
      pthread_mutex_unlock (&res_ptr->res_mutex);
      return LK_GRANTED;
    }
  else
    {
      /* check the compatibility with other holders' granted mode */
      group_mode = NULL_LOCK;
      for (i = res_ptr->holder; i != NULL; i = i->next)
	{
	  if (i != entry_ptr)
	    {
	      assert (i->granted_mode >= NULL_LOCK && group_mode >= NULL_LOCK);
	      group_mode = lock_conv (i->granted_mode, group_mode);
	    }
	}

      assert (new_mode >= NULL_LOCK && group_mode >= NULL_LOCK);
      compat1 = lock_compat (new_mode, group_mode);
      if (compat1 == LOCK_COMPAT_YES)
	{
	  pthread_mutex_unlock (&res_ptr->res_mutex);
	  return LK_GRANTED;
	}
      else
	{
	  pthread_mutex_unlock (&res_ptr->res_mutex);
	  return LK_NOTGRANTED;
	}
    }
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_find_my_holder_entry - Walk res_ptr->holder looking for tran_index.
 *
 * return: holder entry of the caller's transaction, or NULL if not present.
 *
 *   res_ptr(in):    lock resource; caller must hold res_ptr->res_mutex.
 *   tran_index(in): caller's transaction index.
 */
static LK_ENTRY *
lock_find_my_holder_entry (LK_RES * res_ptr, int tran_index)
{
  LK_ENTRY *e;

  for (e = res_ptr->holder; e != NULL; e = e->next)
    {
      if (e->tran_index == tran_index)
	{
	  return e;
	}
    }
  return NULL;
}

/*
 * lock_find_my_waiter_entry - Walk res_ptr->waiter looking for tran_index.
 *
 * return: waiter entry of the caller's transaction, or NULL if not present.
 *
 *   res_ptr(in):    lock resource; caller must hold res_ptr->res_mutex.
 *   tran_index(in): caller's transaction index.
 */
static LK_ENTRY *
lock_find_my_waiter_entry (LK_RES * res_ptr, int tran_index)
{
  LK_ENTRY *e;

  for (e = res_ptr->waiter; e != NULL; e = e->next)
    {
      if (e->tran_index == tran_index)
	{
	  return e;
	}
    }
  return NULL;
}

/*
 * LK_PERFORM_STATE - states of the lock acquisition state machine in
 *   lock_internal_perform_lock_object.
 */
typedef enum
{
  LK_S_FIND_RESOURCE,
  LK_S_NEW_REQUESTER,
  LK_S_EXISTING_HOLDER,
  LK_S_SUSPENDED,
  LK_S_POST_GRANT,
  LK_S_DONE
} LK_PERFORM_STATE;

/*
 * lock_join_existing_wait_train - Join the wait train led by lead_entry's
 *   thread, release res_mutex, and suspend.
 *
 *   res_ptr->res_mutex is released unconditionally and *is_res_mutex_locked_p
 *   is cleared. If the lead thread's lockwait was already cleared, the helper
 *   returns without suspending and sets *out_retry_from_start to true to ask
 *   the caller to restart the acquisition from the beginning. Otherwise it
 *   suspends and returns with *out_retry_from_start = false; the caller must
 *   then inspect thrd_entry->resume_status.
 */
static void
lock_join_existing_wait_train (THREAD_ENTRY * thrd_entry, int tran_index, LK_ENTRY * lead_entry, LK_RES * res_ptr,
			       bool * is_res_mutex_locked_p, bool * out_retry_from_start)
{
  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LK_MANY_LOCK_WAIT_TRAN, 1, tran_index);
  thread_lock_entry (thrd_entry);
  thread_lock_entry (lead_entry->thrd_entry);
  if (lead_entry->thrd_entry->lockwait == NULL)
    {
      thread_unlock_entry (lead_entry->thrd_entry);
      thread_unlock_entry (thrd_entry);
      assert (*is_res_mutex_locked_p);
      pthread_mutex_unlock (&res_ptr->res_mutex);
      *is_res_mutex_locked_p = false;
      *out_retry_from_start = true;
      return;
    }

  /* no train forms while the threads take turns: a guest never asks for the resource the owner waits for */
  assert (!lk_Gl.tran_lock_table[tran_index].group.is_gated ());
  thrd_entry->tran_next_wait = lead_entry->thrd_entry->tran_next_wait;
  lead_entry->thrd_entry->tran_next_wait = thrd_entry;

  thread_unlock_entry (lead_entry->thrd_entry);
  assert (*is_res_mutex_locked_p);
  pthread_mutex_unlock (&res_ptr->res_mutex);
  *is_res_mutex_locked_p = false;

  thread_suspend_wakeup_and_unlock_entry (thrd_entry, THREAD_LOCK_SUSPENDED);
  *out_retry_from_start = false;
}

/*
 * lock_ask_row_handoff - the owner must wait for a row while its wake is deferred: ask the waiters holding the row to
 *			  hand it over
 *
 * return: true if granted meanwhile (the resource mutex is released); false to sleep as usual (still held)
 *   conversion(in): a holder converting is not handed the row; the deadlock detector's wake resolves its cycle
 *   asked(out): set once the row is asked for (deferred_wake.ask_row ()), for the caller to clear when the request ends
 *
 * Note: until the owner sleeps its entry is flagged queued: the common grant stops at it, and the waiter holding the
 *	 row grants it (lock_hand_row_to_owner ()). lockwait_stime 0 keeps our edges from the deadlock detector.
 */
static bool
lock_ask_row_handoff (THREAD_ENTRY * thread_p, int tran_index, LK_RES * res_ptr, LK_ENTRY * entry_ptr, bool conversion,
		      bool * asked)
{
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[tran_index];
  LOG_TDES *tdes;
  LK_ENTRY *e, *prev;
  UINT64 packed_row;
  bool granted;

  tdes = LOG_FIND_TDES (tran_index);
  /* not the lock_group guest: the asked row is the waiting owner's */
  if (tdes == NULL || tran_lock->deferred_wake.due_epoch () == 0 || conversion || tran_lock->group.is_guest (thread_p))
    {
      return false;
    }
  assert (entry_ptr->thrd_entry == thread_p && thread_p->deferred_wake.prequeued == NULL);
  /* one thread of a transaction asks at a time: parallel job workers take row locks, but one by one (lock_group) */
  assert (tran_lock->deferred_wake.asked_row () == 0);

  thread_p->deferred_wake.prequeued = entry_ptr;
  thread_p->lockwait_stime = 0;
  packed_row = lock_pack_row_oid (&res_ptr->key.oid);
  tran_lock->deferred_wake.ask_row (packed_row);
  *asked = true;
  pthread_mutex_unlock (&res_ptr->res_mutex);

  lock_wake_mvccid_waiters (thread_p, tdes->mvccinfo.id, packed_row);

  pthread_mutex_lock (&res_ptr->res_mutex);
  thread_p->deferred_wake.prequeued = NULL;
  if (entry_ptr->blocked_mode != NULL_LOCK)
    {
      /* not handed: grant it where the common grant would have granted a sleeping waiter */
      for (prev = NULL, e = res_ptr->waiter; e != entry_ptr; prev = e, e = e->next)
	{
	  if (lock_compat (e->blocked_mode, res_ptr->total_holders_mode) == LOCK_COMPAT_NO)
	    {
	      break;
	    }
	}
      if (e == entry_ptr && lock_compat (entry_ptr->blocked_mode, res_ptr->total_holders_mode) == LOCK_COMPAT_YES)
	{
	  lock_grant_waiting_entry (thread_p, res_ptr, prev, entry_ptr);
	  /* a release that stopped at our entry did not reach the waiters behind it */
	  (void) lock_grant_blocked_waiter (thread_p, res_ptr);
	}
    }
  granted = (entry_ptr->blocked_mode == NULL_LOCK);
  if (granted)
    {
      pthread_mutex_unlock (&res_ptr->res_mutex);
    }
  return granted;
}

/*
 * lock_internal_perform_lock_object - Performs actual object lock operation
 *
 * return: one of following values
 *              LK_GRANTED
 *              LK_NOTGRANTED_DUE_ABORTED
 *              LK_NOTGRANTED_DUE_TIMEOUT
 *              LK_NOTGRANTED_DUE_ERROR
 *
 *   tran_index(in):
 *   search_key(in): pre-built lock resource key (object OID/class_oid, or a TRANSACTION self-lock MVCCID)
 *   lock(in):
 *   wait_msecs(in):
 *   entry_addr_ptr(in):
 *   class_entry(in):
 *   ahead_of_waiters(in): a new request that must wait goes to the head of the waiters, not the end, unless only
 *			   writers hold the object: then it is not made (LK_NOTGRANTED_HELD_BY_WRITERS)
 *   outlives_statement(in): a row request stays after its statement ends; the default, true, keeps the class raised
 *
 * Note:lock the resource identified by search_key with given lock mode 'lock'.
 *
 *     If cond_flag is true and the object has already been locked
 *     by other transaction, then return LK_NOTGRANTED;
 *     else this transaction is suspended until it can acquire the lock.
 */
static int
lock_internal_perform_lock_object (THREAD_ENTRY * thread_p, int tran_index, LK_RES_KEY search_key, LOCK lock,
				   int wait_msecs, LK_ENTRY ** entry_addr_ptr, LK_ENTRY * class_entry,
				   bool ahead_of_waiters, bool outlives_statement)
{
  LF_TRAN_ENTRY *t_entry_ent = thread_get_tran_entry (thread_p, THREAD_TS_OBJ_LOCK_ENT);
  /* The caller passes a pre-built key. oid/class_oid are recovered from it for object-typed resources;
   * a TRANSACTION self-lock (keyed by MVCCID) has neither. */
  const bool is_transaction_lock = (search_key.type == LOCK_RESOURCE_TRANSACTION);
  const OID *oid = is_transaction_lock ? NULL : &search_key.oid;
  const OID *class_oid = (is_transaction_lock || OID_ISNULL (&search_key.class_oid)) ? NULL : &search_key.class_oid;
  int ret_val;
  LOCK group_mode, old_mode, new_mode;	/* lock mode */
  LK_RES *res_ptr;
  LK_ENTRY *entry_ptr = NULL;
  LK_ENTRY *wait_entry_ptr = NULL;
  LK_ENTRY *prev, *curr, *i;
  bool lock_conversion = false;
  THREAD_ENTRY *thrd_entry;
  LOCK_COMPATIBILITY compat1, compat2;
  bool is_res_mutex_locked = false;
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL tv_diff;
  UINT64 lock_wait_time;
  LK_PERFORM_STATE state = LK_S_FIND_RESOURCE;
  bool handoff_asked = false;
  bool fp_counted = false;	/* this request raised the class's close count */
  bool fp_closes;		/* a class request that moves the fastpath entries of the class */
  bool fp_is_fastpath;
  LK_ENTRY *fp_my_entry;	/* the transaction's entry of the class, to continue on in the shared table */

#if defined(ENABLE_SYSTEMTAP)
  const OID *class_oid_for_marker_p;
  const OID *oid_for_marker_p;
#endif /* ENABLE_SYSTEMTAP */

  assert (is_transaction_lock || !OID_ISNULL (oid));
  assert (class_oid == NULL || !OID_ISNULL (class_oid));

#if defined(ENABLE_SYSTEMTAP)
  if (class_oid == NULL)
    {
      class_oid_for_marker_p = &oid_Null_oid;
    }
  else
    {
      class_oid_for_marker_p = class_oid;
    }

  if (oid == NULL)
    {
      oid_for_marker_p = &oid_Null_oid;
    }
  else
    {
      oid_for_marker_p = oid;
    }

  CUBRID_LOCK_ACQUIRE_START (oid_for_marker_p, class_oid_for_marker_p, lock);
#endif /* ENABLE_SYSTEMTAP */

  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }

  assert (thread_p->type != TT_LOADDB);

  thrd_entry = thread_p;

  new_mode = group_mode = old_mode = NULL_LOCK;
#if defined(LK_DUMP)
  if (lk_Gl.config.dump_level >= 1)
    {
      if (is_transaction_lock)
	{
	  /* Transaction self-lock has no OID; dump the MVCCID key instead (oid is NULL here). */
	  fprintf (stderr,
		   "LK_DUMP::lk_internal_lock_object()\n"
		   "  tran(%2d) : mvccid(%llu), LOCK(%7s) wait_msecs(%d)\n", tran_index,
		   (unsigned long long) search_key.mvccid, lock_to_lockmode_string (lock), wait_msecs);
	}
      else
	{
	  fprintf (stderr,
		   "LK_DUMP::lk_internal_lock_object()\n"
		   "  tran(%2d) : oid(%2d|%3d|%3d), class_oid(%2d|%3d|%3d), LOCK(%7s) wait_msecs(%d)\n", tran_index,
		   oid->volid, oid->pageid, oid->slotid, class_oid ? class_oid->volid : -1,
		   class_oid ? class_oid->pageid : -1, class_oid ? class_oid->slotid : -1,
		   lock_to_lockmode_string (lock), wait_msecs);
	}
    }
#endif /* LK_DUMP */

  /* initialize */
  *entry_addr_ptr = NULL;

  while (state != LK_S_DONE)
    {
      switch (state)
	{
	default:
	case LK_S_DONE:
	  assert (0);
	  ret_val = LK_NOTGRANTED_DUE_ERROR;
	  state = LK_S_DONE;
	  break;

	case LK_S_FIND_RESOURCE:
	  assert (!is_res_mutex_locked);
	  fp_closes = false;
	  fp_is_fastpath = false;
	  fp_my_entry = NULL;

	  if (is_transaction_lock)
	    {
	      /* Transaction self-lock: no class/instance escalation and no class-entry shortcut (the MVCCID key
	       * never aliases a class the transaction holds). Fall through to find_or_insert below. */
	    }
	  else if (class_oid != NULL && !OID_IS_ROOTOID (class_oid))
	    {
	      /* instance lock request */

	      /* do lock escalation if it is needed and check if an implicit lock has been acquired. */
	      ret_val = lock_escalate_if_needed (thread_p, class_entry, tran_index);
	      if (ret_val == LK_NOTGRANTED_DUE_ABORTED)
		{
		  LOG_TDES *tdes = LOG_FIND_TDES (tran_index);
		  if (tdes && tdes->tran_abort_reason == TRAN_ABORT_DUE_ROLLBACK_ON_ESCALATION)
		    {
		      state = LK_S_DONE;
		      break;
		    }
		}

	      if (ret_val == LK_GRANTED
		  && lock_grant_row_by_class_lock (thread_p, tran_index, class_entry,
						   lock_get_object_lock (class_oid, oid_Root_class_oid), lock,
						   outlives_statement))
		{
		  perfmon_inc_stat (thread_p, PSTAT_LK_NUM_RE_REQUESTED_ON_OBJECTS);	/* monitoring */
		  ret_val = LK_GRANTED;
		  state = LK_S_DONE;
		  break;
		}
	    }
	  else
	    {
	      /* Class lock request: a weak one is granted on the fastpath while the class's close count is 0. */
	      if (lock_fp_try_grant (thread_p, tran_index, t_entry_ent, oid, lock, class_entry, &entry_ptr,
				     &fp_is_fastpath))
		{
		  *entry_addr_ptr = entry_ptr;
		  ret_val = LK_GRANTED;
		  state = LK_S_DONE;
		  break;
		}

	      /* A request for another mode, unless the entry already holds a count, closes the fastpath of the class
	       * before it takes the resource mutex, then moves the fastpath entries of every transaction into the
	       * holder list: it is judged against all of them. */
	      fp_closes = !lock_fp_is_weak_mode (lock) && (entry_ptr == NULL || !entry_ptr->holds_close_count);
	      if (fp_closes && !fp_counted)
		{
		  lock_fp_close_count (oid).fetch_add (1, std::memory_order_seq_cst);
		  fp_counted = true;
		  LOCK_FP_STEP ("lockfp.raised", oid);
		}

	      if (entry_ptr != NULL && !fp_is_fastpath && !fp_closes)
		{
		  /* Its entry is in the holder list: avoid the expensive resource mutex. */
		  res_ptr = entry_ptr->res_head;
		  state = LK_S_EXISTING_HOLDER;
		  break;
		}
	      fp_my_entry = entry_ptr;
	    }

	  /* find or add the lockable object in the lock table */
	  (void) lk_Gl.m_obj_hash_table.find_or_insert (thread_p, search_key, res_ptr);
	  if (res_ptr == NULL)
	    {
	      assert (false);
	      if (fp_counted)
		{
		  lock_fp_close_count (oid).fetch_sub (1, std::memory_order_seq_cst);
		}
	      return ER_FAILED;
	    }
	  /* Find or insert also locks the resource mutex. */
	  is_res_mutex_locked = true;
	  LOCK_FP_STEP ("lockfp.res", oid);

	  if (fp_closes || fp_my_entry != NULL)
	    {
	      if (res_ptr->holder == NULL && res_ptr->waiter == NULL && res_ptr->non2pl == NULL)
		{
		  lock_initialize_resource_as_allocated (res_ptr, NULL_LOCK);
		}
	      if (fp_closes)
		{
		  lock_fp_transfer_all (res_ptr, oid);
		}
	      else if (fp_is_fastpath)
		{
		  lock_fp_transfer_own (res_ptr, fp_my_entry);
		}
	      if (fp_my_entry != NULL)
		{
		  assert (fp_my_entry->res_head == res_ptr && !fp_my_entry->is_fastpath);
		  entry_ptr = fp_my_entry;
		  state = LK_S_EXISTING_HOLDER;
		  break;
		}
	    }

	  if (res_ptr->holder == NULL && res_ptr->waiter == NULL && res_ptr->non2pl == NULL)
	    {
	      /* the lockable object was NOT in the hash chain */
	      /* the lock request can be granted. */

	      /* initialize the lock resource entry */
	      lock_initialize_resource_as_allocated (res_ptr, NULL_LOCK);

	      entry_ptr = (UNIT_TEST_CHOICE ("lockfp.no_entry", oid, false) ? NULL
			   : lock_get_new_entry (tran_index, t_entry_ent, &lk_Gl.obj_free_entry_list));
	      if (entry_ptr == NULL)
		{
		  assert (is_res_mutex_locked);
		  pthread_mutex_unlock (&res_ptr->res_mutex);
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_ALLOC_RESOURCE, 1, "lock heap entry");
		  ret_val = LK_NOTGRANTED_DUE_ERROR;
		  state = LK_S_DONE;
		  break;
		}

	      /* initialize the lock entry as granted state */
	      lock_initialize_entry_as_granted (entry_ptr, tran_index, res_ptr, lock);

	      /* add the lock entry into the holder list */
	      res_ptr->holder = entry_ptr;

	      /* to manage granules */
	      entry_ptr->class_entry = class_entry;
	      lock_increment_class_granules (class_entry);

	      /* add the lock entry into the transaction hold list */
	      lock_insert_into_tran_hold_list (entry_ptr, tran_index);

	      res_ptr->total_holders_mode = lock;

	      /* Record number of acquired locks */
	      perfmon_inc_stat (thread_p, PSTAT_LK_NUM_ACQUIRED_ON_OBJECTS);
#if defined(LK_TRACE_OBJECT)
	      LK_MSG_LOCK_ACQUIRED (entry_ptr);
#endif /* LK_TRACE_OBJECT */

	      /* release all mutexes */
	      assert (is_res_mutex_locked);
	      pthread_mutex_unlock (&res_ptr->res_mutex);

	      *entry_addr_ptr = entry_ptr;

	      ret_val = LK_GRANTED;
	      state = LK_S_DONE;
	      break;
	    }

	  /* the lockable object existed in the hash chain So, check whether I am a holder of the object. */

	  /* find the lock entry of current transaction */
	  entry_ptr = lock_find_my_holder_entry (res_ptr, tran_index);

	  if (entry_ptr == NULL)
	    {
	      state = LK_S_NEW_REQUESTER;
	    }
	  else
	    {
	      state = LK_S_EXISTING_HOLDER;
	    }
	  break;

	case LK_S_NEW_REQUESTER:
	  /* The object exists in the hash chain & I am not a lock holder of the lockable object. */
	  assert (is_res_mutex_locked);

	  /* 1. I am not a holder & my request can be granted. */
	  assert (lock >= NULL_LOCK && res_ptr->total_waiters_mode >= NULL_LOCK
		  && res_ptr->total_holders_mode >= NULL_LOCK);
	  compat1 = lock_compat (lock, res_ptr->total_waiters_mode);
	  compat2 = lock_compat (lock, res_ptr->total_holders_mode);
	  if ((compat1 == LOCK_COMPAT_YES && compat2 == LOCK_COMPAT_YES)
	      || lock_holder_is_snapshot_exporter (tran_index, res_ptr, lock))
	    {
	      entry_ptr = (UNIT_TEST_CHOICE ("lockfp.no_entry", oid, false) ? NULL
			   : lock_get_new_entry (tran_index, t_entry_ent, &lk_Gl.obj_free_entry_list));
	      if (entry_ptr == NULL)
		{
		  pthread_mutex_unlock (&res_ptr->res_mutex);
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_ALLOC_RESOURCE, 1, "lock heap entry");

		  ret_val = LK_NOTGRANTED_DUE_ERROR;
		  state = LK_S_DONE;
		  break;
		}

	      /* initialize the lock entry as granted state */
	      lock_initialize_entry_as_granted (entry_ptr, tran_index, res_ptr, lock);

	      /* to manage granules */
	      entry_ptr->class_entry = class_entry;
	      lock_increment_class_granules (class_entry);

	      /* add the lock entry into the holder list */
	      lock_position_holder_entry (res_ptr, entry_ptr);

	      /* change total_holders_mode (total mode of holder list) */
	      assert (lock >= NULL_LOCK && res_ptr->total_holders_mode >= NULL_LOCK);
	      res_ptr->total_holders_mode = lock_conv (lock, res_ptr->total_holders_mode);
	      assert (res_ptr->total_holders_mode != NA_LOCK);

	      /* add the lock entry into the transaction hold list */
	      lock_insert_into_tran_hold_list (entry_ptr, tran_index);

	      lock_update_non2pl_list (thread_p, res_ptr, tran_index, lock);

	      /* Record number of acquired locks */
	      perfmon_inc_stat (thread_p, PSTAT_LK_NUM_ACQUIRED_ON_OBJECTS);
#if defined(LK_TRACE_OBJECT)
	      LK_MSG_LOCK_ACQUIRED (entry_ptr);
#endif /* LK_TRACE_OBJECT */

	      assert (is_res_mutex_locked);
	      pthread_mutex_unlock (&res_ptr->res_mutex);
	      *entry_addr_ptr = entry_ptr;

	      ret_val = LK_GRANTED;
	      state = LK_S_DONE;
	      break;
	    }

	  /* 2. I am not a holder & my request cannot be granted. */
	  if (wait_msecs == LK_ZERO_WAIT || wait_msecs == LK_FORCE_ZERO_WAIT)
	    {
	      assert (is_res_mutex_locked);
	      pthread_mutex_unlock (&res_ptr->res_mutex);
	      if (wait_msecs == LK_ZERO_WAIT)
		{
		  if (entry_ptr == NULL)
		    {
		      entry_ptr = lock_get_new_entry (tran_index, t_entry_ent, &lk_Gl.obj_free_entry_list);
		      if (entry_ptr == NULL)
			{
			  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_ALLOC_RESOURCE, 1, "lock heap entry");
			  ret_val = LK_NOTGRANTED_DUE_ERROR;
			  state = LK_S_DONE;
			  break;
			}
		      lock_initialize_entry_as_blocked (entry_ptr, thread_p, tran_index, res_ptr, lock);
		    }
		  (void) lock_set_error_for_timeout (thread_p, entry_ptr);

		  lock_free_entry (tran_index, t_entry_ent, &lk_Gl.obj_free_entry_list, entry_ptr);
		}

	      ret_val = LK_NOTGRANTED_DUE_TIMEOUT;
	      state = LK_S_DONE;
	      break;
	    }

	  if (ahead_of_waiters && lock_res_held_only_by_writers (res_ptr))
	    {
	      /* see lock_object_ahead_of_waiters (): judged again where no holder can come or go */
	      pthread_mutex_unlock (&res_ptr->res_mutex);
	      ret_val = LK_NOTGRANTED_HELD_BY_WRITERS;
	      state = LK_S_DONE;
	      break;
	    }

	  if (res_ptr->key.type == LOCK_RESOURCE_TRANSACTION && lock == S_LOCK
	      && thrd_entry->deferred_wake.wake_gen != lk_Gl.tran_wake_generation.load ())
	    {
	      /* a wake went out after the caller read the stamp, before we joined the waiters */
	      pthread_mutex_unlock (&res_ptr->res_mutex);
	      ret_val = LK_NOTGRANTED_DUE_RECHECK;
	      state = LK_S_DONE;
	      break;
	    }

	  if (UNIT_TEST_CHOICE ("lockfp.retry", oid, false))
	    {
	      /* a path test: another thread of the transaction waited for the resource and woke, so we start over */
	      pthread_mutex_unlock (&res_ptr->res_mutex);
	      is_res_mutex_locked = false;
	      LOCK_FP_STEP ("lockfp.retry", oid);
	      state = LK_S_FIND_RESOURCE;
	      break;
	    }

	  /* check if another thread is waiting for the same resource */
	  wait_entry_ptr = lock_find_my_waiter_entry (res_ptr, tran_index);

	  if (wait_entry_ptr != NULL)
	    {
	      bool retry_from_start;

	      lock_join_existing_wait_train (thrd_entry, tran_index, wait_entry_ptr, res_ptr, &is_res_mutex_locked,
					     &retry_from_start);
	      /* A brand-new requester owns no blocked entry of its own, so - unlike the conversion path - there
	       * is no post-suspend resume_status to inspect here: whether lock_join_existing_wait_train restarted
	       * us early or suspended and woke us, the next step is the same - re-evaluate from the beginning. */
	      state = LK_S_FIND_RESOURCE;
	      break;
	    }

	  /* allocate a lock entry. */
	  entry_ptr = (UNIT_TEST_CHOICE ("lockfp.no_entry", oid, false) ? NULL
		       : lock_get_new_entry (tran_index, t_entry_ent, &lk_Gl.obj_free_entry_list));
	  if (entry_ptr == NULL)
	    {
	      assert (is_res_mutex_locked);
	      pthread_mutex_unlock (&res_ptr->res_mutex);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_ALLOC_RESOURCE, 1, "lock heap entry");
	      ret_val = LK_NOTGRANTED_DUE_ERROR;
	      state = LK_S_DONE;
	      break;
	    }
	  /* initialize the lock entry as blocked state */
	  lock_initialize_entry_as_blocked (entry_ptr, thread_p, tran_index, res_ptr, lock);

	  if (ahead_of_waiters)
	    {
	      /* see lock_object_ahead_of_waiters () */
	      entry_ptr->next = res_ptr->waiter;
	      res_ptr->waiter = entry_ptr;
	    }
	  else
	    {
	      /* append the lock request at the end of the waiter */
	      prev = NULL;
	      for (i = res_ptr->waiter; i != NULL; i = i->next)
		{
		  prev = i;
		}
	      if (prev == NULL)
		{
		  res_ptr->waiter = entry_ptr;
		}
	      else
		{
		  prev->next = entry_ptr;
		}
	    }

	  /* change total_waiters_mode (total mode of waiting waiter) */
	  assert (lock >= NULL_LOCK && res_ptr->total_waiters_mode >= NULL_LOCK);
	  res_ptr->total_waiters_mode = lock_conv (lock, res_ptr->total_waiters_mode);
	  assert (res_ptr->total_waiters_mode != NA_LOCK);

	  state = LK_S_SUSPENDED;
	  break;

	case LK_S_EXISTING_HOLDER:
	  /* The object exists in the hash chain & I am a lock holder of the lockable object. */
	  lock_conversion = true;
	  if (lock == S_LOCK)
	    {
	      /* see lock_is_held_only_by_writers () */
	      entry_ptr->shared_requested = true;
	    }
	  old_mode = entry_ptr->granted_mode;
	  assert (lock >= NULL_LOCK && entry_ptr->granted_mode >= NULL_LOCK);
	  new_mode = lock_conv (lock, entry_ptr->granted_mode);

	  if (new_mode == entry_ptr->granted_mode)
	    {
	      /* a request with either a less exclusive or an equal mode of lock */
	      entry_ptr->count += 1;

	      if (is_res_mutex_locked)
		{
		  pthread_mutex_unlock (&res_ptr->res_mutex);
		}
	      perfmon_inc_stat (thread_p, PSTAT_LK_NUM_RE_REQUESTED_ON_OBJECTS);	/* monitoring */
	      *entry_addr_ptr = entry_ptr;

	      ret_val = LK_GRANTED;
	      state = LK_S_DONE;
	      break;
	    }

	  if (!is_res_mutex_locked)
	    {
	      /* We need to lock resource mutex. */
	      pthread_mutex_lock (&res_ptr->res_mutex);
	      is_res_mutex_locked = true;
	      LOCK_FP_STEP ("lockfp.xres", oid);
	    }

	  /* check the compatibility with other holders' granted mode */
	  group_mode = NULL_LOCK;
	  for (i = res_ptr->holder; i != NULL; i = i->next)
	    {
	      if (i != entry_ptr)
		{
		  assert (i->granted_mode >= NULL_LOCK && group_mode >= NULL_LOCK);
		  group_mode = lock_conv (i->granted_mode, group_mode);
		}
	    }

	  assert (new_mode >= NULL_LOCK && group_mode >= NULL_LOCK);
	  compat1 = lock_compat (new_mode, group_mode);
	  if (compat1 == LOCK_COMPAT_YES)
	    {
	      entry_ptr->granted_mode = new_mode;
	      entry_ptr->count += 1;

	      assert (lock >= NULL_LOCK && res_ptr->total_holders_mode >= NULL_LOCK);
	      res_ptr->total_holders_mode = lock_conv (lock, res_ptr->total_holders_mode);
	      assert (res_ptr->total_holders_mode != NA_LOCK);

	      lock_update_non2pl_list (thread_p, res_ptr, tran_index, lock);
	      assert (is_res_mutex_locked);
	      pthread_mutex_unlock (&res_ptr->res_mutex);

	      state = LK_S_POST_GRANT;
	      break;
	    }

	  /* I am a holder & my request cannot be granted. */
	  if (wait_msecs == LK_ZERO_WAIT || wait_msecs == LK_FORCE_ZERO_WAIT)
	    {
	      pthread_mutex_unlock (&res_ptr->res_mutex);
	      if (wait_msecs == LK_ZERO_WAIT)
		{
		  LK_ENTRY *p = lock_get_new_entry (tran_index, t_entry_ent,
						    &lk_Gl.obj_free_entry_list);

		  if (p != NULL)
		    {
		      lock_initialize_entry_as_blocked (p, thread_p, tran_index, res_ptr, lock);
		      lock_set_error_for_timeout (thread_p, p);
		      lock_free_entry (tran_index, t_entry_ent, &lk_Gl.obj_free_entry_list, p);
		    }
		}

	      ret_val = LK_NOTGRANTED_DUE_TIMEOUT;
	      state = LK_S_DONE;
	      break;
	    }

	  /* Upgrader Positioning Rule (UPR) */

	  /* check if another thread is waiting for the same resource */
	  if (entry_ptr->blocked_mode != NULL_LOCK)
	    {
	      bool retry_from_start;

	      lock_join_existing_wait_train (thrd_entry, tran_index, entry_ptr, res_ptr, &is_res_mutex_locked,
					     &retry_from_start);
	      if (retry_from_start)
		{
		  state = LK_S_FIND_RESOURCE;
		  break;
		}

	      if (thrd_entry->resume_status == THREAD_RESUME_DUE_TO_INTERRUPT)
		{
		  /* a shutdown thread wakes me up */
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
		  ret_val = LK_NOTGRANTED_DUE_ERROR;
		  state = LK_S_DONE;
		  break;
		}
	      else if (thrd_entry->resume_status != THREAD_LOCK_RESUMED)
		{
		  /* wake up with other reason */
		  assert (0);

		  if (er_errid () == NO_ERROR)
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
		    }
		  ret_val = LK_NOTGRANTED_DUE_ERROR;
		  state = LK_S_DONE;
		  break;
		}
	      else
		{
		  assert (thrd_entry->resume_status == THREAD_LOCK_RESUMED);
		}

	      state = LK_S_FIND_RESOURCE;
	      break;
	    }

	  entry_ptr->blocked_mode = new_mode;
	  entry_ptr->count += 1;

	  entry_ptr->thrd_entry = thread_p;

	  assert (lock >= NULL_LOCK && res_ptr->total_holders_mode >= NULL_LOCK);
	  res_ptr->total_holders_mode = lock_conv (lock, res_ptr->total_holders_mode);
	  assert (res_ptr->total_holders_mode != NA_LOCK);

	  /* remove the lock entry from the holder list */
	  prev = NULL;
	  curr = res_ptr->holder;
	  while ((curr != NULL) && (curr != entry_ptr))
	    {
	      prev = curr;
	      curr = curr->next;
	    }
	  if (prev == NULL)
	    {
	      res_ptr->holder = entry_ptr->next;
	    }
	  else
	    {
	      prev->next = entry_ptr->next;
	    }

	  /* position the lock entry in the holder list according to UPR */
	  lock_position_holder_entry (res_ptr, entry_ptr);

	  state = LK_S_SUSPENDED;
	  break;

	case LK_S_SUSPENDED:

	  if (res_ptr->key.type == LOCK_RESOURCE_INSTANCE
	      && lock_ask_row_handoff (thread_p, tran_index, res_ptr, entry_ptr, lock_conversion, &handoff_asked))
	    {
	      /* handed the row before going to sleep */
	      is_res_mutex_locked = false;
	      state = LK_S_POST_GRANT;
	      break;
	    }

	  if (perfmon_is_perf_tracking_and_active (PERFMON_ACTIVATION_FLAG_LOCK_OBJECT))
	    {
	      tsc_getticks (&start_tick);
	    }

	  if (is_res_mutex_locked)
	    {
	      lock_mark_holders_waited_for (res_ptr);
	    }

	  /* LK_CANWAIT(wait_msecs) : wait_msecs > 0 */
	  perfmon_inc_stat (thread_p, PSTAT_LK_NUM_WAITED_ON_OBJECTS);
#if defined(LK_TRACE_OBJECT)
	  LK_MSG_LOCK_WAITFOR (entry_ptr);
#endif /* LK_TRACE_OBJECT */

	  thread_lock_entry (entry_ptr->thrd_entry);
	  if (is_res_mutex_locked)
	    {
	      pthread_mutex_unlock (&res_ptr->res_mutex);
	    }
	  ret_val = lock_suspend (thread_p, entry_ptr, wait_msecs);

	  if (perfmon_is_perf_tracking_and_active (PERFMON_ACTIVATION_FLAG_LOCK_OBJECT))
	    {
	      tsc_getticks (&end_tick);
	      tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);
	      lock_wait_time = tv_diff.tv_sec * 1000000LL + tv_diff.tv_usec;
	      perfmon_lk_waited_time_on_objects (thread_p, lock, lock_wait_time);
	    }

	  if (ret_val == LOCK_RESUMED_RECHECK)
	    {
	      /* the waker took the entry off the waiters (lock_wake_mvccid_waiters ()): only free it */
	      lock_free_entry (tran_index, t_entry_ent, &lk_Gl.obj_free_entry_list, entry_ptr);
	      ret_val = LK_NOTGRANTED_DUE_RECHECK;
	      state = LK_S_DONE;
	      break;
	    }

	  if (ret_val != LOCK_RESUMED)
	    {
	      /* Following three cases are possible. 1. lock timeout 2. deadlock victim 3. interrupt In any case, current
	       * thread must remove the wait info. */
	      lock_internal_perform_unlock_object (thread_p, entry_ptr, false, false);

	      if (ret_val == LOCK_RESUMED_ABORTED)
		{
		  ret_val = LK_NOTGRANTED_DUE_ABORTED;
		  state = LK_S_DONE;
		  break;
		}
	      else if (ret_val == LOCK_RESUMED_INTERRUPT)
		{
		  ret_val = LK_NOTGRANTED_DUE_ERROR;
		  state = LK_S_DONE;
		  break;
		}
	      else		/* LOCK_RESUMED_TIMEOUT || LOCK_SUSPENDED */
		{
		  ret_val = LK_NOTGRANTED_DUE_TIMEOUT;
		  state = LK_S_DONE;
		  break;
		}
	    }

	  /* The transaction now got the lock on the object */
	  state = LK_S_POST_GRANT;
	  break;

	case LK_S_POST_GRANT:

	  if (entry_ptr->res_head->key.type == LOCK_RESOURCE_CLASS && lock_conversion == true)
	    {
	      new_mode = entry_ptr->granted_mode;
	      switch (old_mode)
		{
		case IS_LOCK:
		  if (IS_WRITE_EXCLUSIVE_LOCK (new_mode) || new_mode == S_LOCK || new_mode == SIX_LOCK)
		    {
		      lock_remove_all_inst_locks (thread_p, tran_index, oid, S_LOCK);
		    }
		  break;

		case IX_LOCK:
		  if (new_mode == SIX_LOCK)
		    {
		      lock_remove_all_inst_locks (thread_p, tran_index, oid, S_LOCK);
		    }
		  else if (IS_WRITE_EXCLUSIVE_LOCK (new_mode))
		    {
		      lock_remove_all_inst_locks (thread_p, tran_index, oid, X_LOCK);
		    }
		  break;

		case SIX_LOCK:
		  /* new_mode == X_LOCK */
		  lock_remove_all_inst_locks (thread_p, tran_index, oid, X_LOCK);
		  break;

		default:
		  break;
		}

	      perfmon_inc_stat (thread_p, PSTAT_LK_NUM_CONVERTED_ON_OBJECTS);
#if defined(LK_TRACE_OBJECT)
	      LK_MSG_LOCK_CONVERTED (entry_ptr);
#endif /* LK_TRACE_OBJECT */
	    }

	  if (lock_conversion == false)
	    {
	      /* to manage granules */
	      entry_ptr->class_entry = class_entry;
	      lock_increment_class_granules (class_entry);
	    }

	  *entry_addr_ptr = entry_ptr;
	  ret_val = LK_GRANTED;

	  state = LK_S_DONE;
	  break;
	}			/* end of switch (state) */
    }				/* end of while (state != LK_S_DONE) */

#if defined(ENABLE_SYSTEMTAP)
  CUBRID_LOCK_ACQUIRE_END (oid_for_marker_p, class_oid_for_marker_p, lock, ret_val != LK_GRANTED);
#endif /* ENABLE_SYSTEMTAP */

  if (handoff_asked)
    {
      /* however the request ended, it no longer waits on that row */
      lk_Gl.tran_lock_table[tran_index].deferred_wake.ask_row (0);
    }

  if (fp_counted)
    {
      LOCK_FP_STEP ("lockfp.ret", oid);
      if (ret_val == LK_GRANTED && *entry_addr_ptr != NULL && !(*entry_addr_ptr)->holds_close_count)
	{
	  /* the entry keeps the count until it is freed or lowered to a weak mode */
	  (*entry_addr_ptr)->holds_close_count = true;
	}
      else
	{
	  lock_fp_close_count (oid).fetch_sub (1, std::memory_order_seq_cst);
	}
    }

  if (entry_ptr != NULL && ret_val == LK_GRANTED)
    {
      lock_event_set_xasl_id_to_entry (tran_index, entry_ptr);
    }

  if (ret_val == LK_GRANTED && search_key.type == LOCK_RESOURCE_CLASS && *entry_addr_ptr != NULL
      && (*entry_addr_ptr)->escalated_from != NULL_LOCK
      && lock_conv (lock, (*entry_addr_ptr)->escalated_from) != (*entry_addr_ptr)->escalated_from)
    {
      /* at the grant, so no caller of a class lock can skip it; a mode the lowered lock covers keeps the record */
      lock_withdraw_escalation_record (thread_p, &lk_Gl.tran_lock_table[tran_index], *entry_addr_ptr);
    }

  return ret_val;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_internal_perform_unlock_object - Performs actual object unlock operation
 *
 * return:
 *
 *   entry_ptr(in):
 *   release_flag(in):
 *   move_to_non2pl(in):
 *
 * Note:Unlock a lock specified by entry_ptr.
 *     Therefore, for the 2 phase locking, the caller must unlock from leaf
 *     to root or atomically all locks to which the transaction is related.
 *
 *     if release_flag is true, release the lock item.
 *     Otherwise, just decrement the lock count for supporting isolation level.
 */
static void
lock_internal_perform_unlock_object (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr, bool release_flag,
				     bool move_to_non2pl)
{
  if (entry_ptr == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lk_internal_unlock_object",
	      "NULL entry pointer");
      return;
    }

  if (!lock_internal_unlock_entry (thread_p, entry_ptr, release_flag, move_to_non2pl))
    {
      assert (false);
    }
}

/*
 * lock_internal_unlock_entry () - lock_internal_perform_unlock_object () that tells a lost entry to its caller
 *   return: false if the entry is not the transaction's or its resource does not hold it
 */
static bool
lock_internal_unlock_entry (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr, bool release_flag, bool move_to_non2pl)
{
  LF_TRAN_ENTRY *t_entry = thread_get_tran_entry (thread_p, THREAD_TS_OBJ_LOCK_ENT);
  int tran_index;
  LK_RES *res_ptr;
  LK_ENTRY *i;
  LK_ENTRY *prev, *curr;
  LK_ENTRY *from_whom;
  LOCK mode;
  bool is_fastpath;
  int rv;

#if defined(LK_DUMP)
  if (lk_Gl.config.dump_level >= 1)
    {
      fprintf (stderr,
	       "LK_DUMP::lk_internal_unlock_object()\n"
	       "  tran(%2d) : oid(%2d|%3d|%3d), class_oid(%2d|%3d|%3d), LOCK(%7s)\n", entry_ptr->tran_index,
	       entry_ptr->res_head->oid.volid, entry_ptr->res_head->oid.pageid, entry_ptr->res_head->oid.slotid,
	       entry_ptr->res_head->class_oid.volid, entry_ptr->res_head->class_oid.pageid,
	       entry_ptr->res_head->class_oid.slotid, lock_to_lockmode_string (entry_ptr->granted_mode));
    }
#endif /* LK_DUMP */

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  if (entry_ptr->tran_index != tran_index)
    {
      return false;
    }

  if (release_flag == false)
    {
      entry_ptr->count--;
      if (entry_ptr->blocked_mode == NULL_LOCK && entry_ptr->count > 0)
	{
	  return true;
	}
    }

  is_fastpath = __atomic_load_n (&entry_ptr->is_fastpath, __ATOMIC_ACQUIRE);
  LOCK_FP_ENTRY_STEP ("lockfp.uread", entry_ptr);
  if (is_fastpath)
    {
      /* read with no mutex: both ways check it again under hold_mutex */
      if (release_flag == false && move_to_non2pl == true)
	{
	  /* the non2pl entry is the resource's */
	  lock_fp_self_transfer (thread_p, entry_ptr);
	}
      else if (lock_fp_release_entry (thread_p, t_entry, entry_ptr))
	{
	  return true;
	}
    }

  /* hold resource mutex */
  res_ptr = entry_ptr->res_head;
  rv = pthread_mutex_lock (&res_ptr->res_mutex);

  /* check if the transaction is in the holder list */
  prev = NULL;
  curr = res_ptr->holder;
  while (curr != NULL)
    {
      if (curr->tran_index == tran_index)
	{
	  break;
	}
      prev = curr;
      curr = curr->next;
    }

  if (curr == NULL)
    {
      /* the transaction is not in the holder list, check the waiter. */
      prev = NULL;
      curr = res_ptr->waiter;
      while (curr != NULL)
	{
	  if (curr->tran_index == tran_index)
	    {
	      break;
	    }
	  prev = curr;
	  curr = curr->next;
	}

      if (curr != NULL)
	{
	  /* get the next lock waiter */
	  from_whom = curr->next;

	  /* remove the lock entry from the waiter */
	  if (prev == NULL)
	    {
	      res_ptr->waiter = curr->next;
	    }
	  else
	    {
	      prev->next = curr->next;
	    }

	  /* free the lock entry */
	  lock_free_entry (tran_index, t_entry, &lk_Gl.obj_free_entry_list, curr);

	  if (from_whom != NULL)
	    {
	      /* grant blocked waiter & change total_waiters_mode */
	      lock_grant_blocked_waiter_partial (thread_p, res_ptr, from_whom);
	    }
	  else
	    {
	      /* change only total_waiters_mode */
	      mode = NULL_LOCK;
	      for (i = res_ptr->waiter; i != NULL; i = i->next)
		{
		  assert (i->blocked_mode >= NULL_LOCK && mode >= NULL_LOCK);
		  mode = lock_conv (i->blocked_mode, mode);
		}
	      res_ptr->total_waiters_mode = mode;
	    }
	}
      else
	{
	  /* The transaction is neither the lock holder nor the lock waiter */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_LOST_TRANSACTION, 4, tran_index, res_ptr->key.oid.volid,
		  res_ptr->key.oid.pageid, res_ptr->key.oid.slotid);
	}

      pthread_mutex_unlock (&res_ptr->res_mutex);

      return curr != NULL;
    }

  /* The transaction is in the holder list. Consult the holder list. */

  /* remove the entry from the holder list */
  if (prev == NULL)
    {
      res_ptr->holder = curr->next;
    }
  else
    {
      prev->next = curr->next;
    }

  if (release_flag == false && curr->count > 0)
    {
      /* The current transaction was a blocked holder. lock timeout is called or it is selected as a deadlock victim */
      curr->blocked_mode = NULL_LOCK;
      lock_position_holder_entry (res_ptr, entry_ptr);
    }
  else
    {
      /* remove the lock entry from the transaction lock hold list */
      (void) lock_delete_from_tran_hold_list (curr, tran_index);

      /* to manage granules */
      lock_decrement_class_granules (curr->class_entry);
      LOCK_FP_ENTRY_STEP ("lockfp.unlinked", curr);

      /* If it's not the end of transaction, it's a non2pl lock */
      if (release_flag == false && move_to_non2pl == true)
	{
	  (void) lock_add_non2pl_lock (thread_p, res_ptr, tran_index, curr->granted_mode);
	}
      /* free the lock entry */
      lock_free_entry (tran_index, t_entry, &lk_Gl.obj_free_entry_list, curr);
    }

  /* change total_holders_mode */
  mode = NULL_LOCK;
  for (i = res_ptr->holder; i != NULL; i = i->next)
    {
      assert (i->granted_mode >= NULL_LOCK && mode >= NULL_LOCK);
      mode = lock_conv (i->granted_mode, mode);

      assert (i->blocked_mode >= NULL_LOCK && mode >= NULL_LOCK);
      mode = lock_conv (i->blocked_mode, mode);
    }
  res_ptr->total_holders_mode = mode;

  if (res_ptr->holder == NULL && res_ptr->waiter == NULL)
    {
      if (res_ptr->non2pl == NULL)
	{
	  /* if resource entry is empty, remove it. */
	  (void) lock_remove_resource (thread_p, res_ptr);
	}
      else
	{
	  pthread_mutex_unlock (&res_ptr->res_mutex);
	}
    }
  else
    {
      /* grant blocked holders and blocked waiters */
      lock_grant_blocked_holder (thread_p, res_ptr);

      (void) lock_grant_blocked_waiter (thread_p, res_ptr);
      pthread_mutex_unlock (&res_ptr->res_mutex);
    }

  return true;
}
#endif /* SERVER_MODE */

/*
 * lock_demote_class_lock - Demote the class lock to to_be_lock
 *
 * return: error code
 *   oid(in): class oid
 *   lock(in): lock mode to be set
 *   ex_lock(out): ex-lock mode
 *
 * Note: This function demotes the lock mode of given class lock.
 *       After the demotion, this function grants the blocked requestors if the blocked lock mode is grantable.
 *
 * WARNING: Demoting a write lock in the middle of a transaction may cause recovery issues.
 *          It should be carefully used for some particular cases.
 *          Since I don't see any usage of an instance lock and it is very DANGEROUS,
 *          the current function only supports demotion of a class lock.
 */
int
lock_demote_class_lock (THREAD_ENTRY * thread_p, const OID * oid, LOCK lock, LOCK * ex_lock)
{
#if defined(SERVER_MODE)
  LK_ENTRY *entry_ptr;
  int tran_index;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  lock_group_guard guard (lock_guard_group (tran_index), thread_p, LK_GROUP_NEVER_REFUSED);

  entry_ptr = lock_find_tran_hold_entry (thread_p, tran_index, oid, true);
  if (entry_ptr == NULL)
    {
      assert (entry_ptr != NULL);
      return ER_FAILED;
    }

  return lock_internal_demote_class_lock (thread_p, entry_ptr, lock, ex_lock);
#else // SERVER_MODE
  return NO_ERROR;
#endif // !SERVER_MODE = SA_MODE
}

#if defined (SERVER_MODE)
/*
 * lock_internal_demote_class_lock - helper function to lock_demote_class_lock
 *
 * return: error code
 *   entry_ptr(in):
 *   to_be_lock(in):
 *   ex_lock(out): ex-lock mode
 *
 */
static int
lock_internal_demote_class_lock (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr, LOCK to_be_lock, LOCK * ex_lock)
{
  LK_RES *res_ptr;		/* lock resource entry pointer */
  LK_ENTRY *holder, *h;		/* lock entry pointer */
  LOCK total_mode;
  int rv;

  /* The caller is not holding any mutex */
  assert (entry_ptr != NULL);

  if (__atomic_load_n (&entry_ptr->is_fastpath, __ATOMIC_ACQUIRE))
    {
      lock_fp_self_transfer (thread_p, entry_ptr);
    }
  res_ptr = entry_ptr->res_head;

  // expects a class lock entry
  assert (res_ptr->key.type == LOCK_RESOURCE_CLASS);

  rv = pthread_mutex_lock (&res_ptr->res_mutex);

  /* find the given lock entry in the holder list */
  for (holder = res_ptr->holder; holder != NULL; holder = holder->next)
    {
      if (holder == entry_ptr)
	{
	  break;
	}
    }

  if (holder == NULL)
    {
      /* not found */
      assert (holder != NULL);
      pthread_mutex_unlock (&res_ptr->res_mutex);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_NOTFOUND_IN_LOCK_HOLDER_LIST, 5,
	      lock_to_lockmode_string (entry_ptr->granted_mode), entry_ptr->tran_index,
	      OID_AS_ARGS (&res_ptr->key.oid));
      return ER_LK_NOTFOUND_IN_LOCK_HOLDER_LIST;
    }

  // to_be_lock mode should be weaker than the current lock.
  assert (NULL_LOCK < to_be_lock && to_be_lock < holder->granted_mode);

#if defined(LK_DUMP)
  if (lk_Gl.config.dump_level >= 1)
    {
      fprintf (stderr, "LK_DUMP::lk_demote_class_lock ()\n"
	       "  tran(%2d) : oid(%d|%d|%d), class_oid(%d|%d|%d), LOCK(%7s -> %7s)\n", entry_ptr->tran_index,
	       OID_AS_ARGS (&entry_ptr->res_head->key.oid), OID_AS_ARGS (&entry_ptr->res_head->key.class_oid),
	       lock_to_lockmode_string (entry_ptr->granted_mode), lock_to_lockmode_string (to_be_lock));
    }
#endif /* LK_DUMP */

  *ex_lock = holder->granted_mode;

  /* demote the class lock(granted mode) of the lock entry */
  holder->granted_mode = to_be_lock;
  if (holder->holds_close_count && lock_fp_is_weak_mode (to_be_lock) && holder->blocked_mode == NULL_LOCK)
    {
      /* after the mode is lowered: a weak request that reads 0 must not meet the strong mode */
      LOCK_FP_ENTRY_STEP ("lockfp.lowered", holder);
      holder->holds_close_count = false;
      lock_fp_close_count (&holder->key_oid).fetch_sub (1, std::memory_order_seq_cst);
      LOCK_FP_ENTRY_STEP ("lockfp.ddone", holder);
    }

  /* change total_holders_mode */
  total_mode = NULL_LOCK;
  for (h = res_ptr->holder; h != NULL; h = h->next)
    {
      assert (h->granted_mode >= NULL_LOCK && total_mode >= NULL_LOCK);
      total_mode = lock_conv (h->granted_mode, total_mode);

      assert (h->blocked_mode >= NULL_LOCK && total_mode >= NULL_LOCK);
      total_mode = lock_conv (h->blocked_mode, total_mode);
    }
  res_ptr->total_holders_mode = total_mode;

  /* grant the blocked holders and blocked waiters */
  lock_grant_blocked_holder (thread_p, res_ptr);
  (void) lock_grant_blocked_waiter (thread_p, res_ptr);

  pthread_mutex_unlock (&res_ptr->res_mutex);

  return NO_ERROR;
}
#endif /* SERVER_MODE */

/*
 *  Private Functions Group: demote, unlock and remove locks
 *
 *   - lock_demote_all_shared_class_locks()
 *   - lock_unlock_shared_inst_lock()
 *   - lock_remove_all_class_locks()
 *   - lock_remove_all_inst_locks()
 */

#if defined(SERVER_MODE)
/*
 * lock_demote_read_class_lock_for_checksumdb -  Demote one shared class lock to intention shared only for checksumdb
 *
 * return:
 *
 *   tran_index(in):
 *   class_oid(in):
 *
 * Note: This is exported ONLY for checksumdb. NEVER consider to use this function for any other clients/threads.
 *
 * Note:This function finds the lock entry whose lock object id is same with the given class_oid in the transaction
 *	lock hold list. And then, demote the class lock if the class lock is shared mode.
 */
void
lock_demote_read_class_lock_for_checksumdb (THREAD_ENTRY * thread_p, int tran_index, const OID * class_oid)
{
  LK_ENTRY *entry_ptr;
  LOCK ex_lock;

  /* The caller is not holding any mutex */
  assert (!lk_Gl.tran_lock_table[tran_index].group.in_section ());

  /* demote only one class lock */
  entry_ptr = lock_find_tran_hold_entry (thread_p, tran_index, class_oid, true);
  if (entry_ptr == NULL)
    {
      assert (entry_ptr != NULL);
      return;
    }

  if (entry_ptr->granted_mode == S_LOCK)
    {
      (void) lock_internal_demote_class_lock (thread_p, entry_ptr, IS_LOCK, &ex_lock);
    }
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_demote_all_shared_class_locks - Demote all shared class locks
 *
 * return:
 *
 *   tran_index(in):
 *
 * Note:This function demotes all shared class locks that are held
 *     by the given transaction.
 */
static void
lock_demote_all_shared_class_locks (THREAD_ENTRY * thread_p, int tran_index)
{
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *curr, *next;
  LOCK ex_lock;

  /* The transaction is ending (2PC prepare), so no other thread of it is in the lock manager: no hold_mutex. */

  tran_lock = &lk_Gl.tran_lock_table[tran_index];

  /* 1. demote general class locks */
  curr = tran_lock->class_hold_list;
  while (curr != NULL)
    {
      assert (tran_index == curr->tran_index);

      next = curr->tran_next;

      if (curr->granted_mode == S_LOCK)
	{
	  // S -> IS
	  (void) lock_internal_demote_class_lock (thread_p, curr, IS_LOCK, &ex_lock);
	}
      else if (curr->granted_mode == SIX_LOCK)
	{
	  // SIX -> IX
	  (void) lock_internal_demote_class_lock (thread_p, curr, IX_LOCK, &ex_lock);
	}

      curr = next;
    }

  /* 2. demote root class lock */
  curr = tran_lock->root_class_hold;
  if (curr != NULL)
    {
      assert (tran_index == curr->tran_index);

      if (curr->granted_mode == S_LOCK)
	{
	  // S -> IS
	  (void) lock_internal_demote_class_lock (thread_p, curr, IS_LOCK, &ex_lock);
	}
      else if (curr->granted_mode == SIX_LOCK)
	{
	  // SIX -> IX
	  (void) lock_internal_demote_class_lock (thread_p, curr, IX_LOCK, &ex_lock);
	}
    }
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lk_unlock_shared_inst_lock - Unlock one shared instance lock
 *
 * return:
 *
 *   tran_index(in):
 *   inst_oid(in):
 *
 * Note:This function finds the lock entry whose lock object id is same
 *     with the given inst_oid in the transaction lock hold list. And then,
 *     unlock the instance lock if the instance lock is shared lock.
 */
static void
lock_unlock_shared_inst_lock (THREAD_ENTRY * thread_p, int tran_index, const OID * inst_oid)
{
  LK_ENTRY *entry_ptr;

  /* unlock the shared instance lock (S_LOCK) */
  entry_ptr = lock_find_tran_hold_entry (thread_p, tran_index, inst_oid, false);

  if (entry_ptr != NULL && entry_ptr->granted_mode == S_LOCK)
    {
      lock_internal_perform_unlock_object (thread_p, entry_ptr, false, true);
    }
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_remove_all_class_locks - Remove class locks whose lock mode is lower than the given lock mode
 *
 * return:
 *
 *   tran_index(in):
 *   lock(in):
 *
 * Note:This function removes class locks whose lock mode is lower than the given lock mode.
 */
static void
lock_remove_all_class_locks (THREAD_ENTRY * thread_p, int tran_index, LOCK lock)
{
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *curr, *next;

  /* The transaction is ending (2PC prepare), so no other thread of it is in the lock manager: no hold_mutex. */

  tran_lock = &lk_Gl.tran_lock_table[tran_index];

  /* remove class locks if given condition is satisfied */
  curr = tran_lock->class_hold_list;
  while (curr != NULL)
    {
      assert (tran_index == curr->tran_index);

      next = curr->tran_next;
      if (curr->granted_mode <= lock)
	{
	  lock_internal_perform_unlock_object (thread_p, curr, true, false);
	}
      curr = next;
    }

  /* remove root class lock if given condition is satisfied */
  curr = tran_lock->root_class_hold;
  if (curr != NULL)
    {
      assert (tran_index == curr->tran_index);

      if (curr->granted_mode <= lock)
	{
	  lock_internal_perform_unlock_object (thread_p, curr, true, false);
	}
    }

}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_remove_all_inst_locks - Remove instance locks whose lock mode is lower than the given lock mode
 *
 * return:
 *
 *   tran_index(in):
 *   class_oid(in):
 *   lock(in):
 *
 * Note:This function removes instance locks whose lock mode is lower than the given lock mode.
 */
void
lock_remove_all_inst_locks (THREAD_ENTRY * thread_p, int tran_index, const OID * class_oid, LOCK lock)
{
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *curr, *next;
  lock_group_guard guard (lock_guard_group (tran_index), thread_p, LK_GROUP_NEVER_REFUSED);

  tran_lock = &lk_Gl.tran_lock_table[tran_index];
  tran_lock->reclaimed_only_transient = true;

  /* remove instance locks if given condition is satisfied */
  curr = tran_lock->inst_hold_list;
  while (curr != NULL)
    {
      assert (tran_index == curr->tran_index);

      next = curr->tran_next;

      /* inst_hold_list also holds transaction self-locks (LOCK_RESOURCE_TRANSACTION), which have no class_oid
       * (the key union holds an MVCCID); never release them through class/instance cleanup. */
      if (curr->res_head->key.type != LOCK_RESOURCE_INSTANCE)
	{
	  curr = next;
	  continue;
	}

      if (class_oid == NULL || OID_ISNULL (class_oid) || OID_EQ (&curr->res_head->key.class_oid, class_oid))
	{
	  if (curr->granted_mode <= lock || lock == X_LOCK)
	    {
	      if (curr->transient_scope != 1 || curr->transient_count < curr->count)
		{
		  /* an earlier statement's request, or a nested one's that may stay: once reclaimed only the class lock
		   * protects it */
		  tran_lock->reclaimed_only_transient = false;
		}
	      /* found : the same class_oid and interesting lock mode --> unlock it. */
	      lock_internal_perform_unlock_object (thread_p, curr, true, false);
	    }
	}
      curr = next;
    }

}
#endif /* SERVER_MODE */

/*
 *  Private Functions Group: non two pahse locks
 *
 *   - lk_remove_non2pl()
 *   - lk_update_non2pl_list()
 */

#if defined(SERVER_MODE)
/*
 * lock_remove_non2pl -
 *
 * return:
 *
 *   non2pl(in):
 *   tran_index(in):
 */
static void
lock_remove_non2pl (THREAD_ENTRY * thread_p, LK_ENTRY * non2pl, int tran_index)
{
  LF_TRAN_ENTRY *t_entry = thread_get_tran_entry (thread_p, THREAD_TS_OBJ_LOCK_ENT);
  LK_RES *res_ptr;
  LK_ENTRY *prev, *curr;
  int rv;

  /* The given non2pl entry has already been removed from the transaction non2pl list. Therefore, This function removes
   * the given non2pl entry from the resource non2pl list and then frees the entry. */

  res_ptr = non2pl->res_head;
  rv = pthread_mutex_lock (&res_ptr->res_mutex);

  /* find the given non2pl in non2pl list of resource entry */
  prev = NULL;
  curr = res_ptr->non2pl;
  while (curr != NULL)
    {
      if (curr->tran_index == tran_index)
	{
	  break;
	}
      prev = curr;
      curr = curr->next;
    }
  if (curr == NULL)
    {				/* not found */
      pthread_mutex_unlock (&res_ptr->res_mutex);
      return;
    }

  /* found : remove it */
  if (prev == NULL)
    {
      res_ptr->non2pl = curr->next;
    }
  else
    {
      prev->next = curr->next;
    }
  /* (void)lk_delete_from_tran_non2pl_list(curr); */

  /* free the lock entry */
  lock_free_entry (tran_index, t_entry, &lk_Gl.obj_free_entry_list, curr);

  if (res_ptr->holder == NULL && res_ptr->waiter == NULL && res_ptr->non2pl == NULL)
    {
      (void) lock_remove_resource (thread_p, res_ptr);
    }
  else
    {
      pthread_mutex_unlock (&res_ptr->res_mutex);
    }

}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_update_non2pl_list -
 *
 * return:
 *
 *   res_ptr(in):
 *   tran_index(in):
 *   lock(in):
 */
static void
lock_update_non2pl_list (THREAD_ENTRY * thread_p, LK_RES * res_ptr, int tran_index, LOCK lock)
{
  LF_TRAN_ENTRY *t_entry = thread_get_tran_entry (thread_p, THREAD_TS_OBJ_LOCK_ENT);
  LK_ENTRY *prev;
  LK_ENTRY *curr;
  LK_ENTRY *next;
  LK_TRAN_LOCK *tran_lock;
  int rv;
  LOCK_COMPATIBILITY compat;

  /* The caller is holding a resource mutex */

  prev = NULL;
  curr = res_ptr->non2pl;
  while (curr != NULL)
    {
      if (curr->tran_index == tran_index)
	{			/* same transaction */
	  /* remove current non2pl entry */
	  next = curr->next;
	  if (prev == NULL)
	    {
	      res_ptr->non2pl = curr->next;
	    }
	  else
	    {
	      prev->next = curr->next;
	    }
	  (void) lock_delete_from_tran_non2pl_list (curr, tran_index);
	  lock_free_entry (tran_index, t_entry, &lk_Gl.obj_free_entry_list, curr);
	  curr = next;
	}
      else
	{			/* different transaction */
	  if (curr->granted_mode != INCON_NON_TWO_PHASE_LOCK)
	    {
	      /* The transaction with the released lock must decache the lock object since an incompatible locks has
	       * been acquired. This implies that the transaction with the released lock may not be serializable
	       * (repeatable read consistent) any longer. */
	      assert (lock >= NULL_LOCK && curr->granted_mode >= NULL_LOCK);
	      compat = lock_compat (lock, curr->granted_mode);

	      if (compat == LOCK_COMPAT_NO)
		{
		  curr->granted_mode = INCON_NON_TWO_PHASE_LOCK;
		  tran_lock = &lk_Gl.tran_lock_table[curr->tran_index];
		  rv = pthread_mutex_lock (&tran_lock->non2pl_mutex);
		  tran_lock->num_incons_non2pl += 1;
		  pthread_mutex_unlock (&tran_lock->non2pl_mutex);
		}
	    }
	  prev = curr;
	  curr = curr->next;
	}
    }

}
#endif /* SERVER_MODE */

/*
 *  Private Functions Group: local deadlock detection and resolution
 *
 *   - lk_add_WFG_edge()
 */

#if defined(SERVER_MODE)
/*
 * lock_add_WFG_edge -
 *
 * return: error code
 *
 *   from_tran_index(in): waiting transaction index
 *   to_tran_index(in): waited transaction index
 *   holder_flag(in): true(if to_tran_index is Holder), false(otherwise)
 *   edge_wait_stime(in):
 *
 * Note:add an edge to WFG which represents that
 *     'from_tran_index' transaction waits for 'to_tran_index' transaction.
 */
static int
lock_add_WFG_edge (int from_tran_index, int to_tran_index, int holder_flag, INT64 edge_wait_stime, LK_ENTRY * holder,
		   LK_ENTRY * waiter)
{
  int prev, curr;
  int i;
  int alloc_idx;
  char *temp_ptr;

  /* check if the transactions has been selected as victims */
  /* Note that the transactions might be old deadlock victims */
  if (lk_Gl.TWFG_node[from_tran_index].DL_victim == true || lk_Gl.TWFG_node[to_tran_index].DL_victim == true)
    {
      return NO_ERROR;
    }

  if (holder_flag)
    {
      lk_Gl.TWFG_node[to_tran_index].holder_waits++;
    }

  /* increment global edge sequence number */
  lk_Gl.global_edge_seq_num++;

  if (lk_Gl.TWFG_node[from_tran_index].checked_by_deadlock_detector == false)
    {
      /* a new transaction started */
      if (lk_Gl.TWFG_node[from_tran_index].first_edge != -1)
	{
	  prev = -1;
	  curr = lk_Gl.TWFG_node[from_tran_index].first_edge;
	  while (curr != -1)
	    {
	      prev = curr;
	      curr = lk_Gl.TWFG_edge[curr].next;
	    }
	  lk_Gl.TWFG_edge[prev].next = lk_Gl.TWFG_free_edge_idx;
	  lk_Gl.TWFG_free_edge_idx = lk_Gl.TWFG_node[from_tran_index].first_edge;
	  lk_Gl.TWFG_node[from_tran_index].first_edge = -1;
	}
      lk_Gl.TWFG_node[from_tran_index].checked_by_deadlock_detector = true;
      lk_Gl.TWFG_node[from_tran_index].tran_edge_seq_num = lk_Gl.global_edge_seq_num;
    }

  if (lk_Gl.TWFG_node[to_tran_index].checked_by_deadlock_detector == false)
    {
      /* a new transaction started */
      if (lk_Gl.TWFG_node[to_tran_index].first_edge != -1)
	{
	  prev = -1;
	  curr = lk_Gl.TWFG_node[to_tran_index].first_edge;
	  while (curr != -1)
	    {
	      prev = curr;
	      curr = lk_Gl.TWFG_edge[curr].next;
	    }
	  lk_Gl.TWFG_edge[prev].next = lk_Gl.TWFG_free_edge_idx;
	  lk_Gl.TWFG_free_edge_idx = lk_Gl.TWFG_node[to_tran_index].first_edge;
	  lk_Gl.TWFG_node[to_tran_index].first_edge = -1;
	}
      lk_Gl.TWFG_node[to_tran_index].checked_by_deadlock_detector = true;
      lk_Gl.TWFG_node[to_tran_index].tran_edge_seq_num = lk_Gl.global_edge_seq_num;
    }

  /* NOTE the following description.. According to the above code, whenever it is identified that a transaction has
   * been terminated during deadlock detection, the transaction is checked again as a new transaction. And, the current
   * edge is based on the current active transactions. */

  if (lk_Gl.TWFG_free_edge_idx == -1)
    {				/* too many WFG edges */
      if (lk_Gl.max_TWFG_edge == lk_Gl.config.min_twfg_edge_count)
	{
	  lk_Gl.max_TWFG_edge = lk_Gl.config.mid_twfg_edge_count;
	  for (i = lk_Gl.config.min_twfg_edge_count; i < lk_Gl.max_TWFG_edge; i++)
	    {
	      lk_Gl.TWFG_edge[i].to_tran_index = -1;
	      lk_Gl.TWFG_edge[i].next = (i + 1);
	    }
	  lk_Gl.TWFG_edge[lk_Gl.max_TWFG_edge - 1].next = -1;
	  lk_Gl.TWFG_free_edge_idx = lk_Gl.config.min_twfg_edge_count;
	}
      else if (lk_Gl.max_TWFG_edge == lk_Gl.config.mid_twfg_edge_count)
	{
	  temp_ptr = (char *) lk_Gl.TWFG_edge;
	  lk_Gl.max_TWFG_edge = lk_Gl.config.max_twfg_edge_count;
	  lk_Gl.TWFG_edge = (LK_WFG_EDGE *) malloc (SIZEOF_LK_WFG_EDGE * lk_Gl.max_TWFG_edge);
	  if (lk_Gl.TWFG_edge == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		      (size_t) (SIZEOF_LK_WFG_EDGE * lk_Gl.max_TWFG_edge));
	      return ER_OUT_OF_VIRTUAL_MEMORY;	/* no method */
	    }
	  (void) memcpy ((char *) lk_Gl.TWFG_edge, temp_ptr, (SIZEOF_LK_WFG_EDGE * lk_Gl.config.mid_twfg_edge_count));
	  for (i = lk_Gl.config.mid_twfg_edge_count; i < lk_Gl.max_TWFG_edge; i++)
	    {
	      lk_Gl.TWFG_edge[i].to_tran_index = -1;
	      lk_Gl.TWFG_edge[i].next = (i + 1);
	    }
	  lk_Gl.TWFG_edge[lk_Gl.max_TWFG_edge - 1].next = -1;
	  lk_Gl.TWFG_free_edge_idx = lk_Gl.config.mid_twfg_edge_count;
	}
      else
	{
#if defined(CUBRID_DEBUG)
	  er_log_debug (ARG_FILE_LINE, "So many TWFG edges are used..\n");
#endif /* CUBRID_DEBUG */
	  return ER_FAILED;	/* no method */
	}
    }

  /* allocate free WFG edge */
  alloc_idx = lk_Gl.TWFG_free_edge_idx;
  lk_Gl.TWFG_free_edge_idx = lk_Gl.TWFG_edge[alloc_idx].next;

  /* set WFG edge with given information */
  lk_Gl.TWFG_edge[alloc_idx].to_tran_index = to_tran_index;
  lk_Gl.TWFG_edge[alloc_idx].edge_seq_num = lk_Gl.global_edge_seq_num;
  lk_Gl.TWFG_edge[alloc_idx].holder_flag = holder_flag;
  lk_Gl.TWFG_edge[alloc_idx].edge_wait_stime = edge_wait_stime;
  lk_Gl.TWFG_edge[alloc_idx].holder = holder;
  lk_Gl.TWFG_edge[alloc_idx].waiter = waiter;
  lk_Gl.TWFG_edge[alloc_idx].res_key = holder->res_head->key;

  /* connect the WFG edge into WFG */
  lk_Gl.TWFG_edge[alloc_idx].next = lk_Gl.TWFG_node[from_tran_index].first_edge;
  lk_Gl.TWFG_node[from_tran_index].first_edge = alloc_idx;

  return NO_ERROR;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_resolve_cycle_by_wake - cut a cycle at its transactions whose wake is deferred, instead of choosing a victim
 *
 * Note: the wakes go out after the search (lock_send_deadlock_wakes ()). Past LK_MAX_DEADLOCK_WAKES a cycle is cut
 *	 with no wake; the next detection finds it again.
 */
static bool
lock_resolve_cycle_by_wake (int s, int t)
{
  LK_WFG_NODE *TWFG_node = lk_Gl.TWFG_node;
  LK_DEADLOCK_WAKE *wake;
  LOG_TDES *tdes;
  UINT64 epoch;
  bool found = false;
  int v, k;

  for (v = s;; v = TWFG_node[v].ancestor)
    {
      tdes = LOG_FIND_TDES (v);
      epoch = (tdes != NULL) ? lk_Gl.tran_lock_table[v].deferred_wake.due_epoch () : 0;
      if (epoch != 0)
	{
	  found = true;
	  for (k = 0; k < lk_Gl.n_deadlock_wakes && lk_Gl.deadlock_wakes[k].tran_index != v; k++)
	    {
	      ;
	    }
	  if (k == lk_Gl.n_deadlock_wakes && k < LK_MAX_DEADLOCK_WAKES)
	    {
	      wake = &lk_Gl.deadlock_wakes[lk_Gl.n_deadlock_wakes++];
	      wake->tran_index = v;
	      wake->trid = tdes->trid;
	      wake->mvccid = tdes->mvccinfo.id;
	      wake->epoch = epoch;
	    }
	  /* as for a victim: the search does not find this cycle again */
	  TWFG_node[v].current = -1;
	}
      if (v == t)
	{
	  break;
	}
    }
  return found;
}

/*
 * lock_send_deadlock_wakes - send the wakes lock_resolve_cycle_by_wake () recorded to the transactions still there
 */
static void
lock_send_deadlock_wakes (THREAD_ENTRY * thread_p)
{
  LK_DEADLOCK_WAKE *wake;
  int k;

  for (k = 0; k < lk_Gl.n_deadlock_wakes; k++)
    {
      wake = &lk_Gl.deadlock_wakes[k];
      if (logtb_find_tranid (wake->tran_index) == wake->trid)
	{
	  (void) lock_deferred_wake_send (thread_p, wake->tran_index, wake->mvccid, wake->epoch);
	}
    }
  lk_Gl.n_deadlock_wakes = 0;
}

/*
 * lock_is_row_front_waiter - whether the holder of a wait-for edge holds the row only to wait for the row's owner
 *
 * Note: aborting it gives the row to the next waiter, which waits for the same owner, and the cycle is back.
 */
static bool
lock_is_row_front_waiter (const LK_WFG_EDGE * edge)
{
  return (edge->res_key.type == LOCK_RESOURCE_INSTANCE
	  && lock_get_row_wait_owner (edge->to_tran_index, &edge->res_key.oid) != MVCCID_NULL);
}

/*
 * lock_select_deadlock_victim -
 *
 * return:
 *
 *   s(in):
 *   t(in):
 *
 * Note:
 */
static void
lock_select_deadlock_victim (THREAD_ENTRY * thread_p, int s, int t)
{
  LK_WFG_NODE *TWFG_node;
  LK_WFG_EDGE *TWFG_edge;
  TRANID tranid;
  TRANID victim_tranid;
  bool can_timeout;
  int i, u, v, w, n;
  bool false_dd_cycle = false;
  bool lock_holder_found = false;
  bool inact_trans_found = false;
  int tot_WFG_nodes;
#if defined(CUBRID_DEBUG)
  int num_WFG_nodes;
  int WFG_nidx;
  int tran_index_area[20];
  int *tran_index_set = &tran_index_area[0];
#endif
  char *cycle_info_string;
  char *ptr;
  int num_tran_in_cycle;
  int unit_size = LOG_USERNAME_MAX + CUB_MAXHOSTNAMELEN + PATH_MAX + 10;
  const char *client_prog_name, *client_user_name, *client_host_name;
  int client_pid;
  int next_node;
  int log_max_entries, log_num_entries;
  LK_DEADLOCK_LOG_ENTRY *log_entries;
  LK_WFG_EDGE *edge;
  int victim_tran_index;
  int tran_log_count, victim_tran_log_count;
  bool two_tran_cycle, is_front_waiter, victim_is_front_waiter = false;

  /* simple notation */
  TWFG_node = lk_Gl.TWFG_node;
  TWFG_edge = lk_Gl.TWFG_edge;

  /*
   * check if current deadlock cycle is false deadlock cycle
   */
  tot_WFG_nodes = 0;
  if (TWFG_node[t].current == -1)
    {
      /* old WFG edge : remove it */
      TWFG_edge[TWFG_node[s].current].to_tran_index = -2;
      false_dd_cycle = true;
    }
  else
    {
      if (TWFG_node[t].checked_by_deadlock_detector == false || TWFG_node[t].thrd_wait_stime == 0
	  || (TWFG_node[t].thrd_wait_stime > TWFG_edge[TWFG_node[t].current].edge_wait_stime))
	{
	  /* old transaction, not lockwait state, or incorrect WFG edge */
	  /* remove all outgoing edges */
	  TWFG_node[t].first_edge = -1;
	  TWFG_node[t].current = -1;
	  /* remove incoming edge */
	  TWFG_edge[TWFG_node[s].current].to_tran_index = -2;
	  false_dd_cycle = true;
	}
      else
	{
	  if (TWFG_edge[TWFG_node[s].current].edge_seq_num < TWFG_node[t].tran_edge_seq_num)
	    {
	      /* old WFG edge : remove it */
	      TWFG_edge[TWFG_node[s].current].to_tran_index = -2;
	      false_dd_cycle = true;
	    }
	  else
	    {
	      tot_WFG_nodes += 1;
	    }
	}
    }
  for (v = s; v != t;)
    {
      u = lk_Gl.TWFG_node[v].ancestor;
      if (TWFG_node[v].current == -1)
	{
	  /* old WFG edge : remove it */
	  TWFG_edge[TWFG_node[u].current].to_tran_index = -2;
	  false_dd_cycle = true;
	}
      else
	{
	  if (TWFG_node[v].checked_by_deadlock_detector == false || TWFG_node[v].thrd_wait_stime == 0
	      || (TWFG_node[v].thrd_wait_stime > TWFG_edge[TWFG_node[v].current].edge_wait_stime))
	    {
	      /* old transaction, not lockwait state, or incorrect WFG edge */
	      /* remove all outgoing edges */
	      TWFG_node[v].first_edge = -1;
	      TWFG_node[v].current = -1;
	      /* remove incoming edge */
	      TWFG_edge[TWFG_node[u].current].to_tran_index = -2;
	      false_dd_cycle = true;
	    }
	  else
	    {
	      if (TWFG_edge[TWFG_node[u].current].edge_seq_num < TWFG_node[v].tran_edge_seq_num)
		{
		  /* old WFG edge : remove it */
		  TWFG_edge[TWFG_node[u].current].to_tran_index = -2;
		  false_dd_cycle = true;
		}
	      else
		{
		  tot_WFG_nodes += 1;
		}
	    }
	}
      v = u;
    }

  /* a false cycle, or one a deferred wake resolves instead of a victim */
  if (false_dd_cycle == true || lock_resolve_cycle_by_wake (s, t))
    {				/* clear deadlock cycle */
      for (v = s; v != t;)
	{
	  w = TWFG_node[v].ancestor;
	  TWFG_node[v].ancestor = -1;
	  v = w;
	}
      return;
    }

  /*
   * Victim Selection Strategy 1) Must be lock holder. 2) Must be active transaction. 3) Must not be kept out of the
   * victims (lock_set_never_victim ()). 4) Prefer a transaction whose abort cuts the cycle (lock_is_row_front_waiter ()).
   * 5) Prefer a transaction does not have victim priority. 6) Prefer a transaction has written less log records.
   * 7) Prefer a transaction with a closer timeout. 8) Prefer the youngest transaction. */
  /* in a cycle of two, the front waiter holds the row that its owner asks for: aborting either one cuts the cycle */
  two_tran_cycle = (TWFG_node[s].ancestor == t);
#if defined(CUBRID_DEBUG)
  num_WFG_nodes = tot_WFG_nodes;
  if (num_WFG_nodes > 20)
    {
      tran_index_set = (int *) malloc (sizeof (int) * num_WFG_nodes);
      if (tran_index_set == NULL)
	{
	  num_WFG_nodes = 20;
	  tran_index_set = &tran_index_area[0];
	}
    }
  WFG_nidx = 0;

  if (TWFG_node[t].checked_by_deadlock_detector == false)
    {
      er_log_debug (ARG_FILE_LINE, "transaction(index=%d) is old in deadlock cycle\n", t);
    }
#endif /* CUBRID_DEBUG */
  if (TWFG_edge[TWFG_node[s].current].holder_flag && !lock_is_never_victim (t))
    {
      tranid = logtb_find_tranid (t);
      if (logtb_is_active (thread_p, tranid) == false)
	{
	  lk_Gl.victims[victim_count].tran_index = NULL_TRAN_INDEX;
	  inact_trans_found = true;
#if defined(CUBRID_DEBUG)
	  er_log_debug (ARG_FILE_LINE,
			"Inactive transaction is found in a deadlock cycle\n(tran_index=%d, tranid=%d, state=%s)\n",
			t, tranid, log_state_string (logtb_find_state (t)));
	  tran_index_set[WFG_nidx] = t;
	  WFG_nidx += 1;
#endif /* CUBRID_DEBUG */
	}
      else
	{
	  lk_Gl.victims[victim_count].tran_index = t;
	  lk_Gl.victims[victim_count].tranid = tranid;
	  lk_Gl.victims[victim_count].can_timeout = LK_CAN_TIMEOUT (logtb_find_wait_msecs (t));
	  victim_is_front_waiter = (!two_tran_cycle && lock_is_row_front_waiter (&TWFG_edge[TWFG_node[s].current]));
	  lock_holder_found = true;
	}
    }
  else
    {
      lk_Gl.victims[victim_count].tran_index = NULL_TRAN_INDEX;
#if defined(CUBRID_DEBUG)
      tran_index_set[WFG_nidx] = t;
      WFG_nidx += 1;
#endif
    }

  num_tran_in_cycle = 1;
  for (v = s; v != t; v = TWFG_node[v].ancestor)
    {
      num_tran_in_cycle++;
    }

  cycle_info_string = (char *) malloc (unit_size * num_tran_in_cycle);

  if (cycle_info_string != NULL)
    {
      int i;

      ptr = cycle_info_string;

      for (i = 0, v = s; i < num_tran_in_cycle; i++, v = TWFG_node[v].ancestor)
	{
	  (void) logtb_find_client_name_host_pid (v, &client_prog_name, &client_user_name, &client_host_name,
						  &client_pid);

	  n =
	    snprintf (ptr, unit_size, "%s%s@%s|%s(%d)", ((v == s) ? "" : ", "), client_user_name, client_host_name,
		      client_prog_name, client_pid);
	  ptr += n;
	  assert_release (ptr < cycle_info_string + unit_size * num_tran_in_cycle);
	}
    }

  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_LK_DEADLOCK_CYCLE_DETECTED, 1,
	  (cycle_info_string) ? cycle_info_string : "");

  if (cycle_info_string != NULL)
    {
      free_and_init (cycle_info_string);
    }

  for (v = s; v != t;)
    {
#if defined(CUBRID_DEBUG)
      if (TWFG_node[v].checked_by_deadlock_detector == false)
	{
	  er_log_debug (ARG_FILE_LINE, "transaction(index=%d) is old in deadlock cycle\n", v);
	}
#endif /* CUBRID_DEBUG */
      if (TWFG_node[v].candidate == true && !lock_is_never_victim (v))
	{
	  tranid = logtb_find_tranid (v);
	  victim_tran_index = lk_Gl.victims[victim_count].tran_index;
	  if (logtb_is_active (thread_p, tranid) == false)	/* Must be active transaction. */
	    {
	      inact_trans_found = true;
#if defined(CUBRID_DEBUG)
	      er_log_debug (ARG_FILE_LINE,
			    "Inactive transaction is found in a deadlock cycle\n"
			    "(tran_index=%d, tranid=%d, state=%s)\n", v, tranid,
			    log_state_string (logtb_find_state (v)));
	      tran_index_set[WFG_nidx] = v;
	      WFG_nidx += 1;
#endif /* CUBRID_DEBUG */
	    }
	  else
	    {
	      victim_tranid = NULL_TRANID;
	      lock_holder_found = true;
	      can_timeout = LK_CAN_TIMEOUT (logtb_find_wait_msecs (v));
	      is_front_waiter = (!two_tran_cycle
				 && lock_is_row_front_waiter (&TWFG_edge[TWFG_node[TWFG_node[v].ancestor].current]));
	      if (victim_tran_index == NULL_TRAN_INDEX)
		{
		  victim_tranid = tranid;
		}
	      else if (victim_is_front_waiter != is_front_waiter)
		{
		  if (!is_front_waiter)
		    {
		      victim_tranid = tranid;
		    }
		}
	      else if (logtb_has_deadlock_priority (victim_tran_index) != logtb_has_deadlock_priority (v))
		{
		  /* Prefer a transaction does not have victim priority. */
		  if (logtb_has_deadlock_priority (v) == false)
		    {
		      victim_tranid = tranid;
		    }
		}
	      else
		{
		  tran_log_count = logtb_find_log_records_count (v);
		  victim_tran_log_count = logtb_find_log_records_count (victim_tran_index);

		  if (tran_log_count != victim_tran_log_count)
		    {
		      if (tran_log_count < victim_tran_log_count)
			{
			  /* Prefer a transaction has written less log records. */
			  victim_tranid = tranid;
			}
		    }
		  else
		    {
		      /*
		       *  Prefer a transaction with a closer timeout.
		       *  Prefer the youngest transaction.
		       */
		      if ((lk_Gl.victims[victim_count].can_timeout == false && can_timeout == true)
			  || (lk_Gl.victims[victim_count].can_timeout == can_timeout
			      && (LK_ISYOUNGER (tranid, lk_Gl.victims[victim_count].tranid))))
			{
			  victim_tranid = tranid;
			}
		    }
		}

	      if (victim_tranid != NULL_TRANID)
		{
		  lk_Gl.victims[victim_count].tran_index = v;
		  lk_Gl.victims[victim_count].tranid = victim_tranid;
		  lk_Gl.victims[victim_count].can_timeout = can_timeout;
		  victim_is_front_waiter = is_front_waiter;
		}
	    }
	}
#if defined(CUBRID_DEBUG)
      else
	{			/* TWFG_node[v].candidate == false */
	  tran_index_set[WFG_nidx] = v;
	  WFG_nidx += 1;
	}
#endif
      v = TWFG_node[v].ancestor;
    }

  if (lk_Gl.victims[victim_count].tran_index != NULL_TRAN_INDEX)
    {
#if defined(CUBRID_DEBUG)
      if (TWFG_node[lk_Gl.victims[victim_count].tran_index].checked_by_deadlock_detector == false)
	{
	  er_log_debug (ARG_FILE_LINE, "victim(index=%d) is old in deadlock cycle\n",
			lk_Gl.victims[victim_count].tran_index);
	}
#endif /* CUBRID_DEBUG */

      lk_Gl.victims[victim_count].log_trunc = false;

      log_max_entries = num_tran_in_cycle * 2;
      if (log_max_entries > MAX_NUM_LOCKS_DUMP_TO_EVENT_LOG)
	{
	  log_max_entries =
	    MAX_NUM_LOCKS_DUMP_TO_EVENT_LOG % 2 ? MAX_NUM_LOCKS_DUMP_TO_EVENT_LOG - 1 : MAX_NUM_LOCKS_DUMP_TO_EVENT_LOG;
	  lk_Gl.victims[victim_count].log_trunc = true;
	}

      log_num_entries = 0;
      log_entries = (LK_DEADLOCK_LOG_ENTRY *) malloc (sizeof (LK_DEADLOCK_LOG_ENTRY) * log_max_entries);

      if (log_entries != NULL)
	{
	  for (v = s;;)
	    {
	      edge = &TWFG_edge[TWFG_node[v].current];

	      assert (edge->holder != NULL && edge->waiter != NULL);

	      log_entries[log_num_entries].entry = edge->holder;
	      log_entries[log_num_entries].tran_index = edge->to_tran_index;
	      log_entries[log_num_entries++].res_key = edge->res_key;
	      log_entries[log_num_entries].entry = edge->waiter;
	      log_entries[log_num_entries].tran_index = v;
	      log_entries[log_num_entries++].res_key = edge->res_key;

	      if (v == t || log_num_entries >= log_max_entries)
		break;

	      v = TWFG_node[v].ancestor;
	    }

	  assert (log_num_entries == log_max_entries);
	}

      lk_Gl.victims[victim_count].log_num_entries = log_num_entries;
      lk_Gl.victims[victim_count].log_entries = log_entries;

      TWFG_node[lk_Gl.victims[victim_count].tran_index].current = -1;
      victim_count++;
    }
  else
    {
      /* We can't find active holder. In this case, this cycle is regarded as a false deadlock. */
      for (i = 0, v = s; i < num_tran_in_cycle; v = TWFG_node[v].ancestor, i++)
	{
	  assert_release (TWFG_node[v].current >= 0 && TWFG_node[v].current < lk_Gl.max_TWFG_edge);

	  next_node = TWFG_edge[TWFG_node[v].current].to_tran_index;

	  if (TWFG_node[next_node].checked_by_deadlock_detector == false || TWFG_node[next_node].thrd_wait_stime == 0
	      || TWFG_node[next_node].thrd_wait_stime > TWFG_edge[TWFG_node[next_node].current].edge_wait_stime)
	    {
	      /* The edge from v to next_node is removed(false edge). */
	      TWFG_node[next_node].first_edge = -1;
	      TWFG_node[next_node].current = -1;
	      TWFG_edge[TWFG_node[v].current].to_tran_index = -2;
	      TWFG_node[v].current = TWFG_edge[TWFG_node[v].current].next;
	      break;
	    }
	}

      if (i == num_tran_in_cycle)
	{
	  /* can't find false edge */
	  TWFG_edge[TWFG_node[s].current].to_tran_index = -2;
	  TWFG_node[s].current = TWFG_edge[TWFG_node[s].current].next;
	}

#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE, "No victim in deadlock cycle....\n");
      if (lock_holder_found == false)
	{
	  er_log_debug (ARG_FILE_LINE, "Any Lock holder is not found in deadlock cycle.\n");
	}
      if (inact_trans_found == true)
	{
	  er_log_debug (ARG_FILE_LINE, "Inactive transactions are found in deadlock cycle.\n");
	}
      er_log_debug (ARG_FILE_LINE, "total_edges=%d, free_edge_idx=%d, global_edge_seq=%d\n", lk_Gl.max_TWFG_edge,
		    lk_Gl.TWFG_free_edge_idx, lk_Gl.global_edge_seq_num);
      er_log_debug (ARG_FILE_LINE, "# of WFG nodes in deadlock cycle = %d (%d printed)\n", tot_WFG_nodes,
		    num_WFG_nodes);
      for (WFG_nidx = 0; WFG_nidx < num_WFG_nodes; WFG_nidx++)
	{
	  er_log_debug (ARG_FILE_LINE, "%3d ", tran_index_set[WFG_nidx]);
	  if ((WFG_nidx + 1) == num_WFG_nodes || (WFG_nidx % 10) == 9)
	    {
	      er_log_debug (ARG_FILE_LINE, "\n");
	    }
	}
#endif /* CUBRID_DEBUG */
    }

  for (v = s; v != t;)
    {
      w = TWFG_node[v].ancestor;
      TWFG_node[v].ancestor = -1;
      v = w;
    }
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_dump_deadlock_victims -
 *
 * return:
 */
static void
lock_dump_deadlock_victims (THREAD_ENTRY * thread_p, FILE * outfile)
{
  int k, count;

  fprintf (outfile, "*** Deadlock Victim Information ***\n");
  fprintf (outfile, "Victim count = %d\n", victim_count);
  /* print aborted transactions (deadlock victims) */
  fprintf (outfile, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_DEADLOCK_ABORT_HDR));
  count = 0;
  for (k = 0; k < victim_count; k++)
    {
      if (!lk_Gl.victims[k].can_timeout)
	{
	  fprintf (outfile, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_DEADLOCK_ABORT),
		   lk_Gl.victims[k].tran_index);
	  if ((count % 10) == 9)
	    {
	      fprintf (outfile, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_NEWLINE));
	    }
	  count++;
	}
    }
  fprintf (outfile, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_NEWLINE));
  /* print timeout transactions (deadlock victims) */
  fprintf (outfile, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_DEADLOCK_TIMEOUT_HDR));
  count = 0;
  for (k = 0; k < victim_count; k++)
    {
      if (lk_Gl.victims[k].can_timeout)
	{
	  fprintf (outfile, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_DEADLOCK_TIMEOUT),
		   lk_Gl.victims[k].tran_index);
	  if ((count % 10) == 9)
	    {
	      fprintf (outfile, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_NEWLINE));
	    }
	  count++;
	}
    }

  xlock_dump (thread_p, outfile, 0 /* is_contention */ );
}
#endif /* SERVER_MODE */

/*
 *  Private Functions Group: miscellaneous functions
 *
 *   - lk_lockinfo_compare()
 *   - lk_dump_res()
 *   - lk_consistent_res()
 *   - lk_consistent_tran_lock()
 */

#if defined(SERVER_MODE)
/*
 * lock_compare_lock_info -
 *
 * return:
 *
 *   lockinfo1(in):
 *   lockinfo2(in):
 *
 * Note:compare two OID of lockable objects.
 */
static int
lock_compare_lock_info (const void *lockinfo1, const void *lockinfo2)
{
  const OID *oid1;
  const OID *oid2;

  oid1 = &(((LK_LOCKINFO *) (lockinfo1))->oid);
  oid2 = &(((LK_LOCKINFO *) (lockinfo2))->oid);

  return oid_compare (oid1, oid2);
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_wait_msecs_to_secs -
 *
 * return: seconds
 *
 *   msecs(in): milliseconds
 */
static float
lock_wait_msecs_to_secs (int msecs)
{
  if (msecs > 0)
    {
      return (float) msecs / 1000;
    }

  return (float) msecs;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_dump_resource - Dump locks acquired on a resource
 *
 * return:
 *
 *   outfp(in): FILE stream where to dump the lock resource entry.
 *   res_ptr(in): pointer to lock resource entry
 *
 * Note:Dump contents of the lock resource entry pointed by res_ptr.
 */
static void
lock_dump_resource (THREAD_ENTRY * thread_p, FILE * outfp, LK_RES * res_ptr)
{
#define TEMP_BUFFER_SIZE  128
  LK_ENTRY *entry_ptr;
  char *classname;		/* Name of the class */
  int num_holders, num_blocked_holders, num_waiters;
  char time_val[CTIME_MAX];
  size_t time_str_len;
  OID *oid_rr = NULL;
  HEAP_SCANCACHE scan_cache;
  OID real_class_oid;
  LK_WAIT_TARGET target;
  char row_desc[LK_RES_DESC_MAX];

  memset (time_val, 0, sizeof (time_val));

  /* object identifier; a transaction self-lock has no OID (MVCCID printed in the switch below) */
  if (res_ptr->key.type != LOCK_RESOURCE_TRANSACTION)
    {
      fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_OID),
	       res_ptr->key.oid.volid, res_ptr->key.oid.pageid, res_ptr->key.oid.slotid);
    }

  /* dump object type related information */
  switch (res_ptr->key.type)
    {
    case LOCK_RESOURCE_ROOT_CLASS:
      fprintf (outfp, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_ROOT_CLASS_TYPE));
      break;
    case LOCK_RESOURCE_CLASS:
      oid_rr = oid_get_rep_read_tran_oid ();
      if (oid_rr != NULL && OID_EQ (&res_ptr->key.oid, oid_rr))
	{
	  /* This is the generic object for RR transactions */
	  fprintf (outfp, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_RR_TYPE));
	}
      else if (!OID_ISTEMP (&res_ptr->key.oid))
	{
	  if (OID_IS_VIRTUAL_CLASS_OF_DIR_OID (&res_ptr->key.oid))
	    {
	      OID_GET_REAL_CLASS_OF_DIR_OID (&res_ptr->key.oid, &real_class_oid);
	    }
	  else
	    {
	      COPY_OID (&real_class_oid, &res_ptr->key.oid);
	    }
	  /* Don't get class names for temporary class objects. */
	  if (heap_get_class_name (thread_p, &real_class_oid, &classname) != NO_ERROR || classname == NULL)
	    {
	      /* We must stop processing if an interrupt occurs */
	      if (er_errid () == ER_INTERRUPTED)
		{
		  return;
		}

	      /* Otherwise continue */
	      er_clear ();
	    }
	  else
	    {
	      fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_CLASS_TYPE),
		       classname);
	      free_and_init (classname);
	    }
	}
      break;
    case LOCK_RESOURCE_INSTANCE:
      if (!OID_ISTEMP (&res_ptr->key.class_oid))
	{
	  bool is_virtual_directory_oid;

	  /* Don't get class names for temporary class objects. */
	  if (OID_IS_VIRTUAL_CLASS_OF_DIR_OID (&res_ptr->key.class_oid))
	    {
	      is_virtual_directory_oid = true;
	      OID_GET_REAL_CLASS_OF_DIR_OID (&res_ptr->key.class_oid, &real_class_oid);
	    }
	  else
	    {
	      is_virtual_directory_oid = false;
	      COPY_OID (&real_class_oid, &res_ptr->key.class_oid);
	    }

	  if (heap_get_class_name (thread_p, &real_class_oid, &classname) != NO_ERROR || classname == NULL)
	    {
	      /* We must stop processing if an interrupt occurs */
	      if (er_errid () == ER_INTERRUPTED)
		{
		  return;
		}

	      /* Otherwise continue */
	      er_clear ();
	    }
	  else
	    {
	      fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_INSTANCE_TYPE),
		       res_ptr->key.class_oid.volid, res_ptr->key.class_oid.pageid, res_ptr->key.class_oid.slotid,
		       classname);
	      free_and_init (classname);
	    }

	  /* Dump MVCC info */
	  if (is_virtual_directory_oid == false && heap_scancache_quick_start (&scan_cache) == NO_ERROR)
	    {
	      RECDES recdes = RECDES_INITIALIZER;

	      /* only the MVCC header is read from the record (CBRD-26847) */
	      if (heap_get_visible_version
		  (thread_p, &res_ptr->key.oid, &res_ptr->key.class_oid, &recdes, &scan_cache, PEEK,
		   NULL_CHN, HEAP_RECDES_DONT_CONSUME_RAW_BYTES) == S_SUCCESS)
		{
		  MVCC_REC_HEADER mvcc_rec_header;
		  if (or_mvcc_get_header (&recdes, &mvcc_rec_header) == NO_ERROR)
		    {
		      char str_insid[128], str_delid[128];
		      if (MVCC_IS_FLAG_SET (&mvcc_rec_header, OR_MVCC_FLAG_VALID_INSID))
			{
			  sprintf (str_insid, "%llu", (unsigned long long int) MVCC_GET_INSID (&mvcc_rec_header));
			}
		      else
			{
			  strcpy (str_insid, "missing");
			}
		      if (MVCC_IS_HEADER_DELID_VALID (&mvcc_rec_header))
			{
			  sprintf (str_delid, "%llu", (unsigned long long int) MVCC_GET_DELID (&mvcc_rec_header));
			}
		      else
			{
			  strcpy (str_delid, "missing");
			}
		      fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_MVCC_INFO),
			       str_insid, str_delid);
		    }
		}
	      heap_scancache_end (thread_p, &scan_cache);
	    }
	}
      break;
    case LOCK_RESOURCE_TRANSACTION:
      fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_TRANSACTION_TYPE),
	       (unsigned long long) res_ptr->key.mvccid);
      break;
    default:
      fprintf (outfp, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_UNKNOWN_TYPE));
    }

  /* dump total modes of holders and waiters */
  fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_TOTAL_MODE),
	   lock_to_lockmode_string (res_ptr->total_holders_mode),
	   lock_to_lockmode_string (res_ptr->total_waiters_mode));

  num_holders = num_blocked_holders = 0;
  if (res_ptr->holder != NULL)
    {
      entry_ptr = res_ptr->holder;
      while (entry_ptr != NULL)
	{
	  if (entry_ptr->blocked_mode == NULL_LOCK)
	    {
	      num_holders++;
	    }
	  else
	    {
	      num_blocked_holders++;
	    }
	  entry_ptr = entry_ptr->next;
	}
    }
  num_waiters = 0;
  if (res_ptr->waiter != NULL)
    {
      entry_ptr = res_ptr->waiter;
      while (entry_ptr != NULL)
	{
	  num_waiters++;
	  entry_ptr = entry_ptr->next;
	}
    }

  fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_LOCK_COUNT), num_holders,
	   num_blocked_holders, num_waiters);

  /* dump holders */
  if (num_holders > 0)
    {
      /* dump non blocked holders */
      fprintf (outfp, "%s",
	       msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_NON_BLOCKED_HOLDER_HEAD));
      entry_ptr = res_ptr->holder;
      while (entry_ptr != NULL)
	{
	  if (entry_ptr->blocked_mode == NULL_LOCK)
	    {
	      if (res_ptr->key.type == LOCK_RESOURCE_INSTANCE)
		{
		  fprintf (outfp,
			   msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK,
					   MSGCAT_LK_RES_NON_BLOCKED_HOLDER_ENTRY), "", entry_ptr->tran_index,
			   lock_to_lockmode_string (entry_ptr->granted_mode), entry_ptr->count);
		}
	      else
		{
		  fprintf (outfp,
			   msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK,
					   MSGCAT_LK_RES_NON_BLOCKED_HOLDER_ENTRY_WITH_GRANULE), "",
			   entry_ptr->tran_index, lock_to_lockmode_string (entry_ptr->granted_mode), entry_ptr->count,
			   entry_ptr->ngranules);
		}
	    }
	  entry_ptr = entry_ptr->next;
	}
    }

  if (num_blocked_holders > 0)
    {
      /* dump blocked holders */
      fprintf (outfp, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_BLOCKED_HOLDER_HEAD));
      entry_ptr = res_ptr->holder;
      while (entry_ptr != NULL)
	{
	  if (entry_ptr->blocked_mode != NULL_LOCK)
	    {
	      time_t stime = (time_t) (entry_ptr->thrd_entry->lockwait_stime / 1000LL);
	      if (ctime_r (&stime, time_val) == NULL)
		{
		  strcpy (time_val, "???");
		}

	      time_str_len = strlen (time_val);
	      if (time_str_len > 0 && time_val[time_str_len - 1] == '\n')
		{
		  time_val[time_str_len - 1] = 0;
		}
	      if (res_ptr->key.type == LOCK_RESOURCE_INSTANCE)
		{
		  fprintf (outfp,
			   msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_BLOCKED_HOLDER_ENTRY),
			   "", entry_ptr->tran_index, lock_to_lockmode_string (entry_ptr->granted_mode),
			   entry_ptr->count, "", lock_to_lockmode_string (entry_ptr->blocked_mode), "", time_val, "",
			   lock_wait_msecs_to_secs (entry_ptr->thrd_entry->lockwait_msecs));
		}
	      else
		{
		  fprintf (outfp,
			   msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK,
					   MSGCAT_LK_RES_BLOCKED_HOLDER_ENTRY_WITH_GRANULE), "", entry_ptr->tran_index,
			   lock_to_lockmode_string (entry_ptr->granted_mode), entry_ptr->count, entry_ptr->ngranules,
			   "", lock_to_lockmode_string (entry_ptr->blocked_mode), "", time_val, "",
			   lock_wait_msecs_to_secs (entry_ptr->thrd_entry->lockwait_msecs));
		}
	    }
	  entry_ptr = entry_ptr->next;
	}
    }

  /* dump blocked waiters */
  if (res_ptr->waiter != NULL)
    {
      fprintf (outfp, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_BLOCKED_WAITER_HEAD));
      entry_ptr = res_ptr->waiter;
      while (entry_ptr != NULL)
	{
	  time_t stime = (time_t) (entry_ptr->thrd_entry->lockwait_stime / 1000LL);
	  (void) ctime_r (&stime, time_val);

	  time_str_len = strlen (time_val);
	  if (time_str_len > 0 && time_val[time_str_len - 1] == '\n')
	    {
	      time_val[time_str_len - 1] = 0;
	    }
	  fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_BLOCKED_WAITER_ENTRY),
		   "", entry_ptr->tran_index, lock_to_lockmode_string (entry_ptr->blocked_mode), "", time_val, "",
		   lock_wait_msecs_to_secs (entry_ptr->thrd_entry->lockwait_msecs));
	  if (lock_get_wait_target (entry_ptr, &target))
	    {
	      lock_describe_instance (thread_p, &target.oid, &target.class_oid, row_desc, sizeof (row_desc));
	      fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_WAIT_FOR_ROW), "",
		       row_desc, lock_to_lockmode_string (target.mode));
	    }
	  entry_ptr = entry_ptr->next;
	}
    }

  /* dump non two phase locks */
  if (res_ptr->non2pl != NULL)
    {
      fprintf (outfp, "%s",
	       msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_NON2PL_RELEASED_HEAD));
      entry_ptr = res_ptr->non2pl;
      while (entry_ptr != NULL)
	{
	  fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_RES_NON2PL_RELEASED_ENTRY),
		   "", entry_ptr->tran_index,
		   ((entry_ptr->granted_mode == INCON_NON_TWO_PHASE_LOCK) ? "INCON_NON_TWO_PHASE_LOCK"
		    : lock_to_lockmode_string (entry_ptr->granted_mode)));
	  entry_ptr = entry_ptr->next;
	}
    }
  fprintf (outfp, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_NEWLINE));

}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
static int
lock_initialize_with_config (const LK_CONFIG * config)
{
  int error_code = NO_ERROR;

  assert (config != NULL);
  lk_Gl.config = *config;

  error_code = lock_initialize_tran_lock_table ();
  if (error_code != NO_ERROR)
    {
      goto error;
    }
  error_code = lock_initialize_object_lock_structures ();
  if (error_code != NO_ERROR)
    {
      goto error;
    }
  error_code = lock_initialize_deadlock_detection ();
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  lk_Gl.no_victim_case_count = 0;

  if (lk_Gl.config.start_deadlock_detector)
    {
      lock_deadlock_detect_daemon_init ();
    }

  return error_code;

error:
  (void) lock_finalize ();
  return error_code;
}
#endif /* SERVER_MODE */

/*
 * lock_initialize - Initialize the lock manager
 *
 * return: error code
 *
 * Note:Initialize the lock manager memory structures.
 */
int
lock_initialize (void)
{
#if !defined(SERVER_MODE)
  lk_Standalone_has_xlock = false;
  return NO_ERROR;
#else /* !defined(SERVER_MODE) */
  LK_CONFIG runtime_config = lock_make_runtime_config ();
  return lock_initialize_with_config (&runtime_config);
#endif /* !defined(SERVER_MODE) */
}

/*
 * lock_expand_tran_lock_table - Grow the lock manager tables indexed by tran_index
 *
 * return: error code
 *
 *   total_indices(in): new number of transaction indices
 *
 * Note: The tables indexed by tran_index must cover every index the transaction
 *     table can hand out. They are sized from MAX_NTRAN_INDICES at startup, while
 *     logtb_expand_trantable() grows the transaction table past it during
 *     recovery; without this the lock manager reads past tran_lock_table.
 *
 *     Growing means realloc, and LK_TRAN_LOCK embeds pthread_mutex_t, so the
 *     mutexes move. That is safe only because the expanding thread is the sole
 *     user of the lock manager during recovery - client workers and most daemons
 *     do not exist yet, and the two that do self-gate while the server boots.
 *     The assert below pins the phase this rests on. lock_expand_tran_lock_slots()
 *     states the same premise where it moves the slots.
 */
int
lock_expand_tran_lock_table (int total_indices)
{
#if !defined(SERVER_MODE)
  return NO_ERROR;
#else /* !defined(SERVER_MODE) */
  INT64 max_twfg_edge_count;
  int error_code;

  if (lk_Gl.tran_lock_table == NULL || lk_Gl.TWFG_node == NULL)
    {
      /* Nothing to grow yet: logtb_expand_trantable() also runs before
       * lock_initialize(), which sizes both tables. Checked by pointer rather than
       * init_state, whose deadlock flag is raised before TWFG_node is allocated. */
      return NO_ERROR;
    }

  if (total_indices <= lk_Gl.num_tran_indices)
    {
      return NO_ERROR;
    }

  assert (log_Gl.rcv_phase != LOG_RESTARTED);

  /* Grow the wait-for graph nodes first. realloc is its only failure point, so a
   * failure there leaves the lock manager exactly as it was. */
  error_code = lock_expand_twfg_node (total_indices);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  error_code = lock_expand_tran_lock_slots (total_indices);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  /* Publish the new size only after every table has reached it. A table larger than
   * num_tran_indices is harmless; num_tran_indices larger than a table is the defect being fixed. */
  lk_Gl.num_tran_indices = total_indices;

  /* Derive max_twfg_edge_count the way lock_make_runtime_config() does, keeping its
   * invariant against mid_twfg_edge_count. 64-bit intermediate avoids overflow. */
  max_twfg_edge_count = lk_Gl.config.num_trans;
  max_twfg_edge_count *= total_indices;
  lk_Gl.config.max_twfg_edge_count = (int) MIN (max_twfg_edge_count, INT_MAX);
  if (lk_Gl.config.max_twfg_edge_count < lk_Gl.config.mid_twfg_edge_count)
    {
      lk_Gl.config.max_twfg_edge_count = lk_Gl.config.mid_twfg_edge_count + 1;
    }

  return NO_ERROR;
#endif /* !defined(SERVER_MODE) */
}

/*
 * lock_get_tran_index_capacity - Highest number of transaction indices the lock
 *                                manager tables can hold
 *
 * return: number of indices, or 0 while the tables do not exist
 *
 * Note: Used to check that the lock manager followed the transaction table after
 *     logtb_expand_trantable() grew it. Zero means the tables are not allocated
 *     yet, which is the state before lock_initialize().
 */
int
lock_get_tran_index_capacity (void)
{
#if !defined(SERVER_MODE)
  return 0;
#else /* !defined(SERVER_MODE) */
  return lk_Gl.tran_lock_table == NULL ? 0 : lk_Gl.num_tran_indices;
#endif /* !defined(SERVER_MODE) */
}

#if defined(SERVER_MODE)
/*
 * lock_finalize_tran_lock_table - Remove lock table resource
 *
 * return: nothing
 *
 * NOTE: This function deallocates memory space for transaction lock table.
 */
static void
lock_finalize_tran_lock_table (void)
{
  LK_TRAN_LOCK *tran_lock;
  int i;

  /* remove resources */
  if (lk_Gl.init_state.tran_lock_table_initialized)
    {
      for (i = 0; i < lk_Gl.init_state.tran_lock_table_initialized_count; i++)
	{
	  tran_lock = &lk_Gl.tran_lock_table[i];
	  pthread_mutex_destroy (&tran_lock->hold_mutex);
	  pthread_mutex_destroy (&tran_lock->non2pl_mutex);
	  (&tran_lock->group)->~lock_group ();
	  if (tran_lock->transient.outer_total != NULL)
	    {
	      free_and_init (tran_lock->transient.outer_total);
	    }
	  if (tran_lock->transient.overlap != NULL)
	    {
	      free_and_init (tran_lock->transient.overlap);
	    }
	  while (tran_lock->lk_entry_pool != NULL)
	    {
	      LK_ENTRY *entry = tran_lock->lk_entry_pool;
	      tran_lock->lk_entry_pool = tran_lock->lk_entry_pool->next;
	      free (entry);
	    }
	}
      free_and_init (lk_Gl.tran_lock_table);
    }
  lk_Gl.init_state.tran_lock_table_initialized = false;
  lk_Gl.init_state.tran_lock_table_initialized_count = 0;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
static void
lock_finalize_object_lock_structures (void)
{
  if (lk_Gl.init_state.object_lock_structures_initialized)
    {
      lk_Gl.m_obj_hash_table.destroy ();
      lf_freelist_destroy (&lk_Gl.obj_free_entry_list);
      lk_Gl.init_state.object_lock_structures_initialized = false;
    }
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
static void
lock_finalize_deadlock_detection (void)
{
  if (lk_Gl.victims != NULL)
    {
      free_and_init (lk_Gl.victims);
    }
  if (lk_Gl.TWFG_edge != NULL && lk_Gl.TWFG_edge != lk_Gl.TWFG_edge_storage)
    {
      free_and_init (lk_Gl.TWFG_edge);
    }
  else
    {
      lk_Gl.TWFG_edge = NULL;
    }
  if (lk_Gl.TWFG_edge_storage != NULL)
    {
      free_and_init (lk_Gl.TWFG_edge_storage);
    }
  lk_Gl.TWFG_edge = NULL;
  if (lk_Gl.TWFG_node != NULL)
    {
      free_and_init (lk_Gl.TWFG_node);
    }
  if (lk_Gl.init_state.deadlock_detection_initialized)
    {
      pthread_mutex_destroy (&lk_Gl.DL_detection_mutex);
      lk_Gl.init_state.deadlock_detection_initialized = false;
    }
}
#endif /* SERVER_MODE */

// *INDENT-OFF*
#if defined(SERVER_MODE)

//
// lock_check_timeout_expired_and_count_suspended_mapfunc - function to map over all thread entries to find timed out
//                                                          locks and suspended threads
//
// thread_ref (in)     : thread entry
// stop_mapper (out)   : ignored
// suspend_count (out) : count suspended threads
//
static void
lock_check_timeout_expired_and_count_suspended_mapfunc (THREAD_ENTRY & thread_ref, bool & stop_mapper,
                                                        size_t & suspend_count)
{
  (void) stop_mapper;  // suppress unused parameter warning

  // skip dead/free threads
  if (thread_ref.m_status == cubthread::entry::status::TS_DEAD
      || thread_ref.m_status == cubthread::entry::status::TS_FREE)
    {
      return;
    }
  if (thread_ref.lockwait == NULL)
    {
      return;
    }
  // suspended thread

  /* The transaction, for which the current thread is working, might be interrupted.
   * lock_force_timeout_expired_wait_transactions() performs not only interrupt but timeout checking.
   */
  if (!lock_force_timeout_expired_wait_transactions (&thread_ref))
    {
      // not timed out. count as suspended
      suspend_count++;
    }
}

// class deadlock_detect_task
//
//  description:
//    deadlock detect daemon task
//    It does
//      (1) to resume an interrupted lock waiter
//      (2) to resume a timedout lock waiter
//      (3) to detect and resolve a deadlock.
//    It operates (1) and (2) for every 100ms and does (3) for every PRM_ID_LK_RUN_DEADLOCK_INTERVAL.
//
void
deadlock_detect_task_execute (cubthread::entry & thread_ref)
{
  if (!BO_IS_SERVER_RESTARTED ())
    {
      // wait for boot to finish
      return;
    }

  if (lk_Gl.deadlock_and_timeout_detector == 0)
    {
      // if none of the threads were suspended then just return
      return;
    }

  /* check if the lock-wait thread exists */
  size_t lock_wait_count = 0;
  thread_get_manager ()->map_entries (lock_check_timeout_expired_and_count_suspended_mapfunc, lock_wait_count);

  if (lock_is_local_deadlock_detection_interval_up () && lock_wait_count >= 2)
    {
      lock_detect_local_deadlock (&thread_ref);
    }
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_deadlock_detect_daemon_init () - initialize deadlock detect daemon thread
 */
REGISTER_DAEMON (lock_deadlock_detect);

void
lock_deadlock_detect_daemon_init ()
{
  assert (lock_Deadlock_detect_daemon == NULL);

  cubthread::looper looper = cubthread::looper (std::chrono::milliseconds (100));
  cubthread::entry_callable_task *daemon_task = new cubthread::entry_callable_task (deadlock_detect_task_execute);

  // create deadlock detect daemon thread
  lock_Deadlock_detect_daemon = cubthread::get_manager ()->create_daemon (looper, daemon_task, "deadlock-detect");
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_deadlock_detect_daemon_destroy () - destroy deadlock detect daemon thread
 */
void
lock_deadlock_detect_daemon_destroy ()
{
  cubthread::get_manager ()->destroy_daemon (lock_Deadlock_detect_daemon);
  lock_Deadlock_detect_daemon = NULL;
}
#endif /* SERVER_MODE */

#if defined(SERVER_MODE)
/*
 * lock_deadlock_detect_daemon_get_stats - get deadlock detector daemon thread statistics into statsp
 */
void
lock_deadlock_detect_daemon_get_stats (UINT64 * statsp)
{
  if (lock_Deadlock_detect_daemon != NULL)
    {
      lock_Deadlock_detect_daemon->get_stats (statsp);
    }
}
#endif /* SERVER_MODE */
// *INDENT-ON*

/*
 * lock_finalize - Finalize the lock manager
 *
 * return: nothing
 *
 * Note:This function finalize the lock manager.
 *     Lock-manager owned structures are deallocated in reverse initialization order.
 */
void
lock_finalize (void)
{
#if !defined (SERVER_MODE)
  lk_Standalone_has_xlock = false;
#else /* !SERVER_MODE */
  if (lock_Deadlock_detect_daemon != NULL)
    {
      lock_deadlock_detect_daemon_destroy ();
    }
  lock_finalize_deadlock_detection ();
  lock_finalize_object_lock_structures ();
  lock_finalize_tran_lock_table ();
  lk_Gl.config = lock_make_default_config ();
  lk_Gl.init_state = LK_INIT_STATE
  {
  };
#endif /* !SERVER_MODE */
}

/*
 * lock_hold_object_instant - Hold object lock with instant duration
 *
 * return: one of following values
 *     LK_GRANTED
 *     LK_NOTGRANTED
 *     LK_NOTGRANTED_DUE_ERROR
 *
 *   oid(in):
 *   class_oid(in):
 *   lock(in):
 */
int
lock_hold_object_instant (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock)
{
#if !defined (SERVER_MODE)
  LK_SET_STANDALONE_XLOCK (lock);
  return LK_GRANTED;
#else /* !SERVER_MODE */
  int tran_index;
  if (oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lk_object_instant", "NULL OID pointer");
      return LK_NOTGRANTED_DUE_ERROR;
    }
  if (class_oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lk_object_instant", "NULL ClassOID pointer");
      return LK_NOTGRANTED_DUE_ERROR;
    }
  if (lock == NULL_LOCK)
    {
      return LK_GRANTED;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  return lock_internal_hold_lock_object_instant (thread_p, tran_index, oid, class_oid, lock);

#endif /* !SERVER_MODE */
}

/*
 * lock_object - Lock an object
 *
 * return: one of following values)
 *     LK_GRANTED
 *     LK_NOTGRANTED_DUE_ABORTED
 *     LK_NOTGRANTED_DUE_TIMEOUT
 *     LK_NOTGRANTED_DUE_ERROR
 *
 *   oid(in): Identifier of object(instance, class, root class) to lock
 *   class_oid(in): Identifier of the class instance of the given object
 *   lock(in): Requested lock mode
 *   cond_flag(in):
 *   mark_transient(in): count this request among the ones the statement gives up when it ends
 *   ahead_of_waiters(in): wait for an instance lock ahead of the transactions already waiting for it
 *
 */
static int
lock_object_with_flag (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock, int cond_flag,
		       bool mark_transient, bool ahead_of_waiters)
{
#if !defined (SERVER_MODE)
  LK_SET_STANDALONE_XLOCK (lock);
  return LK_GRANTED;
#else /* !SERVER_MODE */
  int tran_index;
  int wait_msecs;
  LOCK new_class_lock;
  LOCK old_class_lock;
  int granted;
  LK_ENTRY *root_class_entry = NULL;
  LK_ENTRY *class_entry = NULL, *superclass_entry = NULL;
  LK_ENTRY *inst_entry = NULL;
#if defined (EnableThreadMonitoring)
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL elapsed_time;
#endif

  if (oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lock_object", "NULL OID pointer");
      return LK_NOTGRANTED_DUE_ERROR;
    }
  if (class_oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lock_object", "NULL ClassOID pointer");
      return LK_NOTGRANTED_DUE_ERROR;
    }

  if (lock == NULL_LOCK)
    {
      return LK_GRANTED;
    }

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&start_tick);
    }
#endif

  if (thread_p->type == TT_LOADDB)
    {
      // load worker don't lock; they rely on session transaction locks
      if (class_oid != NULL && !OID_IS_ROOTOID (class_oid))
	{
	  // instance lock
	  if (lock_has_lock_on_object (class_oid, oid_Root_class_oid, BU_LOCK))
	    {
	      // no instance locking is required
	      return LK_GRANTED;
	    }
	  else
	    {
	      // should be locked
	      assert (false);
	      return LK_NOTGRANTED;
	    }
	}
      else
	{
	  // class lock
	  if (lock != SCH_S_LOCK && lock != BU_LOCK)
	    {
	      // unacceptable
	      assert (false);
	      return LK_NOTGRANTED;
	    }
	  if (!lock_has_lock_on_object (oid, class_oid, BU_LOCK))
	    {
	      assert (false);
	      return LK_NOTGRANTED;
	    }
	  return LK_GRANTED;
	}
      // should have returned
      assert (false);
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  lock_group_guard guard (lock_guard_group (tran_index), thread_p, lock_group_acquire_request (cond_flag), oid,
			  class_oid, lock);
  if (!guard.admitted ())
    {
      return guard.lock_result ();
    }
  if (cond_flag == LK_COND_LOCK)	/* conditional request */
    {
      wait_msecs = LK_FORCE_ZERO_WAIT;
    }
  else
    {
      wait_msecs = logtb_find_current_wait_msecs (thread_p);
    }

  /* check if the given oid is root class oid */
  if (OID_IS_ROOTOID (oid))
    {
      /* case 1 : resource type is LOCK_RESOURCE_ROOT_CLASS acquire a lock on the root class oid. NOTE that in case of
       * acquiring a lock on a class object, the higher lock granule of the class object must not be given. */
      granted =
	lock_internal_perform_lock_object (thread_p, tran_index, lock_create_search_key (oid, NULL), lock, wait_msecs,
					   &root_class_entry, NULL);
      goto end;
    }

  /* get the intentional lock mode to be acquired on class oid */
  if (lock <= S_LOCK)
    {
      new_class_lock = IS_LOCK;
    }
  else
    {
      new_class_lock = IX_LOCK;
    }

  /* Check if current transaction has already held the class lock. If the class lock is not held, hold the class lock,
   * now. */
  class_entry = lock_get_class_lock (thread_p, class_oid);
  old_class_lock = (class_entry) ? class_entry->granted_mode : NULL_LOCK;

  if (OID_IS_ROOTOID (class_oid))
    {
      if (old_class_lock < new_class_lock)
	{
	  granted =
	    lock_internal_perform_lock_object (thread_p, tran_index, lock_create_search_key (class_oid, NULL),
					       new_class_lock, wait_msecs, &root_class_entry, NULL);
	  if (granted != LK_GRANTED)
	    {
	      goto end;
	    }
	}
      /* case 2 : resource type is LOCK_RESOURCE_CLASS */
      /* acquire a lock on the given class object */

      /* NOTE that in case of acquiring a lock on a class object, the higher lock granule of the class object must not
       * be given. */
      granted =
	lock_internal_perform_lock_object (thread_p, tran_index, lock_create_search_key (oid, NULL), lock, wait_msecs,
					   &class_entry, root_class_entry);
      goto end;
    }
  else
    {
      if (old_class_lock < new_class_lock)
	{
	  if (class_entry != NULL && class_entry->class_entry != NULL
	      && !OID_IS_ROOTOID (&class_entry->class_entry->key_oid))
	    {
	      /* preserve class hierarchy */
	      superclass_entry = class_entry->class_entry;
	    }
	  else
	    {
	      superclass_entry = lock_get_class_lock (thread_p, oid_Root_class_oid);
	    }

	  granted =
	    lock_internal_perform_lock_object (thread_p, tran_index, lock_create_search_key (class_oid, NULL),
					       new_class_lock, wait_msecs, &class_entry, superclass_entry);
	  if (granted != LK_GRANTED)
	    {
	      goto end;
	    }
	}

      /* case 3 : resource type is LOCK_RESOURCE_INSTANCE */
      if (lock > S_LOCK)
	{
	  /* not S: compiling a statement reads its statistics under an S row lock (NET_SERVER_QST_GET_STATISTICS) */
	  lock_deferred_wake_on_row_write (thread_p);
	}
      /* a transient request needs no class lock after its statement: it is given back, or its row carries our stamp */
      if (lock_grant_row_by_class_lock (thread_p, tran_index, class_entry, old_class_lock, lock, !mark_transient))
	{			/* already granted on the class level */
	  granted = LK_GRANTED;
	  goto end;
	}
      /* acquire a lock on the given instance oid */

      /* NOTE that in case of acquiring a lock on an instance object, the class oid of the instance object must be
       * given. */
      granted =
	lock_internal_perform_lock_object (thread_p, tran_index, lock_create_search_key (oid, class_oid), lock,
					   wait_msecs, &inst_entry, class_entry, ahead_of_waiters, !mark_transient);
      /* never past count -- a request an earlier statement took is not this statement's to give back */
      if (mark_transient && granted == LK_GRANTED && inst_entry != NULL
	  && inst_entry->transient_count < inst_entry->count)
	{
	  /* a nested scope's request is X: lock_end_transient_count () relies on it */
	  assert (lk_Gl.tran_lock_table[tran_index].transient.scope <= 1 || lock == X_LOCK);
	  lock_count_transient (&lk_Gl.tran_lock_table[tran_index].transient, inst_entry);
	}
      goto end;
    }

end:
#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&elapsed_time, end_tick, start_tick);
    }
  if (MONITOR_WAITING_THREAD (elapsed_time))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_MNT_WAITING_THREAD, 3, __func__,
	      prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD), TO_MSEC (elapsed_time));
    }
#endif

  return granted;
#endif /* !SERVER_MODE */
}

/*
 * lock_object () - Lock an object
 *   return: one of following values
 *   thread_p(in): thread entry
 *   oid(in): identifier of the object
 *   class_oid(in): identifier of the class of the object
 *   lock(in): requested lock mode
 *   cond_flag(in): conditional or unconditional
 */
int
lock_object (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock, int cond_flag)
{
  return lock_object_with_flag (thread_p, oid, class_oid, lock, cond_flag, false, false);
}

/*
 * lock_object_transient () - Lock an object the caller gives up when its statement ends
 *   return: one of following values
 *   thread_p(in): thread entry
 *   oid(in): identifier of the object
 *   class_oid(in): identifier of the class of the object
 *   lock(in): requested lock mode
 *   cond_flag(in): conditional or unconditional
 *
 * Note: only the instance entry is counted, not a class lock taken on the way; a lock the transaction already
 *	held survives the release.
 */
int
lock_object_transient (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock, int cond_flag)
{
  return lock_object_with_flag (thread_p, oid, class_oid, lock, cond_flag, true, false);
}

/*
 * lock_object_ahead_of_waiters () - Wait for an object lock ahead of the transactions already waiting for it
 *   return: one of following values
 *   thread_p(in): thread entry
 *   oid(in): identifier of the object
 *   class_oid(in): identifier of the class of the object
 *   lock(in): requested lock mode
 *   transient(in): give the request up when the statement ends, as lock_object_transient () does
 *
 * Note: for a writer whose stamp is the object's last version.  A writer waiting for the object waits on that stamp
 *	once granted, so it gains nothing by going first and only closes a cycle with the caller.  When only writers
 *	hold the object as the request would queue -- a reader the caller saw may have gone and a waiter been granted
 *	since -- it is not made and LK_NOTGRANTED_HELD_BY_WRITERS is returned: the caller passes them as it would have.
 */
int
lock_object_ahead_of_waiters (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock,
			      bool transient)
{
  return lock_object_with_flag (thread_p, oid, class_oid, lock, LK_UNCOND_LOCK, transient, true);
}

/*
 * lock_transient_scope_start () - Enter a statement that may take transient row locks
 *   return: true when this is the outermost such statement
 *   thread_p(in): thread entry
 *
 * Note: each scope counts its requests on the entries it touches, and its end gives back or keeps only those; the
 *	outer scope's total waits aside meanwhile.  With no memory to set it aside, this scope and the ones inside it
 *	count nothing and their requests stay to commit.
 */
bool
lock_transient_scope_start (THREAD_ENTRY * thread_p)
{
#if !defined (SERVER_MODE)
  return true;
#else /* !SERVER_MODE */
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[LOG_FIND_THREAD_TRAN_INDEX (thread_p)];
  lock_group_guard guard (&tran_lock->group, thread_p, LK_GROUP_NEVER_REFUSED);
  int scope;
  int *grown;
  int size;

  /* a job worker would end a statement's scope at its own end, not the statement's */
  assert (thread_p == NULL || !thread_is_px_worker (thread_p));
  scope = ++tran_lock->transient.scope;
#if !defined (NDEBUG)
  if (scope <= LK_TRANSIENT_SCOPE_OPENERS)
    {
      tran_lock->transient_scope_opener[scope - 1] = (thread_p != NULL) ? thread_p : thread_get_thread_entry_info ();
    }
#endif
  if (scope == 1 || tran_lock->transient.uncounted_from != 0)
    {
      return scope == 1;
    }
  if (scope - 1 > tran_lock->transient.outer_size)
    {
      size = MAX (8, 2 * tran_lock->transient.outer_size);
      grown = (int *) realloc (tran_lock->transient.outer_total, size * sizeof (int));
      if (grown == NULL)
	{
	  tran_lock->transient.uncounted_from = scope;
	  return false;
	}
      tran_lock->transient.outer_total = grown;
      tran_lock->transient.outer_size = size;
    }
  tran_lock->transient.outer_total[scope - 2] = tran_lock->transient.total;
  tran_lock->transient.total = 0;
  return false;
#endif /* !SERVER_MODE */
}

/*
 * lock_transient_scope_is_outermost () - Whether the statement now opening is the outermost one
 *   return: true when exactly one transient scope is open -- the caller's own; false when none is
 *   thread_p(in): thread entry
 *
 * Note: asked once per scan open; see lock_transient_scope_start ().
 */
bool
lock_transient_scope_is_outermost (THREAD_ENTRY * thread_p)
{
#if !defined (SERVER_MODE)
  return true;
#else /* !SERVER_MODE */
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[LOG_FIND_THREAD_TRAN_INDEX (thread_p)];

  return tran_lock->transient.scope == 1;
#endif /* !SERVER_MODE */
}

/*
 * lock_transient_scope_end () - Leave such a statement, giving back its own transient locks or keeping them to commit
 *   return: void
 *   thread_p(in): thread entry
 *   release(in): give the counted requests back and lower the class locks escalations raised, not only forget both
 */
void
lock_transient_scope_end (THREAD_ENTRY * thread_p, bool release)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[LOG_FIND_THREAD_TRAN_INDEX (thread_p)];
  lock_group_guard guard (&tran_lock->group, thread_p, LK_GROUP_NEVER_REFUSED);
  int scope = tran_lock->transient.scope;

  assert (scope > 0);
  /* the thread that opened the scope closes it, so scopes nest as their statements do */
  assert (scope > LK_TRANSIENT_SCOPE_OPENERS
	  || tran_lock->transient_scope_opener[scope - 1]
	  == ((thread_p != NULL) ? thread_p : thread_get_thread_entry_info ()));
  if (tran_lock->transient.uncounted_from != 0 && scope >= tran_lock->transient.uncounted_from)
    {
      /* it counted nothing and set no total aside */
      if (scope == tran_lock->transient.uncounted_from)
	{
	  tran_lock->transient.uncounted_from = 0;
	}
      tran_lock->transient.scope--;
      return;
    }

  if (release)
    {
      lock_release_transient_object_locks (thread_p);
    }
  else
    {
      lock_forget_transient_object_locks (thread_p);
    }

  if (scope > 1)
    {
      /* left by entries a reclaim for a class X lock freed, whose rows that class lock covers */
      while (tran_lock->transient.overlap_count > 0
	     && tran_lock->transient.overlap[tran_lock->transient.overlap_count - 1].taker == scope)
	{
	  tran_lock->transient.overlap_count--;
	}
      tran_lock->transient.total = tran_lock->transient.outer_total[scope - 2];
      tran_lock->transient.scope--;
      lock_check_transient_marks (tran_lock, scope);
      return;
    }
  /* a transaction ended inside the scope leaves it at 0 (lock_unlock_all ()), and this is still the outermost end */
  tran_lock->transient.scope = 0;
  lock_check_transient_marks (tran_lock, 1);
  lock_end_escalated_class_lock (thread_p, release);
#endif /* !SERVER_MODE */
}

/*
 * lock_unlock_object_transient () - Give back one request that was counted transient
 *   return: void
 *   thread_p(in): thread entry
 *   oid(in): the object
 *   class_oid(in): its class
 *   lock(in): the mode that was granted
 *
 * Note: undoes an acquisition the caller just made, together with the count it added.
 */
void
lock_unlock_object_transient (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  LK_ENTRY *entry_ptr;
  LK_TRAN_LOCK *tran_lock;
  int tran_index, scope;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  lock_group_guard guard (lock_guard_group (tran_index), thread_p, LK_PENDING_UNLOCK_TRANSIENT, oid, class_oid, lock,
			  false);
  if (!guard.admitted ())
    {
      /* handed to the entrance owner, or dropped for want of memory */
      return;
    }
  tran_lock = &lk_Gl.tran_lock_table[tran_index];
  scope = lock_current_transient_scope (&tran_lock->transient);
  entry_ptr = lock_find_tran_hold_entry (thread_p, tran_index, oid, false);
  if (entry_ptr == NULL || entry_ptr->transient_scope != scope)
    {
      /* nothing was counted: a class lock already held covered the request, and what the entry holds belongs to
       * an outer or earlier statement */
      return;
    }

  assert (!OID_IS_ROOTOID (oid) && (class_oid == NULL || !OID_IS_ROOTOID (class_oid)));
  assert (entry_ptr->transient_count > 0);
  entry_ptr->transient_count--;
  if (entry_ptr->transient_count == 0)
    {
      lock_end_transient_count (&tran_lock->transient, entry_ptr, scope);
    }
  if (tran_lock->transient.total > 0)
    {
      tran_lock->transient.total--;
    }
  lock_internal_perform_unlock_object (thread_p, entry_ptr, false, false);
#endif /* !SERVER_MODE */
}

#if defined (SERVER_MODE)
/*
 * lock_current_transient_scope () - The scope a request now made counts toward; out of any scope, the outermost
 *   return: the depth, at least 1
 *   transient(in): the transaction's statement-scoped counts
 */
static int
lock_current_transient_scope (const LK_TRAN_TRANSIENT * transient)
{
  return MAX (transient->scope, 1);
}

/*
 * lock_count_transient () - Count a granted row request toward the current scope
 *   return: void
 *   transient(in/out): the transaction's statement-scoped counts
 *   entry_ptr(in/out): the row's entry, its count already raised by the request
 *
 * Note: counted, not flagged: a repeated request only raises count, and the scope end gives back exactly what was
 *	 taken.  An entry carries one scope's count, so a scope taking over an outer scope's entry sets that count aside
 *	 until it ends; with no memory for it, the request stays to commit.
 */
static void
lock_count_transient (LK_TRAN_TRANSIENT * transient, LK_ENTRY * entry_ptr)
{
  int scope = lock_current_transient_scope (transient);
  LK_TRANSIENT_OVERLAP *grown, *overlap;
  int size;

  if (transient->uncounted_from != 0 && scope >= transient->uncounted_from)
    {
      return;
    }
  if (entry_ptr->transient_scope == scope)
    {
      entry_ptr->transient_count++;
      transient->total++;
      return;
    }

  /* scopes end inner first, so no entry keeps the count of one that ended */
  assert (entry_ptr->transient_scope < scope);
  if (entry_ptr->transient_scope > 0 && entry_ptr->transient_scope < scope)
    {
      if (transient->overlap_count == transient->overlap_size)
	{
	  size = MAX (8, 2 * transient->overlap_size);
	  grown = (LK_TRANSIENT_OVERLAP *) realloc (transient->overlap, size * sizeof (LK_TRANSIENT_OVERLAP));
	  if (grown == NULL)
	    {
	      return;
	    }
	  transient->overlap = grown;
	  transient->overlap_size = size;
	}
      overlap = &transient->overlap[transient->overlap_count++];
      overlap->oid = entry_ptr->res_head->key.oid;
      overlap->scope = entry_ptr->transient_scope;
      overlap->count = entry_ptr->transient_count;
      overlap->taker = scope;
    }
  if (entry_ptr->count > 1)
    {
      /* an entry held before this request: the scope-end walk starts at the head */
      lock_move_to_head_of_tran_hold_list (entry_ptr);
    }
  entry_ptr->transient_scope = scope;
  entry_ptr->transient_count = 1;
  transient->total++;
}

/*
 * lock_end_transient_count () - The current scope counts nothing more on an entry: drop its mark, and put back the
 *				 outer scope's count it set aside if it took the entry over
 *   return: void
 *   transient(in/out): the transaction's statement-scoped counts
 *   entry_ptr(in/out): the entry, still holding the scope's requests
 *   scope(in): the current scope
 *
 * Note: matched by OID.  Such an entry holds the outer requests and this scope's X one, so only a reclaim for a class
 *	 X lock can free it, and that class lock grants any later request on the row without an entry.
 */
static void
lock_end_transient_count (LK_TRAN_TRANSIENT * transient, LK_ENTRY * entry_ptr, int scope)
{
  LK_TRANSIENT_OVERLAP *overlap = transient->overlap;
  int i, last = transient->overlap_count - 1;

  entry_ptr->transient_count = 0;
  entry_ptr->transient_scope = 0;
  /* only this scope's records, on top: a scope that took nothing over stops at once */
  for (i = last; i >= 0 && overlap[i].taker == scope; i--)
    {
      if (OID_EQ (&overlap[i].oid, &entry_ptr->res_head->key.oid))
	{
	  entry_ptr->transient_scope = overlap[i].scope;
	  entry_ptr->transient_count = overlap[i].count;
	  overlap[i] = overlap[last];
	  transient->overlap_count--;
	  return;
	}
    }
}

/*
 * lock_check_transient_marks () - Debug check after a scope ends: no entry keeps a count of it or of a scope inside it,
 *				   and the scope returned to counts no more than its total
 *   return: void
 *   tran_lock(in): the transaction's lock list
 *   ended(in): the depth that ended
 *
 * Note: walks the whole hold list, which the scope-end walks avoid; a mark they leave would give back requests later
 *	 that its scope did not take.
 */
static void
lock_check_transient_marks (const LK_TRAN_LOCK * tran_lock, int ended)
{
#if !defined (NDEBUG)
  const LK_ENTRY *entry_ptr;
  int scope = lock_current_transient_scope (&tran_lock->transient);
  int sum = 0;

  assert (tran_lock->transient.overlap_count == 0
	  || tran_lock->transient.overlap[tran_lock->transient.overlap_count - 1].taker < ended);
  for (entry_ptr = tran_lock->inst_hold_list; entry_ptr != NULL; entry_ptr = entry_ptr->tran_next)
    {
      assert (entry_ptr->transient_scope < ended);
      if (entry_ptr->transient_scope == scope)
	{
	  sum += entry_ptr->transient_count;
	}
    }
  assert (sum <= tran_lock->transient.total);
#endif /* !NDEBUG */
}

/*
 * lock_release_transient_object_locks () - Give up the instance lock requests the current scope counted
 *   return: void
 *   thread_p(in): thread entry
 *
 * Note: walks the hold list instead of looking each object up.  A counted entry was inserted at the head or moved
 *	there when counted, so the walk ends once the scope's total is met: it costs the entries this scope touched,
 *	not all the transaction holds.  No hold_mutex: no other thread of the transaction is in the lock manager.
 */
static void
lock_release_transient_object_locks (THREAD_ENTRY * thread_p)
{
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *entry_ptr, *next_ptr;
  int tran_index, i, n, left, scope;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tran_lock = &lk_Gl.tran_lock_table[tran_index];
  scope = lock_current_transient_scope (&tran_lock->transient);
  assert (lk_Gl.tran_lock_table[tran_index].group.is_alone (thread_p));

  /* no request of ours is queued but not asleep (lock_ask_row_handoff ()): its grant would add to the hold list this
   * walks without hold_mutex */
  assert (tran_lock->deferred_wake.asked_row () == 0);

  left = tran_lock->transient.total;
  for (entry_ptr = tran_lock->inst_hold_list; entry_ptr != NULL && left > 0; entry_ptr = next_ptr)
    {
      /* the entry may be gone once its last request is given back, so take the link first */
      next_ptr = entry_ptr->tran_next;

      n = entry_ptr->transient_count;
      if (n > 0 && entry_ptr->transient_scope == scope)
	{
	  left -= n;
	  /* each counted request raised count; outrunning it would free the entry under the releases still to come */
	  assert (n <= entry_ptr->count);
	  n = MIN (n, entry_ptr->count);
	  lock_end_transient_count (&tran_lock->transient, entry_ptr, scope);
	  for (i = 0; i < n; i++)
	    {
	      /* give back exactly what this scope took; a request it did not take stays */
	      lock_internal_perform_unlock_object (thread_p, entry_ptr, false, false);
	    }
	}
    }

  /* an entry the escalation reclaimed took its count with it, so the total can only be high */
  tran_lock->transient.total = 0;
}

/*
 * lock_forget_transient_object_locks () - Drop the current scope's transient counts without releasing anything
 *   return: void
 *   thread_p(in): thread entry
 *
 * Note: for a scope whose locks stay to commit (an increment that stays with the transaction, or its transaction is
 *	being aborted): its counts must go, or the next scope to release would give back requests it never took.
 */
static void
lock_forget_transient_object_locks (THREAD_ENTRY * thread_p)
{
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *entry_ptr;
  int tran_index, left, scope;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tran_lock = &lk_Gl.tran_lock_table[tran_index];
  scope = lock_current_transient_scope (&tran_lock->transient);
  assert (lk_Gl.tran_lock_table[tran_index].group.is_alone (thread_p));

  left = tran_lock->transient.total;
  for (entry_ptr = tran_lock->inst_hold_list; entry_ptr != NULL && left > 0; entry_ptr = entry_ptr->tran_next)
    {
      if (entry_ptr->transient_scope == scope)
	{
	  left -= entry_ptr->transient_count;
	  lock_end_transient_count (&tran_lock->transient, entry_ptr, scope);
	}
    }
  tran_lock->transient.total = 0;
}
#endif /* SERVER_MODE */


/*
 * lock_transaction_mvccid - Acquire a transaction self-lock keyed by an MVCCID
 *
 * return: one of following values)
 *     LK_GRANTED
 *     LK_NOTGRANTED_DUE_ABORTED
 *     LK_NOTGRANTED_DUE_TIMEOUT
 *     LK_NOTGRANTED_DUE_ERROR
 *
 *   mvccid(in): the MVCCID identifying the transaction to lock on (the inserter's MVCCID)
 *   lock(in): X_LOCK, the transaction's own self-lock; a waiter uses lock_wait_transaction_mvccid ()
 *   cond_flag(in): LK_COND_LOCK / LK_UNCOND_LOCK
 *
 * NOTE: released at end-of-transaction; re-locking the same MVCCID is idempotent (one entry per tran).
 */
int
lock_transaction_mvccid (THREAD_ENTRY * thread_p, MVCCID mvccid, LOCK lock, int cond_flag)
{
#if !defined (SERVER_MODE)
  return LK_GRANTED;
#else /* !SERVER_MODE */
  /* an S request is a wait: it reads the wake generation lock_wait_transaction_mvccid () sets */
  assert (lock != S_LOCK);
  LK_RES_KEY mvccid_key = lock_create_mvccid_search_key (mvccid);
  lock_group_guard guard (lock_guard_group (LOG_FIND_THREAD_TRAN_INDEX (thread_p)), thread_p,
			  lock_group_acquire_request (cond_flag), &mvccid_key);
  if (!guard.admitted ())
    {
      return guard.lock_result ();
    }
  return lock_transaction_mvccid_with_wait (thread_p, mvccid, lock,
					    (cond_flag == LK_COND_LOCK) ? LK_FORCE_ZERO_WAIT
					    : logtb_find_current_wait_msecs (thread_p));
#endif /* !SERVER_MODE */
}

#if defined (SERVER_MODE)
/* lock_transaction_mvccid () with the lock timeout given (LK_FORCE_ZERO_WAIT for a conditional request) */
static int
lock_transaction_mvccid_with_wait (THREAD_ENTRY * thread_p, MVCCID mvccid, LOCK lock, int wait_msecs)
{
  LK_ENTRY *tran_entry = NULL;

  /* callers pre-filter via logtb_get_current_mvccid / logtb_is_active_other_mvccid, so a non-normal
   * MVCCID is not an expected input; the early return below is a safe no-op fallback. */
  assert (MVCCID_IS_NORMAL (mvccid));
  if (!MVCCID_IS_NORMAL (mvccid))
    {
      /* special MVCCIDs (NULL/ALL_VISIBLE) have no inserter to serialize on; grant is a no-op */
      return LK_GRANTED;
    }

  if (lock == NULL_LOCK)
    {
      return LK_GRANTED;
    }

  /* A TRANSACTION-typed key (keyed by the inserter's MVCCID) never aliases a real class/instance. */
  return lock_internal_perform_lock_object (thread_p, LOG_FIND_THREAD_TRAN_INDEX (thread_p),
					    lock_create_mvccid_search_key (mvccid), lock, wait_msecs, &tran_entry,
					    NULL);
}
#endif /* SERVER_MODE */

/*
 * lock_unlock_transaction_mvccid - Release a transaction self-lock acquired with
 *                                  lock_transaction_mvccid
 *
 * return: nothing
 *
 *   mvccid(in): the MVCCID used to acquire the lock
 *   lock(in): the lock mode that was acquired (unused except for tracing symmetry)
 *
 * NOTE: force-releases the lock regardless of isolation level.
 */
void
lock_unlock_transaction_mvccid (THREAD_ENTRY * thread_p, MVCCID mvccid, LOCK lock)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  int tran_index;
  LK_RES_KEY search_key;
  LK_RES *res_ptr;
  LK_ENTRY *entry_ptr;

  if (!MVCCID_IS_NORMAL (mvccid))
    {
      return;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  /* Build the TRANSACTION-typed search key directly from the MVCCID (full 64-bit, no OID packing). */
  search_key = lock_create_mvccid_search_key (mvccid);
  lock_group_guard guard (lock_guard_group (tran_index), thread_p, LK_GROUP_NEVER_REFUSED, &search_key);

  res_ptr = lk_Gl.m_obj_hash_table.find (thread_p, search_key);
  if (res_ptr == NULL)
    {
      /* not found -- nothing to release */
      return;
    }
  /* find() leaves the resource mutex locked. */
  assert (res_ptr->key.type == LOCK_RESOURCE_TRANSACTION && res_ptr->key.mvccid == mvccid);

  entry_ptr = res_ptr->holder;
  for (; entry_ptr != NULL; entry_ptr = entry_ptr->next)
    {
      if (entry_ptr->tran_index == tran_index)
	{
	  break;
	}
    }

  pthread_mutex_unlock (&res_ptr->res_mutex);

  if (entry_ptr != NULL)
    {
      /* Full release, not decrement: the inserter re-takes this same self-lock once per row, so count can be
       * > 1; a decrement would leave it held and keep unique/FK S_LOCK waiters blocked until end-of-transaction. */
      lock_internal_perform_unlock_object (thread_p, entry_ptr, true, true);
    }
#endif /* !SERVER_MODE */
}

/*
 * lock_is_transaction_mvccid_held - Does another transaction still hold the self-lock keyed by mvccid?
 *
 * return: true while another transaction holds the X self-lock keyed by mvccid
 *
 *   mvccid(in): the MVCCID that stamped a row
 *
 * Note: requests no lock and allocates nothing; it reads the holders under the resource mutex. The current
 *	 transaction's own self-lock does not count: after COMMIT WORK RETAIN LOCK it can still hold the self-lock of
 *	 an MVCCID it committed.
 */
bool
lock_is_transaction_mvccid_held (THREAD_ENTRY * thread_p, MVCCID mvccid)
{
#if !defined (SERVER_MODE)
  return false;
#else /* !SERVER_MODE */
  int tran_index;
  LK_RES_KEY search_key;
  LK_RES *res_ptr;
  LK_ENTRY *entry_ptr;

  if (!MVCCID_IS_NORMAL (mvccid))
    {
      return false;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  search_key = lock_create_mvccid_search_key (mvccid);

  res_ptr = lk_Gl.m_obj_hash_table.find (thread_p, search_key);
  if (res_ptr == NULL)
    {
      return false;
    }
  /* find() leaves the resource mutex locked. */
  assert (res_ptr->key.type == LOCK_RESOURCE_TRANSACTION && res_ptr->key.mvccid == mvccid);

  for (entry_ptr = res_ptr->holder; entry_ptr != NULL; entry_ptr = entry_ptr->next)
    {
      if (entry_ptr->tran_index != tran_index && entry_ptr->granted_mode == X_LOCK)
	{
	  break;
	}
    }

  pthread_mutex_unlock (&res_ptr->res_mutex);
  return entry_ptr != NULL;
#endif /* !SERVER_MODE */
}

/*
 * lock_has_lock_on_transaction_mvccid - Does the current transaction hold its MVCCID self-lock?
 *
 * return: 1 if the current transaction holds a lock >= `lock` on the transaction self-lock keyed by
 *	   `mvccid`, 0 otherwise.
 *
 *   mvccid(in): the inserter's (own) MVCCID
 *   lock(in): the lock mode to check for (typically X_LOCK)
 *
 * Note: mirrors lock_has_lock_on_object for the LOCK_RESOURCE_TRANSACTION key. Used by the unique-index
 *	 insert lock check: appended rows take no per-row X-lock, so the inserter's self-lock is what
 *	 guarantees serialization against unique/FK checkers.
 */
int
lock_has_lock_on_transaction_mvccid (THREAD_ENTRY * thread_p, MVCCID mvccid, LOCK lock)
{
#if !defined (SERVER_MODE)
  return 1;
#else /* !SERVER_MODE */
  int tran_index;
  LK_RES_KEY search_key;
  LK_RES *res_ptr;
  LK_ENTRY *entry_ptr;
  LOCK granted_lock_mode = NULL_LOCK;

  if (!MVCCID_IS_NORMAL (mvccid))
    {
      return 0;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  search_key = lock_create_mvccid_search_key (mvccid);

  res_ptr = lk_Gl.m_obj_hash_table.find (thread_p, search_key);
  if (res_ptr == NULL)
    {
      /* not found -- not held */
      return 0;
    }
  /* find() leaves the resource mutex locked. */
  assert (res_ptr->key.type == LOCK_RESOURCE_TRANSACTION && res_ptr->key.mvccid == mvccid);

  entry_ptr = res_ptr->holder;
  for (; entry_ptr != NULL; entry_ptr = entry_ptr->next)
    {
      if (entry_ptr->tran_index == tran_index)
	{
	  granted_lock_mode = entry_ptr->granted_mode;
	  break;
	}
    }

  pthread_mutex_unlock (&res_ptr->res_mutex);

  return (lock_conv (lock, granted_lock_mode) == granted_lock_mode) ? 1 : 0;
#endif /* !SERVER_MODE */
}

/*
 * lock_get_tran_wake_generation - the count of wakes sent to self-lock waiters so far
 *
 * Note: a waiter reads it where no undo can yet have removed the stamp it will wait on -- under the latch it saw the
 *	 stamp with, or before it reads the stamp -- and passes it with the owner (LK_STAMP_SEEN) to
 *	 lock_wait_transaction_mvccid (). A wake cannot reach a waiter that has not joined the waiters yet; its bump
 *	 sends that waiter back to read.
 */
UINT64
lock_get_tran_wake_generation (void)
{
#if !defined (SERVER_MODE)
  return 0;
#else /* !SERVER_MODE */
  return lk_Gl.tran_wake_generation.load ();
#endif /* !SERVER_MODE */
}

#if defined (SERVER_MODE)
static INT64
lock_monotonic_msecs (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/*
 * lock_recheck_wait_left - the lock timeout left for a wait on mvccid's owner: the waits a recheck cut short in this
 *			    request, by this transaction with this timeout, count toward it (*waited_msecs)
 */
static int
lock_recheck_wait_left (const THREAD_ENTRY * thread_p, MVCCID mvccid, int trid, int wait_msecs, INT64 * waited_msecs)
{
  const lk_thread_deferred_wake::recheck_record & rec = thread_p->deferred_wake.request.recheck;

  *waited_msecs = 0;
  if (wait_msecs > 0 && rec.mvccid == mvccid && rec.trid == trid && rec.wait_msecs == wait_msecs)
    {
      *waited_msecs = rec.waited_msecs;
    }
  return (*waited_msecs > 0) ? (int) MAX (wait_msecs - *waited_msecs, 0) : wait_msecs;
}

/*
 * lock_recheck_add_waited - a wait on mvccid's owner since start_msecs is over: with waited_msecs before it, that is
 *			     how long this request has waited on the owner, for lock_recheck_wait_left ()
 */
static void
lock_recheck_add_waited (THREAD_ENTRY * thread_p, MVCCID mvccid, int trid, int wait_msecs, INT64 waited_msecs,
			 INT64 start_msecs)
{
  lk_thread_deferred_wake::recheck_record & rec = thread_p->deferred_wake.request.recheck;

  rec.mvccid = mvccid;
  rec.trid = trid;
  rec.wait_msecs = wait_msecs;
  rec.waited_msecs = waited_msecs + lock_monotonic_msecs () - start_msecs;
}
#endif /* SERVER_MODE */

/*
 * lock_wait_transaction_mvccid_loop - Wait until the transaction mvccid names ends, or until what the caller saw may
 *				       be gone
 *
 * return: LK_GRANTED once it ended; LK_NOTGRANTED_DUE_RECHECK to read again; another LK_NOTGRANTED_* on failure,
 *	   with held->lost set when the row was handed to the owner and not had back
 *
 *   seen(in): the owner the caller's stamp named, and the wake generation read with that stamp
 *   held(in/out): the row the caller holds X while it waits, or NULL
 *
 * Note: while the owner's wake is deferred, a recheck waits again, and an owner that comes back to the held row is
 *	 handed it (lock_hand_row_to_owner ()). Waits on one owner in one request share one lock timeout, or an owner
 *	 rolling back again and again would keep the waiter from ever timing out.
 */
#if defined (SERVER_MODE)
static int
lock_wait_transaction_mvccid_loop (THREAD_ENTRY * thread_p, MVCCID mvccid, UINT64 wake_gen, LK_HELD_ROW * held)
{
  LOG_TDES *tdes;
  const OID *held_row = (held != NULL) ? held->oid : NULL;
  UINT64 packed_held = (held_row != NULL) ? lock_pack_row_oid (held_row) : 0;
  INT64 start_msecs, waited_msecs;
  int trid, wait_msecs, wait_left, granted;
  LK_RECHECK_DECISION decision;
  LK_HAND_RESULT hand;
  int owner_tran_index = NULL_TRAN_INDEX;

  tdes = LOG_FIND_CURRENT_TDES (thread_p);
  trid = (tdes != NULL) ? tdes->trid : NULL_TRANID;
  wait_msecs = logtb_find_current_wait_msecs (thread_p);
  do
    {
      wait_left = lock_recheck_wait_left (thread_p, mvccid, trid, wait_msecs, &waited_msecs);
      thread_p->deferred_wake.request.recheck.mvccid = MVCCID_NULL;

      start_msecs = lock_monotonic_msecs ();
      thread_p->deferred_wake.wake_gen = wake_gen;
      __atomic_store_n (&thread_p->deferred_wake.held_row, packed_held, __ATOMIC_RELAXED);
      granted = lock_transaction_mvccid_with_wait (thread_p, mvccid, S_LOCK, wait_left);
      __atomic_store_n (&thread_p->deferred_wake.held_row, (UINT64) 0, __ATOMIC_RELAXED);
      if (granted != LK_NOTGRANTED_DUE_RECHECK)
	{
	  return granted;
	}
      lock_recheck_add_waited (thread_p, mvccid, trid, wait_msecs, waited_msecs, start_msecs);

      decision = lock_recheck_decide (thread_p, mvccid, held_row, &wake_gen, &owner_tran_index);
      if (decision == LK_RECHECK_HAND)
	{
	  hand =
	    lock_hand_row_to_owner (thread_p, held->oid, held->class_oid, owner_tran_index, mvccid, held->transient);
	  if (hand == LK_HANDED_LOST)
	    {
	      held->lost = true;
	      return LK_NOTGRANTED_DUE_ERROR;
	    }
	  /* the owner no longer asks for the row: wait again while its wake is deferred */
	  decision = (hand == LK_NOT_HANDED_STALE)
	    ? lock_recheck_decide (thread_p, mvccid, NULL, &wake_gen, &owner_tran_index) : LK_RECHECK_READ;
	}
    }
  while (decision == LK_RECHECK_REWAIT);

  return LK_NOTGRANTED_DUE_RECHECK;
}
#endif /* SERVER_MODE */

/*
 * lock_wait_transaction_mvccid - Wait until the transaction a stamp named ends, or until what the caller saw may be
 *				  gone; lock_wait_transaction_mvccid_loop () with the row the wait is about noted for the
 *				  lock wait diagnostics
 *
 *   seen(in): the owner the caller's stamp named, the wake generation read with that stamp, and the row it was on
 *   held(in/out): the row the caller holds X while it waits, or NULL
 *
 * Note: the timeout message, the event log, lockdb and tranlist read the row while the wait lasts
 *	 (lock_get_wait_target ()).
 */
int
lock_wait_transaction_mvccid (THREAD_ENTRY * thread_p, const LK_STAMP_SEEN * seen, LK_HELD_ROW * held)
{
#if !defined (SERVER_MODE)
  return LK_GRANTED;
#else /* !SERVER_MODE */
  int tran_index, granted;

  /* logtb_wait_for_tran_end_on_row (), the only caller, resolves a NULL one */
  assert (thread_p != NULL);

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  lock_group_guard guard (lock_guard_group (tran_index), thread_p, LK_GROUP_ACQUIRE);
  if (!guard.admitted ())
    {
      return guard.lock_result ();
    }
  lock_set_wait_target (tran_index, seen->owner, &seen->target);
  granted = lock_wait_transaction_mvccid_loop (thread_p, seen->owner, seen->wake_gen, held);
  lock_set_wait_target (tran_index, MVCCID_NULL, NULL);
  return granted;
#endif /* !SERVER_MODE */
}

#if defined (SERVER_MODE)
/*
 * lock_find_self_lock_owner - the transaction that holds the self-lock of mvccid X, or NULL_TRAN_INDEX
 *
 * Note: takes and releases the self-lock's resource mutex; call holding no other resource mutex.
 */
static int
lock_find_self_lock_owner (THREAD_ENTRY * thread_p, MVCCID mvccid)
{
  LK_RES_KEY search_key = lock_create_mvccid_search_key (mvccid);
  LK_RES *res_ptr;
  LK_ENTRY *entry_ptr;
  int owner = NULL_TRAN_INDEX;

  res_ptr = lk_Gl.m_obj_hash_table.find (thread_p, search_key);
  if (res_ptr == NULL)
    {
      return NULL_TRAN_INDEX;
    }
  for (entry_ptr = res_ptr->holder; entry_ptr != NULL; entry_ptr = entry_ptr->next)
    {
      if (entry_ptr->granted_mode == X_LOCK)
	{
	  owner = entry_ptr->tran_index;
	  break;
	}
    }
  pthread_mutex_unlock (&res_ptr->res_mutex);
  return owner;
}

/*
 * lock_recheck_decide - a self-lock wait came back to read again: LK_RECHECK_READ, LK_RECHECK_REWAIT while the
 *			 owner's wake is deferred (with *wake_gen), or LK_RECHECK_HAND when it asks for held_row
 *
 * Note: the generation is read before the owner's asked row and epoch; a wake writes those before its bump.
 */
static LK_RECHECK_DECISION
lock_recheck_decide (THREAD_ENTRY * thread_p, MVCCID mvccid, const OID * held_row, UINT64 * wake_gen,
		     int *owner_tran_index)
{
  UINT64 gen, packed_held, asked_row, epoch;
  LOG_TDES *tdes;
  int owner;

  gen = lk_Gl.tran_wake_generation.load ();

  owner = lock_find_self_lock_owner (thread_p, mvccid);
  tdes = (owner != NULL_TRAN_INDEX) ? LOG_FIND_TDES (owner) : NULL;
  if (tdes == NULL || tdes->mvccinfo.id != mvccid)
    {
      return LK_RECHECK_READ;
    }
  asked_row = lk_Gl.tran_lock_table[owner].deferred_wake.asked_row ();
  epoch = lk_Gl.tran_lock_table[owner].deferred_wake.due_epoch ();

  packed_held = (held_row != NULL) ? lock_pack_row_oid (held_row) : 0;
  if (packed_held != 0 && asked_row == packed_held)
    {
      *owner_tran_index = owner;
      return LK_RECHECK_HAND;
    }
  if (epoch != 0)
    {
      *wake_gen = gen;
      return LK_RECHECK_REWAIT;
    }
  return LK_RECHECK_READ;
}
#endif /* SERVER_MODE */

/*
 * lock_reset_request_state - a request starts or ends: its waits do not go on with an earlier request's, and no
 *			      deferred wake is due at its end yet
 */
void
lock_reset_request_state (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  lock_group_check_sections_closed ();
  thread_p->deferred_wake.request.recheck = lk_thread_deferred_wake::recheck_record ();
  /* a pool thread may hand its epoch to this one at any time (lock_end_parallel_task ()) */
  __atomic_store_n (&thread_p->deferred_wake.request.epoch_seen, (UINT64) 0, __ATOMIC_RELAXED);
#endif /* SERVER_MODE */
}

/*
 * lock_deferred_wake_mark - an undo of ours is done: the waiters on our self-lock are woken at the end of our next
 *			      request that writes a row
 */
void
lock_deferred_wake_mark (THREAD_ENTRY * thread_p, int tran_index)
{
#if defined (SERVER_MODE)
  LOG_TDES *tdes = LOG_FIND_TDES (tran_index);
  lock_group_guard guard (lock_guard_group (tran_index), thread_p, LK_GROUP_NEVER_REFUSED);

  if (tdes == NULL || !MVCCID_IS_NORMAL (tdes->mvccinfo.id))
    {
      return;
    }
  lk_Gl.tran_lock_table[tran_index].deferred_wake.mark ();
#endif /* SERVER_MODE */
}

/*
 * lock_deferred_wake_clear - the transaction ends, also by COMMIT WORK RETAIN LOCK: no deferred wake is due
 */
void
lock_deferred_wake_clear (THREAD_ENTRY * thread_p, int tran_index)
{
#if defined (SERVER_MODE)
  assert (!lk_Gl.tran_lock_table[tran_index].group.in_section ());
  lk_Gl.tran_lock_table[tran_index].deferred_wake.clear ();
#endif /* SERVER_MODE */
}

/*
 * lock_deferred_wake_on_row_write - the request writes a row (asks for a row write lock, or inserts): the wake due
 *				      now goes out at its end
 */
void
lock_deferred_wake_on_row_write (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  LOG_TDES *tdes;
  UINT64 due, none = 0;

  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  /* a pool thread may hand its epoch to this one at any time (lock_end_parallel_task ()) */
  if (__atomic_load_n (&thread_p->deferred_wake.request.epoch_seen, __ATOMIC_RELAXED) != 0)
    {
      return;
    }
  tdes = LOG_FIND_TDES (LOG_FIND_THREAD_TRAN_INDEX (thread_p));
  if (tdes == NULL)
    {
      return;
    }
  due = lk_Gl.tran_lock_table[tdes->tran_index].deferred_wake.due_epoch ();
  UNIT_TEST_STEP ("reqend.write.read");
  /* none due: the CAS would only fence every row write */
  if (due != 0)
    {
      (void) __atomic_compare_exchange_n (&thread_p->deferred_wake.request.epoch_seen, &none, due, false,
					  __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
    }
#endif /* SERVER_MODE */
}

/*
 * lock_deferred_wake_on_request_end - send the wake that was due at a row write of the request
 *
 * Note: the reply is already sent, so the next request of the transaction may be running: only the epoch seen is
 *	 cleared, never a newer undo's.
 */
void
lock_deferred_wake_on_request_end (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  UINT64 epoch = __atomic_exchange_n (&thread_p->deferred_wake.request.epoch_seen, (UINT64) 0, __ATOMIC_SEQ_CST);
  LOG_TDES *tdes;

  UNIT_TEST_STEP ("reqend.end.exchanged");
  if (epoch == 0)
    {
      UNIT_TEST_STEP ("reqend.end.sent");
      return;
    }
  tdes = LOG_FIND_TDES (LOG_FIND_THREAD_TRAN_INDEX (thread_p));
  if (tdes != NULL)
    {
      (void) lock_deferred_wake_send (thread_p, tdes->tran_index, tdes->mvccinfo.id, epoch);
    }
  UNIT_TEST_STEP ("reqend.end.sent");
#endif /* SERVER_MODE */
}

#if defined (SERVER_MODE)
/* by nesting depth, what the requests below the running one have seen and waited (lock_nested_request_begin ()) */
// *INDENT-OFF*
static thread_local std::vector<lk_thread_deferred_wake::request_state> lk_outer_request_states;
// *INDENT-ON*
#endif /* SERVER_MODE */

/*
 * lock_nested_request_begin - a request starts on a thread that is inside another one (the request of a callback,
 *			       on a session thread): a request off the wire has a thread of its own, so this one
 *			       starts with nothing seen and nothing waited, and the request below keeps its own aside
 */
void
lock_nested_request_begin (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  lk_thread_deferred_wake::request_state outer;

  outer.recheck = thread_p->deferred_wake.request.recheck;
  /* a pool thread may hand its epoch to this one at any time (lock_end_parallel_task ()) */
  outer.epoch_seen = __atomic_exchange_n (&thread_p->deferred_wake.request.epoch_seen, (UINT64) 0, __ATOMIC_SEQ_CST);
  thread_p->deferred_wake.request.recheck = lk_thread_deferred_wake::recheck_record ();
  lk_outer_request_states.push_back (outer);
#endif /* SERVER_MODE */
}

/*
 * lock_nested_request_end - the request lock_nested_request_begin () started ends: the wake due at a row write of it
 *			     goes out, and the request below has back what it had seen and waited
 *
 * Note: an epoch a pool thread handed over meanwhile gives way to the one the request below had seen, as its hand-off
 *	 to a thread that has seen one does.
 */
void
lock_nested_request_end (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  assert (!lk_outer_request_states.empty ());
  const lk_thread_deferred_wake::request_state outer = lk_outer_request_states.back ();

  lk_outer_request_states.pop_back ();
  lock_deferred_wake_on_request_end (thread_p);
  thread_p->deferred_wake.request.recheck = outer.recheck;
  if (outer.epoch_seen != 0)
    {
      __atomic_store_n (&thread_p->deferred_wake.request.epoch_seen, outer.epoch_seen, __ATOMIC_SEQ_CST);
    }
#endif /* SERVER_MODE */
}

/*
 * lock_end_parallel_task - a parallel task ends. Its pool thread ends no request, so what a request's end does is done
 *			    here: the wake due at a row write of the task goes out at the end of the request of the
 *			    thread that reserved the pool, and the task's waits do not count toward the next task's
 *
 *   reserver_p(in): the thread that reserved the pool; it waits for this task to retire
 */
void
lock_end_parallel_task (THREAD_ENTRY * thread_p, THREAD_ENTRY * reserver_p)
{
#if defined (SERVER_MODE)
  UINT64 epoch, none = 0;

  if (reserver_p == thread_p)
    {
      return;
    }
  lock_group_check_sections_closed ();
  thread_p->deferred_wake.request.recheck = lk_thread_deferred_wake::recheck_record ();
  /* no one else writes this thread's epoch now: the tasks of a pool it reserved have retired */
  if (__atomic_load_n (&thread_p->deferred_wake.request.epoch_seen, __ATOMIC_RELAXED) == 0)
    {
      return;
    }
  epoch = __atomic_exchange_n (&thread_p->deferred_wake.request.epoch_seen, (UINT64) 0, __ATOMIC_SEQ_CST);
  UNIT_TEST_STEP ("reqend.task.exchanged");
  /* an epoch the reserver already saw stays: a request keeps the first it sees */
  (void) __atomic_compare_exchange_n (&reserver_p->deferred_wake.request.epoch_seen, &none, epoch, false,
				      __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
#endif /* SERVER_MODE */
}

#if defined (SERVER_MODE) && defined (CUBRID_UNIT_TEST_ENABLED)
/* a unit test's thread is the deadlock detector that picked the waiting transaction as its victim */
bool
bridge_lock_wakeup_deadlock_victim_aborted (int tran_index)
{
  return lock_wakeup_deadlock_victim_aborted (tran_index);
}

/* a unit test reads a transaction's due epoch and the last one it marked */
void
bridge_lock_deferred_wake_epochs (int tran_index, UINT64 * due, UINT64 * last)
{
  *due = lk_Gl.tran_lock_table[tran_index].deferred_wake.due_epoch ();
  *last = lk_Gl.tran_lock_table[tran_index].deferred_wake.bridge_last_epoch ();
}

/* a unit test's thread comes back from a self-lock wait for a recheck: its request holds the time it waited */
void
bridge_lock_recheck_add_waited (THREAD_ENTRY * thread_p, MVCCID mvccid)
{
  lock_recheck_add_waited (thread_p, mvccid, LOG_FIND_CURRENT_TDES (thread_p)->trid, 1000, 0, lock_monotonic_msecs ());
}

/* a path test tells two classes apart by the partition of the close count they share */
int
bridge_lock_fp_partition (const OID * class_oid)
{
  return (int) (&lock_fp_close_count (class_oid) - lk_Fp_close_count);
}

/* the subject of the "lockfp.scan" choice for a transaction */
const void *
bridge_lock_fp_tran_lock (int tran_index)
{
  return &lk_Gl.tran_lock_table[tran_index];
}

/*
 * a path test reads the state of a class for the transactions it drives: per transaction the mode of its fastpath
 * entry, the granted and blocked modes of its entry in the holder list, the mode it waits for as a waiter and its
 * place among the waiters (1 is the first), its non2pl entry, whether its entry holds a close count and the entry's
 * request count; and the close count of the class's partition. NULL_LOCK where there is none. With no mutex: every
 * thread that changes them is parked at a step site.
 */
void
bridge_lock_fp_state (const OID * class_oid, int n, const int *tran_index, THREAD_ENTRY * const *threads, LOCK * fp,
		      LOCK * shg, LOCK * shb, LOCK * wm, int *wpos, LOCK * n2, bool * flag, int *count, int *cnt)
{
  LK_RES *res_ptr = NULL;
  LK_ENTRY *e;
  int k, pos;

  for (k = 0; k < n; k++)
    {
      fp[k] = shg[k] = shb[k] = wm[k] = n2[k] = NULL_LOCK;
      wpos[k] = count[k] = 0;
      flag[k] = false;
      for (e = lk_Gl.tran_lock_table[tran_index[k]].class_hold_list; e != NULL; e = e->tran_next)
	{
	  if (OID_EQ (&e->key_oid, class_oid))
	    {
	      count[k] = e->count;
	      if (e->is_fastpath)
		{
		  fp[k] = e->granted_mode;
		}
	      else if (e->res_head != NULL)
		{
		  res_ptr = e->res_head;
		}
	    }
	}
      for (e = lk_Gl.tran_lock_table[tran_index[k]].non2pl_list; e != NULL; e = e->tran_next)
	{
	  if (e->res_head != NULL && OID_EQ (&e->res_head->key.oid, class_oid))
	    {
	      res_ptr = e->res_head;
	    }
	}
      /* a waiter's entry is in no list of its transaction */
      e = (LK_ENTRY *) threads[k]->lockwait;
      if (e != NULL && e->res_head != NULL && OID_EQ (&e->res_head->key.oid, class_oid))
	{
	  res_ptr = e->res_head;
	}
    }
  for (k = 0; k < n && res_ptr != NULL; k++)
    {
      for (e = res_ptr->holder; e != NULL; e = e->next)
	{
	  if (e->tran_index == tran_index[k])
	    {
	      shg[k] = e->granted_mode;
	      shb[k] = e->blocked_mode;
	      flag[k] = e->holds_close_count;
	    }
	}
      for (e = res_ptr->waiter, pos = 1; e != NULL; e = e->next, pos++)
	{
	  if (e->tran_index == tran_index[k])
	    {
	      wm[k] = e->blocked_mode;
	      wpos[k] = pos;
	    }
	}
      for (e = res_ptr->non2pl; e != NULL; e = e->next)
	{
	  if (e->tran_index == tran_index[k])
	    {
	      n2[k] = e->granted_mode;
	    }
	}
    }
  *cnt = lock_fp_close_count (class_oid).load ();
}
#endif /* SERVER_MODE && CUBRID_UNIT_TEST_ENABLED */

#if defined (SERVER_MODE)
/*
 * lock_deferred_wake_send - clear the deferred wake if its epoch is still the one seen, then wake
 *
 * return: whether it was still due
 */
static bool
lock_deferred_wake_send (THREAD_ENTRY * thread_p, int tran_index, MVCCID mvccid, UINT64 epoch)
{
  if (!lk_Gl.tran_lock_table[tran_index].deferred_wake.take (epoch))
    {
      return false;
    }
  lock_wake_mvccid_waiters (thread_p, mvccid, 0);
  return true;
}

/*
 * lock_wake_mvccid_waiters - wake, without granting, the waiters on the self-lock keyed by mvccid
 *
 *   packed_row(in): 0 wakes all of them; otherwise only those holding that row X (deferred_wake.held_row)
 *
 * Note: the generation bump publishes what the caller wrote for the woken (the cleared epoch, the asked row). A woken
 *	 entry leaves the waiters here, as at a grant, so the deadlock detector sees no wait that is over.
 */
static void
lock_wake_mvccid_waiters (THREAD_ENTRY * thread_p, MVCCID mvccid, UINT64 packed_row)
{
  LK_RES_KEY search_key;
  LK_RES *res_ptr;
  LK_ENTRY *waiter, *prev, *next;
  LOCK waiters_mode;

  if (!MVCCID_IS_NORMAL (mvccid))
    {
      return;
    }

  lk_Gl.tran_wake_generation++;

  search_key = lock_create_mvccid_search_key (mvccid);
  res_ptr = lk_Gl.m_obj_hash_table.find (thread_p, search_key);
  if (res_ptr == NULL)
    {
      return;
    }
  /* find() leaves the resource mutex locked. */
  assert (res_ptr->key.type == LOCK_RESOURCE_TRANSACTION && res_ptr->key.mvccid == mvccid);

  prev = NULL;
  waiters_mode = NULL_LOCK;
  for (waiter = res_ptr->waiter; waiter != NULL; waiter = next)
    {
      next = waiter->next;
      thread_lock_entry (waiter->thrd_entry);
      if (lock_entry_is_asleep (waiter)
	  && (packed_row == 0
	      || __atomic_load_n (&waiter->thrd_entry->deferred_wake.held_row, __ATOMIC_RELAXED) == packed_row))
	{
	  /* edges the deadlock detector collected before the wake must not meet one collected after it; while the
	   * group is gated a sibling may still wait, and the woken thread sets the slot (lock_group::end_wait ()) */
	  if (!lk_Gl.tran_lock_table[waiter->tran_index].group.is_gated ())
	    {
	      lk_Gl.TWFG_node[waiter->tran_index].thrd_wait_stime = 0;
	    }
	  if (prev == NULL)
	    {
	      res_ptr->waiter = next;
	    }
	  else
	    {
	      prev->next = next;
	    }
	  waiter->next = NULL;
	  lock_resume (waiter, LOCK_RESUMED_RECHECK);
	  continue;
	}
      else
	{
	  thread_unlock_entry (waiter->thrd_entry);
	}
      waiters_mode = lock_conv (waiter->blocked_mode, waiters_mode);
      prev = waiter;
    }
  res_ptr->total_waiters_mode = waiters_mode;

  pthread_mutex_unlock (&res_ptr->res_mutex);
}

/* a row's OID in one word, for the asked row and the held row of deferred_wake */
UINT64
lock_pack_row_oid (const OID * oid)
{
  return ((UINT64) (UINT32) oid->pageid << 32) | ((UINT64) (UINT16) oid->slotid << 16) | (UINT64) (UINT16) oid->volid;
}

/*
 * lock_find_row_handoff_owner - the owner's entry if we can hand it the row: we are the row's only holder, with the one
 *				 request this call's lock took, and the owner waits on it with a request our mode blocks
 *
 * return: the owner's entry, or NULL; *stale is set when the owner no longer waits on the row
 *
 * Note: while its entry waits on the row the owner cannot end, so its descriptor holds still.
 */
static LK_ENTRY *
lock_find_row_handoff_owner (LK_RES * res_ptr, int tran_index, int owner_tran_index, MVCCID owner_mvccid,
			     bool transient, LK_ENTRY ** mine, bool * stale)
{
  LK_ENTRY *holder, *owner;
  LOG_TDES *owner_tdes;

  *stale = false;
  for (holder = res_ptr->holder; holder != NULL && holder->tran_index != tran_index; holder = holder->next)
    {
      ;
    }
  *mine = holder;
  if (holder == NULL || holder->count != 1 || holder->blocked_mode != NULL_LOCK
      || holder->transient_count != (transient ? 1 : 0) || res_ptr->holder != holder || holder->next != NULL)
    {
      return NULL;
    }
  assert (holder->transient_scope
	  == (transient ? lock_current_transient_scope (&lk_Gl.tran_lock_table[tran_index].transient) : 0));

  for (owner = res_ptr->waiter; owner != NULL && owner->tran_index != owner_tran_index; owner = owner->next)
    {
      ;
    }
  owner_tdes = LOG_FIND_TDES (owner_tran_index);
  if (owner == NULL || owner->thrd_entry == NULL || owner_tdes == NULL || owner_tdes->mvccinfo.id != owner_mvccid)
    {
      /* gone, or another transaction took the owner's slot */
      *stale = true;
      return NULL;
    }
  if (lock_compat (holder->granted_mode, owner->blocked_mode) != LOCK_COMPAT_NO)
    {
      return NULL;
    }
  return owner;
}

/*
 * lock_remove_row_holder - our holder entry, with its only request, leaves the row as the statement end would give it
 *			    back, without non2pl
 */
static void
lock_remove_row_holder (THREAD_ENTRY * thread_p, LK_RES * res_ptr, LK_ENTRY * mine, int tran_index, bool transient)
{
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[tran_index];
  LK_ENTRY *e, *prev;

  for (prev = NULL, e = res_ptr->holder; e != mine; prev = e, e = e->next)
    {
      ;
    }
  if (prev == NULL)
    {
      res_ptr->holder = mine->next;
    }
  else
    {
      prev->next = mine->next;
    }
  if (transient)
    {
      mine->transient_count = 0;
      mine->transient_scope = 0;
      if (tran_lock->transient.total > 0)
	{
	  tran_lock->transient.total--;
	}
    }
  (void) lock_delete_from_tran_hold_list (mine, tran_index);
  lock_decrement_class_granules (mine->class_entry);
  lock_free_entry (tran_index, thread_get_tran_entry (thread_p, THREAD_TS_OBJ_LOCK_ENT), &lk_Gl.obj_free_entry_list,
		   mine);
}

/*
 * lock_hand_row_to_owner - a waiter back from a recheck hands the row it holds to the owner asking for it, and waits
 *			    again right behind the owner (lock_wait_handed_row_back ())
 *
 * return: LK_NOT_HANDED (read the row again), LK_NOT_HANDED_STALE (the owner no longer asks: look at its wake
 *	   again), LK_HANDED_REGAINED (the row is ours again) or LK_HANDED_LOST (timeout or interrupt)
 *   transient(in): whether this call's request was counted transient
 *
 * Note: the hand-over is one step under the row's resource mutex and the owner's thread mutex, so the owner cannot
 *	 time out in between and no writer queued behind us gets the row.
 */
static LK_HAND_RESULT
lock_hand_row_to_owner (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, int owner_tran_index,
			MVCCID owner_mvccid, bool transient)
{
  LF_TRAN_ENTRY *t_entry_ent = thread_get_tran_entry (thread_p, THREAD_TS_OBJ_LOCK_ENT);
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  LK_RES_KEY search_key;
  LK_RES *res_ptr;
  LK_ENTRY *mine, *owner, *e, *prev, *entry_ptr = NULL;
  LK_ENTRY *class_entry;
  LOCK mode;
  bool stale;

  assert (thread_p->deferred_wake.prequeued == NULL);

  search_key = lock_create_search_key (oid, class_oid);
  res_ptr = lk_Gl.m_obj_hash_table.find (thread_p, search_key);
  if (res_ptr == NULL)
    {
      return LK_NOT_HANDED;
    }
  assert (res_ptr->key.type == LOCK_RESOURCE_INSTANCE);

  owner = lock_find_row_handoff_owner (res_ptr, tran_index, owner_tran_index, owner_mvccid, transient, &mine, &stale);
  if (owner != NULL)
    {
      entry_ptr = lock_get_new_entry (tran_index, t_entry_ent, &lk_Gl.obj_free_entry_list);
      if (entry_ptr == NULL)
	{
	  owner = NULL;
	}
    }
  if (owner != NULL)
    {
      thread_lock_entry (owner->thrd_entry);
      if (!lock_entry_is_prequeued (owner) && !lock_entry_is_asleep (owner))
	{
	  /* the owner has just timed out or been interrupted, and takes its entry away */
	  thread_unlock_entry (owner->thrd_entry);
	  lock_free_entry (tran_index, t_entry_ent, &lk_Gl.obj_free_entry_list, entry_ptr);
	  owner = NULL;
	  stale = true;
	}
    }
  if (owner == NULL)
    {
      pthread_mutex_unlock (&res_ptr->res_mutex);
      return stale ? LK_NOT_HANDED_STALE : LK_NOT_HANDED;
    }

  for (prev = NULL, e = res_ptr->waiter; e != owner; prev = e, e = e->next)
    {
      ;
    }
  lock_grant_waiting_entry (thread_p, res_ptr, prev, owner);
  mode = mine->granted_mode;
  class_entry = mine->class_entry;
  lock_remove_row_holder (thread_p, res_ptr, mine, tran_index, transient);
  /* we were the only holder */
  res_ptr->total_holders_mode = owner->granted_mode;
  if (lock_entry_is_prequeued (owner))
    {
      /* queued and not asleep yet: it sees the grant when it takes the resource mutex again */
      thread_unlock_entry (owner->thrd_entry);
    }
  else
    {
      lock_resume (owner, LOCK_RESUMED);
    }

  /* our new entry, ahead of the writers queued behind us */
  lock_initialize_entry_as_blocked (entry_ptr, thread_p, tran_index, res_ptr, mode);
  entry_ptr->next = res_ptr->waiter;
  res_ptr->waiter = entry_ptr;
  lock_recompute_total_waiters_mode (res_ptr);

  return lock_wait_handed_row_back (thread_p, res_ptr, entry_ptr, class_entry, owner_mvccid, transient);
}

/*
 * lock_wait_handed_row_back - wait, first among the row's waiters, to have back the row lock_hand_row_to_owner ()
 *			       handed over; on the grant, finish the request as LK_S_POST_GRANT does for a new one
 *
 * return: LK_HANDED_REGAINED, or LK_HANDED_LOST (timeout or interrupt)
 *   res_ptr(in): the row's resource; its mutex is held, and released here
 *   entry_ptr(in): our new entry, first among the waiters
 *   class_entry(in): the class entry of the request handed over
 *   owner_mvccid(in): the owner we handed the row to; the wait counts toward the timeout of waits on it
 *   transient(in): whether the request handed over was counted transient
 */
static LK_HAND_RESULT
lock_wait_handed_row_back (THREAD_ENTRY * thread_p, LK_RES * res_ptr, LK_ENTRY * entry_ptr, LK_ENTRY * class_entry,
			   MVCCID owner_mvccid, bool transient)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  LOG_TDES *tdes = LOG_FIND_TDES (tran_index);
  TRANID trid = (tdes != NULL) ? tdes->trid : NULL_TRANID;
  int wait_msecs, wait_left, ret;
  INT64 waited_msecs, start_msecs;

  wait_msecs = logtb_find_current_wait_msecs (thread_p);
  wait_left = lock_recheck_wait_left (thread_p, owner_mvccid, trid, wait_msecs, &waited_msecs);
  if (wait_left == 0)
    {
      /* no time left: time out at once, as a zero wait does */
      pthread_mutex_unlock (&res_ptr->res_mutex);
      (void) lock_set_error_for_timeout (thread_p, entry_ptr);
      lock_internal_perform_unlock_object (thread_p, entry_ptr, false, false);
      return LK_HANDED_LOST;
    }

  start_msecs = lock_monotonic_msecs ();
  thread_lock_entry (thread_p);
  pthread_mutex_unlock (&res_ptr->res_mutex);
  ret = lock_suspend (thread_p, entry_ptr, wait_left);
  /* the wait counts toward the timeout of the next wait on the owner */
  lock_recheck_add_waited (thread_p, owner_mvccid, trid, wait_msecs, waited_msecs, start_msecs);

  if (ret == LOCK_RESUMED)
    {
      /* as LK_S_POST_GRANT for a new request; the grant put the entry in our hold list */
      entry_ptr->class_entry = class_entry;
      lock_increment_class_granules (class_entry);
      if (transient)
	{
	  entry_ptr->transient_scope = lock_current_transient_scope (&lk_Gl.tran_lock_table[tran_index].transient);
	  entry_ptr->transient_count = 1;
	  lk_Gl.tran_lock_table[tran_index].transient.total++;
	}
      lock_event_set_xasl_id_to_entry (tran_index, entry_ptr);
      return LK_HANDED_REGAINED;
    }

  lock_internal_perform_unlock_object (thread_p, entry_ptr, false, false);
  return LK_HANDED_LOST;
}
#endif /* SERVER_MODE */

/*
 * lock_has_xlock_or_self_lock () - Debug precondition for an in-place update: does the current
 *   transaction exclusively own the object -- either an X-lock on the object (or its class), or the
 *   inserter's MVCCID self-lock covering its own uncommitted appended row?
 *
 * return       : true if the object is exclusively owned by the current transaction.
 * thread_p (in): Thread entry.
 * oid (in)     : Object identifier.
 * class_oid(in): Class identifier of the object.
 */
bool
lock_has_xlock_or_self_lock (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid)
{
  if (lock_get_object_lock (oid, class_oid) >= X_LOCK || lock_get_object_lock (class_oid, oid_Root_class_oid) >= X_LOCK)
    {
      return true;
    }
#if defined (SERVER_MODE)
  {
    /* appended MVCC rows take no per-row X-lock; the inserter's MVCCID self-lock is the protection. */
    MVCCID my_mvccid = logtb_get_current_mvccid (thread_p);
    if (MVCCID_IS_VALID (my_mvccid) && lock_has_lock_on_transaction_mvccid (thread_p, my_mvccid, X_LOCK) > 0)
      {
	return true;
      }
  }
#endif /* SERVER_MODE */
  return false;
}

/*
 * lock_subclass () - Lock a class in a class hierarchy
 *
 * return: one of following values)
 *     LK_GRANTED
 *     LK_NOTGRANTED_DUE_ABORTED
 *     LK_NOTGRANTED_DUE_TIMEOUT
 *     LK_NOTGRANTED_DUE_ERROR
 *
 *   subclass_oid(in): Identifier of subclass to lock
 *   superclass_oid(in): Identifier of the superclass
 *   lock(in): Requested lock mode
 *   cond_flag(in):
 */
int
lock_subclass (THREAD_ENTRY * thread_p, const OID * subclass_oid, const OID * superclass_oid, LOCK lock, int cond_flag)
{
#if !defined (SERVER_MODE)
  LK_SET_STANDALONE_XLOCK (lock);
  return LK_GRANTED;
#else /* !SERVER_MODE */
  LOCK new_superclass_lock, old_superclass_lock;
  LK_ENTRY *superclass_entry = NULL, *subclass_entry = NULL;
  int granted;
  int tran_index;
  int wait_msecs;
#if defined (EnableThreadMonitoring)
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL elapsed_time;
#endif

  if (subclass_oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lock_subclass", "NULL subclass OID pointer");
      return LK_NOTGRANTED_DUE_ERROR;
    }

  if (superclass_oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lock_subclass", "NULL superclass OID pointer");
      return LK_NOTGRANTED_DUE_ERROR;
    }

  if (lock == NULL_LOCK)
    {
      return LK_GRANTED;
    }

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&start_tick);
    }
#endif

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  lock_group_guard guard (lock_guard_group (tran_index), thread_p, lock_group_acquire_request (cond_flag));
  if (!guard.admitted ())
    {
      return guard.lock_result ();
    }
  if (cond_flag == LK_COND_LOCK)	/* conditional request */
    {
      wait_msecs = LK_FORCE_ZERO_WAIT;
    }
  else
    {
      wait_msecs = logtb_find_current_wait_msecs (thread_p);
    }

  /* get the intentional lock mode to be acquired on class oid */
  if (lock <= S_LOCK)
    {
      new_superclass_lock = IS_LOCK;
    }
  else
    {
      new_superclass_lock = IX_LOCK;
    }

  /* Check if current transaction has already held the class lock. If the class lock is not held, hold the class lock,
   * now. */
  superclass_entry = lock_get_class_lock (thread_p, superclass_oid);
  old_superclass_lock = (superclass_entry) ? superclass_entry->granted_mode : NULL_LOCK;


  if (old_superclass_lock < new_superclass_lock)
    {
      /* superclass is already locked, just promote to the new lock */
      granted =
	lock_internal_perform_lock_object (thread_p, tran_index, lock_create_search_key (superclass_oid, NULL),
					   new_superclass_lock, wait_msecs, &superclass_entry, NULL);
      if (granted != LK_GRANTED)
	{
	  goto end;
	}
    }
  /* case 2 : resource type is LOCK_RESOURCE_CLASS */
  /* acquire a lock on the given class object */

  /* NOTE that in case of acquiring a lock on a class object, the higher lock granule of the class object must not be
   * given. */

  granted =
    lock_internal_perform_lock_object (thread_p, tran_index, lock_create_search_key (subclass_oid, NULL), lock,
				       wait_msecs, &subclass_entry, superclass_entry);
end:
#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&elapsed_time, end_tick, start_tick);
    }
  if (MONITOR_WAITING_THREAD (elapsed_time))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_MNT_WAITING_THREAD, 3, __func__,
	      prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD), TO_MSEC (elapsed_time));
    }
#endif

  return granted;
#endif /* !SERVER_MODE */
}

/*
 * lock_object_wait_msecs - Lock an object
 *
 * return: one of following values)
 *     LK_GRANTED
 *     LK_NOTGRANTED_DUE_ABORTED
 *     LK_NOTGRANTED_DUE_TIMEOUT
 *     LK_NOTGRANTED_DUE_ERROR
 *
 *   oid(in): Identifier of object(instance, class, root class) to lock
 *   class_oid(in): Identifier of the class instance of the given object
 *   lock(in): Requested lock mode
 *   cond_flag(in):
 *   wait_msecs(in):
 *
 */
int
lock_object_wait_msecs (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock, int cond_flag,
			int wait_msecs)
{
#if !defined (SERVER_MODE)
  LK_SET_STANDALONE_XLOCK (lock);
  return LK_GRANTED;
#else /* !SERVER_MODE */
  int old_wait_msecs, lock_result;
  lock_group_guard guard (lock_guard_group (LOG_FIND_THREAD_TRAN_INDEX (thread_p)), thread_p,
			  lock_group_acquire_request (cond_flag), oid, class_oid, lock);

  if (!guard.admitted ())
    {
      return guard.lock_result ();
    }
  old_wait_msecs = xlogtb_reset_wait_msecs (thread_p, wait_msecs);
  lock_result = lock_object (thread_p, oid, class_oid, lock, cond_flag);

  xlogtb_reset_wait_msecs (thread_p, old_wait_msecs);

  return lock_result;
#endif
}

/*
 * lock_scan - Lock for scanning a heap
 *
 * return: one of following values)
 *     LK_GRANTED
 *     LK_NOTGRANTED_DUE_ABORTED
 *     LK_NOTGRANTED_DUE_TIMEOUT
 *     LK_NOTGRANTED_DUE_ERROR
 *
 *   class_oid(in): class oid of the instances to be scanned
 *   current_lock(in): acquired lock
 *
 */
int
lock_scan (THREAD_ENTRY * thread_p, const OID * class_oid, int cond_flag, LOCK class_lock)
{
#if !defined (SERVER_MODE)
  return LK_GRANTED;
#else /* !SERVER_MODE */
  int tran_index;
  int wait_msecs;
  int granted;
  LK_ENTRY *root_class_entry = NULL;
  LK_ENTRY *class_entry = NULL;
#if defined (EnableThreadMonitoring)
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL elapsed_time;
#endif

  if (class_oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lock_scan", "NULL ClassOID pointer");
      return LK_NOTGRANTED_DUE_ERROR;
    }

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&start_tick);
    }
#endif

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  lock_group_guard guard (lock_guard_group (tran_index), thread_p, lock_group_acquire_request (cond_flag), class_oid,
			  oid_Root_class_oid, class_lock);
  if (!guard.admitted ())
    {
      return guard.lock_result ();
    }
  if (cond_flag == LK_COND_LOCK)
    {
      wait_msecs = LK_FORCE_ZERO_WAIT;
    }
  else
    {
      assert (cond_flag == LK_UNCOND_LOCK);
      wait_msecs = logtb_find_current_wait_msecs (thread_p);
    }

  /* acquire the lock on the class */
  /* NOTE that in case of acquiring a lock on a class object, the higher lock granule of the class object is not given. */
  root_class_entry = lock_get_class_lock (thread_p, oid_Root_class_oid);
  granted =
    lock_internal_perform_lock_object (thread_p, tran_index, lock_create_search_key (class_oid, NULL), class_lock,
				       wait_msecs, &class_entry, root_class_entry);
  assert (granted == LK_GRANTED || cond_flag == LK_COND_LOCK || er_errid () != NO_ERROR);

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&elapsed_time, end_tick, start_tick);
    }
  if (MONITOR_WAITING_THREAD (elapsed_time))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_MNT_WAITING_THREAD, 3, __func__,
	      prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD), TO_MSEC (elapsed_time));
    }
#endif

  return granted;
#endif /* !SERVER_MODE */
}

/*
 * lock_classes_lock_hint - Lock many classes that has been hinted
 *
 * return: one of following values
 *     LK_GRANTED
 *     LK_NOTGRANTED_DUE_ABORTED
 *     LK_NOTGRANTED_DUE_TIMEOUT
 *     LK_NOTGRANTED_DUE_ERROR
 *
 *   lockhint(in): description of hinted classes
 *
 */
int
lock_classes_lock_hint (THREAD_ENTRY * thread_p, LC_LOCKHINT * lockhint)
{
#if !defined (SERVER_MODE)
  int i;

  for (i = 0; i < lockhint->num_classes; i++)
    {
      if (lockhint->classes[i].lock == SCH_M_LOCK || lockhint->classes[i].lock == X_LOCK
	  || lockhint->classes[i].lock == IX_LOCK || lockhint->classes[i].lock == SIX_LOCK)
	{
	  lk_Standalone_has_xlock = true;
	  break;
	}
    }
  return LK_GRANTED;
#else /* !SERVER_MODE */
  int tran_index;
  int wait_msecs;
  LK_LOCKINFO cls_lockinfo_space[LK_LOCKINFO_FIXED_COUNT];
  LK_LOCKINFO *cls_lockinfo;
  LK_ENTRY *root_class_entry = NULL;
  LK_ENTRY *class_entry = NULL;
  OID *root_oidp;
  LOCK root_lock;
  LOCK intention_mode;
  int cls_count;
  int granted, i;
#if defined (EnableThreadMonitoring)
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL elapsed_time;
#endif

  if (lockhint == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lock_classes_lock_hint",
	      "NULL lockhint pointer");
      return LK_NOTGRANTED_DUE_ERROR;
    }

  /* If there is nothing to lock, returns */
  if (lockhint->num_classes <= 0)
    {
      return LK_GRANTED;
    }

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&start_tick);
    }
#endif

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  lock_group_guard guard (lock_guard_group (tran_index), thread_p, LK_GROUP_ACQUIRE);
  if (!guard.admitted ())
    {
      return guard.lock_result ();
    }
  wait_msecs = logtb_find_current_wait_msecs (thread_p);

  /* We do not want to rollback the transaction in the event of a deadlock. For now, let's just wait a long time. If
   * deadlock, the transaction is going to be notified of lock timeout instead of aborted. */
  if (lockhint->quit_on_errors == false && wait_msecs == LK_INFINITE_WAIT)
    {
      wait_msecs = INT_MAX;	/* to be notified of lock timeout */
    }

  /* prepare cls_lockinfo array */
  if (lockhint->num_classes <= LK_LOCKINFO_FIXED_COUNT)
    {
      cls_lockinfo = &cls_lockinfo_space[0];
    }
  else
    {				/* num_classes > LK_LOCKINFO_FIXED_COUNT */
      cls_lockinfo = (LK_LOCKINFO *) db_private_alloc (thread_p, SIZEOF_LK_LOCKINFO * lockhint->num_classes);
      if (cls_lockinfo == NULL)
	{
	  return LK_NOTGRANTED_DUE_ERROR;
	}
    }

  /* Define the desired locks for all classes */
  /* get class_oids and class_locks */
  cls_count = 0;
  for (i = 0; i < lockhint->num_classes; i++)
    {
      if (OID_ISNULL (&lockhint->classes[i].oid) || lockhint->classes[i].lock == NULL_LOCK)
	{
	  continue;
	}

      if (OID_IS_ROOTOID (&lockhint->classes[i].oid))
	{
	  /* When the given class is the root class */
	  root_oidp = &lockhint->classes[i].oid;
	  root_lock = lockhint->classes[i].lock;

	  /* hold an explicit lock on the root class */
	  granted =
	    lock_internal_perform_lock_object (thread_p, tran_index, lock_create_search_key (root_oidp, NULL),
					       root_lock, wait_msecs, &root_class_entry, NULL);
	  if (granted != LK_GRANTED)
	    {
	      if (lockhint->quit_on_errors == (int) true || granted != LK_NOTGRANTED_DUE_TIMEOUT)
		{
		  goto error;
		}
	      else
		{
		  OID_SET_NULL (root_oidp);
		}
	    }
	}
      else
	{
	  /* build cls_lockinfo[cls_count] */
	  COPY_OID (&cls_lockinfo[cls_count].oid, &lockhint->classes[i].oid);
	  cls_lockinfo[cls_count].org_oidp = &lockhint->classes[i].oid;
	  cls_lockinfo[cls_count].lock = lockhint->classes[i].lock;

	  /* increment cls_count */
	  cls_count++;
	}
    }

  /* sort class oids before hold the locks in order to avoid deadlocks */
  if (cls_count > 1)
    {
      (void) qsort (cls_lockinfo, cls_count, SIZEOF_LK_LOCKINFO, lock_compare_lock_info);
    }

  /* get root class lock mode */
  root_class_entry = lock_get_class_lock (thread_p, oid_Root_class_oid);

  for (i = 0; i < cls_count; i++)
    {
      /* hold the intentional lock on the root class if needed. */
      if (cls_lockinfo[i].lock <= S_LOCK)
	{
	  intention_mode = IS_LOCK;
	}
      else
	{
	  intention_mode = IX_LOCK;
	}

      if (root_class_entry == NULL || root_class_entry->granted_mode < intention_mode)
	{
	  granted =
	    lock_internal_perform_lock_object (thread_p, tran_index, lock_create_search_key (oid_Root_class_oid, NULL),
					       intention_mode, wait_msecs, &root_class_entry, NULL);
	  if (granted != LK_GRANTED)
	    {
	      if (lockhint->quit_on_errors == false && granted == LK_NOTGRANTED_DUE_TIMEOUT)
		{
		  OID_SET_NULL (cls_lockinfo[i].org_oidp);
		  continue;
		}
	      goto error;
	    }
	}

      /* hold the lock on the given class. */
      granted =
	lock_internal_perform_lock_object (thread_p, tran_index, lock_create_search_key (&cls_lockinfo[i].oid, NULL),
					   cls_lockinfo[i].lock, wait_msecs, &class_entry, root_class_entry);

      if (granted != LK_GRANTED)
	{
	  if (lockhint->quit_on_errors == false && granted == LK_NOTGRANTED_DUE_TIMEOUT)
	    {
	      OID_SET_NULL (cls_lockinfo[i].org_oidp);
	      continue;
	    }
	  goto error;
	}
    }

  /* release memory space for cls_lockinfo */
  if (cls_lockinfo != &cls_lockinfo_space[0])
    {
      db_private_free_and_init (thread_p, cls_lockinfo);
    }

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&elapsed_time, end_tick, start_tick);
    }
  if (MONITOR_WAITING_THREAD (elapsed_time))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_MNT_WAITING_THREAD, 3, __func__,
	      prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD), TO_MSEC (elapsed_time));
    }
#endif

  return LK_GRANTED;

error:
  if (cls_lockinfo != &cls_lockinfo_space[0])
    {
      db_private_free_and_init (thread_p, cls_lockinfo);
    }
  return granted;
#endif /* !SERVER_MODE */
}

static void
lock_unlock_object_lock_internal (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock,
				  int release_flag, int move_to_non2pl)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  LK_ENTRY *entry_ptr = NULL;
  int tran_index;
  bool is_class;

  is_class = (OID_IS_ROOTOID (oid) || OID_IS_ROOTOID (class_oid)) ? true : false;

  /* get transaction table index */
  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  lock_group_guard guard (lock_guard_group (tran_index), thread_p, LK_PENDING_UNLOCK_DONOT_MOVE, oid, class_oid,
			  lock, false);
  if (!guard.admitted ())
    {
      /* handed to the entrance owner, or dropped for want of memory */
      return;
    }
  entry_ptr = lock_find_tran_hold_entry (thread_p, tran_index, oid, is_class);

  if (entry_ptr != NULL)
    {
      lock_internal_perform_unlock_object (thread_p, entry_ptr, release_flag, move_to_non2pl);
    }
#endif
}

/*
 * lock_unlock_object_donot_move_to_non2pl - Unlock an object lock on the specified object
 *   return:
 *   thread_p(in):
 *   oid(in):  Identifier of instance to unlock from
 *   class_oid(in): Identifier of the class of the instance
 *   lock(in): Lock to release
 *
 */
void
lock_unlock_object_donot_move_to_non2pl (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock)
{
  lock_unlock_object_lock_internal (thread_p, oid, class_oid, lock, false, false);
}

/*
 * lock_unlock_object - Unlock an object according to transaction isolation level
 *
 * return: nothing..
 *
 *   oid(in): Identifier of instance to lock
 *   class_oid(in): Identifier of the class of the instance
 *   lock(in): Lock to release
 *   force(in): Unlock the object no matter what it is the isolation level.
 *
 */
void
lock_unlock_object (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, LOCK lock, bool force)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  int tran_index;		/* transaction table index */
  TRAN_ISOLATION isolation;	/* transaction isolation level */
  LK_ENTRY *entry_ptr;
  bool is_class;

  if (oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lk_unlock_object", "NULL OID pointer");
      return;
    }
  if (class_oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lk_unlock_object", "NULL ClassOID pointer");
      return;
    }

  is_class = (OID_IS_ROOTOID (oid) || OID_IS_ROOTOID (class_oid)) ? true : false;

  /* get transaction table index */
  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  /* before the entrance, so that a call that releases nothing does not wait for an owner asleep */
  if (force == false)
    {
      if (lock != S_LOCK)
	{
	  assert (lock != NULL_LOCK);
	  /* These will not be released. */
	  return;
	}

      isolation = logtb_find_isolation (tran_index);
      switch (isolation)
	{
	case TRAN_SERIALIZABLE:
	case TRAN_REPEATABLE_READ:
	  return;		/* nothing to do */

	case TRAN_READ_COMMITTED:
	  break;

	default:		/* TRAN_UNKNOWN_ISOLATION */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_UNKNOWN_ISOLATION, 2, isolation, tran_index);
	  return;
	}
    }

  lock_group_guard guard (lock_guard_group (tran_index), thread_p, LK_PENDING_UNLOCK, oid, class_oid, lock, force);
  if (!guard.admitted ())
    {
      /* handed to the entrance owner, or dropped for want of memory */
      return;
    }

  if (force == true)
    {
#if defined(ENABLE_SYSTEMTAP)
      CUBRID_LOCK_RELEASE_START (oid, class_oid, lock);
#endif /* ENABLE_SYSTEMTAP */

      entry_ptr = lock_find_tran_hold_entry (thread_p, tran_index, oid, is_class);

      if (entry_ptr != NULL)
	{
	  lock_internal_perform_unlock_object (thread_p, entry_ptr, false, true);
	}

#if defined(ENABLE_SYSTEMTAP)
      CUBRID_LOCK_RELEASE_END (oid, class_oid, lock);
#endif /* ENABLE_SYSTEMTAP */

      return;
    }

  /* force != true: READ COMMITTED */
#if defined(ENABLE_SYSTEMTAP)
  CUBRID_LOCK_RELEASE_START (oid, class_oid, lock);
#endif /* ENABLE_SYSTEMTAP */

  /* The intentional lock on the higher lock granule must be kept. */
  lock_unlock_object_by_isolation (thread_p, tran_index, TRAN_READ_COMMITTED, class_oid, oid);

#if defined(ENABLE_SYSTEMTAP)
  CUBRID_LOCK_RELEASE_END (oid, class_oid, lock);
#endif /* ENABLE_SYSTEMTAP */

  return;
#endif /* !SERVER_MODE */
}

/*
 * lock_unlock_objects_lock_set - Unlock many objects according to isolation level
 *
 * return: nothing..
 *
 *   lockset(in):
 *
 */
void
lock_unlock_objects_lock_set (THREAD_ENTRY * thread_p, LC_LOCKSET * lockset)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  int tran_index;		/* transaction table index */
  TRAN_ISOLATION isolation;	/* transaction isolation level */
  LOCK reqobj_class_unlock;
  OID *oid, *class_oid;
  int i;

  if (lockset == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lk_unlock_objects_lockset",
	      "NULL lockset pointer");
      return;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  isolation = logtb_find_isolation (tran_index);

  if (isolation == TRAN_SERIALIZABLE || isolation == TRAN_REPEATABLE_READ)
    {
      return;			/* Nothing to release */
    }
  else if (isolation != TRAN_READ_COMMITTED)
    {
      assert (0);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_UNKNOWN_ISOLATION, 2, isolation, tran_index);
      return;
    }

  assert (isolation == TRAN_READ_COMMITTED);

  reqobj_class_unlock = lockset->reqobj_class_lock;
  if (reqobj_class_unlock == X_LOCK)
    {
      return;			/* Don't release the lock */
    }

  lock_group_guard guard (lock_guard_group (tran_index), thread_p, LK_GROUP_NEVER_REFUSED);
  for (i = 0; i < lockset->num_reqobjs_processed; i++)
    {
      oid = &lockset->objects[i].oid;
      if (OID_ISNULL (oid) || lockset->objects[i].class_index == -1)
	{
	  continue;
	}

      class_oid = &lockset->classes[lockset->objects[i].class_index].oid;
      if (OID_ISNULL (class_oid))
	{
	  continue;
	}

      /* The intentional lock on the higher lock granule must be kept. */
      lock_unlock_object_by_isolation (thread_p, tran_index, isolation, class_oid, oid);
    }
#endif /* !SERVER_MODE */
}

/*
 * lock_unlock_classes_lock_hint - Unlock many hinted classes according to
 *                             transaction isolation level
 *
 * return: nothing..
 *
 *   lockhint(in): Description of hinted classses
 *
 */
void
lock_unlock_classes_lock_hint (THREAD_ENTRY * thread_p, LC_LOCKHINT * lockhint)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  int tran_index;		/* transaction table index */
  TRAN_ISOLATION isolation;	/* transaction isolation level */
  int i;

  if (lockhint == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lk_unlock_classes_lockhint",
	      "NULL lockhint pointer");
      return;
    }

  /* If there is nothing to unlock, returns */
  if (lockhint->num_classes <= 0)
    {
      return;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  isolation = logtb_find_isolation (tran_index);
  switch (isolation)
    {
    case TRAN_SERIALIZABLE:
    case TRAN_REPEATABLE_READ:
      return;			/* nothing to do */

    case TRAN_READ_COMMITTED:
      break;

    default:			/* TRAN_UNKNOWN_ISOLATION */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_UNKNOWN_ISOLATION, 2, isolation, tran_index);
      return;
    }

  lock_group_guard guard (lock_guard_group (tran_index), thread_p, LK_GROUP_NEVER_REFUSED);
  for (i = 0; i < lockhint->num_classes; i++)
    {
      if (OID_ISNULL (&lockhint->classes[i].oid) || lockhint->classes[i].lock == NULL_LOCK)
	{
	  continue;
	}
      lock_unlock_inst_locks_of_class_by_isolation (thread_p, tran_index, isolation, &lockhint->classes[i].oid);
    }
#endif /* !SERVER_MODE */
}

#if defined (SERVER_MODE)
/*
 * lock_report_corrupt_hold_list () - Stop the server on a corrupt hold list (lock_unlock_all_hold_list ())
 *   return: void
 *   corrupt(in): what is wrong with the list
 *   before(in): the entry as it was before the release
 *   key_note(in): "", or a note that the key is read after the release
 *
 * Note: out of line and cold, so that the walk keeps its registers through each release.
 */
static void
lock_report_corrupt_hold_list (THREAD_ENTRY * thread_p, int tran_index, const char *name, int count,
			       const char *corrupt, const LK_ENTRY * entry_ptr, const LK_ENTRY_BEFORE * before,
			       const char *key_note)
{
  LK_RES_KEY key = before->res_head != NULL ? before->res_head->key : LK_RES_KEY ();
  char key_str[80];
  LOCK mode = before->granted_mode;
  const char *mode_name = (mode >= NULL_LOCK && mode < LOCK_COUNT) ? lock_to_lockmode_string (mode) : "?";

  if (key.type == LOCK_RESOURCE_TRANSACTION)
    {
      snprintf (key_str, sizeof (key_str), "mvccid %llu", (unsigned long long) key.mvccid);
    }
  else
    {
      snprintf (key_str, sizeof (key_str), "oid %d|%d|%d, class oid %d|%d|%d", key.oid.volid, key.oid.pageid,
		key.oid.slotid, key.class_oid.volid, key.class_oid.pageid, key.class_oid.slotid);
    }
  logpb_fatal_error (thread_p, true, ARG_FILE_LINE,
		     "lock_unlock_all: %s in the %s hold list of transaction %d: entry %p, tran_index %d,"
		     " lock %s (%d), key type %d, %s%s, hold count %d at the start", corrupt, name, tran_index,
		     (void *) entry_ptr, before->tran_index, mode_name, (int) mode, (int) key.type, key_str, key_note,
		     count);
}

/*
 * lock_unlock_all_hold_list () - Release the entries of a transaction's hold list at its end
 *   return: void
 *   list(in/out): the list, or root_class_hold
 *   count(in): its hold count
 *   name(in): the list's name, for the report
 *
 * Each release takes the head off the list, so a head that stays or outlasts the count means a corrupt list. Walking
 * it never ends, and skipping it leaves a lock the next user of the transaction index finds as its own, so stop.
 */
static void
lock_unlock_all_hold_list (THREAD_ENTRY * thread_p, int tran_index, LK_ENTRY ** list, int count, const char *name)
{
  int left = count;

  while (*list != NULL)
    {
      LK_ENTRY *entry_ptr = *list;
      LK_ENTRY_BEFORE before;
      const char *corrupt = NULL;
      const char *key_note = "";

      /* to memory, read back only by a report: as registers they spill around each release. The resource's key is
       * read only on a report, as reading it before every release slows a commit of many locks by about 4%. */
      before.tran_index = entry_ptr->tran_index;
      before.granted_mode = entry_ptr->granted_mode;
      before.res_head = entry_ptr->res_head;

      if (before.tran_index != tran_index)
	{
	  corrupt = "an entry of another transaction";
	}
      else if (left-- <= 0)
	{
	  corrupt = "more entries than the hold count";
	}
      else if (!lock_internal_unlock_entry (thread_p, entry_ptr, true, false))
	{
	  corrupt = "an entry its resource does not hold";
	}
      else if (*list == entry_ptr)
	{
	  corrupt = "an entry the release left in the list";
	  key_note = " (read after the release)";
	}

      if (corrupt != NULL)
	{
	  lock_report_corrupt_hold_list (thread_p, tran_index, name, count, corrupt, entry_ptr, &before, key_note);
	  return;
	}
    }
}

/*
 * lock_unlock_all_non2pl_list () - Remove the non-2PL entries of a transaction at its end
 *   return: void
 *
 * A grant of another transaction marks an entry INCON and counts it until the entry leaves its resource, so the count
 * is cleared once the last entry has left, not entry by entry.
 */
static void
lock_unlock_all_non2pl_list (THREAD_ENTRY * thread_p, int tran_index, LK_TRAN_LOCK * tran_lock)
{
  LK_ENTRY *entry_ptr;

  if (tran_lock->non2pl_list == NULL)
    {
      /* an empty list has no INCON entry, and no grant can count one */
      return;
    }

  do
    {
      entry_ptr = tran_lock->non2pl_list;
      tran_lock->non2pl_list = entry_ptr->tran_next;

      assert (tran_index == entry_ptr->tran_index);
      lock_remove_non2pl (thread_p, entry_ptr, tran_index);
    }
  while (tran_lock->non2pl_list != NULL);

  pthread_mutex_lock (&tran_lock->non2pl_mutex);
  tran_lock->num_incons_non2pl = 0;
  pthread_mutex_unlock (&tran_lock->non2pl_mutex);
}
#endif /* SERVER_MODE */

/*
 * lock_unlock_all - Release all locks of current transaction
 *
 * return: nothing
 *
 * Note:Release all locks acquired by the current transaction.
 *
 *      This function must be called at the end of the transaction.
 */
void
lock_unlock_all (THREAD_ENTRY * thread_p)
{
#if !defined (SERVER_MODE)
  lk_Standalone_has_xlock = false;
  pgbuf_unfix_all (thread_p);

  return;
#else /* !SERVER_MODE */
  int tran_index;
  LK_TRAN_LOCK *tran_lock;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tran_lock = &lk_Gl.tran_lock_table[tran_index];
  /* a thread of the transaction may still be in the lock manager while a section is open */
  assert (!tran_lock->group.in_section ());

  /* the transaction is over, so no statement of it is inside a transient scope any more */
  lock_reset_transient_state (tran_lock);

  /* releasing the self-lock grants its waiters; a deferred wake is no longer due */
  lock_deferred_wake_clear (thread_p, tran_index);

  lock_unlock_all_hold_list (thread_p, tran_index, &tran_lock->inst_hold_list, tran_lock->inst_hold_count, "instance");
  lock_unlock_all_hold_list (thread_p, tran_index, &tran_lock->class_hold_list, tran_lock->class_hold_count, "class");
  lock_unlock_all_hold_list (thread_p, tran_index, &tran_lock->root_class_hold, 1, "root class");
  lock_unlock_all_non2pl_list (thread_p, tran_index, tran_lock);

  /* after the locks are released: no waiter can set it any more */
  __atomic_store_n (&tran_lock->is_waited_for, false, __ATOMIC_RELAXED);

  lock_clear_deadlock_victim (tran_index);

  pgbuf_unfix_all (thread_p);
#endif /* !SERVER_MODE */
}

/* granted_mode(out): if not NULL, the entry's mode read before the mutex is released (lock_find_class_entry ()) */
static LK_ENTRY *
lock_find_tran_hold_entry (THREAD_ENTRY * thread_p, int tran_index, const OID * oid, bool is_class, LOCK * granted_mode)
{
#if !defined (SERVER_MODE)
  return NULL;
#else /* !SERVER_MODE */
  LK_RES_KEY search_key;
  LK_RES *res_ptr;
  LK_ENTRY *entry_ptr;

  if (is_class)
    {
      return lock_find_class_entry (tran_index, oid, granted_mode);
    }

  /* search hash */
  search_key = lock_create_search_key ((OID *) oid, NULL);
  if (search_key.type != LOCK_RESOURCE_ROOT_CLASS)
    {
      /* override type; we don't insert here, so class_oid is neither passed to us nor needed for the search */
      search_key.type = (is_class ? LOCK_RESOURCE_CLASS : LOCK_RESOURCE_INSTANCE);
    }
  res_ptr = lk_Gl.m_obj_hash_table.find (thread_p, search_key);
  if (res_ptr == NULL)
    {
      /* not found */
      if (granted_mode != NULL)
	{
	  *granted_mode = NULL_LOCK;
	}
      return NULL;
    }

  entry_ptr = res_ptr->holder;
  for (; entry_ptr != NULL; entry_ptr = entry_ptr->next)
    {
      if (entry_ptr->tran_index == tran_index)
	{
	  break;
	}
    }

  if (granted_mode != NULL)
    {
      *granted_mode = (entry_ptr != NULL) ? entry_ptr->granted_mode : NULL_LOCK;
    }
  pthread_mutex_unlock (&res_ptr->res_mutex);
  return entry_ptr;
#endif
}

#if defined (SERVER_MODE)
/* lock_find_tran_hold_mode () - the mode lock_find_tran_hold_entry () finds, or NULL_LOCK */
static LOCK
lock_find_tran_hold_mode (THREAD_ENTRY * thread_p, int tran_index, const OID * oid, bool is_class)
{
  LOCK granted_mode = NULL_LOCK;

  (void) lock_find_tran_hold_entry (thread_p, tran_index, oid, is_class, &granted_mode);
  return granted_mode;
}
#endif /* SERVER_MODE */

/*
 * lock_get_object_lock - Find the acquired lock mode
 *
 * return:
 *
 *   oid(in): target object identifier
 *   class_oid(in): class identifier of the target object
 *
 * Note:Find the acquired lock on the given object by the current transaction.
 *
 */
LOCK
lock_get_object_lock (const OID * oid, const OID * class_oid)
{
#if !defined (SERVER_MODE)
  return X_LOCK;
#else /* !SERVER_MODE */
  LOCK lock_mode = NULL_LOCK;	/* return value */
  LOCK inst_lock_mode;
  LK_TRAN_LOCK *tran_lock;
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  int rv, tran_index;

  if (oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lk_get_object_lock", "NULL OID pointer");
      return NULL_LOCK;
    }

  if (thread_p->type == thread_type::TT_LOADDB)
    {
      /* Loaddb workers does not acquire locks. Get tran_index of loaddb workers manager thread. */
      tran_index = thread_p->conn_entry->get_tran_index ();
    }
  else
    {
      tran_index = logtb_get_current_tran_index ();
    }

  if (tran_index == NULL_TRAN_INDEX)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lk_get_object_lock", "NULL_TRAN_INDEX");
      return NULL_LOCK;
    }

  /* get a pointer to transaction lock info entry */
  tran_lock = &lk_Gl.tran_lock_table[tran_index];

  /*
   * case 1: root class lock
   */
  /* get the granted lock mode acquired on the root class oid */
  if (OID_EQ (oid, oid_Root_class_oid))
    {
      rv = pthread_mutex_lock (&tran_lock->hold_mutex);
      if (tran_lock->root_class_hold != NULL)
	{
	  lock_mode = tran_lock->root_class_hold->granted_mode;
	}
      pthread_mutex_unlock (&tran_lock->hold_mutex);
      return lock_mode;		/* might be NULL_LOCK */
    }

  /*
   * case 2: general class lock
   */
  /* get the granted lock mode acquired on the given class oid */
  if (class_oid == NULL || OID_EQ (class_oid, oid_Root_class_oid))
    {
      return lock_find_tran_hold_mode (thread_p, tran_index, oid, true);	/* might be NULL_LOCK */
    }

  lock_mode = lock_find_tran_hold_mode (thread_p, tran_index, class_oid, true);

  /* If the class lock mode is one of S_LOCK, X_LOCK or SCH_M_LOCK, the lock is held on the instance implicitly. In
   * this case, there is no need to check instance lock. If the class lock mode is SIX_LOCK, S_LOCK is held on the
   * instance implicitly. In this case, we must check for a possible X_LOCK on the instance. In other cases, we must
   * check the lock held on the instance. */
  if (lock_mode == SCH_M_LOCK)
    {
      return X_LOCK;
    }
  else if (lock_mode != S_LOCK && lock_mode != X_LOCK)
    {
      if (lock_mode == SIX_LOCK)
	{
	  lock_mode = S_LOCK;
	}
      else
	{
	  lock_mode = NULL_LOCK;
	}

      inst_lock_mode = lock_find_tran_hold_mode (thread_p, tran_index, oid, false);
      if (inst_lock_mode != NULL_LOCK)
	{
	  lock_mode = inst_lock_mode;
	}
    }

  return lock_mode;		/* might be NULL_LOCK */
#endif /* !SERVER_MODE */
}

/*
 * lock_has_lock_on_object -
 *
 * return:
 *
 *   oid(in): target object ientifier
 *   class_oid(in): class identifier of the target object
 *   lock(in): the lock mode
 *
 * Note: Find whether the transaction holds an enough lock on the object
 *
 */
int
lock_has_lock_on_object (const OID * oid, const OID * class_oid, LOCK lock)
{
#if !defined (SERVER_MODE)
  return 1;
#else /* !SERVER_MODE */
  LOCK granted_lock_mode = NULL_LOCK;
  LK_TRAN_LOCK *tran_lock;
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  int rv, tran_index;

  if (oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lock_has_lock_on_object", "NULL OID pointer");
      return ER_LK_BAD_ARGUMENT;
    }

  if (thread_p->type == thread_type::TT_LOADDB)
    {
      /* Loaddb workers does not acquire locks. Get tran_index of loaddb workers manager thread. */
      tran_index = thread_p->conn_entry->get_tran_index ();

      if (class_oid != NULL && !OID_IS_ROOTOID (class_oid))
	{
	  return lock_has_lock_on_object (class_oid, oid_Root_class_oid, BU_LOCK);
	}
      else
	{
	  // fall through
	}
    }
  else
    {
      tran_index = logtb_get_current_tran_index ();
    }

  if (tran_index == NULL_TRAN_INDEX)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lock_has_lock_on_object", "NULL_TRAN_INDEX");
      return ER_LK_BAD_ARGUMENT;
    }

  /* get a pointer to transaction lock info entry */
  tran_lock = &lk_Gl.tran_lock_table[tran_index];

  /*
   * case 1: root class lock
   */
  /* get the granted lock mode acquired on the root class oid */
  if (OID_EQ (oid, oid_Root_class_oid))
    {
      rv = pthread_mutex_lock (&tran_lock->hold_mutex);
      if (tran_lock->root_class_hold != NULL)
	{
	  granted_lock_mode = tran_lock->root_class_hold->granted_mode;
	}
      pthread_mutex_unlock (&tran_lock->hold_mutex);
      return (lock_conv (lock, granted_lock_mode) == granted_lock_mode);
    }

  /*
   * case 2: general class lock
   */
  /* get the granted lock mode acquired on the given class oid */
  if (class_oid == NULL || OID_EQ (class_oid, oid_Root_class_oid))
    {
      granted_lock_mode = lock_find_tran_hold_mode (thread_p, tran_index, oid, true);
      return (lock_conv (lock, granted_lock_mode) == granted_lock_mode);
    }

  granted_lock_mode = lock_find_tran_hold_mode (thread_p, tran_index, class_oid, true);
  if (granted_lock_mode != NULL_LOCK && lock_conv (lock, granted_lock_mode) == granted_lock_mode)
    {
      return 1;
    }

  /*
   * case 3: object lock
   */
  /* get the granted lock mode acquired on the given instance/pseudo oid */
  if (lock_find_tran_hold_mode (thread_p, tran_index, oid, false) != NULL_LOCK)
    {
      return 1;
    }

  return 0;
#endif /* !SERVER_MODE */
}

#if defined (SERVER_MODE)
/*
 * lock_holder_is_snapshot_exporter () - whether the transaction whose snapshot tran_index took over holds res_ptr,
 *					  and lock goes with the modes the holders are granted
 *   return: true if so
 *   tran_index(in): a transaction that is not a holder of res_ptr
 *   res_ptr(in): the resource, its mutex held
 *   lock(in): the lock tran_index asks for
 *
 * Note: a transaction that took over the snapshot of another (xlogtb_import_mvcc_snapshot (), the fetchers of
 *	 unloaddb) does one job with it, so its request is judged as a conversion of the other one would be (see
 *	 LK_S_EXISTING_HOLDER): against the granted modes of the holders alone, neither the waiters nor a conversion a
 *	 holder waits for (total_holders_mode takes that in already). Queued behind them it could wait for a DDL that
 *	 waits for the other transaction, which in turn waits for this one in the client, out of sight of deadlock
 *	 detection: unloaddb and a DDL on a class it has not read yet would hang, as with ALTER (a new requester of
 *	 SCH_M) and with CREATE INDEX (a holder of SCH_S that converts to SCH_M). The lock it gets keeps the class from
 *	 the DDL as long as it reads, even if the other transaction ends first.
 */
static bool
lock_holder_is_snapshot_exporter (int tran_index, const LK_RES * res_ptr, LOCK lock)
{
  const LOG_TDES *tdes = LOG_FIND_TDES (tran_index);
  const LOG_TDES *exporter;
  const LK_ENTRY *holder;
  LOCK group_mode = NULL_LOCK;
  bool exporter_holds = false;

  if (tdes == NULL || tdes->snapshot_exporter_tran_index == NULL_TRAN_INDEX)
    {
      return false;
    }

  for (holder = res_ptr->holder; holder != NULL; holder = holder->next)
    {
      assert (holder->granted_mode >= NULL_LOCK && group_mode >= NULL_LOCK);
      group_mode = lock_conv (holder->granted_mode, group_mode);
      if (holder->tran_index == tdes->snapshot_exporter_tran_index && holder->granted_mode != NULL_LOCK)
	{
	  /* the same transaction, not a later one on its index */
	  exporter = LOG_FIND_TDES (holder->tran_index);
	  exporter_holds = (exporter != NULL && exporter->trid == tdes->snapshot_exporter_trid);
	}
    }

  return exporter_holds && lock_compat (lock, group_mode) == LOCK_COMPAT_YES;
}

/*
 * lock_res_held_only_by_writers () - see lock_is_held_only_by_writers ()
 *   return: true when the resource has holders, each has X granted, and none has asked for S on it
 *   res_ptr(in): the resource, its mutex held
 */
static bool
lock_res_held_only_by_writers (LK_RES * res_ptr)
{
  LK_ENTRY *holder;
  bool writers_only = (res_ptr->holder != NULL);

  for (holder = res_ptr->holder; holder != NULL && writers_only; holder = holder->next)
    {
      writers_only = (holder->granted_mode == X_LOCK && !holder->shared_requested);
    }
  return writers_only;
}
#endif /* SERVER_MODE */

/*
 * lock_is_held_only_by_writers () - Whether every holder of the object holds X without having read it with S
 *
 * return: true when the object has holders, each has X granted, and none has asked for S on it
 *   oid(in): the object
 *   class_oid(in): its class
 *
 * Note: a mode a holder still waits to convert to does not count.  A holder that asked for S has decided on the object
 *	-- the S of a foreign key check, say, which it then raised to X -- and its granted mode shows only X.
 */
bool
lock_is_held_only_by_writers (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid)
{
#if !defined (SERVER_MODE)
  return false;
#else /* !SERVER_MODE */
  LK_RES_KEY search_key = lock_create_search_key (oid, class_oid);
  LK_RES *res_ptr;
  bool writers_only;

  res_ptr = lk_Gl.m_obj_hash_table.find (thread_p, search_key);
  if (res_ptr == NULL)
    {
      return false;
    }
  /* find() leaves the resource mutex locked. */
  writers_only = lock_res_held_only_by_writers (res_ptr);
  pthread_mutex_unlock (&res_ptr->res_mutex);
  return writers_only;
#endif /* !SERVER_MODE */
}

/*
 * lock_has_other_tran_on_object () - does another transaction hold or wait for a lock on the object?
 *
 * return: true when the object's holder or waiter list has an entry of another transaction
 *   oid(in): the object
 *   class_oid(in): its class
 */
bool
lock_has_other_tran_on_object (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid)
{
#if !defined (SERVER_MODE)
  return false;
#else /* !SERVER_MODE */
  LK_RES_KEY search_key = lock_create_search_key (oid, class_oid);
  LK_RES *res_ptr;
  LK_ENTRY *entry;
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  bool found = false;

  res_ptr = lk_Gl.m_obj_hash_table.find (thread_p, search_key);
  if (res_ptr == NULL)
    {
      return false;
    }
  /* find() leaves the resource mutex locked. */
  for (entry = res_ptr->holder; entry != NULL && !found; entry = entry->next)
    {
      found = (entry->tran_index != tran_index);
    }
  for (entry = res_ptr->waiter; entry != NULL && !found; entry = entry->next)
    {
      found = (entry->tran_index != tran_index);
    }
  pthread_mutex_unlock (&res_ptr->res_mutex);
  return found;
#endif /* !SERVER_MODE */
}

/*
 * lock_class_has_other_writer () - does another transaction hold IX or a stronger lock on the class?
 *
 * Note: a writer keeps its class lock until it ends, so with no such holder no instance of the class has a change
 *	 that another transaction has not committed.
 */
bool
lock_class_has_other_writer (THREAD_ENTRY * thread_p, const OID * class_oid)
{
#if !defined (SERVER_MODE)
  return false;
#else /* !SERVER_MODE */
  LK_RES *res_ptr;
  LK_ENTRY *holder;
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  bool found = false;

  /* IX is a weak mode: its holders may be on the fastpath */
  res_ptr = lock_fp_enter_class_res (thread_p, class_oid);
  if (res_ptr == NULL)
    {
      return false;
    }
  for (holder = res_ptr->holder; holder != NULL && !found; holder = holder->next)
    {
      found = (holder->tran_index != tran_index && holder->granted_mode >= IX_LOCK);
    }
  lock_fp_leave_class_res (thread_p, res_ptr, class_oid);
  return found;
#endif /* !SERVER_MODE */
}

/*
 * lock_class_has_conflicting_holder () - does another transaction hold the class in a mode that conflicts with lock?
 *
 * Note: only granted modes count, not the mode a waiter or a converting holder waits for.
 */
bool
lock_class_has_conflicting_holder (THREAD_ENTRY * thread_p, const OID * class_oid, LOCK lock)
{
#if !defined (SERVER_MODE)
  return false;
#else /* !SERVER_MODE */
  LK_RES_KEY search_key = lock_create_search_key (class_oid, oid_Root_class_oid);
  LK_RES *res_ptr;
  LK_ENTRY *holder;
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  const bool is_weak = lock_fp_is_weak_mode (lock);
  bool found = false;

  /* a weak mode conflicts with no holder on the fastpath; another mode needs them in the holder list */
  res_ptr = (is_weak ? lk_Gl.m_obj_hash_table.find (thread_p, search_key)
	     : lock_fp_enter_class_res (thread_p, class_oid));
  if (res_ptr == NULL)
    {
      return false;
    }
  /* the resource mutex is locked. */
  for (holder = res_ptr->holder; holder != NULL && !found; holder = holder->next)
    {
      found = (holder->tran_index != tran_index && lock_compat (lock, holder->granted_mode) == LOCK_COMPAT_NO);
    }
  if (is_weak)
    {
      pthread_mutex_unlock (&res_ptr->res_mutex);
    }
  else
    {
      lock_fp_leave_class_res (thread_p, res_ptr, class_oid);
    }
  return found;
#endif /* !SERVER_MODE */
}

/*
 * lock_has_xlock - Does transaction have an exclusive lock on any resource ?
 *
 * return:
 *
 * Note:Find if the current transaction has any kind of exclusive lock
 *     on any lock resource.
 */
bool
lock_has_xlock (THREAD_ENTRY * thread_p)
{
#if !defined (SERVER_MODE)
  return lk_Standalone_has_xlock;
#else /* !SERVER_MODE */
  int tran_index;
  LK_TRAN_LOCK *tran_lock;
  LOCK lock_mode;
  LK_ENTRY *entry_ptr;
  int rv;

  /*
   * Exclusive locks in this context mean IX_LOCK, SIX_LOCK, X_LOCK and
   * SCH_M_LOCK.
   */
  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tran_lock = &lk_Gl.tran_lock_table[tran_index];
  rv = pthread_mutex_lock (&tran_lock->hold_mutex);

  /* 1. check root class lock */
  if (tran_lock->root_class_hold != NULL)
    {
      lock_mode = tran_lock->root_class_hold->granted_mode;
      if (lock_mode == X_LOCK || lock_mode == IX_LOCK || lock_mode == SIX_LOCK || lock_mode == SCH_M_LOCK)
	{
	  pthread_mutex_unlock (&tran_lock->hold_mutex);
	  return true;
	}
    }

  /* 2. check general class locks */
  entry_ptr = tran_lock->class_hold_list;
  while (entry_ptr != NULL)
    {
      lock_mode = entry_ptr->granted_mode;
      if (lock_mode == X_LOCK || lock_mode == IX_LOCK || lock_mode == SIX_LOCK || lock_mode == SCH_M_LOCK)
	{
	  pthread_mutex_unlock (&tran_lock->hold_mutex);
	  return true;
	}
      entry_ptr = entry_ptr->tran_next;
    }

  /* 3. checking instance locks is not needed. According to MGL ptotocol, an exclusive class lock has been acquired
   * with intention mode before an exclusive instance is acquired. */

  pthread_mutex_unlock (&tran_lock->hold_mutex);
  return false;
#endif /* !SERVER_MODE */
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * lock_has_lock_transaction - Does transaction have any lock on any resource ?
 *
 * return:
 *
 *   tran_index(in):
 *
 * Note:Find if given transaction has any kind of lock.
 *     Used by css_check_for_clients_down() to eliminate needless pinging.
 */
bool
lock_has_lock_transaction (int tran_index)
{
#if !defined (SERVER_MODE)
  return lk_Standalone_has_xlock;
#else /* !SERVER_MODE */
  LK_TRAN_LOCK *tran_lock;
  bool lock_hold;
  int rv;

  tran_lock = &lk_Gl.tran_lock_table[tran_index];
  rv = pthread_mutex_lock (&tran_lock->hold_mutex);
  if (tran_lock->root_class_hold != NULL || tran_lock->class_hold_list != NULL || tran_lock->inst_hold_list != NULL
      || tran_lock->non2pl_list != NULL)
    {
      lock_hold = true;
    }
  else
    {
      lock_hold = false;
    }
  pthread_mutex_unlock (&tran_lock->hold_mutex);

  return lock_hold;
#endif /* !SERVER_MODE */
}
#endif

/*
 * lock_is_waiting_transaction -
 *
 * return:
 *
 *   tran_index(in):
 */
bool
lock_is_waiting_transaction (int tran_index)
{
#if !defined (SERVER_MODE)
  return false;
#else /* !SERVER_MODE */
  tran_lock_waiters_array_type tran_lock_waiters;
  THREAD_ENTRY **thrd_array;
  size_t thrd_count, i;
  THREAD_ENTRY *thrd_ptr;

  thrd_count = 0;
  lock_get_transaction_lock_waiting_threads (tran_index, tran_lock_waiters, thrd_count);
  thrd_array = tran_lock_waiters.data ();

  for (i = 0; i < thrd_count; i++)
    {
      thrd_ptr = thrd_array[i];
      thread_lock_entry (thrd_ptr);
      if (LK_IS_LOCKWAIT_THREAD (thrd_ptr))
	{
	  thread_unlock_entry (thrd_ptr);
	  return true;
	}
      else
	{
	  if (thrd_ptr->lockwait != NULL || thrd_ptr->lockwait_state == (int) LOCK_SUSPENDED)
	    {
	      /* some strange lock wait state.. */
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LK_STRANGE_LOCK_WAIT, 5, thrd_ptr->lockwait,
		      thrd_ptr->lockwait_state, thrd_ptr->index, thrd_ptr->get_posix_id (), thrd_ptr->tran_index);
	    }
	}
      thread_unlock_entry (thrd_ptr);
    }

  return false;
#endif /* !SERVER_MODE */
}

/*
 * lock_get_class_lock - Get a pointer to lock heap entry acquired by
 *                       the current transaction on given class object
 *
 * return:
 *
 *   class_oid(in): target class object identifier
 *
 * Note:This function finds lock entry acquired by the current transaction
 *     on the given class and then return a pointer to the lock entry.
 */
LK_ENTRY *
lock_get_class_lock (THREAD_ENTRY * thread_p, const OID * class_oid)
{
#if !defined (SERVER_MODE)
  assert (false);

  return NULL;
#else /* !SERVER_MODE */
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *entry_ptr;
  int rv, tran_index;

  if (class_oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lk_get_class_lock_ptr",
	      "NULL ClassOID pointer");
      return NULL;
    }
  if (OID_ISNULL (class_oid))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lk_get_class_lock_ptr", "NULL_ClassOID");
      return NULL;
    }

  if (thread_p->type == thread_type::TT_LOADDB)
    {
      /* Loaddb workers does not acquire locks. Get tran_index of loaddb workers manager thread. */
      tran_index = thread_p->conn_entry->get_tran_index ();
    }
  else
    {
      tran_index = logtb_get_current_tran_index ();
    }

  if (tran_index == NULL_TRAN_INDEX)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lock_get_class_lock", "NULL_TRAN_INDEX");
      return NULL;
    }

  /* get a pointer to transaction lock info entry */
  tran_lock = &lk_Gl.tran_lock_table[tran_index];

  /* case 1: root class lock */
  if (OID_EQ (class_oid, oid_Root_class_oid))
    {
      rv = pthread_mutex_lock (&tran_lock->hold_mutex);
      entry_ptr = tran_lock->root_class_hold;
      pthread_mutex_unlock (&tran_lock->hold_mutex);
    }
  else
    {
      entry_ptr = lock_find_class_entry (tran_index, class_oid);
    }

  return entry_ptr;
#endif /* !SERVER_MODE */
}

void
lock_force_thread_timeout_lock (THREAD_ENTRY * thrd)
{
#if defined (SERVER_MODE)
  thread_lock_entry (thrd);
  if (LK_IS_LOCKWAIT_THREAD (thrd))
    {
      /* wake up the thread */
      lock_resume ((LK_ENTRY *) thrd->lockwait, LOCK_RESUMED_TIMEOUT);
    }
  else
    {
      if (thrd->lockwait != NULL || thrd->lockwait_state == (int) LOCK_SUSPENDED)
	{
	  /* some strange lock wait state.. */
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_STRANGE_LOCK_WAIT, 5, thrd->lockwait,
		  thrd->lockwait_state, thrd->index, thrd->get_posix_id (), thrd->tran_index);
	}
      /* release the thread entry mutex */
      thread_unlock_entry (thrd);
    }
#endif // SERVER_MODE
}

/*
 * lock_force_timeout_expired_wait_transactions - Transaction is timeout if its waiting time has
 *                           expired or it is interrupted
 *
 * return: true if the thread was timed out or
 *         false if the thread was not timed out.
 *
 * thrd_entry(in): thread entry pointer
 *
 * Note:If the given thread is waiting on a lock to be granted, and
 *     either its expiration time has expired or it is interrupted,
 *     the thread is timed-out.
 *     If NULL is given, it applies to all threads.
 */
static bool
lock_force_timeout_expired_wait_transactions (void *thrd_entry)
{
#if !defined (SERVER_MODE)
  return true;
#else /* !SERVER_MODE */
  bool ignore;
  THREAD_ENTRY *thrd;

  assert (thrd_entry != NULL);

  thrd = (THREAD_ENTRY *) thrd_entry;

  thread_lock_entry (thrd);
  if (LK_IS_LOCKWAIT_THREAD (thrd))
    {
      if (logtb_is_interrupted_tran (thrd, true, &ignore, thrd->tran_index)
	  || (thrd->tran_index > LOG_SYSTEM_TRAN_INDEX
	      && lk_Gl.tran_lock_table[thrd->tran_index].group.holds_interrupt ()))
	{
	  /* wake up the thread */
	  lock_resume ((LK_ENTRY *) thrd->lockwait, LOCK_RESUMED_INTERRUPT);
	  return true;
	}
      else if (LK_CAN_TIMEOUT (thrd->lockwait_msecs))
	{
	  struct timeval tv;
	  INT64 etime;

	  (void) gettimeofday (&tv, NULL);
	  etime = (tv.tv_sec * 1000000LL + tv.tv_usec) / 1000LL;
	  if (etime - thrd->lockwait_stime > thrd->lockwait_msecs)
	    {
	      /* wake up the thread */
	      lock_resume ((LK_ENTRY *) thrd->lockwait, LOCK_RESUMED_TIMEOUT);
	      return true;
	    }
	}

      /* release the thread entry mutex */
      thread_unlock_entry (thrd);
      return false;
    }
  else
    {
      if (thrd->lockwait != NULL || thrd->lockwait_state == (int) LOCK_SUSPENDED)
	{
	  /* some strange lock wait state.. */
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_STRANGE_LOCK_WAIT, 5, thrd->lockwait,
		  thrd->lockwait_state, thrd->index, thrd->get_posix_id (), thrd->tran_index);
	}

      /* release the thread entry mutex */
      thread_unlock_entry (thrd);
      return false;
    }
#endif /* !SERVER_MODE */
}

/*
 * lock_notify_isolation_incons - Notify of possible inconsistencies (no
 *                             repeatable reads) due to transaction isolation
 *                             level
 *
 * return: nothing.
 *
 *   fun(in): Function to notify
 *   args(in): Extra arguments for function
 *
 * Note:The current transaction is notified of any possible
 *              inconsistencies due to its isolation level. For each possible
 *              inconsistency the given function is called to decache any
 *              copies of the object.
 */
void
lock_notify_isolation_incons (THREAD_ENTRY * thread_p, bool (*fun) (const OID * class_oid, const OID * oid, void *args),
			      void *args)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  TRAN_ISOLATION isolation;
  int tran_index;
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *curr, *prev, *next;
  LK_ENTRY *incon_non2pl_list_header = NULL;
  LK_ENTRY *incon_non2pl_list_tail = NULL;
  bool ret_val;
  int rv;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  isolation = logtb_find_isolation (tran_index);
  if (isolation == TRAN_REPEATABLE_READ || isolation == TRAN_SERIALIZABLE)
    {
      return;			/* Nothing went to the non-2PL list */
    }

  lock_group_guard guard (lock_guard_group (tran_index), thread_p, LK_GROUP_NEVER_REFUSED);
  tran_lock = &lk_Gl.tran_lock_table[tran_index];
  rv = pthread_mutex_lock (&tran_lock->non2pl_mutex);

  prev = NULL;
  curr = tran_lock->non2pl_list;
  while (tran_lock->num_incons_non2pl > 0 && curr != NULL)
    {
      if (curr->granted_mode != INCON_NON_TWO_PHASE_LOCK)
	{
	  prev = curr;
	  curr = curr->tran_next;
	  continue;
	}

      /* curr->granted_mode == INCON_NON_TWO_PHASE_LOCK */
      assert (curr->res_head->key.type != LOCK_RESOURCE_INSTANCE || !OID_ISNULL (&curr->res_head->key.class_oid));

      ret_val = (*fun) (&curr->res_head->key.class_oid, &curr->res_head->key.oid, args);
      if (ret_val != true)
	{
	  /* the notification area is full */
	  pthread_mutex_unlock (&(tran_lock->non2pl_mutex));

	  goto end;
	}

      /* the non-2pl entry should be freed. */
      /* 1. remove it from transaction non2pl list */
      next = curr->tran_next;
      if (prev == NULL)
	{
	  tran_lock->non2pl_list = next;
	}
      else
	{
	  prev->tran_next = next;
	}

      tran_lock->num_incons_non2pl -= 1;

      /* 2. append current entry to incon_non2pl_list */
      curr->tran_next = NULL;
      if (incon_non2pl_list_header == NULL)
	{
	  incon_non2pl_list_header = curr;
	  incon_non2pl_list_tail = curr;
	}
      else
	{
	  incon_non2pl_list_tail->tran_next = curr;
	  incon_non2pl_list_tail = curr;
	}

      curr = next;
    }

  /* release transaction non2pl mutex */
  pthread_mutex_unlock (&tran_lock->non2pl_mutex);

end:

  curr = incon_non2pl_list_header;
  while (curr != NULL)
    {
      next = curr->tran_next;

      /* remove it from resource non2pl list and free it */
      lock_remove_non2pl (thread_p, curr, tran_index);

      curr = next;
    }

  return;
#endif /* !SERVER_MODE */
}

/*
 * lock_is_local_deadlock_detection_interval_up - Check local deadlock detection interval
 *
 * return:
 *
 * Note:check if the local deadlock detection should be performed.
 */
static bool
lock_is_local_deadlock_detection_interval_up (void)
{
#if defined (SERVER_MODE)
  struct timeval now, elapsed;
  double elapsed_sec;

  /* check deadlock detection interval */
  gettimeofday (&now, NULL);
  perfmon_diff_timeval (&elapsed, &lk_Gl.last_deadlock_run, &now);
  elapsed_sec = elapsed.tv_sec + (elapsed.tv_usec / 1000000.0);

  if (elapsed_sec < prm_get_float_value (PRM_ID_LK_RUN_DEADLOCK_INTERVAL))
    {
      return false;
    }

  /* update the last deadlock run time */
  lk_Gl.last_deadlock_run = now;

  return true;
#else /* !SERVER_MODE */
  return false;
#endif /* SERVER_MODE */
}

//
// lock_victimize_first_thread_mapfunc - map function on all entries until one lock waiter is victimized
//
// thread_ref (in)  : current thread
// stop_mapper (in) : output to stop mapper when a thread was victimized
// core (in)        : request worker core the waiter must run on, or -1 for any waiter
// victimized (out) : output true when a thread was victimized
//
static void
lock_victimize_first_thread_mapfunc (THREAD_ENTRY & thread_ref, bool & stop_mapper, int core, bool & victimized)
{
#if defined (SERVER_MODE)
  if (thread_ref.lockwait == NULL || (core >= 0 && css_get_request_core (thread_ref) != core)
      || lock_is_never_victim (thread_ref.tran_index))
    {
      return;
    }
  int tran_index = thread_ref.tran_index;
  if (lock_wakeup_deadlock_victim_timeout (tran_index))
    {
      stop_mapper = true;
      victimized = true;
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_LK_NOTENOUGH_ACTIVE_THREADS, 3,
	      (int) css_get_num_request_workers (), logtb_get_number_assigned_tran_indices (), tran_index);
    }
#endif // SERVER_MODE
}

#if defined (SERVER_MODE)
//
// lock_get_holder_waits - the waits behind tran_index as a lock holder that the last deadlock detection counted
//
static int
lock_get_holder_waits (int tran_index)
{
  return (tran_index > 0 && tran_index < lk_Gl.config.num_trans) ? lk_Gl.TWFG_node[tran_index].holder_waits : 0;
}
#endif // SERVER_MODE

/*
 * lock_detect_local_deadlock - Run the local deadlock detection
 *
 * return: nothing
 *
 * Note:Run the deadlock detection. For every cycle either timeout or
 *     abort a transaction. The timeout option is always preferred over
 *     the unilaterally abort option. When the unilaterally abort option
 *     is exercised, the youngest transaction in the cycle is selected.
 *     The youngest transaction is hopefully the one that has done less work.
 *
 *     First, allocate heaps for WFG table from local memory.
 *     Check whether deadlock(s) have been occurred or not.
 *
 *     Deadlock detection is performed via exhaustive loop construction
 *     which indicates the wait-for-relationship.
 *     If deadlock is detected,
 *     the first transaction which enables a cycle
 *     when scanning from the first of object lock table to the last of it.
 *
 *     The deadlock of victims are waken up and aborted by themselves.
 *
 *     Last, free WFG framework.
 */
static void
lock_detect_local_deadlock (THREAD_ENTRY * thread_p)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  int k, s, t;
  LK_RES *res_ptr;
  LK_ENTRY *hi, *hj;
  LK_WFG_NODE *TWFG_node;
  LK_WFG_EDGE *TWFG_edge;
  int i, rv;
  LOCK_COMPATIBILITY compat1, compat2;
  FILE *log_fp;

  /* initialize deadlock detection related structures */

  /* initialize transaction WFG node table.. The current transaction might be old deadlock victim. And, the transaction
   * may have not been aborted, until now. Even if the transaction(old deadlock victim) has not been aborted, set
   * checked_by_deadlock_detector of the transaction to true. */
  for (i = 1; i < lk_Gl.num_tran_indices; i++)
    {
      lk_Gl.TWFG_node[i].first_edge = -1;
      lk_Gl.TWFG_node[i].tran_edge_seq_num = 0;
      lk_Gl.TWFG_node[i].checked_by_deadlock_detector = true;
      lk_Gl.TWFG_node[i].holder_waits = 0;
    }

  /* initialize transaction WFG edge table */
  lk_Gl.TWFG_edge = lk_Gl.TWFG_edge_storage;
  lk_Gl.max_TWFG_edge = lk_Gl.config.min_twfg_edge_count;	/* initial value */
  for (i = 0; i < lk_Gl.config.min_twfg_edge_count; i++)
    {
      lk_Gl.TWFG_edge[i].to_tran_index = -1;
      lk_Gl.TWFG_edge[i].next = (i + 1);
    }
  lk_Gl.TWFG_edge[lk_Gl.max_TWFG_edge - 1].next = -1;
  lk_Gl.TWFG_free_edge_idx = 0;

  /* initialize global_edge_seq_num */
  lk_Gl.global_edge_seq_num = 0;

  /* initialize victim count */
  victim_count = 0;		/* used as index of victims array */

  /* hold the deadlock detection mutex */
  rv = pthread_mutex_lock (&lk_Gl.DL_detection_mutex);

  // *INDENT-OFF*
  lk_hashmap_iterator iterator { thread_p, lk_Gl.m_obj_hash_table };
  // *INDENT-ON*
  for (res_ptr = iterator.iterate (); res_ptr != NULL; res_ptr = iterator.iterate ())
    {
      /* holding resource mutex */
      if (res_ptr->holder == NULL)
	{
	  for (hi = res_ptr->waiter; hi != NULL; hi = hi->next)
	    {
	      if (lock_entry_is_prequeued (hi))
		{
		  break;
		}
	    }
	  if (res_ptr->waiter == NULL || hi != NULL)
	    {
	      /* no waiter; or the last holder left while an owner queued here is not asleep yet: it grants itself
	       * (lock_ask_row_handoff ()) */
	      continue;
	    }
	  else
	    {
#if defined(CUBRID_DEBUG)
	      FILE *lk_fp;
	      time_t cur_time;
	      char time_val[CTIME_MAX];

	      lk_fp = fopen ("lock_waiter_only_info.log", "a");
	      if (lk_fp != NULL)
		{
		  cur_time = time (NULL);
		  (void) ctime_r (&cur_time, time_val);
		  fprintf (lk_fp, "##########################################\n");
		  fprintf (lk_fp, "# current time: %s\n", time_val);
		  lock_dump_resource (lk_fp, res_ptr);
		  fprintf (lk_fp, "##########################################\n");
		  fclose (lk_fp);
		}
#endif /* CUBRID_DEBUG */
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LK_LOCK_WAITER_ONLY, 1, "lock_waiter_only_info.log");

	      if (res_ptr->total_holders_mode != NULL_LOCK)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_TOTAL_HOLDERS_MODE, 1, res_ptr->total_holders_mode);
		  res_ptr->total_holders_mode = NULL_LOCK;
		}
	      (void) lock_grant_blocked_waiter (thread_p, res_ptr);
	    }
	}

      /* among holders */
      for (hi = res_ptr->holder; hi != NULL; hi = hi->next)
	{
	  if (hi->blocked_mode == NULL_LOCK)
	    {
	      break;
	    }
	  for (hj = hi->next; hj != NULL; hj = hj->next)
	    {
	      assert (hi->granted_mode >= NULL_LOCK && hi->blocked_mode >= NULL_LOCK);
	      assert (hj->granted_mode >= NULL_LOCK && hj->blocked_mode >= NULL_LOCK);

	      compat1 = lock_compat (hj->blocked_mode, hi->granted_mode);
	      compat2 = lock_compat (hj->blocked_mode, hi->blocked_mode);
	      if (compat1 == LOCK_COMPAT_NO || compat2 == LOCK_COMPAT_NO)
		{
		  (void) lock_add_WFG_edge (hj->tran_index, hi->tran_index, true, hj->thrd_entry->lockwait_stime, hi,
					    hj);
		}

	      compat1 = lock_compat (hi->blocked_mode, hj->granted_mode);
	      if (compat1 == LOCK_COMPAT_NO)
		{
		  (void) lock_add_WFG_edge (hi->tran_index, hj->tran_index, true, hi->thrd_entry->lockwait_stime, hj,
					    hi);
		}
	    }
	}

      /* from waiters in the waiter to holders */
      for (hi = res_ptr->holder; hi != NULL; hi = hi->next)
	{
	  for (hj = res_ptr->waiter; hj != NULL; hj = hj->next)
	    {
	      assert (hi->granted_mode >= NULL_LOCK && hi->blocked_mode >= NULL_LOCK);
	      assert (hj->granted_mode >= NULL_LOCK && hj->blocked_mode >= NULL_LOCK);

	      compat1 = lock_compat (hj->blocked_mode, hi->granted_mode);
	      compat2 = lock_compat (hj->blocked_mode, hi->blocked_mode);
	      if (compat1 == LOCK_COMPAT_NO || compat2 == LOCK_COMPAT_NO)
		{
		  (void) lock_add_WFG_edge (hj->tran_index, hi->tran_index, true, hj->thrd_entry->lockwait_stime, hi,
					    hj);
		}
	    }
	}

      /* from waiters in the waiter to other waiters in the waiter */
      for (hi = res_ptr->waiter; hi != NULL; hi = hi->next)
	{
	  for (hj = hi->next; hj != NULL; hj = hj->next)
	    {
	      assert (hj->blocked_mode >= NULL_LOCK && hi->blocked_mode >= NULL_LOCK);

	      compat1 = lock_compat (hj->blocked_mode, hi->blocked_mode);
	      if (compat1 == LOCK_COMPAT_NO)
		{
		  (void) lock_add_WFG_edge (hj->tran_index, hi->tran_index, false, hj->thrd_entry->lockwait_stime, hi,
					    hj);
		}
	    }
	}
    }

  /* release DL detection mutex */
  pthread_mutex_unlock (&lk_Gl.DL_detection_mutex);

  /* simple notation for using in the following statements */
  TWFG_node = lk_Gl.TWFG_node;
  TWFG_edge = lk_Gl.TWFG_edge;

  /*
   * deadlock detection and victim selection
   */

  for (k = 1; k < lk_Gl.num_tran_indices; k++)
    {
      TWFG_node[k].current = TWFG_node[k].first_edge;
      TWFG_node[k].ancestor = -1;
    }
  for (k = 1; k < lk_Gl.num_tran_indices; k++)
    {
      if (TWFG_node[k].current == -1)
	{
	  continue;
	}
      s = k;
      TWFG_node[s].ancestor = -2;
      for (; s != -2;)
	{
	  if (TWFG_node[s].checked_by_deadlock_detector == false || TWFG_node[s].thrd_wait_stime == 0
	      || (TWFG_node[s].current != -1
		  && (TWFG_node[s].thrd_wait_stime > TWFG_edge[TWFG_node[s].current].edge_wait_stime)))
	    {
	      /* A new transaction started */
	      TWFG_node[s].first_edge = -1;
	      TWFG_node[s].current = -1;
	    }

	  if (TWFG_node[s].current == -1)
	    {
	      t = TWFG_node[s].ancestor;
	      TWFG_node[s].ancestor = -1;
	      s = t;
	      if (s != -2 && TWFG_node[s].current != -1)
		{
		  assert_release (TWFG_node[s].current >= 0 && TWFG_node[s].current < lk_Gl.max_TWFG_edge);
		  TWFG_node[s].current = TWFG_edge[TWFG_node[s].current].next;
		}
	      continue;
	    }

	  assert_release (TWFG_node[s].current >= 0 && TWFG_node[s].current < lk_Gl.max_TWFG_edge);

	  t = TWFG_edge[TWFG_node[s].current].to_tran_index;

	  if (t == -2)
	    {			/* old WFG edge */
	      TWFG_node[s].current = TWFG_edge[TWFG_node[s].current].next;
	      continue;
	    }

	  if (TWFG_node[t].current == -1)
	    {
	      TWFG_edge[TWFG_node[s].current].to_tran_index = -2;
	      TWFG_node[s].current = TWFG_edge[TWFG_node[s].current].next;
	      continue;
	    }

	  if (TWFG_node[t].checked_by_deadlock_detector == false || TWFG_node[t].thrd_wait_stime == 0
	      || TWFG_node[t].thrd_wait_stime > TWFG_edge[TWFG_node[t].current].edge_wait_stime)
	    {
	      TWFG_node[t].first_edge = -1;
	      TWFG_node[t].current = -1;
	      TWFG_edge[TWFG_node[s].current].to_tran_index = -2;
	      TWFG_node[s].current = TWFG_edge[TWFG_node[s].current].next;
	      continue;
	    }

	  if (TWFG_edge[TWFG_node[s].current].edge_seq_num < TWFG_node[t].tran_edge_seq_num)
	    {			/* old WFG edge */
	      TWFG_edge[TWFG_node[s].current].to_tran_index = -2;
	      TWFG_node[s].current = TWFG_edge[TWFG_node[s].current].next;
	      continue;
	    }

	  if (TWFG_node[t].ancestor != -1)
	    {
	      /* A deadlock cycle is found */
	      lock_select_deadlock_victim (thread_p, s, t);
	      if (victim_count >= lk_Gl.config.max_deadlock_victims)
		{
		  goto final_;
		}
	    }
	  else
	    {
	      TWFG_node[t].ancestor = s;
	      TWFG_node[t].candidate = TWFG_edge[TWFG_node[s].current].holder_flag;
	    }
	  s = t;
	}
    }

final_:

#if defined(ENABLE_SYSTEMTAP)
  if (victim_count > 0)
    {
      CUBRID_TRAN_DEADLOCK ();
    }
#endif /* ENABLE_SYSTEMTAP */

#if defined (ENABLE_UNUSED_FUNCTION)
  if (victim_count > 0)
    {
      size_t size_loc;
      char *ptr;
      FILE *fp = port_open_memstream (&ptr, &size_loc);

      if (fp)
	{
	  lock_dump_deadlock_victims (thread_p, fp);
	  port_close_memstream (fp, &ptr, &size_loc);

	  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_LK_DEADLOCK_SPECIFIC_INFO, 1, ptr);

	  if (ptr != NULL)
	    {
	      free (ptr);
	    }
	}
    }
#endif /* ENABLE_UNUSED_FUNCTION */

  /* dump deadlock cycle to event log file */
  for (k = 0; k < victim_count; k++)
    {
      log_fp = event_log_start (thread_p, "DEADLOCK");
      if (log_fp != NULL)
	{
	  if (lk_Gl.victims[k].log_entries == NULL)
	    {
	      event_log_end (thread_p);
	      continue;
	    }
	  lock_event_log_deadlock_locks (thread_p, log_fp, lk_Gl.victims[k].tran_index, lk_Gl.victims[k].log_trunc,
					 lk_Gl.victims[k].log_num_entries, lk_Gl.victims[k].log_entries);
	  event_log_end (thread_p);
	}

      free_and_init (lk_Gl.victims[k].log_entries);
    }

  /* Now solve the deadlocks (cycles) by executing the cycle resolution function (e.g., aborting victim) */
  for (k = 0; k < victim_count; k++)
    {
      if (lk_Gl.victims[k].can_timeout)
	{
	  (void) lock_wakeup_deadlock_victim_timeout (lk_Gl.victims[k].tran_index);
	}
      else
	{
	  (void) lock_wakeup_deadlock_victim_aborted (lk_Gl.victims[k].tran_index);
	}
    }
  /* the cycles lock_resolve_cycle_by_wake () took: the deferred wakes */
  lock_send_deadlock_wakes (thread_p);

  /* deallocate memory space used for deadlock detection */
  if (lk_Gl.TWFG_edge != lk_Gl.TWFG_edge_storage)
    {
      free_and_init (lk_Gl.TWFG_edge);
    }

  if (victim_count == 0)
    {
      if (lk_Gl.no_victim_case_count < 60)
	{
	  lk_Gl.no_victim_case_count += 1;
	}
      else
	{
	  /* Make sure that we have threads available for another client to execute, otherwise Panic... */
	  if (css_are_all_request_handlers_suspended ())
	    {
	      /* We must timeout at least one thread, so other clients can execute, otherwise, the server will hang. */
	      /* A queued request of a transaction may be the one that ends the waits: free a worker of its core first. */
	      int core = css_get_queued_transaction_request_core (lock_get_holder_waits);
	      bool victimized = false;

	      thread_get_manager ()->map_entries (lock_victimize_first_thread_mapfunc, core, victimized);
	      if (!victimized && core >= 0)
		{
		  thread_get_manager ()->map_entries (lock_victimize_first_thread_mapfunc, -1, victimized);
		}
	    }
	  lk_Gl.no_victim_case_count = 0;
	}
    }

  return;
#endif /* !SERVER_MODE */
}

#if 0				/* NOT_USED */
/*
 */

/*
 * lk_global_deadlock_detection: RUN THE GLOBAL DEADLOCK DETECTION
 * arguments:
 * returns/side-effects: nothing
 * Note: Run the deadlock detection. For every cycle either timeout or
 *              abort a transaction. The timeout option is always preferred
 *              over the unilaterally abort option. When the unilaterally
 *              abort option is exercised, the youngest transaction in the
 *              cycle is selected. The youngest transaction is hopefully the
 *              one that has done less work.
 */
void
lk_global_deadlock_detection (void)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  int i, j;
  WFG_CYCLE *cycles, *cur_cycle;
  WFG_CYCLE_CASE cycle_case;
  int num_victims;
  int tot_num_victims = 0;
  LK_DEADLOCK_VICTIM victims[LK_MAX_VICTIM_COUNT];
  LK_DEADLOCK_VICTIM *v_p;
  int tran_index;
  TRANID tranid;
  int can_timeout;
  int already_picked;
  int ok;
  int error;
  bool isvictim_tg_waiting;
  bool iscandidate_tg_waiting;

  /* 1. Find all the cycles that are currently involved in the system */
  cycle_case = WFG_CYCLE_YES_PRUNE;
  while (cycle_case == WFG_CYCLE_YES_PRUNE)
    {
      error = wfg_detect_cycle (&cycle_case, &cycles);

      if (error == NO_ERROR && (cycle_case == WFG_CYCLE_YES_PRUNE || cycle_case == WFG_CYCLE_YES))
	{
	  /* There are deadlocks, we must select a victim for each cycle. We try to break a cycle by timing out a
	   * transaction whenever is possible. In any other case, we select a victim for an unilaterally abort. */
	  num_victims = 0;
	  for (cur_cycle = cycles; cur_cycle != NULL && num_victims < LK_MAX_VICTIM_COUNT; cur_cycle = cur_cycle->next)
	    {
	      victims[num_victims].tran_index = NULL_TRAN_INDEX;
	      victims[num_victims].can_timeout = false;
	      already_picked = false;

	      /* Pick a victim for next cycle */
	      for (i = 0; i < cur_cycle->num_trans && already_picked == false; i++)
		{
		  tran_index = cur_cycle->waiters[i].tran_index;
		  for (j = 0; j < num_victims; j++)
		    {
		      if (tran_index == victims[j].tran_index)
			{
			  /* A victim for this cycle has already been picked. The index is part of another cycle */
			  already_picked = true;
			  break;
			}
		    }
		  if (already_picked != true)
		    {
		      tranid = logtb_find_tranid (tran_index);
		      can_timeout = LK_CAN_TIMEOUT (logtb_find_wait_msecs (tran_index));
		      /* Victim selection: 1) Avoid unactive transactions. 2) Prefer a waiter of TG resources. 3)
		       * Prefer a transaction with a closer tiemout. 4) Prefer the youngest transaction. */
		      /* Have we selected a victim or the currently victim is inactive (i.e., in rollback or commit
		       * process), select the new candidate as the victim. */
		      ok = 0;

		      /*
		       * never consider the unactive one as a victim
		       */
		      if (logtb_is_active (tranid) == false)
			continue;

		      if (victims[num_victims].tran_index == NULL_TRAN_INDEX
			  || (logtb_is_active (victims[num_victims].tranid) == false
			      && logtb_is_active (tranid) != false))
			{
			  ok = 1;
			}
		      else
			{
			  isvictim_tg_waiting = wfg_is_tran_group_waiting (victims[num_victims].tran_index);

			  iscandidate_tg_waiting = wfg_is_tran_group_waiting (tran_index);

			  if (isvictim_tg_waiting != NO_ERROR)
			    {
			      if (iscandidate_tg_waiting == NO_ERROR
				  || (victims[num_victims].can_timeout == false && can_timeout == true)
				  || (victims[num_victims].can_timeout == can_timeout
				      && LK_ISYOUNGER (tranid, victims[num_victims].tranid)))
				{
				  ok = 1;
				}
			    }
			  else
			    {
			      if (iscandidate_tg_waiting == NO_ERROR
				  && ((victims[num_victims].can_timeout == false && can_timeout == true)
				      || (victims[num_victims].can_timeout == can_timeout
					  && LK_ISYOUNGER (tranid, victims[num_victims].tranid))))
				{
				  ok = 1;
				}
			    }
			}

		      if (ok == 1)
			{
			  victims[num_victims].tran_index = tran_index;
			  victims[num_victims].tranid = tranid;
			  victims[num_victims].can_timeout = can_timeout;
			  victims[num_victims].cycle_fun = cur_cycle->waiters[i].cycle_fun;
			  victims[num_victims].args = cur_cycle->waiters[i].args;
			}
		    }
		}
	      if (already_picked != true && victims[num_victims].tran_index != NULL_TRAN_INDEX)
		{
		  num_victims++;
		}
	    }

	  /* Now, solve the deadlocks (cycles) by executing the cycle resolution function (e.g., aborting victim) */
	  for (i = 0; i < num_victims; i++)
	    {
	      *v_p = victims[i];
	      if (v_p->cycle_fun != NULL)
		{
		  /* There is a function to solve the cycle. */
		  if ((*v_p->cycle_fun) (v_p->tran_index, v_p->args) == NO_ERROR)
		    ok = true;
		  else
		    ok = false;
		}
	      else
		{
		  ok = false;
		}

	      /* If a function to break the cycle was not provided or the function failed, the transaction is
	       * aborted/timed-out */
	      if (ok == false)
		{
		  if (v_p->can_timeout == false)
		    {
		      if (lock_wakeup_deadlock_victim_aborted (v_p->tran_index) == false)
			msql_tm_abort_detected (v_p->tran_index, NULL);
		    }
		  else
		    {
		      if (lock_wakeup_deadlock_victim_timeout (v_p->tran_index) == false)
			msql_tm_timeout_detected (v_p->tran_index, NULL);
		    }
		}
	    }
	  wfg_free_cycle (cycles);

	  tot_num_victims += num_victims;

	  if (num_victims >= LK_MAX_VICTIM_COUNT)
	    cycle_case = WFG_CYCLE_YES_PRUNE;
	}
    }
#endif /* !SERVER_MODE */
}
#endif /* NOT_USED */

/*
 * lock_reacquire_crash_locks - Reacquire given (exclusive) locks
 *
 * return: returns one value of following three:
 *     (LK_GRANTED, LK_NOTGRANTED_DUE_TIMEOUT, LK_NOTGRANTED_DUE_ERROR)
 *
 *   acqlocks(in): list of locks to be acquired
 *   tran_index(in): transaction index
 *                 whose transaction needs to obtain the given locks
 *
 * Note:This function acquires locks (likely exclusive locks) which were
 *     acquired before a crash on behalf of the specified transaction.
 *
 *     Note: This function should only be called during recovery restart
 *           time. The function does not try to get all or none of the locks
 *           since they have already been granted to the transaction before
 *           the crash. If a lock cannot be granted, an error is set and
 *           returned, however, the fucntion will not stop acquiring the rest
 *           of the indicated locks.
 */
int
lock_reacquire_crash_locks (THREAD_ENTRY * thread_p, LK_ACQUIRED_LOCKS * acqlocks, int tran_index)
{
#if !defined (SERVER_MODE)
  return LK_GRANTED;
#else /* !SERVER_MODE */
  int granted = LK_GRANTED, r;
  unsigned int i;
  LK_ENTRY *dummy_ptr;

  if (acqlocks == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_BAD_ARGUMENT, 2, "lk_reacquire_crash_locks",
	      "NULL acqlocks pointer");
      return LK_NOTGRANTED_DUE_ERROR;
    }
  assert (!lk_Gl.tran_lock_table[tran_index].group.in_section ());

  /* reacquire given exclusive locks on behalf of the transaction */
  for (i = 0; i < acqlocks->nlocks; i++)
    {
      /*
       * lock wait duration       : LK_INFINITE_WAIT
       * conditional lock request : false
       */
      /* The stored key carries its type, so object locks and self-locks re-acquire through the same call. */
      r = lock_internal_perform_lock_object (thread_p, tran_index, acqlocks->locks[i].key, acqlocks->locks[i].lock,
					     LK_INFINITE_WAIT, &dummy_ptr, NULL);
      if (r != LK_GRANTED)
	{
	  er_log_debug (ARG_FILE_LINE, "lk_reacquire_crash_locks: The lock cannot be reacquired...");
	  granted = r;
	  continue;
	}
    }
  return granted;
#endif /* !SERVER_MODE */
}

#if defined (SERVER_MODE)
/*
 * lock_copy_key_for_log - Copy a lock resource key into an entry bound for the 2PC prepare record
 *
 * return: nothing
 *
 *   dest(out): key of the gathered entry
 *   src(in): key of the lock resource the entry was gathered from
 *
 * Note: The assignment carries the source's whole object representation, padding included, and the entry
 *       goes into the log verbatim. An LK_RES comes from malloc and lock_res_key_copy fills only the
 *       members the key's type selects, so the four bytes after `type` -- and, for a transaction
 *       self-lock, the eight bytes of `reserved` -- hold whatever the recycled resource left, and they
 *       reach the log too. Every reader dispatches on key.type and never looks at them, so this costs
 *       only the record's determinism: the same lock set can produce differing bytes.
 *
 *       This stays a named seam rather than three open-coded assignments so that trade can be revisited
 *       in one place. Filling the key member by member here instead would make the record a function of
 *       the lock set alone, at the cost of a per-type switch on the gather path.
 */
STATIC_INLINE void
lock_copy_key_for_log (LK_RES_KEY * dest, const LK_RES_KEY * src)
{
  *dest = *src;
}
#endif /* SERVER_MODE */

/*
 * lock_unlock_all_shared_get_all_exclusive - Release all shared type locks and
 *                              optionally list the exclusive type locks
 *
 * return: nothing
 *
 *   acqlocks(in/out):Get the list of acquired exclusive locks or NULL
 *
 * Note:Release all shared type locks (i.e., S_LOCK, IS_LOCK, SIX_LOCK
 *     -- demoted to IX_LOCK), and obtain all remianing locks (i.e.,
 *     exclusive locks such as IX_LOCK, X_LOCK).
 *
 *     Note: This function must be called during the two phase commit
 *           protocol of a distributed transaction.
 */
void
lock_unlock_all_shared_get_all_exclusive (THREAD_ENTRY * thread_p, LK_ACQUIRED_LOCKS * acqlocks)
{
#if !defined (SERVER_MODE)
  /* No locks in standalone */
  if (acqlocks != NULL)
    {
      acqlocks->nlocks = 0;
      acqlocks->locks = NULL;
    }
#else /* !SERVER_MODE */
  int tran_index;
  LK_TRAN_LOCK *tran_lock;
  int idx;
  LK_ENTRY *entry_ptr;
  LK_RES_KEY fp_key;		/* the key of a fastpath entry, which has no resource */
  int rv;

  /* some preparation */
  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  assert (!lk_Gl.tran_lock_table[tran_index].group.in_section ());

  /************************************/
  /* phase 1: unlock all shared locks */
  /************************************/
  lock_demote_all_shared_class_locks (thread_p, tran_index);
  lock_remove_all_inst_locks (thread_p, tran_index, NULL, S_LOCK);
  lock_remove_all_class_locks (thread_p, tran_index, S_LOCK);

  /************************************/
  /* phase 2: get all exclusive locks */
  /************************************/
  if (acqlocks != NULL)
    {
      /* get a pointer to transaction lock info entry */
      tran_lock = &lk_Gl.tran_lock_table[tran_index];

      /* hold transction lock hold mutex */
      rv = pthread_mutex_lock (&tran_lock->hold_mutex);

      /* get nlocks */
      acqlocks->nlocks = (unsigned int) (tran_lock->class_hold_count + tran_lock->inst_hold_count);
      if (tran_lock->root_class_hold != NULL)
	{
	  acqlocks->nlocks += 1;
	}

      /* allocate momory space for saving exclusive lock information */
      acqlocks->locks = (LK_ACQ_LOCK *) malloc (SIZEOF_LK_ACQ_LOCK * acqlocks->nlocks);
      if (acqlocks->locks == NULL)
	{
	  pthread_mutex_unlock (&tran_lock->hold_mutex);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  (size_t) (SIZEOF_LK_ACQ_LOCK * acqlocks->nlocks));
	  acqlocks->nlocks = 0;
	  return;
	}

      /* This buffer is written verbatim into the 2PC prepare record. Zero it so the padding that follows each
       * entry's lock member carries no uninitialized heap bytes. The key's own padding is not covered -- it
       * comes from the source resource, see lock_copy_key_for_log below. */
      memset (acqlocks->locks, 0, SIZEOF_LK_ACQ_LOCK * acqlocks->nlocks);

      /* initialize idx in acqlocks->locks array */
      idx = 0;

      /* collect root class lock information */
      entry_ptr = tran_lock->root_class_hold;
      if (entry_ptr != NULL)
	{
	  assert (tran_index == entry_ptr->tran_index);

	  fp_key = lock_create_search_key (&entry_ptr->key_oid, NULL);
	  lock_copy_key_for_log (&acqlocks->locks[idx].key,
				 entry_ptr->res_head != NULL ? &entry_ptr->res_head->key : &fp_key);
	  acqlocks->locks[idx].lock = entry_ptr->granted_mode;
	  idx += 1;
	}

      /* collect general class lock information */
      for (entry_ptr = tran_lock->class_hold_list; entry_ptr != NULL; entry_ptr = entry_ptr->tran_next)
	{
	  assert (tran_index == entry_ptr->tran_index);

	  fp_key = lock_create_search_key (&entry_ptr->key_oid, NULL);
	  lock_copy_key_for_log (&acqlocks->locks[idx].key,
				 entry_ptr->res_head != NULL ? &entry_ptr->res_head->key : &fp_key);
	  acqlocks->locks[idx].lock = entry_ptr->granted_mode;
	  idx += 1;
	}

      /* collect instance lock information. Transaction self-locks share inst_hold_list, keyed by MVCCID instead of
       * OID; they are carried too so an in-doubt inserter's self-lock is re-acquired at restart. */
      for (entry_ptr = tran_lock->inst_hold_list; entry_ptr != NULL; entry_ptr = entry_ptr->tran_next)
	{
	  assert (tran_index == entry_ptr->tran_index);

	  lock_copy_key_for_log (&acqlocks->locks[idx].key, &entry_ptr->res_head->key);
	  acqlocks->locks[idx].lock = entry_ptr->granted_mode;
	  idx += 1;
	}

      acqlocks->nlocks = idx;

      /* release transaction lock hold mutex */
      pthread_mutex_unlock (&tran_lock->hold_mutex);
    }
#endif /* !SERVER_MODE */
}

/*
 * lock_dump_acquired - Dump structure of acquired locks
 *
 * return: nothing
 *
 *   acqlocks(in): The acquired locks
 *
 * Note:Dump the structure of acquired locks
 */
void
lock_dump_acquired (FILE * fp, LK_ACQUIRED_LOCKS * acqlocks)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  unsigned int i;

  if (acqlocks->locks != NULL && acqlocks->nlocks > 0)
    {
      fprintf (fp, "Acquired_locks: count = %d\n", acqlocks->nlocks);
      for (i = 0; i < acqlocks->nlocks; i++)
	{
	  const LK_RES_KEY *key = &acqlocks->locks[i].key;
	  const char *mode = lock_to_lockmode_string (acqlocks->locks[i].lock);

	  if (key->type == LOCK_RESOURCE_TRANSACTION)
	    {
	      fprintf (fp, "   tran_mvccid|%llu| %s\n", (unsigned long long) key->mvccid, mode);
	    }
	  else
	    {
	      fprintf (fp, "   |%d|%d|%d| %s\n", OID_AS_ARGS (&key->oid), mode);
	    }
	}
    }
#endif /* !SERVER_MODE */
}

/*
 * xlock_dump - Dump the contents of lock table
 *
 * return: nothing
 *
 *   outfp(in): FILE stream where to dump the lock table. If NULL is given,
 *            it is dumped to stdout.
 *
 * Note:Dump the lock and waiting tables for both objects and pages.
 *              That is, the lock activity of the datbase. It may be useful
 *              for finding concurrency problems and locking bottlenecks on
 *              an application, so that you can set the appropiate isolation
 *              level or modify the design of the application.
 */
void
xlock_dump (THREAD_ENTRY * thread_p, FILE * outfp, int is_contention)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  const char *client_prog_name;	/* Client program name for tran */
  const char *client_user_name;	/* Client user name for tran */
  const char *client_host_name;	/* Client host for tran */
  int client_pid;		/* Client process id for tran */
  TRAN_ISOLATION isolation;	/* Isolation for client tran */
  TRAN_STATE state;
  int wait_msecs;
  int old_wait_msecs = 0;	/* Old transaction lock wait */
  int tran_index;
  LK_RES *res_ptr;
  int num_locked, num_entry_alloc, num_resource_alloc;
  size_t size_alloc;
  float lock_timeout_sec;
  char lock_timeout_string[64];

  if (outfp == NULL)
    {
      outfp = stdout;
    }

  fprintf (outfp, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_NEWLINE));
  fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_DUMP_LOCK_TABLE),
	   prm_get_integer_value (PRM_ID_LK_ESCALATION_AT), prm_get_float_value (PRM_ID_LK_RUN_DEADLOCK_INTERVAL));

  /* Don't get block from anything when dumping object lock table. */
  old_wait_msecs = xlogtb_reset_wait_msecs (thread_p, LK_FORCE_ZERO_WAIT);

  /* Dump some information about all transactions */
  fprintf (outfp, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_NEWLINE));
  for (tran_index = 0; tran_index < lk_Gl.num_tran_indices; tran_index++)
    {
      if (logtb_find_client_name_host_pid (tran_index, &client_prog_name, &client_user_name, &client_host_name,
					   &client_pid) != NO_ERROR)
	{
	  /* Likely this index is not assigned */
	  continue;
	}
      isolation = logtb_find_isolation (tran_index);
      state = logtb_find_state (tran_index);
      wait_msecs = logtb_find_wait_msecs (tran_index);
      lock_timeout_sec = lock_wait_msecs_to_secs (wait_msecs);

      if (lock_timeout_sec > 0)
	{
	  sprintf (lock_timeout_string, ": %.2f", lock_timeout_sec);
	}
      else if ((int) lock_timeout_sec == LK_ZERO_WAIT || (int) lock_timeout_sec == LK_FORCE_ZERO_WAIT)
	{
	  sprintf (lock_timeout_string, ": No wait");
	}
      else if ((int) lock_timeout_sec == LK_INFINITE_WAIT)
	{
	  sprintf (lock_timeout_string, ": Infinite wait");
	}
      else
	{
	  assert_release (0);
	  sprintf (lock_timeout_string, ": %d", (int) lock_timeout_sec);
	}

      fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_DUMP_TRAN_IDENTIFIERS),
	       tran_index, client_prog_name, client_user_name, client_host_name, client_pid);
      fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_DUMP_TRAN_ISOLATION),
	       log_isolation_string (isolation));
      fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_DUMP_TRAN_STATE),
	       log_state_string (state));
      fprintf (outfp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_DUMP_TRAN_TIMEOUT_PERIOD),
	       lock_timeout_string);
      fprintf (outfp, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOCK, MSGCAT_LK_NEWLINE));
    }

  /* the dump reads the resources: bring the fastpath locks into them */
  lock_fp_transfer_every_class (thread_p);

  /* compute number of lock res entries */
  num_locked = (int) lk_Gl.m_obj_hash_table.get_element_count ();
  num_resource_alloc = (int) lk_Gl.m_obj_hash_table.get_alloc_element_count ();
  num_entry_alloc = (int) lk_Gl.obj_free_entry_list.alloc_cnt;
  size_alloc = (num_entry_alloc * sizeof (LK_ENTRY)) + (num_resource_alloc * sizeof (LK_RES));

  /* dump object lock table */
  fprintf (outfp, "Object Lock Table:\n");
  fprintf (outfp, "\tCurrent number of objects which are locked    = %d\n", num_locked);
  fprintf (outfp, "\tCurrent number of objects which are allocated = %d\n", num_resource_alloc);
  if (size_alloc < ONE_K)
    {
      fprintf (outfp, "\tCurrent size of objects which are allocated = %" PRIu64 "\n\n", size_alloc);
    }
  else if (size_alloc >= ONE_K && size_alloc < ONE_M)
    {
      fprintf (outfp, "\tCurrent size of objects which are allocated = %" PRIu64 "K\n\n", size_alloc / ONE_K);
    }
  else
    {
      fprintf (outfp, "\tCurrent size of objects which are allocated = %" PRIu64 "M\n\n", size_alloc / ONE_M);
    }

  // *INDENT-OFF*
  lk_hashmap_iterator iterator { thread_p, lk_Gl.m_obj_hash_table };
  // *INDENT-ON*
  for (res_ptr = iterator.iterate (); res_ptr != NULL; res_ptr = iterator.iterate ())
    {
      if (!is_contention || (res_ptr->holder != NULL && res_ptr->holder->blocked_mode != NULL_LOCK)
	  || res_ptr->waiter != NULL)
	{
	  lock_dump_resource (thread_p, outfp, res_ptr);
	}
    }

  /* Reset the wait back to the way it was */
  (void) xlogtb_reset_wait_msecs (thread_p, old_wait_msecs);
#endif /* !SERVER_MODE */
}

/*
 * lock_initialize_composite_lock -
 *
 * return: error code
 *
 *   comp_lock(in):
 */
int
lock_initialize_composite_lock (THREAD_ENTRY * thread_p, LK_COMPOSITE_LOCK * comp_lock)
{
#if !defined (SERVER_MODE)
  return NO_ERROR;
#else /* !SERVER_MODE */
  LK_LOCKCOMP *lockcomp;

  lockcomp = &(comp_lock->lockcomp);
  lockcomp->tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  lockcomp->wait_msecs = logtb_find_wait_msecs (lockcomp->tran_index);
  lockcomp->class_list = NULL;
  lockcomp->root_class_ptr = NULL;
  return NO_ERROR;
#endif /* !SERVER_MODE */
}

/*
 * lock_add_composite_lock -
 *
 * return: error code
 *
 *   comp_lock(in):
 *   oid(in):
 *   class_oid(in):
 *   lock(in):
 */
int
lock_add_composite_lock (THREAD_ENTRY * thread_p, LK_COMPOSITE_LOCK * comp_lock, const OID * oid, const OID * class_oid)
{
#if !defined (SERVER_MODE)
  return NO_ERROR;
#else /* !SERVER_MODE */
  LK_LOCKCOMP *lockcomp;
  LK_LOCKCOMP_CLASS *lockcomp_class;
  OID *p;
  int max_oids;
  bool need_free;
  int ret = NO_ERROR;
  lock_group_guard guard (lock_guard_group (comp_lock->lockcomp.tran_index), thread_p, LK_GROUP_ACQUIRE);

  if (!guard.admitted ())
    {
      return ER_FAILED;
    }

  need_free = false;		/* init */

  lockcomp = &(comp_lock->lockcomp);
  for (lockcomp_class = lockcomp->class_list; lockcomp_class != NULL; lockcomp_class = lockcomp_class->next)
    {
      if (OID_EQ (class_oid, &lockcomp_class->class_oid))
	{
	  break;
	}
    }

  if (lockcomp_class == NULL)
    {				/* class is not found */
      /* allocate lockcomp_class */
      lockcomp_class = (LK_LOCKCOMP_CLASS *) db_private_alloc (thread_p, sizeof (LK_LOCKCOMP_CLASS));
      if (lockcomp_class == NULL)
	{
	  ret = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto exit_on_error;
	}

      need_free = true;

      lockcomp_class->inst_oid_space = NULL;	/* init */

      if (lockcomp->root_class_ptr == NULL)
	{
	  lockcomp->root_class_ptr = lock_get_class_lock (thread_p, oid_Root_class_oid);
	}

      /* initialize lockcomp_class */
      COPY_OID (&lockcomp_class->class_oid, class_oid);
      if (lock_internal_perform_lock_object
	  (thread_p, lockcomp->tran_index, lock_create_search_key (class_oid, NULL), IX_LOCK, lockcomp->wait_msecs,
	   &lockcomp_class->class_lock_ptr, lockcomp->root_class_ptr) != LK_GRANTED)
	{
	  ret = ER_FAILED;
	  goto exit_on_error;
	}
      if (IS_WRITE_EXCLUSIVE_LOCK (lockcomp_class->class_lock_ptr->granted_mode))
	{
	  lockcomp_class->inst_oid_space = NULL;
	}
      else
	{
	  if (LK_COMPOSITE_LOCK_OID_INCREMENT < prm_get_integer_value (PRM_ID_LK_ESCALATION_AT))
	    {
	      lockcomp_class->max_inst_oids = LK_COMPOSITE_LOCK_OID_INCREMENT;
	    }
	  else
	    {
	      lockcomp_class->max_inst_oids = prm_get_integer_value (PRM_ID_LK_ESCALATION_AT);
	    }

	  lockcomp_class->inst_oid_space =
	    (OID *) db_private_alloc (thread_p, sizeof (OID) * lockcomp_class->max_inst_oids);
	  if (lockcomp_class->inst_oid_space == NULL)
	    {
	      ret = ER_OUT_OF_VIRTUAL_MEMORY;
	      goto exit_on_error;
	    }
	  lockcomp_class->num_inst_oids = 0;
	}

      /* connect lockcomp_class into the class_list of lockcomp */
      lockcomp_class->next = lockcomp->class_list;
      lockcomp->class_list = lockcomp_class;

      need_free = false;
    }

  if (lockcomp_class->class_lock_ptr->granted_mode < X_LOCK)
    {
      if (lockcomp_class->num_inst_oids == lockcomp_class->max_inst_oids)
	{
	  if (lockcomp_class->max_inst_oids < prm_get_integer_value (PRM_ID_LK_ESCALATION_AT))
	    {
	      if ((lockcomp_class->max_inst_oids + LK_COMPOSITE_LOCK_OID_INCREMENT) <
		  prm_get_integer_value (PRM_ID_LK_ESCALATION_AT))
		{
		  max_oids = lockcomp_class->max_inst_oids + LK_COMPOSITE_LOCK_OID_INCREMENT;
		}
	      else
		{
		  max_oids = prm_get_integer_value (PRM_ID_LK_ESCALATION_AT);
		}
	      p = (OID *) db_private_realloc (thread_p, lockcomp_class->inst_oid_space, sizeof (OID) * max_oids);
	      if (p == NULL)
		{
		  ret = ER_OUT_OF_VIRTUAL_MEMORY;
		  goto exit_on_error;
		}

	      lockcomp_class->inst_oid_space = p;
	      lockcomp_class->max_inst_oids = max_oids;
	    }
	}

      if (lockcomp_class->num_inst_oids < lockcomp_class->max_inst_oids)
	{
	  COPY_OID (&lockcomp_class->inst_oid_space[lockcomp_class->num_inst_oids], oid);
	  lockcomp_class->num_inst_oids++;
	}
      /* else, lockcomp_class->max_inst_oids equals PRM_LK_ESCALATION_AT. lock escalation will be performed. so no more
       * instance OID is stored. */
    }

  assert (ret == NO_ERROR);

end:

  if (need_free)
    {
      if (lockcomp_class->inst_oid_space)
	{
	  db_private_free_and_init (thread_p, lockcomp_class->inst_oid_space);
	}
      db_private_free_and_init (thread_p, lockcomp_class);
    }

  return ret;

exit_on_error:

  assert (ret != NO_ERROR);
  if (ret == NO_ERROR)
    {
      ret = ER_FAILED;
    }

  goto end;
#endif /* !SERVER_MODE */
}

/*
 * lock_finalize_composite_lock -
 *
 * return:
 *
 *   comp_lock(in):
 */
int
lock_finalize_composite_lock (THREAD_ENTRY * thread_p, LK_COMPOSITE_LOCK * comp_lock)
{
#if !defined (SERVER_MODE)
  return LK_GRANTED;
#else /* !SERVER_MODE */
  LK_LOCKCOMP *lockcomp;
  LK_LOCKCOMP_CLASS *lockcomp_class;
  LK_ENTRY *dummy;
  int i, value = LK_GRANTED;
  lock_group_guard guard (lock_guard_group (comp_lock->lockcomp.tran_index), thread_p, LK_GROUP_ACQUIRE);

  if (!guard.admitted ())
    {
      lock_abort_composite_lock (comp_lock);
      return guard.lock_result ();
    }

  lockcomp = &(comp_lock->lockcomp);
  for (lockcomp_class = lockcomp->class_list; lockcomp_class != NULL; lockcomp_class = lockcomp_class->next)
    {
      if (IS_WRITE_EXCLUSIVE_LOCK (lockcomp_class->class_lock_ptr->granted_mode)
	  || lockcomp_class->num_inst_oids == prm_get_integer_value (PRM_ID_LK_ESCALATION_AT))
	{
	  /* hold X_LOCK on the class object */
	  value =
	    lock_internal_perform_lock_object (thread_p, lockcomp->tran_index,
					       lock_create_search_key (&lockcomp_class->class_oid, NULL), X_LOCK,
					       lockcomp->wait_msecs, &dummy, lockcomp->root_class_ptr);
	  if (value != LK_GRANTED)
	    {
	      break;
	    }
	}
      else
	{
	  /* hold X_LOCKs on the instance objects */
	  for (i = 0; i < lockcomp_class->num_inst_oids; i++)
	    {
	      value = lock_internal_perform_lock_object (thread_p, lockcomp->tran_index,
							 lock_create_search_key (&lockcomp_class->inst_oid_space[i],
										 &lockcomp_class->class_oid), X_LOCK,
							 lockcomp->wait_msecs, &dummy, lockcomp_class->class_lock_ptr);
	      if (value != LK_GRANTED)
		{
		  break;
		}
	    }
	  if (value != LK_GRANTED)
	    {
	      break;
	    }
	}
    }

  /* free alloced memory for composite locking */
  lock_abort_composite_lock (comp_lock);

  return value;
#endif /* !SERVER_MODE */
}

/*
 * lock_abort_composite_lock -
 *
 * return:
 *
 *   comp_lock(in):
 */
void
lock_abort_composite_lock (LK_COMPOSITE_LOCK * comp_lock)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  LK_LOCKCOMP *lockcomp;
  LK_LOCKCOMP_CLASS *lockcomp_class;

  lockcomp = &(comp_lock->lockcomp);
  lockcomp->tran_index = NULL_TRAN_INDEX;
  lockcomp->wait_msecs = 0;
  while (lockcomp->class_list != NULL)
    {
      lockcomp_class = lockcomp->class_list;
      lockcomp->class_list = lockcomp_class->next;
      if (lockcomp_class->inst_oid_space)
	{
	  db_private_free_and_init (NULL, lockcomp_class->inst_oid_space);
	}
      db_private_free_and_init (NULL, lockcomp_class);
    }

#endif /* !SERVER_MODE */
}

/*
 * lock_get_number_object_locks - Number of object lock entries
 *
 * return:
 *
 * Note:Find the number of total object lock entries of all
 *              transactions
 */
unsigned int
lock_get_number_object_locks (void)
{
#if defined(SA_MODE)
  return 0;
#else
  return (unsigned int) lk_Gl.m_obj_hash_table.get_element_count ();
#endif
}

/*
 * lock_set_never_victim () - keep the transaction out of the deadlock victims, or put it back
 *
 *   tran_index(in): the transaction
 *   never_victim(in): true: the deadlock detector ends a cycle of the transaction at another transaction of the cycle,
 *		       and does not time out a wait of the transaction to free a worker
 *
 * Note: for a lock wait that must end with the lock granted (xbtree_load_online_index ()). A cycle in which no
 *	 transaction may be the victim stays, so such waits must not be able to wait for each other.
 */
void
lock_set_never_victim (int tran_index, bool never_victim)
{
#if defined (SERVER_MODE)
  __atomic_store_n (&lk_Gl.tran_lock_table[tran_index].never_victim, never_victim, __ATOMIC_RELEASE);
#endif /* SERVER_MODE */
}

/* lock_clear_deadlock_victim:
 *
 * tran_index(in):
 */
void
lock_clear_deadlock_victim (int tran_index)
{
#if !defined (SERVER_MODE)
  return;
#else /* !SERVER_MODE */
  int rv;
  lock_group_guard guard (lock_guard_group (tran_index), NULL, LK_GROUP_NEVER_REFUSED);

  /* a sibling in the section may be returning on the victim state this clears */
  assert (!lk_Gl.tran_lock_table[tran_index].group.in_section ());

  /* communication with deadlock detector */
  if (lk_Gl.TWFG_node[tran_index].checked_by_deadlock_detector)
    {
      lk_Gl.TWFG_node[tran_index].checked_by_deadlock_detector = false;
    }
  if (lk_Gl.TWFG_node[tran_index].DL_victim)
    {
      rv = pthread_mutex_lock (&lk_Gl.DL_detection_mutex);
      lk_Gl.TWFG_node[tran_index].DL_victim = false;
      pthread_mutex_unlock (&lk_Gl.DL_detection_mutex);

      // reset its tran_abort_reason
      lock_set_tran_abort_reason (tran_index, TRAN_NORMAL);
    }
#endif /* !SERVER_MODE */
}

#if defined(SERVER_MODE)
/*
 * lock_increment_class_granules () - increment the lock counter for a class
 * return : void
 * class_entry (in/out)	     : class entry
 *
 */
static void
lock_increment_class_granules (LK_ENTRY * class_entry)
{
  if (class_entry == NULL || OID_IS_ROOTOID (&class_entry->key_oid))
    {
      return;
    }

  class_entry->ngranules++;
  if (class_entry->class_entry != NULL && !OID_IS_ROOTOID (&class_entry->class_entry->key_oid))
    {
      /* This is a class in a class hierarchy so increment the number of granules for the superclass */
      class_entry->class_entry->ngranules++;
    }
}

/*
 * lock_decrement_class_granules () - decrement the lock counter for a class
 * return : void
 * class_entry (in/out)	     : class entry
 *
 */
static void
lock_decrement_class_granules (LK_ENTRY * class_entry)
{
  if (class_entry == NULL || OID_IS_ROOTOID (&class_entry->key_oid))
    {
      return;
    }

  class_entry->ngranules--;
  if (class_entry->class_entry != NULL && !OID_IS_ROOTOID (&class_entry->class_entry->key_oid))
    {
      /* This is a class in a class hierarchy so decrement the number of granules for the superclass */
      class_entry->class_entry->ngranules--;
    }
}
#endif /* SERVER_MODE */

/*
 * lock_get_lock_holder_tran_index -
 *
 * return:
 *  out_buf(out):
 *  waiter_index(in):
 *  res (in):
 *
 *  note : caller must free *out_buf.
 */
int
lock_get_lock_holder_tran_index (THREAD_ENTRY * thread_p, char **out_buf, int waiter_index, LK_RES * res)
{
#if !defined (SERVER_MODE)
  if (res == NULL)
    {
      return NO_ERROR;
    }

  if (out_buf == NULL)
    {
      assert_release (0);
      return ER_FAILED;
    }

  *out_buf = NULL;

  return NO_ERROR;

#else

#define HOLDER_ENTRY_LENGTH (12)
  int rv;
  LK_ENTRY *holder, *waiter;
  int holder_number = 0;
  int buf_size, n, remained_size;
  bool is_valid = false;	/* validation check */
  char *buf, *p;
  MVCCID owners[DEFAULT_WAIT_USERS];	/* the owners some holders of the row wait on for it */
  int nowners = 0, owner, i;

  if (res == NULL)
    {
      return NO_ERROR;
    }

  if (out_buf == NULL)
    {
      assert_release (0);
      return ER_FAILED;
    }

  *out_buf = NULL;

  rv = pthread_mutex_lock (&res->res_mutex);
  if (rv != 0)
    {
      return ER_FAILED;
    }

  if (OID_ISNULL (&res->key.oid))
    {
      pthread_mutex_unlock (&res->res_mutex);
      return NO_ERROR;
    }

  waiter = res->waiter;
  while (waiter != NULL)
    {
      if (waiter->tran_index == waiter_index)
	{
	  is_valid = true;
	  break;
	}
      waiter = waiter->next;
    }

  if (is_valid == false)
    {
      holder = res->holder;
      while (holder != NULL)
	{
	  if (holder->blocked_mode != NULL_LOCK && holder->tran_index == waiter_index)
	    {
	      is_valid = true;
	      break;
	    }
	  holder = holder->next;
	}
    }

  if (is_valid == false)
    {
      /* not a valid waiter of this resource */
      pthread_mutex_unlock (&res->res_mutex);
      return NO_ERROR;
    }

  holder = res->holder;
  while (holder != NULL)
    {
      if (holder->tran_index != waiter_index)
	{
	  holder_number++;
	  if (res->key.type == LOCK_RESOURCE_INSTANCE && nowners < DEFAULT_WAIT_USERS)
	    {
	      nowners = lock_add_row_wait_owner (owners, nowners, holder->tran_index, &res->key.oid);
	    }
	}
      holder = holder->next;
    }

  if (holder_number == 0)
    {
      pthread_mutex_unlock (&res->res_mutex);
      return NO_ERROR;
    }

  buf_size = (holder_number + nowners) * HOLDER_ENTRY_LENGTH + 1;
  buf = (char *) malloc (sizeof (char) * buf_size);

  if (buf == NULL)
    {
      pthread_mutex_unlock (&res->res_mutex);

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) buf_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  remained_size = buf_size;
  p = buf;

  /* write first holder index */
  holder = res->holder;
  while (holder && holder->tran_index == waiter_index)
    {
      holder = holder->next;
    }

  assert_release (holder != NULL);

  n = snprintf (p, remained_size, "%d", holder->tran_index);
  remained_size -= n;
  p += n;
  assert_release (remained_size >= 0);

  /* write remained holder index */
  holder = holder->next;
  while (holder != NULL)
    {
      if (holder->tran_index != waiter_index)
	{
	  n = snprintf (p, remained_size, ", %d", holder->tran_index);
	  remained_size -= n;
	  p += n;
	  assert_release (remained_size >= 0);
	}
      holder = holder->next;
    }

  pthread_mutex_unlock (&res->res_mutex);

  /* a holder waiting on an owner for this row: name the owner too, as the owner's row lock did */
  for (i = 0; i < nowners; i++)
    {
      owner = lock_find_self_lock_owner (thread_p, owners[i]);
      if (owner != NULL_TRAN_INDEX && owner != waiter_index)
	{
	  n = snprintf (p, remained_size, ", %d", owner);
	  remained_size -= n;
	  p += n;
	  assert_release (remained_size >= 0);
	}
    }

  *out_buf = buf;

  return NO_ERROR;
#endif
}

/*
 * lock_wait_state_to_string () - Translate lock wait state into string
 *                                representation
 *   return:
 *   state(in): lock wait state
 */
const char *
lock_wait_state_to_string (int state)
{
  switch (state)
    {
    case LOCK_SUSPENDED:
      return "SUSPENDED";
    case LOCK_RESUMED:
      return "RESUMED";
    case LOCK_RESUMED_TIMEOUT:
      return "RESUMED_TIMEOUT";
    case LOCK_RESUMED_DEADLOCK_TIMEOUT:
      return "RESUMED_DEADLOCK_TIMEOUT";
    case LOCK_RESUMED_ABORTED:
      return "RESUMED_ABORTED";
    case LOCK_RESUMED_ABORTED_FIRST:
      return "RESUMED_ABORTED_FIRST";
    case LOCK_RESUMED_ABORTED_OTHER:
      return "RESUMED_ABORTED_OTHER";
    case LOCK_RESUMED_INTERRUPT:
      return "RESUMED_INTERRUPT";
    case LOCK_RESUMED_RECHECK:
      return "RESUMED_RECHECK";
    }
  return "UNKNOWN";
}

/*
 * lock dump to event log file (lock timeout, deadlock)
 */

#if defined(SERVER_MODE)
/*
 * lock_event_log_tran_locks - dump transaction locks to event log file
 *   return:
 *   thread_p(in):
 *   log_fp(in):
 *   tran_index(in):
 *
 *   note: for deadlock
 */
static void
lock_event_log_tran_locks (THREAD_ENTRY * thread_p, FILE * log_fp, int tran_index)
{
  int rv, i, indent = 2;
  LK_TRAN_LOCK *tran_lock;
  LK_ENTRY *entry;
  LK_WAIT_TARGET target;

  assert (csect_check_own (thread_p, CSECT_EVENT_LOG_FILE) == 1);

  fprintf (log_fp, "hold:\n");

  tran_lock = &lk_Gl.tran_lock_table[tran_index];
  rv = pthread_mutex_lock (&tran_lock->hold_mutex);

  entry = tran_lock->inst_hold_list;
  for (i = 0; entry != NULL && i < MAX_NUM_LOCKS_DUMP_TO_EVENT_LOG; entry = entry->tran_next, i++)
    {
      assert (tran_index == entry->tran_index);

      fprintf (log_fp, "%*clock: %*s", indent, ' ', LOCK_MODE_STR_MAX_LENGTH,
	       lock_to_lockmode_string (entry->granted_mode));

      SET_EMULATE_THREAD_WITH_LOCK_ENTRY (thread_p, entry);
      lock_event_log_lock_info (thread_p, log_fp, entry, NULL);

      event_log_sql_string (thread_p, log_fp, &entry->xasl_id, indent);
      event_log_bind_values (thread_p, log_fp, tran_index, entry->bind_index_in_tran);

      fprintf (log_fp, "\n");

      CLEAR_EMULATE_THREAD (thread_p);
    }

  if (entry != NULL)
    {
      fprintf (log_fp, "%*c...\n", indent, ' ');
    }

  entry = tran_lock->waiting;
  if (entry != NULL)
    {
      fprintf (log_fp, "wait:\n");
      fprintf (log_fp, "%*clock: %*s", indent, ' ', LOCK_MODE_STR_MAX_LENGTH,
	       lock_to_lockmode_string (entry->blocked_mode));

      SET_EMULATE_THREAD_WITH_LOCK_ENTRY (thread_p, entry);

      lock_event_log_lock_info (thread_p, log_fp, entry,
				lock_get_wait_target_locked (tran_lock, entry, &target) ? &target : NULL);

      event_log_sql_string (thread_p, log_fp, &entry->xasl_id, indent);
      event_log_bind_values (thread_p, log_fp, tran_index, entry->bind_index_in_tran);

      fprintf (log_fp, "\n");
    }
  CLEAR_EMULATE_THREAD (thread_p);

  pthread_mutex_unlock (&tran_lock->hold_mutex);
}

/*
 * lock_res_has_entry - whether entry is on res_ptr as tran_index's lock, with res_ptr->res_mutex held
 *
 * Note: entry is only compared: it may have been released, or reused by another transaction.
 */
static bool
lock_res_has_entry (const LK_RES * res_ptr, const LK_ENTRY * entry, int tran_index)
{
  const LK_ENTRY *e;

  for (e = res_ptr->holder; e != NULL; e = e->next)
    {
      if (e == entry)
	{
	  return e->tran_index == tran_index;
	}
    }
  for (e = res_ptr->waiter; e != NULL; e = e->next)
    {
      if (e == entry)
	{
	  return e->tran_index == tran_index;
	}
    }
  return false;
}

/*
 * lock_event_log_deadlock_locks - dump locks that caused deadlocks to event log file
 *   return: void
 *   thread_p(in): thread
 *   log_fp(in): file pointer (log)
 *   tran_index(in): transaction index selected as victim
 *   log_trunc(in): is the entries truncated
 *   log_num_entries(in): number of the entries
 *   log_entries(in): entries, holder and waiter alternately
 *
 *   note: for deadlock
 */
static void
lock_event_log_deadlock_locks (THREAD_ENTRY * thread_p, FILE * log_fp, int tran_index, bool log_trunc,
			       int log_num_entries, LK_DEADLOCK_LOG_ENTRY * log_entries)
{
  const char *prog, *user, *host;
  int pid;
  int max_num_locks;
  int i, indent = 2;
  LK_RES *res_ptr;
  const char *lock_name;
  LK_ENTRY *entry;
  LK_DEADLOCK_LOG_ENTRY *waiter;
  LK_WAIT_TARGET target;
  bool has_target;

  assert (csect_check_own (thread_p, CSECT_EVENT_LOG_FILE) == 1);
  assert (log_num_entries && !(log_num_entries % 2));
  assert (log_entries != NULL);

  for (i = 0; i < log_num_entries; i++)
    {
      entry = log_entries[i].entry;
      waiter = &log_entries[i | 1];

      fprintf (log_fp, i % 2 ? "\nwait:\n" : "hold:\n");

      logtb_find_client_name_host_pid (log_entries[i].tran_index, &prog, &user, &host, &pid);
      fprintf (log_fp, "%*cclient: %s@%s|%s(%d)", indent, ' ', user, host, prog, pid);
      if (log_entries[i].tran_index == tran_index)
	{
	  fprintf (log_fp, " (Deadlock Victim)");
	}
      fprintf (log_fp, "\n");

      /* the owner may have released the entry since the graph was built: follow it only while the resource mutex keeps
       * it on the resource */
      res_ptr = lk_Gl.m_obj_hash_table.find (thread_p, log_entries[i].res_key);
      if (res_ptr != NULL && !lock_res_has_entry (res_ptr, entry, log_entries[i].tran_index))
	{
	  pthread_mutex_unlock (&res_ptr->res_mutex);
	  res_ptr = NULL;
	}
      if (res_ptr == NULL)
	{
	  fprintf (log_fp, "%*clock: released\n%s", indent, ' ', i % 2 ? "\n" : "");
	  continue;
	}

      /* holder and waiter are printed alternately; both lines show the row the waiter's wait is about */
      has_target = (lock_res_has_entry (res_ptr, waiter->entry, waiter->tran_index)
		    && lock_get_wait_target (waiter->entry, &target));
      if (has_target && !(i % 2))
	{
	  target.mode = NULL_LOCK;
	}

      lock_name =
	(i % 2) ? lock_to_lockmode_string (entry->blocked_mode) : lock_to_lockmode_string (entry->granted_mode);
      fprintf (log_fp, "%*clock: %s", indent, ' ', lock_name);
      if (!(i % 2) && entry->blocked_mode != NULL_LOCK)
	{
	  lock_name = lock_to_lockmode_string (entry->blocked_mode);
	  fprintf (log_fp, "|waiting for lock conversion to %s", lock_name);
	}
      SET_EMULATE_THREAD_WITH_LOCK_ENTRY (thread_p, entry);
      lock_event_log_lock_info (thread_p, log_fp, entry, has_target ? &target : NULL);

      event_log_sql_string (thread_p, log_fp, &entry->xasl_id, indent);
      event_log_bind_values (thread_p, log_fp, entry->tran_index, entry->bind_index_in_tran);

      CLEAR_EMULATE_THREAD (thread_p);

      pthread_mutex_unlock (&res_ptr->res_mutex);

      fprintf (log_fp, i % 2 ? "\n" : "");
    }

  if (log_trunc)
    {
      fprintf (log_fp, "%*c...\n\n", indent, ' ');
    }
}

/*
 * lock_event_log_blocked_lock - dump lock waiter info to event log file
 *   return:
 *   thread_p(in):
 *   log_fp(in):
 *   entry(in):
 *
 *   note: for lock timeout
 */
static void
lock_event_log_blocked_lock (THREAD_ENTRY * thread_p, FILE * log_fp, LK_ENTRY * entry)
{
  int indent = 2;
  LK_WAIT_TARGET target;

  assert (csect_check_own (thread_p, CSECT_EVENT_LOG_FILE) == 1);

  SET_EMULATE_THREAD_WITH_LOCK_ENTRY (thread_p, entry);

  fprintf (log_fp, "waiter:\n");
  event_log_print_client_info (entry->tran_index, indent);

  fprintf (log_fp, "%*clock: %*s", indent, ' ', LOCK_MODE_STR_MAX_LENGTH,
	   lock_to_lockmode_string (entry->blocked_mode));
  lock_event_log_lock_info (thread_p, log_fp, entry, lock_get_wait_target (entry, &target) ? &target : NULL);

  event_log_sql_string (thread_p, log_fp, &entry->xasl_id, indent);
  event_log_bind_values (thread_p, log_fp, entry->tran_index, entry->bind_index_in_tran);

  CLEAR_EMULATE_THREAD (thread_p);

  fprintf (log_fp, "\n");
}

/*
 * lock_event_log_blocking_locks - dump lock blocker info to event log file
 *   return:
 *   thread_p(in):
 *   log_fp(in):
 *   wait_entry(in):
 *
 *   note: for lock timeout
 */
static void
lock_event_log_blocking_locks (THREAD_ENTRY * thread_p, FILE * log_fp, LK_ENTRY * wait_entry)
{
  LK_ENTRY *entry;
  LK_RES *res_ptr = NULL;
  LOCK_COMPATIBILITY compat1, compat2;
  int rv, indent = 2;
  bool is_other_waiter = false;
  LK_WAIT_TARGET wait_target, target;
  bool has_wait_target;
  MVCCID owners[DEFAULT_WAIT_USERS];	/* the owners some holders of the row wait on for it */
  int nowners = 0, i;

  assert (csect_check_own (thread_p, CSECT_EVENT_LOG_FILE) == 1);

  has_wait_target = lock_get_wait_target (wait_entry, &wait_target);
  if (has_wait_target)
    {
      wait_target.mode = NULL_LOCK;
    }

  res_ptr = wait_entry->res_head;
  if (res_ptr->key.type == LOCK_RESOURCE_INSTANCE)
    {
      rv = pthread_mutex_lock (&res_ptr->res_mutex);
      for (entry = res_ptr->holder; entry != NULL && nowners < DEFAULT_WAIT_USERS; entry = entry->next)
	{
	  if (entry != wait_entry && lock_compat (entry->granted_mode, wait_entry->blocked_mode) == LOCK_COMPAT_NO)
	    {
	      nowners = lock_add_row_wait_owner (owners, nowners, entry->tran_index, &res_ptr->key.oid);
	    }
	}
      pthread_mutex_unlock (&res_ptr->res_mutex);
    }

  fprintf (log_fp, "blocker:\n");

  /* the owners first, as when the owner's row lock was the blocker; each takes its self-lock's mutex, not ours */
  for (i = 0; i < nowners; i++)
    {
      lock_event_log_self_lock_owner (thread_p, log_fp, owners[i], &res_ptr->key.oid, &res_ptr->key.class_oid,
				      wait_entry->tran_index);
    }

  rv = pthread_mutex_lock (&res_ptr->res_mutex);

  for (entry = res_ptr->holder; entry != NULL; entry = entry->next)
    {
      if (entry == wait_entry)
	{
	  continue;
	}

      compat1 = lock_compat (entry->granted_mode, wait_entry->blocked_mode);
      compat2 = lock_compat (entry->blocked_mode, wait_entry->blocked_mode);
      if (compat1 == LOCK_COMPAT_NO || compat2 == LOCK_COMPAT_NO)
	{
	  event_log_print_client_info (entry->tran_index, indent);

	  fprintf (log_fp, "%*clock: %*s", indent, ' ', LOCK_MODE_STR_MAX_LENGTH,
		   lock_to_lockmode_string (entry->granted_mode));

	  SET_EMULATE_THREAD_WITH_LOCK_ENTRY (thread_p, entry);

	  lock_event_log_lock_info (thread_p, log_fp, entry, has_wait_target ? &wait_target : NULL);

	  event_log_sql_string (thread_p, log_fp, &entry->xasl_id, indent);
	  event_log_bind_values (thread_p, log_fp, entry->tran_index, entry->bind_index_in_tran);

	  CLEAR_EMULATE_THREAD (thread_p);

	  fprintf (log_fp, "\n");
	}
    }

  for (entry = res_ptr->waiter; entry != NULL; entry = entry->next)
    {
      if (entry == wait_entry)
	{
	  is_other_waiter = true;
	  continue;
	}

      compat1 = lock_compat (entry->blocked_mode, wait_entry->blocked_mode);
      if (compat1 == LOCK_COMPAT_NO)
	{
	  if (is_other_waiter)
	    {
	      /* first time for other waiter */
	      fprintf (log_fp, "other waiters:\n");
	      is_other_waiter = false;
	    }

	  event_log_print_client_info (entry->tran_index, indent);

	  fprintf (log_fp, "%*clock: %*s", indent, ' ', LOCK_MODE_STR_MAX_LENGTH,
		   lock_to_lockmode_string (entry->blocked_mode));

	  SET_EMULATE_THREAD_WITH_LOCK_ENTRY (thread_p, entry);

	  lock_event_log_lock_info (thread_p, log_fp, entry, lock_get_wait_target (entry, &target) ? &target : NULL);

	  event_log_sql_string (thread_p, log_fp, &entry->xasl_id, indent);
	  event_log_bind_values (thread_p, log_fp, entry->tran_index, entry->bind_index_in_tran);

	  CLEAR_EMULATE_THREAD (thread_p);

	  fprintf (log_fp, "\n");
	}
    }

  pthread_mutex_unlock (&res_ptr->res_mutex);
}

/*
 * lock_event_log_lock_info - dump lock resource info to event log file
 *   return:
 *   thread_p(in):
 *   log_fp(in):
 *   entry(in):
 *   target(in): for a transaction self-lock, the row the wait is about (no wanted mode on a holder's line), or NULL
 */
static void
lock_event_log_lock_info (THREAD_ENTRY * thread_p, FILE * log_fp, LK_ENTRY * entry, const LK_WAIT_TARGET * target)
{
  LK_RES *res_ptr;
  char *classname;
  OID *oid_rr;

  assert (csect_check_own (thread_p, CSECT_EVENT_LOG_FILE) == 1);

  res_ptr = entry->res_head;

  if (res_ptr->key.type == LOCK_RESOURCE_TRANSACTION)
    {
      /* transaction self-lock: no OID of its own; the row the wait is about when it is known */
      fprintf (log_fp, " (transaction self-lock, mvccid=%llu", (unsigned long long) res_ptr->key.mvccid);
      if (target != NULL)
	{
	  fprintf (log_fp, ", oid=%d|%d|%d", target->oid.volid, target->oid.pageid, target->oid.slotid);
	  lock_event_log_table_name (thread_p, log_fp, &target->class_oid);
	  if (target->mode != NULL_LOCK)
	    {
	      fprintf (log_fp, ", wanted=%s", lock_to_lockmode_string (target->mode));
	    }
	}
      fprintf (log_fp, ")\n");
      return;
    }

  fprintf (log_fp, " (oid=%d|%d|%d", res_ptr->key.oid.volid, res_ptr->key.oid.pageid, res_ptr->key.oid.slotid);

  switch (res_ptr->key.type)
    {
    case LOCK_RESOURCE_ROOT_CLASS:
      fprintf (log_fp, ", table=db_root");
      break;

    case LOCK_RESOURCE_CLASS:
      oid_rr = oid_get_rep_read_tran_oid ();
      if (oid_rr != NULL && OID_EQ (&res_ptr->key.oid, oid_rr))
	{
	  /* This is the generic object for RR transactions */
	  fprintf (log_fp, ", Generic object for Repeatable Read consistency");
	}
      else if (!OID_ISTEMP (&res_ptr->key.oid))
	{
	  OID real_class_oid;

	  if (OID_IS_VIRTUAL_CLASS_OF_DIR_OID (&res_ptr->key.oid))
	    {
	      OID_GET_REAL_CLASS_OF_DIR_OID (&res_ptr->key.oid, &real_class_oid);
	    }
	  else
	    {
	      COPY_OID (&real_class_oid, &res_ptr->key.oid);
	    }

	  /* never propagate an error to get class name and keep the existing error if any. */
	  er_stack_push ();
	  (void) heap_get_class_name (thread_p, &real_class_oid, &classname);
	  er_stack_pop ();

	  if (classname != NULL)
	    {
	      fprintf (log_fp, ", table=%s", classname);
	      free_and_init (classname);
	    }
	}
      break;

    case LOCK_RESOURCE_INSTANCE:
      lock_event_log_table_name (thread_p, log_fp, &res_ptr->key.class_oid);
      break;

    default:
      break;
    }

  fprintf (log_fp, ")\n");
}

/*
 * lock_event_log_self_lock_owner - dump the holder of mvccid's self-lock as a blocker of a wait on the row oid,
 *				    unless the holder is the waiter itself
 *
 * Note: call with no resource mutex held; this one takes the self-lock's.
 */
static void
lock_event_log_self_lock_owner (THREAD_ENTRY * thread_p, FILE * log_fp, MVCCID mvccid, const OID * oid,
				const OID * class_oid, int waiter_tran_index)
{
  LK_RES_KEY search_key = lock_create_mvccid_search_key (mvccid);
  LK_RES *res_ptr;
  LK_ENTRY *entry;
  LK_WAIT_TARGET target;
  int indent = 2;

  res_ptr = lk_Gl.m_obj_hash_table.find (thread_p, search_key);
  if (res_ptr == NULL)
    {
      return;
    }
  for (entry = res_ptr->holder; entry != NULL && entry->granted_mode != X_LOCK; entry = entry->next)
    {
      ;
    }
  if (entry != NULL && entry->tran_index != waiter_tran_index)
    {
      COPY_OID (&target.oid, oid);
      COPY_OID (&target.class_oid, class_oid);
      target.mode = NULL_LOCK;

      event_log_print_client_info (entry->tran_index, indent);
      fprintf (log_fp, "%*clock: %*s", indent, ' ', LOCK_MODE_STR_MAX_LENGTH,
	       lock_to_lockmode_string (entry->granted_mode));

      SET_EMULATE_THREAD_WITH_LOCK_ENTRY (thread_p, entry);

      lock_event_log_lock_info (thread_p, log_fp, entry, &target);

      event_log_sql_string (thread_p, log_fp, &entry->xasl_id, indent);
      event_log_bind_values (thread_p, log_fp, entry->tran_index, entry->bind_index_in_tran);

      CLEAR_EMULATE_THREAD (thread_p);

      fprintf (log_fp, "\n");
    }
  pthread_mutex_unlock (&res_ptr->res_mutex);
}

/*
 * lock_event_log_table_name - print ", table=<name>" for an instance's class, nothing when the name is not known
 */
static void
lock_event_log_table_name (THREAD_ENTRY * thread_p, FILE * log_fp, const OID * class_oid)
{
  OID real_class_oid;
  char *classname = NULL;

  if (OID_ISTEMP (class_oid))
    {
      return;
    }
  if (OID_IS_VIRTUAL_CLASS_OF_DIR_OID (class_oid))
    {
      OID_GET_REAL_CLASS_OF_DIR_OID (class_oid, &real_class_oid);
    }
  else
    {
      COPY_OID (&real_class_oid, class_oid);
    }

  /* never propagate an error to get class name and keep the existing error if any. */
  er_stack_push ();
  (void) heap_get_class_name (thread_p, &real_class_oid, &classname);
  er_stack_pop ();

  if (classname != NULL)
    {
      fprintf (log_fp, ", table=%s", classname);
      free_and_init (classname);
    }
}

/*
 * lock_event_set_tran_wait_entry - save the lock entry tran is waiting
 *   return:
 *   entry(in):
 */
static void
lock_event_set_tran_wait_entry (int tran_index, LK_ENTRY * entry)
{
  LK_TRAN_LOCK *tran_lock;
  int rv;

  tran_lock = &lk_Gl.tran_lock_table[tran_index];
  rv = pthread_mutex_lock (&tran_lock->hold_mutex);

  tran_lock->waiting = entry;

  if (entry != NULL)
    {
      lock_event_set_xasl_id_to_entry (tran_index, entry);
    }

  pthread_mutex_unlock (&tran_lock->hold_mutex);
}

/*
 * lock_event_set_xasl_id_to_entry - save the xasl id related lock entry
 *   return:
 *   entry(in):
 */
static void
lock_event_set_xasl_id_to_entry (int tran_index, LK_ENTRY * entry)
{
  LOG_TDES *tdes;

  tdes = LOG_FIND_TDES (tran_index);
  if (tdes != NULL && !XASL_ID_IS_NULL (&tdes->xasl_id))
    {
      if (tdes->num_exec_queries <= MAX_NUM_EXEC_QUERY_HISTORY)
	{
	  entry->bind_index_in_tran = tdes->num_exec_queries - 1;
	}
      else
	{
	  entry->bind_index_in_tran = -1;
	}

      XASL_ID_COPY (&entry->xasl_id, &tdes->xasl_id);
    }
  else
    {
      XASL_ID_SET_NULL (&entry->xasl_id);
      entry->bind_index_in_tran = -1;
    }
}
#endif /* SERVER_MODE */

/*
 * lock_rep_read_tran - lock the object used in RR transaction with ALTER TABLE
 *			ADDCOLUMN NOT NULL scenario
 *   return:
 *   thread_p(in):
 *   lock(in): type of lock
 *   cond_flag
 */
int
lock_rep_read_tran (THREAD_ENTRY * thread_p, LOCK lock, int cond_flag)
{
#if !defined (SERVER_MODE)
  LK_SET_STANDALONE_XLOCK (lock);
  return NO_ERROR;
#else /* !SERVER_MODE */
  int tran_index;
  int wait_msecs;
  OID *rep_read_oid = oid_get_rep_read_tran_oid ();
  LK_ENTRY *entry_addr = NULL;

  if (lock == NULL_LOCK)
    {
      return NO_ERROR;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  lock_group_guard guard (lock_guard_group (tran_index), thread_p, lock_group_acquire_request (cond_flag));
  if (!guard.admitted ())
    {
      return ER_FAILED;
    }
  if (cond_flag == LK_COND_LOCK)	/* conditional request */
    {
      wait_msecs = LK_FORCE_ZERO_WAIT;
    }
  else
    {
      wait_msecs = logtb_find_current_wait_msecs (thread_p);
    }

  if (lock_internal_perform_lock_object
      (thread_p, tran_index, lock_create_search_key (rep_read_oid, NULL), lock, wait_msecs, &entry_addr,
       NULL) != LK_GRANTED)
    {
      return ER_FAILED;
    }

  return NO_ERROR;
#endif
}

#if defined (SERVER_MODE)
static bool
lock_is_safe_lock_with_page (THREAD_ENTRY * thread_p, LK_ENTRY * entry_ptr)
{
  LK_RES *lock_res;
  bool is_safe = true;

  lock_res = entry_ptr->res_head;
  if (lock_res != NULL)
    {
      is_safe = false;
      if (lock_res->key.type == LOCK_RESOURCE_INSTANCE && OID_IS_VIRTUAL_CLASS_OF_DIR_OID (&lock_res->key.class_oid))
	{
	  is_safe = true;
	}
      else if (lock_res->key.type == LOCK_RESOURCE_CLASS && OID_IS_VIRTUAL_CLASS_OF_DIR_OID (&lock_res->key.oid))
	{
	  is_safe = true;
	}
    }
  return is_safe;
}
#endif /* SERVER_MODE */

#if defined (SERVER_MODE)
/*
 * lock_try_enter_entry_pool () - Take the transaction's local pool of lock entries if no other thread has it.
 *
 * return	  : true if the caller now has the pool and must give it back with lock_leave_entry_pool ().
 * tran_lock (in) : The transaction's lock table entry.
 *
 * Note: several threads can lock objects for one transaction at once (parallel query workers share the
 *	 transaction index of their leader). The pool is a plain list, so only one of them may pop or push it at a
 *	 time. The others do not wait: they use the shared free list, which any thread may use, so no entry is handed
 *	 out twice. When one thread runs the transaction, as before parallel query, the flag is always free.
 */
static bool
lock_try_enter_entry_pool (LK_TRAN_LOCK * tran_lock)
{
  return !__atomic_exchange_n (&tran_lock->lk_entry_pool_busy, true, __ATOMIC_ACQUIRE);
}

/*
 * lock_leave_entry_pool () - Give back the pool taken by lock_try_enter_entry_pool ().
 *
 * return	  : void
 * tran_lock (in) : The transaction's lock table entry.
 */
static void
lock_leave_entry_pool (LK_TRAN_LOCK * tran_lock)
{
  __atomic_store_n (&tran_lock->lk_entry_pool_busy, false, __ATOMIC_RELEASE);
}

/*
 * lock_get_new_entry () - Get new lock entry. Local pool of free entries is
 *			   first used. When this pool is depleted, or another
 *			   thread of the transaction is using it, a new entry is
 *			   claimed from shared list of lock entries.
 *
 * return	   : New lock entry.
 * tran_index (in) : Transaction index of requester.
 * tran_entry (in) : Lock-free transaction entry.
 * freelist (in)   : Lock-free shared list of entries.
 */
static LK_ENTRY *
lock_get_new_entry (int tran_index, LF_TRAN_ENTRY * tran_entry, LF_FREELIST * freelist)
{
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[tran_index];
  LK_ENTRY *lock_entry = NULL;

  if (lock_try_enter_entry_pool (tran_lock))
    {
      /* Check if local pool has free entries. */
      if (tran_lock->lk_entry_pool != NULL)
	{
	  assert (tran_lock->lk_entry_pool_count > 0);
	  lock_entry = tran_lock->lk_entry_pool;
	  tran_lock->lk_entry_pool = tran_lock->lk_entry_pool->next;
	  tran_lock->lk_entry_pool_count--;
	}
      lock_leave_entry_pool (tran_lock);

      if (lock_entry != NULL)
	{
	  return lock_entry;
	}
    }

  /* Claim from shared freelist. */
  return (LK_ENTRY *) lf_freelist_claim (tran_entry, freelist);
}

/*
 * lock_free_entry () - Free lock entry. Local pool has high priority if its
 *			maximum size is not reached and no other thread of the
 *			transaction is using it. Otherwise, the entry is
 *			"retired" to shared list of free lock entries.
 *
 * return	   : Error code.
 * tran_index (in) : Transaction index.
 * tran_entry (in) : Lock-free transaction entry.
 * freelist (in)   : Lock-free shared list of lock entries.
 * lock_entry (in) : Lock entry being freed.
 */
static void
lock_free_entry (int tran_index, LF_TRAN_ENTRY * tran_entry, LF_FREELIST * freelist, LK_ENTRY * lock_entry)
{
  LK_TRAN_LOCK *tran_lock = &lk_Gl.tran_lock_table[tran_index];

  assert (!lock_entry->is_fastpath);
  if (lock_entry->holds_close_count)
    {
      lock_entry->holds_close_count = false;
      lock_fp_close_count (&lock_entry->key_oid).fetch_sub (1, std::memory_order_seq_cst);
      LOCK_FP_STEP ("lockfp.freed", &lock_entry->key_oid);
    }

  if (lock_try_enter_entry_pool (tran_lock))
    {
      assert (tran_lock->lk_entry_pool_count >= 0
	      && tran_lock->lk_entry_pool_count <= lk_Gl.config.tran_local_pool_max_size);

      /* "Free" entry to local pool or shared list. */
      if (tran_lock->lk_entry_pool_count < lk_Gl.config.tran_local_pool_max_size)
	{
	  lock_uninit_entry (lock_entry);
	  lock_entry->next = tran_lock->lk_entry_pool;
	  tran_lock->lk_entry_pool = lock_entry;
	  tran_lock->lk_entry_pool_count++;
	  lock_leave_entry_pool (tran_lock);
	  return;
	}
      lock_leave_entry_pool (tran_lock);
    }

  lf_freelist_retire (tran_entry, freelist, lock_entry);
}
#endif

#if defined (SERVER_MODE)
/*
 * lock_unlock_object_by_isolation - No lock is unlocked/demoted for MVCC tables.
 *			             Shared instance lock on non-MVCC table is unlocked for TRAN_READ_COMMITTED.
 *
 * return : nothing
 * tran_index(in): Transaction index.
 * class_oid(in): class oid.
 * oid(in): instance oid.
 */
static void
lock_unlock_object_by_isolation (THREAD_ENTRY * thread_p, int tran_index, TRAN_ISOLATION isolation,
				 const OID * class_oid, const OID * oid)
{
  assert (class_oid != NULL && oid != NULL);
  assert (!OID_ISNULL (class_oid) && !OID_ISNULL (oid));

  if (isolation != TRAN_READ_COMMITTED)
    {
      return;			/* do nothing */
    }

  /* The intentional lock on the higher lock granule must be kept. */
  if (OID_IS_ROOTOID (oid) || OID_IS_ROOTOID (class_oid))
    {
      /* Don't release locks on classes. READ COMMITTED isolation is only applied on instances, classes must
       * have at least REPEATABLE READ isolation. */
    }
  else if (mvcc_is_mvcc_disabled_class (class_oid))
    {
      /* Release S_LOCK after reading object. */
      lock_unlock_shared_inst_lock (thread_p, tran_index, oid);
    }
  else
    {
      /* MVCC table. READ COMMITTED isolation uses snapshot instead of locks. We don't have to release anything here. */
    }
}

/*
 * lock_unlock_inst_locks_of_class_by_isolation - No lock is unlocked/demoted for MVCC tables.
 *						  Shared instance locks on non-MVCC table is unlocked for
 *						  TRAN_READ_COMMITTED.
 *
 * return : nothing
 * tran_index(in): Transaction index.
 * class_oid(in): class oid.
 */
static void
lock_unlock_inst_locks_of_class_by_isolation (THREAD_ENTRY * thread_p, int tran_index, TRAN_ISOLATION isolation,
					      const OID * class_oid)
{
  assert (class_oid != NULL);
  assert (!OID_ISNULL (class_oid));

  if (isolation != TRAN_READ_COMMITTED)
    {
      return;			/* do nothing */
    }

  if (mvcc_is_mvcc_disabled_class (class_oid))
    {
      /* Release S_LOCKs of non-MVCC tables. */
      lock_remove_all_inst_locks (thread_p, tran_index, class_oid, S_LOCK);
    }
  else
    {
      /* MVCC table. READ COMMITTED isolation uses snapshot instead of locks. We don't have to release anything here. */
    }
}
#endif /* SERVER_MODE */

//
// lock_get_transaction_lock_waiting_threads_mapfunc -
//
// thread_ref (in)         : thread entry
// stop_mapper (out)       : ignored
// tran_index (in)         : transaction index
// tran_lock_waiters (out) : output lock waiter threads belonging to transaction
// count (out)             : output thread count
//
static void
lock_get_transaction_lock_waiting_threads_mapfunc (THREAD_ENTRY & thread_ref, bool & stop_mapper, int tran_index,
						   tran_lock_waiters_array_type & tran_lock_waiters, size_t & count)
{
  (void) stop_mapper;		// suppress unused parameter warning

  if (thread_ref.tran_index != tran_index)
    {
      // not the right transaction
      return;
    }
  if (thread_ref.lockwait == NULL)
    {
      // not a lock waiter
      return;
    }
  tran_lock_waiters[count++] = &thread_ref;
}

//
// lock_get_transaction_lock_waiting_threads - gather all threads belonging to transaction and waiting for lock
//
// tran_index (in)         : transaction index
// tran_lock_waiters (out) : output lock waiter threads belonging to transaction
// count (out)             : output thread count
//
static void
lock_get_transaction_lock_waiting_threads (int tran_index, tran_lock_waiters_array_type & tran_lock_waiters,
					   size_t & count)
{
  thread_get_manager ()->map_entries (lock_get_transaction_lock_waiting_threads_mapfunc, tran_index,
				      tran_lock_waiters, count);
}
