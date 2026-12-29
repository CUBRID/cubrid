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
 * driver_session.hpp - adopted driver connection session thread (stage B1)
 *
 * One dedicated thread per adopted driver connection runs the CAS session
 * sequence in-process (B1-D1/D2): thread-manager ritual, client session
 * context bracket for the connection's lifetime, socketless conn entry, boot
 * with the credentials from the peeked db_info, session adoption, the CAS
 * connect reply (with the session's cancel token in the pid slot, #117
 * D4), then the request loop.  Faithful translation of cas_common_main.c's
 * per-connection sequence; the CAS process becomes a server thread.
 */

#ifndef _DRIVER_SESSION_HPP_
#define _DRIVER_SESSION_HPP_

#if !defined (SERVER_MODE)
#error driver_session.hpp is a SERVER_MODE header
#endif

#include "adoption.hpp"
#include "connection_defs.h"

#include <cstdint>
#include <string>

namespace cubconn
{
  namespace adoption
  {
    /* parsed db_info packet (cas_parse_db_info translation) */
    struct driver_conn_info
    {
      char db_name[33];
      char db_user[33];
      char db_passwd[33];
      char url[513];
      char session_id[20];
      char driver_version[20];	/* empty when the driver sent none */
      char client_host[CUB_MAXHOSTNAMELEN];	/* csql's host; empty when it sent none */
      bool is_health_check;
    };

    /* pure helpers, unit-testable without a live server */

    /* parse a V12 db_info packet (DRIVER_DB_INFO_SIZE bytes); returns
     * NO_ERROR or ER_FAILED on malformed input */
    int parse_db_info (const char *buf, std::size_t len, driver_conn_info &out);

    /* driver protocol version from the 10-byte header; returns -1 when the
     * header does not carry the V1+ protocol indicator (pre-9.0 dialects are
     * not carried over, #116 D3) */
    int parse_driver_protocol (const char (&driver_header)[DRIVER_HEADER_SIZE]);

    /* the DB_CLIENT_TYPE a CAS of a broker with this ACCESS_MODE and REPLICA_ONLY connected as
     * (ux_database_connect) */
    int synthesize_client_type (int access_mode, int replica_only);

    /* The client type and HA state combinations xtran_should_connection_reset closes at a transaction boundary,
     * and a replica-only broker on a server that is no replica, are refused when the session is established.
     * ha_state is an HA_SERVER_STATE.  Returns NULL to admit, else the reason. */
    const char *admission_check (int client_type, int ha_state, bool is_replica_server, bool repl_delayed);

    /* build the V4+ CAS connect reply (36 payload bytes + 4-byte length
     * prefix + 4-byte cas_info = 44 bytes total).  session_20b is the
     * DRIVER_SESSION_SIZE driver session blob.  Returns bytes written. */
    std::size_t build_connect_reply (std::uint32_t token, std::int32_t slot_idx,
				     const char (&broker_info)[DRIVER_BROKER_INFO_SIZE],
				     const char *session_20b, char *out, std::size_t out_size);

    /* everything a session thread needs from the handoff */
    struct session_params
    {
      int client_fd;
      std::uint32_t token;
      std::int32_t slot_idx;
      std::uint32_t client_ip;	/* network byte order */
      std::uint16_t client_port;
      char broker_info[DRIVER_BROKER_INFO_SIZE];
      char driver_header[DRIVER_HEADER_SIZE];
      char db_info[DRIVER_DB_INFO_SIZE];
      bool keep_con_auto;	/* the broker's KEEP_CONNECTION is AUTO */
      std::int64_t wait_deadline = 0;	/* the handoff's: when the connection stops waiting for a seat, 0 never */
      bool direct = false;	/* DIRECT_CONNECT session: no broker slot, no CAS logs, no broker ACL */
      bool remote = false;	/* a direct session whose socket cub_master handed over */
      bool peer_near = true;	/* the peer is this host or an HA node: what the admission by address asks */
      int client_type;		/* the DB_CLIENT_TYPE of the broker's ACCESS_MODE and REPLICA_ONLY */
      CSS_FOLD_SEAT seat = CSS_FOLD_SEAT_RULE;	/* the seat the adoption took (css_increment_num_conn_fold) */
      session_config config;	/* the broker's conf for the session */
      std::string broker_name;	/* the broker that hands the connection over */
      std::string server_name;	/* this server's database name */
    };

    /* A session thread's thread entry, claimed when the thread is made and kept for its life (NULL when none could be
     * claimed); cleared between two sessions; retired when the thread ends. */
    cubthread::entry *driver_session_thread_begin (void);
    void driver_session_thread_reset (cubthread::entry *entry_p);
    void driver_session_thread_trim_idle (void);
    void driver_session_thread_end (cubthread::entry *entry_p);

    /* the end of any other thread that claimed an entry itself (a control channel, an HA group, an applier's or an
     * unloader's thread): what a worker gives back at the end of its task and of its thread */
    void server_thread_end (cubthread::entry *entry_p);

    /* session thread body on the thread's entry; owns client_fd and signs off via
     * registry_session_finished (token) on every exit path, also when entry_p is NULL */
    void driver_session_run (session_params params, cubthread::entry *entry_p);

    /* run body as the client of a session of this server that has no socket (a log applier); the calling
     * thread has its thread entry */
    int internal_session_run (int client_type, const char *program_name, const char *db_name, int (*body) (void *),
			      void *arg);

    /* the same session begun and ended apart, on one thread (a log applier's worker); begin leaves nothing to end
     * when it fails */
    struct internal_session;
    int internal_session_begin (int client_type, const char *program_name, const char *db_name,
				internal_session **session);
    void internal_session_end (internal_session *session);
  }				/* namespace adoption */
}				/* namespace cubconn */

#endif /* _DRIVER_SESSION_HPP_ */
