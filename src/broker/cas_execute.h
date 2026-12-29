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
 * cas_execute.h -
 */

#ifndef	_CAS_EXECUTE_H_
#define	_CAS_EXECUTE_H_

#ident "$Id$"

#include "cas_common_execute.h"


extern int ux_check_connection (void);
extern int ux_database_connect (char *db_name, char *db_user, char *db_passwd, char **db_err_msg);
#if defined (SERVER_MODE)
extern void ux_adopted_identity_record (const char *db_name, const char *db_user, const char *db_passwd);
extern void ux_adopted_password_forget (void);
#endif
extern int ux_database_reconnect (void);
extern int ux_is_database_connected (void);
extern void ux_reset_executed (void);
extern bool ux_executed_may_write (void);
extern void ux_stmt_cache_keep (T_SRV_HANDLE * srv_handle);
extern void ux_stmt_cache_lend_to_routines (void);
extern int ux_prepare (char *sql_stmt, int flag, char auto_commit_mode, T_NET_BUF * ne_buf, T_REQ_INFO * req_info,
		       unsigned int query_seq_num, int replace_rule_idx);
extern int ux_end_tran (int tran_type, bool reset_con_status, bool ddl_audit_log);
extern int ux_end_session (void);
extern int ux_get_row_count (T_NET_BUF * net_buf);
extern int ux_get_last_insert_id (T_NET_BUF * net_buf);
extern int ux_auto_commit (T_NET_BUF * CAS_FN_ARG_NET_BUF, T_REQ_INFO * CAS_FN_ARG_REQ_INFO);
extern int ux_execute (T_SRV_HANDLE * srv_handle, char flag, int max_col_size, int max_row, int argc, void **argv,
		       T_NET_BUF *, T_REQ_INFO * req_info, CACHE_TIME * clt_cache_time, int *clt_cache_reusable);
extern void ux_get_tran_setting (int *lock_wait, int *isol_level);
extern int ux_set_isolation_level (int isol_level, T_NET_BUF * net_buf);
extern void ux_set_lock_timeout (int lock_timeout);
extern void ux_set_cas_change_mode (int mode, T_NET_BUF * net_buf);
extern int ux_fetch (T_SRV_HANDLE * srv_handle, int cursor_pos, int fetch_count, char fetch_flag, int result_set_index,
		     T_NET_BUF * net_buf, T_REQ_INFO * req_info);
extern int ux_oid_get (int argc, void **argv, T_NET_BUF * net_buf);
extern int ux_cursor (int srv_h_id, int offset, int origin, T_NET_BUF * net_buf);
extern void ux_database_shutdown (bool request_server);
extern int ux_get_class_num_objs (char *class_name, int flag, T_NET_BUF * net_buf);
extern void ux_col_get (DB_COLLECTION * col, char col_type, char ele_type, DB_DOMAIN * ele_domain, T_NET_BUF * net_buf);
extern void ux_col_size (DB_COLLECTION * col, T_NET_BUF * net_buf);
extern int ux_col_set_drop (DB_COLLECTION * col, DB_VALUE * ele_val, T_NET_BUF * net_buf);
extern int ux_col_set_add (DB_COLLECTION * col, DB_VALUE * ele_val, T_NET_BUF * net_buf);
extern int ux_col_seq_drop (DB_COLLECTION * col, int index, T_NET_BUF * net_buf);
extern int ux_col_seq_insert (DB_COLLECTION * col, int index, DB_VALUE * ele_val, T_NET_BUF * net_buf);
extern int ux_col_seq_put (DB_COLLECTION * col, int index, DB_VALUE * ele_val, T_NET_BUF * net_buf);
extern char get_set_domain (DB_DOMAIN * col, int *precision, short *scale, char *db_type, char *charset);
extern int ux_next_result (T_SRV_HANDLE * srv_h_id, char flag, T_NET_BUF * net_buf, T_REQ_INFO * req_info);
extern int ux_execute_all (T_SRV_HANDLE * srv_handle, char flag, int max_col_size, int max_row, int argc, void **argv,
			   T_NET_BUF * net_buf, T_REQ_INFO * req_info, CACHE_TIME * clt_cache_time,
			   int *clt_cache_reusable);
extern int ux_execute_array (T_SRV_HANDLE * srv_h_id, int argc, void **argv, T_NET_BUF * net_buf,
			     T_REQ_INFO * req_info);
