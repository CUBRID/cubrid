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
 * session.c - session state internal API
 */

#ident "$Id$"


#include <assert.h>
#include <new>

#if !defined(WINDOWS)
#include <sys/time.h>
#include <sys/resource.h>
#include <new>
#endif /* !WINDDOWS */

#include "system.h"
#include "session.h"
#include "stream_session.hpp"
#include "stream_handle.hpp"
#include "lock_manager.h"

#include "boot_sr.h"
#include "crypt_opfunc.h"
#include "json_builder.h"
#include "critical_section.h"
#include "error_manager.h"
#include "system_parameter.h"
#include "environment_variable.h"
#if defined(SERVER_MODE)
#include "connection_sr.h"
#else /* !defined (SERVER_MODE) = defined (SA_MODE) */
#include "db.h"
#endif /* defined (SA_MODE) */
#include "lock_free.h"
#include "log_prior_inflight.hpp"
#include "object_primitive.h"
#include "object_representation.h"
#include "dbtype.h"
#include "string_opfunc.h"
#include "memory_segment.h"
#include "work_memory.h"

#if defined (SERVER_MODE)
#include "thread_daemon.hpp"
#endif
#include "thread_entry_task.hpp"
#include "thread_lockfree_hash_map.hpp"
#include "thread_manager.hpp"
#include "xasl_cache.h"
#include "pl_session.hpp"
#include "internal_lob_stream_kind.h"
#include "internal_lob_dml_session.hpp"
#include "internal_lob_upload.hpp"

#include <openssl/crypto.h>

#include "memory_private_allocator.hpp"
#include "porting.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if !defined(SERVER_MODE)
#define pthread_mutex_init(a, b)
#define pthread_mutex_destroy(a)
#define pthread_mutex_lock(a)   0
#define pthread_mutex_trylock(a)   0
#define pthread_mutex_unlock(a)
static int rv;
#endif /* not SERVER_MODE */

#define SESSIONS_HASH_SIZE 1000
#define MAX_SESSION_VARIABLES_COUNT 20

/* Values up to this size are not checked against work_memory_limit: all variables of a session together stay below
 * the 4 MiB a session must hold to be chosen. */
#define SESSION_VARIABLE_UNCHECKED_BYTES ((size_t) (64 * 1024))
/* A shorter string takes over a buffer up to this size; a larger one only if it fills half of it. */
#define SESSION_VARIABLE_KEEP_BYTES ((size_t) 1024)
#define MAX_PREPARED_STATEMENTS_COUNT 20

typedef struct session_info SESSION_INFO;
struct session_info
{
  SESSION_ID *session_ids;
  int count;
};

typedef struct session_variable SESSION_VARIABLE;
struct session_variable
{
  char *name;
  DB_VALUE *value;
  size_t accounted_bytes;
  SESSION_VARIABLE *next;
};

typedef struct prepared_statement PREPARED_STATEMENT;
struct prepared_statement
{
  char *name;
  char *alias_print;
  SHA1Hash sha1;
  int info_length;
  char *info;
  PREPARED_STATEMENT *next;
};
typedef struct session_query_entry SESSION_QUERY_ENTRY;
struct session_query_entry
{
  QUERY_ID query_id;		/* unique query identifier */
  QFILE_LIST_ID *list_id;	/* result list file identifier */
  QMGR_TEMP_FILE *temp_file;	/* temp files */
  int num_tmp;			/* number of temp files allocated */
  int total_count;		/* total number of file pages allocated for the entire query */
  QUERY_FLAG query_flag;

  SESSION_QUERY_ENTRY *next;
};

typedef struct session_state SESSION_STATE;
struct session_state
{
  SESSION_ID id;		/* session id */
  SESSION_STATE *stack;		/* used in freelist */
  SESSION_STATE *next;		/* used in hash table */
  pthread_mutex_t mutex;	/* state mutex */
  UINT64 del_id;		/* delete transaction ID (for lock free) */

  char secret[SESSION_SECRET_SIZE];	/* random per session; only its holder can reattach */

  bool is_trigger_involved;
  bool is_last_insert_id_generated;
  bool auto_commit;
  DB_VALUE cur_insert_id;
  DB_VALUE last_insert_id;
  int row_count;
  SESSION_VARIABLE *session_variables;
  PREPARED_STATEMENT *statements;
  SESSION_QUERY_ENTRY *queries;
  time_t active_time;
  SESSION_PARAM *session_parameters;
  char *trace_stats;
  char *plan_string;
  char *plan_detail;		/* the server's part of the trace's plan section (qdump_print_plan_detail_text ()) */
  int trace_format;
  int ref_count;
  TZ_REGION session_tz_region;
  int private_lru_index;

  load_session *load_session_p;
  pthread_mutex_t stream_mutex;	/* the slot below; two connections of the session may reach it at once */
  stream_session *stream_session_p;
  int stream_session_kind;
  int stream_session_client_id;	/* the connection that owns stream_session_p */
  int stream_session_tran_index;	/* the transaction it was opened in */
  TRANID stream_session_trid;	/* and that transaction's id, which the next one of the same index does not have */
  THREAD_ENTRY *stream_user;	/* the worker running a request of the owner on the slot, or NULL */
  pthread_cond_t stream_cond;	/* signalled when that request lets the slot go */
  stream_handle_table *stream_handles_p;	/* made at the first download, kept while the entry lives */
  PL_SESSION *pl_session_p;
  internal_lob_upload_store *internal_lob_upload_store_p;
  internal_lob_issued_locators *internal_lob_issued_p;	/* filled by a CAS that lets the client go */
  workmem_query_account_t *workmem_account;	/* lazily allocated for session variables and holdable temp files */
#if defined (SERVER_MODE)
  workmem_session_heap_t *workmem_heap;	/* lazily allocated Owner 3 heap bound to workmem_account */
#endif
  int64_t workmem_max_bytes;	/* the most work memory the session has held, its statement and its own together */
  bool workmem_limit_hit;	/* a statement of the session was ended for the work memory limit */
  bool force_destroy;		/* set when killed by work memory hard limit for immediate teardown */

  // *INDENT-OFF*
  session_state ();
  ~session_state ();
  // *INDENT-ON*
};

/* session state manipulation functions */
static void *session_state_alloc (void);
static int session_state_free (void *st);
static int session_state_init (void *st);
static int session_state_uninit (void *st);
static int session_key_copy (void *src, void *dest);
static unsigned int session_key_hash (void *key, int hash_table_size);
static int session_key_compare (void *k1, void *k2);
static int session_key_increment (void *key, void *existing);

/* session state structure descriptor for hash table */
static LF_ENTRY_DESCRIPTOR session_state_Descriptor = {
  offsetof (SESSION_STATE, stack),
  offsetof (SESSION_STATE, next),
  offsetof (SESSION_STATE, del_id),
  offsetof (SESSION_STATE, id),
  offsetof (SESSION_STATE, mutex),

  LF_EM_USING_MUTEX,

  LF_ENTRY_DESCRIPTOR_MAX_ALLOC,
  session_state_alloc,
  session_state_free,
  session_state_init,
  session_state_uninit,
  session_key_copy,
  session_key_compare,
  session_key_hash,
  session_key_increment
};

// *INDENT-OFF*
using session_hashmap_type = cubthread::lockfree_hashmap<SESSION_ID, session_state>;
using session_hashmap_iterator = session_hashmap_type::iterator;
// *INDENT-ON*

typedef struct active_sessions
{
  session_hashmap_type states_hashmap;
  SESSION_ID last_session_id;
  int num_holdable_cursors;
  bool is_initialized;		/* finalize also runs on boot error paths that never initialized the table */

  // *INDENT-OFF*
  active_sessions ()
    : states_hashmap {}
    , last_session_id (0)
    , num_holdable_cursors (0)
    , is_initialized (false)
  {
  }
  // *INDENT-ON*
} ACTIVE_SESSIONS;

/* the active sessions storage */
static ACTIVE_SESSIONS sessions;
static uint32_t g_session_force_destroy_pending = 0U;

static int session_remove_expired_sessions (THREAD_ENTRY * thread_p);

static int session_check_timeout (SESSION_STATE * session_p, SESSION_INFO * active_sessions, bool * remove);

static void session_free_prepared_statement (PREPARED_STATEMENT * stmt_p, workmem_session_heap_t * sheap);

static workmem_query_account_t *session_ensure_workmem_account (SESSION_STATE * state_p, THREAD_ENTRY * thread_p);
static workmem_session_heap_t *session_ensure_workmem_heap (SESSION_STATE * state_p, THREAD_ENTRY * thread_p);

static int session_add_variable (THREAD_ENTRY * thread_p, SESSION_STATE * state_p, const DB_VALUE * name,
				 DB_VALUE * value);

static int session_drop_variable (SESSION_STATE * state_p, const DB_VALUE * name);

static void free_session_variable (SESSION_VARIABLE * var, workmem_session_heap_t * sheap,
				   workmem_query_account_t * acc);

static int update_session_variable (SESSION_VARIABLE * var, const DB_VALUE * new_value,
				    workmem_session_heap_t * sheap, workmem_query_account_t * acc);

static DB_VALUE *db_value_alloc_and_copy (const DB_VALUE * src, size_t * accounted_bytes,
					  workmem_session_heap_t * sheap, workmem_query_account_t * acc);

static bool session_put_string (DB_VALUE * dest, const DB_VALUE * src, char *str, int length);

static int session_dump_session (SESSION_STATE * session);
static void session_dump_variable (SESSION_VARIABLE * var);
static void session_dump_prepared_statement (PREPARED_STATEMENT * stmt_p);

static SESSION_QUERY_ENTRY *qentry_to_sentry (THREAD_ENTRY * thread_p, SESSION_STATE * state_p,
					      QMGR_QUERY_ENTRY * qentry_p);
static int session_preserve_temporary_files (THREAD_ENTRY * thread_p, SESSION_QUERY_ENTRY * q_entry);
static void sentry_to_qentry (const SESSION_QUERY_ENTRY * sentry_p, QMGR_QUERY_ENTRY * qentry_p);
static void session_free_sentry_data (THREAD_ENTRY * thread_p, SESSION_QUERY_ENTRY * sentry_p);
static void session_set_conn_entry_data (THREAD_ENTRY * thread_p, SESSION_STATE * session_p);
static SESSION_STATE *session_get_session_state (THREAD_ENTRY * thread_p);
#if !defined (NDEBUG) && defined (SERVER_MODE)
static int session_state_verify_ref_count (THREAD_ENTRY * thread_p, SESSION_STATE * session_p);
#endif

// *INDENT-OFF*
#if defined (SERVER_MODE)
static cubthread::daemon *session_Control_daemon = NULL;

static void session_control_daemon_init ();
static void session_control_daemon_destroy ();
#endif

session_state::session_state ()
{
  pthread_mutex_init (&mutex, NULL);
  pthread_mutex_init (&stream_mutex, NULL);
  pthread_cond_init (&stream_cond, NULL);
  stream_handles_p = NULL;
}

session_state::~session_state ()
{
  pthread_mutex_destroy (&mutex);
  pthread_mutex_destroy (&stream_mutex);
  pthread_cond_destroy (&stream_cond);
  assert (stream_handles_p == NULL);
}
// *INDENT-ON*

/*
 * session_state_alloc () - allocate a new session state
 *   returns: new pointer or NULL on error
 */
static void *
session_state_alloc (void)
{
  SESSION_STATE *state;

  /* Legacy lf_hash only (new_lfhash uses lockfree::freelist); new sessions are refused at the session gate. */
  state = (SESSION_STATE *) shmem_alloc_unlimited (SHMEM_ID_SESSION_TABLE, sizeof (SESSION_STATE));
  if (state != NULL)
    {
      /* the mutexes, the condition and stream_handles_p live as long as the entry: the lock-free freelist may uninit
       * an entry more than once */
      placement_new (state);
    }
  return (void *) state;
}

/*
 * session_state_free () - free a session state
 *   returns: error code or NO_ERROR
 *   st(in): state to free
 */
static int
session_state_free (void *st)
{
  if (st != NULL)
    {
      // *INDENT-OFF*
      ((SESSION_STATE *) st)->~session_state ();
      // *INDENT-ON*
      shmem_free (st);
      return NO_ERROR;
    }
  else
    {
      return ER_FAILED;
    }
}

/*
 * session_state_init () - initialize a session state
 *   returns: error code or NO_ERROR
 *   st(in): state to initialize
 */
static int
session_state_init (void *st)
{
  SESSION_STATE *session_p = (SESSION_STATE *) st;

  if (st == NULL)
    {
      return ER_FAILED;
    }

  /* initialize fields */
  db_make_null (&session_p->cur_insert_id);
  db_make_null (&session_p->last_insert_id);
  session_p->is_trigger_involved = false;
  session_p->is_last_insert_id_generated = false;
  session_p->row_count = -1;
  session_p->session_variables = NULL;
  session_p->statements = NULL;
  session_p->queries = NULL;
  session_p->session_parameters = NULL;
  session_p->trace_stats = NULL;
  session_p->plan_string = NULL;
  session_p->plan_detail = NULL;
  session_p->ref_count = 0;
  session_p->trace_format = QUERY_TRACE_TEXT;
  session_p->private_lru_index = -1;
  session_p->auto_commit = false;
  session_p->load_session_p = NULL;
  session_p->pl_session_p = NULL;
  session_p->stream_session_p = NULL;
  session_p->stream_session_kind = -1;
  session_p->stream_session_client_id = 0;
  session_p->stream_session_tran_index = NULL_TRAN_INDEX;
  session_p->stream_session_trid = NULL_TRANID;
  session_p->stream_user = NULL;
  session_p->internal_lob_upload_store_p = NULL;
  session_p->internal_lob_issued_p = NULL;
  session_p->workmem_account = NULL;
#if defined (SERVER_MODE)
  session_p->workmem_heap = NULL;
#endif
  session_p->workmem_max_bytes = 0;
  session_p->workmem_limit_hit = false;
  session_p->force_destroy = false;
  assert (session_p->stream_handles_p == NULL);
  memset (session_p->secret, 0, SESSION_SECRET_SIZE);

  return NO_ERROR;
}

/*
 * session_state_uninit () - uninitialize a session state
 *   returns: error code or NO_ERROR
 *   st(in): state to uninitialize
 */
static int
session_state_uninit (void *st)
{
  SESSION_STATE *session = (SESSION_STATE *) st;
  SESSION_VARIABLE *vcurent = NULL, *vnext = NULL;
  PREPARED_STATEMENT *pcurent = NULL, *pnext = NULL;
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  SESSION_QUERY_ENTRY *qcurent = NULL, *qnext = NULL;
  int cnt = 0;

  if (session == NULL)
    {
      return NO_ERROR;
    }

#if defined (SESSION_DEBUG)
  er_log_debug (ARG_FILE_LINE, "session_free_session %u\n", session->id);
#endif /* SESSION_DEBUG */

  session_stop_attached_threads (thread_p, session);

  stream_handle_table *handles = NULL;
  pthread_mutex_lock (&session->stream_mutex);
  handles = session->stream_handles_p;
  session->stream_handles_p = NULL;
  pthread_mutex_unlock (&session->stream_mutex);
  if (handles != NULL)
    {
      cubmem::alloc_delete (handles->get_heap_id (), handles);
    }

  if (session->internal_lob_upload_store_p != NULL)
    {
      cubmem::alloc_delete (session->internal_lob_upload_store_p->get_heap_id (), session->internal_lob_upload_store_p);
      session->internal_lob_upload_store_p = NULL;
    }
  if (session->internal_lob_issued_p != NULL)
    {
      cubmem::alloc_delete (session->internal_lob_issued_p->get_heap_id (), session->internal_lob_issued_p);
      session->internal_lob_issued_p = NULL;
    }

  if (session->pl_session_p)
    {
      cubmem::alloc_delete (session->pl_session_p->get_heap_id (), session->pl_session_p);
      session->pl_session_p = NULL;
    }

  /* free session variables */
  vcurent = session->session_variables;
  while (vcurent != NULL)
    {
      vnext = vcurent->next;
#if defined (SERVER_MODE)
      free_session_variable (vcurent, session->workmem_heap, session->workmem_account);
#else
      free_session_variable (vcurent, NULL, session->workmem_account);
#endif
      vcurent = vnext;
    }
  session->session_variables = NULL;

  /* free session statements */
  pcurent = session->statements;
  while (pcurent != NULL)
    {
      pnext = pcurent->next;
#if defined (SERVER_MODE)
      session_free_prepared_statement (pcurent, session->workmem_heap);
#else
      session_free_prepared_statement (pcurent, NULL);
#endif
      pcurent = pnext;
    }
  session->statements = NULL;

  /* free holdable queries */
  qcurent = session->queries;
  while (qcurent)
    {
      qnext = qcurent->next;
      qcurent->next = NULL;
      session_free_sentry_data (thread_p, qcurent);
#if defined (SERVER_MODE)
      workmem_session_free (session->workmem_heap, qcurent);
      qcurent = NULL;
#else
      free_and_init (qcurent);
#endif
      qcurent = qnext;
      cnt++;
    }
  session->queries = NULL;

  if (session->plan_string != NULL)
    {
#if defined (SERVER_MODE)
      workmem_session_free (session->workmem_heap, session->plan_string);
      session->plan_string = NULL;
#else
      free_and_init (session->plan_string);
#endif
    }

#if defined (SERVER_MODE)
  if (session->workmem_heap != NULL)
    {
      workmem_session_heap_destroy (session->workmem_heap);
      session->workmem_heap = NULL;
    }
#endif

  if (session->workmem_account != NULL)
    {
      workmem_session_account_destroy (session->workmem_account);
      session->workmem_account = NULL;
    }
  if (session->force_destroy)
    {
      session->force_destroy = false;
      __atomic_fetch_sub (&g_session_force_destroy_pending, 1U, __ATOMIC_RELEASE);
    }

  if (session->session_parameters)
    {
      sysprm_free_session_parameters (&session->session_parameters);
    }

  (void) pgbuf_release_private_lru (thread_p, session->private_lru_index);
  session->private_lru_index = -1;

#if defined (SESSION_DEBUG)
  er_log_debug (ARG_FILE_LINE, "session_free_session closed %d queries for %d\n", cnt, session->id);
#endif /* SESSION_DEBUG */

  pr_clear_value (&session->cur_insert_id);
  pr_clear_value (&session->last_insert_id);

  if (session->trace_stats != NULL)
    {
      if (session->trace_format == QUERY_TRACE_JSON)
	{
	  trace_json_free_string (session->trace_stats);
	  session->trace_stats = NULL;
	}
      else
	{
	  port_free_memstream (session->trace_stats);
	  session->trace_stats = NULL;
	}
    }

  if (session->plan_detail != NULL)
    {
      port_free_memstream (session->plan_detail);
      session->plan_detail = NULL;
    }

  return NO_ERROR;
}

/*
 * session_key_copy () - copy a session key
 *   returns: error code or NO_ERROR
 *   src(in): source
 *   dest(in): destination
 */
static int
session_key_copy (void *src, void *dest)
{
  SESSION_ID *src_id, *dest_id;

  if (src == NULL || dest == NULL)
    {
      return ER_FAILED;
    }

  src_id = (SESSION_ID *) src;
  dest_id = (SESSION_ID *) dest;

  *dest_id = *src_id;

  /* all ok */
  return NO_ERROR;
}

/*
 * session_key_hash () - hashing function for the session hash
 *   return: int
 *   key(in): Session key
 *   htsize(in): Memory Hash Table Size
 *
 * Note: Generate a hash number for the given key for the given hash table
 *	 size.
 */
