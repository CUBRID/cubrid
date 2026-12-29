/*
 *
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
 * client_session_context.hpp - session-scoped state of the client half
 *                              compiled into cub_server
 *
 * One instance holds what the client half keeps in process-wide globals in a
 * client process, for one session.  The session owns it (session_state csc_p)
 * and retires it when the session ends.
 *
 * A worker thread reaches a context only through an explicit activation
 * bracket around the work it does for that session.  The thread_local carries
 * the bracket, never the session state itself: worker threads are pooled per
 * request and have no session affinity.
 */

#ifndef _CLIENT_SESSION_CONTEXT_HPP_
#define _CLIENT_SESSION_CONTEXT_HPP_

#if defined (SERVER_MODE)

#include "authenticate_context.hpp"
#include "boot.h"
#include "db.h"
#include "object_domain.h"
#include "object_template.h"
#include "schema_manager.h"
#include "transaction_cl.h"
#include "trigger_manager.h"
#include "work_space.h"

#include <mutex>
#include <unordered_map>
#include <vector>

// *INDENT-OFF*
struct mht_table;

namespace cubmethod
{
  class callback_handler;
}
struct histogram_bind_refresh_state;

class client_session_context
{
  public:
    /* worker threads are pooled per request with no session affinity: every
     * bracket holds this for its whole extent, so the client-half work of one
     * session is serialized, and a retirement waits for the bracket inside */
    std::mutex bracket_mutex;

    authenticate_context au_context;

    /* the module state of the client half, one per session */
    ws_context ws;
    tm_context tm;
    sm_context sm;
    tr_context tr;
    obt_context obt;
    db_cl_context db;

    /* boot_cl.c: the credential of this session's registration
     * (server_session_key must not be shared between sessions) */
    BOOT_SERVER_CREDENTIAL boot_server_credential;

    /* the user the session's connection logged in as; login () switches the current user and leaves this. A
     * kept session is taken up again by this user (boot_resume_client) */
    char connect_user[DB_MAX_USER_LENGTH + 1] = "";

    /* the host of the csql that the session serves; empty for a driver, which has the server's as a broker of that
     * host gave it */
    char client_host[CUB_MAXHOSTNAMELEN] = "";

    /* object_accessor.c: method invocation nesting and the last method error */
    int obj_method_call_level = 0;
    char *obj_method_error_msg = nullptr;

    /* execute_schema.c: the index build thread counts of the running DDL */
    int ib_online_thread_count = 0;
    int ib_offline_thread_count = 0;

    /* execute_statement.c: savepoint name counters */
    int insert_savepoint_number = 0;
    int update_savepoint_number = 0;
    int delete_savepoint_number = 0;
    int merge_savepoint_number = 0;
    int tr_savepoint_number = 0;

    /* interpreter labels are session data; created lazily by
     * pt_associate_label_with_value, released by pt_free_label_table */
    struct mht_table *label_table = nullptr;

    /* the plan dump file the session's requests name (db_query_plan_dump_file) */
    char *plan_dump_filename = nullptr;

    /* csql server-rendered request stdout and stderr streams; NULL outside a rendered request */
    FILE *render_stdout = nullptr;
    FILE *render_stderr = nullptr;

    /* a driver session's SQL_LOG2 file while one of its statements executes (cas_sql_log2.c); NULL otherwise */
    FILE *sql_log2_stdout = nullptr;

    /* client_compile TEST_CHANGE policy forwarded by a thin csql (-1 = inherit server) */
    int client_compile_test_mode = -1;

    /* query_planner.c: SET OPTIMIZATION COST, two bits per plan kind (0 = every plan at its default cost) */
    unsigned int qo_cost_overrides = 0;

    /* method_callback.cpp: the query handles a PL routine keeps refer to this session's workspace, so the
     * callback handler is the session's (one CAS served one session); created on first use, retired by the
     * teardown before ws_final, in the bracket */
    cubmethod::callback_handler *method_callback_handler = nullptr;

    /* histogram_cl.cpp: when this session last checked the statistics of each class (CBRD-28311); created on
     * first use, retired by the teardown before ws_final, in the bracket */
    histogram_bind_refresh_state *bind_refresh = nullptr;

    /* query_method.cpp: builtin C method runtime arguments, keyed by invoke group id */
    std::unordered_map<UINT64, std::vector<DB_VALUE>> method_runtime_args;

    /* query_method.cpp: error-stack depth at the innermost method dispatch; the client half's clear-all
     * (transaction_cl.c) stops there, the frames below belong to the server executor that raised the callback */
    int er_dispatch_floor = 0;

    /* object_domain.c: the cached domains that refer to a class MOP of this session's workspace; freed after it
     * (tp_free_sub_client_domains) */
    TP_DOMAIN *tp_domains[DB_TYPE_LAST + 1] = {};

    /* network_interface_cl.c: client-half byte-stream state of this session */
    bool stream_is_open = false;
    const char *stream_savepoint = nullptr;
    INT64 *stream_downloads = nullptr;
    int stream_download_count = 0;
    int stream_download_capacity = 0;

    /* set when the session ended from inside this very context (its last
     * reference was dropped by the bracket's own thread): the bracket exit
     * tears it down and deletes it */
    bool orphaned = false;

    /* network_interface_cl.c: the buffers a result's first-page copy reuses (csc_first_page_acquire ()).  A busy
     * buffer is its cursor's: the cursor gives it back in its session's bracket and frees it anywhere else, so the
     * destructor frees the idle ones only */
    static constexpr int FIRST_PAGE_SLOTS = 4;	/* results a session keeps open at once before the copy is a malloc again */
    char *first_page_slot[FIRST_PAGE_SLOTS] = {};
    bool first_page_slot_busy[FIRST_PAGE_SLOTS] = {};

