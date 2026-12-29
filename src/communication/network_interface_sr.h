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
 *      network_interface_sr.h -Definitions for server network support.
 */

#ifndef _NETWORK_INTERFACE_SR_H_
#define _NETWORK_INTERFACE_SR_H_

#ident "$Id$"

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "file_io.h"
#include "log_comm.h"
#include "log_writer.h"
#include "method_scan.hpp"
#include "query_list.h"
#include "thread_compat.hpp"
#include "tsc_timer.h"

// forward definitions
struct qfile_list_id;
struct execution_info;

/* What an execution logs about itself, as sqmgr_execute_query () does: slow query trace, many ioreads, extend pages */
typedef struct net_exec_log NET_EXEC_LOG;
struct net_exec_log
{
  int trace_level;
  int trace_slow_msec;
  int trace_ioreads;
  UINT64 *base_stats;
  TSC_TICKS start_tick;
};

extern int net_exec_log_start (THREAD_ENTRY * thread_p, NET_EXEC_LOG * exec_log);
extern void net_exec_log_error (THREAD_ENTRY * thread_p, const struct execution_info *info, int error_code);
extern int net_exec_log_end (THREAD_ENTRY * thread_p, NET_EXEC_LOG * exec_log, struct execution_info *info,
			     int bind_count, const DB_VALUE * binds, char **queryinfo_string,
			     int *queryinfo_string_length);
extern void net_exec_log_free (NET_EXEC_LOG * exec_log);

extern TRAN_STATE abort_tran_on_error (THREAD_ENTRY * thread_p, TRAN_STATE tran_state, int *errid, bool aborted);
extern TRAN_STATE return_error_to_client (THREAD_ENTRY * thread_p, unsigned int rid);
extern int server_ping_with_handshake (THREAD_ENTRY * thread_p, unsigned int rid, char *request, int reqlen);

#if defined(ENABLE_UNUSED_FUNCTION)
#endif
extern struct qfile_list_id *sqmgr_execute_query_inprocess (THREAD_ENTRY * thread_p, const XASL_ID * xasl_id,
							    QUERY_ID * query_id, int dbval_count, DB_VALUE * dbvals,
							    QUERY_FLAG * flag, CACHE_TIME * client_cache_time,
							    CACHE_TIME * server_cache_time, int query_timeout,
							    char **query_info, int *query_info_length);

extern int xs_receive_data_from_client (THREAD_ENTRY * thread_p, char **area, int *datasize);
extern int xs_receive_data_from_client_with_timeout (THREAD_ENTRY * thread_p, char **area, int *datasize, int timeout);

extern void tm_restart_event_handler (unsigned int, char *, int);

extern int xcallback_console_print (THREAD_ENTRY * thread_p, char *print_str);

extern int xio_send_user_prompt_to_client (THREAD_ENTRY * thread_p, FILEIO_REMOTE_PROMPT_TYPE prompt_id,
					   const char *buffer, const char *failure_prompt, int range_low,
					   int range_high, const char *secondary_prompt, int reprompt_value);
extern int xlog_send_log_pages_to_client (THREAD_ENTRY * thread_p, char *logpb_area, int area_size, LOGWR_MODE mode);
extern int xlog_serve_log_pages (THREAD_ENTRY * thread_p, int fd, LOG_PAGEID first_pageid, LOGWR_MODE mode);
extern int xlog_get_page_request_with_reply (THREAD_ENTRY * thread_p, LOG_PAGEID * fpageid_ptr, LOGWR_MODE * mode_ptr,
					     int timeout);

/* external storage supports */

extern void net_server_request_begin (THREAD_ENTRY * thread_p, int request);
extern bool net_server_request_needs_dba (int request);
extern bool net_server_request_is_refused (THREAD_ENTRY * thread_p, int request);
extern void net_server_wakeup_workers (THREAD_ENTRY * thread_p, int tran_index, int client_id);
extern void net_server_wakeup_suspended (THREAD_ENTRY * thread_p, int tran_index, int client_id);
extern int net_server_active_workers (THREAD_ENTRY * thread_p, void *arg, int tran_index, int client_id);
extern int net_server_conn_down (THREAD_ENTRY * thread_p, int tran_index);
extern void net_cleanup_server_queues (unsigned int rid);






extern void ssession_interrupt_attached_threads (THREAD_ENTRY * thread_p, void *session);
extern void ssession_destroy_attached_sessions (THREAD_ENTRY * thread_p, void *session, int client_id);

/* shared byte-stream transport, both directions (COPY, internal-LOB, ...) */
extern int xstream_from_init (THREAD_ENTRY * thread_p, int stream_kind, int flags, const char *config, int config_len,
			      const char *data, int data_len, INT64 * count, bool * ends_unit_of_work);
extern int xstream_send_data (THREAD_ENTRY * thread_p, const char *data, int data_len);
extern int xstream_end (THREAD_ENTRY * thread_p, const char *data, int data_len, INT64 * count);
extern int xstream_abort (THREAD_ENTRY * thread_p);
extern int xstream_read_open (THREAD_ENTRY * thread_p, int stream_kind, const char *config, int config_len,
			      int first_max, int flags, char *buf, int *nread, int *reply_flags, INT64 * handle);
extern int xstream_read (THREAD_ENTRY * thread_p, INT64 handle, int max, int flags, char *buf, int *nread,
			 int *reply_flags);
extern int xstream_release (THREAD_ENTRY * thread_p, INT64 handle);
/* END of an internal LOB DML stream, whose statement runs inside it */
extern int xinternal_lob_dml_end (THREAD_ENTRY * thread_p, const char *data, int data_len, INT64 * count);


/* CDC, served on a fold session (cas_csql.cpp); a reply buffer holds CDC_REPLY_SIZE_MAX aligned bytes */
#define CDC_REPLY_SIZE_MAX (OR_INT_SIZE * 3 + OR_LOG_LSA_ALIGNED_SIZE + OR_INT64_SIZE + MAX_ALIGNMENT)
extern int xcdc_start_session (THREAD_ENTRY * thread_p, char *request, int reqlen, char *reply, int *reply_size_p);
extern int xcdc_find_lsa (THREAD_ENTRY * thread_p, char *request, int reqlen, char *reply, int *reply_size_p);
extern int xcdc_get_loginfo_metadata (THREAD_ENTRY * thread_p, char *request, int reqlen, char *reply,
				      int *reply_size_p);
extern int xcdc_get_loginfo (THREAD_ENTRY * thread_p, const char **loginfo_p, int *loginfo_size_p);
extern int xcdc_end_session (THREAD_ENTRY * thread_p, char *reply, int *reply_size_p);

/* flashback */
extern int xflashback_get_summary (THREAD_ENTRY * thread_p, char *request, int reqlen, char **area_p, int *area_size_p);
extern int xflashback_get_loginfo (THREAD_ENTRY * thread_p, char *request, int reqlen, char **area_p, int *area_size_p);

/* PL */

/* memmon */

/* tdes */

/* file manager */
#if !defined(NDEBUG)
#endif

#endif /* _NETWORK_INTERFACE_SR_H_ */