static unsigned int
session_key_hash (void *key, int hash_table_size)
{
  SESSION_ID id = *((SESSION_ID *) key);
  return (id % hash_table_size);
}

/*
 * sessions_key_compare () - Compare two session keys
 *   return: int (true or false)
 *   key_left  (in) : First session key
 *   key_right (in) : Second session key
 */
static int
session_key_compare (void *k1, void *k2)
{
  SESSION_ID *key1, *key2;

  key1 = (SESSION_ID *) k1;
  key2 = (SESSION_ID *) k2;

  if (k1 == NULL || k2 == NULL)
    {
      /* should not happen */
      assert (false);
      return 0;
    }

  if (*key1 == *key2)
    {
      /* equal */
      return 0;
    }
  else
    {
      /* not equal */
      return 1;
    }
}

/*
 * session_key_increment () - increment a key
 *   returns: error code or NO_ERROR
 *   key(in): key to increment
 *   existing(in): existing entry with same key (NOT USED)
 */
static int
session_key_increment (void *key, void *existing)
{
  SESSION_ID *key_p = (SESSION_ID *) key;

  if (key == NULL)
    {
      return ER_FAILED;
    }
  else
    {
      (*key_p)++;
      return NO_ERROR;
    }
}

/*
 * session_free_prepared_statement () - free memory allocated for a prepared
 *					statement
 * return : void
 * stmt_p (in) : prepared statement object
 */
static void
session_free_prepared_statement (PREPARED_STATEMENT * stmt_p, workmem_session_heap_t * sheap)
{
  if (stmt_p == NULL)
    {
      return;
    }

#if defined (SESSION_DEBUG)
  er_log_debug (ARG_FILE_LINE, "drop statement %s\n", stmt_p->name);
#endif /* SESSION_DEBUG */

#if defined (SERVER_MODE)
  if (stmt_p->name != NULL)
    {
      workmem_session_free (sheap, stmt_p->name);
      stmt_p->name = NULL;
    }
  if (stmt_p->alias_print != NULL)
    {
      workmem_session_free (sheap, stmt_p->alias_print);
      stmt_p->alias_print = NULL;
    }
  if (stmt_p->info != NULL)
    {
      workmem_session_free (sheap, stmt_p->info);
      stmt_p->info = NULL;
    }
  workmem_session_free (sheap, stmt_p);
#else
  if (stmt_p->name != NULL)
    {
      shmem_free_and_init (stmt_p->name);
    }
  if (stmt_p->alias_print != NULL)
    {
      shmem_free_and_init (stmt_p->alias_print);
    }
  if (stmt_p->info != NULL)
    {
      shmem_free_and_init (stmt_p->info);
    }
  (void) sheap;
  free_and_init (stmt_p);
#endif
}

// *INDENT-OFF*
#if defined (SERVER_MODE)
static SESSION_STATE *
session_of_request (THREAD_ENTRY * thread_p)
{
  return (thread_p != NULL && thread_p->conn_entry != NULL) ? thread_p->conn_entry->session_p : NULL;
}

/*
 * session_note_workmem_use () - keep the most work memory the session of the request has held
 *   return: what it holds now: the statement and what the session keeps itself
 *   statement_bytes(in): what the statement holds
 *   former_max(out): the most it had held before
 *
 * Note: Parallel workers of the statement may come at once. The value only tells how long to sleep near the limit, so one
 *       of two updates may be lost.
 */
int64_t
session_note_workmem_use (THREAD_ENTRY * thread_p, int64_t statement_bytes, int64_t * former_max)
{
  SESSION_STATE *state_p = session_of_request (thread_p);
  if (state_p == NULL)
    {
      *former_max = 0;
      return statement_bytes;
    }
  workmem_query_account_t *acc = __atomic_load_n (&state_p->workmem_account, __ATOMIC_ACQUIRE);
  int64_t now = statement_bytes + (int64_t) workmem_account_get_used_bytes (acc);
  *former_max = __atomic_load_n (&state_p->workmem_max_bytes, __ATOMIC_RELAXED);
  if (now > *former_max)
    {
      __atomic_store_n (&state_p->workmem_max_bytes, now, __ATOMIC_RELAXED);
    }
  return now;
}

void
session_set_workmem_limit_hit (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *state_p = session_of_request (thread_p);
  if (state_p != NULL)
    {
      __atomic_store_n (&state_p->workmem_limit_hit, true, __ATOMIC_RELAXED);
    }
}

bool
session_is_workmem_limit_hit (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *state_p = session_of_request (thread_p);
  return state_p != NULL && __atomic_load_n (&state_p->workmem_limit_hit, __ATOMIC_RELAXED);
}

#endif /* SERVER_MODE */

/* Whether the statements of a client may be ended for the work memory limit: those of every application, the brokers of a
 * standby server too, and of a csql that is not the administrator's. A utility, loaddb and the HA processes go on. */
static bool
session_is_tran_eligible_for_workmem_limit (int tran_index, uint32_t session_id)
{
  if (tran_index == LOG_SYSTEM_TRAN_INDEX)
    {
      return false;
    }
  if (tran_index > 0)
    {
      int client_type = logtb_find_client_type (tran_index);
      if (client_type >= 0)
	{
	  return (BOOT_NORMAL_CLIENT_TYPE (client_type) || BOOT_READ_ONLY_CLIENT_TYPE (client_type))
	    && !BOOT_IS_LOADDB_CLIENT_TYPE (client_type);
	}
    }
  return (session_id != DB_EMPTY_SESSION);
}

#if defined (SERVER_MODE)

static void
session_kill_for_workmem_limit (THREAD_ENTRY * thread_p, const workmem_pending_kill_t * pk)
{
  int tran_index = pk->tran_index;
  uint32_t session_id = pk->session_id;

  if (!workmem_is_limit_enabled ())
    {
      return;
    }

  if (session_id != DB_EMPTY_SESSION && sessions.is_initialized)
    {
      SESSION_ID key_id = session_id;
      SESSION_STATE *session_p = sessions.states_hashmap.find (thread_p, key_id);
      if (session_p != NULL)
	{
	  if (!workmem_is_limit_enabled ())
	    {
	      pthread_mutex_unlock (&session_p->mutex);
	      return;
	    }
	  bool was_attached = (ATOMIC_INC_32 (&session_p->ref_count, 0) > 0);
	  if (was_attached && tran_index < 0)
	    {
	      /* Chosen because no connection held it, but its client came back in the meantime. */
	      workmem_session_account_cancel_kill (session_p->workmem_account);
	      pthread_mutex_unlock (&session_p->mutex);
	      return;
	    }
	  if (!session_p->force_destroy)
	    {
	      session_p->force_destroy = true;
	      __atomic_fetch_add (&g_session_force_destroy_pending, 1U, __ATOMIC_RELEASE);
	    }
	  pthread_mutex_unlock (&session_p->mutex);

	  /* Match only the connection still attached to this session_id; interrupt happens inside the conn lock. */
	  if (was_attached)
	    {
	      (void) css_shutdown_conn_for_workmem_limit (thread_p, session_id, -1, LOGTB_SLAM_NO_WAIT);
	    }
	}
      return;
    }

  if (session_id == DB_EMPTY_SESSION && tran_index > 0 && tran_index != LOG_SYSTEM_TRAN_INDEX)
    {
      (void) css_shutdown_conn_for_workmem_limit (thread_p, DB_EMPTY_SESSION, tran_index, LOGTB_SLAM_NO_WAIT);
    }
}

static void
session_drain_workmem_kills (THREAD_ENTRY * thread_p)
{
  workmem_pending_kill_t pending[WORKMEM_KILL_QUEUE_CAP];
  size_t n;

  while ((n = workmem_drain_pending_kills (pending, WORKMEM_KILL_QUEUE_CAP)) > 0U)
    {
      for (size_t i = 0; i < n; i++)
	{
	  if (!workmem_is_limit_enabled ())
	    {
	      return;
	    }
	  session_kill_for_workmem_limit (thread_p, &pending[i]);
	}
    }
}

void
session_control_daemon_execute (cubthread::entry & thread_ref)
{
  /* a free log chunk that no thread needed for so long goes back: the time after which an idle worker gives back memory */
  static const uint32_t LOG_CHUNK_TRIM_TICKS = 30U;
  static uint32_t expire_ticks = 0U;
  static uint32_t log_chunk_ticks = 0U;

  if (!BO_IS_SERVER_RESTARTED ())
    {
      // wait for boot to finish
      return;
    }

  session_drain_workmem_kills (&thread_ref);
  workmem_periodic_check ();
  if (++log_chunk_ticks >= LOG_CHUNK_TRIM_TICKS || workmem_is_under_pressure ())
    {
      log_chunk_ticks = 0U;
      log_prior_pool_trim ();
    }
  css_expire_emergency_dba_slot (&thread_ref);
  session_drain_workmem_kills (&thread_ref);

  bool need_expire = (++expire_ticks >= 60U);
  if (need_expire)
    {
      expire_ticks = 0U;
    }
  if (need_expire || __atomic_load_n (&g_session_force_destroy_pending, __ATOMIC_ACQUIRE) > 0U)
    {
      session_remove_expired_sessions (&thread_ref);
    }
}

/*
 * session_control_daemon_init () - initialize session control daemon
 */
REGISTER_DAEMON (session_control);

void
session_control_daemon_init ()
{
  assert (session_Control_daemon == NULL);

  cubthread::looper looper = cubthread::looper (std::chrono::seconds (1));
  cubthread::entry_callable_task *daemon_task =
    cubmem::alloc_new<cubthread::entry_callable_task> (shmem_get_heap_id_unlimited (SHMEM_ID_SESSION_TABLE),
						       [] (cubthread::entry &entry_p)
  {
    session_control_daemon_execute (entry_p);
  });

  // create session control daemon thread
  session_Control_daemon = cubthread::get_manager ()->create_daemon (looper, daemon_task, "session-control");
}

/*
 * session_control_daemon_destroy () - destroy session control daemon
 */
void
session_control_daemon_destroy ()
{
  cubthread::get_manager ()->destroy_daemon (session_Control_daemon);
}
#endif /* SERVER_MODE */
// *INDENT-ON*

/*
 * session_states_init () - Initialize session states area
 *
 *   return: NO_ERROR or error code
 *
 * Note: Creates and initializes a main memory hash table that will be
 * used by session states operations. This routine should only be
 * called once during server boot.
 */
int
session_states_init (THREAD_ENTRY * thread_p)
{
  int error_code;

  sessions.last_session_id = 0;
  sessions.num_holdable_cursors = 0;

#if defined (SESSION_DEBUG)
  er_log_debug (ARG_FILE_LINE, "creating session states table\n");
#endif /* SESSION_DEBUG */

  error_code = sessions.states_hashmap.init (sessions_Ts, THREAD_TS_SESSIONS, SESSIONS_HASH_SIZE, 2, 50,
					     session_state_Descriptor);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  sessions.is_initialized = true;

#if defined (SERVER_MODE)
  workmem_set_session_callbacks (session_is_tran_eligible_for_workmem_limit, true);
  session_control_daemon_init ();
#else
  workmem_set_session_callbacks (session_is_tran_eligible_for_workmem_limit, false);
#endif /* !SERVER_MODE */
  return NO_ERROR;
}

/*
 * session_states_finalize () - cleanup the session states information
 *   return: NO_ERROR or error code
 *   thread_p (in) : the thread executing this function
 *
 * Note: This function deletes the session states global storage area.
 *	 This function should be called only during server shutdown
 */
void
session_states_finalize (THREAD_ENTRY * thread_p)
{
  workmem_set_session_callbacks (NULL, false);
#if defined (SERVER_MODE)
  session_control_daemon_destroy ();
#endif /* SERVER_MODE */

  const char *env_value = envvar_get ("DUMP_SESSION");
  if (env_value != NULL && sessions.is_initialized)
    {
      session_states_dump (thread_p);
    }

#if defined (SESSION_DEBUG)
  er_log_debug (ARG_FILE_LINE, "deleting session state table\n");
#endif /* SESSION_DEBUG */

  /* destroy hash and freelist */
  sessions.states_hashmap.destroy ();
  sessions.is_initialized = false;
}

/*
 * session_state_create () - Create a sessions state with the specified id
 *   return: NO_ERROR or error code
 *   session_id (in) : the session id
 *   secret (out) : the new session's secret
 *
 * Note: This function creates and adds a sessions state object to the
 *       sessions state memory hash. This function should be called when a
 *	 session starts.
 */
int
session_state_create (THREAD_ENTRY * thread_p, SESSION_ID * id, char *secret)
{
  SESSION_STATE *session_p = NULL;
  SESSION_ID next_session_id;
  int error;

  assert (id != NULL && secret != NULL);

  *id = DB_EMPTY_SESSION;

#if defined (SERVER_MODE)
  if (thread_p && thread_p->conn_entry && thread_p->conn_entry->session_p)
    {
      SESSION_ID old_id = thread_p->conn_entry->session_id;

      /* session_check_session should clear session_p, right? add safe-guard if necessary. */

      assert (thread_p->conn_entry->session_p->id == old_id);

      session_p = sessions.states_hashmap.find (thread_p, old_id);
      if (session_p == NULL)
	{
	  thread_p->conn_entry->session_id = DB_EMPTY_SESSION;
	  thread_p->conn_entry->session_p = NULL;
	}
      else
	{
	  assert (session_p == thread_p->conn_entry->session_p);

#if !defined(NDEBUG)
	  session_state_verify_ref_count (thread_p, session_p);
#endif
	  thread_p->conn_entry->session_id = DB_EMPTY_SESSION;
	  thread_p->conn_entry->session_p = NULL;
	  session_state_decrease_ref_count (thread_p, session_p);

	  logtb_set_current_user_active (thread_p, false);
	  pthread_mutex_unlock (&session_p->mutex);
	}
    }
#endif

  /* after detaching the previous session, so that a failure does not leave it on the connection */
  error = crypt_generate_random_bytes (secret, SESSION_SECRET_SIZE);
  if (error != NO_ERROR)
    {
      return error;
    }

  /* create search key */
  next_session_id = ATOMIC_INC_32 (&sessions.last_session_id, 1);
  *id = next_session_id;

  /* insert new entry into hash table */
  (void) sessions.states_hashmap.insert (thread_p, *id, session_p);
  if (session_p == NULL)
    {
      /* should not happen */
      assert (false);
      return ER_FAILED;
    }

  /* inserted key might have been incremented; if last_session_id was not modified in the meantime, store the new value
   */
  ATOMIC_CAS_32 (&sessions.last_session_id, next_session_id, *id);

  if (session_p->pl_session_p)
    {
      /* should not happen */
      assert (false);
      er_log_debug (ARG_FILE_LINE, "(assertion fail) PL session is not NULL for a newly created session\n");
      return ER_FAILED;
    }
  memcpy (session_p->secret, secret, SESSION_SECRET_SIZE);

  /* initialize session active time */
  session_p->active_time = time (NULL);

#if defined (SERVER_MODE)
#if !defined (NDEBUG)
  (void) session_state_verify_ref_count (thread_p, session_p);
#endif
  /* increase reference count of new session_p */
  session_state_increase_ref_count (thread_p, session_p);

  session_p->private_lru_index = pgbuf_assign_private_lru (thread_p);
  /* set as thread session */
  session_set_conn_entry_data (thread_p, session_p);

  logtb_set_current_user_active (thread_p, true);
#endif

  /* done with the entry */
  pthread_mutex_unlock (&session_p->mutex);

#if defined (SESSION_DEBUG)
  /* debug logging */
  er_log_debug (ARG_FILE_LINE, "adding session with id %u\n", *id);
  if (prm_get_bool_value (PRM_ID_ER_LOG_DEBUG) == true)
    {
      session_hashmap_iterator it = { thread_p, sessions.states_hashmap };
      SESSION_STATE *state;

      er_log_debug (ARG_FILE_LINE, "printing active sessions\n");

      for (state = it.iterate (); state != NULL; state = it.iterate ())
	{
	  er_log_debug (ARG_FILE_LINE, "session %u", state->id);
	}

      er_log_debug (ARG_FILE_LINE, "finished printing active sessions\n");
    }
#endif /* SESSION_DEBUG */

  return NO_ERROR;
}

/*
 * session_state_destroy () - close a session state
 *   return	    : NO_ERROR or error code
 *   id(in) : the identifier for the session
 *   is_keep_session(in) : whether to keep the session
 */
int
session_state_destroy (THREAD_ENTRY * thread_p, const SESSION_ID id, bool is_keep_session)
{
  SESSION_STATE *session_p;
  int error = NO_ERROR, success = 0;

#if defined (SESSION_DEBUG)
  er_log_debug (ARG_FILE_LINE, "removing session %u", id);
#endif /* SESSION_DEBUG */

  SESSION_ID key_id = id;
  session_p = sessions.states_hashmap.find (thread_p, key_id);
  if (session_p == NULL)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_SES_SESSION_EXPIRED, 0);
      return ER_SES_SESSION_EXPIRED;
    }

#if defined (SERVER_MODE)
  /* the id comes from the request; only the connection the session is attached to may end or keep it */
  if (thread_p->conn_entry == NULL || thread_p->conn_entry->session_p != session_p)
    {
      pthread_mutex_unlock (&session_p->mutex);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SES_SESSION_NOT_ATTACHED, 1, id);
      return ER_SES_SESSION_NOT_ATTACHED;
    }
#endif

  if (is_keep_session == true)
    {
      /* the client leaves the session for now (CAS restart, RESET, ...). session_state_timeout runs from here, not
       * from when the client connected. */
      session_p->active_time = time (NULL);
      pthread_mutex_unlock (&session_p->mutex);
      return NO_ERROR;
    }

#if defined (SERVER_MODE)
  thread_p->conn_entry->session_p = NULL;
  thread_p->conn_entry->session_id = DB_EMPTY_SESSION;

  if (session_p->ref_count > 0)
    {
      session_state_decrease_ref_count (thread_p, session_p);
    }

  logtb_set_current_user_active (thread_p, false);

  if (session_p->ref_count > 0)
    {
      /* This session_state is busy, I can't remove */
      pthread_mutex_unlock (&session_p->mutex);

      return NO_ERROR;
    }

  /* Now we can destroy this session */
  assert (session_p->ref_count == 0);
#endif

  /* Destroy the session related resources like session parameters */
  (void) session_state_uninit (session_p);

  // delete from hash
  if (!sessions.states_hashmap.erase_locked (thread_p, key_id, session_p))
    {
      /* we don't have clear operations on this hash table, this shouldn't happen */
      pthread_mutex_unlock (&session_p->mutex);
      assert_release (false);
      return ER_FAILED;
    }

  return error;
}

/*
 * session_check_session () - check if the session state with id
 *			      exists and update the timeout for it
 *   return	    : NO_ERROR or error code
 *   id(in) : the identifier for the session
 *   secret(in) : the secret the session was created with
 */
