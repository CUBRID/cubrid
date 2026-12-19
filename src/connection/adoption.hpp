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
 * adoption.hpp - broker->server connection adoption endpoint (stage B1, #117)
 *
 * The server listens on a per-database UNIX domain socket.  A broker keeps one
 * persistent control channel per database on it and multiplexes fd handoffs
 * (SCM_RIGHTS), cancel/status forwarding, session-end notifications and the
 * restart re-sync handshake over that channel (#117 D1/D3/D4/D7).
 *
 * The wire structs below are the control-channel protocol v1.  Both ends run
 * on the same host over AF_UNIX, so fields are host byte order.
 */

#ifndef _ADOPTION_HPP_
#define _ADOPTION_HPP_

#if !defined (SERVER_MODE) && !defined (ADOPTION_PROTOCOL_ONLY)
#error adoption.hpp is a SERVER_MODE header (brokers include it with ADOPTION_PROTOCOL_ONLY)
#endif

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>
#if defined (SERVER_MODE)
#include <chrono>
#include "connection_defs.h"	/* CSS_FOLD_SEAT */
#endif

namespace cubthread
{
  class entry;
}

namespace cubconn
{
  namespace adoption
  {
    /* ------------------------------------------------------------------ */
    /* control-channel protocol v1                                        */
    /* ------------------------------------------------------------------ */

    static const std::uint32_t PROTO_MAGIC = 0x41444F50;	/* "ADOP" */
    static const std::uint32_t PROTO_VERSION = 6;

    enum class msg_op : std::uint32_t
    {
      /* broker -> server */
      HELLO = 1,		/* open a control channel; body: hello_body */
      HANDOFF = 2,		/* adopt a driver connection; body: handoff_body + SCM_RIGHTS fd */
      CANCEL = 3,		/* query cancel; body: token_body */
      STATUS = 4,		/* "ST" status probe; body: token_body */
      RESYNC = 5,		/* restart re-sync; no body */
      RESET = 8,		/* cubrid broker reset: every AUTO session of this broker yields; no body */
      SESSION_CONFIG = 17,	/* the broker's conf changed: every session of the broker takes it; body: session_config */
      SESSION_STATUS = 23,	/* 'cubrid broker status': the rows of the broker's sessions; body: session_status_body */
      SESSION_LOG = 25,		/* one session's SQL_LOG mode; body: session_log_body; answered by SESSION_CONFIG_REPLY */
      /* the broker stored an ADMISSION; body: the admission_body it stored.  The server ends the idle sessions of
       * the types it refuses only after this, so a driver they send away is not acked on an older copy */
      ADMISSION_ACK = 28,
      /* a local same-uid thin csql or thin command tool adopts its own control socket; body: direct_connect_body */
      DIRECT_CONNECT = 19,	/* also the first frame of a remote channel (a socket cub_master handed over) */

      /* server -> broker */
      HELLO_ACK = 9,		/* body: hello_ack_body */
      HANDOFF_ACK = 10,		/* body: resync_token_body (the session's cancel token and the peer
				 * the server registered; the broker's channel reader admits it) */
      HANDOFF_REJECT = 11,	/* body: reject_body */
      STATUS_REPLY = 12,	/* body: status_reply_body */
      RESYNC_REPLY = 13,	/* body: resync_reply_body + live_count resync_token_body */
      SESSION_END = 14,		/* async; body: token_body (frees a broker slot, #117 D3) */
      /* async; body: seat_hint_body: a seat was given back */
      SEAT_HINT = 26,
      /* async, after the session's SESSION_END; body: session_return_body + SCM_RIGHTS fd: the login of a cleartext
       * connection in the DBA reserve found a user outside the DBA group and no normal seat; the connection waits
       * in the broker for a normal seat, the driver still waiting for its connect reply */
      SESSION_RETURN = 27,
      SESSION_CONFIG_REPLY = 18,	/* body: session_change_reply */
      CANCEL_REPLY = 20,	/* body: cancel_reply_body */
      SESSION_STATUS_REPLY = 24,	/* body: session_status_reply_body + count session_stat_row */
      ADMISSION = 21,		/* async; body: admission_body (after HELLO_ACK, and when the HA state changes) */
      /* server -> the sender of a DIRECT_CONNECT */
      DIRECT_ACCEPT = 22	/* no body: the connection is taken; the session's connect reply follows */
    };

    struct msg_header
    {
      std::uint32_t magic;
      std::uint32_t op;
      std::uint32_t length;	/* payload bytes following this header */
    };

    static const std::size_t BROKER_NAME_MAX = 32;

    struct hello_body
    {
      std::uint32_t proto_version;
      char broker_name[BROKER_NAME_MAX];	/* NUL-terminated */
    };

    struct hello_ack_body
    {
      std::uint32_t proto_version;
    };

    /* driver-facing sizes; kept in sync with cas_protocol.h by static_asserts
     * in adoption.cpp (this header must stay includable from the broker) */
    static const std::size_t DRIVER_HEADER_SIZE = 10;	/* SRV_CON_CLIENT_INFO_SIZE */
    static const std::size_t DRIVER_DB_INFO_SIZE = 628;	/* SRV_CON_DB_INFO_SIZE (V12) */
    static const std::size_t DRIVER_BROKER_INFO_SIZE = 8;	/* BROKER_INFO_SIZE */

    static const std::size_t CONFIG_PATH_MAX = 1024;
    static const std::size_t CONFIG_SQL_LOG_LIST_MAX = 256;	/* SQL_LOG_LIST_MAX */

    /* what the broker's conf gives a session: the values a CAS read from its broker's shared memory.  The
     * broker sends them with the handoff and again when broker_changer changes one.  seq orders the copies of
     * one broker name: it grows with every copy the broker takes and across the broker's restarts, and a
     * server keeps, for a session and for the sessions it will be handed, the copy with the largest. */
    struct session_config
    {
      std::uint64_t seq;
      /* the seq of the first copy taken after SQL_LOG, SQL_LOG_USER or SQL_LOG_CLIENT_IP last changed, or after
       * the broker started: a session's own mode (session_log_body) with a larger seq stands above them */
      std::uint64_t sql_log_seq;
      std::int32_t sql_log_mode;
      std::int32_t slow_log_mode;
      std::int32_t sql_log2;	/* SQL_LOG2: the plan of each statement into the session's own file */
      std::int32_t sql_log_max_size;
      std::int32_t access_log;
      std::int32_t access_log_max_size;
      std::int32_t long_query_time;
      std::int32_t long_transaction_time;
      std::int32_t jdbc_cache;
      std::int32_t jdbc_cache_only_hint;
      std::int32_t jdbc_cache_life_time;
      std::int32_t statement_pooling;
      std::int32_t cci_default_autocommit;
      std::int32_t max_prepared_stmt_count;
      std::int32_t max_cached_stmt_count;
      std::int32_t session_timeout;
      std::int32_t query_timeout;
      std::int32_t max_string_length;
      std::int32_t trigger_action_flag;
      std::int32_t stripped_column_name;
      std::int32_t net_buf_size;
      std::int32_t appl_server_max_size;	/* APPL_SERVER_MAX_SIZE in KB: the session memory's soft limit, 0 for none */
      std::int32_t appl_server_hard_limit;	/* APPL_SERVER_MAX_SIZE_HARD_LIMIT in KB */
      std::int32_t query_replace_shm_key;	/* the broker's query replace rules, 0 when it has none */
      std::int32_t broker_shm_id;
      char log_dir[CONFIG_PATH_MAX];
      char slow_log_dir[CONFIG_PATH_MAX];
      char err_log_dir[CONFIG_PATH_MAX];
      char access_log_file[CONFIG_PATH_MAX];
      char sql_log_user[CONFIG_SQL_LOG_LIST_MAX];	/* SQL_LOG is for the sessions of these users, empty: every user */
      char sql_log_client_ip[CONFIG_SQL_LOG_LIST_MAX];	/* and of these client addresses, empty: every address */
    };

    /* broker_changer <broker> <N> SQL_LOG <mode>: the seq is one of the broker's conf seqs, log_index the N of the
     * session's <broker>_<N>.sql.log */
    struct session_log_body
    {
      std::uint64_t seq;
      std::int32_t log_index;
      std::int32_t sql_log_mode;
    };

    /* a session's own SQL_LOG mode, seq 0 when it was given none */
    struct session_log_own
    {
      std::uint64_t seq;
      std::int32_t sql_log_mode;
    };

    struct session_change_reply
    {
      std::int32_t affected;	/* sessions the change reached */
    };

    struct handoff_body
    {
      std::uint32_t client_ip;	/* network byte order, as read from the peer */
      std::uint16_t client_port;
      std::uint8_t access_mode;	/* the broker's ACCESS_MODE */
      std::uint8_t replica_only;	/* the broker's REPLICA_ONLY */
      std::int32_t slot_idx;	/* broker slot index; echoed in the connect reply */
      char broker_info[DRIVER_BROKER_INFO_SIZE];	/* echoed in the connect reply */
      char driver_header[DRIVER_HEADER_SIZE];	/* the peeked 10-byte client header */
      char db_info[DRIVER_DB_INFO_SIZE];	/* the peeked db_info packet */
      char keep_con_auto;	/* the broker's KEEP_CONNECTION is AUTO: the session may yield and be resumed */
      char normal_seat_only;	/* the login of an earlier handoff found a user outside the DBA group */
      session_config config;
      std::uint32_t token;	/* the broker drew it: 1..2^31-1, none of the broker's sessions has it */
      std::int64_t wait_deadline;	/* when the connection stops waiting for a seat (time ()), 0: it never waited */
    };

    struct token_body
    {
      std::uint32_t token;
    };

    struct session_end_totals
    {
      std::int64_t num_transactions;
      std::int64_t num_queries;
      std::int64_t num_long_transactions;
      std::int64_t num_long_queries;
      std::int64_t num_errors;
      std::int64_t num_selects;
      std::int64_t num_inserts;
      std::int64_t num_updates;
      std::int64_t num_deletes;
      std::int64_t num_query_replace_prepare;
      std::int64_t num_query_replace_execute;
      std::int64_t num_query_replace_fallback;
    };

    /* extended SESSION_END payload carrying a retiring session's final cumulative totals */
    struct session_end_body
    {
      std::uint32_t token;
      std::uint32_t reserved;
      session_end_totals totals;
    };

    /* a CANCEL or STATUS names its session by the token and, when the client sent them, by its own port and
     * by the session id the session's connect reply gave it.  The server checks both again: the session may have
     * ended and another one have its token by the time the message arrives. */
    struct session_ref_body
    {
      std::uint32_t token;
      std::uint32_t session_id;
      std::uint16_t client_port;	/* 0: the request has none */
      std::uint8_t has_session_id;
      std::uint8_t reserved;
    };

    struct direct_connect_body
    {
      std::uint8_t client_type;	/* DB_CLIENT_TYPE: a csql type, or the admin utility of a thin command tool */
      std::uint8_t pad[3];
      char driver_header[DRIVER_HEADER_SIZE];
      char db_info[DRIVER_DB_INFO_SIZE];
    };

    struct cancel_reply_body
    {
      std::int32_t cancelled;	/* 1: the session matched (interrupted when it had work to stop); 0: rejected */
    };

    /* The broker types whose sessions the server refuses in its HA state (admission_check).  A broker turns a
     * driver away where it waits for the ack of its header when no server it has a channel to takes its type:
     * that is the only refusal on which every driver goes to its next altHost. */
    struct admission_body
    {
      std::uint32_t refused_types;	/* bits of admission_type_bit */
    };

    inline std::uint32_t
    admission_type_bit (int access_mode, int replica_only)
    {
      return 1u << (access_mode + (replica_only ? 3 : 0));
    }

    enum class reject_reason : std::int32_t
    {
      CLIENTS_EXCEEDED = 1,	/* no seat: the broker parks the connection until a SEAT_HINT of a later generation */
      DBNAME_MISMATCH = 2,	/* routed to the wrong server */
      SHUTDOWN = 3,		/* server is going down */
      MALFORMED = 4,		/* bad handoff payload */
      UNSUPPORTED_DRIVER = 5,	/* protocol below V12 (#116 D3) */
      NO_RESOURCES = 6,		/* out of memory for the session */
      NOT_AUTHORIZED = 7,	/* SO_PEERCRED uid mismatch or disallowed client type */
      INACCESSIBLE_IP = 8,	/* a remote channel: access_ip_control, or a log receiver that is not an HA node */
      TOKEN_TAKEN = 9		/* a session of this server has the handoff's token: the broker draws another */
    };

    struct reject_body
    {
      std::int32_t reason;
      std::uint32_t seat_generation;	/* CLIENTS_EXCEEDED: the generation of the seats the refusal saw */
    };

    /* the server's seats were given back: the generation grows with every seat given back */
    struct seat_hint_body
    {
      std::uint32_t seat_generation;
    };

    /* what the broker needs to hand the returned connection over again */
    struct session_return_body
    {
      std::uint32_t client_ip;	/* as the handoff carried it */
      std::uint16_t client_port;
      std::uint16_t reserved;
      std::uint32_t seat_generation;	/* the generation of the seats the login saw */
      std::int64_t wait_deadline;	/* the handoff's, or 0 */
      char driver_header[DRIVER_HEADER_SIZE];
      char db_info[DRIVER_DB_INFO_SIZE];
    };

    struct status_reply_body
    {
      std::int32_t fn_status;
    };

    struct resync_reply_body
    {
      std::uint32_t live_count;	/* adopted sessions of the requesting broker */
    };

    /* one admitted session: a HANDOFF_ACK body, and each of the live_count
     * entries following resync_reply_body, so a restarted broker rebuilds its
     * token table and every survivor's SESSION_END finds its token */
    struct resync_token_body
    {
      std::uint32_t token;
      std::uint32_t client_ip;	/* raw bytes as the handoff carried them */
      std::uint16_t client_port;
      std::uint16_t reserved;
    };

    enum session_status
    {
      SESSION_CLOSE_WAIT = 0,	/* waits for a request, out of a transaction */
      SESSION_CLIENT_WAIT,	/* waits for a request, in a transaction */
      SESSION_BUSY		/* runs a request */
    };
    static const std::size_t SESSION_SQL_SIZE = 256;	/* as SHM_LOG_MSG_SIZE: what 'broker status' showed */

    /* a driver session as its thread last published it: what 'cubrid broker status' shows of it, and a row of a
     * SESSION_STATUS_REPLY */
    struct session_stat_row
    {
      std::uint32_t token;
      int log_index;		/* N of the session's <broker>_<N>.sql.log */
      std::uint32_t client_ip;
      char broker_name[BROKER_NAME_MAX];
      char client_version[20];
      std::int64_t num_requests;
      std::int64_t num_transactions;
      std::int64_t num_queries;
      std::int64_t num_selects;
      std::int64_t num_inserts;
      std::int64_t num_updates;
      std::int64_t num_deletes;
      std::int64_t num_errors;
      std::int64_t num_long_queries;
      std::int64_t num_long_transactions;
      std::int64_t num_query_replace_prepare;
      std::int64_t num_query_replace_execute;
      std::int64_t num_query_replace_fallback;
      std::int64_t psize;	/* the session memory in KB (csc_memory_bytes): broker status's PSIZE */
      /* what the session is doing now: written by the registry_publish_* calls, not by the caller's row */
      int status;		/* a session_status */
      std::int64_t connect_time;	/* seconds of the epoch; 0 is none */
      std::int64_t request_start;	/* of the request that runs, or of the last one */
      std::int64_t tran_start;	/* of the transaction that is open, or of the last one */
      char sql[SESSION_SQL_SIZE];	/* the request that runs: its function name and SQL text */
    };

    static const std::uint32_t SESSION_STATUS_PAGE = 16;	/* rows of one SESSION_STATUS_REPLY */

    struct session_status_body
    {
      std::uint32_t after_token;	/* the rows wanted are those of larger tokens; 0 starts */
    };

    /* followed by count session_stat_row, in the order of their tokens */
    struct session_status_reply_body
    {
      std::uint32_t count;
      std::uint32_t more;	/* 1: the broker has sessions of larger tokens here */
      std::int32_t server_pid;
    };

    /* what a broker answers 'cubrid broker status' on its session control socket: an int32 (the number of rows,
     * or -(rows + 1) when a server did not answer) and that many rows */
    struct broker_status_row
    {
      session_stat_row row;
      std::int32_t server_pid;
      char db_name[32];
    };

#if defined (SERVER_MODE)
    /* ------------------------------------------------------------------ */
    /* server-side endpoint lifecycle (called from css_init)              */
    /* ------------------------------------------------------------------ */

    /* create <TMP>/<prefix>_adopt_<db_name>, start the accept thread */
    int start (const char *db_name);
    /* the server's stop, first phase: the listen socket and the channels shut, every adopted session but one that
     * serves a peer's log receiver ends (css_stop_all_workers (THREAD_STOP_WORKERS_EXCEPT_LOGWR)) */
    void stop_sessions (void);
    /* the log writers' phase (css_stop_all_workers (THREAD_STOP_LOGWR)): the sessions left end, then everything is
     * closed and freed */
    void stop_log_writers (void);
    /* both phases at once */
    void stop (void);
    /* a socket cub_master handed over becomes a remote channel (its first frame: DIRECT_CONNECT or CANCEL), or
     * is refused with reason when that is not zero. Takes fd. Called by the thread that calls stop (). */
    void adopt_remote (int fd, reject_reason refuse);
#if defined (CUBRID_UNIT_TEST_ENABLED)
    /* driver_session.cpp: connection_is_detachable of the calling session thread */
    bool bridge_connection_is_detachable (void);
    /* a unit test reads who owns a descriptor (a channel, a session) and the manager's counters */
    bool bridge_adoption_peek (int fd, bool *channel, bool *session, bool *direct, int *registered, int *finishers);
    /* a unit test reads the token of the session whose connection is fd and whether a request of it runs */
    bool bridge_adoption_session (int fd, std::uint32_t *token, bool *executing);
    void bridge_adoption_status_scan (int (*rank) (std::uint32_t token), std::size_t page);
    std::uint32_t bridge_adoption_status_copied (session_stat_row *row);
    bool bridge_adoption_current_row (session_stat_row *row);
    std::uint32_t bridge_adoption_conf_session (void);
    std::int32_t bridge_adoption_conf_affected (void);
    bool bridge_adoption_conf_newer (void);
    bool bridge_adoption_token_taken (const std::vector<std::uint32_t> &held, std::uint32_t token);
    bool bridge_adoption_names (unsigned short client_port, unsigned int session_id, bool session_id_required,
				const session_ref_body &ref);
    bool bridge_adoption_sole_session (std::uint32_t *token, unsigned int *session_id, int *tran_index, bool *executing,
				       bool *upload_open);
    int bridge_adoption_kill_fd (void);
    bool bridge_adoption_latest (const char *broker, session_config *config);
    bool bridge_adoption_current_binding (int *client_fd, int *users, bool *closing, int *tran_index);
    bool bridge_adoption_current_config (session_config *config, session_log_own *own, bool *changed);
    bool bridge_adoption_session_tran (int client_port, int *tran_index);
    /* the tokens of the registry's sessions */
    bool bridge_adoption_registry (std::vector<std::uint32_t> *tokens);
    bool bridge_adoption_stopping (void);
    int bridge_adoption_auto_state (int client_port);
    std::int64_t bridge_adoption_ha_close (const char *broker_name);
    bool bridge_adoption_yield_idle (int client_port);
    std::uint64_t bridge_adoption_last_end (void);
#endif
    /* the HA state or the replication delay changed: every broker gets the types refused now */
    void admission_changed (void);

    /* adopted-session registry hooks (driver_session.cpp) */
    /* session_id_required: the session's driver sends its session id with a cancel (PROTOCOL_V13) */
    void registry_set_tran_index (std::uint32_t token, int tran_index, unsigned int session_id,
				  bool session_id_required);
    /* fn_status values matching cas_common.h FN_STATUS_* for ST probes */
    static constexpr int FN_STATUS_PROBE_NONE = -2;
    static constexpr int FN_STATUS_PROBE_IDLE = -1;
    static constexpr int FN_STATUS_PROBE_CONN = 0;
    static constexpr int FN_STATUS_PROBE_BUSY = 1;
    static constexpr int FN_STATUS_PROBE_DONE = 2;

    void registry_set_fn_status (std::uint32_t token, int fn_status);
    /* session thread signs off: notify SESSION_END and drop the entry */
    /* before the session releases its transaction: waits out cancels that
     * pinned it, and no later cancel or stop() reaches it */
    void registry_begin_session_cleanup (std::uint32_t token);
    void registry_session_finished (std::uint32_t token);
    /* a session gave its seat back (css_free_conn, css_decrement_num_conn_fold): the seat generation grows, and every
     * broker hears of it (SEAT_HINT) */
    void registry_seat_given_back (void);
    /* css_settle_fold_seat under the seat hints' lock: on a refusal, *generation is the seats' generation it saw */
    int registry_settle_seat (CSS_FOLD_SEAT *seat, bool is_dba, std::uint32_t *generation);
    /* the session's thread waits for a seat given back after generation (an idle session yields for it): false
     * at deadline or at the server's stop */
    bool registry_seat_wait (std::uint32_t *generation, std::chrono::steady_clock::time_point deadline);
    /* after registry_session_finished: the connection goes back to the session's broker (SESSION_RETURN);
     * false when it could not, and fd is still the caller's */
    bool registry_return_connection (const char *broker_name, int fd, const session_return_body &body);

    /* The session's thread enters: it has the token's entry for its own calls below, and the stop reaches its
     * thread entry (thread_p) through it.  False when the entry is gone (the server stops). */
    bool registry_session_begin (std::uint32_t token, cubthread::entry *thread_p);
    /* true when the session's broker changed its conf, or the session's own SQL_LOG mode, since the session
     * last took them: config and own are the ones of now */
    bool registry_take_config (session_config &config, session_log_own &own);

    /* 'cubrid broker status': one row per driver session, as the session's thread last published it */
    /* the session's thread, after its connect reply and after every request: row is its statistics of now,
     * in_tran tells whether the session waits for its client inside a transaction */
    void registry_publish_stats (const session_stat_row &row, bool in_tran);
    /* the session's thread, as a request starts to run: name is the request's function */
    void registry_publish_request (const char *name);
    /* the session's thread, once the running request knows its SQL text: msg is the function name and the text */
    void registry_publish_sql (const char *msg);
    /* a reader: copies up to max_rows rows, each as one publication left it; returns the number copied */
    std::size_t registry_stats_snapshot (session_stat_row *rows, std::size_t max_rows);

    /* an administrative kill of tran_index: its driver session, if it is one, reads the end of its connection
     * and ends as when its client leaves.  False when no driver session has the transaction. */
    bool registry_shutdown_session (int tran_index);

    /* KEEP_CONNECTION=AUTO, called by the session thread only.  A session that waits for a request at a
     * boundary where it may leave its client (no transaction, no holdable cursor, no XA prepare, no callback
     * resource) is idle; a handoff the full server refused or a broker reset yields an idle session, which then
     * closes the connection and keeps its server session for the client's next connection. */
    bool registry_auto_enable (std::uint32_t token, int wake_fd);
    /* the session waits for a request at such a boundary */
    void registry_auto_ready (void);
    /* a request header arrived; false when the session was yielded first, and the request must not run */
    bool registry_auto_begin_request (void);
    bool registry_auto_is_yielded (void);
    /* a broker reset asked this session to yield */
    bool registry_auto_is_reset (void);
    /* the session yielded and its broker's HA idle close refuses its type (ADR 0096) */
    bool registry_auto_is_ha_close (void);
    /* the connection ends; true when a yield ended it and the session is kept (AUTO) */
    bool registry_auto_finish (void);
    /* the session yields by itself, for its memory: its retirement keeps it as a yield does */
    void registry_auto_reclaim (void);

    /* Request execution bracket for safe CANCEL gating: handle_cancel interrupts only while
     * executing is true or the last request left an upload open, and registry_request_end clears
     * executing and, unless an upload stays open, the interrupt the session's cancel set atomically under
     * the binding mutex before sending the reply. */
    void registry_request_begin (void);
    void registry_request_end (int tran_index, bool upload_open);

    /* csql's histogram (;.hist / ;.dump_hist): the session's server statistics at each driver request, and the
     * requests of the client half (a stub of network_interface_cl, by its request id) */
    void registry_histogram_request_begin (void);
    void registry_histogram_request_end (void);
    void registry_histogram_stub_begin (int request);
    void registry_histogram_stub_end (void);
    enum class histogram_command { control, clear, dump, dump_clear };
    int registry_histogram_command (histogram_command command, const char *argument, FILE *out);
#endif
  }				/* namespace adoption */
}				/* namespace cubconn */

#endif /* _ADOPTION_HPP_ */