extern int ux_execute_batch (int argc, void **argv, T_NET_BUF * net_buf, T_REQ_INFO * req_info, char auto_commit_mode);
extern void ux_log_unexecuted_statements (T_SRV_HANDLE * srv_handle, const char *func_name, int ret_code);
extern int ux_cursor_update (T_SRV_HANDLE * srv_handle, int cursor_pos, int argc, void **argv, T_NET_BUF * net_buf);
extern void ux_cursor_close (T_SRV_HANDLE * srv_handle);
extern int ux_oid_put (int argc, void **argv, T_NET_BUF * net_buf);
extern int ux_change_begin (void);
extern void ux_change_undo (int error);
extern int make_bind_value (int num_bind, int argc, void **argv, DB_VALUE ** ret_val, T_NET_BUF * net_buf,
			    char desired_type, bool typed_null);
extern int ux_get_attr_type_str (char *class_name, char *attr_name, T_NET_BUF * net_buf, T_REQ_INFO *);
extern int ux_get_query_info (int srv_h_id, char info_type, T_NET_BUF * net_buf);
extern int ux_get_parameter_info (int srv_h_id, T_NET_BUF * net_buf);
extern void ux_get_default_setting (void);
extern void ux_set_default_setting (void);
extern int ux_restore_session_state (bool is_reused_session);
extern void ux_end_resend_window (void);
extern void ux_record_session_restore (void);
extern bool ux_is_resent_tran_setting (int param_name, int value);
extern void ux_keep_tran_setting (int param_name, int value);
extern int ux_check_object (DB_OBJECT * obj, T_NET_BUF * net_buf);
extern int ux_schema_info (int schema_type, char *arg1, char *arg2, char *arg3, char flag, T_NET_BUF * net_buf,
			   T_REQ_INFO * req_info, unsigned int query_seq_num);
extern int ux_execute_call (T_SRV_HANDLE * srv_handle, char flag, int max_col_size, int max_row, int argc, void **argv,
			    T_NET_BUF * net_buf, T_REQ_INFO * req_info, CACHE_TIME * clt_cache_time,
			    int *clt_cache_reusable);
extern void ux_call_info_cp_param_mode (T_SRV_HANDLE * srv_handle, char *param_mode, int num_param);
extern int ux_make_out_rs (DB_BIGINT query_id, T_NET_BUF * net_buf, T_REQ_INFO * req_info);
extern int ux_create_srv_handle_with_method_query_result (DB_QUERY_RESULT * result, int stmt_type, int num_column,
							  DB_QUERY_TYPE * column_info, bool is_holdable);
extern int ux_get_generated_keys (T_SRV_HANDLE * srv_handle, T_NET_BUF * net_buf);
extern SESSION_ID ux_get_session_id (void);
extern void ux_set_session_id (const SESSION_ID session_id);

extern int ux_lobfile_new (int lobfile_type, T_NET_BUF * net_buf);
extern int ux_lobfile_write (DB_VALUE * lobfile_dbval, int64_t offset, int size, char *data, T_NET_BUF * net_buf);
extern int ux_lobfile_read (DB_VALUE * lobfile_dbval, int64_t offset, int size, T_NET_BUF * net_buf);

extern void ux_stream_reset (void);
extern bool ux_stream_is_open (void);
extern bool ux_stream_admits_request (int func_code);
extern bool ux_stream_finds_no_upload (int func_code);
extern void ux_stream_note_status_before (int con_status);
extern void ux_stream_refused_before_server (void);
extern int ux_stream_status_to_restore (void);
extern int ux_stream_init (int stream_kind, char *config, int config_len, bool final, bool auto_commit, char *data,
			   int data_len, T_NET_BUF * net_buf, T_REQ_INFO * req_info);
extern int ux_stream_send_data (char *data, int data_len, T_NET_BUF * net_buf, T_REQ_INFO * req_info);
extern int ux_stream_end (char *data, int data_len, T_NET_BUF * net_buf, T_REQ_INFO * req_info);
extern int ux_stream_abort (T_NET_BUF * net_buf, T_REQ_INFO * req_info);
extern int ux_stream_read_open (int stream_kind, char *config, int config_len, int first_max, char flags,
				T_NET_BUF * net_buf, T_REQ_INFO * req_info);
extern int ux_stream_read (INT64 handle, int max, char flags, T_NET_BUF * net_buf, T_REQ_INFO * req_info);
extern int ux_stream_release (INT64 handle, bool auto_commit, T_NET_BUF * net_buf, T_REQ_INFO * req_info);
extern int ux_internal_lob_read (int count, void **locator_args, bool auto_commit, T_NET_BUF * net_buf,
				 T_REQ_INFO * req_info);
extern void ux_stream_result_set_commit (T_REQ_INFO * req_info);

extern int get_tuple_count (T_SRV_HANDLE * srv_handle);

#endif /* _CAS_EXECUTE_H_ */