int
session_check_session (THREAD_ENTRY * thread_p, const SESSION_ID id, const char *secret)
{
  SESSION_STATE *session_p = NULL;
  int error = NO_ERROR;

#if defined (SESSION_DEBUG)
  er_log_debug (ARG_FILE_LINE, "updating timeout for session_id %u\n", id);
#endif /* SESSION_DEBUG */

#if defined (SERVER_MODE)
  if (thread_p && thread_p->conn_entry && thread_p->conn_entry->session_p)
    {
      SESSION_ID old_id = thread_p->conn_entry->session_id;

      assert (thread_p->conn_entry->session_p->id == old_id);

      session_p = sessions.states_hashmap.find (thread_p, old_id);
      if (session_p == NULL)
	{
	  /* the session in connection entry no longer exists... */
	  /* todo: add safe guard if we cannot accept this case */
	  thread_p->conn_entry->session_id = DB_EMPTY_SESSION;
	  thread_p->conn_entry->session_p = NULL;

	  return ER_FAILED;
	}

      assert (session_p == thread_p->conn_entry->session_p);

#if !defined(NDEBUG)
      session_state_verify_ref_count (thread_p, session_p);
#endif
      thread_p->conn_entry->session_id = DB_EMPTY_SESSION;
      thread_p->conn_entry->session_p = NULL;
      session_state_decrease_ref_count (thread_p, session_p);

      logtb_set_current_user_active (thread_p, false);
      pthread_mutex_unlock (&session_p->mutex);
    }
#endif

  SESSION_ID key_id = id;
  session_p = sessions.states_hashmap.find (thread_p, key_id);
  if (session_p == NULL)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_SES_SESSION_EXPIRED, 0);
      return ER_SES_SESSION_EXPIRED;
    }

  if (session_p->force_destroy)
    {
      pthread_mutex_unlock (&session_p->mutex);
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_SES_SESSION_EXPIRED, 0);
      return ER_SES_SESSION_EXPIRED;
    }

  if (CRYPTO_memcmp (session_p->secret, secret, SESSION_SECRET_SIZE) != 0)
    {
      pthread_mutex_unlock (&session_p->mutex);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SES_SESSION_SECRET_MISMATCH, 1, id);
      return ER_SES_SESSION_SECRET_MISMATCH;
    }

  /* update session active time */
  session_p->active_time = time (NULL);

#if defined (SERVER_MODE)
#if !defined (NDEBUG)
  (void) session_state_verify_ref_count (thread_p, session_p);
#endif
  /* increase reference count of new session_p */
  session_state_increase_ref_count (thread_p, session_p);
  session_set_conn_entry_data (thread_p, session_p);
  if (session_p->workmem_account != NULL)
    {
      workmem_session_account_set_tran (session_p->workmem_account, LOG_FIND_THREAD_TRAN_INDEX (thread_p));
    }

  logtb_set_current_user_active (thread_p, true);
#endif

  /* done with the entry */
  pthread_mutex_unlock (&session_p->mutex);

  return error;
}

/*
 * session_remove_expired_sessions () - remove expired sessions
 *   return      : NO_ERROR or error code
 */
static int
session_remove_expired_sessions (THREAD_ENTRY * thread_p)
{
#define EXPIRED_SESSION_BUFFER_SIZE 1024
  session_hashmap_iterator it = { thread_p, sessions.states_hashmap };
  SESSION_STATE *state = NULL;
  int err = NO_ERROR, success = 0;
  bool is_expired = false;
  SESSION_INFO active_sessions;
  SESSION_ID expired_sid_buffer[EXPIRED_SESSION_BUFFER_SIZE];
  int n_expired_sids = 0;
  int sid_index;
  bool finished = false;

  active_sessions.count = -1;
  active_sessions.session_ids = NULL;

  /* Loop until all expired sessions are removed.
   * NOTE: We cannot call lf_hash_delete while iterating... lf_hash_delete may have to retry, which also resets the
   *       lock-free transaction. And resetting lock-free transaction can break our iterator.
   */
  while (!finished)
    {
      it.restart ();
      while (true)
	{
	  state = it.iterate ();
	  if (state == NULL)
	    {
	      finished = true;
	      break;
	    }

	  /* iterate next. the mutex lock of the current state will be released */
	  if (session_check_timeout (state, &active_sessions, &is_expired) != NO_ERROR)
	    {
	      pthread_mutex_unlock (&state->mutex);
	      sessions.states_hashmap.end_tran (thread_p);
	      err = ER_FAILED;
	      goto exit_on_end;
	    }

	  if (is_expired)
	    {
	      /* Destroy this session after the iteration. A kept session goes too, when its client did not come back
	       * within session_state_timeout. */
	      assert (state->ref_count == 0);

	      expired_sid_buffer[n_expired_sids++] = state->id;

	      if (n_expired_sids == EXPIRED_SESSION_BUFFER_SIZE)
		{
		  /* No more room in buffer */

		  /* Interrupt iteration. */
		  /* Free current entry mutex. */
		  pthread_mutex_unlock (&state->mutex);
		  /* End lock-free transaction started by iterator. */
		  sessions.states_hashmap.end_tran (thread_p);
		  break;
		}
	    }
	}

      /* Remove expired sessions. */
      for (sid_index = 0; sid_index < n_expired_sids; sid_index++)
	{
	  state = sessions.states_hashmap.find (thread_p, expired_sid_buffer[sid_index]);
	  if (state == NULL)
	    {
	      /* ended in the meantime */
	      continue;
	    }

	  /* Its client may have come back since the iteration. Check again under the lock kept until the session is
	   * erased, or the client would get a session that is being destroyed. */
	  if (session_check_timeout (state, &active_sessions, &is_expired) != NO_ERROR)
	    {
	      pthread_mutex_unlock (&state->mutex);
	      err = ER_FAILED;
	      goto exit_on_end;
	    }

	  if (!is_expired)
	    {
	      pthread_mutex_unlock (&state->mutex);
	      continue;
	    }

	  assert (state->ref_count == 0);

	  /* Destroy the session related resources like session parameters */
	  (void) session_state_uninit (state);

	  if (!sessions.states_hashmap.erase_locked (thread_p, expired_sid_buffer[sid_index], state))
	    {
	      /* we don't have clear operations on this hash table, this shouldn't happen */
	      pthread_mutex_unlock (&state->mutex);
	      assert_release (false);
	      err = ER_FAILED;
	      goto exit_on_end;
	    }
	}
      n_expired_sids = 0;
    }

exit_on_end:
  if (active_sessions.session_ids != NULL)
    {
      assert (active_sessions.count > 0);
      shmem_free_and_init (active_sessions.session_ids);
    }

  return err;

#undef EXPIRED_SESSION_BUFFER_SIZE
}

/*
 * session_check_timeout  () - verify if a session timeout expired
 *   return              : NO_ERROR or error code
 *   session_p(in)       : session id
 *   active_sessions(in) : array of the active sessions info
 *   remove(out)         : true if session timeout expired and it doesn't have an active connection, false otherwise
 */
static int
session_check_timeout (SESSION_STATE * session_p, SESSION_INFO * active_sessions, bool * remove)
{
  int err = NO_ERROR;
  time_t curr_time = time (NULL);

  (*remove) = false;

  if (session_p->force_destroy)
    {
      if (session_p->ref_count == 0)
	{
	  (*remove) = true;
	}
      return err;
    }

  if ((curr_time - session_p->active_time) >= prm_get_integer_value (PRM_ID_SESSION_STATE_TIMEOUT))
    {
#if defined (SERVER_MODE)
      int i;

      /* first see if we still have an active connection */
      if (active_sessions->count == -1)
	{
	  /* we need to get the active connection list */
	  err = css_get_session_ids_for_active_connections (&active_sessions->session_ids, &active_sessions->count);
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	}
      for (i = 0; i < active_sessions->count; i++)
	{
	  if (active_sessions->session_ids[i] == session_p->id)
	    {
	      /* also update session active time */
	      session_p->active_time = time (NULL);
	      return err;
	    }
	}
#endif
      /* remove this session: timeout expired and it doesn't have an active connection. */
#if defined (SESSION_DEBUG)
      er_log_debug (ARG_FILE_LINE, "timeout expired for session %u\n", session_p->id);
#endif /* SESSION_DEBUG */

      (*remove) = true;
    }
  else
    {
#if defined (SESSION_DEBUG)
      er_log_debug (ARG_FILE_LINE, "timeout ok for session %u\n", session_p->id);
#endif /* SESSION_DEBUG */
    }

  return err;
}

static workmem_query_account_t *
session_ensure_workmem_account (SESSION_STATE * state_p, THREAD_ENTRY * thread_p)
{
#if !defined (SERVER_MODE)
  (void) state_p;
  (void) thread_p;
  return NULL;
#else
  if (state_p == NULL)
    {
      return NULL;
    }
  workmem_query_account_t *acc = __atomic_load_n (&state_p->workmem_account, __ATOMIC_ACQUIRE);
  if (acc != NULL)
    {
      return acc;
    }
  int tran_index = (thread_p != NULL) ? LOG_FIND_THREAD_TRAN_INDEX (thread_p) : -1;
  workmem_query_account_t *fresh = workmem_session_account_create (tran_index, state_p->id);
  if (fresh == NULL)
    {
      return NULL;
    }
  workmem_query_account_t *expected = NULL;
  if (__atomic_compare_exchange_n (&state_p->workmem_account, &expected, fresh, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
      return fresh;
    }
  workmem_session_account_destroy (fresh);
  return expected;
#endif
}

static workmem_session_heap_t *
session_ensure_workmem_heap (SESSION_STATE * state_p, THREAD_ENTRY * thread_p)
{
#if !defined (SERVER_MODE)
  (void) state_p;
  (void) thread_p;
  return NULL;
#else
  if (state_p == NULL)
    {
      return NULL;
    }
  workmem_session_heap_t *sheap = __atomic_load_n (&state_p->workmem_heap, __ATOMIC_ACQUIRE);
  if (sheap != NULL)
    {
      return sheap;
    }
  workmem_query_account_t *acc = session_ensure_workmem_account (state_p, thread_p);
  if (acc == NULL)
    {
      return NULL;
    }
  workmem_session_heap_t *fresh = workmem_session_heap_create (acc);
  if (fresh == NULL)
    {
      return NULL;
    }
  workmem_session_heap_t *expected = NULL;
  if (__atomic_compare_exchange_n (&state_p->workmem_heap, &expected, fresh, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
      return fresh;
    }
  workmem_session_heap_destroy (fresh);
  return expected;
#endif
}

#if defined (SERVER_MODE)
UINTPTR
session_get_workmem_heap_id (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return 0;
    }
  workmem_session_heap_t *sheap = session_ensure_workmem_heap (state_p, thread_p);
  return workmem_session_to_heap_id (sheap);
}
#endif

static
  cubmem::heap_id
session_obj_heap_id (SESSION_STATE * state_p, THREAD_ENTRY * thread_p, cubmem::heap_id fallback_hid)
{
#if defined (SERVER_MODE)
  (void) fallback_hid;
  workmem_session_heap_t *sheap = session_ensure_workmem_heap (state_p, thread_p);
  return cubmem::heap_id (workmem_session_to_heap_id (sheap));
#else
  (void) state_p;
  (void) thread_p;
  return fallback_hid;
#endif
}

static internal_lob_upload_store *
session_ensure_internal_lob_upload_store (SESSION_STATE * state_p, THREAD_ENTRY * thread_p)
{
  internal_lob_upload_store *store = __atomic_load_n (&state_p->internal_lob_upload_store_p, __ATOMIC_ACQUIRE);
  if (store != NULL)
    {
      return store;
    }
  cubmem::heap_id heap_id = session_obj_heap_id (state_p, thread_p, cubmem::heap_id (0));
#if defined (SERVER_MODE)
  if (heap_id.value == 0)
    {
      return NULL;
    }
#endif
  internal_lob_upload_store *fresh = NULL;
  try
  {
    fresh = cubmem::alloc_new < internal_lob_upload_store > (heap_id, heap_id);
  }
  catch (const std::bad_alloc &)
  {
    fresh = NULL;
  }
  if (fresh == NULL)
    {
      return NULL;
    }
  internal_lob_upload_store *expected = NULL;
  if (__atomic_compare_exchange_n (&state_p->internal_lob_upload_store_p, &expected, fresh, 0, __ATOMIC_ACQ_REL,
				   __ATOMIC_ACQUIRE))
    {
      return fresh;
    }
  cubmem::alloc_delete (heap_id, fresh);
  return expected;
}

static internal_lob_issued_locators *
session_ensure_internal_lob_issued (SESSION_STATE * state_p, THREAD_ENTRY * thread_p)
{
  internal_lob_issued_locators *issued = __atomic_load_n (&state_p->internal_lob_issued_p, __ATOMIC_ACQUIRE);
  if (issued != NULL)
    {
      return issued;
    }
  cubmem::heap_id heap_id = session_obj_heap_id (state_p, thread_p, cubmem::heap_id (0));
#if defined (SERVER_MODE)
  if (heap_id.value == 0)
    {
      return NULL;
    }
#endif
  internal_lob_issued_locators *fresh = NULL;
  try
  {
    fresh = cubmem::alloc_new < internal_lob_issued_locators > (heap_id, heap_id);
  }
  catch (const std::bad_alloc &)
  {
    fresh = NULL;
  }
  if (fresh == NULL)
    {
      return NULL;
    }
  internal_lob_issued_locators *expected = NULL;
  if (__atomic_compare_exchange_n (&state_p->internal_lob_issued_p, &expected, fresh, 0, __ATOMIC_ACQ_REL,
				   __ATOMIC_ACQUIRE))
    {
      return fresh;
    }
  cubmem::alloc_delete (heap_id, fresh);
  return expected;
}

static PL_SESSION *
session_ensure_pl_session (SESSION_STATE * state_p, THREAD_ENTRY * thread_p)
{
  PL_SESSION *pl_session = __atomic_load_n (&state_p->pl_session_p, __ATOMIC_ACQUIRE);
  if (pl_session != NULL)
    {
      return pl_session;
    }
  cubmem::heap_id heap_id = session_obj_heap_id (state_p, thread_p, cubpl::pl_heap_id ());
#if defined (SERVER_MODE)
  if (heap_id.value == 0)
    {
      return NULL;
    }
#endif
  PL_SESSION *fresh = NULL;
  try
  {
    fresh = cubmem::alloc_new < PL_SESSION > (heap_id, state_p->id, heap_id);
  }
  catch (const std::bad_alloc &)
  {
    fresh = NULL;
  }
  if (fresh == NULL)
    {
      return NULL;
    }
  PL_SESSION *expected = NULL;
  if (__atomic_compare_exchange_n (&state_p->pl_session_p, &expected, fresh, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
      return fresh;
    }
  cubmem::alloc_delete (heap_id, fresh);
  return expected;
}

workmem_query_account_t *
session_get_or_create_workmem_account (THREAD_ENTRY * thread_p)
{
#if !defined (SERVER_MODE)
  (void) thread_p;
  return NULL;
#else
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  if (thread_p == NULL || thread_p->conn_entry == NULL || thread_p->conn_entry->session_p == NULL)
    {
      return NULL;
    }
  SESSION_STATE *state_p = thread_p->conn_entry->session_p;
  workmem_query_account_t *acc = session_ensure_workmem_account (state_p, thread_p);
  if (acc != NULL)
    {
      workmem_session_account_set_tran (acc, LOG_FIND_THREAD_TRAN_INDEX (thread_p));
      workmem_account_ref (acc);
    }
  return acc;
#endif
}

/*
 * free_session_variable () - free memory allocated for a session variable
 * return : void
 * var (in) : session variable
 * acc (in) : owning session work memory account, or NULL
 */
static void
free_session_variable (SESSION_VARIABLE * var, workmem_session_heap_t * sheap, workmem_query_account_t * acc)
{
  if (var == NULL)
    {
      return;
    }

  if (var->name != NULL)
    {
#if defined (SERVER_MODE)
      workmem_session_free (sheap, var->name);
      var->name = NULL;
#else
      free_and_init (var->name);
#endif
    }

  if (var->value != NULL)
    {
      if (var->accounted_bytes > 0)
	{
#if !defined (SERVER_MODE)
	  workmem_account_add_external_untunable (acc, -((int64_t) var->accounted_bytes));
#else
	  (void) acc;
#endif
	  var->accounted_bytes = 0;
	}
      if (QSTR_IS_ANY_CHAR_OR_BIT (DB_VALUE_DOMAIN_TYPE (var->value)) && var->value->data.ch.medium.buf != NULL)
	{
	  /* free allocated string */
#if defined (SERVER_MODE)
	  workmem_session_free (sheap, const_cast < char *>(var->value->data.ch.medium.buf));
	  var->value->data.ch.medium.buf = NULL;
#else
	  free_and_init (var->value->data.ch.medium.buf);
#endif
	}
#if defined (SERVER_MODE)
      workmem_session_free (sheap, var->value);
      var->value = NULL;
#else
      free_and_init (var->value);
#endif
    }

#if defined (SERVER_MODE)
  workmem_session_free (sheap, var);
#else
  (void) sheap;
  free_and_init (var);
#endif
}

/*
 * session_add_variable () - add a session variable to the list
 * return:   error code
 * thread_p (in)  : worker thread
 * state_p (in)	  : session state object
 * name (in)	  : name of the variable
 * value (in)	  : variable value
 */
static int
session_add_variable (THREAD_ENTRY * thread_p, SESSION_STATE * state_p, const DB_VALUE * name, DB_VALUE * value)
{
  SESSION_VARIABLE *var = NULL;
  SESSION_VARIABLE *current = NULL;
  int count = 0;
  size_t len;
  const char *name_str;
  workmem_query_account_t *acc = session_ensure_workmem_account (state_p, thread_p);
  workmem_session_heap_t *sheap = NULL;

#if defined (SERVER_MODE)
  if (acc == NULL)
    {
      /* the free would take the bytes of the value from an account made later, which never had them */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (workmem_query_account_t));
      return ER_FAILED;
    }
  sheap = session_ensure_workmem_heap (state_p, thread_p);
  if (sheap == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 4096);
      return ER_FAILED;
    }
#endif /* SERVER_MODE */

  assert (DB_VALUE_DOMAIN_TYPE (name) == DB_TYPE_CHAR);

  name_str = db_get_string (name);

  assert (name_str != NULL);

  len = db_get_string_size (name);
  len = MAX (len, strlen ("collect_exec_stats"));

  if (strncasecmp (name_str, "collect_exec_stats", len) == 0)
    {
      if (db_get_int (value) == 1)
	{
	  perfmon_start_watch (NULL);
	}
      else if (db_get_int (value) == 0)
	{
	  perfmon_stop_watch (NULL);
	}
    }
  else if (strncasecmp (name_str, "trace_plan", 10) == 0)
    {
      if (state_p->plan_string != NULL)
	{
#if defined (SERVER_MODE)
	  workmem_session_free (sheap, state_p->plan_string);
	  state_p->plan_string = NULL;
#else
	  free_and_init (state_p->plan_string);
#endif
	}

#if defined (SERVER_MODE)
      {
	const char *plan_str = db_get_string (value);
	if (plan_str != NULL)
	  {
	    size_t plan_len = strlen (plan_str) + 1;
	    state_p->plan_string = (char *) workmem_session_alloc (sheap, plan_len);
	    if (state_p->plan_string != NULL)
	      {
		memcpy (state_p->plan_string, plan_str, plan_len);
	      }
	  }
      }
#else
      state_p->plan_string = strdup (db_get_string (value));
#endif
    }

  current = state_p->session_variables;
  while (current)
    {
      assert (current->name != NULL);

      if (intl_identifier_casecmp (name_str, current->name) == 0)
	{
	  /* if it already exists, just update the value */
	  return update_session_variable (current, value, sheap, acc);
	}

      /* the variable of the broker must not take one of the variables the user may define */
      if (intl_identifier_casecmp (current->name, SESSION_CAS_RESTORE_VARIABLE) != 0)
	{
	  count++;
	}

      current = current->next;
    }

  if (count >= MAX_SESSION_VARIABLES_COUNT && intl_identifier_casecmp (name_str, SESSION_CAS_RESTORE_VARIABLE) != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SES_TOO_MANY_VARIABLES, 0);
      return ER_FAILED;
    }

  /* create a new session variable and add it to the list */
