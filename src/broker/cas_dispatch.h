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
 * cas_dispatch.h - the CAS request dispatch (extracted from cas.c, stage B1)
 */

#ifndef _CAS_DISPATCH_H_
#define _CAS_DISPATCH_H_

#include "cas_common_function.h"
#include "cas_common_vars.h"	/* CAS_TLS, T_REQ_INFO */
#include "cas_net_buf.h"
#include "cas_network.h"	/* MSG_HEADER */
#include "cas_protocol.h"	/* MAX_HA_DBINFO_LENGTH */
#include "porting.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* one full request: header read, dispatch through server_fn_table, reply.
 * Serves both the cub_cas process loop and the in-server CAS speaker. */
  extern FN_RETURN cas_process_request (SOCKET sock_fd, T_NET_BUF * net_buf, T_REQ_INFO * req_info, SOCKET srv_sock_fd);
  extern void cas_request_body_final (void);

/* the shard reconnect cluster (moved from cas.c; cas.c's main loop and
 * process_request share this state) */
  extern CAS_TLS char cas_db_name[MAX_HA_DBINFO_LENGTH];
  extern CAS_TLS char cas_db_user[SRV_CON_DBUSER_SIZE];
  extern CAS_TLS char cas_db_passwd[SRV_CON_DBPASSWD_SIZE];
  extern int net_read_process (SOCKET proxy_sock_fd, MSG_HEADER * client_msg_header, T_REQ_INFO * req_info);
  extern void set_db_connection_info (void);
  extern void clear_db_connection_info (void);
  extern bool need_database_reconnect (void);

#ifdef __cplusplus
}
#endif

#if defined (SERVER_MODE)
/* cas_server_support.cpp: the environment the folded speaker expects */
extern void cas_server_speaker_boot_init (const char *db_name);
extern void cas_server_session_slot_begin (int client_type, int client_version, const char *driver_info,
					   const char *broker, const char *client_ip,
					   const cubconn::adoption::session_config * config);
/* the user the session's db_info names: SQL_LOG_USER is decided, and the crash handler writes it */
extern void cas_server_session_user (const char *db_user);
/* what the crash handler writes of the session: its id and transaction, and the statement it compiles or
 * executes from cas_server_crash_sql_begin to cas_server_crash_sql_end */
extern void cas_server_crash_slot_session (unsigned int session_id, int tran_index);
extern void cas_server_crash_sql_begin (const char *sql, int sql_size, const char *bind, int bind_size,
					bool framed);
extern void cas_server_crash_sql_end (void);
/* true, with the error set, when the crash block record refuses the statement, which is then neither compiled nor
 * shown to the crash handler: framed, execute_batch's request of sql_size bytes; else the bytes before the
 * statement's first NUL, at most sql_size */
extern bool cas_server_crash_blocked (const char *sql, int sql_size, bool framed);
/* the session takes the configuration its broker sent since it last took one, if any */
extern void cas_server_session_config_take (void);
/* takes the session's index among its broker's SQL, slow and DDL log files; -1 when it cannot */
extern int cas_server_session_log_begin (void);
extern void cas_server_session_slot_end (void);
extern int cas_server_access_log (struct timeval *start_time, int client_ip_addr, char *dbname, char *dbuser,
				  int log_type);
extern int cas_server_acl_check (int broker_shm_key, char *dbname, char *dbuser, const unsigned char *address);
/* the session memory against its broker's APPL_SERVER_MAX_SIZE and APPL_SERVER_MAX_SIZE_HARD_LIMIT */
extern void cas_server_memory_request_begin (int func_code, const T_NET_BUF * net_buf);
extern void cas_server_memory_loop_end (void);
extern bool cas_server_memory_hard_reply (T_NET_BUF * net_buf);
extern bool cas_server_memory_reclaim_due (void);
extern bool cas_server_memory_over_soft (void);
extern bool cas_server_memory_near_soft (void);
extern bool cas_server_memory_refuses_statement (int func_code);
#endif

#endif /* _CAS_DISPATCH_H_ */