    /* network_interface_cl.c: the queries the session ended and the server has not, as a CS client defers them
     * (qmgr_end_query): ended five at a time, or by the commit or the abort; those of another transaction index
     * than end_query_tran_index are not this registration's */
    static constexpr int DEFERRED_END_QUERIES = 5;
    QUERY_ID deferred_end_queries[DEFERRED_END_QUERIES] = {};
    int deferred_end_query_count = 0;
    int end_query_tran_index = NULL_TRAN_INDEX;
    /* the running statement holds them off its executes (qmgr_hold_closed_queries ()) */
    bool deferred_end_queries_held = false;

    /* network_interface_cl.c: ws_begin_request () of the innermost request that can call back (callback_request_scope) */
    unsigned int callback_request_no = 0;

    /* the session memory (csc_memory_bytes) beside the workspace heap: the blocks of the parsers made in this
     * context (parse_tree.c) and the reply buffer of the session's connection while its request loop runs */
    size_t parser_block_bytes = 0;
    const int *net_buf_alloc_size = nullptr;
    /* APPL_SERVER_MAX_SIZE and APPL_SERVER_MAX_SIZE_HARD_LIMIT of the session's broker, in bytes, 0 for none */
    size_t mem_soft_limit = 0;
    size_t mem_hard_limit = 0;
    /* a server call found the session over its hard limit: its statement ends with ER_SESSION_MEMORY_HARD_LIMIT */
    bool mem_hard_hit = false;
    size_t mem_hard_used = 0;	/* the session memory a server call found over the hard limit */
    /* a statement failed at the hard limit: the session gives its client half back at the next safe point */
    bool mem_reclaim_due = false;

    client_session_context ();
    ~client_session_context ();
};
// *INDENT-ON*

/* activation bracket; brackets do not nest (a nested activation aborts).
 * Holds the context's bracket_mutex for the bracket's extent. */
extern void csc_activate (client_session_context *ctx);
extern void csc_deactivate (void);

/* the context the calling thread's bracket installed; a caller outside any
 * bracket is an ownership bug, so it fails fast */
extern client_session_context *csc_current (void);
extern size_t csc_memory_bytes (const client_session_context *ctx);

/* does the calling thread hold a bracket, i.e. own a session workspace?  (no
 * assert: shared server paths probe it on threads that never hold one) */
extern bool csc_bracket_is_active (void);

/* tear the context down and delete it; called by its owner (session_state_uninit,
 * or the creator of a context no session adopted).  A caller inside the context
 * only marks it orphaned: its csc_deactivate does the rest. */
extern void csc_retire_and_delete (client_session_context *ctx);

/* the error-stack floor of the innermost method dispatch; 0 (a plain clear-all) outside a bracket */
extern int csc_er_stack_floor (void);

/* is the calling thread inside an in-process method dispatch (the client half of a callback)? */
extern bool csc_in_method_dispatch (void);

/* does the session keep callback resources (query handles, deferred handles, replies) past a query's end? */
extern bool csc_has_method_callback_state (void);

/* the rendered-stdout and -stderr slots a csql server request installs (csql.c) */
extern FILE **csc_render_stdout_slot (void);
extern FILE **csc_render_stderr_slot (void);

/* the SQL_LOG2 file slot a driver session's statement execution installs (cas_sql_log2.c) */
extern FILE **csc_sql_log2_stdout_slot (void);

/* a DB_PAGESIZE buffer of the bracketed session for a result's first-page copy; NULL outside a bracket or when
 * every buffer is busy.  cursor_free_list_id () gives it back through csc_first_page_release () (cursor.h) */
extern char *csc_first_page_acquire (void);

#else /* SERVER_MODE */

/* a client process has one workspace and no bracket */
#define csc_bracket_is_active() false
#define csc_er_stack_floor() 0
#define csc_in_method_dispatch() false

#endif /* SERVER_MODE */

/* client-half message streams: the bracketed session's rendered stdout and stderr when a csql server request is
 * running, its SQL_LOG2 file as stdout while a driver's statement executes, the tool's when the thread runs a thin
 * tool's utility, the process's otherwise */
#include <stdio.h>
#if defined (SERVER_MODE)
extern FILE *csc_render_stdout (void);
extern FILE *csc_render_stderr (void);
#define CSC_CLIENT_STDOUT (csc_render_stdout ())
#define CSC_CLIENT_STDERR (csc_render_stderr ())
extern int csc_render_fflush (FILE *fp);
#else
#define CSC_CLIENT_STDOUT stdout
#define CSC_CLIENT_STDERR stderr
#define csc_render_fflush(fp) fflush (fp)
#endif

#endif /* _CLIENT_SESSION_CONTEXT_HPP_ */

#if defined (SERVER_MODE) && defined (CSC_CLIENT_CONSOLE)
/*
 * For a client-half file compiled into the server, included once more after its last header: what the client process
 * printed on its own stdout and stderr goes to the client half's streams above, so a thin csql shows it where
 * the client showed it (its stdout, never the -o file) in the order it was printed.
 */
#undef CSC_CLIENT_CONSOLE
#undef stdout
#define stdout CSC_CLIENT_STDOUT
#undef stderr
#define stderr CSC_CLIENT_STDERR
#define printf(...) fprintf (stdout, __VA_ARGS__)
#define vprintf(format, ap) vfprintf (stdout, format, ap)
#define puts(s) fprintf (stdout, "%s\n", (s))
#define putchar(c) fputc ((c), stdout)
#define perror(s) fprintf (stderr, "%s: %s\n", (s), strerror (errno))
#define fflush(fp) csc_render_fflush (fp)
#endif