#if defined (SERVER_MODE)
  var = (SESSION_VARIABLE *) workmem_session_alloc (sheap, sizeof (SESSION_VARIABLE));
  if (var != NULL)
    {
      memset (var, 0, sizeof (SESSION_VARIABLE));
    }
#else
  var = (SESSION_VARIABLE *) calloc (1, sizeof (SESSION_VARIABLE));
#endif
  if (var == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (SESSION_VARIABLE));
      return ER_FAILED;
    }

  len = db_get_string_size (name);
#if defined (SERVER_MODE)
  var->name = (char *) workmem_session_alloc (sheap, len + 1);
#else
  var->name = (char *) malloc (len + 1);
#endif
  if (var->name == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, len + 1);
      goto error;
    }

  memcpy (var->name, name_str, len);
  var->name[len] = 0;

  var->value = db_value_alloc_and_copy (value, &var->accounted_bytes, sheap, acc);
  if (var->value == NULL)
    {
      goto error;
    }

  /* add new variable to the beginning of the list */
  var->next = state_p->session_variables;
  state_p->session_variables = var;

  return NO_ERROR;

error:
  free_session_variable (var, sheap, acc);

  return ER_FAILED;
}

/*
 * session_put_string () - make a string value of a session variable in a buffer of the variable
 * return : false for a type that is not a string
 * dest (out)  : the value; it takes str
 * src (in)    : the string to copy, may be in str or be dest
 * str (in)    : the buffer, large enough
 * length (in) : db_get_string_size () of src
 */
static bool
session_put_string (DB_VALUE * dest, const DB_VALUE * src, char *str, int length)
{
  const DB_TYPE type = DB_VALUE_DOMAIN_TYPE (src);
  const char *src_str = db_get_string (src);
  const int precision = db_value_precision (src);

  if (src_str != NULL)
    {
      memmove (str, src_str, length);
    }

  switch (type)
    {
    case DB_TYPE_CHAR:
      db_make_char (dest, precision, str, length, db_get_string_codeset (src), db_get_string_collation (src));
      return true;
    case DB_TYPE_VARCHAR:
      db_make_varchar (dest, precision, str, length, db_get_string_codeset (src), db_get_string_collation (src));
      return true;
    case DB_TYPE_BIT:
      db_make_bit (dest, precision, str, length);
      return true;
    case DB_TYPE_VARBIT:
      db_make_varbit (dest, precision, str, length);
      return true;
    default:
      assert (false);
      return false;
    }
}

/*
 * db_value_alloc_and_copy () - create a DB_VALUE on the heap
 * return   : DB_VALUE or NULL
 * src (in) : value to copy
 * accounted_bytes (in/out) : in, the bytes of the value this one replaces; out, bytes accounted into acc
 * acc (in) : owning session work memory account, or NULL
 */
static DB_VALUE *
db_value_alloc_and_copy (const DB_VALUE * src, size_t * accounted_bytes, workmem_session_heap_t * sheap,
			 workmem_query_account_t * acc)
{
  DB_TYPE src_dbtype;
  DB_VALUE *dest = NULL;
  DB_VALUE conv;
  int length = 0;
  size_t alloc_bytes = 0;
  char *str = NULL;
  size_t replaced_bytes = 0;

  if (accounted_bytes != NULL)
    {
      replaced_bytes = *accounted_bytes;
      *accounted_bytes = 0;
    }

#if defined (SERVER_MODE)
  dest = (DB_VALUE *) workmem_session_alloc (sheap, sizeof (DB_VALUE));
#else
  (void) sheap;
  dest = (DB_VALUE *) malloc (sizeof (DB_VALUE));
#endif
  if (dest == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE));
      return NULL;
    }

  src_dbtype = DB_VALUE_DOMAIN_TYPE (src);
  if (DB_IS_NULL (src))
    {
      db_make_null (dest);
      return dest;
    }

  if (TP_IS_NUMERIC_TYPE (src_dbtype))
    {
      pr_clone_value ((DB_VALUE *) src, dest);
      return dest;
    }

  if (!QSTR_IS_ANY_CHAR_OR_BIT (src_dbtype))
    {
      /* attempt to convert to varchar; the built-in domain is shared by every thread and must not be changed */
      TP_DOMAIN domain;

      tp_domain_init (&domain, DB_TYPE_VARCHAR);
      domain.precision = TP_FLOATING_PRECISION_VALUE;

      db_make_null (&conv);
      if (tp_value_cast (src, &conv, &domain, false) != DOMAIN_COMPATIBLE)
	{
	  if (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
	    {
#if defined (SERVER_MODE)
	      workmem_session_free (sheap, dest);
	      dest = NULL;
#else
	      free_and_init (dest);
#endif
	      return NULL;
	    }
	  db_make_null (dest);
	  return dest;
	}

      src_dbtype = DB_TYPE_VARCHAR;
#if defined (SERVER_MODE)
      workmem_session_free (sheap, dest);
      dest = NULL;
#else
      free_and_init (dest);
#endif
      if (accounted_bytes != NULL)
	{
	  *accounted_bytes = replaced_bytes;
	}
      dest = db_value_alloc_and_copy (&conv, accounted_bytes, sheap, acc);
      pr_clear_value (&conv);

      return dest;
    }

  length = db_get_string_size (src);
  alloc_bytes = (size_t) length + 1U;
  /* SET runs no query on the server, so no abort of a query would stop a session chosen by Stage 2 from growing. */
  if (alloc_bytes > MAX (replaced_bytes, SESSION_VARIABLE_UNCHECKED_BYTES)
      && workmem_session_account_is_chosen (acc, (int64_t) (alloc_bytes - replaced_bytes)))
    {
#if defined (SERVER_MODE)
      workmem_session_free (sheap, dest);
      dest = NULL;
#else
      free_and_init (dest);
#endif
      workmem_set_limit_error (ARG_FILE_LINE, alloc_bytes);
      return NULL;
    }
#if defined (SERVER_MODE)
  str = (char *) workmem_session_alloc (sheap, alloc_bytes);
#else
  str = (char *) malloc (alloc_bytes);
#endif
  if (str == NULL)
    {
#if defined (SERVER_MODE)
      workmem_session_free (sheap, dest);
      dest = NULL;
#else
      free_and_init (dest);
#endif
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, alloc_bytes);
      return NULL;
    }
#if !defined (SERVER_MODE)
  workmem_account_add_external_untunable (acc, (int64_t) alloc_bytes);
#endif
  if (accounted_bytes != NULL)
    {
      *accounted_bytes = alloc_bytes;
    }

  if (!session_put_string (dest, src, str, length))
    {
#if !defined (SERVER_MODE)
      workmem_account_add_external_untunable (acc, -((int64_t) alloc_bytes));
#endif
      if (accounted_bytes != NULL)
	{
	  *accounted_bytes = 0;
	}
#if defined (SERVER_MODE)
      workmem_session_free (sheap, str);
      str = NULL;
      workmem_session_free (sheap, dest);
      dest = NULL;
#else
      free_and_init (str);
      free_and_init (dest);
#endif
      return NULL;
    }

  return dest;
}

/*
 * update_session_variable () - update the value of a session variable
 * return : error code or NO_ERROR
 * var (in/out)	  : the variable to update
 * new_value (in) : the new value
 * sheap (in)     : owning session heap, or NULL
 * acc (in)       : owning session work memory account, or NULL
 */
static int
update_session_variable (SESSION_VARIABLE * var, const DB_VALUE * new_value, workmem_session_heap_t * sheap,
			 workmem_query_account_t * acc)
{
  size_t new_accounted = var->accounted_bytes;

  /* A statement may assign once for each row, so a value that fits takes the place of the old one: a number in place of
   * a number, a string in the buffer of a string. Nothing can fail there. Readers have copies (session_get_variable). */
  if (var->value != NULL && !DB_IS_NULL (new_value))
    {
      const DB_TYPE new_type = DB_VALUE_DOMAIN_TYPE (new_value);

      if (TP_IS_NUMERIC_TYPE (new_type) && var->accounted_bytes == 0)
	{
	  pr_clone_value (new_value, var->value);
	  return NO_ERROR;
	}
      if (QSTR_IS_ANY_CHAR_OR_BIT (new_type) && var->accounted_bytes > 0)
	{
	  const int length = db_get_string_size (new_value);
	  const size_t need_bytes = (size_t) length + 1U;

	  /* accounted_bytes stays the size of the buffer */
	  if (need_bytes <= var->accounted_bytes
	      && (var->accounted_bytes <= SESSION_VARIABLE_KEEP_BYTES || need_bytes >= var->accounted_bytes / 2))
	    {
	      char *buf = const_cast < char *>(var->value->data.ch.medium.buf);
	      return session_put_string (var->value, new_value, buf, length) ? NO_ERROR : ER_FAILED;
	    }
	}
    }

  DB_VALUE *value = db_value_alloc_and_copy (new_value, &new_accounted, sheap, acc);
  if (value == NULL)
    {
      /* the variable keeps its value */
      return ER_FAILED;
    }
  const DB_TYPE type = var->value != NULL ? DB_VALUE_DOMAIN_TYPE (var->value) : DB_TYPE_NULL;
  if (DB_IS_NULL (value) && type != DB_TYPE_NULL)
    {
      /* CBRD-27583: a session variable's type is its value's domain; assigning NULL keeps that type, as a NULL of it */
      db_value_domain_init (value, type, db_value_precision (var->value), db_value_scale (var->value));
      if (QSTR_IS_ANY_CHAR_OR_BIT (type))
	{
	  value->data.ch.medium.buf = NULL;
	}
      if (TP_IS_CHAR_TYPE (type))
	{
	  db_string_put_cs_and_collation (value, db_get_string_codeset (var->value),
					  db_get_string_collation (var->value));
	}
    }

  if (var->value != NULL)
    {
      if (var->accounted_bytes > 0)
	{
#if !defined (SERVER_MODE)
	  workmem_account_add_external_untunable (acc, -((int64_t) var->accounted_bytes));
#endif
	  var->accounted_bytes = 0;
	}
      if (QSTR_IS_ANY_CHAR_OR_BIT (DB_VALUE_DOMAIN_TYPE (var->value)) && var->value->data.ch.medium.buf != NULL)
	{
	  /* free allocated string */
#if defined (SERVER_MODE)
	  workmem_session_free (sheap, const_cast < char *>(var->value->data.ch.medium.buf));
	  var->value->data.ch.medium.buf = NULL;
#else
	  free_and_init (var->value->data.ch.medium.buf);
#endif
	}
#if defined (SERVER_MODE)
      workmem_session_free (sheap, var->value);
      var->value = NULL;
#else
      free_and_init (var->value);
#endif
    }

  var->value = value;
  var->accounted_bytes = new_accounted;

  return NO_ERROR;
}

/*
 * session_drop_variable () - drop a session variable from the list
 * return:   error code
 * state_p (in)	  : session state object
 * name (in)	  : name of the variable
 */
static int
session_drop_variable (SESSION_STATE * state_p, const DB_VALUE * name)
{
  SESSION_VARIABLE *current = NULL, *prev = NULL;
  const char *name_str;

  if (state_p->session_variables == NULL)
    {
      return NO_ERROR;
    }

  assert (DB_VALUE_DOMAIN_TYPE (name) == DB_TYPE_CHAR);
  name_str = db_get_string (name);

  assert (name_str != NULL);

  current = state_p->session_variables;
  while (current)
    {
      assert (current->name != NULL);

      if (intl_identifier_casecmp (name_str, current->name) == 0)
	{
	  SESSION_VARIABLE *next = current->next;
#if defined (SERVER_MODE)
	  free_session_variable (current, state_p->workmem_heap, state_p->workmem_account);
#else
	  free_session_variable (current, NULL, state_p->workmem_account);
#endif
	  if (prev == NULL)
	    {
	      state_p->session_variables = next;
	    }
	  else
	    {
	      prev->next = next;
	    }
	  return NO_ERROR;
	}

      prev = current;
      current = current->next;
    }

  return NO_ERROR;
}

/*
 * session_get_session_id  () - get the session id associated with a thread
 *   return  : NO_ERROR or error code
 *   thread_p  (in) : thread for which to get the session id
 *   session_id(out): session_id
 */
int
session_get_session_id (THREAD_ENTRY * thread_p, SESSION_ID * id)
{
  assert (id != NULL);

#if !defined(SERVER_MODE)
  *id = db_Session_id;

  return NO_ERROR;
#else
  if (thread_p == NULL)
    {
      return ER_FAILED;
    }

  if (thread_p->conn_entry == NULL)
    {
      return ER_FAILED;
    }

  *id = thread_p->conn_entry->session_id;

  return NO_ERROR;
#endif /* SERVER_MODE */
}

/*
 * session_get_last_insert_id  () - get the value of the last inserted id
 *				    in the session associated with a thread
 *   return  : NO_ERROR or error code
 *   thread_p (in)  : thread that identifies the session
 *   value (out)    : pointer into which to store the last insert id value
 *   update_last_insert_id(in): whether update the last insert id
 */
int
session_get_last_insert_id (THREAD_ENTRY * thread_p, DB_VALUE * value, bool update_last_insert_id)
{
  SESSION_STATE *state_p = NULL;

  assert (value != NULL);
  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }
  if (update_last_insert_id && !state_p->is_trigger_involved && !DB_IS_NULL (&state_p->cur_insert_id))
    {
      pr_clone_value (&state_p->cur_insert_id, &state_p->last_insert_id);
      pr_clear_value (&state_p->cur_insert_id);
    }
  pr_clone_value (&state_p->last_insert_id, value);

  return NO_ERROR;
}

/*
 * session_set_cur_insert_id  () - set the value of the current inserted id
 *				in the session associated with a thread
 *   return  : NO_ERROR or error code
 *   thread_p (in) : thread that identifies the session
 *   value (in)	   : the value of the last inserted id
 *   force (in)    : update the value unconditionally
 *
 * Note: Even though we allow other data types for serial columns, the session
 * keeps the value of the last insert id as a DB_TYPE_NUMERIC. This function
 * performs a coercion here if needed.
 */
int
session_set_cur_insert_id (THREAD_ENTRY * thread_p, const DB_VALUE * value, bool force)
{
  SESSION_STATE *state_p = NULL;
  bool need_coercion = false;

  if (DB_VALUE_TYPE (value) != DB_TYPE_NUMERIC)
    {
      need_coercion = true;
    }
  else if (DB_VALUE_PRECISION (value) != DB_DEFAULT_NUMERIC_PRECISION
	   || DB_VALUE_SCALE (value) != DB_DEFAULT_NUMERIC_SCALE)
    {
      need_coercion = true;
    }

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  if ((force == false && state_p->is_last_insert_id_generated == true) || state_p->is_trigger_involved == true)
    {
      return NO_ERROR;
    }

  if (!DB_IS_NULL (&state_p->cur_insert_id))
    {
      pr_clone_value (&state_p->cur_insert_id, &state_p->last_insert_id);
      pr_clear_value (&state_p->cur_insert_id);
    }

  if (!need_coercion)
    {
      pr_clone_value ((DB_VALUE *) value, &state_p->cur_insert_id);
    }
  else
    {
      TP_DOMAIN *num = tp_domain_resolve_default (DB_TYPE_NUMERIC);
      num->precision = DB_DEFAULT_NUMERIC_PRECISION;
      num->scale = DB_DEFAULT_NUMERIC_SCALE;
      if (tp_value_cast (value, &state_p->cur_insert_id, num, false) != DOMAIN_COMPATIBLE)
	{
	  pr_clear_value (&state_p->cur_insert_id);
	  return ER_FAILED;
	}
    }

  state_p->is_last_insert_id_generated = true;

  return NO_ERROR;
}

/*
 * session_reset_cur_insert_id () - reset the current insert_id as NULL
 *                                  when the insert fail.
 *   return  : NO_ERROR or error code
 *   thread_p (in) : thread that identifies the session
 */
int
session_reset_cur_insert_id (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *state_p = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  if (state_p->is_trigger_involved)
    {
      return NO_ERROR;
    }

  if (state_p->is_last_insert_id_generated == false)
    {
      return NO_ERROR;
    }

  pr_clear_value (&state_p->cur_insert_id);
  state_p->is_last_insert_id_generated = false;

  return NO_ERROR;
}

/*
 * session_begin_insert_values  () - set is_last_insert_id_generated to false
 *                                  in the session associated with a thread
 *   return  : NO_ERROR or error code
 *   thread_p (in) : thread that identifies the session
 */
int
session_begin_insert_values (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *state_p = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  if (state_p->is_trigger_involved)
    {
      return NO_ERROR;
    }

  state_p->is_last_insert_id_generated = false;

  return NO_ERROR;
}

/*
 * session_set_trigger_state () - set is_trigger_involved
 *
 *   return  : NO_ERROR or error code
 *   thread_p (in) : thread that identifies the session
 *   in_trigger(in):
 */
int
session_set_trigger_state (THREAD_ENTRY * thread_p, bool in_trigger)
{
  SESSION_STATE *state_p = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  state_p->is_trigger_involved = in_trigger;

  return NO_ERROR;
}



/*
 * session_get_row_count () - get the affected row count from the session
 *			      associated with a thread
 *   return  : NO_ERROR or error code
 *   thread_p(in)	  : thread that identifies the session
 *   row_count(out)	  : pointer into which to store the count
 *
 * Note: Row count refers to the number of rows affected by the last INSERT,
 * UPDATE or DELETE statement
 */
int
session_get_row_count (THREAD_ENTRY * thread_p, int *row_count)
{
  SESSION_STATE *state_p = NULL;

  assert (row_count != NULL);
  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  *row_count = state_p->row_count;

  return NO_ERROR;
}

/*
 * session_set_row_count () - set the count of affected rows for a session
 *
 *   return  : NO_ERROR or error code
 *   thread_p(in)     : thread that identifies the session
 *   row_count(in)    : row count
 */
int
session_set_row_count (THREAD_ENTRY * thread_p, const int row_count)
{
  SESSION_STATE *state_p = NULL;
  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

#if 0
  er_log_debug (ARG_FILE_LINE, "setting row_count for session %u to %d\n", state_p->id, state_p->row_count);
#endif

  state_p->row_count = row_count;

  return NO_ERROR;
}

/*
 * session_get_session_params () - get the list of session parameters stored
 *				   in session_state
 *
 *   return			 : NO_ERROR or error code
 *   thread_p(in)		 : thread that identifies the session
 *   session_parameters_ptr(out) : pointer to session parameter list
 */
int
session_get_session_parameters (THREAD_ENTRY * thread_p, SESSION_PARAM ** session_parameters_ptr)
{
  SESSION_STATE *state_p = NULL;

  assert (session_parameters_ptr != NULL);
  if (*session_parameters_ptr)
    {
      sysprm_free_session_parameters (session_parameters_ptr);
    }
  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  *session_parameters_ptr = state_p->session_parameters;

  return NO_ERROR;
}

/*
 * session_set_session_parameters () - set session parameters to session state
 *
 * return		   : error code
 * thread_p (in)	   : worker thread
 * session_parameters (in) : array of session parameters
 */
int
session_set_session_parameters (THREAD_ENTRY * thread_p, SESSION_PARAM * session_parameters)
{
  SESSION_STATE *state_p = NULL;

  assert (session_parameters != NULL);
  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  state_p->session_parameters = session_parameters;

  return NO_ERROR;
}

/*
 * session_create_prepared_statement () - create a prepared statement and add
 *					  it to the prepared statements list
 * return : NO_ERROR or error code
 * thread_p (in)	: thread entry
 * name (in)		: the name of the statement
 * alias_print (in)	: the printed compiled statement
 * sha1 (in)		: sha1 hash for printed compiled statement
 * info (in)		: serialized prepared statement info
 * info_len (in)	: serialized buffer length
 *
 * Note: This function assumes that the memory for its arguments was
 * dynamically allocated and does not copy the values received. It's important
 * that the caller never frees this memory. If an error occurs, this function
 * will free the memory allocated for its arguments.
 */
int
session_create_prepared_statement (THREAD_ENTRY * thread_p, char *name, char *alias_print, SHA1Hash * sha1, char *info,
				   int info_len)
{
  SESSION_STATE *state_p = NULL;
  PREPARED_STATEMENT *stmt_p = NULL;
  workmem_session_heap_t *sheap = NULL;
  int err = NO_ERROR;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      err = ER_FAILED;
      goto error;
    }

#if defined (SERVER_MODE)
  sheap = session_ensure_workmem_heap (state_p, thread_p);
  if (sheap == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 4096);
      err = ER_FAILED;
      goto error;
    }
  stmt_p = (PREPARED_STATEMENT *) workmem_session_alloc (sheap, sizeof (PREPARED_STATEMENT));
#else
  stmt_p = (PREPARED_STATEMENT *) malloc (sizeof (PREPARED_STATEMENT));
#endif
  if (stmt_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (PREPARED_STATEMENT));
      err = ER_FAILED;
      goto error;
    }

#if defined (SERVER_MODE)
  stmt_p->name = NULL;
  stmt_p->alias_print = NULL;
  stmt_p->info = NULL;
  if (name != NULL)
    {
      size_t nlen = strlen (name) + 1;
      stmt_p->name = (char *) workmem_session_alloc (sheap, nlen);
      if (stmt_p->name == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, nlen);
	  err = ER_FAILED;
	  goto error;
	}
      memcpy (stmt_p->name, name, nlen);
    }
  if (alias_print != NULL)
    {
      size_t alen = strlen (alias_print) + 1;
      stmt_p->alias_print = (char *) workmem_session_alloc (sheap, alen);
      if (stmt_p->alias_print == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, alen);
	  err = ER_FAILED;
	  goto error;
	}
      memcpy (stmt_p->alias_print, alias_print, alen);
    }
  if (info != NULL && info_len > 0)
    {
      stmt_p->info = (char *) workmem_session_alloc (sheap, (size_t) info_len);
      if (stmt_p->info == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) info_len);
	  err = ER_FAILED;
	  goto error;
	}
      memcpy (stmt_p->info, info, (size_t) info_len);
    }
#else
  stmt_p->name = name;
  stmt_p->alias_print = alias_print;
  stmt_p->info = info;
#endif
  stmt_p->sha1 = *sha1;
  stmt_p->info_length = info_len;
  stmt_p->next = NULL;

#if defined (SESSION_DEBUG)
  er_log_debug (ARG_FILE_LINE, "create statement %s(%d)\n", name, state_p->id);
#endif /* SESSION_DEBUG */

  if (state_p->statements == NULL)
    {
      state_p->statements = stmt_p;
    }
  else
    {
      /* find and remove prepared statements with the same name */
      int cnt = 0;
      PREPARED_STATEMENT *current = NULL, *prev = NULL;

      current = state_p->statements;
      while (current != NULL)
	{
	  if (intl_identifier_casecmp (current->name, name) == 0)
	    {
	      /* we need to remove it */
	      if (prev == NULL)
		{
		  state_p->statements = current->next;
		}
	      else
		{
		  prev->next = current->next;
		}
	      current->next = NULL;
	      session_free_prepared_statement (current, sheap);
	      break;
	    }
	  cnt++;
	  prev = current;
	  current = current->next;
	}

      if (cnt >= MAX_PREPARED_STATEMENTS_COUNT)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SES_TOO_MANY_STATEMENTS, 0);
	  err = ER_FAILED;
	  goto error;
	}
      else if (state_p->statements == NULL)
	{
	  /* add the new statement at the beginning of the list */
	  state_p->statements = stmt_p;
	}
      else
	{
	  stmt_p->next = state_p->statements;
	  state_p->statements = stmt_p;
	}
    }

#if defined (SESSION_DEBUG)
  er_log_debug (ARG_FILE_LINE, "success %s(%d)\n", name, state_p->id);
#endif /* SESSION_DEBUG */

  return NO_ERROR;

error:
  if (stmt_p != NULL)
    {
#if defined (SERVER_MODE)
      session_free_prepared_statement (stmt_p, sheap);
      stmt_p = NULL;
#else
      free_and_init (stmt_p);
#endif
    }

  return err;
}

/*
 * session_get_prepared_statement () - get available information about a prepared statement
 * return:   NO_ERROR or error code
 * thread_p (in)	:
 * name (in)		: the name of the prepared statement
 * info (out)		: serialized prepared statement information
 * info_len (out)	: serialized buffer length
 * xasl_id (out)	: XASL ID for this statement
 *
 * Note: This function allocates memory for query, columns and parameters using db_private_alloc. This memory must be
 *	 freed by the caller by using db_private_free.
 */
int
session_get_prepared_statement (THREAD_ENTRY * thread_p, const char *name, char **info, int *info_len,
				xasl_cache_ent ** xasl_entry)
{
  SESSION_STATE *state_p = NULL;
  PREPARED_STATEMENT *stmt_p = NULL;
  int err = NO_ERROR;
  const char *alias_print;
  char *data = NULL;

  assert (xasl_entry != NULL);
  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }
  for (stmt_p = state_p->statements; stmt_p != NULL; stmt_p = stmt_p->next)
    {
      if (intl_identifier_casecmp (stmt_p->name, name) == 0)
	{
	  break;
	}
    }

  if (stmt_p == NULL)
    {
      /* prepared statement not found */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_PREPARED_NAME_NOT_FOUND, 1, name);
      return ER_FAILED;
    }

  /* alias_print */
  alias_print = stmt_p->alias_print;
  *info_len = stmt_p->info_length;

  if (stmt_p->info_length == 0)
    {
      *info = NULL;
    }
  else
    {
#if defined (SERVER_MODE)
      data = (char *) db_private_alloc (thread_p, stmt_p->info_length);
#else
      data = (char *) malloc (stmt_p->info_length);
#endif
      if (data == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) stmt_p->info_length);
	  return ER_FAILED;
	}
      memcpy (data, stmt_p->info, stmt_p->info_length);
      *info = data;
    }

  /* since the xasl id is not session specific, we can fetch it outside of the session critical section */
  if (alias_print == NULL)
    {
      /* if we don't have an alias print, we do not search for the XASL entry */
      *xasl_entry = NULL;
#if defined (SESSION_DEBUG)
      er_log_debug (ARG_FILE_LINE, "found null xasl_id for %s(%d)\n", name, state_p->id);
#endif /* SESSION_DEBUG */
      return NO_ERROR;
    }

  *xasl_entry = NULL;
  err = xcache_find_sha1 (thread_p, &stmt_p->sha1, XASL_CACHE_SEARCH_GENERIC, xasl_entry, NULL);
  if (err != NO_ERROR)
    {
      ASSERT_ERROR ();
      return err;
    }

  return NO_ERROR;
}

/*
 * session_delete_prepared_statement () - delete a prepared statement
 * return : error code or NO_ERROR
 * thread_p (in)  :
 * name (in)	  : name of the prepared statement
 */
int
session_delete_prepared_statement (THREAD_ENTRY * thread_p, const char *name)
{
  SESSION_STATE *state_p = NULL;
  PREPARED_STATEMENT *stmt_p = NULL, *prev = NULL;
  bool found = false;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

#if defined (SESSION_DEBUG)
  er_log_debug (ARG_FILE_LINE, "dropping %s from session_id %d\n", name, state_p->id);
#endif /* SESSION_DEBUG */

  for (stmt_p = state_p->statements, prev = NULL; stmt_p != NULL; prev = stmt_p, stmt_p = stmt_p->next)
    {
      if (intl_identifier_casecmp (stmt_p->name, name) == 0)
	{
	  if (prev == NULL)
	    {
	      state_p->statements = stmt_p->next;
	    }
	  else
	    {
	      prev->next = stmt_p->next;
	    }
	  stmt_p->next = NULL;
#if defined (SERVER_MODE)
	  session_free_prepared_statement (stmt_p, state_p->workmem_heap);
#else
	  session_free_prepared_statement (stmt_p, NULL);
#endif
	  found = true;
	  break;
	}
    }

  if (!found)
    {
      /* prepared statement not found */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_PREPARED_NAME_NOT_FOUND, 1, name);
      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * login_user () - login user
 * return	  : error code
 * thread_p	  : worker thread
 * username(in)	  : name of the user
 */
int
login_user (THREAD_ENTRY * thread_p, const char *username)
{
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  LOG_TDES *tdes = NULL;

  tdes = LOG_FIND_TDES (tran_index);
  if (tdes != NULL)
    {
      tdes->client.set_user (username);
    }

  return NO_ERROR;
}

/*
 * session_set_session_variables () - set session variables
 * return : error code
 * thread_p (in) : worker thread
 * values (in)	 : array of variables to set
 * count (in)	 : number of elements in array
 */
int
session_set_session_variables (THREAD_ENTRY * thread_p, DB_VALUE * values, const int count)
{
  SESSION_STATE *state_p = NULL;
  int i = 0;

  assert (count % 2 == 0);
  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  for (i = 0; i < count; i += 2)
    {
      if (session_add_variable (thread_p, state_p, &values[i], &values[i + 1]) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }

  return NO_ERROR;
}

/*
 * session_define_variable () - define a session variable
 * return : int
 * thread_p (in) : worker thread
 * name (in)	 : name of the variable
 * value (in)	 : variable value
 */
int
session_define_variable (THREAD_ENTRY * thread_p, DB_VALUE * name, DB_VALUE * value, DB_VALUE * result)
{
  SESSION_STATE *state_p = NULL;
  int err = NO_ERROR;

  assert (DB_VALUE_DOMAIN_TYPE (name) == DB_TYPE_CHAR);
  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  /* the result first: when it cannot be made, the variable keeps its value */
  err = pr_clone_value (value, result);
  if (err == NO_ERROR)
    {
      err = session_add_variable (thread_p, state_p, name, value);
    }
  if (err != NO_ERROR)
    {
      pr_clear_value (result);
      db_make_null (result);
    }

  return err;
}

/*
 * session_get_variable () - get the value of a variable
 * return : error code
 * thread_p (in)  : worker thread
 * name (in)	  : name of the variable
 * result (out)	  : variable value
 */
int
session_get_variable (THREAD_ENTRY * thread_p, const DB_VALUE * name, DB_VALUE * result)
{
  SESSION_STATE *state_p = NULL;
  const char *name_str;
  SESSION_VARIABLE *var;

  assert (DB_VALUE_DOMAIN_TYPE (name) == DB_TYPE_CHAR);

  name_str = db_get_string (name);
  assert (name_str != NULL);
  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  var = state_p->session_variables;
  while (var != NULL)
    {
      assert (var->name != NULL);

      if (intl_identifier_casecmp (var->name, name_str) == 0)
	{
	  if (pr_clone_value (var->value, result) != NO_ERROR)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  break;
	}
      var = var->next;
    }

  if (var == NULL && intl_identifier_casecmp (name_str, SESSION_CAS_RESTORE_VARIABLE) == 0)
    {
      /* The CAS reads this variable each time a client reconnects to its session, and it is not there while the
       * client has changed nothing: give a NULL value, which the CAS reads as nothing kept, instead of an error that
       * would be logged for each reconnection. SQL cannot read it (see SESSION_CAS_RESTORE_VARIABLE). */
      db_make_null (result);
      return NO_ERROR;
    }

  if (var == NULL)
    {
      /* we didn't find it, set error and exit */
      char *var_name = NULL;
      size_t name_len = strlen (name_str);

      var_name = (char *) db_private_alloc (thread_p, name_len + 1);
      if (var_name != NULL)
	{
	  memcpy (var_name, name_str, name_len);
	  var_name[name_len] = 0;
	}
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SES_VARIABLE_NOT_FOUND, 1, var_name);

      if (var_name != NULL)
	{
	  db_private_free_and_init (thread_p, var_name);
	}

      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * session_get_session_variable_no_copy () - get the value of a session
 *					     variable
 * return : int
 * thread_p (in) : worker thread
 * name (in)	 : name of the variable
 * value (in/out): variable value
 * Note: This function gets a reference to a session variable from the session
 * state object. Because it gets the actual pointer, it is not thread safe
 * and it should only be called in the stand alone mode
 */
int
session_get_variable_no_copy (THREAD_ENTRY * thread_p, const DB_VALUE * name, DB_VALUE ** result)
{
  SESSION_ID id;
  SESSION_STATE *state_p = NULL;
  size_t name_len;
  const char *name_str;
  SESSION_VARIABLE *var;

#if defined (SERVER_MODE)
  /* do not call this function in a multi-threaded context */
  assert (false);
  return ER_FAILED;
#endif

  assert (name != NULL);
  assert (DB_VALUE_DOMAIN_TYPE (name) == DB_TYPE_CHAR);
  assert (result != NULL);

  name_str = db_get_string (name);
  name_len = (name_str != NULL) ? strlen (name_str) : 0;

  if (session_get_session_id (thread_p, &id) != NO_ERROR)
    {
      return ER_FAILED;
    }

  state_p = sessions.states_hashmap.find (thread_p, id);
  if (state_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SES_SESSION_EXPIRED, 0);
      return ER_FAILED;
    }

  var = state_p->session_variables;
  while (var != NULL)
    {
      assert (var->name != NULL);

      if (name_len != strlen (var->name))
	{
	  var = var->next;
	  continue;
	}
      if (strncasecmp (var->name, name_str, name_len) == 0)
	{
	  *result = var->value;
	  break;
	}
      var = var->next;
    }

  if (var == NULL)
    {
      /* we didn't find it, set error and exit */
      char *var_name = NULL;

      var_name = (char *) db_private_alloc (thread_p, name_len + 1);
      if (var_name != NULL)
	{
	  memcpy (var_name, name_str, name_len);
	  var_name[name_len] = 0;
	}

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SES_VARIABLE_NOT_FOUND, 1, var_name);

      if (var_name != NULL)
	{
	  db_private_free_and_init (thread_p, var_name);
	}

      pthread_mutex_unlock (&state_p->mutex);
      return ER_FAILED;
    }

  /* done with the entry */
  pthread_mutex_unlock (&state_p->mutex);

  return NO_ERROR;
}

/*
 * session_drop_session_variables () - drop session variables
 * return : error code
 * thread_p (in) : worker thread
 * values (in)	 : array of variables to drop
 * count (in)	 : number of elements in array
 */
int
session_drop_session_variables (THREAD_ENTRY * thread_p, DB_VALUE * values, const int count)
{
  SESSION_STATE *state_p = NULL;
  int i = 0;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  for (i = 0; i < count; i++)
    {
      if (session_drop_variable (state_p, &values[i]) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }

  return NO_ERROR;
}

/*
 * session_get_exec_stats_and_clear () - get execution statistics
 * return : error code
 * thread_p (in)  : worker thread
 * name (in)      : name of the stats
 * result (out)   : stats value
 */
int
session_get_exec_stats_and_clear (THREAD_ENTRY * thread_p, const DB_VALUE * name, DB_VALUE * result)
{
  const char *name_str;
  UINT64 stat_val;

  assert (DB_VALUE_DOMAIN_TYPE (name) == DB_TYPE_CHAR);

  name_str = db_get_string (name);

  stat_val = perfmon_get_stats_and_clear (thread_p, name_str);
  db_make_bigint (result, stat_val);

  return NO_ERROR;
}

/*
 * session_states_dump () - dump the session states information
 *   return: void
 *   thread_p (in) : the thread executing this function
 */
void
session_states_dump (THREAD_ENTRY * thread_p)
{
  session_hashmap_iterator it = { thread_p, sessions.states_hashmap };
  SESSION_STATE *state;
  size_t session_count = sessions.states_hashmap.get_element_count ();
  fprintf (stdout, "\nSESSION COUNT = %zu\n", session_count);

  for (state = it.iterate (); state != NULL; state = it.iterate ())
    {
      session_dump_session (state);
    }

  fflush (stdout);
}

/*
 * session_dump_session () - dump a session state
 *   return  : NO_ERROR
 *   key(in) : the key from the MHT_TABLE for this session
 *   data(in): session state data
 *   args(in): not used
 */
static int
session_dump_session (SESSION_STATE * session)
{
  SESSION_VARIABLE *vcurent, *vnext;
  PREPARED_STATEMENT *pcurent, *pnext;
  DB_VALUE v;

  fprintf (stdout, "SESSION ID = %d\n", session->id);

  db_value_coerce (&session->last_insert_id, &v, db_type_to_db_domain (DB_TYPE_VARCHAR));
  fprintf (stdout, "\tLAST_INSERT_ID = %s\n", db_get_string (&v));
  db_value_clear (&v);

  fprintf (stdout, "\tROW_COUNT = %d\n", session->row_count);

  fprintf (stdout, "\tAUTO_COMMIT = %d\n", session->auto_commit);

  fprintf (stdout, "\tSESSION VARIABLES\n");
  vcurent = session->session_variables;
  while (vcurent != NULL)
    {
      vnext = vcurent->next;
      session_dump_variable (vcurent);
      vcurent = vnext;
    }

  fprintf (stdout, "\tPREPRARE STATEMENTS\n");
  pcurent = session->statements;
  while (pcurent != NULL)
    {
      pnext = pcurent->next;
      session_dump_prepared_statement (pcurent);
      pcurent = pnext;
    }

  fprintf (stdout, "\n");
  return NO_ERROR;
}

/*
 * session_dump_variable () - dump a session variable
 * return : void
 * var (in) : session variable
 */
static void
session_dump_variable (SESSION_VARIABLE * var)
{
  DB_VALUE v;

  if (var == NULL)
    {
      return;
    }

  if (var->name != NULL)
    {
      fprintf (stdout, "\t\t%s = ", var->name);
    }

  if (var->value != NULL)
    {
      db_value_coerce (var->value, &v, db_type_to_db_domain (DB_TYPE_VARCHAR));
      fprintf (stdout, "%s\n", db_get_string (&v));
      db_value_clear (&v);
    }
}

/*
 * session_dump_prepared_statement () - dump a prepared statement
 * return : void
 * stmt_p (in) : prepared statement object
 */
static void
session_dump_prepared_statement (PREPARED_STATEMENT * stmt_p)
{
  if (stmt_p == NULL)
    {
      return;
    }

  if (stmt_p->name != NULL)
    {
      fprintf (stdout, "\t\t%s = ", stmt_p->name);
    }

  if (stmt_p->alias_print != NULL)
    {
      fprintf (stdout, "%s\n", stmt_p->alias_print);
      fprintf (stdout, "sha1 = %08x | %08x | %08x | %08x | %08x\n", SHA1_AS_ARGS (&stmt_p->sha1));
    }
}

/*
 * qentry_to_sentry () - create a session query entry from a query manager
 *			 entry
 * return : session query entry or NULL
 * qentry_p (in) : query manager query entry
 */
static SESSION_QUERY_ENTRY *
qentry_to_sentry (THREAD_ENTRY * thread_p, SESSION_STATE * state_p, QMGR_QUERY_ENTRY * qentry_p)
{
  SESSION_QUERY_ENTRY *sqentry_p = NULL;
  assert (qentry_p != NULL);
#if defined (SERVER_MODE)
  workmem_session_heap_t *sheap = session_ensure_workmem_heap (state_p, thread_p);
  if (sheap == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 4096);
      return NULL;
    }
  sqentry_p = (SESSION_QUERY_ENTRY *) workmem_session_alloc (sheap, sizeof (SESSION_QUERY_ENTRY));
#else
  (void) thread_p;
  (void) state_p;
  sqentry_p = (SESSION_QUERY_ENTRY *) malloc (sizeof (SESSION_QUERY_ENTRY));
#endif
  if (sqentry_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (SESSION_QUERY_ENTRY));
      return NULL;
    }
  sqentry_p->query_id = qentry_p->query_id;
  sqentry_p->list_id = qentry_p->list_id;
  sqentry_p->temp_file = qentry_p->temp_vfid;

  qentry_p->list_id = NULL;
  qentry_p->temp_vfid = NULL;

  sqentry_p->num_tmp = qentry_p->num_tmp;
  sqentry_p->total_count = qentry_p->total_count;
  sqentry_p->query_flag = qentry_p->query_flag;

  sqentry_p->next = NULL;

  return sqentry_p;
}

/*
 * session_preserve_temporary_files () - remove list files used by qentry_p
 *					 from the file manager so that it
 *					 doesn't delete them at transaction
 *					 end
 * return : error code or NO_ERROR
 * thread_p (in) :
 * qentry_p (in) :  query entry
 */
static int
session_preserve_temporary_files (THREAD_ENTRY * thread_p, SESSION_QUERY_ENTRY * qentry_p)
{
  QMGR_TEMP_FILE *tfile_vfid_p = NULL, *temp = NULL;

  if (qentry_p == NULL)
    {
      assert (false);
      return NO_ERROR;
    }
  if (qentry_p->list_id == NULL)
    {
      return NO_ERROR;
    }
  if (qentry_p->temp_file)
    {
      tfile_vfid_p = qentry_p->temp_file;
      tfile_vfid_p->prev->next = NULL;
      while (tfile_vfid_p)
	{
	  if (!VFID_ISNULL (&tfile_vfid_p->temp_vfid))
	    {
	      if (!tfile_vfid_p->preserved)
		{
		  file_temp_preserve (thread_p, &tfile_vfid_p->temp_vfid);
		  tfile_vfid_p->preserved = true;
		}
	    }
	  temp = tfile_vfid_p;
	  tfile_vfid_p = tfile_vfid_p->next;
	}
    }
  return NO_ERROR;
}

/*
 * sentry_to_qentry () - create a query manager entry from a session query
 *			 entry
 * return : void
 * sentry_p (in)     : session query entry
 * qentry_p (in/out) : query manager query entry
 */
static void
sentry_to_qentry (const SESSION_QUERY_ENTRY * sentry_p, QMGR_QUERY_ENTRY * qentry_p)
{
  qentry_p->query_id = sentry_p->query_id;
  qentry_p->list_id = sentry_p->list_id;
  qentry_p->temp_vfid = sentry_p->temp_file;

  qentry_p->list_ent = NULL;
  qentry_p->num_tmp = sentry_p->num_tmp;
  qentry_p->total_count = sentry_p->total_count;
  qentry_p->query_status = QUERY_COMPLETED;
  qentry_p->query_flag = sentry_p->query_flag;
  XASL_ID_SET_NULL (&qentry_p->xasl_id);
  qentry_p->xasl_ent = NULL;
  qentry_p->er_msg = NULL;
  qentry_p->is_holdable = true;
}

/*
 * session_store_query_entry_info () - create a query entry
 * return : void
 * thread_p (in) :
 * qentry_p (in) : query entry
 */
void
session_store_query_entry_info (THREAD_ENTRY * thread_p, QMGR_QUERY_ENTRY * qentry_p)
{
  SESSION_STATE *state_p = NULL;
  SESSION_QUERY_ENTRY *sqentry_p = NULL, *current = NULL;

  assert (qentry_p != NULL);

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return;
    }

  /* iterate over queries so we don't add the same query twice */
  current = state_p->queries;
  while (current != NULL)
    {
      if (current->query_id == qentry_p->query_id)
	{
	  /* we don't need to add it again, just set list_id to null so that the query manager does not drop it */
	  qentry_p->list_id = NULL;
	  qentry_p->temp_vfid = NULL;
	  return;
	}
      current = current->next;
    }

  /* We didn't find it. Create an entry and add it to the list */
  sqentry_p = qentry_to_sentry (thread_p, state_p, qentry_p);
  if (sqentry_p == NULL)
    {
      return;
    }

  session_preserve_temporary_files (thread_p, sqentry_p);

  if (state_p->queries == NULL)
    {
      state_p->queries = sqentry_p;
    }
  else
    {
      sqentry_p->next = state_p->queries;
      state_p->queries = sqentry_p;
    }

  sessions.num_holdable_cursors++;
}

/*
 * session_free_sentry_data () - close list files associated with a query
 *				 entry
 * return : void
 * thread_p (in) :
 * sentry_p (in) :
 */
static void
session_free_sentry_data (THREAD_ENTRY * thread_p, SESSION_QUERY_ENTRY * sentry_p)
{
  if (sentry_p == NULL)
    {
      return;
    }

  if (sentry_p->list_id != NULL)
    {
      qfile_close_list (thread_p, sentry_p->list_id);
      qfile_free_list_id (sentry_p->list_id);
    }

  if (sentry_p->temp_file != NULL)
    {
      qmgr_free_temp_file_list (thread_p, sentry_p->temp_file, sentry_p->query_id, false);
    }

  sessions.num_holdable_cursors--;
}

/*
 * session_load_query_entry_info () - search for a query entry
 * return : error code or NO_ERROR
 * thread_p (in) :
 * qentry_p (in/out) : query entry
 */
int
session_load_query_entry_info (THREAD_ENTRY * thread_p, QMGR_QUERY_ENTRY * qentry_p)
{
  SESSION_STATE *state_p = NULL;
  SESSION_QUERY_ENTRY *sentry_p = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  sentry_p = state_p->queries;
  while (sentry_p != NULL)
    {
      if (sentry_p->query_id == qentry_p->query_id)
	{
	  sentry_to_qentry (sentry_p, qentry_p);
	  return NO_ERROR;
	}
      sentry_p = sentry_p->next;
    }
  return ER_FAILED;
}

/*
 * session_remove_query_entry_all () - remove all query entries from the session
 * thread_p (in) : active thread
 */
void
session_remove_query_entry_all (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *state_p = NULL;
  SESSION_QUERY_ENTRY *sentry_p = NULL, *prev = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return;
    }

  sentry_p = state_p->queries;
  while (sentry_p != NULL)
    {
      session_free_sentry_data (thread_p, sentry_p);
      prev = sentry_p;
      sentry_p = sentry_p->next;

#if defined (SERVER_MODE)
      workmem_session_free (state_p->workmem_heap, prev);
      prev = NULL;
#else
      free_and_init (prev);
#endif
    }
  state_p->queries = NULL;
}

/*
 * session_remove_query_entry_info () - remove a query entry from the holdable queries list
 * return : error code or NO_ERROR
 * thread_p (in) : active thread
 * query_id (in) : query id
 */
int
session_remove_query_entry_info (THREAD_ENTRY * thread_p, const QUERY_ID query_id)
{
  SESSION_STATE *state_p = NULL;
  SESSION_QUERY_ENTRY *sentry_p = NULL, *prev = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  sentry_p = state_p->queries;
  while (sentry_p != NULL)
    {
      if (sentry_p->query_id == query_id)
	{
	  /* remove sentry_p from the queries list */
	  if (prev == NULL)
	    {
	      state_p->queries = sentry_p->next;
	    }
	  else
	    {
	      prev->next = sentry_p->next;
	    }
	  session_free_sentry_data (thread_p, sentry_p);

#if defined (SERVER_MODE)
	  workmem_session_free (state_p->workmem_heap, sentry_p);
	  sentry_p = NULL;
#else
	  free_and_init (sentry_p);
#endif
	  break;
	}
      prev = sentry_p;
      sentry_p = sentry_p->next;
    }

  return NO_ERROR;
}

/*
 * session_clear_query_entry_info () - remove a query entry from the holdable queries list but do not close the
 *				       associated list files
 * return : error code or NO_ERROR
 * thread_p (in) : active thread
 * query_id (in) : query id
 */
int
session_clear_query_entry_info (THREAD_ENTRY * thread_p, const QUERY_ID query_id)
{
  SESSION_STATE *state_p = NULL;
  SESSION_QUERY_ENTRY *sentry_p = NULL, *prev = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  sentry_p = state_p->queries;
  while (sentry_p != NULL)
    {
      if (sentry_p->query_id == query_id)
	{
	  /* remove sentry_p from the queries list */
	  if (prev == NULL)
	    {
	      state_p->queries = sentry_p->next;
	    }
	  else
	    {
	      prev->next = sentry_p->next;
	    }

#if defined (SERVER_MODE)
	  workmem_session_free (state_p->workmem_heap, sentry_p);
	  sentry_p = NULL;
#else
	  free_and_init (sentry_p);
#endif
	  sessions.num_holdable_cursors--;

	  break;
	}
      prev = sentry_p;
      sentry_p = sentry_p->next;
    }

  return NO_ERROR;
}

/*
 * session_is_queryid_idle () - search for a idle query entry among the holable results
 * return : true if the given query_id is idle, false otherwise
 * thread_p (in) :
 * query_id (in) : query id
 * max_query_id_uses (out): max query id among the active ones. caller may use it as a hint
 */
bool
session_is_queryid_idle (THREAD_ENTRY * thread_p, const QUERY_ID query_id, QUERY_ID * max_query_id_uses)
{
  SESSION_STATE *state_p = NULL;
  SESSION_QUERY_ENTRY *sentry_p = NULL;

  *max_query_id_uses = 0;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return true;
    }

  for (sentry_p = state_p->queries; sentry_p != NULL; sentry_p = sentry_p->next)
    {
      if (*max_query_id_uses < sentry_p->query_id)
	{
	  *max_query_id_uses = sentry_p->query_id;
	}

      if (sentry_p->query_id == query_id)
	{
	  return false;
	}
    }

  return true;
}

/*
 * session_set_conn_entry_data () - set references to session state objects
 *				    into the connection entry associated
 *				    with this thread
 * return : void
 * thread_p (in) : current thread
 * session_p (in) : session state object
 */
static void
session_set_conn_entry_data (THREAD_ENTRY * thread_p, SESSION_STATE * session_p)
{
#if defined(SERVER_MODE)
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
      if (thread_p == NULL)
	{
	  return;
	}
    }

  if (thread_p->conn_entry != NULL)
    {
      /* If we have a connection entry associated with this thread, setup session data for this conn_entry */
      thread_p->conn_entry->session_p = session_p;
      thread_p->conn_entry->session_id = session_p->id;
    }
  thread_p->private_lru_index = session_p->private_lru_index;
  pgbuf_thread_variables_init (thread_p);
#endif
}

/*
 * session_get_session_parameter () - get a reference to a system parameter
 * return : session parameter object
 * thread_p (in) : thread entry
 * id (in) : parameter id
 */
SESSION_PARAM *
session_get_session_parameter (THREAD_ENTRY * thread_p, PARAM_ID id)
{
#if defined (SERVER_MODE)
  /* Read without session_get_session_state(): prm_get_value() falls back to globals when NULL without clearing
   * ER_SES_SESSION_EXPIRED, so setting an error here floods the error log on sessionless connections. */
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  SESSION_STATE *session_p = (thread_p != NULL
			      && thread_p->conn_entry != NULL) ? thread_p->conn_entry->session_p : NULL;
#else
  SESSION_STATE *session_p = session_get_session_state (thread_p);
#endif
  if (session_p == NULL)
    {
      return NULL;
    }

  assert (id <= PRM_LAST_ID);

#ifndef NDEBUG
  int i, count;

  count = sysprm_get_session_parameters_count ();
  for (i = 0; i < count; i++)
    {
      if (session_p->session_parameters[i].prm_id == id)
	{
	  assert (prm_Def_session_idx[id] == i);
	  break;
	}
    }
  if (i >= count)
    {
      assert (prm_Def_session_idx[id] == -1);
    }
#endif

  return ((prm_Def_session_idx[id] < 0) ? NULL : &session_p->session_parameters[prm_Def_session_idx[id]]);
}

/*
 * session_get_session_state () - get the session state object
 * return : session state object or NULL in case of error
 * thread_p (in) : thread for which to get the session
 */
static SESSION_STATE *
session_get_session_state (THREAD_ENTRY * thread_p)
{
#if defined(SERVER_MODE)
  /* The session state object cached in the conn_entry object associated with every server request. Instead of
   * accessing the session states hash through a critical section, we can just return the hashed value. */
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  if (thread_p != NULL && thread_p->conn_entry != NULL && thread_p->conn_entry->session_p != NULL)
    {
      return thread_p->conn_entry->session_p;
    }
  else
    {
      /* any request for this object should find it cached in the connection entry */
      if (thread_p->type == TT_WORKER)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SES_SESSION_EXPIRED, 0);
	}
      return NULL;
    }
#else
  SESSION_ID id;
  int error = NO_ERROR;
  SESSION_STATE *state_p = NULL;

  error = session_get_session_id (thread_p, &id);
  if (error != NO_ERROR)
    {
      return NULL;
    }

  state_p = sessions.states_hashmap.find (thread_p, id);
  if (state_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SES_SESSION_EXPIRED, 0);
      return NULL;
    }

  /* not in server mode so no need for mutex or HP */
  pthread_mutex_unlock (&state_p->mutex);

  return state_p;
#endif
}

/*
 * session_get_trace_stats () - return query trace result
 *   return  : query trace
 *   result(out) :
 */
int
session_get_trace_stats (THREAD_ENTRY * thread_p, DB_VALUE * result)
{
  SESSION_STATE *state_p = NULL;
  char *trace_str = NULL;
  size_t sizeloc;
  FILE *fp;
  trace_json_t *plan, *xasl, *stats;
  DB_VALUE temp_result;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  if (state_p->plan_string == NULL && state_p->plan_detail == NULL && state_p->trace_stats == NULL)
    {
      db_make_null (result);
      return NO_ERROR;
    }

  if (state_p->trace_format == QUERY_TRACE_TEXT)
    {
      fp = port_open_memstream (&trace_str, &sizeloc);
      if (fp)
	{
	  if (state_p->plan_string != NULL)
	    {
	      fprintf (fp, "\nQuery Plan:\n%s", state_p->plan_string);
	    }

	  if (state_p->plan_detail != NULL)
	    {
	      /* what the server's execution decided of the plan: after the client's plan, under the same title */
	      if (state_p->plan_string == NULL)
		{
		  fprintf (fp, "\nQuery Plan:\n");
		}
	      fprintf (fp, "\n  expression programs:\n%s", state_p->plan_detail);
	    }

	  if (state_p->trace_stats != NULL)
	    {
	      fprintf (fp, "\nTrace Statistics:\n%s", state_p->trace_stats);
	    }

	  port_close_memstream (fp, &trace_str, &sizeloc);
	}
    }
  else if (state_p->trace_format == QUERY_TRACE_JSON)
    {
      stats = trace_json_object ();

      if (state_p->plan_string != NULL)
	{
	  plan = trace_json_loads (state_p->plan_string);
	  if (plan != NULL)
	    {
	      trace_json_object_set_new (stats, "Query Plan", plan);
	    }
	}

      if (state_p->plan_detail != NULL)
	{
	  /* the text block's lines, indent kept: the listing is a tree of lines, not of objects */
	  trace_json_t *lines = trace_json_array ();
	  const char *line = state_p->plan_detail, *nl;

	  while (*line != '\0')
	    {
	      /* the text's indent under the plan section's title (qexec_set_xasl_trace_to_session ()) is not the tree's */
	      line += (strncmp (line, "    ", 4) == 0) ? 4 : 0;
	      nl = strchr (line, '\n');
	      if (nl == NULL)
		{
		  trace_json_array_append_new (lines, trace_json_string (line));
		  break;
		}
	      {
#if defined (SERVER_MODE)
		size_t one_len = (size_t) (nl - line);
		char *one = (char *) db_private_alloc (thread_p, one_len + 1);

		if (one == NULL)
		  {
		    break;	/* statistics only: the rest of the lines are left out */
		  }
		memcpy (one, line, one_len);
		one[one_len] = '\0';
		trace_json_array_append_new (lines, trace_json_string (one));
		db_private_free_and_init (thread_p, one);
#else
		char *one = strndup (line, nl - line);

		if (one == NULL)
		  {
		    break;	/* statistics only: the rest of the lines are left out */
		  }
		trace_json_array_append_new (lines, trace_json_string (one));
		free_and_init (one);
#endif
	      }
	      line = nl + 1;
	    }
	  trace_json_object_set_new (stats, "Expression Programs", lines);
	}

      if (state_p->trace_stats != NULL)
	{
	  xasl = trace_json_loads (state_p->trace_stats);
	  if (xasl != NULL)
	    {
	      trace_json_object_set_new (stats, "Trace Statistics", xasl);
	    }
	}

      trace_str = trace_json_dumps (stats);

      trace_json_decref (stats);
    }

  if (trace_str != NULL)
    {
      db_make_string (&temp_result, trace_str);
      cubmem::no_refusal scope (strlen (trace_str) + 1);
      pr_clone_value (&temp_result, result);
      if (state_p->trace_format == QUERY_TRACE_JSON)
	{
	  trace_json_free_string (trace_str);
	  trace_str = NULL;
	}
      else
	{
	  port_free_memstream (trace_str);
	  trace_str = NULL;
	}
    }
  else
    {
      db_make_null (result);
    }

  thread_set_clear_trace (thread_p, true);

  return NO_ERROR;
}

/*
 * session_set_trace_stats () - save query trace result to session
 *   return  :
 *   stats(in) :
 *   format(in) :
 */
int
session_set_trace_stats (THREAD_ENTRY * thread_p, char *stats, int format)
{
  SESSION_STATE *state_p = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  if (state_p->trace_stats != NULL)
    {
      if (state_p->trace_format == QUERY_TRACE_JSON)
	{
	  trace_json_free_string (state_p->trace_stats);
	  state_p->trace_stats = NULL;
	}
      else
	{
	  port_free_memstream (state_p->trace_stats);
	  state_p->trace_stats = NULL;
	}
    }

  state_p->trace_stats = stats;
  state_p->trace_format = format;

  return NO_ERROR;
}

/*
 * session_set_trace_plan_detail () - save the server's part of the trace's plan section to session
 *   return  : NO_ERROR or ER_FAILED (no session; the block is freed)
 *   plan_detail(in) : the block (the session owns it from here), or NULL: the statement has none
 *
 * Called for every traced statement before its statistics (qexec_set_xasl_trace_to_session ()), so that a statement
 * without the block does not show the one of the statement before it.
 */
int
session_set_trace_plan_detail (THREAD_ENTRY * thread_p, char *plan_detail)
{
  SESSION_STATE *state_p = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      if (plan_detail != NULL)
	{
	  port_free_memstream (plan_detail);
	  plan_detail = NULL;
	}
      return ER_FAILED;
    }

  if (state_p->plan_detail != NULL)
    {
      port_free_memstream (state_p->plan_detail);
      state_p->plan_detail = NULL;
    }
  state_p->plan_detail = plan_detail;

  return NO_ERROR;
}

/*
 * session_clear_trace_stats () - clear query trace result from session
 *   return  :
 *   stats(in) :
 *   format(in) :
 */
int
session_clear_trace_stats (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *state_p = NULL;

  assert (thread_need_clear_trace (thread_p) == true);

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  if (state_p->plan_string != NULL)
    {
#if defined (SERVER_MODE)
      workmem_session_free (state_p->workmem_heap, state_p->plan_string);
      state_p->plan_string = NULL;
#else
      free_and_init (state_p->plan_string);
#endif
    }

  if (state_p->plan_detail != NULL)
    {
      port_free_memstream (state_p->plan_detail);
      state_p->plan_detail = NULL;
    }

  if (state_p->trace_stats != NULL)
    {
      if (state_p->trace_format == QUERY_TRACE_JSON)
	{
	  trace_json_free_string (state_p->trace_stats);
	  state_p->trace_stats = NULL;
	}
      else
	{
	  port_free_memstream (state_p->trace_stats);
	  state_p->trace_stats = NULL;
	}
    }

  thread_set_clear_trace (thread_p, false);

  return NO_ERROR;
}

/*
 * session_get_session_tz_region () - get a reference to the session timezone
 *	                              region
 * return : reference to session TZ_REGION object
 * thread_p (in) : thread entry
 */
TZ_REGION *
session_get_session_tz_region (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *session_p = NULL;

  session_p = session_get_session_state (thread_p);
  if (session_p == NULL)
    {
      return NULL;
    }

  return &session_p->session_tz_region;
}


#if !defined (NDEBUG) && defined (SERVER_MODE)
/*
 * session_state_verify_ref_count () -
 *   return  :
 *
 */
static int
session_state_verify_ref_count (THREAD_ENTRY * thread_p, SESSION_STATE * session_p)
{
  int ref_count = 0, r;
  CSS_CONN_ENTRY *conn;

  if (session_p == NULL)
    {
      assert (0);
      return ER_FAILED;
    }

  if (css_Active_conn_anchor == NULL)
    {
      assert (0);
      return ER_FAILED;
    }

  START_SHARED_ACCESS_ACTIVE_CONN_ANCHOR (r);

  for (conn = css_Active_conn_anchor; conn != NULL; conn = conn->next)
    {
      if (session_p->id == conn->session_id)
	{
	  ref_count++;
	}
    }

  if (ref_count != session_p->ref_count)
    {
      END_SHARED_ACCESS_ACTIVE_CONN_ANCHOR (r);
      assert (0);
      return ER_FAILED;
    }

  END_SHARED_ACCESS_ACTIVE_CONN_ANCHOR (r);

  return NO_ERROR;
}
#endif

/*
 * session_state_increase_ref_count () -
 *   return  :
 *
 */
#if defined (SERVER_MODE)

int
session_set_pl_session_parameter (THREAD_ENTRY * thread_p, PARAM_ID id)
{
  SESSION_STATE *state_p = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  if (state_p->pl_session_p != NULL)
    {
      state_p->pl_session_p->mark_session_param_changed (id);
    }

  return NO_ERROR;
}

int
session_state_increase_ref_count (THREAD_ENTRY * thread_p, SESSION_STATE * state_p)
{
  if (state_p == NULL)
    {
      assert (0);
      return ER_FAILED;
    }

  ATOMIC_INC_32 (&state_p->ref_count, 1);

  if (state_p->ref_count <= 0)
    {
      assert (state_p->ref_count > 0);
      ATOMIC_TAS_32 (&state_p->ref_count, 1);
    }

  return NO_ERROR;
}

/*
 * session_state_decrease_ref_count () -
 *   return  :
 *
 */
int
session_state_decrease_ref_count (THREAD_ENTRY * thread_p, SESSION_STATE * state_p)
{
  if (state_p == NULL)
    {
      assert (0);
      return ER_FAILED;
    }

  /* Pin account across decrement so concurrent session_state_uninit cannot free it before tran_tag clears. */
  workmem_query_account_t *acc = __atomic_load_n (&state_p->workmem_account, __ATOMIC_ACQUIRE);
  uint32_t prev_tran_tag = 0U;
  if (acc != NULL)
    {
      workmem_account_ref (acc);
      prev_tran_tag = workmem_session_account_get_tran_tag (acc);
    }

  int new_ref = ATOMIC_INC_32 (&state_p->ref_count, -1);

  if (new_ref <= 0)
    {
      if (new_ref < 0)
	{
	  assert (new_ref >= 0);
	  ATOMIC_TAS_32 (&state_p->ref_count, 0);
	}
      if (acc != NULL && ATOMIC_INC_32 (&state_p->ref_count, 0) == 0)
	{
	  workmem_session_account_clear_tran_if (acc, prev_tran_tag);
	}
    }

  if (acc != NULL)
    {
      workmem_account_unref (acc);
    }

  /* a connection leaves the session, also when it is cut off (CAS killed or crashed) without ending or keeping the
   * session; session_state_timeout runs from here, not from when the connection attached */
  state_p->active_time = time (NULL);

  return NO_ERROR;
}
#endif

/*
 * session_get_number_of_holdable_cursors () - return the number of holdable cursors
 *
 * return : the number of holdable cursors
 *
 */
int
session_get_number_of_holdable_cursors (void)
{
  return sessions.num_holdable_cursors;
}

/*
 * session_get_private_lru_idx () - returns the LRU index of this session
 *
 *
 * return : LRU index
 * session_p (in) : session
 *
 */
int
session_get_private_lru_idx (const void *session_p)
{
  return ((SESSION_STATE *) session_p)->private_lru_index;
}

/*
 * session_set_tran_auto_commit () - set transaction auto commit state
 *
 *   return  : NO_ERROR or error code
 *   thread_p(in)     : thread
 *   auto_commit(in)  : auto commit
 */
int
session_set_tran_auto_commit (THREAD_ENTRY * thread_p, bool auto_commit)
{
  SESSION_STATE *state_p = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  state_p->auto_commit = auto_commit;

  return NO_ERROR;
}

int
session_set_load_session (THREAD_ENTRY * thread_p, load_session * load_session_p)
{
  SESSION_STATE *state_p = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  state_p->load_session_p = load_session_p;

  return NO_ERROR;
}

int
session_get_load_session (THREAD_ENTRY * thread_p, REFPTR (load_session, load_session_ref_ptr))
{
  SESSION_STATE *state_p = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  /* The session state can outlive its load session: connection teardown (see
   * session_destroy_attached_sessions) frees the load session while the state is still
   * reachable. Report an error here so sloaddb_* handlers take the error path
   * instead of dereferencing a NULL load session. */
  if (state_p->load_session_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_INVALID_STATE, 0);
      return ER_LDR_INVALID_STATE;
    }

  load_session_ref_ptr = state_p->load_session_p;

  return NO_ERROR;
}

/* session_destroy_attached_sessions () at the end of the session itself, when every connection's share goes */
static const int SESSION_STREAM_ALL_CLIENTS = -1;
/* session_take_stream_session () for a stream of any transaction; no transaction has this index */
static const int SESSION_STREAM_ANY_TRAN = -2;

/*
 * session_stream_client_id () - The connection a stream session or a handle belongs to
 *
 * A reconnecting client can attach to its session before the server has processed the old connection's close
 * (CBRD-27389), so what a connection opened is that connection's. A client_id is not handed out again while its
 * connection entry lives, unlike a transaction index. A standalone process is one client, 0.
 */
int
session_stream_client_id (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }

  return (thread_p != NULL && thread_p->conn_entry != NULL) ? thread_p->conn_entry->client_id : 0;
#else /* SERVER_MODE */
  return 0;
#endif /* !SERVER_MODE */
}

/* the caller holds stream_mutex; a session that an earlier transaction of the index left is not the caller's */
static bool
session_stream_slot_is_callers (SESSION_STATE * state_p, THREAD_ENTRY * thread_p)
{
  return (state_p->stream_session_client_id == session_stream_client_id (thread_p)
	  && state_p->stream_session_trid == logtb_find_current_tranid (thread_p));
}

/* the caller holds stream_mutex */
static bool
session_stream_slot_matches (SESSION_STATE * state_p, int client_id, int tran_index)
{
  return ((client_id == SESSION_STREAM_ALL_CLIENTS || state_p->stream_session_client_id == client_id)
	  && (tran_index == SESSION_STREAM_ANY_TRAN || state_p->stream_session_tran_index == tran_index));
}

static const int SESSION_STREAM_WAIT_SLICE_MSEC = 10;

/* A deadlock victim waits in lock_suspend () for every other worker of its transaction, so none may wait for it. */
static bool
session_stream_holder_is_victim (THREAD_ENTRY * holder, int tran_index)
{
  LOG_TDES *tdes = LOG_FIND_TDES (tran_index);

  return tdes != NULL && tdes->tran_abort_reason == TRAN_ABORT_DUE_DEADLOCK && lock_is_deadlock_victim (holder);
}


/*
 * session_take_stream_session () - Empty the slot if client_id owns it
 *   return: what the slot held for client_id, or NULL
 *   client_id(in): the owner, or SESSION_STREAM_ALL_CLIENTS for any
 *   tran_index(in): the transaction it was opened in, or SESSION_STREAM_ANY_TRAN for any
 *
 * Requests of one connection run on separate workers, so one may still be running on the session; the caller waits
 * until that request lets the slot go, and the session is ended only after it. The worker running it takes the
 * session at once, and keeps the slot until it lets it go. A holder that is a deadlock victim is not waited for: it
 * gives the session up itself, on its error path.
 */
static stream_session *
session_take_stream_session (SESSION_STATE * state_p, int client_id, int tran_index, THREAD_ENTRY * taker)
{
  stream_session *taken = NULL;

  pthread_mutex_lock (&state_p->stream_mutex);
  while (state_p->stream_user != NULL && state_p->stream_user != taker
	 && session_stream_slot_matches (state_p, client_id, tran_index))
    {
      struct timeval now, deadline;
      struct timespec until;

      if (session_stream_holder_is_victim (state_p->stream_user, state_p->stream_session_tran_index))
	{
	  pthread_mutex_unlock (&state_p->stream_mutex);
	  return NULL;
	}

      gettimeofday (&now, NULL);
      (void) timeval_add_msec (&deadline, &now, SESSION_STREAM_WAIT_SLICE_MSEC);
      (void) timeval_to_timespec (&until, &deadline);
      (void) pthread_cond_timedwait (&state_p->stream_cond, &state_p->stream_mutex, &until);
    }
  if (session_stream_slot_matches (state_p, client_id, tran_index))
    {
      taken = state_p->stream_session_p;
      state_p->stream_session_p = NULL;
      state_p->stream_session_kind = -1;
      state_p->stream_session_tran_index = NULL_TRAN_INDEX;
      state_p->stream_session_trid = NULL_TRANID;
      if (state_p->stream_user == NULL)
	{
	  state_p->stream_session_client_id = 0;
	}
    }
  pthread_mutex_unlock (&state_p->stream_mutex);

  return taken;
}

/* the caller holds stream_mutex */
static int
session_refuse_taken_stream_slot (SESSION_STATE * state_p, int client_id)
{
  const char *why;

  if (state_p->stream_session_p == NULL && state_p->stream_user == NULL)
    {
      return NO_ERROR;
    }

  if (state_p->stream_session_client_id != client_id)
    {
      why = "another connection of this session still holds a stream session";
    }
  else if (state_p->stream_session_p != NULL)
    {
      why = "a stream session is already active on this connection";
    }
  else
    {
      why = "another request of this connection is still opening or ending its stream session";
    }
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, why);
  return ER_STREAM_INVALID_USE;
}

/*
 * session_reserve_stream_slot () - Hold the slot for an open, before the kind's factory runs
 *   return: NO_ERROR, or ER_STREAM_INVALID_USE while any connection of the session holds the slot
 *   held(out): the session state held; the connection may move to another session during the request
 *
 * One stream session per session (the invariant the transport seam depends on); one another connection still holds
 * is ended by that connection's close.
 */
int
session_reserve_stream_slot (THREAD_ENTRY * thread_p, struct session_state **held)
{
  SESSION_STATE *state_p = NULL;
  int error_code;

  *held = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  pthread_mutex_lock (&state_p->stream_mutex);
  error_code = session_refuse_taken_stream_slot (state_p, session_stream_client_id (thread_p));
  if (error_code == NO_ERROR)
    {
      state_p->stream_session_client_id = session_stream_client_id (thread_p);
      state_p->stream_session_tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
      state_p->stream_session_trid = logtb_find_current_tranid (thread_p);
      /* the open is a request on the session too: it lets the slot go before its reply */
      state_p->stream_user = thread_p;
      *held = state_p;
    }
  pthread_mutex_unlock (&state_p->stream_mutex);

  return error_code;
}

/*
 * session_set_stream_session () - Put the session the open built in the slot it reserved
 *   return: NO_ERROR, or ER_STREAM_INVALID_USE when the transaction ended while the factory ran
 *   held(in): what session_reserve_stream_slot () gave
 */
int
session_set_stream_session (THREAD_ENTRY * thread_p, struct session_state *held, stream_session * stream_session_p,
			    int kind)
{
  int error_code = NO_ERROR;

  assert (held != NULL && stream_session_p != NULL);

  pthread_mutex_lock (&held->stream_mutex);
  /* no other worker takes a slot while it is held (session_take_stream_session) */
  assert (held->stream_user == thread_p && held->stream_session_p == NULL);
  if (held->stream_session_tran_index == LOG_FIND_THREAD_TRAN_INDEX (thread_p)
      && held->stream_session_trid == logtb_find_current_tranid (thread_p))
    {
      held->stream_session_p = stream_session_p;
      held->stream_session_kind = kind;
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1,
	      "the transaction ended while the stream session was being opened");
      error_code = ER_STREAM_INVALID_USE;
    }
  pthread_mutex_unlock (&held->stream_mutex);

  return error_code;
}

/*
 * session_clear_stream_session () - Empty the slot the caller holds, after it ended the stream session
 *   held(in): what session_reserve_stream_slot () or session_use_stream_session () gave, or NULL
 *
 * Only the request that holds the slot empties it.
 */
void
session_clear_stream_session (THREAD_ENTRY * thread_p, struct session_state *held)
{
  if (held == NULL)
    {
      return;
    }

  pthread_mutex_lock (&held->stream_mutex);
  if (held->stream_user == thread_p)
    {
      held->stream_session_p = NULL;
      held->stream_session_kind = -1;
      held->stream_session_tran_index = NULL_TRAN_INDEX;
      held->stream_session_trid = NULL_TRANID;
    }
  pthread_mutex_unlock (&held->stream_mutex);
}

/*
 * session_use_stream_session () - Hold the caller's stream session for one request
 *   return: NO_ERROR, with NULL when the connection has none open; ER_STREAM_INVALID_USE while another request of
 *	     the connection holds it
 *   held(out): the session state held, for session_clear_stream_session () and session_unuse_stream_session ()
 *
 * A client that does not wait for a reply can have two requests of the connection running on separate workers. Only
 * one at a time runs on the session; session_unuse_stream_session () lets it go before the reply.
 */
int
session_use_stream_session (THREAD_ENTRY * thread_p, REFPTR (stream_session, stream_session_ref_ptr), int *kind,
			    struct session_state **held)
{
  SESSION_STATE *state_p = NULL;
  int client_id = session_stream_client_id (thread_p);
  int error_code = NO_ERROR;

  stream_session_ref_ptr = NULL;
  *held = NULL;
  if (kind != NULL)
    {
      *kind = -1;
    }

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return ER_FAILED;
    }

  pthread_mutex_lock (&state_p->stream_mutex);
  if (session_stream_slot_is_callers (state_p, thread_p)
      && (state_p->stream_session_p != NULL || state_p->stream_user != NULL))
    {
      if (state_p->stream_user != NULL && state_p->stream_user != thread_p)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1,
		  "another request of this connection is using the stream session");
	  error_code = ER_STREAM_INVALID_USE;
	}
      else if (state_p->stream_session_p != NULL)
	{
	  state_p->stream_user = thread_p;
	  *held = state_p;
	  stream_session_ref_ptr = state_p->stream_session_p;
	  if (kind != NULL)
	    {
	      *kind = state_p->stream_session_kind;
	    }
	}
    }
  pthread_mutex_unlock (&state_p->stream_mutex);

  return error_code;
}

/*
 * session_unuse_stream_session () - Let the slot go after a request that opened or held the stream session
 *   held(in): what session_reserve_stream_slot () or session_use_stream_session () gave, or NULL
 *
 * The caller does it before it replies: the next request of a client that waits for the reply must find the slot free.
 * It goes by the state held, not by the connection's session, which a request of the connection may have changed.
 */
void
session_unuse_stream_session (THREAD_ENTRY * thread_p, struct session_state *held)
{
  if (held == NULL)
    {
      return;
    }

  pthread_mutex_lock (&held->stream_mutex);
  if (held->stream_user == thread_p)
    {
      held->stream_user = NULL;
      if (held->stream_session_p == NULL)
	{
	  held->stream_session_client_id = 0;
	  held->stream_session_tran_index = NULL_TRAN_INDEX;
	  held->stream_session_trid = NULL_TRANID;
	}
      pthread_cond_broadcast (&held->stream_cond);
    }
  pthread_mutex_unlock (&held->stream_mutex);
}

/* another connection's stream is not seen; a request running on the slot counts as an open stream */
bool
session_has_stream_session (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *state_p = NULL;
  bool has = false;

#if defined (SERVER_MODE)
  /* a client that ended its session first (db_shutdown ends it before its last commit or abort) has no stream left,
   * and asking must not raise ER_SES_SESSION_EXPIRED on the way */
  if (thread_p == NULL || thread_p->conn_entry == NULL || thread_p->conn_entry->session_p == NULL)
    {
      return false;
    }
#endif /* SERVER_MODE */

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return false;
    }

  pthread_mutex_lock (&state_p->stream_mutex);
  has = (session_stream_slot_is_callers (state_p, thread_p)
	 && (state_p->stream_session_p != NULL || state_p->stream_user != NULL));
  pthread_mutex_unlock (&state_p->stream_mutex);

  return has;
}

/*
 * session_end_stream_session () - End the stream session when its transaction rolls back
 *   thread_p(in): this thread handle
 *
 * A stream session cannot outlive the transaction it was opened in. Its
 * consumer has already put work into that transaction, so a chunk arriving
 * after a rollback would build on state that was undone. Rolling back
 * therefore ends the stream, and the next chunk is refused with "no active
 * stream session". Nothing commits inside a stream (stran_server_commit_internal).
 *
 * A request of the connection still running on the session is waited for
 * (session_take_stream_session), so the session is freed only after it.
 */
void
session_end_stream_session (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  SESSION_STATE *state_p = NULL;
  stream_session *stream_session_p = NULL;
  bool continue_checking = true;

  /* for the reason session_has_stream_session () gives */
  if (thread_p == NULL || thread_p->conn_entry == NULL || thread_p->conn_entry->session_p == NULL)
    {
      return;
    }

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return;
    }

  /* only the caller's: another connection of the session runs another transaction */
  stream_session_p =
    session_take_stream_session (state_p, session_stream_client_id (thread_p), SESSION_STREAM_ANY_TRAN, thread_p);
  if (stream_session_p == NULL)
    {
      return;
    }

  /* a cancel the CAS left for the stream is answered by this rollback; the abort runs while the transaction is
   * still active, so it must not see it */
  (void) logtb_is_interrupted (thread_p, true, &continue_checking);
  er_stack_push ();
  stream_session_p->abort (thread_p);
  er_stack_pop ();

  shmem_delete (SHMEM_ID_SESSION_TABLE, stream_session_p);
#endif /* SERVER_MODE */
}

/* the session's download handles, or NULL before its first download; a table once made stays with the entry */
static stream_handle_table *
session_stream_handles_of (SESSION_STATE * state_p)
{
  stream_handle_table *handles;

  pthread_mutex_lock (&state_p->stream_mutex);
  handles = state_p->stream_handles_p;
  pthread_mutex_unlock (&state_p->stream_mutex);

  return handles;
}

/*
 * session_get_stream_handles () - The download handles this session's client holds
 *   return: NO_ERROR, or an error with *handles NULL
 *   create(in): an open makes the table; a read or a release gets NULL before the session's first download
 */
int
session_get_stream_handles (THREAD_ENTRY * thread_p, bool create, stream_handle_table ** handles)
{
  SESSION_STATE *state_p = session_get_session_state (thread_p);
  int error_code = NO_ERROR;

  *handles = NULL;
  if (state_p == NULL)
    {
      return er_errid () != NO_ERROR ? er_errid () : ER_FAILED;
    }

  if (!create)
    {
      *handles = session_stream_handles_of (state_p);
      return NO_ERROR;
    }

  if (__atomic_load_n (&state_p->stream_handles_p, __ATOMIC_ACQUIRE) == NULL)
    {
      cubmem::heap_id heap_id = session_obj_heap_id (state_p, thread_p, cubmem::heap_id (0));
#if defined (SERVER_MODE)
      if (heap_id.value == 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (stream_handle_table));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
#endif
      pthread_mutex_lock (&state_p->stream_mutex);
      if (state_p->stream_handles_p == NULL)
	{
	  /* NULL on failure: the server's operator new does not throw (memory_wrapper.hpp) */
	  stream_handle_table *fresh = NULL;
	  try
	  {
	    fresh = cubmem::alloc_new < stream_handle_table > (heap_id, heap_id);
	  }
	  catch (const std::bad_alloc &)
	  {
	    fresh = NULL;
	  }
	  if (fresh == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (stream_handle_table));
	      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  else
	    {
	      __atomic_store_n (&state_p->stream_handles_p, fresh, __ATOMIC_RELEASE);
	    }
	}
      *handles = state_p->stream_handles_p;
      pthread_mutex_unlock (&state_p->stream_mutex);
      return error_code;
    }

  *handles = session_stream_handles_of (state_p);
  return error_code;
}

#if defined (SA_MODE)
/*
 * session_sa_stream_handles () - The download handles of SA, which has one client and no connection
 *
 *   One table for the process, so a transaction end purges it without a session lookup that could set an error
 *   inside the commit. It is built in static storage, so its first use, often a commit, allocates nothing; it is
 *   never destroyed, as it may hold handles at exit.
 */
stream_handle_table *
session_sa_stream_handles (void)
{
  alignas (stream_handle_table) static char storage[sizeof (stream_handle_table)];
  static stream_handle_table *table = new (storage) stream_handle_table (cubmem::heap_id (0));

  return table;
}
#endif /* SA_MODE */

/*
 * session_end_tran_streams () - End the stream session and the download handles of an ending transaction
 *   tran_index(in): the transaction that ends
 *
 * Every transaction end comes through here, including those on threads with no
 * session; they hold neither and are passed over without an error. A stream is
 * matched on its transaction too: a loaddb worker commits batches of its own on
 * the connection that holds the stream.
 */
void
session_end_tran_streams (THREAD_ENTRY * thread_p, int tran_index)
{
#if defined (SERVER_MODE)
  SESSION_STATE *state_p = NULL;
  stream_session *stream_session_p = NULL;
  stream_handle_table *handles = NULL;
  bool continue_checking = true;

  if (thread_p == NULL || thread_p->conn_entry == NULL || thread_p->conn_entry->session_p == NULL)
    {
      return;
    }
  state_p = thread_p->conn_entry->session_p;

  stream_session_p = session_take_stream_session (state_p, session_stream_client_id (thread_p), tran_index, thread_p);
  if (stream_session_p != NULL)
    {
      /* as in session_end_stream_session (), and the error the transaction end reports stays its own */
      (void) logtb_is_interrupted (thread_p, true, &continue_checking);
      er_stack_push ();
      stream_session_p->abort (thread_p);
      er_stack_pop ();

      shmem_delete (SHMEM_ID_SESSION_TABLE, stream_session_p);
    }

  handles = session_stream_handles_of (state_p);
  if (handles != NULL)
    {
      handles->end_tran (thread_p, tran_index, session_stream_holder_is_victim);
    }
#elif defined (SA_MODE)
  session_sa_stream_handles ()->end_tran (thread_p, tran_index);
#endif /* SA_MODE */
}

bool
session_is_pl_session_running (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *state_p = NULL;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return false;
    }

  return state_p->pl_session_p != NULL && state_p->pl_session_p->is_sp_running ();
}

/*
 * session_end_pl_call_for_workmem_limit () - a statement inside a PL call was ended for the work memory limit: the whole call
 *   ends, or a handler in the routine would catch the error and go on taking memory. The session goes on.
 *   bytes(in): for the message
 */
void
session_end_pl_call_for_workmem_limit (THREAD_ENTRY * thread_p, size_t bytes)
{
  if (session_is_pl_callback (thread_p))
    {
      char bytes_buf[32];
      PL_SESSION *pl_session = session_get_session_state (thread_p)->pl_session_p;

      snprintf (bytes_buf, sizeof (bytes_buf), "%zu", bytes);
      pl_session->set_interrupt (ER_OUT_OF_VIRTUAL_MEMORY, cubpl::pl_str (pl_session->get_heap_id (), bytes_buf));
    }
}

/*
 * session_is_pl_callback () - whether the request of thread_p is a PL callback: the SQL of a PL call that another
 *   request of the session waits for
 */
bool
session_is_pl_callback (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  /* read as session_get_session_state () does, without the error it sets for a thread with no session */
  SESSION_STATE *state_p = (thread_p->conn_entry != NULL) ? thread_p->conn_entry->session_p : NULL;

  return state_p != NULL && state_p->pl_session_p != NULL && state_p->pl_session_p->is_callback_thread (thread_p);
#else /* SERVER_MODE */
  return false;
#endif /* SERVER_MODE */
}

PL_SESSION *
session_get_pl_session_if_exists (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  if (thread_p == NULL || thread_p->conn_entry == NULL || thread_p->conn_entry->session_p == NULL)
    {
      return NULL;
    }
  return __atomic_load_n (&thread_p->conn_entry->session_p->pl_session_p, __ATOMIC_ACQUIRE);
#else
  SESSION_ID id;
  SESSION_STATE *state_p = NULL;
  if (session_get_session_id (thread_p, &id) != NO_ERROR)
    {
      return NULL;
    }
  state_p = sessions.states_hashmap.find (thread_p, id);
  return (state_p != NULL) ? __atomic_load_n (&state_p->pl_session_p, __ATOMIC_ACQUIRE) : NULL;
#endif
}

int
session_get_pl_session (THREAD_ENTRY * thread_p, REFPTR (PL_SESSION, pl_session_ref_ptr))
{
  int error = NO_ERROR;
  SESSION_STATE *state_p = NULL;
  PL_SESSION *pl_session = NULL;

  pl_session_ref_ptr = nullptr;

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      error = (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
    }
  else
    {
      pl_session = session_ensure_pl_session (state_p, thread_p);
      if (pl_session == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (PL_SESSION));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (pl_session->is_sp_running () && pl_session->is_interrupted ())
	{
	  // TODO: should this be an error?
	  pl_session_ref_ptr = nullptr;
	  if (pl_session->get_interrupt_id () == ER_OUT_OF_VIRTUAL_MEMORY)
	    {
	      /* the call ends for the work memory limit, and its statement says so */
	      pl_session->set_local_error_for_interrupt ();
	      error = ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  else
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	      error = ER_INTERRUPTED;
	    }
	}

      pl_session_ref_ptr = pl_session;
    }

  return error;
}

/* the stream session the caller's request holds: a DML stream's statement runs inside its finish () */
static stream_session *
session_held_stream_session (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *state_p = NULL;
  stream_session *held = NULL;

#if defined (SERVER_MODE)
  /* for the reason session_has_stream_session () gives */
  if (thread_p == NULL || thread_p->conn_entry == NULL || thread_p->conn_entry->session_p == NULL)
    {
      return NULL;
    }
#endif /* SERVER_MODE */

  state_p = session_get_session_state (thread_p);
  if (state_p == NULL)
    {
      return NULL;
    }

  pthread_mutex_lock (&state_p->stream_mutex);
  if (state_p->stream_user == thread_p)
    {
      held = state_p->stream_session_p;
    }
  pthread_mutex_unlock (&state_p->stream_mutex);

  return held;
}

bool
session_has_internal_lob_dml_stream (THREAD_ENTRY * thread_p)
{
  return dynamic_cast < internal_lob_dml_session * >(session_held_stream_session (thread_p)) != NULL;
}

int
session_internal_lob_dml_consume (THREAD_ENTRY * thread_p, int slot, const OID * class_oid, DB_TYPE expected_type,
				  INTERNAL_LOB_LOCATOR * locator)
{
  internal_lob_dml_session *dml_session_p;

  if (locator == NULL)
    {
      return stream_session_set_error ("LOB DML stream is unavailable");
    }

  dml_session_p = dynamic_cast < internal_lob_dml_session * >(session_held_stream_session (thread_p));
  if (dml_session_p == NULL)
    {
      return stream_session_set_error ("active stream does not own LOB DML");
    }

  return dml_session_p->consume_lob_slot (thread_p, slot, class_oid, expected_type, *locator);
}

int
session_internal_lob_upload_begin (THREAD_ENTRY * thread_p, DB_TYPE type, DB_BIGINT data_length,
				   DB_BIGINT logical_length, INT64 owner, INT64 * token)
{
  SESSION_STATE *state_p = session_get_session_state (thread_p);

  if (state_p == NULL || token == NULL)
    {
      return stream_session_set_error ("LOB upload store is unavailable");
    }
  internal_lob_upload_store *store = session_ensure_internal_lob_upload_store (state_p, thread_p);
  if (store == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (internal_lob_upload_store));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  return store->begin (type, data_length, logical_length, *token, owner);
}

int
session_internal_lob_upload_append (THREAD_ENTRY * thread_p, INT64 token, const char *data, int data_size)
{
  SESSION_STATE *state_p = session_get_session_state (thread_p);

  if (state_p == NULL || state_p->internal_lob_upload_store_p == NULL)
    {
      return stream_session_set_error ("LOB upload store is unavailable");
    }
  return state_p->internal_lob_upload_store_p->append (token, data, data_size);
}

int
session_internal_lob_upload_end (THREAD_ENTRY * thread_p, INT64 token)
{
  SESSION_STATE *state_p = session_get_session_state (thread_p);

  if (state_p == NULL || state_p->internal_lob_upload_store_p == NULL)
    {
      return stream_session_set_error ("LOB upload store is unavailable");
    }
  return state_p->internal_lob_upload_store_p->end (token);
}

int
session_internal_lob_upload_abort (THREAD_ENTRY * thread_p, INT64 token)
{
  SESSION_STATE *state_p = session_get_session_state (thread_p);

  if (state_p == NULL || state_p->internal_lob_upload_store_p == NULL)
    {
      return stream_session_set_error ("LOB upload store is unavailable");
    }
  return state_p->internal_lob_upload_store_p->abort (token);
}

/*
 * session_internal_lob_issued () - The session's copy of the locators its client was given (sinternal_lob_issued)
 *   return: NULL with an error when there is no session
 */
internal_lob_issued_locators *
session_internal_lob_issued (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *state_p = session_get_session_state (thread_p);

  if (state_p == NULL)
    {
      if (er_errid () == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SES_SESSION_EXPIRED, 0);
	}
      return NULL;
    }
  internal_lob_issued_locators *issued = session_ensure_internal_lob_issued (state_p, thread_p);
  if (issued == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (internal_lob_issued_locators));
      return NULL;
    }
  return issued;
}

/* the query that staged uploads for its own rows (owner: its query id) ends */
void
session_internal_lob_upload_abort_owner (THREAD_ENTRY * thread_p, INT64 owner)
{
  SESSION_STATE *state_p = session_get_session_state (thread_p);

  if (state_p != NULL && state_p->internal_lob_upload_store_p != NULL)
    {
      state_p->internal_lob_upload_store_p->abort_owner (owner);
    }
}

/* the statement that bound the upload is closed; nothing staged in this session is not an error */
int
session_internal_lob_upload_release (THREAD_ENTRY * thread_p, INT64 token)
{
  SESSION_STATE *state_p = session_get_session_state (thread_p);

  if (state_p == NULL || state_p->internal_lob_upload_store_p == NULL)
    {
      return NO_ERROR;
    }
  return state_p->internal_lob_upload_store_p->release (token);
}

int
session_internal_lob_upload_consume (THREAD_ENTRY * thread_p, INT64 token, const OID * class_oid,
				     DB_TYPE expected_type, INTERNAL_LOB_LOCATOR * locator)
{
  SESSION_STATE *state_p = session_get_session_state (thread_p);

  if (state_p == NULL || state_p->internal_lob_upload_store_p == NULL || locator == NULL)
    {
      return stream_session_set_error ("LOB upload store is unavailable");
    }
  return state_p->internal_lob_upload_store_p->consume (thread_p, token, class_oid, expected_type, *locator);
}

/*
 * session_internal_lob_load_consume () - Resolve a loaddb load-slot envelope while the row is inserted.
 *   The batch's load worker wrote the chunk chain ahead of the row; the load session hands back its locator and
 *   replication bookkeeping (see cubload::session::internal_lob_consume_slot).
 */
int
session_internal_lob_load_consume (THREAD_ENTRY * thread_p, INT64 slot, const OID * class_oid, DB_TYPE expected_type,
				   INTERNAL_LOB_LOCATOR * locator)
{
#if defined (SERVER_MODE)
  SESSION_STATE *state_p = session_get_session_state (thread_p);

  if (state_p == NULL || state_p->load_session_p == NULL || locator == NULL)
    {
      return stream_session_set_error ("LOB load slot is unavailable");
    }
  return state_p->load_session_p->internal_lob_consume_slot (*thread_p, slot, class_oid, expected_type, *locator);
#else /* SERVER_MODE */
  return stream_session_set_error ("LOB load slot is unavailable");
#endif /* not SERVER_MODE */
}

/*
 * session_clear_pl_session_interrupt - clear a collateral ER_INTERRUPTED left on the pl session
 *
 * Parallel query error propagation signals workers through logtb_set_tran_index_interrupt,
 * whose TT_WORKER hook also interrupts the pl session as a side effect. Only that collateral
 * ER_INTERRUPTED is cleared here; pl-specific interrupts (nested-call limit, OOM, shutdown, ...)
 * are preserved. Accessing the session state directly avoids session_get_pl_session, which
 * reports an error exactly when the session is in this poisoned state.
 */
void
session_clear_pl_session_interrupt (THREAD_ENTRY * thread_p)
{
  SESSION_STATE *state_p = session_get_session_state (thread_p);

  if (state_p != NULL && state_p->pl_session_p != NULL && state_p->pl_session_p->get_interrupt_id () == ER_INTERRUPTED)
    {
      state_p->pl_session_p->clear_interrupt_reason ();
    }
}

/*
 * session_interrupt_attached_threads - interrupt extra attached threads (not connection worker
 *                                      thread) associated with the session, without freeing the
 *                                      load session
 *
 */
void
session_interrupt_attached_threads (THREAD_ENTRY * thread_p, void *session_arg)
{
#if defined (SERVER_MODE)
  SESSION_STATE *session = (SESSION_STATE *) session_arg;

  assert (session != NULL);

  /* Interrupt only; keep the load session object alive so that in-flight requests
   * still holding a reference (via session_get_load_session) do not access freed
   * memory. The object is freed later by session_destroy_attached_sessions, once the
   * connection workers have drained. */
  if (session->load_session_p != NULL)
    {
      session->load_session_p->interrupt ();
    }

  /* The stream session (COPY / LOB / ...) is left alone here for the same reason
   * as the load session: a worker may still be inside receive_chunk. It is
   * aborted and freed by session_destroy_attached_sessions, once the workers have
   * drained. */

  if (session->pl_session_p)
    {
      if (thread_p && thread_p->type == TT_WORKER)
	{
	  session->pl_session_p->set_interrupt (er_errid ());
	  session->pl_session_p->wait_until_pl_session_done ();
	}
    }
#endif
}

/*
 * session_destroy_attached_sessions () - Destroy what a closing connection left attached to its session
 *   client_id(in): the closing connection, or SESSION_STREAM_ALL_CLIENTS when the session itself ends
 *
 * The session outlives the connection, and another connection may already have attached to it. Only the closing
 * connection's stream session and download handles go.
 */
void
session_destroy_attached_sessions (THREAD_ENTRY * thread_p, void *session_arg, int client_id)
{
#if defined (SERVER_MODE)
  SESSION_STATE *session = (SESSION_STATE *) session_arg;
  stream_session *stream_session_p = NULL;
  stream_handle_table *handles = NULL;

  assert (session != NULL);

  /* Must be called only after the connection workers have drained, otherwise an
   * in-flight sloaddb_* or sstream_* request may still be using the session. */
  if (session->load_session_p != NULL)
    {
      session->load_session_p->wait_for_completion ();

      load_delete (session->load_session_p->get_heap_id (), session->load_session_p);
      session->load_session_p = NULL;
    }

  stream_session_p = session_take_stream_session (session, client_id, SESSION_STREAM_ANY_TRAN, thread_p);
  if (stream_session_p != NULL)
    {
      /* the close set the interrupt to stop the workers that have drained; the abort must not see it. Only a
       * connection's close runs with that connection's transaction on the thread */
      if (client_id != SESSION_STREAM_ALL_CLIENTS)
	{
	  bool continue_checking = true;

	  (void) logtb_is_interrupted (thread_p, true, &continue_checking);
	}
      stream_session_p->abort (thread_p);

      shmem_delete (SHMEM_ID_SESSION_TABLE, stream_session_p);
    }

  handles = session_stream_handles_of (session);
  if (handles != NULL && client_id == SESSION_STREAM_ALL_CLIENTS)
    {
      /* a client that does not wait for replies can end its session while a download request of it still runs */
      handles->clear (thread_p, session_stream_holder_is_victim);
    }
  else if (handles != NULL)
    {
      handles->end_client (thread_p, client_id);
    }
#endif
}

void
session_stop_attached_threads (THREAD_ENTRY * thread_p, void *session_arg)
{
#if defined (SERVER_MODE)
  SESSION_STATE *session = (SESSION_STATE *) session_arg;

  assert (session != NULL);

  /* Session-state uninit path: no concurrent worker can reach this session, so
   * interrupt and destroy in one shot, every connection's share included. */
  session_interrupt_attached_threads (thread_p, session);
  session_destroy_attached_sessions (thread_p, session, SESSION_STREAM_ALL_CLIENTS);
#endif
}
