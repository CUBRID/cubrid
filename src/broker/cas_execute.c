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
 * cas_execute.c -
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

#if defined(WINDOWS)
#include <winsock2.h>
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <process.h>
#else /* WINDOWS */
#include <unistd.h>
#include <fcntl.h>
#include <sys/time.h>
#endif /* WINDOWS */
#include <assert.h>

#include "cas_common.h"
#include "cas_common_execute.h"
#include "cas_util.h"
#include "cas_log.h"
#include "release_string.h"
#include "perf_monitor.h"
#include "transaction_cl.h"
#include "work_space.h"
#include "ddl_log.h"

#include "cas.h"
#include "cas_common_main.h"
#include "cas_execute.h"
#include "boot_cl.h"
#include "cas_schema_info.h"
#include "cas_str_like.h"
#include "broker_filename.h"
#include "cas_sql_log2.h"
#include "tz_support.h"
#include "intl_support.h"
#include "language_support.h"
#include "unicode_support.h"
#include "authenticate.h"
#include "trigger_manager.h"
#include "system_parameter.h"
#include "schema_manager.h"
#include "object_representation.h"
#include "connection_defs.h"	/* DB_HS_* (the only surface used here); connection_cl.h is CS-only */
#include "db_set_function.h"
#include "dbi.h"
#include "parse_tree.h"
#include "db_stmt_cache.hpp"
#include "dbtype.h"
#include "memory_alloc.h"
#include "object_primitive.h"
#include "db_session.h"
#include "optimizer.h"
#include "method_callback.hpp"
#include "jsp_cl.h"
#include "sp_catalog.hpp"
#include "cas_optimization.h"
#include "cas_db_inc.h"
#include "cas_common_vars.h"
#include "internal_lob_marker.h"
#include "internal_lob_stream_kind.h"
#include "query_replace.h"
#include "network_interface_cl.h"
#include "stream_client.h"
#include "stream_session.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"


#if defined (SUPPRESS_STRLEN_WARNING)
#define strlen(s1)  ((int) strlen(s1))
#endif /* defined (SUPPRESS_STRLEN_WARNING) */

#define CHANGE_SAVEPOINT_NAME "cHANGEoFrEQUEST"

#define QUERY_BUFFER_MAX                4096

#define FK_INFO_SORT_BY_PKTABLE_NAME	1
#define FK_INFO_SORT_BY_FKTABLE_NAME	2
#define DBLINK_HINT                     "DBLINK"

#define CLASS_UNIQUE_NAME_EXPR(is_system_class_expr, owner_name_expr, class_name_expr) \
  "CASE " \
    "WHEN (" is_system_class_expr ") = 'NO' OR " owner_name_expr " = '" AU_INFORMATION_SCHEMA_USER_NAME "' " \
      "THEN LOWER (" owner_name_expr ") || '.' || " class_name_expr " " \
    "ELSE " class_name_expr " " \
  "END"

#if !defined(WINDOWS)
#define STRING_APPEND(buffer_p, avail_size_holder, ...) \
  do {                                                          \
    if (avail_size_holder > 0) {                                \
      int n = snprintf (buffer_p, avail_size_holder, __VA_ARGS__);	\
      if (n > 0)        {                                       \
        if (n < avail_size_holder) {                            \
          buffer_p += n; avail_size_holder -= n;                \
        } else {                                                \
          buffer_p += (avail_size_holder - 1); 			\
	  avail_size_holder = 0; 				\
        }                                                       \
      }                                                         \
    }								\
  } while (0)
#else /* !WINDOWS */
#define STRING_APPEND(buffer_p, avail_size_holder, ...) \
  do {                                                          \
    if (avail_size_holder > 0) {                                \
      int n = _snprintf (buffer_p, avail_size_holder, __VA_ARGS__);	\
      if (n < 0 || n >= avail_size_holder) {                    \
        buffer_p += (avail_size_holder - 1);                    \
        avail_size_holder = 0;                                  \
        *buffer_p = '\0';                                       \
      } else {                                                  \
        buffer_p += n; avail_size_holder -= n;                  \
      }                                                         \
    }                                                           \
  } while (0)
#endif /* !WINDOWS */

#define IS_NULL_CAS_TYPE(cas_type) ((cas_type) == CCI_U_TYPE_NULL)

typedef int (*T_FETCH_FUNC) (T_SRV_HANDLE *, int, int, char, int, T_NET_BUF *, T_REQ_INFO *);

typedef struct t_priv_table T_PRIV_TABLE;
struct t_priv_table
{
  char *class_name;
  char priv;
  char grant;
};

typedef struct t_class_table T_CLASS_TABLE;
struct t_class_table
{
  char *class_name;
  short class_type;
};

typedef struct t_attr_table T_ATTR_TABLE;
struct t_attr_table
{
  const char *class_name;
  const char *attr_name;
  const char *source_class;
  int precision;
  short scale;
  short attr_order;
  void *default_val;
  unsigned char domain;
  short codeset;		/* physical codeset of a character column, -1 otherwise */
  char indexed;
  char non_null;
  char shared;
  char unique;
  char set_domain;
  char is_key;
  const char *comment;
};

extern void set_query_timeout (T_SRV_HANDLE * srv_handle, int query_timeout);

#define CAS_BIND_INLINE 8	/* bind values of an execute kept on its stack */
static int make_bind_value_into (int num_bind, int argc, void **argv, DB_VALUE * inline_values, int inline_cap,
				 DB_VALUE ** ret_val, T_NET_BUF * net_buf, char desired_type, bool typed_null);
static int netval_to_dbval (void *type, void *value, DB_VALUE * db_val, T_NET_BUF * net_buf, char desired_type,
			    bool typed_null);
static DB_TYPE netval_null_type (char u_type);
static DB_DOMAIN *column_domain (DB_QUERY_TYPE * col, const T_QUERY_RESULT * q_result, int col_idx,
				 T_BROKER_VERSION client_version);
static bool column_types_vary (const T_QUERY_RESULT * q_result, T_BROKER_VERSION client_version);
static void note_internal_lob_upload_tokens (T_SRV_HANDLE * srv_handle, DB_VALUE * values, int count);
static void keep_internal_lob_uploads_for_retry (T_SRV_HANDLE * srv_handle);
static int check_internal_lob_content_binds (DB_SESSION * session, int stmt_id, int num_bind, void **argv,
					     DB_VALUE * values);
static INT64 internal_lob_upload_token (DB_VALUE * value);
static int cur_tuple (T_QUERY_RESULT * q_result, int max_col_size, char sensitive_flag, DB_OBJECT * obj,
		      T_NET_BUF * net_buf);
static int dbval_to_net_buf (DB_VALUE * val, T_NET_BUF * net_buf, char fetch_flag, int max_col_size,
			     char column_type_flag);
static void dbobj_to_casobj (DB_OBJECT * obj, T_OBJECT * cas_obj);
static void casobj_to_dbobj (T_OBJECT * cas_obj, DB_OBJECT ** obj);
static void dblobfile_to_caslobfile (DB_VALUE * lobfile, T_LOB_HANDLE * cas_lobfile);
static void caslobfile_to_dblobfile (T_LOB_HANDLE * cas_lobfile, DB_VALUE * lobfile);
static int get_attr_name (DB_OBJECT * obj, char ***ret_attr_name);
static int get_attr_name_from_argv (int argc, void **argv, char ***ret_attr_name);
static int oid_attr_info_set (T_NET_BUF * net_buf, DB_OBJECT * obj, int num_attr, char **attr_name);
static int oid_data_set (T_NET_BUF * net_buf, DB_OBJECT * obj, int attr_num, char **attr_name);
static int prepare_column_list_info_set (DB_SESSION * session, char prepare_flag, T_QUERY_RESULT * q_result,
					 T_NET_BUF * net_buf, T_BROKER_VERSION client_version);
static void set_column_info (T_NET_BUF * net_buf, char ut, short scale, int prec, char charset, const char *col_name,
			     const char *attr_name, const char *class_name, DB_ATTRIBUTE * attr,
			     T_BROKER_VERSION client_version);

/*
  fetch_xxx prototype:
  fetch_xxx(T_SRV_HANDLE *, int cursor_pos, int fetch_count, char fetch_flag,
	    int result_set_idx, T_NET_BUF *);
*/

static int fetch_result (T_SRV_HANDLE *, int, int, char, int, T_NET_BUF *, T_REQ_INFO *);
static int fetch_class (T_SRV_HANDLE *, int, int, char, int, T_NET_BUF *, T_REQ_INFO *);
static int fetch_attribute (T_SRV_HANDLE *, int, int, char, int, T_NET_BUF *, T_REQ_INFO *);
static int cas_copy_peeked_string (const DB_VALUE * value, char *buf, size_t buf_size);
static int fetch_method (T_SRV_HANDLE *, int, int, char, int, T_NET_BUF *, T_REQ_INFO *);
static int fetch_methfile (T_SRV_HANDLE *, int, int, char, int, T_NET_BUF *, T_REQ_INFO *);
static int fetch_constraint (T_SRV_HANDLE *, int, int, char, int, T_NET_BUF *, T_REQ_INFO *);
static int fetch_trigger (T_SRV_HANDLE *, int, int, char, int, T_NET_BUF *, T_REQ_INFO *);
static int fetch_privilege (T_SRV_HANDLE *, int, int, char, int, T_NET_BUF *, T_REQ_INFO *);
static int fetch_foreign_keys (T_SRV_HANDLE *, int, int, char, int, T_NET_BUF *, T_REQ_INFO *);
static int fetch_not_supported (T_SRV_HANDLE *, int, int, char, int, T_NET_BUF *, T_REQ_INFO *);

static void add_res_data_bytes (T_NET_BUF * net_buf, const char *str, int size, unsigned char ext_type, int *net_size);
static void add_res_data_string (T_NET_BUF * net_buf, const char *str, int size, unsigned char ext_type,
				 unsigned char charset, int *net_size);
static void add_res_data_string_safe (T_NET_BUF * net_buf, const char *str, unsigned char ext_type,
				      unsigned char charset, int *net_size);
static void add_res_data_int (T_NET_BUF * net_buf, int value, unsigned char ext_type, int *net_size);
static void add_res_data_bigint (T_NET_BUF * net_buf, DB_BIGINT value, unsigned char ext_type, int *net_size);
static void add_res_data_short (T_NET_BUF * net_buf, short value, unsigned char ext_type, int *net_size);
static void add_res_data_float (T_NET_BUF * net_buf, float value, unsigned char ext_type, int *net_size);
static void add_res_data_double (T_NET_BUF * net_buf, double value, unsigned char ext_type, int *net_size);
static void add_res_data_timestamp (T_NET_BUF * net_buf, short yr, short mon, short day, short hh, short mm, short ss,
				    unsigned char ext_type, int *net_size);
static void add_res_data_timestamptz (T_NET_BUF * net_buf, short yr, short mon, short day, short hh, short mm, short ss,
				      char *tz_str, unsigned char ext_type, int *net_size);
static void add_res_data_datetime (T_NET_BUF * net_buf, short yr, short mon, short day, short hh, short mm, short ss,
				   short ms, unsigned char ext_type, int *net_size);
static void add_res_data_datetimetz (T_NET_BUF * net_buf, short yr, short mon, short day, short hh, short mm, short ss,
				     short ms, char *tz_str, unsigned char ext_type, int *net_size);
static void add_res_data_time (T_NET_BUF * net_buf, short hh, short mm, short ss, unsigned char ext_type,
			       int *net_size);
static void add_res_data_date (T_NET_BUF * net_buf, short yr, short mon, short day, unsigned char ext_type,
			       int *net_size);
static void add_res_data_object (T_NET_BUF * net_buf, T_OBJECT * obj, unsigned char ext_type, int *net_size);
static void add_res_data_lobfile_handle (T_NET_BUF * net_buf, T_LOB_HANDLE * lobfile, unsigned char ext_type,
					 int *net_size);
static void trigger_event_str (DB_TRIGGER_EVENT trig_event, char *buf);
static void trigger_status_str (DB_TRIGGER_STATUS trig_status, char *buf);
static void trigger_time_str (DB_TRIGGER_TIME trig_time, char *buf);

static int execute_info_set (T_SRV_HANDLE * srv_handle, T_NET_BUF * net_buf, T_BROKER_VERSION client_version,
			     char exec_flag);
static char get_attr_type (DB_OBJECT * obj_p, char *attr_name);

static char *get_domain_str (DB_DOMAIN * domain);

static DB_OBJECT *ux_str_to_obj (char *str);

static int sch_class_info (T_NET_BUF * net_buf, char *class_name, char pattern_flag, char flag, T_SRV_HANDLE *,
			   T_BROKER_VERSION client_version);
static int sch_attr_info (T_NET_BUF * net_buf, char *class_name, char *attr_name, char pattern_flag, char flag,
			  T_SRV_HANDLE *);
static int sch_attr_with_synonym_info (T_NET_BUF * net_buf, char *class_name, char *attr_name, char pattern_flag,
				       char flag, T_SRV_HANDLE *);
static int sch_queryspec (T_NET_BUF * net_buf, char *class_name, T_SRV_HANDLE *);
static void sch_method_info (T_NET_BUF * net_buf, char *class_name, char flag, void **result);
static void sch_methfile_info (T_NET_BUF * net_buf, char *class_name, void **result);
static int sch_superclass (T_NET_BUF * net_buf, char *class_name, char flag, T_SRV_HANDLE * srv_handle);
static void sch_constraint (T_NET_BUF * net_buf, char *class_name, void **result);
static void sch_trigger (T_NET_BUF * net_buf, char *class_name, char flag, void **result);
static int sch_class_priv (T_NET_BUF * net_buf, char *class_name, char pat_flag, T_SRV_HANDLE * srv_handle);
static int sch_attr_priv (T_NET_BUF * net_buf, char *class_name, char *attr_name, char pat_flag,
			  T_SRV_HANDLE * srv_handle);
static int sch_direct_super_class (T_NET_BUF * net_buf, char *class_name, int pattern_flag, T_SRV_HANDLE * srv_handle);
static int sch_imported_keys (T_NET_BUF * net_buf, char *class_name, void **result);
static int sch_exported_keys_or_cross_reference (T_NET_BUF * net_buf, bool find_cross_ref, char *pktable_name,
						 char *fktable_name, void **result);
static int class_type (DB_OBJECT * class_obj);
static int class_attr_info (const char *class_name, DB_ATTRIBUTE * attr, char *attr_pattern, char pat_flag,
			    T_ATTR_TABLE * attr_table);
static int set_priv_table (unsigned int class_priv, char *name, T_PRIV_TABLE * priv_table, int index);
static int sch_query_execute (T_SRV_HANDLE * srv_handle, char *sql_stmt, T_NET_BUF * net_buf);
static int sch_primary_key (T_NET_BUF * net_buf, char *class_name, T_SRV_HANDLE * srv_handle);
static int sch_schemas (T_NET_BUF * net_buf, char *schema_name, char pattern_flag, T_SRV_HANDLE * srv_handle);
static int sch_current_schema (T_NET_BUF * net_buf, T_SRV_HANDLE * srv_handle);
static int sch_procedures (T_NET_BUF * net_buf, char *schema_name, char *sp_name, char pattern_flag, bool is_function,
			   T_SRV_HANDLE * srv_handle);
static int sch_procedure_columns (T_NET_BUF * net_buf, char *schema_name, char *sp_name, char *param_name,
				  char pattern_flag, bool is_function, T_SRV_HANDLE * srv_handle);
static void sch_append_name_condition (char **sql_p, int *avail_size, const char *column, const char *name,
				       bool is_pattern, bool to_upper);
static short constraint_dbtype_to_castype (int db_const_type);

static T_PREPARE_CALL_INFO *make_prepare_call_info (int num_args, int is_first_out);
static int get_num_markers_from_parser (DB_SESSION * session);
static void prepare_call_info_dbval_clear (T_PREPARE_CALL_INFO * call_info);
static int fetch_call (T_SRV_HANDLE * srv_handle, T_NET_BUF * net_buf, T_REQ_INFO * req_info);
#define check_class_chn(s) 0
static int get_client_result_cache_lifetime (DB_SESSION * session, int stmt_id);
static const char *convert_db_value_to_string (DB_VALUE * value, DB_VALUE * value_string);
static void serialize_collection_as_string (DB_VALUE * col, char **out);
static void add_fk_info_before (T_FK_INFO_RESULT * pivot, T_FK_INFO_RESULT * pnew);
static void add_fk_info_after (T_FK_INFO_RESULT * pivot, T_FK_INFO_RESULT * pnew);
static T_FK_INFO_RESULT *add_fk_info_result (T_FK_INFO_RESULT * fk_res, const char *pktable_name,
					     const char *pkcolumn_name, const char *fktable_name,
					     const char *fkcolumn_name, short key_seq,
					     SM_FOREIGN_KEY_ACTION update_action, SM_FOREIGN_KEY_ACTION delete_action,
					     const char *fk_name, const char *pk_name, int sort_by);

static char *get_backslash_escape_string (void);
static bool need_reconnect_on_rctime (void);
static void report_abnormal_host_status (int err_code);
static void ux_database_shutdown_for_reconnect (void);
static void ux_note_executed (int stmt_type);

static int set_host_variables (DB_SESSION * session, int num_bind, DB_VALUE * in_values);
static int check_unexecuted_statements (T_SRV_HANDLE * srv_handle, int batch_no, int num_statements);
static void log_skipped_statements (unsigned int seq_num, const char *func_name, int num_statements);
static bool has_only_queries (DB_SESSION * session);
static int check_result_columns (T_SRV_HANDLE * srv_handle, DB_SESSION * session, char flag, bool may_refuse);
static int compile_and_check_result_columns (T_SRV_HANDLE * srv_handle, DB_SESSION * session, char flag);
static int compile_original_with_values (T_SRV_HANDLE * srv_handle, int num_bind, DB_VALUE * value_list, int num_skip,
					 char flag);
static bool stmt_cache_is_on (void);
static bool stmt_cache_serves (int flag, int replace_rule_idx);
static int stmt_cache_variant (char flag, char auto_commit_mode);
static int stmt_cache_routine_variant (int flag);
static bool stmt_cache_may_keep (DB_SESSION * session);
static DB_SESSION *ux_routine_stmt_cache_take (const char *sql, int flag, int *error);
static void ux_routine_stmt_cache_record (const char *sql, int flag, DB_SESSION * session);
static void ux_routine_stmt_cache_keep (const char *sql, int flag, DB_SESSION * session);
static unsigned char set_extended_cas_type (T_CCI_U_TYPE u_set_type, DB_TYPE db_type);
static short encode_ext_type_to_short (T_BROKER_VERSION client_version, unsigned char cas_type);
static int ux_get_generated_keys_server_insert (T_SRV_HANDLE * srv_handle, T_NET_BUF * net_buf);
static int ux_get_generated_keys_client_insert (T_SRV_HANDLE * srv_handle, T_NET_BUF * net_buf);

static bool do_commit_after_execute (const t_srv_handle & server_handle);
static bool refuse_stream_opened_mid_request (void);
static bool refuse_stream_client_cannot_carry (T_BROKER_VERSION client_version, char flag);
static void ux_stream_give_up_after_error (void);
static void ux_stream_log_open (int stream_kind);
static bool call_value_survives_commit (const T_SRV_HANDLE * srv_handle, char stmt_type);
static bool call_returns_cursor (const T_PREPARE_CALL_INFO * call_info);
static bool call_has_fetchable_output (const T_PREPARE_CALL_INFO * call_info);
static int recompile_statement (T_SRV_HANDLE * srv_handle);

static T_FETCH_FUNC fetch_func[] = {
  fetch_result,			/* query */
  fetch_result,			/* SCH_CLASS */
  fetch_result,			/* SCH_VCLASS */
  fetch_result,			/* SCH_QUERY_SPEC */
  fetch_attribute,		/* SCH_ATTRIBUTE */
  fetch_attribute,		/* SCH_CLASS_ATTRIBUTE */
  fetch_method,			/* SCH_METHOD */
  fetch_method,			/* SCH_CLASS_METHOD */
  fetch_methfile,		/* SCH_METHOD_FILE */
  fetch_class,			/* SCH_SUPERCLASS */
  fetch_class,			/* SCH_SUBCLASS */
  fetch_constraint,		/* SCH_CONSTRAINT */
  fetch_trigger,		/* SCH_TRIGGER */
  fetch_privilege,		/* SCH_CLASS_PRIVILEGE */
  fetch_privilege,		/* SCH_ATTR_PRIVILEGE */
  fetch_result,			/* SCH_DIRECT_SUPER_CLASS */
  fetch_result,			/* SCH_PRIMARY_KEY */
  fetch_foreign_keys,		/* SCH_IMPORTED_KEYS */
  fetch_foreign_keys,		/* SCH_EXPORTED_KEYS */
  fetch_foreign_keys,		/* SCH_CROSS_REFERENCE */
  fetch_attribute,		/* SCH_ATTR_WITH_SYNONYM */
  fetch_result,			/* SCH_SCHEMAS */
  fetch_result,			/* SCH_CURRENT_SCHEMA */
  fetch_result,			/* SCH_PROCEDURES */
  fetch_result,			/* SCH_PROCEDURE_COLUMNS */
  fetch_result,			/* SCH_FUNCTIONS */
  fetch_result,			/* SCH_FUNCTION_COLUMNS */
};

static CAS_TLS char database_name[MAX_HA_DBINFO_LENGTH] = "";
static CAS_TLS char database_user[SRV_CON_DBUSER_SIZE] = "";
static CAS_TLS char database_passwd[SRV_CON_DBPASSWD_SIZE] = "";
static CAS_TLS char cas_db_sys_param[128] = "";
#if !defined (SERVER_MODE)
static CAS_TLS bool cas_qr_attach_tried = false;
#endif

/*
 * What a client changed that is not kept by the session itself, kept in the session variable
 * SESSION_CAS_RESTORE_VARIABLE so that the CAS the client reconnects to (after a CAS restart) gives it back:
 *   v1|api=<isolation>,<lock timeout msec>|tran=<isolation>,<lock timeout msec>|login=<user>|prm=<name=value;...>
 * api   : the last values the driver set through SET_DB_PARAMETER, empty when not set. Only to tell a value
 *	   the driver sends again after reconnecting from a new one.
 * tran  : the transaction settings in effect, once they differ from what the client connected with (SET TRANSACTION,
 *	   SET_DB_PARAMETER and SET SYSTEM PARAMETERS, whichever came last); empty until then. They are given back over
 *	   the session parameters, which SET TRANSACTION and SET_DB_PARAMETER do not change.
 * login : the user the client switched to with login (), when it is not the user it connected as
 * prm   : the parameters for the client only (not session parameters) whose values differ from the conf,
 *	   in the form db_set_system_parameters () takes; it is the last field since a value may contain '|'.
 * The variable is written only when its value changes, and read only when a client reconnects to its session.
 */
#define CAS_RESTORE_VERSION		"v1"
#define CAS_RESTORE_NOT_SET		INT_MIN
#define CAS_RESTORE_BUF_SIZE		4096

typedef struct cas_session_restore CAS_SESSION_RESTORE;
struct cas_session_restore
{
  /* set through SET_DB_PARAMETER; the driver sends them again after reconnecting */
  int api_isolation;
  int api_lock_timeout;		/* msec */
  /* the transaction settings in effect, once they differ from what the session parameters give */
  int tran_isolation;
  int tran_lock_timeout;	/* msec */
  char login_user[SRV_CON_DBUSER_SIZE];
  char prm[CAS_RESTORE_BUF_SIZE];
  char stored[CAS_RESTORE_BUF_SIZE];	/* the value in the session, as last written or read */

  /* from reconnecting to the session until the first request other than SET_DB_PARAMETER */
  bool in_resend_window;
  DB_OBJECT *user;		/* the user when it was last recorded */
  unsigned int prm_generation;	/* db_get_system_parameters_generation () when prm was last recorded */
  int base_isolation;		/* the transaction settings when the client connected */
  int base_lock_timeout;
  bool api_changed;		/* SET_DB_PARAMETER changed api, not written yet */
};

static CAS_TLS CAS_SESSION_RESTORE cas_restore = {
  CAS_RESTORE_NOT_SET, CAS_RESTORE_NOT_SET, CAS_RESTORE_NOT_SET, CAS_RESTORE_NOT_SET, "", "", "", false, NULL, 0,
  0, 0, false
};

/* the parameters for the client only that a client can change, with the values of the conf ("name=value") */
typedef struct cas_client_prm CAS_CLIENT_PRM;
struct cas_client_prm
{
  PARAM_ID prm_id;
  char *conf_value;
};

static CAS_TLS CAS_CLIENT_PRM *cas_client_prms = NULL;
static CAS_TLS int cas_num_client_prms = 0;

static int ux_prm_lock_timeout_to_msec (int lock_timeout);
static void ux_get_prm_tran_setting (int *isolation_level, int *lock_timeout);
static void ux_apply_tran_setting (int isolation_level, int lock_timeout);
static void ux_init_client_prms (void);
static void ux_get_changed_client_prms (char *buf, int size, bool revert);
static bool ux_restore_client_prms (const char *prms);
static void ux_write_session_restore (void);
static bool ux_read_session_restore (void);
static bool ux_read_int_pair (const char **p, int *first, int *second);
static void ux_format_int_pair (char *buf, int size, int first, int second);
static void ux_clear_session_restore (void);
static int ux_restore_login (void);

int
ux_check_connection (void)
{
  if (ux_is_database_connected ())
    {
      if (db_ping_server (0, NULL) < 0)
	{
	  cas_log_write_and_end (0, true, "SERVER DOWN");
	  /* whatever the statement pooling, the driver connects again with its session id, so that the client
	   * keeps its session and its login user, and learns the id of a new session */
	  return -1;
	}
      return 0;
    }
  else
    {
      return -1;
    }
  return 0;
}

SESSION_ID
ux_get_session_id (void)
{
  return db_get_session_id ();
}

void
ux_set_session_id (const SESSION_ID session_id)
{
  db_set_session_id (session_id);
}

int
ux_database_connect (char *db_name, char *db_user, char *db_passwd, char **db_err_msg)
{
  int err_code, client_type;
  char *p = NULL;
  const char *host_connected = NULL;

  as_info->force_reconnect = false;

  if (db_name == NULL || db_name[0] == '\0')
    {
      return ERROR_INFO_SET (-1, CAS_ERROR_INDICATOR);
    }

  /* the locators the previous client was given are not this client's, however that client ended */
  internal_lob_locator_forget_issued ();

  host_connected = db_get_host_connected ();

  if (cas_get_db_connect_status () != 1	/* DB_CONNECTION_STATUS_CONNECTED */
      || database_name[0] == '\0' || strcmp (database_name, db_name) != 0
      || strcmp (as_info->database_host, host_connected) != 0)
    {
      if (cas_get_db_connect_status () == -1)	/* DB_CONNECTION_STATUS_RESET */
	{
	  db_clear_host_connected ();
	}

      if (database_name[0] != '\0')
	{
	  ux_database_shutdown_for_reconnect ();
	}

      if (shm_appl->access_mode == READ_ONLY_ACCESS_MODE)
	{
	  if (shm_appl->replica_only_flag)
	    {
	      client_type = DB_CLIENT_TYPE_RO_BROKER_REPLICA_ONLY;
	    }
	  else
	    {
	      client_type = DB_CLIENT_TYPE_READ_ONLY_BROKER;
	    }
	}
      else if (shm_appl->access_mode == SLAVE_ONLY_ACCESS_MODE)
	{
	  if (shm_appl->replica_only_flag)
	    {
	      client_type = DB_CLIENT_TYPE_SO_BROKER_REPLICA_ONLY;
	    }
	  else
	    {
	      client_type = DB_CLIENT_TYPE_SLAVE_ONLY_BROKER;
	    }
	}
      else
	{
	  if (shm_appl->replica_only_flag)
	    {
	      client_type = DB_CLIENT_TYPE_RW_BROKER_REPLICA_ONLY;
	    }
	  else
	    {
	      client_type = DB_CLIENT_TYPE_BROKER;
	    }
	}

      db_set_preferred_hosts (shm_appl->preferred_hosts);
      db_set_connect_order (shm_appl->connect_order);
      db_set_max_num_delayed_hosts_lookup (shm_appl->max_num_delayed_hosts_lookup);

      err_code = db_restart_ex (program_name, db_name, db_user, db_passwd, NULL, client_type);

      report_abnormal_host_status (err_code);

      if (err_code < 0)
	{
	  goto connect_error;
	}

      if (CAS_SHM_CFG (trigger_action_flag) == false)
	{
	  db_disable_trigger ();
	}
      else
	{
	  db_enable_trigger ();
	}

      p = strchr (db_name, '@');
      if (p)
	{
	  *p = '\0';
	  strncpy (as_info->database_name, db_name, sizeof (as_info->database_name) - 1);
	  *p = (char) '@';
	}
      else
	{
	  strncpy (as_info->database_name, db_name, sizeof (as_info->database_name) - 1);
	}
      strncpy (as_info->database_host, host_connected, sizeof (as_info->database_host) - 1);
      as_info->last_connect_time = time (NULL);

      strncpy (database_name, db_name, sizeof (database_name) - 1);
      strncpy (database_user, db_user, sizeof (database_user) - 1);
      strncpy (database_passwd, db_passwd, sizeof (database_passwd) - 1);

      ux_get_default_setting ();

      if (cas_shard_flag == OFF)
	{
	  /* the conf has just been loaded again */
	  ux_init_client_prms ();
	}

      /* a folded session attaches its broker's segment at its start (driver_session.cpp) */
#if !defined (SERVER_MODE)
      if (!cas_qr_attach_tried)
	{
	  /* not at process start: qr_init reports through the CAS error log, whose file is bound
	   * only when db_restart_ex loads the system parameters.  tried once per process, whatever
	   * the result; the segment lives as long as the broker, and restarting the broker starts
	   * new CAS processes. */
	  cas_qr_attach_tried = true;
	  qr_init (shm_appl);
	}
#endif
    }
  else
    {
      int err_code;
      /* Already connected to a database, make sure to clear errors from previous clients */
      er_clear ();

      err_code = au_login (db_user, db_passwd, true);
      if (err_code < 0)
	{
	  ux_database_shutdown_for_reconnect ();

	  return ux_database_connect (db_name, db_user, db_passwd, db_err_msg);
	}

      /* the server switches the session to db_user here; if it refuses, reconnect as the
       * failed au_login () does rather than go on as a user the server did not switch to */
      err_code = db_find_or_create_session (db_user, program_name);
      if (err_code < 0)
	{
	  ux_database_shutdown_for_reconnect ();

	  return ux_database_connect (db_name, db_user, db_passwd, db_err_msg);
	}

      strncpy (database_user, db_user, sizeof (database_user) - 1);
      strncpy (database_passwd, db_passwd, sizeof (database_passwd) - 1);
    }

  /* The session parameters are now those of the session the client reconnected to, or those of the conf for a new
   * session, but the transaction of the CAS may still have the settings of the previous client, or (db_restart_ex ()
   * leaves an infinite lock timeout alone) of the conf. The caller sets them: ux_restore_session_state (), or
   * ux_set_default_setting () for a shard CAS. */
  return 0;

connect_error:
  p = (char *) db_error_string (1);
  if (p == NULL)
    {
      p = (char *) "";
    }

  if (db_err_msg)
    {
      *db_err_msg = strdup (p);
    }

  return ERROR_INFO_SET_WITH_MSG (err_code, DBMS_ERROR_INDICATOR, p);
}

/* the adopted session boots through db_restart_ex directly (driver_session,
 * B1-D11: client-type synthesis is B3 scope) and skips ux_database_connect,
 * so the connected-identity bookkeeping it performs must be replayed here —
 * otherwise ux_check_connection () reports "not connected" and the driver's
 * first CHECK_CAS discards the connection and forces a second handoff */
void
ux_adopted_identity_record (const char *db_name, const char *db_user, const char *db_passwd)
{
  const char *host_connected = db_get_host_connected ();
  const char *p = strchr (db_name, '@');
  size_t name_len = (p != NULL) ? (size_t) (p - db_name) : strlen (db_name);

  if (name_len >= sizeof (as_info->database_name))
    {
      name_len = sizeof (as_info->database_name) - 1;
    }
  memcpy (as_info->database_name, db_name, name_len);
  as_info->database_name[name_len] = '\0';
  strncpy (as_info->database_user, db_user, sizeof (as_info->database_user) - 1);
  as_info->database_user[sizeof (as_info->database_user) - 1] = '\0';
  strncpy (as_info->database_host, host_connected, sizeof (as_info->database_host) - 1);
  as_info->last_connect_time = time (NULL);

  strncpy (database_name, db_name, sizeof (database_name) - 1);
  strncpy (database_user, db_user, sizeof (database_user) - 1);
  strncpy (database_passwd, db_passwd, sizeof (database_passwd) - 1);
}

/* a pooled session thread forgets the password of its last session, which ux_database_shutdown clears only for a
 * session that ends without being kept */
void
ux_adopted_password_forget (void)
{
  memset (database_passwd, 0, sizeof (database_passwd));
}

/* a statement that may change the database (not a query) was executed in the current request; see
 * ux_reset_executed () */
static CAS_TLS bool ux_Executed_may_write = false;

/*
 * ux_note_executed - remember that a statement was executed in the current request
 *   return: none
 *   stmt_type(in): CUBRID_STMT_TYPE of the statement, or a negative value if unknown
 */
static void
ux_note_executed (int stmt_type)
{
  if (stmt_type != CUBRID_STMT_SELECT && stmt_type != CUBRID_STMT_SELECT_UPDATE)
    {
      ux_Executed_may_write = true;
    }
}

/*
 * ux_reset_executed - start a request without any statement executed
 *   return: none
 */
void
ux_reset_executed (void)
{
  ux_Executed_may_write = false;
}

/*
 * ux_executed_may_write - did the current request execute a statement that may change the database
 *   return: true or false
 *
 * Note: covers execute, execute_all and execute_call; batch and array execution decide per query.
 */
bool
ux_executed_may_write (void)
{
  return ux_Executed_may_write;
}

int
ux_is_database_connected (void)
{
  return (database_name[0] != '\0');
}

void
ux_get_default_setting ()
{
  /* The values of the conf, kept for new sessions. The transaction may already have the values of the session the
   * first client of this CAS reconnected to, which must not become the defaults for the next clients. */
  /* a session of the folded server keeps no copy of the session parameters: it reads them where they are */
  ux_get_prm_tran_setting (&cas_default_isolation_level, &cas_default_lock_timeout);

  if (!IS_VALID_ISOLATION_LEVEL (cas_default_isolation_level))
    {
      cas_default_isolation_level = 0;
    }

  strcpy (cas_db_sys_param, "index_scan_in_oid_order;garbage_collection;optimization_level;");

  if (db_get_system_parameters (cas_db_sys_param, sizeof (cas_db_sys_param) - 1) < 0)
    {
      cas_db_sys_param[0] = '\0';
    }

  cas_default_ansi_quotes = PRM_GET_BOOL_P (prm_get_value (PRM_ID_ANSI_QUOTES));
  cas_default_no_backslash_escapes = PRM_GET_BOOL_P (prm_get_value (PRM_ID_NO_BACKSLASH_ESCAPES));

  return;
}

/*
 * ux_set_default_setting () - reset the transaction and some parameters to the values of the first connection
 *
 * Note: only for a shard CAS, which serves its clients without their sessions. A CAS for a client takes the session
 *	 of the client, whose parameters (and the transaction set from them) are already right.
 */
void
ux_set_default_setting ()
{
  ux_apply_tran_setting (cas_default_isolation_level, cas_default_lock_timeout);

  if (cas_db_sys_param[0])
    {
      db_set_system_parameters (cas_db_sys_param);
    }
}

/*
 * ux_prm_lock_timeout_to_msec () - the lock timeout of the parameter (seconds) in msec, as the transaction has it
 */
static int
ux_prm_lock_timeout_to_msec (int lock_timeout)
{
  return (lock_timeout > 0) ? lock_timeout * 1000 : lock_timeout;
}

/*
 * ux_get_prm_tran_setting () - the isolation level and the lock timeout (msec) of the session parameters
 */
static void
ux_get_prm_tran_setting (int *isolation_level, int *lock_timeout)
{
  *isolation_level = prm_get_integer_value (PRM_ID_LOG_ISOLATION_LEVEL);
  *lock_timeout = ux_prm_lock_timeout_to_msec (prm_get_integer_value (PRM_ID_LK_TIMEOUT));
}

/*
 * ux_apply_tran_setting () - set the isolation level and the lock timeout of the transaction, each only if it differs
 *
 * isolation_level (in) : ignored if not valid
 * lock_timeout (in)	: msec
 */
static void
ux_apply_tran_setting (int isolation_level, int lock_timeout)
{
  int cur_isolation_level, cur_lock_timeout;

  ux_get_tran_setting (&cur_lock_timeout, &cur_isolation_level);

  if (IS_VALID_ISOLATION_LEVEL (isolation_level) && isolation_level != cur_isolation_level)
    {
      ux_set_isolation_level (isolation_level, NULL);
    }

  if (lock_timeout != cur_lock_timeout)
    {
      ux_set_lock_timeout (lock_timeout);
    }
}

/*
 * ux_init_client_prms () - take the values of the conf of the parameters for the client only that a client can change
 *
 * Note: session parameters are left out; the session keeps them for each client. So are the parameters for the
 *	 server or for HA, which a client cannot change for itself only.
 */
static void
ux_init_client_prms (void)
{
  char buf[LINE_MAX];
  int i, count;
  unsigned int flag;

  for (i = 0; i < cas_num_client_prms; i++)
    {
      free_and_init (cas_client_prms[i].conf_value);
    }
  FREE_MEM (cas_client_prms);
  cas_num_client_prms = 0;

  cas_client_prms = (CAS_CLIENT_PRM *) MALLOC (sizeof (CAS_CLIENT_PRM) * (PRM_LAST_ID + 1));
  if (cas_client_prms == NULL)
    {
      return;
    }

  for (i = 0, count = 0; i <= PRM_LAST_ID; i++)
    {
      flag = prm_Def[i].static_flag;
      if (!(flag & PRM_FOR_CLIENT) || (flag & (PRM_FOR_SESSION | PRM_FOR_SERVER | PRM_FOR_HA | PRM_COMPOUND))
	  || (flag & (PRM_DEPRECATED | PRM_OBSOLETED)) || !(flag & (PRM_USER_CHANGE | PRM_TEST_CHANGE)))
	{
	  continue;
	}

      strncpy_bufsize (buf, prm_get_name ((PARAM_ID) i));
      if (db_get_system_parameters (buf, sizeof (buf)) != NO_ERROR)
	{
	  er_clear ();
	  continue;
	}

      cas_client_prms[count].conf_value = strdup (buf);
      if (cas_client_prms[count].conf_value == NULL)
	{
	  continue;
	}
      cas_client_prms[count].prm_id = (PARAM_ID) i;
      count++;
    }

  cas_num_client_prms = count;
}

/*
 * ux_get_changed_client_prms () - get the parameters for the client only whose values differ from the conf
 *
 * buf (out)   : "name=value;name=value", or NULL when revert
 * size (in)   : size of buf
 * revert (in) : set them back to the values of the conf
 */
static void
ux_get_changed_client_prms (char *buf, int size, bool revert)
{
  char cur_value[LINE_MAX];
  char *p = buf;
  int i, len;

  if (buf != NULL)
    {
      buf[0] = '\0';
    }

  for (i = 0; i < cas_num_client_prms; i++)
    {
      strncpy_bufsize (cur_value, prm_get_name (cas_client_prms[i].prm_id));
      if (db_get_system_parameters (cur_value, sizeof (cur_value)) != NO_ERROR)
	{
	  er_clear ();
	  continue;
	}

      if (strcmp (cur_value, cas_client_prms[i].conf_value) == 0)
	{
	  continue;
	}

      if (revert)
	{
	  if (db_set_system_parameters (cas_client_prms[i].conf_value) != NO_ERROR)
	    {
	      cas_log_write_and_end (0, false, "cannot reset %s, error:%d", cas_client_prms[i].conf_value, er_errid ());
	      er_clear ();
	    }
	  continue;
	}

      len = (int) strlen (cur_value);
      if ((p - buf) + len + 2 > size)
	{
	  /* too many to keep; the rest is lost when the CAS restarts */
	  cas_log_write_and_end (0, false, "cannot keep %s in the session", cur_value);
	  continue;
	}
      if (p != buf)
	{
	  *p++ = ';';
	}
      memcpy (p, cur_value, len + 1);
      p += len;
    }
}

/*
 * ux_restore_client_prms () - set the parameters for the client only kept in the session, one by one
 *
 * return : false if one was refused
 * prms (in) : "name=value;..." as ux_get_changed_client_prms () makes it
 *
 * Note: db_set_system_parameters () refuses the whole list for one it cannot set (a parameter for the test only once
 *	 test_mode is off in the conf the broker was started with, or one another version of the broker does not know),
 *	 so each is set on its own and only the refused one is lost. A string value is quoted and may hold ';'.
 */
static bool
ux_restore_client_prms (const char *prms)
{
  char prm[CAS_RESTORE_BUF_SIZE];
  const char *p = prms, *start;
  bool in_quote = false, all_set = true;
  int len;

  while (*p != '\0')
    {
      start = p;
      for (; *p != '\0' && (in_quote || *p != ';'); p++)
	{
	  if (*p == '"')
	    {
	      in_quote = !in_quote;
	    }
	}

      len = (int) (p - start);
      if (len > 0)
	{
	  /* prms is not longer than cas_restore.prm, so neither is one of them */
	  memcpy (prm, start, len);
	  prm[len] = '\0';
	  if (db_set_system_parameters (prm) != NO_ERROR)
	    {
	      cas_log_write_and_end (0, false, "cannot restore %s, error:%d", prm, er_errid ());
	      er_clear ();
	      all_set = false;
	    }
	}

      if (*p == ';')
	{
	  p++;
	}
    }

  return all_set;
}

/*
 * ux_write_session_restore () - write the state of the client to the session, if it has changed
 */
static void
ux_write_session_restore (void)
{
  char value[CAS_RESTORE_BUF_SIZE];
  char api[32], tran[32];
  DB_VALUE vars[2];
  int len;

  if (cas_restore.stored[0] == '\0' && cas_restore.api_isolation == CAS_RESTORE_NOT_SET
      && cas_restore.api_lock_timeout == CAS_RESTORE_NOT_SET && cas_restore.tran_isolation == CAS_RESTORE_NOT_SET
      && cas_restore.tran_lock_timeout == CAS_RESTORE_NOT_SET && cas_restore.login_user[0] == '\0'
      && cas_restore.prm[0] == '\0')
    {
      /* nothing to keep, and nothing kept to overwrite */
      return;
    }

  ux_format_int_pair (api, sizeof (api), cas_restore.api_isolation, cas_restore.api_lock_timeout);
  ux_format_int_pair (tran, sizeof (tran), cas_restore.tran_isolation, cas_restore.tran_lock_timeout);

  len = snprintf (value, sizeof (value), "%s|api=%s|tran=%s|login=%s|prm=%s", CAS_RESTORE_VERSION, api, tran,
		  cas_restore.login_user, cas_restore.prm);
  if (len < 0 || len >= (int) sizeof (value))
    {
      cas_log_write_and_end (0, false, "cannot keep the state of the client in the session, too long");
      return;
    }

  if (strcmp (value, cas_restore.stored) == 0)
    {
      return;
    }

  db_make_char (&vars[0], (int) strlen (SESSION_CAS_RESTORE_VARIABLE), SESSION_CAS_RESTORE_VARIABLE,
		(int) strlen (SESSION_CAS_RESTORE_VARIABLE), LANG_SYS_CODESET, LANG_SYS_COLLATION);
  db_make_string (&vars[1], value);

  if (csession_set_session_variables (vars, 2) != NO_ERROR)
    {
      cas_log_write_and_end (0, false, "cannot keep the state of the client in the session, error:%d", er_errid ());
      er_clear ();
      return;
    }

  strncpy_bufsize (cas_restore.stored, value);
}

/*
 * ux_read_session_restore () - read the state of the client from the session
 *
 * return : true if the session has it
 */
static bool
ux_read_session_restore (void)
{
  DB_VALUE name, value;
  const char *str, *p, *q;
  bool found = false;

  db_make_char (&name, (int) strlen (SESSION_CAS_RESTORE_VARIABLE), SESSION_CAS_RESTORE_VARIABLE,
		(int) strlen (SESSION_CAS_RESTORE_VARIABLE), LANG_SYS_CODESET, LANG_SYS_COLLATION);
  db_make_null (&value);

  if (db_get_variable (&name, &value) != NO_ERROR)
    {
      /* not kept for this session */
      er_clear ();
      return false;
    }

  if (!DB_IS_STRING (&value) || DB_IS_NULL (&value) || (str = db_get_string (&value)) == NULL
      || strncmp (str, CAS_RESTORE_VERSION "|api=", strlen (CAS_RESTORE_VERSION "|api=")) != 0)
    {
      /* written by another version, or by the user */
      goto end;
    }

  strncpy_bufsize (cas_restore.stored, str);

  p = str + strlen (CAS_RESTORE_VERSION "|api=");
  if (!ux_read_int_pair (&p, &cas_restore.api_isolation, &cas_restore.api_lock_timeout))
    {
      goto end;
    }

  if (strncmp (p, "|tran=", strlen ("|tran=")) != 0)
    {
      goto end;
    }
  p += strlen ("|tran=");
  if (!ux_read_int_pair (&p, &cas_restore.tran_isolation, &cas_restore.tran_lock_timeout))
    {
      goto end;
    }

  if (strncmp (p, "|login=", strlen ("|login=")) != 0)
    {
      goto end;
    }
  p += strlen ("|login=");
  q = strstr (p, "|prm=");
  if (q == NULL || q - p >= (int) sizeof (cas_restore.login_user))
    {
      goto end;
    }
  memcpy (cas_restore.login_user, p, q - p);
  cas_restore.login_user[q - p] = '\0';

  strncpy_bufsize (cas_restore.prm, q + strlen ("|prm="));
  found = true;

end:
  if (!found)
    {
      ux_clear_session_restore ();
    }
  pr_clear_value (&value);
  return found;
}

/*
 * ux_read_int_pair () - read "<int>,<int>" of the state kept in the session; either may be empty (not set)
 *
 * return : false if malformed
 * p (in/out) : where to read; moved past the pair
 * first (out), second (out) : the values, or CAS_RESTORE_NOT_SET
 */
static bool
ux_read_int_pair (const char **p, int *first, int *second)
{
  const char *q = *p;
  char *end;

  *first = *second = CAS_RESTORE_NOT_SET;

  if (*q != ',')
    {
      *first = (int) strtol (q, &end, 10);
      q = end;
    }
  if (*q++ != ',')
    {
      return false;
    }
  if (*q != '|')
    {
      *second = (int) strtol (q, &end, 10);
      q = end;
    }

  *p = q;
  return true;
}

/*
 * ux_format_int_pair () - write "<int>,<int>" of the state kept in the session, leaving out a value not set
 *
 * buf (out)  : the pair
 * size (in)  : size of buf
 * first (in), second (in) : the values, or CAS_RESTORE_NOT_SET
 */
static void
ux_format_int_pair (char *buf, int size, int first, int second)
{
  char first_str[16] = "", second_str[16] = "";

  if (first != CAS_RESTORE_NOT_SET)
    {
      snprintf (first_str, sizeof (first_str), "%d", first);
    }
  if (second != CAS_RESTORE_NOT_SET)
    {
      snprintf (second_str, sizeof (second_str), "%d", second);
    }
  snprintf (buf, size, "%s,%s", first_str, second_str);
}

/*
 * ux_clear_session_restore () - forget the state of the previous client
 */
static void
ux_clear_session_restore (void)
{
  cas_restore.api_isolation = CAS_RESTORE_NOT_SET;
  cas_restore.api_lock_timeout = CAS_RESTORE_NOT_SET;
  cas_restore.tran_isolation = CAS_RESTORE_NOT_SET;
  cas_restore.tran_lock_timeout = CAS_RESTORE_NOT_SET;
  cas_restore.login_user[0] = '\0';
  cas_restore.prm[0] = '\0';
}

/*
 * ux_restore_login () - switch to the user the client had switched to with login () in its session
 *
 * return : 0, or the error to refuse the connection with (set in err_info)
 *
 * Note: the client must not go on as another user, so a user that cannot be given back refuses the connection: the
 *	 login method is not allowed any more, the user the client connected as is not a DBA (login () took a password,
 *	 which is not kept), or the user is gone.
 */
static int
ux_restore_login (void)
{
  char *user_name;
  int error;

  if (!prm_get_bool_value (PRM_ID_ALLOW_LOGIN_METHOD_ON_BROKER))
    {
      error = ER_AU_LOGIN_METHOD_NOT_ALLOWED_ON_BROKER;
    }
  else
    {
      /* as the login method does */
      error = au_login (cas_restore.login_user, NULL, false);
      if (error == NO_ERROR)
	{
	  user_name = db_get_user_name ();
	  tm_Tran_invalidate_snapshot = 1;
	  error = clogin_user (user_name);
	  db_string_free (user_name);
	}
    }

  if (error == NO_ERROR)
    {
      return 0;
    }

  cas_log_write_and_end (0, false, "login %s not restored, error:%d", cas_restore.login_user, error);
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SES_LOGIN_NOT_RESTORED, 2, db_get_session_id (), cas_restore.login_user);
  error = ERROR_INFO_SET_FORCE (ER_SES_LOGIN_NOT_RESTORED, DBMS_ERROR_INDICATOR);

  /* The connection is refused, and the CAS goes back to wait without the cleanup of a client that connected: give up
   * what the attempt holds (the locks of reading the users) and leave the database, so that the session is no longer
   * attached to this CAS and expires in time if the client does not come back. The session stays for the client. */
  (void) db_abort_transaction ();
  er_clear ();

  return error;
}

/*
 * ux_restore_session_state () - set up the state of a client that has just connected to this CAS
 *
 * return : 0, or the error to refuse the connection with (set in err_info)
 * is_reused_session (in) : whether the client reconnected to its session
 *
 * Note: not for a shard CAS.
 */
int
ux_restore_session_state (bool is_reused_session)
{
  int isolation_level, lock_timeout;
  int error;
  bool prm_refused = false;

  /* What the previous client of this CAS changed out of its session. prm has all of it (recorded after each request),
   * so most connections, whose previous client changed none, skip comparing every parameter. */
  if (cas_restore.prm[0] != '\0')
    {
      ux_get_changed_client_prms (NULL, 0, true);
    }

  ux_clear_session_restore ();
  cas_restore.stored[0] = '\0';
  cas_restore.in_resend_window = false;
  cas_restore.api_changed = false;

  if (is_reused_session && ux_read_session_restore ())
    {
      cas_log_write_and_end (0, false, "restore %s", cas_restore.stored);

      /* first, since it can refuse the connection */
      if (cas_restore.login_user[0] != '\0' && strcasecmp (cas_restore.login_user, database_user) != 0)
	{
	  error = ux_restore_login ();
	  if (error < 0)
	    {
	      return error;
	    }
	}

      cas_restore.in_resend_window = true;

      if (cas_restore.prm[0] != '\0' && !ux_restore_client_prms (cas_restore.prm))
	{
	  /* keep in the session what is in effect, not the parameters this CAS refused */
	  ux_get_changed_client_prms (cas_restore.prm, sizeof (cas_restore.prm), false);
	  prm_refused = true;
	}
    }

  /* the session parameters, or over them what the client set for its transaction only (SET TRANSACTION,
   * SET_DB_PARAMETER); set once, since setting the lock timeout is a request to the server */
  ux_get_prm_tran_setting (&isolation_level, &lock_timeout);
  if (cas_restore.tran_isolation != CAS_RESTORE_NOT_SET)
    {
      isolation_level = cas_restore.tran_isolation;
    }
  if (cas_restore.tran_lock_timeout != CAS_RESTORE_NOT_SET)
    {
      lock_timeout = cas_restore.tran_lock_timeout;
    }
  ux_apply_tran_setting (isolation_level, lock_timeout);

  cas_default_ansi_quotes = prm_get_bool_value (PRM_ID_ANSI_QUOTES);
  cas_default_no_backslash_escapes = prm_get_bool_value (PRM_ID_NO_BACKSLASH_ESCAPES);

  cas_restore.user = Au_user;
  cas_restore.prm_generation = db_get_system_parameters_generation ();
  ux_get_tran_setting (&cas_restore.base_lock_timeout, &cas_restore.base_isolation);

  if (prm_refused)
    {
      ux_write_session_restore ();
    }

  return 0;
}

/*
 * ux_end_resend_window () - the driver has sent a request other than SET_DB_PARAMETER after reconnecting
 */
void
ux_end_resend_window (void)
{
  cas_restore.in_resend_window = false;
}

/*
 * ux_record_session_restore () - keep in the session what the last request of the client changed
 *
 * Note: not for a shard CAS.
 */
void
ux_record_session_restore (void)
{
  char prm[CAS_RESTORE_BUF_SIZE];
  char *user_name;
  int cur_isolation_level, cur_lock_timeout;
  bool changed = cas_restore.api_changed;

  cas_restore.api_changed = false;

  if (Au_user != NULL && Au_user != cas_restore.user)
    {
      /* login () */
      cas_restore.user = Au_user;
      user_name = db_get_user_name ();
      if (user_name != NULL && strcasecmp (user_name, database_user) != 0)
	{
	  strncpy_bufsize (cas_restore.login_user, user_name);
	}
      else
	{
	  cas_restore.login_user[0] = '\0';
	}
      db_string_free (user_name);
      changed = true;
    }

  if (cas_restore.prm_generation != db_get_system_parameters_generation ())
    {
      cas_restore.prm_generation = db_get_system_parameters_generation ();
      ux_get_changed_client_prms (prm, sizeof (prm), false);
      if (strcmp (prm, cas_restore.prm) != 0)
	{
	  strncpy_bufsize (cas_restore.prm, prm);
	  changed = true;
	}
    }

  /* Kept once it differs from what the client connected with, and from then on: the session parameters may have
   * changed since (SET SYSTEM PARAMETERS), so being back to the value at connecting does not make it unneeded. */
  ux_get_tran_setting (&cur_lock_timeout, &cur_isolation_level);
  if (cur_isolation_level != cas_restore.tran_isolation
      && (cas_restore.tran_isolation != CAS_RESTORE_NOT_SET || cur_isolation_level != cas_restore.base_isolation))
    {
      cas_restore.tran_isolation = cur_isolation_level;
      changed = true;
    }
  if (cur_lock_timeout != cas_restore.tran_lock_timeout
      && (cas_restore.tran_lock_timeout != CAS_RESTORE_NOT_SET || cur_lock_timeout != cas_restore.base_lock_timeout))
    {
      cas_restore.tran_lock_timeout = cur_lock_timeout;
      changed = true;
    }

  if (changed)
    {
      ux_write_session_restore ();
    }
}

/*
 * ux_is_resent_tran_setting () - whether an isolation level or a lock timeout from SET_DB_PARAMETER is only the
 *				  driver sending again, after reconnecting, the value it set before
 *
 * return : true if it must not be applied
 * param_name (in) : CCI_PARAM_ISOLATION_LEVEL or CCI_PARAM_LOCK_TIMEOUT
 * value (in)	   : the value to set (lock timeout in msec)
 *
 * Note: the drivers do not send a value equal to the one they set last, so a value equal to it right after
 *	 reconnecting is a resend. If the session has another value, the client changed it later (SET TRANSACTION),
 *	 and the resend must not undo that. The JDBC driver does not resend.
 */
bool
ux_is_resent_tran_setting (int param_name, int value)
{
  int cur_isolation_level, cur_lock_timeout;

  if (cas_shard_flag == ON || !cas_restore.in_resend_window || cas_client_type == CAS_CLIENT_JDBC)
    {
      return false;
    }

  ux_get_tran_setting (&cur_lock_timeout, &cur_isolation_level);

  if (param_name == CCI_PARAM_ISOLATION_LEVEL)
    {
      return (cas_restore.api_isolation == value && cur_isolation_level != value);
    }
  else
    {
      return (cas_restore.api_lock_timeout == value && cur_lock_timeout != value);
    }
}

/*
 * ux_keep_tran_setting () - remember an isolation level or a lock timeout set through SET_DB_PARAMETER, to tell its
 *			     resend after reconnecting; ux_record_session_restore () writes it with the transaction
 *			     settings after the request
 *
 * param_name (in) : CCI_PARAM_ISOLATION_LEVEL or CCI_PARAM_LOCK_TIMEOUT
 * value (in)	   : the value set (lock timeout in msec)
 */
void
ux_keep_tran_setting (int param_name, int value)
{
  if (cas_shard_flag == ON)
    {
      return;
    }

  if (param_name == CCI_PARAM_ISOLATION_LEVEL)
    {
      cas_restore.api_isolation = value;
    }
  else
    {
      cas_restore.api_lock_timeout = value;
    }
  cas_restore.api_changed = true;
}

void
ux_database_shutdown (bool request_server)
{
  if (db_get_connect_status () != 0)	// only if connected to db
    {
      /* a kept compilation lives in this connection's workspace */
      hm_stmt_cache_clear ();
      if (request_server)
	{
	  db_shutdown ();
	}
      else
	{
	  db_shutdown_without_request_to_server ();
	}
    }

  as_info->database_name[0] = '\0';
  as_info->database_host[0] = '\0';
  as_info->database_user[0] = '\0';
  as_info->database_passwd[0] = '\0';
  as_info->last_connect_time = 0;

  memset (database_name, 0, sizeof (database_name));
  memset (database_user, 0, sizeof (database_user));
  memset (database_passwd, 0, sizeof (database_passwd));
  cas_default_isolation_level = 0;
  cas_default_lock_timeout = -1;

  ux_stream_reset ();
}

/*
 * ux_database_shutdown_for_reconnect () - close the connection to the database server before connecting again,
 *					    leaving the session of the client alone
 *
 * Note: the session id and key are of the client the CAS connects for. cas_set_session_id () sets them for a new
 *	 client while the CAS is still connected to the server of the previous client. db_shutdown () would end
 *	 that session on the server the CAS leaves, which may not even be the server of the session, and clear the
 *	 key. Hide the session from it and restore it after, so that the client finds its session again on the
 *	 server the CAS connects to.
 *	 A shard CAS does not take the session of a client (cas_set_session_id () is not called for it), so it
 *	 shuts down as before.
 */
static void
ux_database_shutdown_for_reconnect (void)
{
  SESSION_ID session_id;
  char session_key[SERVER_SESSION_KEY_SIZE];

  if (cas_shard_flag == ON)
    {
      ux_database_shutdown (true);
      return;
    }

  session_id = db_get_session_id ();
  memcpy (session_key, db_get_server_session_key (), SERVER_SESSION_KEY_SIZE);

  /* db_end_session () does not send anything for an empty session */
  db_set_session_id (DB_EMPTY_SESSION);
  ux_database_shutdown (true);

  db_set_server_session_key (session_key);
  db_set_session_id (session_id);
}

/* a SHARD proxy shares the CAS's handles among its clients. A kept compilation runs in a later transaction, and when
 * its XASL has left the cache only STATEMENT_POOLING brings it back (CAS_ER_STMT_POOLING, and the driver prepares it
 * again). */
static bool
stmt_cache_is_on (void)
{
  return cas_shard_flag == OFF && as_info->cur_statement_pooling && CAS_SHM_CFG (max_cached_stmt_count) > 0;
}

/* a PREPARE the statement cache serves: not a CALL (its session does not own its text), no flag that changes its
 * compilation or its reply, no query replace. Decided here once: an execution clears XASL_CACHE_PINNED and a demote the
 * replace. */
static bool
stmt_cache_serves (int flag, int replace_rule_idx)
{
  return stmt_cache_is_on () && replace_rule_idx < 0
    && !(flag & (CCI_PREPARE_CALL | CCI_PREPARE_UPDATABLE | CCI_PREPARE_INCLUDE_OID | CCI_PREPARE_QUERY_INFO
		 | CCI_PREPARE_XASL_CACHE_PINNED));
}

/* the PREPARE flag and the auto commit mode change the compilation or its reply */
static int
stmt_cache_variant (char flag, char auto_commit_mode)
{
  return ((unsigned char) flag << 8) | (unsigned char) auto_commit_mode;
}

/* the SQL a stored routine prepares, with the method callback's flags, under keys apart from the client's */
static int
stmt_cache_routine_variant (int flag)
{
  return 0x10000 | (flag & 0xff);
}

/* one new to the store grows the CAS toward a restart, and freeing those it holds would not shrink it */
static bool
stmt_cache_may_keep (DB_SESSION * session)
{
  /* a compilation of other result columns would refuse the handle that takes the session */
  return (stmt_cache::was_kept (session) || !restart_is_near ()) && !db_has_different_columns (session);
}

/*
 * ux_stmt_cache_keep () - keep the compilation of a statement the client closes for a later PREPARE of the same text,
 *   unless its PREPARE reply left a result column untyped: a kept compilation describes it with the type of its last
 *   execution
 */
void
ux_stmt_cache_keep (T_SRV_HANDLE * srv_handle)
{
  DB_SESSION *session = (DB_SESSION *) srv_handle->session;
  T_QUERY_RESULT *q_result = srv_handle->q_result;
  int i;

  /* a schema info handle holds no DB_SESSION */
  if (!stmt_cache_is_on () || srv_handle->schema_type >= 0 || session == NULL || !stmt_cache::has_record (session)
      || srv_handle->is_prepared != TRUE || srv_handle->num_q_result != 1 || q_result == NULL)
    {
      return;
    }
  for (i = 0; i < q_result->num_untyped_column; i++)
    {
      if (q_result->untyped_column != NULL && q_result->untyped_column[i])
	{
	  return;
	}
    }
  if (!stmt_cache_may_keep (session))
    {
      return;
    }

  hm_stmt_cache_keep (srv_handle->sql_stmt, stmt_cache_variant (srv_handle->prepare_flag, srv_handle->auto_commit_mode),
		      session);
  srv_handle->session = NULL;
}

/* the statement cache lent to the SQL the client's stored routines prepare: the client's store and conditions */
static DB_SESSION *
ux_routine_stmt_cache_take (const char *sql, int flag, int *error)
{
  *error = NO_ERROR;
  return stmt_cache_is_on ()? (DB_SESSION *) hm_stmt_cache_take (sql, stmt_cache_routine_variant (flag), error) : NULL;
}

static void
ux_routine_stmt_cache_record (const char *sql, int flag, DB_SESSION * session)
{
  if (stmt_cache_is_on ())
    {
      hm_stmt_cache_record (sql, stmt_cache_routine_variant (flag), session);
    }
}

static void
ux_routine_stmt_cache_keep (const char *sql, int flag, DB_SESSION * session)
{
  if (stmt_cache_is_on () && stmt_cache_may_keep (session))
    {
      hm_stmt_cache_keep (sql, stmt_cache_routine_variant (flag), session);
    }
  else
    {
      db_close_session (session);
    }
}

void
ux_stmt_cache_lend_to_routines (void)
{
  static const cubmethod::stmt_cache_ops ops =
    { ux_routine_stmt_cache_take, ux_routine_stmt_cache_record, ux_routine_stmt_cache_keep };

  cubmethod::set_stmt_cache_ops (&ops);
}

int
ux_prepare (char *sql_stmt, int flag, char auto_commit_mode, T_NET_BUF * net_buf, T_REQ_INFO * req_info,
	    unsigned int query_seq_num, int replace_rule_idx)
{
  int stmt_id;
  T_SRV_HANDLE *srv_handle = NULL;
  DB_SESSION *session = NULL;
  int srv_h_id = -1;
  int err_code;
  int num_markers;
  char stmt_type;
  char updatable_flag;
  T_QUERY_RESULT *q_result = NULL;
  T_BROKER_VERSION client_version = req_info->client_version;
  int is_first_out = 0;
  char *tmp;
  int result_cache_lifetime;
  PT_NODE *statement = NULL;
  int i;

  if ((flag & CCI_PREPARE_UPDATABLE) && (flag & CCI_PREPARE_HOLDABLE))
    {
      /* do not allow updatable, holdable results */
      err_code = ERROR_INFO_SET (CAS_ER_HOLDABLE_NOT_ALLOWED, CAS_ERROR_INDICATOR);
      goto prepare_error;
    }

  srv_h_id = hm_new_srv_handle (&srv_handle, query_seq_num);

  if (srv_h_id < 0)
    {
      err_code = srv_h_id;
      goto prepare_error;
    }
  srv_handle->schema_type = -1;
  srv_handle->auto_commit_mode = auto_commit_mode;

  ALLOC_COPY_STRLEN (srv_handle->sql_stmt, sql_stmt);
  if (srv_handle->sql_stmt == NULL)
    {
      err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
      goto prepare_error;
    }

  sql_stmt = srv_handle->sql_stmt;

  if (flag & CCI_PREPARE_QUERY_INFO)
    {
      cas_log_query_info_init (srv_handle->id, FALSE);
      srv_handle->query_info_flag = TRUE;
    }
  else
    {
      srv_handle->query_info_flag = FALSE;
    }

  if (flag & CCI_PREPARE_UPDATABLE)
    {
      srv_handle->is_updatable = TRUE;
    }
  else
    {
      srv_handle->is_updatable = FALSE;
    }

  if (flag & CCI_PREPARE_CALL)
    {
      T_PREPARE_CALL_INFO *prepare_call_info;

      /* skip leading whitespace/comments before detecting the out parameter */
      tmp = skip_leading_whitespace_and_comment (sql_stmt);
      if (*tmp == '?')
	{
	  is_first_out = 1;

	  /* find '=' skipping any comment placed between "?" and "=".  only whitespace, comments and
	   * a marker number (?:1) can come before '=', so quoted text is not considered here; a quote
	   * there makes the rest fail the CALL check below. */
	  tmp++;
	  while (*tmp)
	    {
	      tmp = skip_leading_whitespace_and_comment (tmp);
	      if (*tmp == '\0' || *tmp == '=')
		{
		  break;
		}

	      tmp++;
	    }

	  if (!(*tmp))
	    {
	      err_code = ERROR_INFO_SET (CAS_ER_INVALID_CALL_STMT, CAS_ERROR_INDICATOR);
	      goto prepare_error;
	    }

	  tmp++;
	}

      /* skip again after removing "? =" before classifying the statement */
      tmp = skip_leading_whitespace_and_comment (tmp);
      stmt_type = get_stmt_type (tmp);
      if (stmt_type != CUBRID_STMT_CALL)
	{
	  err_code = ERROR_INFO_SET (CAS_ER_INVALID_CALL_STMT, CAS_ERROR_INDICATOR);
	  goto prepare_error;
	}

      db_init_lexer_lineno ();
      session = db_open_buffer (tmp);
      if (!session)
	{
	  err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
	  goto prepare_error;
	}
      srv_handle->num_statements = db_statement_count (session);

      /* "? =" of the return value was cut off before parsing: add it back */
      num_markers = get_num_markers_from_parser (session) + is_first_out;

      stmt_id = db_compile_statement (session);
      // This is reached when calling an SP function or method using CallableStatement.       
      if (session->statements && session->statements[0])
	{
	  int t_type = (stmt_id < 0) ? session->statements[0]->node_type : db_get_statement_type (session, stmt_id);
	  logddl_check_and_set_query_text (session->statements[0], t_type, session->parser);
	}

      if (stmt_id < 0)
	{
	  err_code = ERROR_INFO_SET (stmt_id, DBMS_ERROR_INDICATOR);
	  goto prepare_error;
	}

      stmt_type = CUBRID_STMT_CALL_SP;
      srv_handle->is_prepared = TRUE;

      prepare_call_info = make_prepare_call_info (num_markers, is_first_out);
      if (prepare_call_info == NULL)
	{
	  err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	  goto prepare_error;
	}
      srv_handle->prepare_call_info = prepare_call_info;

      goto prepare_result_set;
    }

  if (stmt_cache_serves (flag, replace_rule_idx))
    {
      int cache_error;

      session =
	(DB_SESSION *) hm_stmt_cache_take (sql_stmt, stmt_cache_variant ((char) flag, auto_commit_mode), &cache_error);
      if (cache_error != NO_ERROR)
	{
	  err_code = ERROR_INFO_SET (cache_error, DBMS_ERROR_INDICATOR);
	  goto prepare_error;
	}
      if (session != NULL)
	{
	  /* what the steps below set up, a kept session has: one statement (stmt_cache::store::make_record ()), and
	   * neither OIDs nor a pinned XASL (stmt_cache_serves ()) */
	  num_markers = get_num_markers_from_parser (session);
	  stmt_id = 1;
	  goto prepare_compiled;
	}
    }

  db_init_lexer_lineno ();
  /* the statement cache may keep this compilation after the handle frees sql_stmt */
  session = db_open_buffer_copy (sql_stmt);
  if (!session)
    {
      err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
      goto prepare_error;
    }
  /* take the marker count from the parse, before compiling (see get_num_markers_from_parser) */
  num_markers = get_num_markers_from_parser (session);
  srv_handle->num_statements = db_statement_count (session);
  srv_handle->compiles_with_values = db_driver_compiles_with_values (session);
  if (db_driver_text_executes_prepared (session))
    {
      /* CBRD-27763: the EXECUTE would replace the bound values of the statements after it */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_MULTIPLE_STATEMENT, 0);
      err_code = ERROR_INFO_SET (ER_IT_MULTIPLE_STATEMENT, DBMS_ERROR_INDICATOR);
      goto prepare_error;
    }

  updatable_flag = flag & CCI_PREPARE_UPDATABLE;
  if (updatable_flag)
    {
      flag |= CCI_PREPARE_INCLUDE_OID;
    }

  if (flag & CCI_PREPARE_INCLUDE_OID)
    {
      db_include_oid (session, DB_ROW_OIDS);
    }

  if (flag & CCI_PREPARE_XASL_CACHE_PINNED)
    {
      db_session_set_xasl_cache_pinned (session, true, false);
    }

  stmt_id = db_compile_statement (session);
prepare_compiled:
  if (session->statements && session->statements[0])
    {
      int t_type = (stmt_id < 0) ? session->statements[0]->node_type : db_get_statement_type (session, stmt_id);
      logddl_check_and_set_query_text (session->statements[0], t_type, session->parser);
    }

  if (stmt_id < 0)
    {
      /* use the exact node type decided by the parser; read it before closing the session */
      PT_NODE_TYPE ntype = (session->statements && session->statements[0])
	? (PT_NODE_TYPE) session->statements[0]->node_type : PT_NODE_NONE;

      /* defer to execute time only a statement that compiles once the bound values are given
       * (UPDATE OBJECT ?, m () ON ?, TABLE (?)); report the error of any other now */
      if (stmt_id == ER_PT_SEMANTIC
	  && (ntype == PT_INSERT || ntype == PT_UPDATE || ntype == PT_DELETE
	      || ntype == PT_MERGE || ntype == PT_METHOD_CALL || ntype == PT_EVALUATE)
	  && db_statement_needs_bound_values (session))
	{
	  db_close_session (session);
	  session = NULL;
	  /* PT_* node types map 1:1 to CUBRID_STMT_*; REPLACE is parsed as PT_INSERT */
	  stmt_type = (char) ntype;
	}
      else
	{
	  err_code = ERROR_INFO_SET (stmt_id, DBMS_ERROR_INDICATOR);
	  goto prepare_error;
	}
      srv_handle->is_prepared = FALSE;
    }
  else
    {
      stmt_type = db_get_statement_type (session, stmt_id);
      /* CBRD-27763: the first statement compiled, for its errors and its columns; every execution of a text that
       * compiles with values opens the text again (ux_execute_all ()) */
      srv_handle->is_prepared = srv_handle->compiles_with_values ? FALSE : TRUE;
    }
prepare_result_set:
  srv_handle->num_markers = num_markers;
  srv_handle->prepare_flag = flag;

  /* query replace: the replacement (NEW) query was prepared above, so num_markers
   * is the authoritative K_replace.  obtain K_orig by parsing the original query
   * (qr_count_orig_markers, same parser basis as K_replace), validate the BIND_MAP,
   * and record both counts on the handle.  on an unparsable ORIG or an invalid mapping
   * the rule is unusable: fail the prepare so fn_prepare_internal falls back to
   * the original query.  running out of memory there fails with a CAS error, which
   * keeps the rule (qr_exec_error_tier ()).  (replace_rule_idx is always -1 for CCI_PREPARE_CALL.) */
  if (replace_rule_idx >= 0)
    {
      /* marker counts and BIND_MAP validity depend only on the rule's immutable
       * texts: compute + validate once per rule per CAS process, then reuse.
       * only successful validations are cached; a rule that fails validation is disabled
       * by fn_prepare_internal, so lookup does not return it again. */
      int k_orig = qr_get_valid_k_orig (replace_rule_idx, num_markers);

      if (k_orig < 0)
	{
	  if (qr_count_orig_markers (replace_rule_idx, &k_orig) != NO_ERROR)
	    {
	      /* out of memory: not a defect of the rule, so this request falls back and the rule is kept */
	      err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	      goto prepare_error;
	    }

	  if (!qr_validate_markers (replace_rule_idx, k_orig, num_markers))
	    {
	      err_code = ERROR_INFO_SET (CAS_ER_NUM_BIND, CAS_ERROR_INDICATOR);
	      goto prepare_error;
	    }
	  qr_set_valid_k_orig (replace_rule_idx, k_orig, num_markers);
	}

      srv_handle->replace_rule_idx = replace_rule_idx;
      srv_handle->num_orig_markers = k_orig;
    }

  net_buf_cp_int (net_buf, srv_h_id, NULL);

  result_cache_lifetime = get_client_result_cache_lifetime (session, stmt_id);
  net_buf_cp_int (net_buf, result_cache_lifetime, NULL);

  net_buf_cp_byte (net_buf, stmt_type);
  net_buf_cp_int (net_buf, (replace_rule_idx >= 0) ? srv_handle->num_orig_markers : num_markers, NULL);

  q_result = (T_QUERY_RESULT *) malloc (sizeof (T_QUERY_RESULT));
  if (q_result == NULL)
    {
      err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
      goto prepare_error;
    }

  hm_qresult_clear (q_result);
  q_result->stmt_type = stmt_type;
  q_result->stmt_id = stmt_id;

  err_code = prepare_column_list_info_set (session, flag, q_result, net_buf, client_version);
  if (err_code < 0)
    {
      FREE_MEM (q_result);
      goto prepare_error;
    }

  srv_handle->session = session;
  srv_handle->q_result = q_result;
  srv_handle->num_q_result = 1;
  srv_handle->cur_result = NULL;
  srv_handle->cur_result_index = 0;

  if (session != NULL && stmt_type == CUBRID_STMT_SELECT)
    {
      /* an execution that compiles the statement again compares its result columns with these */
      srv_handle->has_column_signature = true;
      for (i = 0; i < q_result->num_untyped_column; i++)
	{
	  if (q_result->untyped_column[i])
	    {
	      /* an execution sends the column info again (column_types_vary ()) */
	      srv_handle->has_column_signature = false;
	    }
	}
      if (srv_handle->has_column_signature)
	{
	  err_code = db_get_column_signature (session, stmt_id, NULL, 0, &srv_handle->column_signature);
	  if (err_code != NO_ERROR)
	    {
	      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	      /* the handle frees it */
	      session = NULL;
	      goto prepare_error;
	    }
	}
    }

  if (flag & CCI_PREPARE_HOLDABLE)
    {
      srv_handle->is_holdable = true;
    }

  db_get_cacheinfo (session, stmt_id, &srv_handle->use_plan_cache, &srv_handle->use_query_cache);

  if (session != NULL && srv_handle->is_prepared == TRUE && stmt_cache_serves (flag, replace_rule_idx)
      && !stmt_cache::has_record (session))
    {
      /* recorded now, in the transaction the compilation checked its privileges in */
      hm_stmt_cache_record (sql_stmt, stmt_cache_variant ((char) flag, auto_commit_mode), session);
    }

  return srv_h_id;

prepare_error:
  NET_BUF_ERR_SET (net_buf);

  if (auto_commit_mode == TRUE)
    {
      req_info->need_auto_commit = TRAN_AUTOROLLBACK;
    }

  errors_in_transaction++;

  if (srv_handle)
    {
      hm_srv_handle_free (srv_h_id);
    }

  if (session)
    {
      db_close_session (session);
    }
  return err_code;
}

int
ux_end_tran (int tran_type, bool reset_con_status, bool ddl_audit_log)
{
  int err_code = 0;

  /* A COMMIT cannot finish a stream still running. It rolls back and fails instead -- what every driver already
   * takes a failed END_TRAN to have done. */
  if (tran_type == CCI_TRAN_COMMIT && stream_from_is_open ())
    {
      err_code = ux_end_tran (CCI_TRAN_ROLLBACK, reset_con_status, ddl_audit_log);
      if (err_code < 0)
	{
	  return err_code;
	}
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1,
	      "a COMMIT inside an open stream session rolls the transaction back");
      return ERROR_INFO_SET (ER_STREAM_INVALID_USE, DBMS_ERROR_INDICATOR);
    }

  ux_end_tran_cleanup (tran_type);

  if (tran_type == CCI_TRAN_COMMIT)
    {
      err_code = db_commit_transaction ();
      if (err_code < 0)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}
    }
  else if (tran_type == CCI_TRAN_ROLLBACK)
    {
      /* the server ends any open stream session with the rollback, so this
       * connection is no longer holding one either */
      ux_stream_reset ();
      err_code = db_abort_transaction ();
      if (err_code < 0)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}
    }
  else
    {
      err_code = ERROR_INFO_SET (CAS_ER_INTERNAL, CAS_ERROR_INDICATOR);
    }

  if (err_code >= 0)
    {
      unset_xa_prepare_flag ();

      if (reset_con_status)
	{
	  assert_release (as_info->con_status == CON_STATUS_IN_TRAN || as_info->con_status == CON_STATUS_OUT_TRAN);
	  as_info->con_status = CON_STATUS_OUT_TRAN;
	  as_info->transaction_start_time = (time_t) 0;
	}

    }
  else
    {
      errors_in_transaction++;
    }


  if (cas_get_db_connect_status () == -1	/* DB_CONNECTION_STATUS_RESET */
      || need_reconnect_on_rctime ())
    {
      as_info->reset_flag = TRUE;
    }

  if (ddl_audit_log && tran_type != CCI_TRAN_COMMIT)
    {
      logddl_write_tran_str (LOGDDL_TRAN_TYPE_ABORT);
    }

  return err_code;
}

int
ux_end_session (void)
{
  return db_end_session ();
}

int
ux_get_row_count (T_NET_BUF * net_buf)
{
  int row_count, err;

  row_count = db_get_row_count_cache ();
  if (row_count == DB_ROW_COUNT_NOT_SET)
    {
      /* get the value from the server */
      err = db_get_row_count (&row_count);
      if (err != NO_ERROR)
	{
	  err = ERROR_INFO_SET (err, DBMS_ERROR_INDICATOR);
	  NET_BUF_ERR_SET (net_buf);
	  errors_in_transaction++;
	  return err;
	}
    }

  net_buf_cp_int (net_buf, NO_ERROR, NULL);	/* result code */
  net_buf_cp_int (net_buf, row_count, NULL);

  return NO_ERROR;
}

int
ux_get_last_insert_id (T_NET_BUF * net_buf)
{
  int err = NO_ERROR;
  DB_VALUE lid;

  db_make_null (&lid);

  err = db_get_last_insert_id (&lid);
  if (err != NO_ERROR)
    {
      err = ERROR_INFO_SET (err, DBMS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      errors_in_transaction++;
      return err;
    }

  net_buf_cp_int (net_buf, NO_ERROR, NULL);	/* result code */
  dbval_to_net_buf (&lid, net_buf, 1, 0, 1);

  db_value_clear (&lid);

  return NO_ERROR;
}

int
ux_execute (T_SRV_HANDLE * srv_handle, char flag, int max_col_size, int max_row, int argc, void **argv,
	    T_NET_BUF * net_buf, T_REQ_INFO * req_info, CACHE_TIME * clt_cache_time, int *clt_cache_reusable)
{
  int err_code;
  DB_VALUE *value_list = NULL;
  DB_VALUE value_inline[CAS_BIND_INLINE];
  int num_bind = 0;
  int i, n, stmt_id;
  DB_QUERY_RESULT *result = NULL;
  DB_SESSION *session;
  T_BROKER_VERSION client_version = req_info->client_version;
  bool recompile = false;
  bool compiled_with_values = false;

  char stmt_type;


  hm_qresult_end (srv_handle, FALSE);

  if (srv_handle->is_prepared == TRUE && srv_handle->query_info_flag == FALSE && (flag & CCI_EXEC_QUERY_INFO))
    {
      /* A statement was already prepared, but an user wants to see a plan for the statement after execution. See the
       * following Java codes: PreparedStatement ps = con.prepareStatement("..."); ((CUBRIDPreparedStatement)
       * ps).setQueryInfo(true); ps.executeQuery(); String plan = ((CUBRIDPreparedStatement) ps).getQueryplan(); In
       * this case, we just recompile the statement at execution time and writes its plan to a temporary plan dump
       * file. */
      srv_handle->is_prepared = FALSE;
      recompile = true;
      logddl_reset_query_text ();
    }

  if (srv_handle->is_prepared == FALSE)
    {
      hm_session_free (srv_handle);

      db_init_lexer_lineno ();
      session = db_open_buffer (srv_handle->sql_stmt);
      if (!session)
	{
	  err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
	  goto execute_error;
	}
      srv_handle->session = session;
    }
  else
    {
      session = (DB_SESSION *) srv_handle->session;
    }

  srv_handle->unexecuted_statements = 0;
  if (srv_handle->num_statements > 1)
    {
      /* only the first statement runs here (no CCI_EXEC_QUERY_ALL) */
      err_code = check_unexecuted_statements (srv_handle, 0, srv_handle->num_statements);
      if (err_code != NO_ERROR)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  goto execute_error;
	}
    }

  num_bind = srv_handle->num_markers;

  if (num_bind > 0)
    {
      err_code =
	make_bind_value_into (num_bind, argc, argv, value_inline, CAS_BIND_INLINE, &value_list, net_buf, DB_TYPE_NULL,
			      true);
      if (err_code < 0)
	{
	  goto execute_error;
	}
      note_internal_lob_upload_tokens (srv_handle, value_list, num_bind);

      /* a query replace fallback compiles the original without the values below, as a PREPARE does, because the
       * handle keeps that compilation and a compilation made with the values would keep them */
      if (srv_handle->is_prepared == TRUE || !srv_handle->replace_fallback)
	{
	  err_code = set_host_variables (session, num_bind, value_list);
	  if (err_code != NO_ERROR)
	    {
	      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	      goto execute_error;
	    }
	}
    }

  if (srv_handle->is_prepared == TRUE)
    {
      err_code = compile_and_check_result_columns (srv_handle, session, flag);
      if (err_code != NO_ERROR)
	{
	  goto execute_error;
	}
    }

  if (flag & CCI_EXEC_RETURN_GENERATED_KEYS)
    {
      db_session_set_return_generated_keys ((DB_SESSION *) srv_handle->session, true);
    }
  else
    {
      db_session_set_return_generated_keys ((DB_SESSION *) srv_handle->session, false);
    }

  if (srv_handle->is_prepared == FALSE)
    {
      if (flag & CCI_EXEC_QUERY_INFO)
	{
	  cas_log_query_info_init (srv_handle->id, flag & CCI_EXEC_ONLY_QUERY_PLAN);
	  srv_handle->query_info_flag = TRUE;
	}

      if (srv_handle->prepare_flag & CCI_PREPARE_XASL_CACHE_PINNED)
	{
	  db_session_set_xasl_cache_pinned (session, true, recompile);
	}

      stmt_id = db_compile_statement (session);
      if (stmt_id < 0 && srv_handle->replace_fallback && num_bind > 0 && db_statement_needs_bound_values (session))
	{
	  stmt_id = compile_original_with_values (srv_handle, num_bind, value_list, 0, flag);
	  session = (DB_SESSION *) srv_handle->session;
	  compiled_with_values = true;
	}
      if (session != NULL && session->statements && session->statements[0])
	{
	  int t_type = (stmt_id < 0) ? session->statements[0]->node_type : db_get_statement_type (session, stmt_id);
	  logddl_check_and_set_query_text (session->statements[0], t_type, session->parser);
	}

      if (stmt_id < 0)
	{
	  err_code = ERROR_INFO_SET (stmt_id, DBMS_ERROR_INDICATOR);
	  goto execute_error;
	}

      if (srv_handle->replace_fallback && num_bind > 0 && !compiled_with_values)
	{
	  err_code = set_host_variables (session, num_bind, value_list);
	  if (err_code != NO_ERROR)
	    {
	      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	      goto execute_error;
	    }
	}
    }
  else
    {
      if (flag & CCI_EXEC_ONLY_QUERY_PLAN)
	{
	  set_optimization_level (514);
	}

      stmt_id = srv_handle->q_result->stmt_id;
    }

  if (num_bind > 0)
    {
      err_code = check_internal_lob_content_binds (session, stmt_id, num_bind, argv, value_list);
      if (err_code < 0)
	{
	  goto execute_error;
	}
    }

  db_session_set_holdable ((DB_SESSION *) srv_handle->session, srv_handle->is_holdable);
  srv_handle->is_from_current_transaction = true;

  if (!(flag & CCI_EXEC_QUERY_INFO))
    {
      SQL_LOG2_EXEC_BEGIN (as_info->cur_sql_log2, stmt_id);
    }

  if (clt_cache_time)
    {
      db_set_client_cache_time (session, stmt_id, clt_cache_time);
    }

  /* the column info of the reply is read after the execution, so a handle that sends it in every reply commits
   * after the reply (ux_auto_commit) instead of at the end of the query, which would leave its locks behind */
  err_code =
    db_set_statement_auto_commit (session, srv_handle->auto_commit_mode
				  && !srv_handle->columns_in_execute_reply && !srv_handle->replace_fallback);
  if (err_code != NO_ERROR)
    {
      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
      goto execute_error;
    }

  hm_set_current_srv_handle (srv_handle->id);
  n = db_execute_and_keep_statement (session, stmt_id, &result);
  hm_set_current_srv_handle (-1);

  stmt_type = db_get_statement_type (session, stmt_id);
  update_query_execution_count (as_info, stmt_type);
  ux_note_executed (stmt_type);

  if (n < 0)
    {
      err_code = ERROR_INFO_SET (n, DBMS_ERROR_INDICATOR);
    }
  else if (clt_cache_time && db_is_client_cache_reusable (result))
    {
      *clt_cache_reusable = TRUE;
    }
  else if (result != NULL)
    {
      /* success; peek the values in tuples */
      (void) db_query_set_copy_tplvalue (result, 0 /* peek */ );
    }

  if (flag & CCI_EXEC_QUERY_INFO)
    {
      SQL_LOG2_EXEC_APPEND (as_info->cur_sql_log2, stmt_id, n, cas_log_query_plan_file (srv_handle->id));
      reset_optimization_level_as_saved ();
    }
  else
    {
      SQL_LOG2_EXEC_END (as_info->cur_sql_log2, stmt_id, n);
    }

  if (n < 0)
    {
      if (srv_handle->is_pooled && (n == ER_QPROC_INVALID_XASLNODE || n == ER_HEAP_UNKNOWN_OBJECT))
	{
	  err_code = ERROR_INFO_SET_FORCE (CAS_ER_STMT_POOLING, CAS_ERROR_INDICATOR);
	  goto execute_error;
	}
      err_code = ERROR_INFO_SET (n, DBMS_ERROR_INDICATOR);
      goto execute_error;
    }

  if (refuse_stream_client_cannot_carry (client_version, flag))
    {
      err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
      db_query_end (result);
      goto execute_error;
    }

  if (max_row > 0 && db_get_statement_type (session, stmt_id) == CUBRID_STMT_SELECT && *clt_cache_reusable == FALSE)
    {
      err_code = db_query_seek_tuple (result, max_row, 1);
      if (err_code < 0)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  goto execute_error;
	}
      else if (err_code == DB_CURSOR_END)
	{
	  n = db_query_tuple_count (result);
	}
      else
	{
	  n = max_row;
	}
      n = MIN (n, max_row);
    }

  net_buf_cp_int (net_buf, n, NULL);

  if (srv_handle->prepare_flag & CCI_PREPARE_XASL_CACHE_PINNED)
    {
      db_session_set_xasl_cache_pinned (session, false, false);
      srv_handle->prepare_flag &= ~CCI_PREPARE_XASL_CACHE_PINNED;
    }
  srv_handle->max_col_size = max_col_size;
  srv_handle->num_q_result = 1;
  srv_handle->q_result->result = (void *) result;
  srv_handle->q_result->tuple_count = n;
  srv_handle->cur_result = (void *) srv_handle->q_result;
  srv_handle->cur_result_index = 1;
  srv_handle->max_row = max_row;

  /* query replace self-healing: the handle was demoted to the original query
   * after a replacement-query execute failure and reached here via the
   * is_prepared == FALSE path, which recompiles srv_handle->sql_stmt but does
   * not update q_result.  Adopt the freshly compiled statement as prepared so
   * subsequent executes reuse it instead of recompiling every time.
   * Must run before the has_stmt_result_set() test below, which would otherwise
   * decide from the stale stmt_type left by the replacement query's prepare. */
  if (srv_handle->replace_fallback)
    {
      srv_handle->q_result->stmt_id = stmt_id;
      srv_handle->q_result->stmt_type = stmt_type;
      /* a statement that compiles only with the values is compiled with them on every execution, as a PREPARE
       * that deferred it */
      srv_handle->is_prepared = compiled_with_values ? FALSE : TRUE;
      srv_handle->replace_fallback = 0;
      /* the client holds the columns of the replacement query, so every execute reply sends the columns
       * of the statement it executed instead of comparing them */
      srv_handle->has_column_signature = false;
      srv_handle->columns_in_execute_reply = true;
    }

  if (has_stmt_result_set (srv_handle->q_result->stmt_type) == true)
    {
      /* the client has a result set to read, so the auto-commit waits for it.  CUBRID_STMT_CALL is the
       * one exception, and only while the handle is holdable: its value then outlives the commit, so the
       * commit need not wait.  every other type here keeps the previous behaviour of blocking it. */
      srv_handle->has_result_set = !call_value_survives_commit (srv_handle, srv_handle->q_result->stmt_type);

      if (srv_handle->is_holdable == true)
	{
	  srv_handle->q_result->is_holdable = true;
	  as_info->num_holdable_results++;
	}
    }

  db_get_cacheinfo (session, stmt_id, &srv_handle->use_plan_cache, &srv_handle->use_query_cache);

  if (do_commit_after_execute (*srv_handle))
    {
      req_info->need_auto_commit = TRAN_AUTOCOMMIT;
    }

  if (value_list)
    {
      for (i = 0; i < num_bind; i++)
	{
	  db_value_clear (&(value_list[i]));
	}
      if (value_list != value_inline)
	{
	  FREE_MEM (value_list);
	}
    }

  if (*clt_cache_reusable == TRUE)
    {
      net_buf_cp_byte (net_buf, 1);
      return 0;
    }
  else
    {
      net_buf_cp_byte (net_buf, 0);
    }

  err_code = execute_info_set (srv_handle, net_buf, client_version, flag);
  if (err_code != NO_ERROR)
    {
      goto execute_error;
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V2))
    {
      int result_cache_lifetime;
      char include_column_info;

      if (db_check_single_query (session) == NO_ERROR && !column_types_vary (srv_handle->q_result, client_version)
	  && !srv_handle->columns_in_execute_reply)
	{
	  include_column_info = 0;
	}
      else
	{
	  include_column_info = 1;
	}

      net_buf_cp_byte (net_buf, include_column_info);
      if (include_column_info == 1)
	{
	  result_cache_lifetime = get_client_result_cache_lifetime (session, stmt_id);

	  net_buf_cp_int (net_buf, result_cache_lifetime, NULL);
	  net_buf_cp_byte (net_buf, srv_handle->q_result->stmt_type);
	  net_buf_cp_int (net_buf,
			  (srv_handle->replace_rule_idx >= 0) ? srv_handle->num_orig_markers : srv_handle->num_markers,
			  NULL);
	  err_code =
	    prepare_column_list_info_set (session, srv_handle->prepare_flag, srv_handle->q_result, net_buf,
					  client_version);
	  if (err_code != NO_ERROR)
	    {
	      goto execute_error;
	    }
	}
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_int (net_buf, shm_shard_id, NULL);
    }

  return err_code;

execute_error:
  NET_BUF_ERR_SET (net_buf);

  ux_stream_give_up_after_error ();
  keep_internal_lob_uploads_for_retry (srv_handle);

  if (srv_handle->prepare_flag & CCI_PREPARE_XASL_CACHE_PINNED)
    {
      db_session_set_xasl_cache_pinned (session, false, false);
      srv_handle->prepare_flag &= ~CCI_PREPARE_XASL_CACHE_PINNED;
    }
  if (srv_handle->auto_commit_mode)
    {
      req_info->need_auto_commit = TRAN_AUTOROLLBACK;
    }

  errors_in_transaction++;

  if (value_list)
    {
      for (i = 0; i < num_bind; i++)
	{
	  db_value_clear (&(value_list[i]));
	}
      if (value_list != value_inline)
	{
	  FREE_MEM (value_list);
	}
    }
  return err_code;
}

int
ux_execute_all (T_SRV_HANDLE * srv_handle, char flag, int max_col_size, int max_row, int argc, void **argv,
		T_NET_BUF * net_buf, T_REQ_INFO * req_info, CACHE_TIME * clt_cache_time, int *clt_cache_reusable)
{
  int err_code;
  DB_VALUE *value_list = NULL;
  int num_bind = 0;
  int i;
  int n;
  int stmt_type = -1, stmt_id = -1;
  int q_res_idx;
  char is_prepared;
  char is_first_stmt = TRUE;
  DB_QUERY_RESULT *result = NULL;
  DB_SESSION *session = NULL;
  T_BROKER_VERSION client_version = req_info->client_version;
  T_QUERY_RESULT *q_result;
  char savepoint[BROKER_PATH_MAX];
  char is_savepoint = FALSE;
  int query_index = 0;
  bool compiled_with_values = false;

  srv_handle->query_info_flag = FALSE;

  is_prepared = srv_handle->is_prepared;

  hm_qresult_end (srv_handle, FALSE);

  if (is_prepared == TRUE)
    {
      session = (DB_SESSION *) srv_handle->session;
      stmt_id = srv_handle->q_result->stmt_id;
      stmt_type = srv_handle->q_result->stmt_type;
    }
  else
    {
      hm_session_free (srv_handle);

      db_init_lexer_lineno ();
      session = db_open_buffer (srv_handle->sql_stmt);
      if (!session)
	{
	  err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
	  goto execute_all_error;
	}
      srv_handle->session = session;
    }

  num_bind = srv_handle->num_markers;
  if (num_bind > 0)
    {
      err_code = make_bind_value (num_bind, argc, argv, &value_list, net_buf, DB_TYPE_NULL, true);
      if (err_code < 0)
	{
	  goto execute_all_error;
	}
      note_internal_lob_upload_tokens (srv_handle, value_list, num_bind);

      /* see ux_execute () */
      if (is_prepared == TRUE || !srv_handle->replace_fallback)
	{
	  err_code = set_host_variables (session, num_bind, value_list);
	  if (err_code != NO_ERROR)
	    {
	      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	      goto execute_all_error;
	    }
	}
    }

  if (is_prepared == TRUE)
    {
      err_code = compile_and_check_result_columns (srv_handle, session, flag);
      if (err_code != NO_ERROR)
	{
	  goto execute_all_error;
	}
    }

  q_res_idx = 0;
  db_rewind_statement (session);
  if (db_statement_count (session) > 1 && (!srv_handle->auto_commit_mode || !has_only_queries (session)))
    {
      /* CBRD-27763: in auto-commit too, for the retry of CAS_ER_STMT_POOLING below.  a text of queries only has
       * nothing to undo there, and the savepoint would make its commit flush the log */
      static CAS_TLS unsigned long long savepoint_count = 0;	/* a name is a transaction's: the session's count */

      snprintf (savepoint, BROKER_PATH_MAX, "__MSS$%20lld__", savepoint_count++);
      is_savepoint = (db_savepoint_transaction (savepoint) == NO_ERROR) ? TRUE : FALSE;
    }

  while (1)
    {
      if (flag & CCI_EXEC_RETURN_GENERATED_KEYS)
	{
	  db_session_set_return_generated_keys ((DB_SESSION *) srv_handle->session, true);
	}
      else
	{
	  db_session_set_return_generated_keys ((DB_SESSION *) srv_handle->session, false);
	}

      if (is_prepared == FALSE)
	{
	  if (srv_handle->prepare_flag & CCI_PREPARE_XASL_CACHE_PINNED)
	    {
	      db_session_set_xasl_cache_pinned (session, true, false);
	    }

	  query_index = session->stmt_ndx;
	  stmt_id = db_compile_statement (session);
	  if (stmt_id < 0 && srv_handle->replace_fallback && num_bind > 0 && !compiled_with_values
	      && db_statement_needs_bound_values (session))
	    {
	      stmt_id = compile_original_with_values (srv_handle, num_bind, value_list, query_index, flag);
	      session = (DB_SESSION *) srv_handle->session;
	      compiled_with_values = true;
	    }
	  if (stmt_id == 0)
	    {
	      break;
	    }

	  if (session != NULL && session->statements && session->statements[query_index])
	    {
	      int t_type =
		(stmt_id < 0) ? session->statements[query_index]->node_type : db_get_statement_type (session, stmt_id);
	      logddl_check_and_set_query_text (session->statements[query_index], t_type, session->parser);
	    }

	  if (stmt_id < 0)
	    {
	      err_code = ERROR_INFO_SET (stmt_id, DBMS_ERROR_INDICATOR);
	      goto execute_all_error;
	    }

	  stmt_type = db_get_statement_type (session, stmt_id);
	  if (stmt_type < 0)
	    {
	      err_code = ERROR_INFO_SET (stmt_type, DBMS_ERROR_INDICATOR);
	      goto execute_all_error;
	    }

	  if (srv_handle->replace_fallback && num_bind > 0 && !compiled_with_values)
	    {
	      err_code = set_host_variables (session, num_bind, value_list);
	      if (err_code != NO_ERROR)
		{
		  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
		  goto execute_all_error;
		}
	    }
	}

      if (num_bind > 0)
	{
	  err_code = check_internal_lob_content_binds (session, stmt_id, num_bind, argv, value_list);
	  if (err_code < 0)
	    {
	      goto execute_all_error;
	    }
	}

      db_session_set_holdable ((DB_SESSION *) srv_handle->session, srv_handle->is_holdable);
      srv_handle->is_from_current_transaction = true;

      if (clt_cache_time)
	{
	  db_set_client_cache_time (session, stmt_id, clt_cache_time);
	}

      /* see ux_execute () */
      err_code =
	db_set_statement_auto_commit (session, srv_handle->auto_commit_mode
				      && !srv_handle->columns_in_execute_reply && !srv_handle->replace_fallback);
      if (err_code != NO_ERROR)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  goto execute_all_error;
	}

      hm_set_current_srv_handle (srv_handle->id);
      SQL_LOG2_EXEC_BEGIN (as_info->cur_sql_log2, stmt_id);
      n = db_execute_and_keep_statement (session, stmt_id, &result);
      SQL_LOG2_EXEC_END (as_info->cur_sql_log2, stmt_id, n);
      hm_set_current_srv_handle (-1);

      update_query_execution_count (as_info, stmt_type);
      ux_note_executed (stmt_type);

      if (n < 0)
	{
	  err_code = ERROR_INFO_SET (n, DBMS_ERROR_INDICATOR);

	  if (srv_handle->is_pooled && (n == ER_QPROC_INVALID_XASLNODE || n == ER_HEAP_UNKNOWN_OBJECT))
	    {
	      /* CBRD-27763: the driver prepares and runs the whole text again after CAS_ER_STMT_POOLING, and the
	       * auto-commit is not rolled back for it, so the statements that already ran are undone first.  if they
	       * cannot be, the error is returned as it is.  without a savepoint, there must be nothing to undo: a query
	       * may have changed data too (a click counter). */
	      if (is_first_stmt == TRUE)
		{
		  err_code = ERROR_INFO_SET_FORCE (CAS_ER_STMT_POOLING, CAS_ERROR_INDICATOR);
		}
	      else if (is_savepoint ? db_abort_to_savepoint (savepoint) == NO_ERROR : !tran_has_updated ())
		{
		  is_savepoint = FALSE;
		  err_code = ERROR_INFO_SET_FORCE (CAS_ER_STMT_POOLING, CAS_ERROR_INDICATOR);
		}
	    }
	  goto execute_all_error;
	}
      else if (clt_cache_time && db_is_client_cache_reusable (result))
	{
	  *clt_cache_reusable = TRUE;
	}
      else if (result != NULL)
	{
	  /* success; peek the values in tuples */
	  (void) db_query_set_copy_tplvalue (result, 0 /* peek */ );
	}

      if (max_row > 0 && db_get_statement_type (session, stmt_id) == CUBRID_STMT_SELECT && *clt_cache_reusable == FALSE)
	{
	  err_code = db_query_seek_tuple (result, max_row, 1);
	  if (err_code < 0)
	    {
	      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	      goto execute_all_error;
	    }
	  else if (err_code == DB_CURSOR_END)
	    {
	      n = db_query_tuple_count (result);
	    }
	  else
	    {
	      n = max_row;
	    }
	  n = MIN (n, max_row);
	}

      if (is_first_stmt == TRUE)
	{
	  net_buf_cp_int (net_buf, n, NULL);
	  srv_handle->num_q_result = 0;
	  is_first_stmt = FALSE;
	}

      q_res_idx = srv_handle->num_q_result;
      srv_handle->q_result =
	(T_QUERY_RESULT *) REALLOC (srv_handle->q_result, sizeof (T_QUERY_RESULT) * (q_res_idx + 1));
      if (srv_handle->q_result == NULL)
	{
	  db_query_end (result);
	  err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	  goto execute_all_error;
	}

      q_result = &(srv_handle->q_result[q_res_idx]);

      if (is_prepared == FALSE)
	{
	  hm_qresult_clear (q_result);
	  q_result->stmt_type = stmt_type;
	  q_result->stmt_id = stmt_id;
	}

      db_get_cacheinfo (session, stmt_id, &srv_handle->use_plan_cache, &srv_handle->use_query_cache);

      q_result->result = result;
      q_result->tuple_count = n;
      srv_handle->num_q_result++;
      is_prepared = FALSE;

      if (has_stmt_result_set (q_result->stmt_type) == true)
	{
	  /* as in ux_execute (), only a holdable CUBRID_STMT_CALL lets the auto-commit go ahead.  the
	   * flag is raised, never cleared: one statement of the batch still holding the client back is
	   * enough to make the whole handle wait. */
	  if (!call_value_survives_commit (srv_handle, q_result->stmt_type))
	    {
	      srv_handle->has_result_set = true;
	    }

	  if (srv_handle->is_holdable == true)
	    {
	      q_result->is_holdable = true;
	      as_info->num_holdable_results++;
	    }
	}

      if ((db_statement_count (session) > 1 && refuse_stream_opened_mid_request ())
	  || refuse_stream_client_cannot_carry (req_info->client_version, flag))
	{
	  err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
	  goto execute_all_error;
	}
    }

  if (srv_handle->prepare_flag & CCI_PREPARE_XASL_CACHE_PINNED)
    {
      db_session_set_xasl_cache_pinned (session, false, false);
      srv_handle->prepare_flag &= ~CCI_PREPARE_XASL_CACHE_PINNED;
    }
  srv_handle->max_row = max_row;
  srv_handle->max_col_size = max_col_size;
  srv_handle->cur_result = (void *) srv_handle->q_result;
  srv_handle->cur_result_index = 1;

  /* query replace self-healing: adopt the recompiled original as prepared (see
   * ux_execute).  q_result->stmt_id/stmt_type were already set above for the
   * is_prepared == FALSE path, so only the handle flag needs flipping. */
  if (srv_handle->replace_fallback)
    {
      /* see ux_execute () */
      srv_handle->is_prepared = compiled_with_values ? FALSE : TRUE;
      srv_handle->replace_fallback = 0;
      srv_handle->has_column_signature = false;
      srv_handle->columns_in_execute_reply = true;
    }
  else if (db_statement_count (session) > 1 && !srv_handle->compiles_with_values)
    {
      /* CBRD-27763: prepared again after an execution that failed (execute_all_error) */
      srv_handle->is_prepared = TRUE;
    }

  if (do_commit_after_execute (*srv_handle))
    {
      req_info->need_auto_commit = TRAN_AUTOCOMMIT;
    }

  if (value_list)
    {
      for (i = 0; i < num_bind; i++)
	{
	  db_value_clear (&(value_list[i]));
	}
      FREE_MEM (value_list);
    }

  if (*clt_cache_reusable == TRUE)
    {
      net_buf_cp_byte (net_buf, 1);
      return 0;
    }
  else
    {
      net_buf_cp_byte (net_buf, 0);
    }

  err_code = execute_info_set (srv_handle, net_buf, client_version, flag);
  if (err_code != NO_ERROR)
    {
      goto execute_all_error;
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V2))
    {
      int result_cache_lifetime;
      char include_column_info;

      if (db_check_single_query (session) == NO_ERROR && !column_types_vary (&srv_handle->q_result[0], client_version)
	  && !srv_handle->columns_in_execute_reply)
	{
	  include_column_info = 0;
	}
      else
	{
	  include_column_info = 1;
	}

      net_buf_cp_byte (net_buf, include_column_info);
      if (include_column_info == 1)
	{
	  result_cache_lifetime = get_client_result_cache_lifetime (session, stmt_id);

	  net_buf_cp_int (net_buf, result_cache_lifetime, NULL);
	  net_buf_cp_byte (net_buf, srv_handle->q_result[0].stmt_type);
	  net_buf_cp_int (net_buf,
			  (srv_handle->replace_rule_idx >= 0) ? srv_handle->num_orig_markers : srv_handle->num_markers,
			  NULL);
	  err_code =
	    prepare_column_list_info_set (session, srv_handle->prepare_flag, &srv_handle->q_result[0], net_buf,
					  client_version);
	  if (err_code != NO_ERROR)
	    {
	      goto execute_all_error;
	    }
	}
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_int (net_buf, shm_shard_id, NULL);
    }

  return err_code;

execute_all_error:
  NET_BUF_ERR_SET (net_buf);

  if (session != NULL && db_statement_count (session) > 1)
    {
      /* CBRD-27763: the session stays at the statement that failed, and the next execution would go on after it: that
       * one opens the text again and starts from the first statement */
      srv_handle->is_prepared = FALSE;
    }

  ux_stream_give_up_after_error ();
  keep_internal_lob_uploads_for_retry (srv_handle);

  if (srv_handle->prepare_flag & CCI_PREPARE_XASL_CACHE_PINNED)
    {
      db_session_set_xasl_cache_pinned (session, false, false);
      srv_handle->prepare_flag &= ~CCI_PREPARE_XASL_CACHE_PINNED;
    }
  if (srv_handle->auto_commit_mode)
    {
      req_info->need_auto_commit = TRAN_AUTOROLLBACK;
    }
  else if (is_savepoint)
    {
      db_abort_to_savepoint (savepoint);
    }

  errors_in_transaction++;

  if (value_list)
    {
      for (i = 0; i < num_bind; i++)
	{
	  db_value_clear (&(value_list[i]));
	}
      FREE_MEM (value_list);
    }
  return err_code;
}

extern DB_VALUE *db_get_hostvars (DB_SESSION * session);

int
ux_execute_call (T_SRV_HANDLE * srv_handle, char flag, int max_col_size, int max_row, int argc, void **argv,
		 T_NET_BUF * net_buf, T_REQ_INFO * req_info, CACHE_TIME * clt_cache_time, int *clt_cache_reusable)
{
  int err_code;
  DB_VALUE *value_list = NULL, *out_vals;
  int num_bind = 0;
  int i, j;
  int n;
  int stmt_id;
  DB_QUERY_RESULT *result = NULL;
  DB_SESSION *session;
  T_BROKER_VERSION client_version = req_info->client_version;
  T_PREPARE_CALL_INFO *call_info;

  char stmt_type;


  call_info = srv_handle->prepare_call_info;
  srv_handle->query_info_flag = FALSE;
  hm_qresult_end (srv_handle, FALSE);
  srv_handle->is_from_current_transaction = true;
  session = (DB_SESSION *) srv_handle->session;

  srv_handle->unexecuted_statements = 0;
  if (srv_handle->num_statements > 1)
    {
      /* only the CALL runs here, with CCI_EXEC_QUERY_ALL too */
      err_code = check_unexecuted_statements (srv_handle, 0, srv_handle->num_statements);
      if (err_code != NO_ERROR)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  goto execute_error;
	}
    }

  num_bind = srv_handle->num_markers;

  if (num_bind > 0)
    {
      err_code = make_bind_value (num_bind, argc, argv, &value_list, net_buf, DB_TYPE_NULL, true);
      if (err_code < 0)
	{
	  goto execute_error;
	}
      note_internal_lob_upload_tokens (srv_handle, value_list, num_bind);

      if (call_info->is_first_out)
	{
	  err_code = set_host_variables (session, num_bind - 1, &(value_list[1]));
	}
      else
	{
	  err_code = set_host_variables (session, num_bind, value_list);
	}
      if (err_code != NO_ERROR)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  goto execute_error;
	}
    }

  stmt_id = srv_handle->q_result->stmt_id;

  hm_set_current_srv_handle (srv_handle->id);
  jsp_set_prepare_call ();
  n = db_execute_and_keep_statement (session, stmt_id, &result);
  jsp_unset_prepare_call ();
  hm_set_current_srv_handle (-1);


  stmt_type = db_get_statement_type (session, stmt_id);
  update_query_execution_count (as_info, stmt_type);
  ux_note_executed (stmt_type);


  if (n < 0)
    {
      err_code = ERROR_INFO_SET (n, DBMS_ERROR_INDICATOR);
      goto execute_error;
    }

  if (result != NULL)
    {
      /* success; copy the values in tuples */
      (void) db_query_set_copy_tplvalue (result, 1 /* copy */ );
    }

  i = 0;
  if (call_info->is_first_out)
    {
      if (result != NULL)
	{
	  err_code = db_query_get_tuple_value (result, 0, ((DB_VALUE **) call_info->dbval_args)[0]);
	  if (err_code != NO_ERROR)
	    {
	      db_query_end (result);
	      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	      goto execute_error;
	    }
	}
      i++;
    }

  out_vals = db_get_hostvars (session);

  for (j = 0; i < call_info->num_args; i++, j++)
    {
      *(((DB_VALUE **) call_info->dbval_args)[i]) = out_vals[j];
    }
  net_buf_cp_int (net_buf, n, NULL);

  srv_handle->max_col_size = max_col_size;
  srv_handle->num_q_result = 1;
  /* only the tuple count went into net_buf above: the return value and the out arguments stay in
   * prepare_call_info until the client fetches them.  so the transaction has to stay open until
   * fetch_call () hands them over, and longer still when the call handed back a cursor. */
  srv_handle->has_result_set = call_returns_cursor (call_info) || call_has_fetchable_output (call_info);
  srv_handle->q_result->result = (void *) result;
  srv_handle->q_result->tuple_count = n;
  srv_handle->cur_result = (void *) srv_handle->q_result;
  srv_handle->cur_result_index = 1;
  srv_handle->max_row = max_row;

  if (srv_handle->is_holdable == true)
    {
      srv_handle->q_result->is_holdable = true;
      as_info->num_holdable_results++;
    }

  if (do_commit_after_execute (*srv_handle))
    {
      req_info->need_auto_commit = TRAN_AUTOCOMMIT;
    }

  if (value_list)
    {
      for (i = 0; i < num_bind; i++)
	{
	  db_value_clear (&(value_list[i]));
	}
      FREE_MEM (value_list);
    }

  net_buf_cp_byte (net_buf, 0);	/* client cache reusable - always false */

  err_code = execute_info_set (srv_handle, net_buf, client_version, flag);
  if (err_code != NO_ERROR)
    {
      goto execute_error;
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V2))
    {
      int result_cache_lifetime;
      char include_column_info;

      if (db_check_single_query (session) == NO_ERROR)
	{
	  include_column_info = 0;
	}
      else
	{
	  include_column_info = 1;
	}

      net_buf_cp_byte (net_buf, include_column_info);
      if (include_column_info == 1)
	{
	  result_cache_lifetime = get_client_result_cache_lifetime (session, stmt_id);

	  net_buf_cp_int (net_buf, result_cache_lifetime, NULL);
	  net_buf_cp_byte (net_buf, srv_handle->q_result->stmt_type);
	  net_buf_cp_int (net_buf, srv_handle->num_markers, NULL);
	  err_code =
	    prepare_column_list_info_set (session, srv_handle->prepare_flag, srv_handle->q_result, net_buf,
					  client_version);
	  if (err_code != NO_ERROR)
	    {
	      goto execute_error;
	    }
	}
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_int (net_buf, shm_shard_id, NULL);
    }

  return err_code;

execute_error:
  NET_BUF_ERR_SET (net_buf);
  keep_internal_lob_uploads_for_retry (srv_handle);
  if (value_list)
    {
      for (i = 0; i < num_bind; i++)
	{
	  db_value_clear (&(value_list[i]));
	}
      FREE_MEM (value_list);
    }
  return err_code;
}

int
ux_next_result (T_SRV_HANDLE * srv_handle, char flag, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  int err_code;
  T_QUERY_RESULT *cur_result;
  T_QUERY_RESULT *prev_result;
  T_BROKER_VERSION client_version = req_info->client_version;

  if (srv_handle == NULL || srv_handle->schema_type >= CCI_SCH_FIRST)
    {
      err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);

      cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false, "next_result %s%d", "error:", err_info.err_number);

      goto next_result_error;
    }

  if (srv_handle->cur_result_index >= srv_handle->num_q_result)
    {
      err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_RESULT_SET, CAS_ERROR_INDICATOR);
      goto next_result_error;
    }

  if (srv_handle->cur_result_index > 0)
    {
      prev_result = &(srv_handle->q_result[srv_handle->cur_result_index - 1]);
      if (prev_result->result && flag != CCI_KEEP_CURRENT_RESULT)
	{
	  db_query_end ((DB_QUERY_RESULT *) (prev_result->result));
	  prev_result->result = NULL;
	}
    }

  cur_result = &(srv_handle->q_result[srv_handle->cur_result_index]);

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */

  /* result msg */
  net_buf_cp_int (net_buf, cur_result->tuple_count, NULL);
  net_buf_cp_byte (net_buf, cur_result->stmt_type);

  err_code =
    prepare_column_list_info_set ((DB_SESSION *) srv_handle->session, srv_handle->prepare_flag, cur_result, net_buf,
				  client_version);
  if (err_code < 0)
    {
      goto next_result_error;
    }

  srv_handle->cur_result = cur_result;
  (srv_handle->cur_result_index)++;

  if (!has_stmt_result_set (cur_result->stmt_type))
    {
      if (check_auto_commit_after_getting_result (srv_handle) == true)
	{
	  ux_stream_result_set_commit (req_info);
	}
    }

  return 0;

next_result_error:
  NET_BUF_ERR_SET (net_buf);
  return err_code;
}

int
ux_execute_batch (int argc, void **argv, T_NET_BUF * net_buf, T_REQ_INFO * req_info, char auto_commit_mode)
{
  int query_index;
  int err_code, sql_size, res_count, stmt_id;
  int num_query_offset;
  int num_statements = 0;
  bool use_plan_cache, use_query_cache;
  char *sql_stmt, *err_msg;
  char stmt_type;
  DB_SESSION *session;
  DB_QUERY_RESULT *result;
  DB_VALUE val;
  DB_OBJECT *ins_obj_p;
  T_OBJECT ins_oid;
  T_BROKER_VERSION client_version = req_info->client_version;
  char no_statement[1] = { '\0' };

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */
  net_buf_cp_int (net_buf, argc, &num_query_offset);	/* result msg. num_query */

  logddl_set_execute_type (LOGDDL_RUN_EXECUTE_BATCH_FUNC);

  for (query_index = 0; query_index < argc; query_index++)
    {
      use_plan_cache = false;
      use_query_cache = false;

      /* each query of the batch reports its own outcome */
      er_stmt_fail_next ();
      ws_free_deferred_objects ();

      net_arg_get_str (&sql_stmt, &sql_size, argv[query_index]);
      if (sql_stmt == NULL)
	{
	  sql_stmt = no_statement;
	}
      cas_log_write_nonl (0, false, "batch %d : ", query_index + 1);
      cas_log_compile_begin_write_query_string_nonl (sql_stmt, strlen (sql_stmt), NULL);

      db_init_lexer_lineno ();
      session = db_open_buffer (sql_stmt);
      if (!session)
	{
	  cas_log_compile_end_write_query_string_nonl (sql_stmt, strlen (sql_stmt), NULL);
	  cas_log_write2 ("%s", "");
	  goto batch_error;
	}
      else
	{
	  assert (session->parser);
	  cas_log_compile_end_write_query_string_nonl (sql_stmt, strlen (sql_stmt), &session->parser->hide_pwd_info);
	}

      /* a query of the batch runs only its first statement: ERROR refuses it here, before it compiles, and batch_error
       * reports the error set; IGNORE notes it once the query has run */
      num_statements = db_statement_count (session);
      if (num_statements > 1 && check_unexecuted_statements (NULL, query_index + 1, num_statements) != NO_ERROR)
	{
	  goto batch_error;
	}

      SQL_LOG2_COMPILE_BEGIN (as_info->cur_sql_log2, sql_stmt);

      stmt_id = db_compile_statement (session);

      stmt_id = er_stmt_fail_resolve (stmt_id);

      assert ((stmt_id < 0) || (stmt_id == 1));
      if (session->statements && session->statements[0])
	{
	  int t_type = (stmt_id < 0) ? session->statements[0]->node_type : db_get_statement_type (session, stmt_id);
	  logddl_check_and_set_query_text (session->statements[0], t_type, session->parser);
	}

      if (stmt_id < 0)
	{
	  cas_log_write2 ("%s", "");
	  goto batch_error;
	}

      stmt_type = db_get_statement_type (session, stmt_id);
      if (stmt_type < 0)
	{
	  cas_log_write2 ("%s", "");
	  goto batch_error;
	}

      SQL_LOG2_EXEC_BEGIN (as_info->cur_sql_log2, stmt_id);
      db_get_cacheinfo (session, stmt_id, &use_plan_cache, &use_query_cache);
      cas_log_write2 (" %s", use_plan_cache ? "(PC)" : "");

      if (db_set_statement_auto_commit (session, auto_commit_mode) != NO_ERROR)
	{
	  cas_log_write2 ("%s", "");
	  goto batch_error;
	}

      res_count = db_execute_statement (session, stmt_id, &result);
      SQL_LOG2_EXEC_END (as_info->cur_sql_log2, stmt_id, res_count);

      update_query_execution_count (as_info, stmt_type);

      if (er_stmt_fail_get () != NO_ERROR)
	{
	  int resolved = tran_stmt_fail_resolve (res_count, stmt_type);

	  if (res_count >= 0 && resolved < 0 && result != NULL)
	    {
	      db_query_end (result);
	      result = NULL;
	    }
	  res_count = resolved;
	}

      if (res_count < 0)
	{
	  goto batch_error;
	}

      if (refuse_stream_opened_mid_request ())
	{
	  db_query_end (result);
	  goto batch_error;
	}

      if (num_statements > 1)
	{
	  /* MULTI_STATEMENT_UNEXECUTED=IGNORE: the first statement ran */
	  char batch_name[32];

	  snprintf (batch_name, sizeof (batch_name), "batch %d", query_index + 1);
	  log_skipped_statements (0, batch_name, num_statements);
	}

      /* success; peek the values in tuples */
      if (result != NULL)
	{
	  (void) db_query_set_copy_tplvalue (result, 0 /* peek */ );
	}

      db_make_null (&val);
      memset (&ins_oid, 0, sizeof (T_OBJECT));

      if ((stmt_type == CUBRID_STMT_INSERT) && (res_count == 1) && (result != NULL)
	  && (db_query_get_tuple_value (result, 0, &val) >= 0))
	{
	  ins_obj_p = (db_value_type (&val) == DB_TYPE_OBJECT) ? db_get_object (&val) : NULL;
	  dbobj_to_casobj (ins_obj_p, &ins_oid);
	  db_value_clear (&val);
	}

      db_query_end (result);
      db_close_session (session);
      session = NULL;

      /* before the reply: a query whose commit found no memory is rolled back */
      if (auto_commit_mode == TRUE && db_commit_transaction () == ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  goto batch_error;
	}

      net_buf_cp_byte (net_buf, stmt_type);
      net_buf_cp_int (net_buf, res_count, NULL);
      net_buf_cp_object (net_buf, &ins_oid);

      logddl_set_msg ("execute_batch %d%s", query_index + 1, auto_commit_mode == TRUE ? " auto_commit" : "");
      logddl_write ();
      continue;

    batch_error:
      stmt_type = CUBRID_MAX_STMT_TYPE;

      err_code = db_error_code ();
      if (err_code < 0)
	{
	  logddl_set_err_code (err_code);
	  if (auto_commit_mode == FALSE
	      && (ER_IS_SERVER_DOWN_ERROR (err_code) || ER_IS_ABORTED_DUE_TO_DEADLOCK (err_code)))
	    {
	      if (session != NULL)
		{
		  db_close_session (session);
		}

	      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	      goto execute_batch_error;
	    }
	  else
	    {
	      err_msg = (char *) db_error_string (1);
	      errors_in_transaction++;
	    }
	}
      else
	{
	  err_code = -1;
	  err_msg = (char *) "";
	}

      net_buf_cp_byte (net_buf, stmt_type);

      if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V3))
	{
	  net_buf_cp_int (net_buf, DBMS_ERROR_INDICATOR, NULL);
	}
      net_buf_cp_int (net_buf, err_code, NULL);
      net_buf_cp_int (net_buf, strlen (err_msg) + 1, NULL);
      net_buf_cp_str (net_buf, err_msg, strlen (err_msg) + 1);

      /* the next statement must not run inside a stream this one opened; only after the error is copied, as
       * giving up may set one of its own */
      ux_stream_give_up_after_error ();

      if (session)
	{
	  db_close_session (session);
	}

      if (auto_commit_mode == TRUE)
	{
	  db_abort_transaction ();
	}
      logddl_set_msg ("execute_batch %d%s", query_index + 1, auto_commit_mode == TRUE ? " auto_rollback" : "");
      logddl_write ();

      if (err_code == ER_INTERRUPTED)
	{
	  net_buf_overwrite_int (net_buf, num_query_offset, query_index + 1);
	  break;
	}
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_int (net_buf, shm_shard_id, NULL);
    }
  logddl_write_end ();
  return 0;

execute_batch_error:
  NET_BUF_ERR_SET (net_buf);
  ux_stream_give_up_after_error ();
  errors_in_transaction++;

  logddl_set_msg ("execute_batch %d%s", query_index + 1, auto_commit_mode == TRUE ? " auto_rollback" : "");
  logddl_write ();
  logddl_write_end ();
  return err_code;
}

int
ux_execute_array (T_SRV_HANDLE * srv_handle, int argc, void **argv, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  DB_VALUE *value_list = NULL;
  int err_code;
  int i, num_bind_params = 0, num_bind = 0;
  int num_markers;
  int stmt_id = -1;
  int first_value;
  int res_count;
  int num_query;
  int num_query_msg_offset;
  char is_prepared;
  char *err_msg;
  DB_SESSION *session = NULL;
  DB_QUERY_RESULT *result;
  int stmt_type = -1;
  T_OBJECT ins_oid;
  DB_VALUE val;
  DB_OBJECT *ins_obj_p;
  T_BROKER_VERSION client_version = req_info->client_version;
  int retried_query_num = 0;
  void **remap_argv = NULL;	/* rewritten bind vector (query replace); freed at the end, as argv may point to it */
  int failed_rows = 0;		/* rows that errored in this batch */
  int qr_rep_err = 0;		/* representative error: the first failed row's */
  int input_stride;		/* bind values consumed per row */

  if (srv_handle == NULL || srv_handle->schema_type >= CCI_SCH_FIRST)
    {
      err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);
      goto execute_array_error;
    }

  if (srv_handle->prepare_flag & CCI_PREPARE_CALL)
    {
      net_buf_cp_int (net_buf, 0, NULL);	/* result code */
      net_buf_cp_int (net_buf, 0, NULL);	/* num_query */
      goto return_success;
    }

  srv_handle->unexecuted_statements = 0;
  if (srv_handle->num_statements > 1)
    {
      /* each row runs only the first statement */
      err_code = check_unexecuted_statements (srv_handle, 0, srv_handle->num_statements);
      if (err_code != NO_ERROR)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  goto execute_array_error;
	}
    }

  hm_qresult_end (srv_handle, FALSE);
  is_prepared = srv_handle->is_prepared;

  if (is_prepared == FALSE)
    {
      hm_session_free (srv_handle);
    }
  else
    {
      session = (DB_SESSION *) srv_handle->session;
      stmt_id = srv_handle->q_result->stmt_id;
    }

  num_markers = srv_handle->num_markers;
  if (num_markers < 1)
    {
      if (srv_handle->replace_rule_idx >= 0 && srv_handle->num_orig_markers > 0)
	{
	  /* query replace BIND_MAP case (1): the replacement query has no marker (e.g. a rule
	   * that pins the original's marker to a constant) while the driver still bound K_orig
	   * values per row.  fall through: the batch loop below uses num_orig_markers as the
	   * input stride to derive the row count and executes the replacement once per row
	   * with no bind value. */
	}
      else
	{
	  net_buf_cp_int (net_buf, 0, NULL);	/* result code */
	  net_buf_cp_int (net_buf, 0, NULL);	/* num_query */
	  goto return_success;
	}
    }

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */

  num_query = 0;
  net_buf_cp_int (net_buf, num_query, &num_query_msg_offset);

  if (argc <= 1)
    {
      goto return_success;
    }

  /* when the prepared statement was rewritten, the driver lays out the bind
   * values by the ORIGINAL query's markers (K_orig = num_orig_markers) for each
   * row, but this handle executes the replacement query whose markers
   * (K_replace = num_markers) may be reordered/reduced.  rebuild the per-row
   * bind vector into the replacement layout before make_bind_value
   */
  if (srv_handle->replace_rule_idx >= 0)
    {
      int num_orig_binds = srv_handle->num_orig_markers;
      int num_replace_binds = srv_handle->num_markers;
      const short *src_orig_pos;

      assert (num_replace_binds <= QR_MAX_BINDS);

      src_orig_pos = qr_get_bind_src (srv_handle->replace_rule_idx);
      if (src_orig_pos != NULL)
	{
	  int total_pairs = argc / 2;
	  int rows, r, j;

	  if (num_orig_binds <= 0 || (total_pairs % num_orig_binds) != 0)
	    {
	      err_code = ERROR_INFO_SET (CAS_ER_NUM_BIND, CAS_ERROR_INDICATOR);
	      goto execute_array_error;
	    }
	  rows = total_pairs / num_orig_binds;

	  remap_argv = (void **) MALLOC (sizeof (void *) * 2 * num_replace_binds * rows);
	  if (remap_argv == NULL)
	    {
	      err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	      goto execute_array_error;
	    }

	  for (r = 0; r < rows; r++)
	    {
	      for (j = 0; j < num_replace_binds; j++)
		{
		  int dst = 2 * (r * num_replace_binds + j);
		  int src = 2 * (r * num_orig_binds + (src_orig_pos[j] - 1));

		  remap_argv[dst] = argv[src];	/* type  */
		  remap_argv[dst + 1] = argv[src + 1];	/* value */
		}
	    }

	  argv = remap_argv;
	  argc = 2 * num_replace_binds * rows;
	}
    }

  num_bind_params = num_bind = argc / 2;

  /* values consumed per row.  normally the replacement query's marker count, but a
   * markerless replacement (K_replace == 0) still receives K_orig values per row from the
   * driver, so consume those to derive the row count while binding nothing. */
  input_stride = num_markers;
  if (srv_handle->replace_rule_idx >= 0 && num_markers == 0 && srv_handle->num_orig_markers > 0)
    {
      input_stride = srv_handle->num_orig_markers;
      if ((num_bind % input_stride) != 0)
	{
	  err_code = ERROR_INFO_SET (CAS_ER_NUM_BIND, CAS_ERROR_INDICATOR);
	  goto execute_array_error;
	}
    }

  /* value_list now owns the bind values, but argv may be remap_argv: the bind check of each row reads its types */
  err_code = make_bind_value (num_bind, argc, argv, &value_list, net_buf, DB_TYPE_NULL, true);
  if (err_code < 0)
    {
      goto execute_array_error;
    }
  note_internal_lob_upload_tokens (srv_handle, value_list, num_bind);

  first_value = 0;

  while (input_stride > 0 && num_bind >= input_stride)
    {
      num_query++;

      /* each row reports its own outcome */
      er_stmt_fail_next ();
      ws_free_deferred_objects ();

      if (is_prepared == FALSE)
	{
	  db_init_lexer_lineno ();
	  session = db_open_buffer (srv_handle->sql_stmt);
	  if (!session)
	    {
	      goto exec_db_error;
	    }
	}

      if (num_markers > 0)
	{
	  err_code = set_host_variables (session, num_markers, &(value_list[first_value]));
	  if (err_code != NO_ERROR)
	    {
	      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	      goto exec_db_error;
	    }
	}

      if (is_prepared == TRUE && check_result_columns (srv_handle, session, 0, false) != NO_ERROR)
	{
	  goto exec_db_error;
	}

      if (is_prepared == FALSE)
	{
	  if (srv_handle->prepare_flag & CCI_PREPARE_XASL_CACHE_PINNED)
	    {
	      db_session_set_xasl_cache_pinned (session, true, false);
	    }

	  stmt_id = db_compile_statement (session);
	  stmt_id = er_stmt_fail_resolve (stmt_id);

	  // TODO: It is not clear which route to take to reach here.
	  if (session->statements && session->statements[0])
	    {
	      int tmp_type;
	      tmp_type = (stmt_id < 0) ? session->statements[0]->node_type : db_get_statement_type (session, stmt_id);
	      logddl_check_and_set_query_text (session->statements[0], tmp_type, session->parser);
	    }

	  if (stmt_id < 0)
	    {
	      goto exec_db_error;
	    }
	}

      if (num_markers > 0
	  && check_internal_lob_content_binds (session, stmt_id, num_markers, argv + 2 * first_value,
					       &value_list[first_value]) < 0)
	{
	  goto exec_db_error;
	}

      err_code = db_set_statement_auto_commit (session, srv_handle->auto_commit_mode);
      if (err_code != NO_ERROR)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  goto exec_db_error;
	}

      hm_set_current_srv_handle (srv_handle->id);

      SQL_LOG2_EXEC_BEGIN (as_info->cur_sql_log2, stmt_id);
      res_count = db_execute_and_keep_statement (session, stmt_id, &result);
      SQL_LOG2_EXEC_END (as_info->cur_sql_log2, stmt_id, res_count);

      hm_set_current_srv_handle (-1);

      if (er_stmt_fail_get () != NO_ERROR)
	{
	  int resolved = tran_stmt_fail_resolve (res_count, db_get_statement_type (session, stmt_id));

	  if (res_count >= 0 && resolved < 0 && result != NULL)
	    {
	      db_query_end (result);
	      result = NULL;
	    }
	  res_count = resolved;
	}

      if (stmt_type < 0)
	{
	  stmt_type = db_get_statement_type (session, stmt_id);
	}

      update_query_execution_count (as_info, stmt_type);


      if (res_count < 0)
	{
	  if (res_count == ER_QPROC_INVALID_XASLNODE && retried_query_num != num_query)
	    {
	      err_code = recompile_statement (srv_handle);
	      if (err_code < 0)
		{
		  goto exec_db_error;
		}
	      session = (DB_SESSION *) srv_handle->session;
	      retried_query_num = num_query;
	      num_query--;
	      continue;
	    }
	  goto exec_db_error;
	}

      if (refuse_stream_opened_mid_request ())
	{
	  db_query_end (result);
	  goto exec_db_error;
	}

      db_get_cacheinfo (session, stmt_id, &srv_handle->use_plan_cache, &srv_handle->use_query_cache);

      /* success; peek the values in tuples */
      if (result != NULL)
	{
	  (void) db_query_set_copy_tplvalue (result, 0 /* peek */ );
	}

      db_make_null (&val);
      memset (&ins_oid, 0, sizeof (T_OBJECT));

      if ((stmt_type == CUBRID_STMT_INSERT) && (res_count == 1) && (result != NULL)
	  && (db_query_get_tuple_value (result, 0, &val) >= 0))
	{
	  ins_obj_p = (db_value_type (&val) == DB_TYPE_OBJECT) ? db_get_object (&val) : NULL;
	  dbobj_to_casobj (ins_obj_p, &ins_oid);
	  db_value_clear (&val);
	}

      db_query_end (result);
      if (is_prepared == FALSE)
	{
	  db_close_session (session);
	  session = NULL;
	}

      /* before the reply: a row whose commit found no memory is rolled back */
      if (srv_handle->auto_commit_mode == TRUE && db_commit_transaction () == ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  goto exec_db_error;
	}

      net_buf_cp_int (net_buf, res_count, NULL);
      net_buf_cp_object (net_buf, &ins_oid);

      num_bind -= input_stride;
      first_value += input_stride;
      continue;

    exec_db_error:
      err_code = db_error_code ();

      /* query replace: only real errors count toward the demote decision -- db_error_code()
       * can report 0 on this path, and qr_exec_error_tier() expects a genuine error code. */
      if (err_code < 0)
	{
	  failed_rows++;
	  if (qr_rep_err == 0)
	    {
	      qr_rep_err = err_code;	/* first failed row */
	    }
	}

      if (err_code < 0)
	{
	  if (srv_handle->auto_commit_mode == FALSE
	      && (ER_IS_SERVER_DOWN_ERROR (err_code) || ER_IS_ABORTED_DUE_TO_DEADLOCK (err_code)))
	    {
	      if (is_prepared == FALSE && session != NULL)
		{
		  db_close_session (session);
		  session = NULL;
		}

	      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	      goto execute_array_error;
	    }
	  else
	    {
	      err_msg = (char *) db_error_string (1);
	      errors_in_transaction++;
	    }
	}
      else
	{
	  err_code = -1;
	  err_msg = (char *) "";
	}

      if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V3))
	{
	  net_buf_cp_int (net_buf, DBMS_ERROR_INDICATOR, NULL);
	}
      net_buf_cp_int (net_buf, err_code, NULL);
      net_buf_cp_int (net_buf, strlen (err_msg) + 1, NULL);
      net_buf_cp_str (net_buf, err_msg, strlen (err_msg) + 1);

      /* the next row must not run inside a stream this one opened; only after the error is copied, as giving up
       * may set one of its own */
      ux_stream_give_up_after_error ();

      if (is_prepared == FALSE && session != NULL)
	{
	  db_close_session (session);
	  session = NULL;
	}

      num_bind -= input_stride;
      first_value += input_stride;

      if (srv_handle->auto_commit_mode == TRUE)
	{
	  db_abort_transaction ();
	}

      if (err_code == ER_INTERRUPTED)
	{
	  break;
	}
    }

  /* the driver sends a batch once and then drops it: its uploads go now, not at the statement's next execute */
  (void) hm_srv_handle_set_internal_lob_uploads (srv_handle, NULL, 0);

  /* query replace: decide whether this batch's failures should demote the rule.
   * demote = disable for future prepares + self-heal this handle to the original
   * (num_query>=2 && every row failed, or the per-rule N-strike streak; see
   * qr_exec_error_tier).  a batch with a row that succeeded is a success.
   * the current batch's per-row errors are already in net_buf.
   * NOTE: unlike single execute, a self-healed handle re-executed via executeArray
   * recompiles the original per call (no prepared-plan reuse in this path). */
  if (srv_handle->replace_rule_idx >= 0)
    {
      if (num_query == 0)
	{
	  /* nothing executed (e.g. fewer bind values than one row's stride): neither a
	   * success nor a failure, so leave the N-strike streak untouched. */
	}
      else if (failed_rows < num_query)
	{
	  /* a row that ran shows the replacement plan works, so the other rows failed on their
	   * values, not on the rule, whatever their error.  counting them toward the N-strike
	   * streak would turn off a working rule for bad input. */
	  qr_record_exec_result (srv_handle->replace_rule_idx, true, QR_ERR_DATA, false);
	  as_info->num_query_replace_execute++;	/* counted once per batch */
	}
      else
	{
	  QR_ERR_TIER tier = qr_exec_error_tier (qr_rep_err);
	  bool all_rows = (num_query >= 2);

	  if (qr_record_exec_result (srv_handle->replace_rule_idx, false, tier, all_rows))
	    {
	      char msg[QR_RELPATH_LEN + 128];

	      cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false,
			     "[REPLACE-FAILED] execute_array %d/%d rows failed, disabled", failed_rows, num_query);
	      snprintf (msg, sizeof (msg), "query replace rule disabled: %s reason=execute_array failed",
			qr_get_rulepath (srv_handle->replace_rule_idx));
	      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_QUERY_REPLACE_NOTICE, 1, msg);

	      qr_set_disabled (srv_handle->replace_rule_idx);
	      as_info->num_query_replace_fallback++;

	      /* defer the handle swap to fn_execute_array, which applies it after all logging
	       * so sql.log/slow-log still name the replacement query that really ran. */
	      srv_handle->qr_demote_pending = 1;
	    }
	}
    }

  net_buf_overwrite_int (net_buf, num_query_msg_offset, num_query);

  if (value_list)
    {
      for (i = 0; i < num_bind_params; i++)
	{
	  db_value_clear (&(value_list[i]));
	}
      FREE_MEM (value_list);
    }
  FREE_MEM (remap_argv);

return_success:
  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_int (net_buf, shm_shard_id, NULL);
    }

  if (srv_handle->prepare_flag & CCI_PREPARE_XASL_CACHE_PINNED)
    {
      db_session_set_xasl_cache_pinned (session, false, false);
      srv_handle->prepare_flag &= ~CCI_PREPARE_XASL_CACHE_PINNED;
    }

  return 0;

execute_array_error:
  NET_BUF_ERR_SET (net_buf);
  ux_stream_give_up_after_error ();
  errors_in_transaction++;

  if (srv_handle->prepare_flag & CCI_PREPARE_XASL_CACHE_PINNED)
    {
      db_session_set_xasl_cache_pinned (session, false, false);
      srv_handle->prepare_flag &= ~CCI_PREPARE_XASL_CACHE_PINNED;
    }

  if (value_list)
    {
      for (i = 0; i < num_bind_params; i++)
	{
	  db_value_clear (&(value_list[i]));
	}
      FREE_MEM (value_list);
    }
  FREE_MEM (remap_argv);
  return err_code;
}

void
ux_get_tran_setting (int *lock_wait, int *isol_level)
{
  int tmp_lock_wait;
  DB_TRAN_ISOLATION tmp_isol_level;
  bool dummy;

  tran_get_tran_settings (&tmp_lock_wait, &tmp_isol_level, &dummy /* async_ws */ );

  if (lock_wait)
    {
      *lock_wait = (int) tmp_lock_wait;
    }

  if (isol_level)
    {
      *isol_level = (int) tmp_isol_level;
    }
}

int
ux_set_isolation_level (int new_isol_level, T_NET_BUF * net_buf)
{
  int err_code;

  err_code = db_set_isolation ((DB_TRAN_ISOLATION) new_isol_level);
  if (err_code < 0)
    {
      errors_in_transaction++;
      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return err_code;
    }

  return 0;
}

void
ux_set_lock_timeout (int lock_timeout)
{
  (void) tran_reset_wait_times (lock_timeout);
}

void
ux_set_cas_change_mode (int mode, T_NET_BUF * net_buf)
{
  int prev_mode;

  prev_mode = as_info->cas_change_mode;
  as_info->cas_change_mode = mode;

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */
  net_buf_cp_int (net_buf, prev_mode, NULL);	/* result msg */
}

int
ux_fetch (T_SRV_HANDLE * srv_handle, int cursor_pos, int fetch_count, char fetch_flag, int result_set_index,
	  T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  int err_code;
  int fetch_func_index;

  if (srv_handle == NULL)
    {
      err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);

      cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false, "fetch %s%d", "error:", err_info.err_number);

      goto fetch_error;
    }

  if (srv_handle->prepare_flag & CCI_PREPARE_CALL)
    {
      net_buf_cp_int (net_buf, 0, NULL);	/* result code */
      return (fetch_call (srv_handle, net_buf, req_info));
    }

  if (srv_handle->schema_type < 0)
    {
      fetch_func_index = 0;
    }
  else if (srv_handle->schema_type >= CCI_SCH_FIRST && srv_handle->schema_type <= CCI_SCH_LAST)
    {
      fetch_func_index = srv_handle->schema_type;
    }
  else
    {
      err_code = ERROR_INFO_SET (CAS_ER_SCHEMA_TYPE, CAS_ERROR_INDICATOR);
      goto fetch_error;
    }

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */

  if (fetch_count <= 0)
    {
      fetch_count = 100;
    }

  err_code =
    (*(fetch_func[fetch_func_index])) (srv_handle, cursor_pos, fetch_count, fetch_flag, result_set_index, net_buf,
				       req_info);

  if (err_code < 0)
    {
      goto fetch_error;
    }

  return 0;

fetch_error:
  NET_BUF_ERR_SET (net_buf);

  if (cas_shard_flag == ON
      && (srv_handle != NULL && srv_handle->auto_commit_mode == TRUE && srv_handle->forward_only_cursor == TRUE))
    {
      req_info->need_auto_commit = TRAN_AUTOROLLBACK;
    }

  errors_in_transaction++;
  return err_code;
}

int
ux_oid_get (int argc, void **argv, T_NET_BUF * net_buf)
{
  DB_OBJECT *obj;
  int err_code = 0;
  int attr_num;
  char **attr_name = NULL;
  char *class_name;

  net_arg_get_dbobject (&obj, argv[0]);
  if ((err_code = ux_check_object (obj, net_buf)) < 0)
    {
      goto oid_get_error;
    }

  if (argc > 1)
    {
      attr_num = get_attr_name_from_argv (argc, argv, &attr_name);
    }
  else
    {
      attr_num = get_attr_name (obj, &attr_name);
    }

  if (attr_num < 0)
    {
      err_code = attr_num;
      goto oid_get_error;
    }

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */

  class_name = (char *) db_get_class_name (obj);
  if (class_name == NULL)
    {
      net_buf_cp_int (net_buf, 1, NULL);
      net_buf_cp_byte (net_buf, '\0');
    }
  else
    {
      net_buf_cp_int (net_buf, strlen (class_name) + 1, NULL);
      net_buf_cp_str (net_buf, class_name, strlen (class_name) + 1);
    }

  net_buf_cp_int (net_buf, attr_num, NULL);

  err_code = oid_attr_info_set (net_buf, obj, attr_num, attr_name);
  if (err_code < 0)
    {
      goto oid_get_error;
    }
  if (oid_data_set (net_buf, obj, attr_num, attr_name) < 0)
    {
      goto oid_get_error;
    }

  FREE_MEM (attr_name);
  obj = NULL;
  return 0;

oid_get_error:
  NET_BUF_ERR_SET (net_buf);
  errors_in_transaction++;
  FREE_MEM (attr_name);
  obj = NULL;

  if (err_code >= 0)
    {
      err_code = -1;
    }

  return err_code;
}

int
ux_cursor (int srv_h_id, int offset, int origin, T_NET_BUF * net_buf)
{
  T_SRV_HANDLE *srv_handle;
  int err_code;
  int count;
  char *err_str = NULL;
  T_QUERY_RESULT *cur_result;

  srv_handle = hm_find_srv_handle (srv_h_id);
  if (srv_handle == NULL || srv_handle->schema_type >= CCI_SCH_FIRST)
    {
      err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);

      cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false, "cursor srv_h_id %d %s%d", srv_h_id, "error:",
		     err_info.err_number);

      goto cursor_error;
    }

  cur_result = (T_QUERY_RESULT *) srv_handle->cur_result;
  if (cur_result == NULL)
    {
      err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);

      cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false, "cursor %s%d current result is null", "error:",
		     err_info.err_number);

      goto cursor_error;
    }

  count = cur_result->tuple_count;

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */
  net_buf_cp_int (net_buf, (int) count, NULL);	/* result msg */

  return 0;

cursor_error:
  NET_BUF_ERR_SET (net_buf);
  errors_in_transaction++;
  FREE_MEM (err_str);
  return err_code;
}

/*
 * ux_change_begin () - before a request changes objects without a statement of the driver
 *   return: error code
 *
 * Note: such a request leaves nothing when it ends with an error, as a statement: not its first columns, and not the
 *	 row that a check option, a constraint or the action of a trigger refuses after it is written.
 */
int
ux_change_begin (void)
{
  return tran_system_savepoint (CHANGE_SAVEPOINT_NAME);
}

/* the request ended with an error: take its changes back. the error of the request stays */
void
ux_change_undo (int error)
{
  if (error != ER_LK_UNILATERALLY_ABORTED)
    {
      er_stack_push ();
      (void) tran_abort_upto_system_savepoint (CHANGE_SAVEPOINT_NAME);
      er_stack_pop ();
    }
}

/*
 * update_view_row () - set columns of a row that is read through a view, in one statement
 *   return: error code
 *   obj(in): the row, an object of the view
 *   names(in): the columns
 *   values(in): their values, one for each name
 *
 * Note: a statement evaluates the WITH CHECK OPTION of the view over the whole new row, which db_put () does not. The
 *	 right on the view is what an update of its rows needs, so the execution does not ask for one on its table.
 *	 The check option is evaluated after the row is written: the caller takes a refused row back.
 */
static int
update_view_row (DB_OBJECT * obj, const std::vector < std::string > &names, const std::vector < DB_VALUE * >&values)
{
  std::string sql = "UPDATE OBJECT ? SET ";
  std::vector < DB_VALUE > binds (values.size () + 1);
  DB_QUERY_RESULT *result = NULL;
  DB_SESSION *session;
  int error, stmt_id, save;

  error = db_check_authorization (db_get_class (obj), DB_AUTH_UPDATE);
  if (error != NO_ERROR)
    {
      return error;
    }

  /* the values stay their owner's: the binds are only read. an identifier holds no bracket */
  db_make_object (&binds[0], obj);
  for (size_t i = 0; i < names.size (); i++)
    {
      if (names[i].find (']') != std::string::npos)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ATTRIBUTE, 1, names[i].c_str ());
	  return ER_OBJ_INVALID_ATTRIBUTE;
	}
      sql.append (i == 0 ? "" : ", ").append ("[").append (names[i]).append ("] = ?");
      binds[i + 1] = *values[i];
      binds[i + 1].need_clear = false;
    }

  AU_SAVE_AND_DISABLE (save);
  session = db_open_buffer (sql.c_str ());
  if (session == NULL)
    {
      error = db_error_code ();
    }
  else
    {
      /* the object is bound before the statement is compiled, which reads its class */
      error = db_push_values (session, (int) binds.size (), binds.data ());
      stmt_id = (error == NO_ERROR) ? db_compile_statement (session) : error;
      error = (stmt_id > 0) ? db_execute_statement (session, stmt_id, &result) : stmt_id;
      db_close_session (session);
    }
  AU_RESTORE (save);
  if (result != NULL)
    {
      db_query_end (result);
    }

  return error < 0 ? error : NO_ERROR;
}

int
ux_cursor_update (T_SRV_HANDLE * srv_handle, int cursor_pos, int argc, void **argv, T_NET_BUF * net_buf)
{
  int col_idx;
  int err_code;
  INT64 upload_token;
  DB_VALUE *attr_val = NULL;
  DB_VALUE oid_val;
  T_QUERY_RESULT *q_result = NULL;
  DB_QUERY_RESULT *result;
  DB_OBJECT *obj_p = NULL;
  char desired_type;
  char *attr_name;
  bool is_view_row, changing = false;
  std::vector < std::string > view_names;
  std::vector < DB_VALUE * >view_values;

  if (srv_handle == NULL || srv_handle->schema_type >= CCI_SCH_FIRST || srv_handle->cur_result == NULL)
    {
      err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);

      cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false, "cursor %s%d%s",
		     "error:", err_info.err_number,
		     (srv_handle == NULL) ? "" : (srv_handle->cur_result == NULL) ? " current result is null" : "");

      goto cursor_update_error;
    }

  q_result = (T_QUERY_RESULT *) (srv_handle->cur_result);
  result = (DB_QUERY_RESULT *) q_result->result;

  if (result == NULL || q_result->col_updatable == FALSE || q_result->col_update_info == NULL)
    {
      net_buf_cp_int (net_buf, 0, NULL);	/* result code */
      return 0;
    }

  if (cursor_pos < 1 || db_query_seek_tuple (result, cursor_pos - 1, 1) != DB_CURSOR_SUCCESS)
    {
      err_code = ERROR_INFO_SET (CAS_ER_INVALID_CURSOR_POS, CAS_ERROR_INDICATOR);
      goto cursor_update_error;
    }

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */

  err_code = db_query_get_tuple_oid (result, &oid_val);
  if (err_code < 0)
    {
      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
      goto cursor_update_error;
    }
  obj_p = db_get_object (&oid_val);
  is_view_row = db_is_vclass (db_get_class (obj_p)) > 0;

  err_code = ux_change_begin ();
  if (err_code < 0)
    {
      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
      goto cursor_update_error;
    }
  changing = true;

  argc -= 2;
  argv += 2;

  for (; argc >= 3; argc -= 3, argv += 3)
    {
      net_arg_get_int (&col_idx, argv[0]);
      if (col_idx < 1 || col_idx > q_result->num_column)
	{
	  err_code = ERROR_INFO_SET (CAS_ER_ARGS, CAS_ERROR_INDICATOR);
	  goto cursor_update_error;
	}

      attr_name = q_result->col_update_info[col_idx - 1].attr_name;
      if (attr_name == NULL)
	{
	  continue;
	}

      desired_type = get_attr_type (obj_p, attr_name);
      err_code = make_bind_value (1, 2, argv + 1, &attr_val, net_buf, desired_type, false);
      if (err_code < 0)
	{
	  if (err_info.err_number == CAS_ER_SRV_HANDLE || err_info.err_number == CAS_ER_NUM_BIND)
	    {
	      cas_log_write (0, false, "cursor_update %s%d", "error:", err_info.err_number);
	    }
	  goto cursor_update_error;
	}

      upload_token = internal_lob_upload_token (attr_val);
      if (upload_token > 0)
	{
	  /* as on develop: db_put writes through the object, which takes no internal LOB; drop the upload */
	  hm_internal_lob_upload_release (upload_token);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_SESSION_ERROR, 1,
		  "a LOB cannot be written through an updatable result set; use UPDATE");
	  err_code = ERROR_INFO_SET (ER_STREAM_SESSION_ERROR, DBMS_ERROR_INDICATOR);
	  goto cursor_update_error;
	}

      if (is_view_row)
	{
	  /* the last value of a column counts */
	  auto it = std::find (view_names.begin (), view_names.end (), attr_name);
	  if (it == view_names.end ())
	    {
	      view_names.emplace_back (attr_name);
	      view_values.push_back (attr_val);
	    }
	  else
	    {
	      std::swap (view_values[it - view_names.begin ()], attr_val);
	      db_value_clear (attr_val);
	      FREE_MEM (attr_val);
	    }
	  attr_val = NULL;
	  continue;
	}

      err_code = db_put (obj_p, attr_name, attr_val);
      if (err_code < 0)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  goto cursor_update_error;
	}

      db_value_clear (attr_val);
      FREE_MEM (attr_val);
    }

  if (!view_names.empty ())
    {
      err_code = update_view_row (obj_p, view_names, view_values);
      if (err_code < 0)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  goto cursor_update_error;
	}
    }
for (DB_VALUE * value:view_values)
    {
      db_value_clear (value);
      FREE_MEM (value);
    }

  db_value_clear (&oid_val);
  obj_p = NULL;

  return 0;
cursor_update_error:
  if (changing)
    {
      ux_change_undo (err_info.err_number);
    }
  NET_BUF_ERR_SET (net_buf);
  errors_in_transaction++;
  if (attr_val)
    {
      db_value_clear (attr_val);
      FREE_MEM (attr_val);
    }

for (DB_VALUE * value:view_values)
    {
      db_value_clear (value);
      FREE_MEM (value);
    }

  if (obj_p)
    {
      db_value_clear (&oid_val);
      obj_p = NULL;
    }

  return err_code;
}

void
ux_cursor_close (T_SRV_HANDLE * srv_handle)
{
  int idx = 0;

  if (srv_handle == NULL)
    {
      return;
    }

  idx = srv_handle->cur_result_index - 1;
  if (idx < 0)
    {
      return;
    }

  hm_free_result (srv_handle->q_result[idx].result);
  srv_handle->q_result[idx].result = NULL;

  if (srv_handle->q_result[idx].is_holdable == true)
    {
      srv_handle->q_result[idx].is_holdable = false;
      as_info->num_holdable_results--;
    }
}

int
ux_get_class_num_objs (char *class_name, int flag, T_NET_BUF * net_buf)
{
  DB_OBJECT *class_obj;
  int err_code;
  int num_objs, num_pages;

  class_obj = db_find_class (class_name);
  if (class_obj == NULL)
    {
      err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
      goto class_num_objs_error;
    }

  err_code = db_get_class_num_objs_and_pages (class_obj, flag, &num_objs, &num_pages);

  if (err_code < 0)
    {
      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
      goto class_num_objs_error;
    }

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */
  net_buf_cp_int (net_buf, num_objs, NULL);
  net_buf_cp_int (net_buf, num_pages, NULL);

  class_obj = NULL;
  return 0;

class_num_objs_error:
  NET_BUF_ERR_SET (net_buf);
  errors_in_transaction++;
  class_obj = NULL;
  return err_code;
}

void
ux_col_get (DB_COLLECTION * col, char col_type, char ele_type, DB_DOMAIN * ele_domain, T_NET_BUF * net_buf)
{
  int col_size, i;
  DB_VALUE ele_val;

  if (col == NULL)
    {
      col_size = -1;
    }
  else
    {
      col_size = db_col_size (col);
    }

  net_buf_cp_int (net_buf, 0, NULL);

  net_buf_cp_byte (net_buf, col_type);	/* set type (set, multiset, sequence) */

  net_buf_cp_int (net_buf, 1, NULL);	/* num column info */
  net_buf_column_info_set (net_buf, ele_type, (short) db_domain_scale (ele_domain), db_domain_precision (ele_domain),
			   db_domain_codeset (ele_domain), NULL);

  net_buf_cp_int (net_buf, col_size, NULL);	/* set size */
  if (col_size > 0)
    {
      for (i = 0; i < col_size; i++)
	{
	  int err_code = db_col_get (col, i, &ele_val);
	  if (err_code < 0)
	    {
	      if (err_code == ER_OUT_OF_VIRTUAL_MEMORY)
		{
		  net_buf->err_code = CAS_ER_NO_MORE_MEMORY;	/* the reply becomes this error */
		}
	      db_make_null (&ele_val);
	    }
	  dbval_to_net_buf (&ele_val, net_buf, 1, 0, 0);
	  db_value_clear (&ele_val);
	}
    }
}

void
ux_col_size (DB_COLLECTION * col, T_NET_BUF * net_buf)
{
  int col_size;

  if (col == NULL)
    {
      col_size = -1;
    }
  else
    {
      col_size = db_col_size (col);
    }

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */

  net_buf_cp_int (net_buf, col_size, NULL);	/* result msg */
}

int
ux_col_set_drop (DB_COLLECTION * col, DB_VALUE * ele_val, T_NET_BUF * net_buf)
{
  int err_code = 0;

  if (col != NULL)
    {
      err_code = db_set_drop (col, ele_val);
      if (err_code < 0)
	{
	  errors_in_transaction++;
	  ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  NET_BUF_ERR_SET (net_buf);
	  return -1;
	}
    }
  net_buf_cp_int (net_buf, 0, NULL);	/* result code */
  return 0;
}

int
ux_col_set_add (DB_COLLECTION * col, DB_VALUE * ele_val, T_NET_BUF * net_buf)
{
  int err_code = 0;

  if (col != NULL)
    {
      err_code = db_set_add (col, ele_val);
      if (err_code < 0)
	{
	  errors_in_transaction++;
	  ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  NET_BUF_ERR_SET (net_buf);
	  return -1;
	}
    }
  net_buf_cp_int (net_buf, 0, NULL);	/* result code */
  return 0;
}

int
ux_col_seq_drop (DB_COLLECTION * col, int index, T_NET_BUF * net_buf)
{
  int err_code = 0;

  if (col != NULL)
    {
      err_code = db_seq_drop (col, index - 1);
      if (err_code < 0)
	{
	  errors_in_transaction++;
	  ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  NET_BUF_ERR_SET (net_buf);
	  return -1;
	}
    }
  net_buf_cp_int (net_buf, 0, NULL);	/* result code */
  return 0;
}

/*
 * ux_col_seq_check_index () - an element past the end of a sequence makes the ones between NULL: the number of these
 *			       comes from the client, so it has a limit
 */
static int
ux_col_seq_check_index (DB_COLLECTION * col, int index)
{
  const int max_null_elements = 65536;

  if (index < 1 || index - 1 > db_col_size (col) + max_null_elements)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SET_INVALID_INDEX, 1, index);
      return ER_SET_INVALID_INDEX;
    }
  return NO_ERROR;
}

int
ux_col_seq_insert (DB_COLLECTION * col, int index, DB_VALUE * ele_val, T_NET_BUF * net_buf)
{
  int err_code = 0;

  if (col != NULL)
    {
      err_code = ux_col_seq_check_index (col, index);
      if (err_code == NO_ERROR)
	{
	  err_code = db_seq_insert (col, index - 1, ele_val);
	}
      if (err_code < 0)
	{
	  errors_in_transaction++;
	  ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  NET_BUF_ERR_SET (net_buf);
	  return -1;
	}
    }
  net_buf_cp_int (net_buf, 0, NULL);	/* result code */
  return 0;
}

int
ux_col_seq_put (DB_COLLECTION * col, int index, DB_VALUE * ele_val, T_NET_BUF * net_buf)
{
  int err_code = 0;

  if (col != NULL)
    {
      err_code = ux_col_seq_check_index (col, index);
      if (err_code == NO_ERROR)
	{
	  err_code = db_seq_put (col, index - 1, ele_val);
	}
      if (err_code < 0)
	{
	  errors_in_transaction++;
	  ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  NET_BUF_ERR_SET (net_buf);
	  return -1;
	}
    }
  net_buf_cp_int (net_buf, 0, NULL);	/* result code */
  return 0;
}

int
ux_oid_put (int argc, void **argv, T_NET_BUF * net_buf)
{
  DB_OBJECT *obj;
  int err_code;
  char *attr_name;
  int name_size;
  char attr_type;
  DB_VALUE *attr_val = NULL;
  DB_OTMPL *otmpl;
  bool changing = false;

  net_arg_get_dbobject (&obj, argv[0]);
  err_code = ux_check_object (obj, net_buf);
  if (err_code < 0)
    {
      goto oid_put_error;
    }

  argc--;
  argv++;

  otmpl = dbt_edit_object (obj);
  if (otmpl == NULL)
    {
      err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
      goto oid_put_error;
    }

  for (; argc >= 3; argc -= 3, argv += 3)
    {
      net_arg_get_str (&attr_name, &name_size, argv[0]);
      if (name_size < 1)
	{
	  continue;
	}

      attr_type = get_attr_type (obj, attr_name);
      err_code = make_bind_value (1, 2, argv + 1, &attr_val, net_buf, attr_type, false);
      if (err_code < 0)
	{
	  if (err_info.err_number == CAS_ER_SRV_HANDLE || err_info.err_number == CAS_ER_NUM_BIND)
	    {
	      cas_log_write (0, false, "oid_put %s%d", "error:", err_info.err_number);
	    }
	  dbt_abort_object (otmpl);
	  goto oid_put_error;
	}

      err_code = dbt_put (otmpl, attr_name, attr_val);
      if (err_code < 0)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  db_value_clear (attr_val);
	  FREE_MEM (attr_val);
	  dbt_abort_object (otmpl);
	  goto oid_put_error;
	}

      db_value_clear (attr_val);
      FREE_MEM (attr_val);
    }

  err_code = ux_change_begin ();
  if (err_code < 0)
    {
      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
      dbt_abort_object (otmpl);
      goto oid_put_error;
    }
  changing = true;

  obj = dbt_finish_object (otmpl);
  if (obj == NULL)
    {
      err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
      goto oid_put_error;
    }

  net_buf_cp_int (net_buf, 0, NULL);

  obj = NULL;
  return 0;

oid_put_error:
  if (changing)
    {
      ux_change_undo (err_info.err_number);
    }
  NET_BUF_ERR_SET (net_buf);
  errors_in_transaction++;
  obj = NULL;
  return err_code;
}

char
get_set_domain (DB_DOMAIN * set_domain, int *precision, short *scale, char *db_type, char *charset)
{
  DB_DOMAIN *ele_domain;
  int set_domain_count = 0;
  int set_type = DB_TYPE_NULL;

  if (precision)
    {
      *precision = 0;
    }
  if (scale)
    {
      *scale = 0;
    }
  if (charset)
    {
      *charset = lang_charset ();
    }

  ele_domain = db_domain_set (set_domain);
  for (; ele_domain; ele_domain = db_domain_next (ele_domain))
    {
      set_domain_count++;
      set_type = TP_DOMAIN_TYPE (ele_domain);
      if (precision)
	{
	  *precision = db_domain_precision (ele_domain);
	}

      if (scale)
	{
	  *scale = (short) db_domain_scale (ele_domain);
	}
      if (charset)
	{
	  *charset = db_domain_codeset (ele_domain);
	}
    }

  if (db_type)
    {
      *db_type = (set_domain_count != 1) ? DB_TYPE_NULL : set_type;
    }

  if (set_domain_count != 1)
    {
      return 0;
    }

  return (ux_db_type_to_cas_type (set_type));
}

/* The token an internal LOB upload marker names; 0 for any other value. */
static INT64
internal_lob_upload_token (DB_VALUE * value)
{
  int prefix_len = (int) strlen (INTERNAL_LOB_UPLOAD_PREFIX);
  char text[160];
  char type_char;
  long long token;
  int size;

  if (db_value_get_internal_lob_marker (value) != DB_VALUE_INTERNAL_LOB_MARKER_UPLOAD)
    {
      return 0;
    }
  size = db_get_string_size (value);
  if (size <= prefix_len || size >= (int) sizeof (text))
    {
      return 0;
    }
  memcpy (text, db_get_string (value), size);
  text[size] = '\0';
  if (sscanf (text + prefix_len, "%c:%lld", &type_char, &token) != 2 || token <= 0)
    {
      return 0;
    }
  return (INT64) token;
}

/* Remember the uploads a statement binds, so closing the statement releases their staged payloads. */
static void
note_internal_lob_upload_tokens (T_SRV_HANDLE * srv_handle, DB_VALUE * values, int count)
{
  INT64 *tokens = NULL;
  INT64 token;
  int i, n_tokens = 0;

  for (i = 0; i < count; i++)
    {
      token = internal_lob_upload_token (&values[i]);
      if (token > 0)
	{
	  if (tokens == NULL)
	    {
	      tokens = (INT64 *) MALLOC (sizeof (INT64) * count);
	      if (tokens == NULL)
		{
		  return;
		}
	    }
	  tokens[n_tokens++] = token;
	}
    }
  /* a re-bind releases what this statement bound before; the uploads it still binds stay for re-execution */
  (void) hm_srv_handle_set_internal_lob_uploads (srv_handle, tokens, n_tokens);
  FREE_MEM (tokens);
}

/* A BLOB/CLOB bound with its content (CCI_U_TYPE_BLOB/CLOB) goes only to a LOB column, as an upload does */
static int
check_internal_lob_content_binds (DB_SESSION * session, int stmt_id, int num_bind, void **argv, DB_VALUE * values)
{
  char type;
  int i, err;

  for (i = 0; i < num_bind; i++)
    {
      net_arg_get_char (type, argv[2 * i]);
      if ((type != CCI_U_TYPE_BLOB && type != CCI_U_TYPE_CLOB) || DB_IS_NULL (&values[i]))
	{
	  continue;
	}
      err = db_check_internal_lob_content_bind (session, stmt_id, i);
      if (err != NO_ERROR)
	{
	  return ERROR_INFO_SET (err, DBMS_ERROR_INDICATOR);
	}
    }
  return NO_ERROR;
}

/* On CAS_ER_STMT_POOLING the driver closes this statement and runs the same bindings on a re-prepared one: the
 * uploads go with the bindings, so closing this statement must not release them. */
static void
keep_internal_lob_uploads_for_retry (T_SRV_HANDLE * srv_handle)
{
  if (err_info.err_number == CAS_ER_STMT_POOLING)
    {
      FREE_MEM (srv_handle->internal_lob_upload_tokens);
      srv_handle->internal_lob_upload_token_count = 0;
    }
}

int
make_bind_value (int num_bind, int argc, void **argv, DB_VALUE ** ret_val, T_NET_BUF * net_buf, char desired_type,
		 bool typed_null)
{
  return make_bind_value_into (num_bind, argc, argv, NULL, 0, ret_val, net_buf, desired_type, typed_null);
}

/*
 * make_bind_value_into () - make_bind_value () that fills the caller's array while the values fit
 *   inline_values(in): array of inline_cap values, or NULL
 *
 * Note: the caller frees *ret_val when it is not inline_values.
 */
static int
make_bind_value_into (int num_bind, int argc, void **argv, DB_VALUE * inline_values, int inline_cap,
		      DB_VALUE ** ret_val, T_NET_BUF * net_buf, char desired_type, bool typed_null)
{
  DB_VALUE *value_list = NULL;
  int i, type_idx, val_idx;
  int err_code;

  *ret_val = NULL;

  if (num_bind != (argc / 2))
    {
      return ERROR_INFO_SET (CAS_ER_NUM_BIND, CAS_ERROR_INDICATOR);
    }

  if (inline_values != NULL && num_bind <= inline_cap)
    {
      value_list = inline_values;
    }
  else
    {
      value_list = (DB_VALUE *) MALLOC (sizeof (DB_VALUE) * num_bind);
      if (value_list == NULL)
	{
	  return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	}
    }

  memset (value_list, 0, sizeof (DB_VALUE) * num_bind);

  for (i = 0; i < num_bind; i++)
    {
      type_idx = 2 * i;
      val_idx = 2 * i + 1;
      err_code = netval_to_dbval (argv[type_idx], argv[val_idx], &(value_list[i]), net_buf, desired_type, typed_null);
      if (err_code < 0)
	{
	  for (i--; i >= 0; i--)
	    {
	      db_value_clear (&(value_list[i]));
	    }
	  if (value_list != inline_values)
	    {
	      FREE_MEM (value_list);
	    }
	  return err_code;
	}
    }

  *ret_val = value_list;

  return 0;
}

int
ux_get_attr_type_str (char *class_name, char *attr_name, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  int err_code;
  DB_OBJECT *class_obj;
  DB_ATTRIBUTE *attribute;
  DB_DOMAIN *domain;
  char *domain_str = NULL;

  class_obj = db_find_class (class_name);
  if (class_obj == NULL)
    {
      errors_in_transaction++;
      err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
      goto ux_get_attr_type_str_error;
    }

  attribute = db_get_attribute (class_obj, attr_name);
  if (attribute == NULL)
    {
      errors_in_transaction++;
      err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
      goto ux_get_attr_type_str_error;
    }

  domain = db_attribute_domain (attribute);
  if (domain == NULL)
    {
      errors_in_transaction++;
      err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
      goto ux_get_attr_type_str_error;
    }

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */

  domain_str = get_domain_str (domain);
  if (domain_str == NULL)
    {
      net_buf_cp_byte (net_buf, '\0');
    }
  else
    {
      net_buf_cp_str (net_buf, domain_str, strlen (domain_str) + 1);
      FREE_MEM (domain_str);
    }

  return 0;

ux_get_attr_type_str_error:
  NET_BUF_ERR_SET (net_buf);
  return err_code;
}

int
ux_get_query_info (int srv_h_id, char info_type, T_NET_BUF * net_buf)
{
  T_SRV_HANDLE *srv_handle;
  int err_code;
  char *file_name;
  int fd = -1;
  char read_buf[1024];
  int read_len;

  srv_handle = hm_find_srv_handle (srv_h_id);
  if (srv_handle == NULL)
    {
      errors_in_transaction++;
      err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);

      cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false, "get_query_info srv_h_id %d %s%d", srv_h_id,
		     "error:", err_info.err_number);

      NET_BUF_ERR_SET (net_buf);
      return err_code;
    }

  if (srv_handle->query_info_flag == FALSE || info_type != CAS_GET_QUERY_INFO_PLAN)
    {
      /* Before R4.0, one more type "CAS_GET_QUERY_INFO_HISTOGRAM" was supported. So we should check info_type for
       * backward compatibility. */
      file_name = NULL;
    }
  else
    {
      file_name = cas_log_query_plan_file (srv_h_id);
    }

  if (file_name)
    {
      fd = open (file_name, O_RDONLY);
    }

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */

  if (file_name == NULL || fd < 0)
    {
      net_buf_cp_byte (net_buf, '\0');
      return 0;
    }

  while ((read_len = read (fd, read_buf, sizeof (read_buf))) > 0)
    {
      net_buf_cp_str (net_buf, read_buf, read_len);
    }
  net_buf_cp_byte (net_buf, '\0');
  close (fd);

  return 0;
}

typedef struct t_call_param_slot T_CALL_PARAM_SLOT;
struct t_call_param_slot
{
  char mode;
  DB_TYPE type;
  // *INDENT-OFF*
  std::string name;
  // *INDENT-ON*
};

static bool
call_param_slots (T_SRV_HANDLE * srv_handle, int num_markers, std::vector < T_CALL_PARAM_SLOT > &slots)
{
  DB_SESSION *session = (DB_SESSION *) srv_handle->session;
  std::vector < sp_arg_info > params;
  PT_NODE *statement, *arg;
  int is_first_out = (srv_handle->prepare_call_info != NULL) ? srv_handle->prepare_call_info->is_first_out : 0;
  DB_TYPE return_type;
  int pos, slot;

  if (session == NULL || session->statements == NULL)
    {
      return false;
    }
  statement = session->statements[0];
  if (!PT_IS_SP (statement) || !jsp_get_call_params (session->parser, statement, return_type, params))
    {
      return false;
    }

  // *INDENT-OFF*
  slots.assign (num_markers, T_CALL_PARAM_SLOT { CCI_PARAM_MODE_IN, DB_TYPE_NULL, "" });
  if (is_first_out && num_markers > 0)
    {
      slots[0] = T_CALL_PARAM_SLOT { CCI_PARAM_MODE_OUT, return_type, "" };
    }
  for (arg = statement->info.method_call.arg_list, pos = 0; arg != NULL; arg = arg->next, pos++)
    {
      slot = PT_IS_INPUT_HOSTVAR (arg) ? arg->info.host_var.index + is_first_out : -1;
      if (slot < 0 || slot >= num_markers || pos >= (int) params.size ())
	{
	  continue;
	}
      slots[slot] = T_CALL_PARAM_SLOT { (char) params[pos].mode, params[pos].data_type, params[pos].arg_name };
    }
  // *INDENT-ON*

  return true;
}

int
ux_get_parameter_info (int srv_h_id, T_NET_BUF * net_buf)
{
  T_SRV_HANDLE *srv_handle;
  int err_code;
  DB_SESSION *session;
  int stmt_id, num_markers;
  DB_MARKER *param;
  DB_TYPE db_type;
  char param_mode;
  unsigned char cas_type;
  char charset;
  int precision;
  short scale;
  int i;
  DB_DOMAIN *domain;
  std::vector < T_CALL_PARAM_SLOT > call_slots;
  bool is_call;

  srv_handle = hm_find_srv_handle (srv_h_id);
  if (srv_handle == NULL || srv_handle->schema_type >= CCI_SCH_FIRST)
    {
      err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);

      cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false, "get_parameter_info srv_h_id %d %s%d", srv_h_id,
		     "error:", err_info.err_number);

      goto parameter_info_error;
    }

  if (srv_handle->schema_type >= CCI_SCH_FIRST)
    {
      session = NULL;
      num_markers = 0;
      stmt_id = 0;
    }
  else
    {
      session = (DB_SESSION *) srv_handle->session;
      stmt_id = srv_handle->q_result->stmt_id;
      /* report K_orig to the driver when the query was rewritten */
      num_markers = (srv_handle->replace_rule_idx >= 0) ? srv_handle->num_orig_markers : srv_handle->num_markers;
    }

  param = NULL;
  if (session != NULL && stmt_id > 0)
    {
      param = db_get_input_markers (session, stmt_id);
    }

  is_call = (srv_handle->prepare_flag & CCI_PREPARE_CALL) && call_param_slots (srv_handle, num_markers, call_slots);

  net_buf_cp_int (net_buf, num_markers, NULL);	/* result code */

  for (i = 0; i < num_markers; i++)
    {
      domain = NULL;
      param_mode = CCI_PARAM_MODE_UNKNOWN;
      db_type = DB_TYPE_NULL;
      precision = 0;
      scale = 0;
      charset = 0;

      if (param != NULL)
	{
	  domain = db_marker_domain (param);
	  db_type = TP_DOMAIN_TYPE (domain);

	  if (db_type != DB_TYPE_NULL)
	    {
	      param_mode = CCI_PARAM_MODE_IN;
	      precision = db_domain_precision (domain);
	      scale = db_domain_scale (domain);
	      charset = db_domain_codeset (domain);
	    }

	  param = db_marker_next (param);
	}

      if (is_call)
	{
	  domain = NULL;
	  param_mode = call_slots[i].mode;
	  db_type = call_slots[i].type;
	  precision = 0;
	  scale = 0;
	  charset = 0;
	}

      if (TP_IS_SET_TYPE (db_type) && domain != NULL)
	{
	  char set_type;
	  set_type = get_set_domain (domain, NULL, NULL, NULL, &charset);

	  cas_type = set_extended_cas_type ((T_CCI_U_TYPE) set_type, db_type);
	}
      else
	{
	  cas_type = set_extended_cas_type (CCI_U_TYPE_UNKNOWN, db_type);
	}

      net_buf_cp_byte (net_buf, param_mode);
      net_buf_column_info_set (net_buf, cas_type, scale, precision, charset,
			       is_call ? call_slots[i].name.c_str () : NULL);
    }

  return 0;

parameter_info_error:
  errors_in_transaction++;
  NET_BUF_ERR_SET (net_buf);
  return err_code;
}

int
ux_check_object (DB_OBJECT * obj, T_NET_BUF * net_buf)
{
  int err_code;

  if (obj == NULL)
    {
      return ERROR_INFO_SET (CAS_ER_OBJECT, CAS_ERROR_INDICATOR);
    }

  er_clear ();

  err_code = db_is_instance (obj);
  if (err_code < 0)
    {
      return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
    }
  if (err_code > 0)
    {
      return 0;
    }

  err_code = db_error_code ();
  if (err_code < 0)
    {
      return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
    }

  return ERROR_INFO_SET (CAS_ER_OBJECT, CAS_ERROR_INDICATOR);
}

int
ux_schema_info (int schema_type, char *arg1, char *arg2, char *arg3, char flag, T_NET_BUF * net_buf,
		T_REQ_INFO * req_info, unsigned int query_seq_num)
{
  int srv_h_id;
  int err_code = 0;
  T_SRV_HANDLE *srv_handle = NULL;
  T_BROKER_VERSION client_version = req_info->client_version;

  srv_h_id = hm_new_srv_handle (&srv_handle, query_seq_num);
  if (srv_h_id < 0)
    {
      err_code = srv_h_id;
      goto schema_info_error;
    }
  srv_handle->schema_type = schema_type;

  net_buf_cp_int (net_buf, srv_h_id, NULL);	/* result code */

  switch (schema_type)
    {
    case CCI_SCH_CLASS:
      err_code = sch_class_info (net_buf, arg1, flag, 0, srv_handle, client_version);
      break;
    case CCI_SCH_VCLASS:
      err_code = sch_class_info (net_buf, arg1, flag, 1, srv_handle, client_version);
      break;
    case CCI_SCH_QUERY_SPEC:
      err_code = sch_queryspec (net_buf, arg1, srv_handle);
      break;
    case CCI_SCH_ATTRIBUTE:
      err_code = sch_attr_info (net_buf, arg1, arg2, flag, 0, srv_handle);
      break;
    case CCI_SCH_CLASS_ATTRIBUTE:
      err_code = sch_attr_info (net_buf, arg1, arg2, flag, 1, srv_handle);
      break;
    case CCI_SCH_ATTR_WITH_SYNONYM:
      err_code = sch_attr_with_synonym_info (net_buf, arg1, arg2, flag, 0, srv_handle);
      break;
    case CCI_SCH_METHOD:
      sch_method_info (net_buf, arg1, 0, &(srv_handle->session));
      break;
    case CCI_SCH_CLASS_METHOD:
      sch_method_info (net_buf, arg1, 1, &(srv_handle->session));
      break;
    case CCI_SCH_METHOD_FILE:
      sch_methfile_info (net_buf, arg1, &(srv_handle->session));
      break;
    case CCI_SCH_SUPERCLASS:
      err_code = sch_superclass (net_buf, arg1, 1, srv_handle);
      break;
    case CCI_SCH_SUBCLASS:
      err_code = sch_superclass (net_buf, arg1, 0, srv_handle);
      break;
    case CCI_SCH_CONSTRAINT:
      sch_constraint (net_buf, arg1, &(srv_handle->session));
      break;
    case CCI_SCH_TRIGGER:
      sch_trigger (net_buf, arg1, flag, &(srv_handle->session));
      break;
    case CCI_SCH_CLASS_PRIVILEGE:
      err_code = sch_class_priv (net_buf, arg1, flag, srv_handle);
      break;
    case CCI_SCH_ATTR_PRIVILEGE:
      err_code = sch_attr_priv (net_buf, arg1, arg2, flag, srv_handle);
      break;
    case CCI_SCH_DIRECT_SUPER_CLASS:
      err_code = sch_direct_super_class (net_buf, arg1, flag, srv_handle);
      break;
    case CCI_SCH_PRIMARY_KEY:
      err_code = sch_primary_key (net_buf, arg1, srv_handle);
      break;
    case CCI_SCH_IMPORTED_KEYS:
      err_code = sch_imported_keys (net_buf, arg1, &(srv_handle->session));
      break;
    case CCI_SCH_EXPORTED_KEYS:
      err_code = sch_exported_keys_or_cross_reference (net_buf, false, arg1, NULL, &(srv_handle->session));
      break;
    case CCI_SCH_CROSS_REFERENCE:
      err_code = sch_exported_keys_or_cross_reference (net_buf, true, arg1, arg2, &(srv_handle->session));
      break;
    case CCI_SCH_SCHEMAS:
      err_code = sch_schemas (net_buf, arg1, flag, srv_handle);
      break;
    case CCI_SCH_CURRENT_SCHEMA:
      err_code = sch_current_schema (net_buf, srv_handle);
      break;
    case CCI_SCH_PROCEDURES:
      err_code = sch_procedures (net_buf, arg1, arg2, flag, false, srv_handle);
      break;
    case CCI_SCH_PROCEDURE_COLUMNS:
      err_code = sch_procedure_columns (net_buf, arg1, arg2, arg3, flag, false, srv_handle);
      break;
    case CCI_SCH_FUNCTIONS:
      err_code = sch_procedures (net_buf, arg1, arg2, flag, true, srv_handle);
      break;
    case CCI_SCH_FUNCTION_COLUMNS:
      err_code = sch_procedure_columns (net_buf, arg1, arg2, arg3, flag, true, srv_handle);
      break;
    default:
      err_code = ERROR_INFO_SET (CAS_ER_SCHEMA_TYPE, CAS_ERROR_INDICATOR);
      goto schema_info_error;
    }

  if (err_code < 0)
    {
      goto schema_info_error;
    }

  if (schema_type == CCI_SCH_CLASS || schema_type == CCI_SCH_VCLASS || schema_type == CCI_SCH_ATTRIBUTE
      || schema_type == CCI_SCH_CLASS_ATTRIBUTE || schema_type == CCI_SCH_QUERY_SPEC
      || schema_type == CCI_SCH_DIRECT_SUPER_CLASS || schema_type == CCI_SCH_PRIMARY_KEY
      || schema_type == CCI_SCH_ATTR_WITH_SYNONYM || schema_type == CCI_SCH_SCHEMAS
      || schema_type == CCI_SCH_CURRENT_SCHEMA || schema_type == CCI_SCH_PROCEDURES
      || schema_type == CCI_SCH_PROCEDURE_COLUMNS || schema_type == CCI_SCH_FUNCTIONS
      || schema_type == CCI_SCH_FUNCTION_COLUMNS)
    {
      srv_handle->cursor_pos = 0;
    }
  else
    {
      srv_handle->cur_result = srv_handle->session;
      if (srv_handle->cur_result == NULL)
	{
	  srv_handle->cursor_pos = 0;
	}
      else
	{
	  srv_handle->cursor_pos = 1;
	}
    }

  return srv_h_id;

schema_info_error:
  NET_BUF_ERR_SET (net_buf);
  errors_in_transaction++;
  if (srv_handle)
    {
      hm_srv_handle_free (srv_h_id);
    }

  return err_code;
}

void
ux_call_info_cp_param_mode (T_SRV_HANDLE * srv_handle, char *param_mode, int num_param)
{
  T_PREPARE_CALL_INFO *call_info = srv_handle->prepare_call_info;

  if (call_info == NULL)
    {
      return;
    }

  memcpy (call_info->param_mode, param_mode, MIN (num_param, call_info->num_args));
}

static const char *
get_column_default_as_string (DB_ATTRIBUTE * attr, bool * alloc)
{
  DB_VALUE *def = NULL;
  int err;
  char *default_value_string = NULL;

  *alloc = false;

  /* Get default value string */
  def = db_attribute_default (attr);
  if (def == NULL)
    {
      return default_value_string;
    }

  if (DB_HAS_DEFAULT_EXPR (&attr->default_value.default_expr))
    {
      /* an expression DEFAULT is reported as its original text, like ;schema and the catalog views */
      default_value_string = strdup (attr->default_value.default_expr.default_expr_text);
      *alloc = (default_value_string != NULL);
      return default_value_string;
    }

  if (db_value_is_null (def))
    {
      return "NULL";
    }

  /* default value case */
  switch (db_value_type (def))
    {
    case DB_TYPE_UNKNOWN:
      break;

    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:	/* DB_TYPE_LIST */
      *alloc = true;
      serialize_collection_as_string (def, &default_value_string);
      break;

    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
      {
	int def_size = db_get_string_size (def);
	const char *def_str_p = db_get_string (def);
	if (def_str_p)
	  {
	    default_value_string = (char *) malloc (def_size + 3);
	    if (default_value_string != NULL)
	      {
		*alloc = true;
		default_value_string[0] = '\'';
		memcpy (default_value_string + 1, def_str_p, def_size);
		default_value_string[def_size + 1] = '\'';
		default_value_string[def_size + 2] = '\0';
	      }
	  }
      }
      break;

    default:
      {
	DB_VALUE tmp_val;

	err = db_value_coerce (def, &tmp_val, db_type_to_db_domain (DB_TYPE_VARCHAR));
	if (err == NO_ERROR)
	  {
	    int def_size = db_get_string_size (&tmp_val);
	    const char *def_str_p = db_get_string (&tmp_val);

	    default_value_string = (char *) malloc (def_size + 1);
	    if (default_value_string != NULL)
	      {
		*alloc = true;
		memcpy (default_value_string, def_str_p, def_size);
		default_value_string[def_size] = '\0';
	      }
	  }

	db_value_clear (&tmp_val);
      }
      break;
    }

  return default_value_string;
}

/*
 * set_column_info () - write the info of one result column into the reply
 *   return: none
 *   net_buf(out): reply buffer
 *   ut(in): CCI type of the column
 *   scale(in): scale of the column
 *   prec(in): precision of the column
 *   charset(in): charset of the column
 *   col_name(in): name of the column, the alias when the column has one
 *   attr_name(in): name of the attribute the column is selected from
 *   class_name(in): name of the class that owns the attribute
 *   attr(in): attribute the column is selected from, NULL for an expression
 *   client_version(in): version of the client
 *
 * Behavior:
 *   - the non-null flag is that of attr
 *   - for a client of version 8.3.0 or later, attr also gives the auto_increment, unique key, primary key,
 *     reverse index, reverse unique, foreign key and shared flags and the default value
 *   - a NULL attr gives nullable, those flags off and no default value
 *
 * Reason:
 *   - col_name is the alias when the column has one, so attr is not looked up here by it
 *   - the caller finds attr once, from the class and attribute name
 */
static void
set_column_info (T_NET_BUF * net_buf, char ut, short scale, int prec, char charset, const char *col_name,
		 const char *attr_name, const char *class_name, DB_ATTRIBUTE * attr, T_BROKER_VERSION client_version)
{
  char auto_increment = 0;
  char unique_key = 0;
  char primary_key = 0;
  char reverse_index = 0;
  char reverse_unique = 0;
  char foreign_key = 0;
  char shared = 0;
  char is_non_null = db_attribute_is_non_null (attr);
  const char *default_value_string = NULL;
  bool alloced_default_value_string = false;

  if (client_version >= CAS_MAKE_VER (8, 3, 0))
    {
      auto_increment = db_attribute_is_auto_increment (attr);
      unique_key = db_attribute_is_unique (attr);
      primary_key = db_attribute_is_primary_key (attr);
      reverse_index = db_attribute_is_reverse_indexed (attr);
      reverse_unique = db_attribute_is_reverse_unique (attr);
      shared = db_attribute_is_shared (attr);
      foreign_key = db_attribute_is_foreign_key (attr);
      default_value_string = get_column_default_as_string (attr, &alloced_default_value_string);
    }

  prepare_column_info_set (net_buf, ut, scale, prec, charset, col_name, default_value_string, auto_increment,
			   unique_key, primary_key, reverse_index, reverse_unique, foreign_key, shared, attr_name,
			   class_name, is_non_null, client_version);

  if (alloced_default_value_string)
    {
      free ((char *) default_value_string);
    }
}

static int
netval_to_dbval (void *net_type, void *net_value, DB_VALUE * out_val, T_NET_BUF * net_buf, char desired_type,
		 bool typed_null)
{
  char type;
  int err_code = 0;
  int data_size;
  DB_VALUE db_val;
  char coercion_flag = TRUE;
  DB_TYPE null_type = DB_TYPE_NULL;

  net_arg_get_char (type, net_type);

  if (type == CCI_U_TYPE_STRING || type == CCI_U_TYPE_CHAR || type == CCI_U_TYPE_ENUM)
    {
      if (desired_type == DB_TYPE_NUMERIC)
	{
	  type = CCI_U_TYPE_NUMERIC;
	}
      else if (desired_type == DB_TYPE_JSON)
	{
	  type = CCI_U_TYPE_JSON;
	}
    }

  if (type == CCI_U_TYPE_DATETIME)
    {
      if (desired_type == DB_TYPE_TIMESTAMP)
	{
	  type = CCI_U_TYPE_TIMESTAMP;
	}
      else if (desired_type == DB_TYPE_DATE)
	{
	  type = CCI_U_TYPE_DATE;
	}
      else if (desired_type == DB_TYPE_TIME)
	{
	  type = CCI_U_TYPE_TIME;
	}
    }
  else if (type == CCI_U_TYPE_DATETIMETZ)
    {
      if (desired_type == DB_TYPE_TIMESTAMPTZ || desired_type == DB_TYPE_TIMESTAMPLTZ)
	{
	  type = CCI_U_TYPE_TIMESTAMPTZ;
	}
    }

  net_arg_get_size (&data_size, net_value);
  if (data_size <= 0)
    {
      /* a V13 driver binds a NULL with the type it declared: a NULL of the type the same type's value takes */
      null_type = typed_null && DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (net_buf->client_version, PROTOCOL_V13)
	? netval_null_type (type) : DB_TYPE_NULL;
      type = CCI_U_TYPE_NULL;
      data_size = 0;
    }

  switch (type)
    {
    case CCI_U_TYPE_NULL:
      if (null_type == DB_TYPE_NULL)
	{
	  err_code = db_make_null (&db_val);
	  coercion_flag = FALSE;
	  break;
	}
      err_code = db_value_domain_init (&db_val, null_type,
				       null_type == DB_TYPE_NUMERIC ? DB_DEFAULT_NUMERIC_PRECISION
				       : TP_FLOATING_PRECISION_VALUE,
				       null_type == DB_TYPE_NUMERIC ? DB_DEFAULT_NUMERIC_SCALE : 0);
      if (null_type == DB_TYPE_CHAR)
	{
	  db_string_put_cs_and_collation (&db_val, lang_get_client_charset (), lang_get_client_collation ());
	}
      coercion_flag = !(null_type == DB_TYPE_OBJECT || null_type == DB_TYPE_BFILE || null_type == DB_TYPE_CFILE);
      break;
    case CCI_U_TYPE_CHAR:
    case CCI_U_TYPE_STRING:
    case CCI_U_TYPE_ENUM:
      {
	char *value, *invalid_pos = NULL;
	int val_size;
	bool is_composed = false;
	int composed_size;
	/* looked up once for the value: every lookup reads the session's intl_collation parameter */
	const int client_coll = lang_get_client_collation ();
	const INTL_CODESET client_cs = lang_get_collation (client_coll)->codeset;

	assert (client_cs == lang_get_client_charset ());

	net_arg_get_str (&value, &val_size, net_value);

	/* CAS protocol: string payload carries a trailing NUL that is counted in val_size. */
	if (value == NULL)
	  {
	    return ERROR_INFO_SET (CAS_ER_ARGS, CAS_ERROR_INDICATOR);
	  }
	val_size--;

	if (intl_check_string (value, val_size, &invalid_pos, client_cs) != INTL_UTF8_VALID)
	  {
	    char msg[12];
	    off_t p = invalid_pos != NULL ? (invalid_pos - value) : 0;
	    snprintf (msg, sizeof (msg), "%llu", (long long unsigned int) p);
	    return ERROR_INFO_SET_WITH_MSG (ER_INVALID_CHAR, DBMS_ERROR_INDICATOR, msg);
	  }

	if (client_cs == INTL_CODESET_UTF8
	    && unicode_string_need_compose (value, val_size, &composed_size, lang_get_generic_unicode_norm ()))
	  {
	    char *composed = NULL;

	    composed = (char *) malloc (composed_size + 1);
	    if (composed == NULL)
	      {
		return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	      }

	    unicode_compose_string (value, val_size, composed, &composed_size, &is_composed,
				    lang_get_generic_unicode_norm ());
	    assert (composed_size <= val_size);
	    composed[composed_size] = '\0';

	    if (is_composed)
	      {
		value = composed;
	      }
	    else
	      {
		free (composed);
	      }
	  }

	if (desired_type == DB_TYPE_OBJECT)
	  {
	    DB_OBJECT *obj_p;
	    obj_p = ux_str_to_obj (value);
	    if (obj_p == NULL)
	      {
		return ERROR_INFO_SET (CAS_ER_TYPE_CONVERSION, CAS_ERROR_INDICATOR);
	      }
	    err_code = db_make_object (&db_val, obj_p);
	    obj_p = NULL;
	    coercion_flag = FALSE;
	  }
	else
	  {
	    err_code = db_make_char (&db_val, -1, value, val_size, client_cs, client_coll);
	    db_string_put_cs_and_collation (&db_val, client_cs, client_coll);
	    db_val.need_clear = is_composed;
	  }
      }
      break;
    case CCI_U_TYPE_BLOB:
    case CCI_U_TYPE_CLOB:
      {
	/* the content itself, as a driver sends a small value; stored as it is, like an upload's bytes.  A NUL that
	 * val_size counts follows it, as after a string: an argument of no bytes is a NULL */
	char *value;
	int val_size;

	net_arg_get_str (&value, &val_size, net_value);
	if (val_size <= 0 || val_size > INT_MAX / 8)
	  {
	    return ERROR_INFO_SET (CAS_ER_TYPE_CONVERSION, CAS_ERROR_INDICATOR);
	  }
	val_size--;
	if (type == CCI_U_TYPE_BLOB)
	  {
	    err_code = db_make_blob (&db_val, DB_MAX_LOB_PRECISION, (DB_CONST_C_BIT) value, val_size * 8);
	  }
	else
	  {
	    err_code = db_make_clob (&db_val, DB_MAX_LOB_PRECISION, value, val_size);
	  }
	coercion_flag = FALSE;
      }
      break;
    case CCI_U_TYPE_INTERNAL_BLOB_UPLOAD:
    case CCI_U_TYPE_INTERNAL_CLOB_UPLOAD:
      {
	char *value;
	int val_size;
	DB_TYPE lob_type = (type == CCI_U_TYPE_INTERNAL_BLOB_UPLOAD) ? DB_TYPE_BLOB : DB_TYPE_CLOB;

	net_arg_get_str (&value, &val_size, net_value);
	if (value == NULL || val_size <= (int) strlen (INTERNAL_LOB_UPLOAD_PREFIX)
	    || memcmp (value, INTERNAL_LOB_UPLOAD_PREFIX, strlen (INTERNAL_LOB_UPLOAD_PREFIX)) != 0)
	  {
	    return ERROR_INFO_SET (CAS_ER_TYPE_CONVERSION, CAS_ERROR_INDICATOR);
	  }
	if (lob_type == DB_TYPE_BLOB)
	  {
	    err_code = db_make_blob (&db_val, DB_MAX_LOB_PRECISION, (DB_CONST_C_BIT) value, val_size * 8);
	  }
	else
	  {
	    err_code = db_make_clob (&db_val, DB_MAX_LOB_PRECISION, value, val_size);
	  }
	if (err_code == NO_ERROR)
	  {
	    db_value_mark_internal_lob (&db_val, DB_VALUE_INTERNAL_LOB_MARKER_UPLOAD);
	    coercion_flag = FALSE;
	  }
      }
      break;
    case CCI_U_TYPE_BIT:
    case CCI_U_TYPE_VARBIT:
      {
	char *value;
	int val_size;
	net_arg_get_str (&value, &val_size, net_value);
	err_code = db_make_bit (&db_val, val_size * 8, value, val_size * 8);
      }
      break;
    case CCI_U_TYPE_NUMERIC:
      {
	char *value, *p, *input;
	int val_size, input_len;
	int precision, scale;
	char tmp[BUFSIZ];

	net_arg_get_str (&value, &val_size, net_value);
	if (val_size >= (int) sizeof (tmp))
	  {
	    /* longer than any NUMERIC string, so it is parsed into a float NUMERIC without a copy into tmp */
	    input = value;
	    input_len = (int) strnlen (value, val_size);
	    precision = DB_DEFAULT_NUMERIC_PRECISION;
	    scale = DB_DEFAULT_NUMERIC_SCALE;
	  }
	else
	  {
	    if (value != NULL)
	      {
		memcpy (tmp, value, val_size);
	      }
	    tmp[val_size] = '\0';
	    ut_trim (tmp);
	    precision = strlen (tmp);
	    p = strchr (tmp, '.');
	    if (p == NULL)
	      {
		scale = 0;
	      }
	    else
	      {
		scale = strlen (p + 1);
		precision--;
	      }
	    if (tmp[0] == '-')
	      {
		precision--;
	      }
	    if (precision > DB_MAX_FIXED_NUMERIC_PRECISION)
	      {
		/* more digits than a fixed NUMERIC holds, so db_value_put parses it as a literal into a float NUMERIC */
		precision = DB_DEFAULT_NUMERIC_PRECISION;
		scale = DB_DEFAULT_NUMERIC_SCALE;
	      }
	    input = tmp;
	    input_len = strlen (tmp);
	  }

	err_code = db_value_domain_init (&db_val, DB_TYPE_NUMERIC, precision, scale);
	if (err_code == 0)
	  {
	    err_code = db_value_put (&db_val, DB_TYPE_C_CHAR, input, input_len);
	  }
      }
      coercion_flag = FALSE;
      break;
    case CCI_U_TYPE_BIGINT:
      {
	DB_BIGINT bi_val;

	net_arg_get_bigint (&bi_val, net_value);
	err_code = db_make_bigint (&db_val, bi_val);
      }
      break;
    case CCI_U_TYPE_INT:
      {
	int i_val;

	net_arg_get_int (&i_val, net_value);
	err_code = db_make_int (&db_val, i_val);
      }
      break;
    case CCI_U_TYPE_SHORT:
      {
	short s_val;

	net_arg_get_short (&s_val, net_value);
	err_code = db_make_short (&db_val, s_val);
      }
      break;
    case CCI_U_TYPE_MONETARY:
      {
	double d_val;
	net_arg_get_double (&d_val, net_value);
	err_code = db_make_monetary (&db_val, db_get_currency_default (), d_val);
      }
      break;
    case CCI_U_TYPE_FLOAT:
      {
	float f_val;
	net_arg_get_float (&f_val, net_value);
	err_code = db_make_float (&db_val, f_val);
      }
      break;
    case CCI_U_TYPE_DOUBLE:
      {
	double d_val;
	net_arg_get_double (&d_val, net_value);
	err_code = db_make_double (&db_val, d_val);
      }
      break;
    case CCI_U_TYPE_DATE:
      {
	short month, day, year;
	net_arg_get_date (&year, &month, &day, net_value);
	err_code = db_make_date (&db_val, month, day, year);
      }
      break;
    case CCI_U_TYPE_TIME:
      {
	short hh, mm, ss;
	net_arg_get_time (&hh, &mm, &ss, net_value);
	err_code = db_make_time (&db_val, hh, mm, ss);
      }
      break;
    case CCI_U_TYPE_TIMESTAMP:
      {
	short yr, mon, day, hh, mm, ss;
	DB_DATE date;
	DB_TIME time;
	DB_TIMESTAMP ts;

	net_arg_get_timestamp (&yr, &mon, &day, &hh, &mm, &ss, net_value);
	err_code = db_date_encode (&date, mon, day, yr);
	if (err_code != NO_ERROR)
	  {
	    break;
	  }
	err_code = db_time_encode (&time, hh, mm, ss);
	if (err_code != NO_ERROR)
	  {
	    break;
	  }
	err_code = db_timestamp_encode_ses (&date, &time, &ts, NULL);
	if (err_code != NO_ERROR)
	  {
	    break;
	  }
	err_code = db_make_timestamp (&db_val, ts);
      }
      break;
    case CCI_U_TYPE_TIMESTAMPTZ:
    case CCI_U_TYPE_TIMESTAMPLTZ:
      {
	short yr, mon, day, hh, mm, ss;
	DB_DATE date;
	DB_TIME time;
	DB_TIMESTAMPTZ ts_tz;
	TZ_REGION ses_tz_region;
	char *tz_str_p;
	int tz_size;

	net_arg_get_timestamptz (&yr, &mon, &day, &hh, &mm, &ss, &tz_str_p, &tz_size, net_value);
	if (tz_size > CCI_TZ_SIZE)
	  {
	    return ERROR_INFO_SET (CAS_ER_TYPE_CONVERSION, CAS_ERROR_INDICATOR);
	  }

	err_code = db_date_encode (&date, mon, day, yr);
	if (err_code != NO_ERROR)
	  {
	    break;
	  }
	err_code = db_time_encode (&time, hh, mm, ss);
	if (err_code != NO_ERROR)
	  {
	    break;
	  }
	tz_get_session_tz_region (&ses_tz_region);

	err_code = tz_create_timestamptz (&date, &time, tz_str_p, tz_size, &ses_tz_region, &ts_tz, NULL);
	if (err_code != NO_ERROR)
	  {
	    break;
	  }
	err_code = db_make_timestamptz (&db_val, &ts_tz);
      }
      break;
    case CCI_U_TYPE_DATETIME:
      {
	short yr, mon, day, hh, mm, ss, ms;
	DB_DATETIME dt;

	net_arg_get_datetime (&yr, &mon, &day, &hh, &mm, &ss, &ms, net_value);
	err_code = db_datetime_encode (&dt, mon, day, yr, hh, mm, ss, ms);
	if (err_code != NO_ERROR)
	  {
	    break;
	  }
	err_code = db_make_datetime (&db_val, &dt);
      }
      break;
    case CCI_U_TYPE_DATETIMELTZ:
    case CCI_U_TYPE_DATETIMETZ:
      {
	short yr, mon, day, hh, mm, ss, ms;
	DB_DATETIME dt;
	DB_DATETIMETZ dt_tz;
	TZ_REGION ses_tz_region;
	char *tz_str_p;
	int tz_size;

	net_arg_get_datetimetz (&yr, &mon, &day, &hh, &mm, &ss, &ms, &tz_str_p, &tz_size, net_value);
	if (tz_size > CCI_TZ_SIZE)
	  {
	    return ERROR_INFO_SET (CAS_ER_TYPE_CONVERSION, CAS_ERROR_INDICATOR);
	  }

	err_code = db_datetime_encode (&dt, mon, day, yr, hh, mm, ss, ms);
	if (err_code != NO_ERROR)
	  {
	    break;
	  }
	tz_get_session_tz_region (&ses_tz_region);

	err_code = tz_create_datetimetz (&dt, tz_str_p, tz_size, &ses_tz_region, &dt_tz, NULL);
	if (err_code != NO_ERROR)
	  {
	    break;
	  }
	err_code = db_make_datetimetz (&db_val, &dt_tz);
      }
      break;
    case CCI_U_TYPE_SET:
    case CCI_U_TYPE_MULTISET:
    case CCI_U_TYPE_SEQUENCE:
      {
	char *cur_p;
	int remain_size = data_size;
	void *ele_type_arg = net_value;
	int ele_size;
	DB_VALUE ele_val;
	DB_SET *set = NULL;
	DB_SEQ *seq = NULL;
	int seq_index = 0;

	cur_p = ((char *) net_value) + NET_SIZE_INT;	/* data size */
	cur_p += 1;		/* element type */
	remain_size -= 1;

	if (type == CCI_U_TYPE_SET)
	  {
	    set = db_set_create_basic (NULL, NULL);
	  }
	else if (type == CCI_U_TYPE_MULTISET)
	  {
	    set = db_set_create_multi (NULL, NULL);
	  }
	else
	  {
	    seq = db_seq_create (NULL, NULL, 0);
	  }

	while (remain_size > 0)
	  {
	    net_arg_get_size (&ele_size, cur_p);
	    if (ele_size + NET_SIZE_INT > remain_size)
	      {
		break;
	      }

	    ele_size = netval_to_dbval (ele_type_arg, cur_p, &ele_val, net_buf, desired_type, false);
	    if (ele_size < 0)
	      {
		return ele_size;
	      }
	    ele_size += NET_SIZE_INT;
	    cur_p += ele_size;
	    remain_size -= ele_size;

	    if (type == CCI_U_TYPE_SEQUENCE)
	      {
		err_code = db_seq_insert (seq, seq_index++, &ele_val);
	      }
	    else
	      {
		err_code = db_set_add (set, &ele_val);
	      }
	    if (err_code == ER_OUT_OF_VIRTUAL_MEMORY)
	      {
		db_value_clear (&ele_val);
		db_set_free (seq != NULL ? seq : set);
		return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	      }
	  }

	if (type == CCI_U_TYPE_SEQUENCE)
	  {
	    err_code = db_make_sequence (&db_val, seq);
	  }
	else if (type == CCI_U_TYPE_MULTISET)
	  {
	    err_code = db_make_multiset (&db_val, set);
	  }
	else
	  {
	    err_code = db_make_set (&db_val, set);
	  }

	type = CCI_U_TYPE_SET;
      }
      coercion_flag = FALSE;
      break;
    case CCI_U_TYPE_OBJECT:
      {
	DB_OBJECT *obj_p;
	net_arg_get_dbobject (&obj_p, net_value);
	if (ux_check_object (obj_p, NULL) < 0)
	  {
	    err_code = db_make_null (&db_val);
	  }
	else
	  {
	    err_code = db_make_object (&db_val, obj_p);
	  }
      }
      coercion_flag = FALSE;
      break;

    case CCI_U_TYPE_BFILE:
    case CCI_U_TYPE_CFILE:
      {
	T_LOB_HANDLE cas_lobfile;

	if (!net_arg_get_lobfile_handle (&cas_lobfile, net_value))
	  {
	    return ERROR_INFO_SET (CAS_ER_ARGS, CAS_ERROR_INDICATOR);
	  }
	caslobfile_to_dblobfile (&cas_lobfile, &db_val);
	coercion_flag = FALSE;
      }
      break;
    case CCI_U_TYPE_JSON:
      {
	char *value;
	int val_size;

	net_arg_get_str (&value, &val_size, net_value);

	err_code = db_json_val_from_str (value, val_size, &db_val);
      }
      break;

    case CCI_U_TYPE_USHORT:
    case CCI_U_TYPE_UINT:
    case CCI_U_TYPE_UBIGINT:
    default:
      return ERROR_INFO_SET (CAS_ER_UNKNOWN_U_TYPE, CAS_ERROR_INDICATOR);
    }

  if (err_code < 0)
    {
      return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
    }

  if (desired_type == DB_TYPE_NULL || coercion_flag == FALSE)
    {
      if (!db_val.need_clear && TP_IS_CHAR_TYPE (DB_VALUE_DOMAIN_TYPE (&db_val)))
	{
	  /* the string stays in the request body, which outlives every use of the bind value (cas_dispatch.c); who
	   * keeps the value longer copies it (pt_set_host_variables ()) */
	  *out_val = db_val;
	  return data_size;
	}
      err_code = db_value_clone (&db_val, out_val);
      if (err_code < 0)
	{
	  db_value_clear (&db_val);
	  return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}
    }
  else
    {
      DB_DOMAIN *domain;

      domain = db_type_to_db_domain ((DB_TYPE) desired_type);
      if (domain == NULL)
	{
	  return ERROR_INFO_SET (ER_TP_CANT_COERCE, DBMS_ERROR_INDICATOR);
	}
      err_code = db_value_coerce (&db_val, out_val, domain);
      if (err_code < 0)
	{
	  return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}
    }

  db_value_clear (&db_val);

  return data_size;
}

/*
 * netval_null_type () - CBRD-27679: the type of the NULL a driver sent with its declared type: the type
 *   netval_to_dbval makes of a value of that type; DB_TYPE_NULL for a type it gives no NULL of (a collection, whose
 *   element type the NULL does not carry)
 */
static DB_TYPE
netval_null_type (char u_type)
{
  switch (u_type)
    {
    case CCI_U_TYPE_CHAR:
    case CCI_U_TYPE_STRING:
    case CCI_U_TYPE_ENUM:
      return DB_TYPE_CHAR;
    case CCI_U_TYPE_BIT:
    case CCI_U_TYPE_VARBIT:
      return DB_TYPE_BIT;
    case CCI_U_TYPE_NUMERIC:
      return DB_TYPE_NUMERIC;
    case CCI_U_TYPE_BIGINT:
      return DB_TYPE_BIGINT;
    case CCI_U_TYPE_INT:
      return DB_TYPE_INTEGER;
    case CCI_U_TYPE_SHORT:
      return DB_TYPE_SHORT;
    case CCI_U_TYPE_MONETARY:
      return DB_TYPE_MONETARY;
    case CCI_U_TYPE_FLOAT:
      return DB_TYPE_FLOAT;
    case CCI_U_TYPE_DOUBLE:
      return DB_TYPE_DOUBLE;
    case CCI_U_TYPE_DATE:
      return DB_TYPE_DATE;
    case CCI_U_TYPE_TIME:
      return DB_TYPE_TIME;
    case CCI_U_TYPE_TIMESTAMP:
      return DB_TYPE_TIMESTAMP;
    case CCI_U_TYPE_TIMESTAMPTZ:
    case CCI_U_TYPE_TIMESTAMPLTZ:
      return DB_TYPE_TIMESTAMPTZ;
    case CCI_U_TYPE_DATETIME:
      return DB_TYPE_DATETIME;
    case CCI_U_TYPE_DATETIMETZ:
    case CCI_U_TYPE_DATETIMELTZ:
      return DB_TYPE_DATETIMETZ;
    case CCI_U_TYPE_OBJECT:
      return DB_TYPE_OBJECT;
    case CCI_U_TYPE_BFILE:
      return DB_TYPE_BFILE;
    case CCI_U_TYPE_CFILE:
      return DB_TYPE_CFILE;
    case CCI_U_TYPE_JSON:
      return DB_TYPE_JSON;
    default:
      return DB_TYPE_NULL;
    }
}

static int
cur_tuple (T_QUERY_RESULT * q_result, int max_col_size, char sensitive_flag, DB_OBJECT * tuple_obj, T_NET_BUF * net_buf)
{
  int ncols;
  DB_VALUE val;
  int i;
  int error;
  int data_size = 0;
  DB_QUERY_RESULT *result = (DB_QUERY_RESULT *) q_result->result;
  T_COL_UPDATE_INFO *col_update_info = q_result->col_update_info;
  char *null_type_column = q_result->null_type_column;
  int err_code;

  ncols = db_query_column_count (result);
  for (i = 0; i < ncols; i++)
    {
      if (sensitive_flag == TRUE && col_update_info[i].updatable == TRUE)
	{
	  if (tuple_obj == NULL)
	    {
	      error = db_make_null (&val);
	    }
	  else
	    {
	      error = db_get (tuple_obj, col_update_info[i].attr_name, &val);
	    }
	}
      else
	{
	  error = db_query_get_tuple_value (result, i, &val);
	}

      if (error < 0)
	{
	  err_code = ERROR_INFO_SET (error, DBMS_ERROR_INDICATOR);
	  tuple_obj = NULL;
	  return err_code;
	}

      err_code = dbval_to_net_buf (&val, net_buf, 1, max_col_size, null_type_column ? null_type_column[i] : 0);
      db_value_clear (&val);
      if (err_code < 0)
	{
	  /* the value was not sent and the buffer holds the error reply: no further column or tuple may follow */
	  return err_code;
	}
      data_size += err_code;
    }

  tuple_obj = NULL;
  return data_size;
}

/*
 * dbval_is_internal_lob_locator () - Does this result value carry an internal LOB reference instead of content?
 *
 * Both the locator marker (column SELECT) and the stream marker (LOB-producing scalar functions) are references.
 */
static bool
dbval_is_internal_lob_locator (DB_VALUE * val, const char **locator, int *locator_len, DB_BIGINT * byte_length)
{
  DB_TYPE type;
  const char *data = NULL;
  int size = 0;
  DB_BIGINT parsed_length = 0;
  int marker;

  marker = db_value_get_internal_lob_marker (val);
  if ((marker != DB_VALUE_INTERNAL_LOB_MARKER_LOCATOR && marker != DB_VALUE_INTERNAL_LOB_MARKER_STREAM)
      || !db_get_internal_lob_marker_text (val, marker, &type, &data, &size))
    {
      return false;
    }

  if (marker == DB_VALUE_INTERNAL_LOB_MARKER_STREAM)
    {
      /* "@internal_lob_stream:<B|C>:<locator>" - step over the wrapper to reach the locator itself */
      if (!internal_lob_marker_parse_scalar_stream (data, size, NULL, &parsed_length, &data, &size))
	{
	  return false;
	}
    }
  else if (!internal_lob_marker_parse_locator (data, size, &parsed_length))
    {
      return false;
    }

  /* a BLOB locator states the payload in bits */
  if ((type == DB_TYPE_BLOB || type == DB_TYPE_VARBIT || type == DB_TYPE_BIT)
      && !internal_lob_marker_split_length ('B', parsed_length, &parsed_length, NULL))
    {
      return false;
    }

  if (locator != NULL)
    {
      *locator = data;
    }
  if (locator_len != NULL)
    {
      *locator_len = size;
    }
  if (byte_length != NULL)
    {
      *byte_length = parsed_length;
    }
  return true;
}

/*
 * add_res_data_internal_lob () - Put a BLOB/CLOB column on the wire for a driver that speaks PROTOCOL_V13.
 *
 * A leading discriminator byte tells, per value, whether it is a reference to stored content (pulled later with
 * CAS_FC_STREAM_READ_*) or inline content with no storage behind it, such as a CHAR_TO_CLOB('x') result.
 *
 *   [INTERNAL_LOB_WIRE_REF]    INT64 byte length, then the locator
 *   [INTERNAL_LOB_WIRE_INLINE] the content itself
 */
static void
add_res_data_internal_lob (T_NET_BUF * net_buf, char wire_kind, const char *data, int data_len,
			   DB_BIGINT byte_length, unsigned char ext_type, int *net_size)
{
  int payload_size = 1 + (wire_kind == INTERNAL_LOB_WIRE_REF ? NET_SIZE_BIGINT : 0) + data_len;

  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + payload_size, NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
    }
  else
    {
      net_buf_cp_int (net_buf, payload_size, NULL);
    }

  net_buf_cp_byte (net_buf, wire_kind);
  if (wire_kind == INTERNAL_LOB_WIRE_REF)
    {
      net_buf_cp_bigint (net_buf, byte_length, NULL);
    }
  if (data_len > 0)
    {
      net_buf_cp_str (net_buf, data, data_len);
    }

  if (net_size)
    {
      *net_size = NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + payload_size;
    }
}

/*
 * dbval_read_lob_stream () - Read the content a CLOB_TO_CHAR ()/BLOB_TO_BIT () stream marker stands for
 *
 * The server hands its top-level output over unread; the driver gets it as the plain VARCHAR/VARBIT value it asked
 * for, at most max_col_size bytes of it.  content points into *buf, which the caller frees.
 */
static int
dbval_read_lob_stream (DB_VALUE * marker, const char *locator, int locator_len, DB_BIGINT byte_length,
		       int max_col_size, DB_VALUE * content, char **buf)
{
  DB_BIGINT size = byte_length;
  DB_BIGINT max_bytes = (db_value_type (marker) == DB_TYPE_VARCHAR) ? DB_MAX_VARCHAR_PRECISION
    : DB_MAX_VARBIT_PRECISION / 8;
  DB_BIGINT done = 0;
  INT64 handle = 0;
  int nread = 0;
  int reply_flags = 0;
  int err_code = NO_ERROR;

  *buf = NULL;
  /* JDBC setMaxFieldSize asks for at most max_col_size bytes: cut first, so only what is sent is read */
  if (max_col_size > 0 && size > max_col_size)
    {
      size = max_col_size;
    }
  /* what is read must still fit one value; with no cut this is the whole value, as on the value path */
  if (size > max_bytes)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_STRING_SIZE_TOO_BIG, 2,
	      (int) MIN (byte_length, (DB_BIGINT) INT_MAX), (int) max_bytes);
      return ERROR_INFO_SET (ER_QPROC_STRING_SIZE_TOO_BIG, DBMS_ERROR_INDICATOR);
    }

  *buf = (char *) MALLOC (size > 0 ? size : 1);
  if (*buf == NULL)
    {
      return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
    }

  while (err_code == NO_ERROR && done < size)
    {
      int want = (int) MIN (size - done, STREAM_READ_MAX_CHUNK);

      /* the open brings the first piece; the server releases the handle at eof */
      if (done == 0)
	{
	  err_code = internal_lob_read_from_open (locator, locator_len, 0, want, STREAM_FLAG_RELEASE_AT_EOF, &handle,
						  *buf, &nread, &reply_flags);
	}
      else
	{
	  err_code = stream_from_read (handle, *buf + done, want, STREAM_FLAG_RELEASE_AT_EOF, &nread, &reply_flags);
	}
      if (reply_flags & STREAM_FLAG_RELEASED)
	{
	  handle = 0;
	}
      if (err_code == NO_ERROR && (nread <= 0 || ((reply_flags & STREAM_FLAG_EOF) && done + nread < size)))
	{
	  /* shorter than its marker says */
	  err_code = ER_OBJ_INVALID_ARGUMENTS;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err_code, 0);
	}
      if (err_code == NO_ERROR)
	{
	  done += nread;
	}
    }
  /* still open when max_col_size cut the value */
  if (handle != 0)
    {
      (void) stream_from_release (handle);
    }
  if (err_code != NO_ERROR)
    {
      FREE_MEM (*buf);
      return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
    }

  if (db_value_type (marker) == DB_TYPE_VARCHAR)
    {
      db_make_varchar (content, DB_MAX_VARCHAR_PRECISION, *buf, (int) size, db_get_string_codeset (marker),
		       db_get_string_collation (marker));
    }
  else
    {
      db_make_varbit (content, DB_MAX_VARBIT_PRECISION, *buf, (int) size * 8);
    }
  return 0;
}

static int
dbval_to_net_buf (DB_VALUE * val, T_NET_BUF * net_buf, char fetch_flag, int max_col_size, char column_type_flag)
{
  int data_size = 0;
  unsigned char ext_col_type;
  bool client_support_tz = true;

  if (db_value_is_null (val) == true)
    {
      net_buf_cp_int (net_buf, -1, NULL);
      return NET_SIZE_INT;
    }

  if (!DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (net_buf->client_version, PROTOCOL_V7))
    {
      client_support_tz = false;
    }

  /* set extended type for primary types; for collection types this values is set in switch-case code */
  if (column_type_flag && !TP_IS_SET_TYPE (db_value_type (val)))
    {
      ext_col_type = set_extended_cas_type (CCI_U_TYPE_NULL, db_value_type (val));
    }
  else
    {
      ext_col_type = 0;
    }

  {
    DB_TYPE lob_value_type = db_value_type (val);
    const char *lob_locator = NULL;
    int lob_locator_len = 0;
    DB_BIGINT lob_byte_length = 0;
    bool is_reference = dbval_is_internal_lob_locator (val, &lob_locator, &lob_locator_len, &lob_byte_length);

    if (is_reference && (lob_value_type == DB_TYPE_VARCHAR || lob_value_type == DB_TYPE_VARBIT))
      {
	DB_VALUE content;
	char *content_buf = NULL;
	int read_error;

	read_error = dbval_read_lob_stream (val, lob_locator, lob_locator_len, lob_byte_length, max_col_size, &content,
					    &content_buf);
	if (read_error < 0)
	  {
	    /* the buffer now holds the error reply; a negative return tells cur_tuple () to stop the batch */
	    NET_BUF_ERR_SET (net_buf);
	    return read_error;
	  }
	data_size = dbval_to_net_buf (&content, net_buf, fetch_flag, max_col_size, column_type_flag);
	FREE_MEM (content_buf);
	return data_size;
      }

    /* Only the BLOB/CLOB framing to a V13 driver can carry a reference. Anywhere else (older driver) the
     * locator text is not the value, so fail rather than return it as content. */
    if (is_reference
	&& !(DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (net_buf->client_version, PROTOCOL_V13)
	     && (lob_value_type == DB_TYPE_BLOB || lob_value_type == DB_TYPE_CLOB)))
      {
	int not_implemented = ERROR_INFO_SET (CAS_ER_NOT_IMPLEMENTED, CAS_ERROR_INDICATOR);

	NET_BUF_ERR_SET (net_buf);
	return not_implemented;
      }

    /* Every BLOB/CLOB going to a V13 driver is framed with the discriminator, reference or not - the driver
     * reads the same shape for both and decides from the byte, not from the connection version. */
    if ((lob_value_type == DB_TYPE_BLOB || lob_value_type == DB_TYPE_CLOB)
	&& DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (net_buf->client_version, PROTOCOL_V13))
      {
	if (is_reference)
	  {
	    add_res_data_internal_lob (net_buf, INTERNAL_LOB_WIRE_REF, lob_locator, lob_locator_len,
				       lob_byte_length, ext_col_type, &data_size);
	  }
	else
	  {
	    const char *inline_data;
	    int inline_len = 0;

	    if (lob_value_type == DB_TYPE_BLOB)
	      {
		int bit_length = 0;

		inline_data = (const char *) db_get_bit (val, &bit_length);
		inline_len = (bit_length + 7) / 8;
	      }
	    else
	      {
		inline_data = db_get_char (val);
		inline_len = db_get_string_size (val);
	      }
	    /* whole, like a stored LOB sent as a reference: max_col_size (JDBC setMaxFieldSize) is not for LOBs */
	    add_res_data_internal_lob (net_buf, INTERNAL_LOB_WIRE_INLINE, inline_data, inline_len, 0,
				       ext_col_type, &data_size);
	  }
	return data_size;
      }
  }

  switch (db_value_type (val))
    {
    case DB_TYPE_OBJECT:
      {
	DB_OBJECT *obj;
	T_OBJECT cas_obj;

	obj = db_get_object (val);
	dbobj_to_casobj (obj, &cas_obj);
	add_res_data_object (net_buf, &cas_obj, ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_VARBIT:
    case DB_TYPE_BIT:
    case DB_TYPE_BLOB:
      {
	int length = 0;

	DB_CONST_C_BIT bit = db_get_bit (val, &length);
	length = (length + 7) / 8;
	if (max_col_size > 0)
	  {
	    length = MIN (length, max_col_size);
	  }
	/* do not append NULL terminator */
	add_res_data_bytes (net_buf, bit, length, ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_VARCHAR:
    case DB_TYPE_CHAR:
    case DB_TYPE_CLOB:
      {
	DB_CONST_C_CHAR str;
	int bytes_size = 0;
	int decomp_size;
	char *decomposed = NULL;
	bool need_decomp = false;

	str = db_get_char (val);
	bytes_size = db_get_string_size (val);
	if (max_col_size > 0)
	  {
	    bytes_size = MIN (bytes_size, max_col_size);
	  }

	if (db_get_string_codeset (val) == INTL_CODESET_UTF8)
	  {
	    need_decomp =
	      unicode_string_need_decompose (str, bytes_size, &decomp_size, lang_get_generic_unicode_norm ());
	  }


	if (need_decomp)
	  {
	    decomposed = (char *) MALLOC (decomp_size * sizeof (char));
	    if (decomposed != NULL)
	      {
		unicode_decompose_string (str, bytes_size, decomposed, &decomp_size, lang_get_generic_unicode_norm ());

		str = decomposed;
		bytes_size = decomp_size;
	      }
	    else
	      {
		/* set error indicator and send empty string */
		ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
		bytes_size = 0;
	      }
	  }

	add_res_data_string (net_buf, str, bytes_size, ext_col_type, db_get_string_codeset (val), &data_size);

	if (decomposed != NULL)
	  {
	    FREE (decomposed);
	    decomposed = NULL;
	  }
      }
      break;
    case DB_TYPE_ENUMERATION:
      {
	int bytes_size = 0;
	int decomp_size;
	char *decomposed = NULL;
	bool need_decomp = false;

	const char *str = db_get_enum_string (val);
	bytes_size = db_get_enum_string_size (val);
	if (max_col_size > 0)
	  {
	    bytes_size = MIN (bytes_size, max_col_size);
	  }

	if (db_get_enum_codeset (val) == INTL_CODESET_UTF8)
	  {
	    need_decomp =
	      unicode_string_need_decompose (str, bytes_size, &decomp_size, lang_get_generic_unicode_norm ());
	  }

	if (need_decomp)
	  {
	    decomposed = (char *) MALLOC (decomp_size * sizeof (char));
	    if (decomposed != NULL)
	      {
		unicode_decompose_string (str, bytes_size, decomposed, &decomp_size, lang_get_generic_unicode_norm ());

		str = decomposed;
		bytes_size = decomp_size;
	      }
	    else
	      {
		/* set error indicator and send empty string */
		ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
		bytes_size = 0;
	      }
	  }

	add_res_data_string (net_buf, str, bytes_size, ext_col_type, db_get_enum_codeset (val), &data_size);

	if (decomposed != NULL)
	  {
	    FREE (decomposed);
	    decomposed = NULL;
	  }

	break;
      }
    case DB_TYPE_SMALLINT:
      {
	short smallint;
	smallint = db_get_short (val);
	add_res_data_short (net_buf, smallint, ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_INTEGER:
      {
	int int_val;
	int_val = db_get_int (val);
	add_res_data_int (net_buf, int_val, ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_BIGINT:
      {
	DB_BIGINT bigint_val;
	bigint_val = db_get_bigint (val);
	add_res_data_bigint (net_buf, bigint_val, ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_DOUBLE:
      {
	double d_val;
	d_val = db_get_double (val);
	add_res_data_double (net_buf, d_val, ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_MONETARY:
      {
	double d_val;
	d_val = db_value_get_monetary_amount_as_double (val);
	add_res_data_double (net_buf, d_val, ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_FLOAT:
      {
	float f_val;
	f_val = db_get_float (val);
	add_res_data_float (net_buf, f_val, ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_DATE:
      {
	DB_DATE *db_date;
	int yr, mon, day;
	db_date = db_get_date (val);
	db_date_decode (db_date, &mon, &day, &yr);
	add_res_data_date (net_buf, (short) yr, (short) mon, (short) day, ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_TIME:
      {
	DB_TIME *time;
	int hour, minute, second;
	time = db_get_time (val);
	db_time_decode (time, &hour, &minute, &second);
	add_res_data_time (net_buf, (short) hour, (short) minute, (short) second, ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_TIMESTAMP:
      {
	DB_TIMESTAMP *ts;
	DB_DATE date;
	DB_TIME time;
	int yr, mon, day, hh, mm, ss;
	ts = db_get_timestamp (val);
	(void) db_timestamp_decode_ses (ts, &date, &time);
	db_date_decode (&date, &mon, &day, &yr);
	db_time_decode (&time, &hh, &mm, &ss);
	add_res_data_timestamp (net_buf, (short) yr, (short) mon, (short) day, (short) hh, (short) mm, (short) ss,
				ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_TIMESTAMPLTZ:
    case DB_TYPE_TIMESTAMPTZ:
      {
	DB_TIMESTAMP ts, *ts_p;
	DB_TIMESTAMPTZ *ts_tz;
	DB_DATE date;
	DB_TIME time;
	int err;
	int yr, mon, day, hh, mm, ss;
	TZ_ID tz_id;
	char tz_str[CCI_TZ_SIZE + 1];

	if (db_value_type (val) == DB_TYPE_TIMESTAMPLTZ)
	  {
	    ts_p = db_get_timestamp (val);
	    ts = *ts_p;
	    err = tz_create_session_tzid_for_timestamp (&ts, &tz_id);
	    if (err != NO_ERROR)
	      {
		net_buf_cp_int (net_buf, -1, NULL);
		data_size = NET_SIZE_INT;
		break;
	      }
	  }
	else
	  {
	    ts_tz = db_get_timestamptz (val);
	    ts = ts_tz->timestamp;
	    tz_id = ts_tz->tz_id;
	  }

	err = db_timestamp_decode_w_tz_id (&ts, &tz_id, &date, &time);
	if (err != NO_ERROR)
	  {
	    net_buf_cp_int (net_buf, -1, NULL);
	    data_size = NET_SIZE_INT;
	    break;
	  }

	if (tz_id_to_str (&tz_id, tz_str, CCI_TZ_SIZE) < 0)
	  {
	    net_buf_cp_int (net_buf, -1, NULL);
	    data_size = NET_SIZE_INT;
	    break;
	  }

	db_date_decode (&date, &mon, &day, &yr);
	db_time_decode (&time, &hh, &mm, &ss);
	if (client_support_tz == true)
	  {
	    add_res_data_timestamptz (net_buf, (short) yr, (short) mon, (short) day, (short) hh, (short) mm, (short) ss,
				      tz_str, ext_col_type, &data_size);
	  }
	else
	  {
	    add_res_data_timestamp (net_buf, (short) yr, (short) mon, (short) day, (short) hh, (short) mm, (short) ss,
				    ext_col_type, &data_size);
	  }
      }
      break;
    case DB_TYPE_DATETIME:
      {
	DB_DATETIME *dt;
	int yr, mon, day, hh, mm, ss, ms;
	dt = db_get_datetime (val);
	db_datetime_decode (dt, &mon, &day, &yr, &hh, &mm, &ss, &ms);
	add_res_data_datetime (net_buf, (short) yr, (short) mon, (short) day, (short) hh, (short) mm, (short) ss,
			       (short) ms, ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_DATETIMELTZ:
    case DB_TYPE_DATETIMETZ:
      {
	DB_DATETIME dt_local, dt_utc, *dt_utc_p;
	TZ_ID tz_id;
	DB_DATETIMETZ *dt_tz;
	int err;
	int yr, mon, day, hh, mm, ss, ms;
	char tz_str[CCI_TZ_SIZE + 1];

	if (db_value_type (val) == DB_TYPE_DATETIMELTZ)
	  {
	    dt_utc_p = db_get_datetime (val);
	    dt_utc = *dt_utc_p;
	    err = tz_create_session_tzid_for_datetime (&dt_utc, true, &tz_id);
	    if (err != NO_ERROR)
	      {
		net_buf_cp_int (net_buf, -1, NULL);
		data_size = NET_SIZE_INT;
		break;
	      }
	  }
	else
	  {
	    dt_tz = db_get_datetimetz (val);
	    dt_utc = dt_tz->datetime;
	    tz_id = dt_tz->tz_id;
	  }

	err = tz_utc_datetimetz_to_local (&dt_utc, &tz_id, &dt_local);
	if (err == ER_QPROC_TIME_UNDERFLOW)
	  {
	    db_datetime_encode (&dt_local, 0, 0, 0, 0, 0, 0, 0);
	    err = NO_ERROR;
	    er_clear ();
	  }

	if (err != NO_ERROR)
	  {
	    net_buf_cp_int (net_buf, -1, NULL);
	    data_size = NET_SIZE_INT;
	    break;
	  }

	if (tz_id_to_str (&tz_id, tz_str, CCI_TZ_SIZE) < 0)
	  {
	    net_buf_cp_int (net_buf, -1, NULL);
	    data_size = NET_SIZE_INT;
	    break;
	  }

	db_datetime_decode (&dt_local, &mon, &day, &yr, &hh, &mm, &ss, &ms);
	if (client_support_tz == true)
	  {
	    add_res_data_datetimetz (net_buf, (short) yr, (short) mon, (short) day, (short) hh, (short) mm, (short) ss,
				     (short) ms, tz_str, ext_col_type, &data_size);
	  }
	else
	  {
	    add_res_data_datetime (net_buf, (short) yr, (short) mon, (short) day, (short) hh, (short) mm, (short) ss,
				   (short) ms, ext_col_type, &data_size);
	  }
      }
      break;
    case DB_TYPE_NUMERIC:
      {
	DB_DOMAIN *char_domain;
	DB_VALUE v;
	const char *str;
	int err;
	int len;
	char buf[NUMERIC_MAX_STRING_SIZE];

	char_domain = db_type_to_db_domain (DB_TYPE_VARCHAR);
	err = db_value_coerce (val, &v, char_domain);
	if (err < 0)
	  {
	    net_buf_cp_int (net_buf, -1, NULL);
	    data_size = NET_SIZE_INT;
	  }
	else
	  {
	    str = db_get_char (&v);
	    len = db_get_string_size (&v);
	    if (str != NULL)
	      {
		if (len < 0 || len > (int) sizeof (buf) - 1)
		  {
		    /* should not happen */
		    assert (false);
		    len = (len < 0) ? 0 : (int) sizeof (buf) - 1;
		  }
		memcpy (buf, str, len);
		buf[len] = '\0';
		ut_trim (buf);
		add_res_data_string (net_buf, buf, strlen (buf), ext_col_type, CAS_SCHEMA_DEFAULT_CHARSET, &data_size);
	      }
	    else
	      {
		net_buf_cp_int (net_buf, -1, NULL);
		data_size = NET_SIZE_INT;
	      }
	    db_value_clear (&v);
	  }
      }
      break;
    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:	/* DB_TYPE_LIST */
      {
	DB_SET *set;
	int i;
	DB_VALUE *element;
	int num_element;
	char cas_type = CCI_U_TYPE_NULL;
	char err_flag = 0;
	char set_dbtype = DB_TYPE_NULL;
	unsigned char charset = CAS_SCHEMA_DEFAULT_CHARSET;

	set = db_get_set (val);

	num_element = db_set_size (set);
	element = (DB_VALUE *) malloc (sizeof (DB_VALUE) * num_element);
	if (element == NULL)
	  {
	    err_flag = 1;
	  }

	if (!err_flag)
	  {
	    if (num_element <= 0)
	      {
		DB_DOMAIN *set_domain;
		char element_type;
		set_domain = db_col_domain (set);
		element_type = get_set_domain (set_domain, NULL, NULL, &set_dbtype, (char *) &charset);
		if (element_type > 0)
		  {
		    cas_type = element_type;
		  }
	      }
	    else
	      {
		for (i = 0; i < num_element; i++)
		  {
		    if (db_set_get (set, i, &(element[i])) == ER_OUT_OF_VIRTUAL_MEMORY)
		      {
			net_buf->err_code = CAS_ER_NO_MORE_MEMORY;	/* the reply becomes this error */
			err_flag = 1;
			break;
		      }
		    set_dbtype = db_value_type (&(element[i]));
		    charset = db_get_string_codeset (&(element[i]));
		    if (i == 0 || cas_type == CCI_U_TYPE_NULL)
		      {
			cas_type = ux_db_type_to_cas_type (set_dbtype);
		      }
		    else
		      {
			char tmp_type;
			tmp_type = ux_db_type_to_cas_type (set_dbtype);
			if (db_value_is_null (&(element[i])) == false && cas_type != tmp_type)
			  {
			    err_flag = 1;
			    break;
			  }
		      }
		  }		/* end of for */
	      }

	    if ((err_flag) && (element != NULL))
	      {
		for (; i >= 0; i--)
		  {
		    db_value_clear (&(element[i]));
		  }
		FREE_MEM (element);
	      }
	  }

	if (err_flag)
	  {
	    net_buf_cp_int (net_buf, -1, NULL);
	    data_size = NET_SIZE_INT;
	  }
	else
	  {
	    int set_data_size;
	    int set_size_msg_offset;

	    set_data_size = 0;
	    net_buf_cp_int (net_buf, set_data_size, &set_size_msg_offset);

	    if (column_type_flag)
	      {
		ext_col_type = set_extended_cas_type ((T_CCI_U_TYPE) set_dbtype, db_value_type (val));

		net_buf_cp_cas_type_and_charset (net_buf, ext_col_type, charset);
		set_data_size++;
		if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (net_buf->client_version, PROTOCOL_V7))
		  {
		    set_data_size++;
		  }
	      }

	    net_buf_cp_byte (net_buf, cas_type);
	    set_data_size++;

	    net_buf_cp_int (net_buf, num_element, NULL);
	    set_data_size += NET_SIZE_INT;

	    for (i = 0; i < num_element; i++)
	      {
		set_data_size += dbval_to_net_buf (&(element[i]), net_buf, 1, max_col_size, 0);
		db_value_clear (&(element[i]));
	      }
	    FREE_MEM (element);

	    net_buf_overwrite_int (net_buf, set_size_msg_offset, set_data_size);
	    data_size = NET_SIZE_INT + set_data_size;
	  }

	if (fetch_flag)
	  {
	    db_set_free (set);
	    /* the caller clears the value too: in the server another session may have the freed reference by then */
	    db_make_null (val);
	  }
      }
      break;

    case DB_TYPE_RESULTSET:
      {
	DB_BIGINT query_id;

	query_id = db_get_resultset (val);
	add_res_data_bigint (net_buf, query_id, ext_col_type, &data_size);
      }
      break;

    case DB_TYPE_BFILE:
    case DB_TYPE_CFILE:
      {
	T_LOB_HANDLE cas_lobfile;

	dblobfile_to_caslobfile (val, &cas_lobfile);
	add_res_data_lobfile_handle (net_buf, &cas_lobfile, ext_col_type, &data_size);
      }
      break;
    case DB_TYPE_JSON:
      {
	char *str;
	int bytes_size = 0;

	str = db_get_json_raw_body (val);
	if (str == NULL)
	  {
	    net_buf->err_code = CAS_ER_NO_MORE_MEMORY;	/* the reply becomes this error */
	    return 0;
	  }
	bytes_size = strlen (str);

	/* no matter which column type is returned to client (JSON or STRING, depending on client version),
	 * the data is always encoded as string */
	add_res_data_string (net_buf, str, bytes_size, 0, INTL_CODESET_UTF8, &data_size);
	db_private_free (NULL, str);
      }
      break;
    default:
      net_buf_cp_int (net_buf, -1, NULL);	/* null */
      data_size = 4;
      break;
    }

  return data_size;
}

static void
dbobj_to_casobj (DB_OBJECT * obj, T_OBJECT * cas_obj)
{
  DB_IDENTIFIER *oid;

  oid = db_identifier (obj);

  if (oid == NULL)
    {
      cas_obj->pageid = 0;
      cas_obj->volid = 0;
      cas_obj->slotid = 0;
    }
  else
    {
      cas_obj->pageid = oid->pageid;
      cas_obj->volid = oid->volid;
      cas_obj->slotid = oid->slotid;
    }
}

static void
casobj_to_dbobj (T_OBJECT * cas_obj, DB_OBJECT ** obj)
{
  DB_IDENTIFIER oid;

  oid.pageid = cas_obj->pageid;
  oid.volid = cas_obj->volid;
  oid.slotid = cas_obj->slotid;

  *obj = db_object (&oid);
}

static void
dblobfile_to_caslobfile (DB_VALUE * lobfile, T_LOB_HANDLE * cas_lobfile)
{
  DB_ELO *elo;

  cas_lobfile->db_type = db_value_type (lobfile);
  assert (cas_lobfile->db_type == DB_TYPE_BFILE || cas_lobfile->db_type == DB_TYPE_CFILE);
  elo = db_get_elo (lobfile);
  if (elo == NULL)
    {
      cas_lobfile->lob_size = -1;
      cas_lobfile->locator_size = 0;
      cas_lobfile->locator = NULL;
    }
  else
    {
      cas_lobfile->lob_size = elo->size;
      cas_lobfile->locator_size = elo->locator ? strlen (elo->locator) + 1 : 0;
      /* including null character */
      cas_lobfile->locator = elo->locator;
    }
}

static void
caslobfile_to_dblobfile (T_LOB_HANDLE * cas_lobfile, DB_VALUE * db_lobfile)
{
  DB_ELO elo;

  assert (cas_lobfile->db_type == DB_TYPE_BFILE || cas_lobfile->db_type == DB_TYPE_CFILE);
  elo_init_structure (&elo);
  elo.size = cas_lobfile->lob_size;
  elo.type = ELO_FBO;
  elo.locator = db_private_strdup (NULL, cas_lobfile->locator);
  db_make_elo (db_lobfile, (DB_TYPE) (cas_lobfile->db_type), &elo);
  db_lobfile->need_clear = true;
}

static int
get_attr_name (DB_OBJECT * obj, char ***ret_attr_name)
{
  DB_ATTRIBUTE *attributes, *att;
  char **attr_name = NULL;
  int num_attr;
  int alloc_num;

  attributes = db_get_attributes (obj);

  alloc_num = 100;
  attr_name = (char **) MALLOC (sizeof (char *) * alloc_num);
  if (attr_name == NULL)
    {
      return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
    }

  for (num_attr = 0, att = attributes; att; att = db_attribute_next (att))
    {
      if (num_attr >= alloc_num)
	{
	  alloc_num += 100;
	  attr_name = (char **) REALLOC (attr_name, sizeof (char *) * alloc_num);
	  if (attr_name == NULL)
	    {
	      return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	    }
	}
      attr_name[num_attr] = (char *) db_attribute_name (att);
      num_attr++;
    }

  *ret_attr_name = attr_name;
  return num_attr;
}

static int
get_attr_name_from_argv (int argc, void **argv, char ***ret_attr_name)
{
  int attr_num;
  char **attr_name = NULL;
  int i;

  attr_num = argc - 1;
  attr_name = (char **) MALLOC (sizeof (char *) * attr_num);
  if (attr_name == NULL)
    {
      return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
    }
  for (i = 0; i < attr_num; i++)
    {
      int name_size;
      char *tmp_p;

      net_arg_get_str (&tmp_p, &name_size, argv[i + 1]);
      if (name_size <= 1 || tmp_p[name_size - 1] != '\0')
	{
	  FREE_MEM (attr_name);
	  return ERROR_INFO_SET (CAS_ER_OBJECT, CAS_ERROR_INDICATOR);
	}
      attr_name[i] = tmp_p;
    }

  *ret_attr_name = attr_name;
  return attr_num;
}

static int
oid_attr_info_set (T_NET_BUF * net_buf, DB_OBJECT * obj, int attr_num, char **attr_name)
{
  DB_ATTRIBUTE *attr = NULL;
  DB_DOMAIN *domain;
  int i;
  int db_type;
  unsigned char cas_type;
  int precision;
  short scale;
  char *p;
  char charset;

  for (i = 0; i < attr_num; i++)
    {
      p = strrchr (attr_name[i], '.');
      if (p == NULL)
	{
	  attr = db_get_attribute (obj, attr_name[i]);
	  if (attr == NULL)
	    {
	      return ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
	    }
	}
      else
	{
	  DB_VALUE path_val;
	  int err_code;
	  DB_OBJECT *path_obj;
	  *p = '\0';
	  err_code = db_get (obj, attr_name[i], &path_val);
	  if (err_code < 0 || db_value_is_null (&path_val) == true)
	    {
	      attr = NULL;
	    }
	  else if (db_value_type (&path_val) != DB_TYPE_OBJECT)
	    {
	      db_value_clear (&path_val);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_OBJECT_IN_PATH, 0);
	      return ERROR_INFO_SET (ER_OBJ_INVALID_OBJECT_IN_PATH, DBMS_ERROR_INDICATOR);
	    }
	  else
	    {
	      path_obj = db_get_object (&path_val);
	      attr = db_get_attribute (path_obj, p + 1);
	      if (attr == NULL)
		{
		  return ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
		}
	    }
	  *p = '.';
	  path_obj = NULL;
	  db_value_clear (&path_val);
	}

      if (attr == NULL)
	{
	  cas_type = CCI_U_TYPE_NULL;
	  scale = 0;
	  precision = 0;
	  charset = 0;
	}
      else
	{
	  domain = db_attribute_domain (attr);
	  db_type = TP_DOMAIN_TYPE (domain);

	  if (TP_IS_SET_TYPE (db_type))
	    {
	      char set_type;
	      set_type = get_set_domain (domain, NULL, NULL, NULL, &charset);

	      cas_type = set_extended_cas_type ((T_CCI_U_TYPE) set_type, (DB_TYPE) db_type);
	      precision = 0;
	      scale = 0;
	    }
	  else
	    {
	      cas_type = set_extended_cas_type (CCI_U_TYPE_UNKNOWN, (DB_TYPE) db_type);
	      precision = db_domain_precision (domain);
	      scale = (short) db_domain_scale (domain);
	      charset = db_domain_codeset (domain);
	    }
	}
      net_buf_column_info_set (net_buf, cas_type, scale, precision, charset, attr_name[i]);
    }

  return 0;
}

static int
oid_data_set (T_NET_BUF * net_buf, DB_OBJECT * obj, int attr_num, char **attr_name)
{
  int err_code;
  int i;
  DB_VALUE val;

  for (i = 0; i < attr_num; i++)
    {
      err_code = db_get (obj, attr_name[i], &val);
      if (err_code < 0)
	{
	  db_make_null (&val);
	}
      dbval_to_net_buf (&val, net_buf, 1, 0, 0);
      db_value_clear (&val);
    }

  return 0;
}

static int
fetch_result (T_SRV_HANDLE * srv_handle, int cursor_pos, int fetch_count, char fetch_flag, int result_set_idx,
	      T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  T_OBJECT tuple_obj;
  int err_code;
  int num_tuple_msg_offset;
  int num_tuple;
  int net_buf_size;
  char fetch_end_flag = 0;
  DB_QUERY_RESULT *result;
  T_QUERY_RESULT *q_result;
  char sensitive_flag = fetch_flag & CCI_FETCH_SENSITIVE;
  DB_OBJECT *db_obj;
  bool need_seek;
  T_BROKER_VERSION client_version = req_info->client_version;

  if (result_set_idx <= 0)
    {
      q_result = (T_QUERY_RESULT *) (srv_handle->cur_result);
      if (q_result == NULL)
	{
	  return ERROR_INFO_SET (CAS_ER_NO_MORE_DATA, CAS_ERROR_INDICATOR);
	}
    }
  else
    {
      if (result_set_idx > srv_handle->cur_result_index)
	{
	  return ERROR_INFO_SET (CAS_ER_NO_MORE_RESULT_SET, CAS_ERROR_INDICATOR);
	}
      q_result = srv_handle->q_result + (result_set_idx - 1);
    }

  if ((sensitive_flag) && (q_result->col_updatable == TRUE) && (q_result->col_update_info != NULL))
    {
      sensitive_flag = TRUE;
      db_synchronize_cache ();
    }
  else
    {
      sensitive_flag = FALSE;
    }

  result = (DB_QUERY_RESULT *) q_result->result;
  if (result == NULL || has_stmt_result_set (q_result->stmt_type) == false)
    {
      return ERROR_INFO_SET (CAS_ER_NO_MORE_DATA, CAS_ERROR_INDICATOR);
    }

  need_seek = srv_handle->cursor_pos != cursor_pos;
  /* a fetch that fails leaves the cursor on another row: unless this one succeeds, the next one must seek */
  srv_handle->cursor_pos = 0;

  if (need_seek)
    {
      if (cursor_pos == 1)
	{
	  err_code = db_query_first_tuple (result);
	}
      else
	{
	  err_code = db_query_seek_tuple (result, cursor_pos - 1, 1);
	}

      if (err_code == DB_CURSOR_SUCCESS)
	{
	  net_buf_cp_int (net_buf, 0, &num_tuple_msg_offset);	/* tuple num */
	}
      else if (err_code == DB_CURSOR_END)
	{
	  fetch_end_flag = 1;

	  net_buf_cp_int (net_buf, 0, NULL);

	  if (check_auto_commit_after_getting_result (srv_handle) == true)
	    {
	      ux_cursor_close (srv_handle);
	      ux_stream_result_set_commit (req_info);
	    }


	  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
	    {
	      net_buf_cp_byte (net_buf, fetch_end_flag);
	    }

	  return 0;
	}
      else
	{
	  return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}
    }
  else
    {
      net_buf_cp_int (net_buf, 0, &num_tuple_msg_offset);
    }

  if (cas_shard_flag == ON)
    {
      net_buf_size = SHARD_NET_BUF_SIZE;
    }
  else
    {
      net_buf_size = NET_BUF_SIZE;
    }

  num_tuple = 0;
  while (CHECK_NET_BUF_SIZE (net_buf, net_buf_size))
    {				/* currently, don't check fetch_count */
      memset ((char *) &tuple_obj, 0, sizeof (T_OBJECT));

      net_buf_cp_int (net_buf, cursor_pos, NULL);

      db_obj = NULL;

      if (q_result->include_oid)
	{
	  DB_VALUE oid_val;

	  er_clear ();

	  if (db_query_get_tuple_oid (result, &oid_val) >= 0)
	    {
	      if (db_value_type (&oid_val) == DB_TYPE_OBJECT)
		{
		  db_obj = db_get_object (&oid_val);
		  if (db_is_instance (db_obj) > 0)
		    {
		      dbobj_to_casobj (db_obj, &tuple_obj);
		    }
		  else if (db_error_code () == 0 || db_error_code () == -48)
		    {
		      memset ((char *) &tuple_obj, 0xff, sizeof (T_OBJECT));
		      db_obj = NULL;
		    }
		  else
		    {
		      return ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
		    }
		}
	      db_value_clear (&oid_val);
	    }
	}

      net_buf_cp_object (net_buf, &tuple_obj);

      err_code = cur_tuple (q_result, srv_handle->max_col_size, sensitive_flag, db_obj, net_buf);
      if (err_code < 0)
	{
	  return err_code;
	}

      num_tuple++;
      cursor_pos++;
      if (srv_handle->max_row > 0 && cursor_pos > srv_handle->max_row)
	{
	  if (check_auto_commit_after_getting_result (srv_handle) == true)
	    {
	      ux_cursor_close (srv_handle);
	      ux_stream_result_set_commit (req_info);
	    }
	  break;
	}

      err_code = db_query_next_tuple (result);
      if (err_code == DB_CURSOR_SUCCESS)
	{
	}
      else if (err_code == DB_CURSOR_END)
	{
	  fetch_end_flag = 1;

	  if (check_auto_commit_after_getting_result (srv_handle) == true)
	    {
	      ux_cursor_close (srv_handle);
	      ux_stream_result_set_commit (req_info);
	    }
	  break;
	}
      else
	{
	  return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}
    }

  /* Be sure that cursor is closed, if query executed with commit and not holdable. */
  assert (!tran_was_latest_query_committed () || srv_handle->is_holdable == true || err_code == DB_CURSOR_END);

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_byte (net_buf, fetch_end_flag);
    }

  net_buf_overwrite_int (net_buf, num_tuple_msg_offset, num_tuple);

  srv_handle->cursor_pos = cursor_pos;

  return 0;
}

static int
fetch_class (T_SRV_HANDLE * srv_handle, int cursor_pos, int fetch_count, char fetch_flag, int result_set_idx,
	     T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  T_OBJECT dummy_obj;
  int tuple_num, tuple_num_msg_offset;
  int i;
  int num_result;
  T_CLASS_TABLE *class_table;
  char fetch_end_flag = 0;
  T_BROKER_VERSION client_version = req_info->client_version;

  class_table = (T_CLASS_TABLE *) (srv_handle->session);
  if (class_table == NULL)
    {
      return ERROR_INFO_SET (CAS_ER_NO_MORE_DATA, CAS_ERROR_INDICATOR);
    }
  num_result = srv_handle->sch_tuple_num;

  memset (&dummy_obj, 0, sizeof (T_OBJECT));

  if (cursor_pos < 1 || num_result < cursor_pos)
    {
      return ERROR_INFO_SET (CAS_ER_NO_MORE_DATA, CAS_ERROR_INDICATOR);
    }

  tuple_num = 0;
  net_buf_cp_int (net_buf, tuple_num, &tuple_num_msg_offset);
  for (i = 0; (i < fetch_count) && (cursor_pos <= num_result); i++)
    {
      char *p;

      net_buf_cp_int (net_buf, cursor_pos, NULL);
      net_buf_cp_object (net_buf, &dummy_obj);

      /* 1. name */
      p = class_table[cursor_pos - 1].class_name;
      add_res_data_string (net_buf, p, strlen (p), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 2. type */
      add_res_data_short (net_buf, class_table[cursor_pos - 1].class_type, 0, NULL);

      tuple_num++;
      cursor_pos++;
    }

  if (cursor_pos > num_result)
    {
      fetch_end_flag = 1;
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_byte (net_buf, fetch_end_flag);
    }

  net_buf_overwrite_int (net_buf, tuple_num_msg_offset, tuple_num);

  return 0;
}

/*
 * cas_copy_peeked_string () - NUL-terminated copy of a string value peeked from a query result
 *   return: 0, or ER_QPROC_INVALID_DATATYPE when the value is not a string or does not fit
 *   A peeked string value points into the list file page: its bytes are exactly the string, with the next column
 *   right behind them. Everything that treats the bytes as a C string needs its own copy.
 */
static int
cas_copy_peeked_string (const DB_VALUE * value, char *buf, size_t buf_size)
{
  int size;

  if (DB_IS_NULL (value) || !DB_IS_STRING (value))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_DATATYPE, 0);
      return ER_QPROC_INVALID_DATATYPE;
    }
  size = db_get_string_size (value);
  if (size < 0 || (size_t) size >= buf_size)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_DATATYPE, 0);
      return ER_QPROC_INVALID_DATATYPE;
    }
  memcpy (buf, db_get_string (value), size);
  buf[size] = '\0';
  return 0;
}

static int
fetch_attribute (T_SRV_HANDLE * srv_handle, int cursor_pos, int fetch_count, char fetch_flag, int result_set_idx,
		 T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  T_OBJECT tuple_obj;
  int err_code;
  int num_tuple_msg_offset;
  int num_tuple;
  int i;
  char fetch_end_flag = 0;
  DB_QUERY_RESULT *result;
  T_QUERY_RESULT *q_result;
  DB_VALUE val_class, val_attr;
  char class_name_buf[DB_MAX_IDENTIFIER_LENGTH + 1];	/* unique_name = owner.class fits an identifier (DB_MAX_CLASS_LENGTH) */
  char attr_name_buf[DB_MAX_IDENTIFIER_LENGTH + 1];
  DB_OBJECT *class_obj;
  SM_CLASS *class_;
  DB_ATTRIBUTE *db_attr;
  const char *attr_name;
  const char *class_name, *p;
  T_ATTR_TABLE attr_info;
  T_BROKER_VERSION client_version = req_info->client_version;
  char *default_value_string = NULL;
  bool alloced_default_value_string = false;
  bool is_cub_select_catalog_member;

  q_result = (T_QUERY_RESULT *) (srv_handle->cur_result);
  if (q_result == NULL)
    {
      return ERROR_INFO_SET (CAS_ER_NO_MORE_DATA, CAS_ERROR_INDICATOR);
    }

  result = (DB_QUERY_RESULT *) q_result->result;
  if (result == NULL || q_result->stmt_type != CUBRID_STMT_SELECT)
    {
      return ERROR_INFO_SET (CAS_ER_NO_MORE_DATA, CAS_ERROR_INDICATOR);
    }

  if (srv_handle->cursor_pos != cursor_pos)
    {
      err_code = db_query_seek_tuple (result, cursor_pos - 1, 1);
      if (err_code == DB_CURSOR_SUCCESS)
	{
	  net_buf_cp_int (net_buf, 0, &num_tuple_msg_offset);	/* tuple num */
	}
      else if (err_code == DB_CURSOR_END)
	{
	  net_buf_cp_int (net_buf, 0, NULL);
	  return 0;
	}
      else
	{
	  return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}
    }
  else
    {
      net_buf_cp_int (net_buf, 0, &num_tuple_msg_offset);
    }

  is_cub_select_catalog_member = au_is_user_group_member (Au_cub_select_catalog_user, Au_user);

  memset ((char *) &tuple_obj, 0, sizeof (T_OBJECT));
  num_tuple = 0;
  for (i = 0; i < fetch_count; i++)
    {
      net_buf_cp_int (net_buf, cursor_pos, NULL);
      net_buf_cp_object (net_buf, &tuple_obj);

      err_code = db_query_get_tuple_value (result, 0, &val_class);
      if (err_code < 0)
	{
	  return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}

      /* the value is a peek into the list file page: the bytes are not NUL-terminated (the next column follows
       * immediately), so take a NUL-terminated copy before handing them to the C-string schema APIs */
      err_code = cas_copy_peeked_string (&val_class, class_name_buf, sizeof (class_name_buf));
      if (err_code < 0)
	{
	  return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}
      class_name = class_name_buf;
      class_obj = db_find_class (class_name);
      if (class_obj == NULL)
	{
	  return ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
	}

      err_code = db_query_get_tuple_value (result, 1, &val_attr);
      if (err_code < 0)
	{
	  return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}

      err_code = cas_copy_peeked_string (&val_attr, attr_name_buf, sizeof (attr_name_buf));
      if (err_code < 0)
	{
	  return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}
      attr_name = attr_name_buf;

      /* CUB_SELECT_CATALOG members can see every class in the catalog views, so they skip the check */
      if (is_cub_select_catalog_member)
	{
	  err_code = au_fetch_class_force (class_obj, &class_, AU_FETCH_READ);
	}
      else
	{
	  err_code = au_fetch_class (class_obj, &class_, AU_FETCH_READ, AU_SELECT);
	}
      if (err_code != NO_ERROR)
	{
	  return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}

      db_attr = classobj_find_attribute (class_, attr_name, srv_handle->schema_type == CCI_SCH_CLASS_ATTRIBUTE);
      if (db_attr == NULL)
	{
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ATTRIBUTE, 1, attr_name);
	  return ERROR_INFO_SET (ER_OBJ_INVALID_ATTRIBUTE, DBMS_ERROR_INDICATOR);
	}

      memset (&attr_info, 0, sizeof (attr_info));
      class_attr_info (class_name, db_attr, NULL, 0, &attr_info);

      /* 1. attr name */
      p = attr_info.attr_name;
      add_res_data_string (net_buf, p, strlen (p), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 2. domain */
      add_res_data_short (net_buf, encode_ext_type_to_short (client_version, attr_info.domain), 0, NULL);

      /* 3. scale */
      add_res_data_short (net_buf, (short) attr_info.scale, 0, NULL);

      /* 4. precision */
      add_res_data_int (net_buf, attr_info.precision, 0, NULL);

      /* 5. indexed */
      add_res_data_short (net_buf, (short) attr_info.indexed, 0, NULL);

      /* 6. non_null */
      add_res_data_short (net_buf, (short) attr_info.non_null, 0, NULL);

      /* 7. shared */
      add_res_data_short (net_buf, (short) attr_info.shared, 0, NULL);

      /* 8. unique */
      add_res_data_short (net_buf, (short) attr_info.unique, 0, NULL);

      /* 9. default */
      default_value_string = (char *) get_column_default_as_string (db_attr, &alloced_default_value_string);
      add_res_data_string (net_buf, default_value_string, strlen (default_value_string), 0, CAS_SCHEMA_DEFAULT_CHARSET,
			   NULL);

      if (alloced_default_value_string)
	{
	  FREE_MEM (default_value_string);
	}

      /* 10. order */
      add_res_data_int (net_buf, (int) attr_info.attr_order, 0, NULL);

      /* 11. class name */
      p = attr_info.class_name;
      if (p == NULL)
	{
	  add_res_data_string (net_buf, "", 0, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}
      else
	{
	  add_res_data_string (net_buf, p, strlen (p), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}

      /* 12. source class */
      p = attr_info.source_class;
      if (p == NULL)
	{
	  add_res_data_string (net_buf, "", 0, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}
      else
	{
	  add_res_data_string (net_buf, p, strlen (p), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}

      /* 13. is_key */
      add_res_data_short (net_buf, (short) attr_info.is_key, 0, NULL);

      /* 14. remarks */
      p = attr_info.comment;
      if (p == NULL)
	{
	  add_res_data_string (net_buf, "", 0, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}
      else
	{
	  add_res_data_string (net_buf, p, strlen (p), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}

      if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V13))
	{
	  /* 15. is invisible */
	  add_res_data_short (net_buf, (short) (db_attribute_is_invisible_column (db_attr) ? 1 : 0), 0, NULL);
	  /* 16. ext domain - the extended type before encode_ext_type_to_short () splits it,
	   * so the collection bits survive; CCI only strips them from column 2 */
	  add_res_data_short (net_buf, (short) attr_info.domain, 0, NULL);
	  /* 17. codeset */
	  add_res_data_short (net_buf, attr_info.codeset, 0, NULL);
	}

      db_value_clear (&val_class);
      db_value_clear (&val_attr);

      num_tuple++;
      cursor_pos++;
      err_code = db_query_next_tuple (result);
      if (err_code == DB_CURSOR_SUCCESS)
	{
	}
      else if (err_code == DB_CURSOR_END)
	{
	  fetch_end_flag = 1;
	  break;
	}
      else
	{
	  return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	}
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_byte (net_buf, fetch_end_flag);
    }

  net_buf_overwrite_int (net_buf, num_tuple_msg_offset, num_tuple);

  srv_handle->cursor_pos = cursor_pos;

  return 0;
}

static int
fetch_method (T_SRV_HANDLE * srv_handle, int cursor_pos, int fetch_count, char fetch_flag, int result_set_idx,
	      T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  T_OBJECT dummy_obj;
  DB_METHOD *tmp_p;
  int tuple_num, tuple_num_msg_offset;
  int i, j;
  char fetch_end_flag = 0;
  DB_DOMAIN *domain;
  char *name;
  int db_type;
  std::string arg_str;
  int num_args;
  T_BROKER_VERSION client_version = req_info->client_version;

  memset (&dummy_obj, 0, sizeof (T_OBJECT));

  if (srv_handle->cursor_pos != cursor_pos)
    {
      tmp_p = (DB_METHOD *) (srv_handle->session);
      for (i = 1; (i < cursor_pos) && (tmp_p); i++)
	{
	  tmp_p = db_method_next (tmp_p);
	}
      if (i != cursor_pos)
	{
	  return ERROR_INFO_SET (CAS_ER_NO_MORE_DATA, CAS_ERROR_INDICATOR);
	}
    }
  else
    {
      tmp_p = (DB_METHOD *) (srv_handle->cur_result);
    }

  tuple_num = 0;
  net_buf_cp_int (net_buf, tuple_num, &tuple_num_msg_offset);

  for (i = 0; (tmp_p) && (i < fetch_count); i++)
    {
      char set_type;
      unsigned char cas_type;

      net_buf_cp_int (net_buf, cursor_pos, NULL);
      net_buf_cp_object (net_buf, &dummy_obj);

      /* 1. name */
      name = (char *) db_method_name (tmp_p);
      add_res_data_string (net_buf, name, strlen (name), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 2. ret domain */
      domain = db_method_arg_domain (tmp_p, 0);
      db_type = TP_DOMAIN_TYPE (domain);

      if (TP_IS_SET_TYPE (db_type))
	{
	  set_type = get_set_domain (domain, NULL, NULL, NULL, NULL);
	  cas_type = set_extended_cas_type ((T_CCI_U_TYPE) set_type, (DB_TYPE) db_type);
	}
      else
	{
	  cas_type = set_extended_cas_type (CCI_U_TYPE_UNKNOWN, (DB_TYPE) db_type);
	}
      add_res_data_short (net_buf, cas_type, 0, NULL);

      /* 3. arg domain */
      num_args = db_method_arg_count (tmp_p);
      for (j = 1; j <= num_args; j++)
	{
	  domain = db_method_arg_domain (tmp_p, j);
	  db_type = TP_DOMAIN_TYPE (domain);

	  if (TP_IS_SET_TYPE (db_type))
	    {
	      set_type = get_set_domain (domain, NULL, NULL, NULL, NULL);
	      cas_type = set_extended_cas_type ((T_CCI_U_TYPE) set_type, (DB_TYPE) db_type);
	    }
	  else
	    {
	      cas_type = set_extended_cas_type (CCI_U_TYPE_UNKNOWN, (DB_TYPE) db_type);
	    }
	  arg_str.push_back (cas_type);
	  arg_str.push_back (' ');
	}
      add_res_data_string (net_buf, arg_str.c_str (), arg_str.size (), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      tuple_num++;
      cursor_pos++;

      tmp_p = db_method_next (tmp_p);
    }

  if (tmp_p == NULL)
    {
      fetch_end_flag = 1;
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_byte (net_buf, fetch_end_flag);
    }

  net_buf_overwrite_int (net_buf, tuple_num_msg_offset, tuple_num);

  srv_handle->cur_result = (void *) tmp_p;
  srv_handle->cursor_pos = cursor_pos;

  return 0;
}

static int
fetch_methfile (T_SRV_HANDLE * srv_handle, int cursor_pos, int fetch_count, char fetch_flag, int result_set_idx,
		T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  T_OBJECT dummy_obj;
  DB_METHFILE *tmp_p;
  char *name;
  int tuple_num, tuple_num_msg_offset;
  int i;
  char fetch_end_flag = 0;
  T_BROKER_VERSION client_version = req_info->client_version;

  memset (&dummy_obj, 0, sizeof (T_OBJECT));

  if (srv_handle->cursor_pos != cursor_pos)
    {
      tmp_p = (DB_METHFILE *) (srv_handle->session);
      for (i = 1; (i < cursor_pos) && (tmp_p); i++)
	{
	  tmp_p = db_methfile_next (tmp_p);
	}

      if (i != cursor_pos)
	{
	  return ERROR_INFO_SET (CAS_ER_NO_MORE_DATA, CAS_ERROR_INDICATOR);
	}
    }
  else
    {
      tmp_p = (DB_METHFILE *) (srv_handle->cur_result);
    }

  tuple_num = 0;
  net_buf_cp_int (net_buf, tuple_num, &tuple_num_msg_offset);

  for (i = 0; (tmp_p) && (i < fetch_count); i++)
    {
      net_buf_cp_int (net_buf, cursor_pos, NULL);
      net_buf_cp_object (net_buf, &dummy_obj);

      /* 1. name */
      name = (char *) db_methfile_name (tmp_p);
      add_res_data_string (net_buf, name, strlen (name), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      tuple_num++;
      cursor_pos++;

      tmp_p = db_methfile_next (tmp_p);
    }

  if (tmp_p == NULL)
    {
      fetch_end_flag = 1;
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_byte (net_buf, fetch_end_flag);
    }

  net_buf_overwrite_int (net_buf, tuple_num_msg_offset, tuple_num);

  srv_handle->cur_result = (void *) tmp_p;
  srv_handle->cursor_pos = cursor_pos;

  return 0;
}

static int
fetch_constraint (T_SRV_HANDLE * srv_handle, int cursor_pos, int fetch_count, char fetch_flag, int result_set_idx,
		  T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  T_OBJECT dummy_obj;
  DB_CONSTRAINT *tmp_p;
  int tuple_num, tuple_num_msg_offset;
  int i, j;
  DB_ATTRIBUTE **attr = NULL;
  short type;
  char *name, *attr_name;
  int bt_total_pages, bt_num_keys, bt_leaf_pages, bt_height;
  int asc_desc;
  char fetch_end_flag = 0;
  T_BROKER_VERSION client_version = req_info->client_version;

  memset (&dummy_obj, 0, sizeof (T_OBJECT));

  tmp_p = (DB_CONSTRAINT *) (srv_handle->session);

  tuple_num = 0;
  cursor_pos = 1;
  net_buf_cp_int (net_buf, tuple_num, &tuple_num_msg_offset);

  for (i = 1; tmp_p; i++)
    {
      type = db_constraint_type (tmp_p);
      switch (type)
	{
	case DB_CONSTRAINT_UNIQUE:
	case DB_CONSTRAINT_INDEX:
	  asc_desc = 0;		/* 'A' */
	  break;
	case DB_CONSTRAINT_REVERSE_UNIQUE:
	case DB_CONSTRAINT_REVERSE_INDEX:
	  asc_desc = 1;		/* 'D' */
	  break;
	default:
	  goto const_next;
	}

      name = (char *) db_constraint_name (tmp_p);
      bt_total_pages = bt_num_keys = bt_leaf_pages = bt_height = 0;

      attr = db_constraint_attributes (tmp_p);
      for (j = 0; attr[j]; j++)
	{
	  attr_name = (char *) db_attribute_name (attr[j]);

	  net_buf_cp_int (net_buf, cursor_pos, NULL);
	  net_buf_cp_object (net_buf, &dummy_obj);

	  /* 1. type */
	  add_res_data_short (net_buf, constraint_dbtype_to_castype (type), 0, NULL);

	  /* 2. const name */
	  add_res_data_string (net_buf, name, strlen (name), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

	  /* 3. attr name */
	  add_res_data_string (net_buf, attr_name, strlen (attr_name), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

	  /* 4. num pages */
	  add_res_data_int (net_buf, bt_total_pages, 0, NULL);

	  /* 5. num keys */
	  add_res_data_int (net_buf, bt_num_keys, 0, NULL);

	  /* 6. primary key */
	  add_res_data_short (net_buf, 0, 0, NULL);

	  /* 7. key_order */
	  add_res_data_short (net_buf, j + 1, 0, NULL);

	  /* 8. asc_desc */
	  add_res_data_string (net_buf, asc_desc ? "D" : "A", 1, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

	  tuple_num++;
	  cursor_pos++;
	}
    const_next:
      tmp_p = db_constraint_next (tmp_p);
    }

  if (tmp_p == NULL)
    {
      fetch_end_flag = 1;
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_byte (net_buf, fetch_end_flag);
    }

  net_buf_overwrite_int (net_buf, tuple_num_msg_offset, tuple_num);

  return 0;
}

static int
fetch_trigger (T_SRV_HANDLE * srv_handle, int cursor_pos, int fetch_count, char fetch_flag, int result_set_idx,
	       T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  T_OBJECT dummy_obj;
  DB_OBJLIST *tmp_p;
  int i;
  int tuple_num, tuple_num_msg_offset;
  char fetch_end_flag = 0;
  T_BROKER_VERSION client_version = req_info->client_version;

  memset (&dummy_obj, 0, sizeof (T_OBJECT));

  if (srv_handle->cursor_pos != cursor_pos)
    {
      tmp_p = (DB_OBJLIST *) (srv_handle->session);
      for (i = 1; (i < cursor_pos) && (tmp_p); i++)
	{
	  tmp_p = tmp_p->next;
	}
      if (i != cursor_pos)
	{
	  return ERROR_INFO_SET (CAS_ER_NO_MORE_DATA, CAS_ERROR_INDICATOR);
	}
    }
  else
    {
      tmp_p = (DB_OBJLIST *) (srv_handle->cur_result);
    }

  tuple_num = 0;
  net_buf_cp_int (net_buf, tuple_num, &tuple_num_msg_offset);

  for (i = 0; (tmp_p) && (i < fetch_count); i++, tmp_p = tmp_p->next)
    {
      char *tmp_str;
      DB_OBJECT *target_class_obj;
      char str_buf[32];
      double trig_priority;
      DB_TRIGGER_STATUS trig_status;
      DB_TRIGGER_EVENT trig_event;
      DB_TRIGGER_TIME trig_time;

      net_buf_cp_int (net_buf, cursor_pos, NULL);
      net_buf_cp_object (net_buf, &dummy_obj);

      /* 1. name */
      if (db_trigger_name (tmp_p->op, &tmp_str) < 0)
	{
	  add_res_data_string (net_buf, "", 0, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}
      else
	{
	  if (tmp_str != NULL)
	    {
	      add_res_data_string (net_buf, tmp_str, strlen (tmp_str), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	      db_string_free (tmp_str);
	    }
	}

      /* 2. status */
      if (db_trigger_status (tmp_p->op, &trig_status) < 0)
	{
	  str_buf[0] = '\0';
	}
      else
	{
	  trigger_status_str (trig_status, str_buf);
	}
      add_res_data_string (net_buf, str_buf, strlen (str_buf), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 3. event */
      if (db_trigger_event (tmp_p->op, &trig_event) < 0)
	{
	  str_buf[0] = '\0';
	}
      else
	{
	  trigger_event_str (trig_event, str_buf);
	}
      add_res_data_string (net_buf, str_buf, strlen (str_buf), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 4. target class */
      if (db_trigger_class (tmp_p->op, &target_class_obj) < 0)
	{
	  add_res_data_string (net_buf, "", 0, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}
      else
	{
	  tmp_str = (char *) db_get_class_name (target_class_obj);
	  if (tmp_str == NULL)
	    {
	      tmp_str = (char *) "";
	    }
	  add_res_data_string (net_buf, tmp_str, strlen (tmp_str), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}

      /* 5. target attribute */
      tmp_str = NULL;
      if ((db_trigger_attribute (tmp_p->op, &tmp_str) < 0) || (tmp_str == NULL))
	{
	  add_res_data_string (net_buf, "", 0, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}
      else
	{
	  add_res_data_string (net_buf, tmp_str, strlen (tmp_str), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	  db_string_free (tmp_str);
	}

      /* 6. action time */
      if (db_trigger_action_time (tmp_p->op, &trig_time) < 0)
	{
	  str_buf[0] = '\0';
	}
      else
	{
	  trigger_time_str (trig_time, str_buf);
	}
      add_res_data_string (net_buf, str_buf, strlen (str_buf), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 7. action */
      tmp_str = NULL;
      if ((db_trigger_action (tmp_p->op, &tmp_str) < 0) || (tmp_str == NULL))
	{
	  add_res_data_string (net_buf, "", 0, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}
      else
	{
	  add_res_data_string (net_buf, tmp_str, strlen (tmp_str), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	  db_string_free (tmp_str);
	}

      /* 8. priority */
      trig_priority = 0;
      db_trigger_priority (tmp_p->op, &trig_priority);
      add_res_data_float (net_buf, (float) trig_priority, 0, NULL);

      /* 9. condition time */
      if (db_trigger_condition_time (tmp_p->op, &trig_time) < 0)
	{
	  str_buf[0] = '\0';
	}
      else
	{
	  trigger_time_str (trig_time, str_buf);
	}
      add_res_data_string (net_buf, str_buf, strlen (str_buf), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 10. condition */
      tmp_str = NULL;
      if ((db_trigger_condition (tmp_p->op, &tmp_str) < 0) || (tmp_str == NULL))
	{
	  add_res_data_string (net_buf, "", 0, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}
      else
	{
	  add_res_data_string (net_buf, tmp_str, strlen (tmp_str), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	  db_string_free (tmp_str);
	}

      /* 11. comment */
      tmp_str = NULL;
      if ((db_trigger_comment (tmp_p->op, &tmp_str) < 0) || (tmp_str == NULL))
	{
	  add_res_data_string (net_buf, "", 0, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	}
      else
	{
	  add_res_data_string (net_buf, tmp_str, strlen (tmp_str), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);
	  db_string_free (tmp_str);
	}

      tuple_num++;
      cursor_pos++;
    }

  if (tmp_p == NULL)
    {
      fetch_end_flag = 1;
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_byte (net_buf, fetch_end_flag);
    }

  net_buf_overwrite_int (net_buf, tuple_num_msg_offset, tuple_num);

  srv_handle->cur_result = (void *) tmp_p;
  srv_handle->cursor_pos = cursor_pos;

  return 0;
}

static int
fetch_privilege (T_SRV_HANDLE * srv_handle, int cursor_pos, int fetch_count, char fetch_flag, int result_set_idx,
		 T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  T_OBJECT dummy_obj;
  int num_result;
  int tuple_num, tuple_num_msg_offset;
  int i;
  T_PRIV_TABLE *priv_table;
  char fetch_end_flag = 0;
  T_BROKER_VERSION client_version = req_info->client_version;

  priv_table = (T_PRIV_TABLE *) (srv_handle->session);
  if (priv_table == NULL)
    {
      return ERROR_INFO_SET (CAS_ER_NO_MORE_DATA, CAS_ERROR_INDICATOR);
    }

  num_result = srv_handle->sch_tuple_num;

  memset (&dummy_obj, 0, sizeof (T_OBJECT));

  if (cursor_pos < 1 || num_result < cursor_pos)
    {
      return ERROR_INFO_SET (CAS_ER_NO_MORE_DATA, CAS_ERROR_INDICATOR);
    }

  tuple_num = 0;
  net_buf_cp_int (net_buf, tuple_num, &tuple_num_msg_offset);

  for (i = 0; (i < fetch_count) && (cursor_pos <= num_result); i++)
    {
      const char *p;
      int index;

      index = cursor_pos - 1;

      net_buf_cp_int (net_buf, cursor_pos, NULL);
      net_buf_cp_object (net_buf, &dummy_obj);

      /* 1. name */
      p = priv_table[index].class_name;
      add_res_data_string (net_buf, p, strlen (p), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 2. privilege */
      switch (priv_table[index].priv)
	{
	case DB_AUTH_SELECT:
	  p = "SELECT";
	  break;
	case DB_AUTH_INSERT:
	  p = "INSERT";
	  break;
	case DB_AUTH_UPDATE:
	  p = "UPDATE";
	  break;
	case DB_AUTH_DELETE:
	  p = "DELETE";
	  break;
	case DB_AUTH_ALTER:
	  p = "ALTER";
	  break;
	case DB_AUTH_INDEX:
	  p = "INDEX";
	  break;
	case DB_AUTH_EXECUTE:
	  p = "EXECUTE";
	  break;
	default:
	  p = "NONE";
	  break;
	}
      add_res_data_string (net_buf, p, strlen (p), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 3. grantable */
      if (priv_table[index].grant)
	{
	  p = "YES";
	}
      else
	{
	  p = "NO";
	}
      add_res_data_string (net_buf, p, strlen (p), 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      tuple_num++;
      cursor_pos++;
    }

  if (cursor_pos > num_result)
    {
      fetch_end_flag = 1;
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_byte (net_buf, fetch_end_flag);
    }

  net_buf_overwrite_int (net_buf, tuple_num_msg_offset, tuple_num);

  return 0;
}

static int
fetch_foreign_keys (T_SRV_HANDLE * srv_handle, int cursor_pos, int fetch_count, char fetch_flag, int result_set_idx,
		    T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  T_OBJECT dummy_obj = { 0, 0, 0 };
  T_FK_INFO_RESULT *fk_res;
  int tuple_num_msg_offset;
  char fetch_end_flag = 0;
  T_BROKER_VERSION client_version = req_info->client_version;

  cursor_pos = 1;
  net_buf_cp_int (net_buf, 0, &tuple_num_msg_offset);

  for (fk_res = (T_FK_INFO_RESULT *) srv_handle->session; fk_res != NULL; fk_res = fk_res->next)
    {
      net_buf_cp_int (net_buf, cursor_pos, NULL);
      net_buf_cp_object (net_buf, &dummy_obj);

      /* 1. PKTABLE_NAME */
      add_res_data_string_safe (net_buf, fk_res->pktable_name, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 2. PKCOLUMN_NAME */
      add_res_data_string_safe (net_buf, fk_res->pkcolumn_name, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 3. FKTABLE_NAME */
      add_res_data_string_safe (net_buf, fk_res->fktable_name, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 4. FKCOLUMN_NAME */
      add_res_data_string_safe (net_buf, fk_res->fkcolumn_name, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 5. KEY_SEQ */
      add_res_data_short (net_buf, fk_res->key_seq, 0, NULL);

      /* 6. UPDATE_RULE */
      add_res_data_short (net_buf, fk_res->update_action, 0, NULL);

      /* 7. DELETE_RULE */
      add_res_data_short (net_buf, fk_res->delete_action, 0, NULL);

      /* 8. FK_NAME */
      add_res_data_string_safe (net_buf, fk_res->fk_name, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      /* 9. PK_NAME */
      add_res_data_string_safe (net_buf, fk_res->pk_name, 0, CAS_SCHEMA_DEFAULT_CHARSET, NULL);

      cursor_pos++;
    }

  if (fk_res == NULL)
    {
      fetch_end_flag = 1;
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_byte (net_buf, fetch_end_flag);
    }

  net_buf_overwrite_int (net_buf, tuple_num_msg_offset, cursor_pos - 1);

  return 0;
}

static int
fetch_not_supported (T_SRV_HANDLE * srv_handle, int cursor_pos, int fetch_count, char fetch_flag, int result_set_idx,
		     T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  return ERROR_INFO_SET (CAS_ER_NOT_IMPLEMENTED, CAS_ERROR_INDICATOR);
}

static void
add_res_data_bytes (T_NET_BUF * net_buf, const char *str, int size, unsigned char ext_type, int *net_size)
{
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + size, NULL);	/* type */
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
    }
  else
    {
      net_buf_cp_int (net_buf, size, NULL);
    }

  /* do not append NULL terminator */
  net_buf_cp_str (net_buf, str, size);

  if (net_size)
    {
      *net_size = NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + size;
    }
}

static void
add_res_data_string (T_NET_BUF * net_buf, const char *str, int size, unsigned char ext_type, unsigned char charset,
		     int *net_size)
{
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + size + 1, NULL);	/* type, NULL terminator */
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, charset);
    }
  else
    {
      net_buf_cp_int (net_buf, size + 1, NULL);	/* NULL terminator */
    }

  net_buf_cp_str (net_buf, str, size);
  net_buf_cp_byte (net_buf, '\0');

  if (net_size)
    {
      *net_size = NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + size + NET_SIZE_BYTE;
    }
}

static void
add_res_data_string_safe (T_NET_BUF * net_buf, const char *str, unsigned char ext_type, unsigned char charset,
			  int *net_size)
{
  if (str != NULL)
    {
      add_res_data_string (net_buf, str, strlen (str), ext_type, charset, net_size);
    }
  else
    {
      add_res_data_string (net_buf, "", 0, ext_type, charset, net_size);
    }
}

static void
add_res_data_int (T_NET_BUF * net_buf, int value, unsigned char ext_type, int *net_size)
{
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + NET_SIZE_INT, NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
      net_buf_cp_int (net_buf, value, NULL);
    }
  else
    {
      net_buf_cp_int (net_buf, NET_SIZE_INT, NULL);
      net_buf_cp_int (net_buf, value, NULL);
    }

  if (net_size)
    {
      *net_size = NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + NET_SIZE_INT;
    }
}

static void
add_res_data_bigint (T_NET_BUF * net_buf, DB_BIGINT value, unsigned char ext_type, int *net_size)
{
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + NET_SIZE_BIGINT, NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
      net_buf_cp_bigint (net_buf, value, NULL);
    }
  else
    {
      net_buf_cp_int (net_buf, NET_SIZE_BIGINT, NULL);
      net_buf_cp_bigint (net_buf, value, NULL);
    }

  if (net_size)
    {
      *net_size = NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + NET_SIZE_BIGINT;
    }
}

static void
add_res_data_short (T_NET_BUF * net_buf, short value, unsigned char ext_type, int *net_size)
{
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + NET_SIZE_SHORT, NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
      net_buf_cp_short (net_buf, value);
    }
  else
    {
      net_buf_cp_int (net_buf, NET_SIZE_SHORT, NULL);
      net_buf_cp_short (net_buf, value);
    }

  if (net_size)
    {
      *net_size = NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + NET_SIZE_SHORT;
    }
}

static void
add_res_data_float (T_NET_BUF * net_buf, float value, unsigned char ext_type, int *net_size)
{
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + NET_SIZE_FLOAT, NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
      net_buf_cp_float (net_buf, value);
    }
  else
    {
      net_buf_cp_int (net_buf, NET_SIZE_FLOAT, NULL);
      net_buf_cp_float (net_buf, value);
    }

  if (net_size)
    {
      *net_size = NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + NET_SIZE_FLOAT;
    }
}

static void
add_res_data_double (T_NET_BUF * net_buf, double value, unsigned char ext_type, int *net_size)
{
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + NET_SIZE_DOUBLE, NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
      net_buf_cp_double (net_buf, value);
    }
  else
    {
      net_buf_cp_int (net_buf, NET_SIZE_DOUBLE, NULL);
      net_buf_cp_double (net_buf, value);
    }

  if (net_size)
    {
      *net_size = NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + NET_SIZE_DOUBLE;
    }
}

static void
add_res_data_timestamp (T_NET_BUF * net_buf, short yr, short mon, short day, short hh, short mm, short ss,
			unsigned char ext_type, int *net_size)
{
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + NET_SIZE_TIMESTAMP, NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
    }
  else
    {
      net_buf_cp_int (net_buf, NET_SIZE_TIMESTAMP, NULL);
    }

  net_buf_cp_short (net_buf, yr);
  net_buf_cp_short (net_buf, mon);
  net_buf_cp_short (net_buf, day);
  net_buf_cp_short (net_buf, hh);
  net_buf_cp_short (net_buf, mm);
  net_buf_cp_short (net_buf, ss);

  if (net_size)
    {
      *net_size = (NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + NET_SIZE_TIMESTAMP);
    }
}

static void
add_res_data_timestamptz (T_NET_BUF * net_buf, short yr, short mon, short day, short hh, short mm, short ss,
			  char *tz_str, unsigned char ext_type, int *net_size)
{
  int tz_size;

  tz_size = strlen (tz_str);

  if (ext_type)
    {
      net_buf_cp_int (net_buf, (NET_BUF_TYPE_SIZE (net_buf) + NET_SIZE_TIMESTAMP + tz_size + 1), NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
    }
  else
    {
      net_buf_cp_int (net_buf, NET_SIZE_TIMESTAMP + tz_size + 1, NULL);
    }

  net_buf_cp_short (net_buf, yr);
  net_buf_cp_short (net_buf, mon);
  net_buf_cp_short (net_buf, day);
  net_buf_cp_short (net_buf, hh);
  net_buf_cp_short (net_buf, mm);
  net_buf_cp_short (net_buf, ss);

  net_buf_cp_str (net_buf, tz_str, tz_size);
  net_buf_cp_byte (net_buf, '\0');

  if (net_size)
    {
      *net_size = (NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + NET_SIZE_TIMESTAMP + tz_size + 1);
    }
}

static void
add_res_data_datetime (T_NET_BUF * net_buf, short yr, short mon, short day, short hh, short mm, short ss, short ms,
		       unsigned char ext_type, int *net_size)
{
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + NET_SIZE_DATETIME, NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
    }
  else
    {
      net_buf_cp_int (net_buf, NET_SIZE_DATETIME, NULL);
    }

  net_buf_cp_short (net_buf, yr);
  net_buf_cp_short (net_buf, mon);
  net_buf_cp_short (net_buf, day);
  net_buf_cp_short (net_buf, hh);
  net_buf_cp_short (net_buf, mm);
  net_buf_cp_short (net_buf, ss);
  net_buf_cp_short (net_buf, ms);

  if (net_size)
    {
      *net_size = (NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + NET_SIZE_DATETIME);
    }
}

static void
add_res_data_datetimetz (T_NET_BUF * net_buf, short yr, short mon, short day, short hh, short mm, short ss, short ms,
			 char *tz_str, unsigned char ext_type, int *net_size)
{
  int tz_size;
  int net_buf_type_size = NET_BUF_TYPE_SIZE (net_buf);

  tz_size = strlen (tz_str);


  if (ext_type)
    {
      net_buf_cp_int (net_buf, (net_buf_type_size + NET_SIZE_DATETIME + tz_size + 1), NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
    }
  else
    {
      net_buf_cp_int (net_buf, NET_SIZE_DATETIME + tz_size + 1, NULL);
    }

  net_buf_cp_short (net_buf, yr);
  net_buf_cp_short (net_buf, mon);
  net_buf_cp_short (net_buf, day);
  net_buf_cp_short (net_buf, hh);
  net_buf_cp_short (net_buf, mm);
  net_buf_cp_short (net_buf, ss);
  net_buf_cp_short (net_buf, ms);

  net_buf_cp_str (net_buf, tz_str, tz_size);
  net_buf_cp_byte (net_buf, '\0');

  if (net_size)
    {
      *net_size = (NET_SIZE_INT + (ext_type ? net_buf_type_size : 0) + NET_SIZE_DATETIME + tz_size + 1);
    }
}

static void
add_res_data_time (T_NET_BUF * net_buf, short hh, short mm, short ss, unsigned char ext_type, int *net_size)
{
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + NET_SIZE_TIME, NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
    }
  else
    {
      net_buf_cp_int (net_buf, NET_SIZE_TIME, NULL);
    }

  net_buf_cp_short (net_buf, hh);
  net_buf_cp_short (net_buf, mm);
  net_buf_cp_short (net_buf, ss);

  if (net_size)
    {
      *net_size = NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + NET_SIZE_TIME;
    }
}

static void
add_res_data_date (T_NET_BUF * net_buf, short yr, short mon, short day, unsigned char ext_type, int *net_size)
{
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + NET_SIZE_DATE, NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
    }
  else
    {
      net_buf_cp_int (net_buf, NET_SIZE_DATE, NULL);
    }

  net_buf_cp_short (net_buf, yr);
  net_buf_cp_short (net_buf, mon);
  net_buf_cp_short (net_buf, day);

  if (net_size)
    {
      *net_size = NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + NET_SIZE_DATE;
    }
}

static void
add_res_data_object (T_NET_BUF * net_buf, T_OBJECT * obj, unsigned char ext_type, int *net_size)
{
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + NET_SIZE_OBJECT, NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
    }
  else
    {
      net_buf_cp_int (net_buf, NET_SIZE_OBJECT, NULL);
    }

  net_buf_cp_object (net_buf, obj);

  if (net_size)
    {
      *net_size = NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + NET_SIZE_OBJECT;
    }
}

static void
add_res_data_lobfile_handle (T_NET_BUF * net_buf, T_LOB_HANDLE * lobfile, unsigned char ext_type, int *net_size)
{
  int lobfile_handle_size = (NET_SIZE_INT + NET_SIZE_INT64 + NET_SIZE_INT + lobfile->locator_size);

  /* db_type + lobfile_size + locator_size + locator including null character */
  if (ext_type)
    {
      net_buf_cp_int (net_buf, NET_BUF_TYPE_SIZE (net_buf) + lobfile_handle_size, NULL);
      net_buf_cp_cas_type_and_charset (net_buf, ext_type, CAS_SCHEMA_DEFAULT_CHARSET);
    }
  else
    {
      net_buf_cp_int (net_buf, lobfile_handle_size, NULL);
    }
  net_buf_cp_lobfile_handle (net_buf, lobfile);
  if (net_size)
    {
      *net_size = NET_SIZE_INT + (ext_type ? NET_BUF_TYPE_SIZE (net_buf) : 0) + lobfile_handle_size;
    }
}

static void
trigger_event_str (DB_TRIGGER_EVENT trig_event, char *buf)
{
  if (trig_event == TR_EVENT_UPDATE)
    {
      strcpy (buf, "UPDATE");
    }
  else if (trig_event == TR_EVENT_STATEMENT_UPDATE)
    {
      strcpy (buf, "STATEMENT_UPDATE");
    }
  else if (trig_event == TR_EVENT_DELETE)
    {
      strcpy (buf, "DELETE");
    }
  else if (trig_event == TR_EVENT_STATEMENT_DELETE)
    {
      strcpy (buf, "STATEMENT_DELETE");
    }
  else if (trig_event == TR_EVENT_INSERT)
    {
      strcpy (buf, "INSERT");
    }
  else if (trig_event == TR_EVENT_STATEMENT_INSERT)
    {
      strcpy (buf, "STATEMENT_INSERT");
    }
  else if (trig_event == TR_EVENT_ALTER)
    {
      strcpy (buf, "ALTER");
    }
  else if (trig_event == TR_EVENT_DROP)
    {
      strcpy (buf, "DROP");
    }
  else if (trig_event == TR_EVENT_COMMIT)
    {
      strcpy (buf, "COMMIT");
    }
  else if (trig_event == TR_EVENT_ROLLBACK)
    {
      strcpy (buf, "ROLLBACK");
    }
  else if (trig_event == TR_EVENT_ABORT)
    {
      strcpy (buf, "ABORT");
    }
  else if (trig_event == TR_EVENT_TIMEOUT)
    {
      strcpy (buf, "TIMEOUT");
    }
  else if (trig_event == TR_EVENT_ALL)
    {
      strcpy (buf, "ALL");
    }
  else
    {
      strcpy (buf, "NULL");
    }
}

static void
trigger_status_str (DB_TRIGGER_STATUS trig_status, char *buf)
{
  if (trig_status == TR_STATUS_INACTIVE)
    {
      strcpy (buf, "INACTIVE");
    }
  else if (trig_status == TR_STATUS_ACTIVE)
    {
      strcpy (buf, "ACTIVE");
    }
  else if (trig_status == TR_STATUS_INVALID)
    {
      strcpy (buf, "INVALID");
    }
  else
    {
      strcpy (buf, "");
    }
}

static void
trigger_time_str (DB_TRIGGER_TIME trig_time, char *buf)
{
  if (trig_time == TR_TIME_BEFORE)
    {
      strcpy (buf, "BEFORE");
    }
  else if (trig_time == TR_TIME_AFTER)
    {
      strcpy (buf, "AFTER");
    }
  else if (trig_time == TR_TIME_DEFERRED)
    {
      strcpy (buf, "DEFERRED");
    }
  else
    {
      strcpy (buf, "");
    }
}

static int
prepare_column_list_info_set (DB_SESSION * session, char prepare_flag, T_QUERY_RESULT * q_result, T_NET_BUF * net_buf,
			      T_BROKER_VERSION client_version)
{
  DB_QUERY_TYPE *column_info = NULL, *col;
  DB_DOMAIN *domain;
  int num_cols;
  DB_TYPE db_type;
  int num_col_offset;
  char *col_name, *attr_name, *class_name;
  T_COL_UPDATE_INFO *col_update_info = NULL;
  char stmt_type = q_result->stmt_type;
  int stmt_id = q_result->stmt_id;
  char updatable_flag = prepare_flag & CCI_PREPARE_UPDATABLE;
  char *null_type_column = NULL;

  q_result->col_updatable = FALSE;
  q_result->include_oid = FALSE;
  if (q_result->null_type_column != NULL)
    {
      FREE_MEM (q_result->null_type_column);
    }
  hm_col_update_info_free (q_result);

  if (stmt_type == CUBRID_STMT_SELECT)
    {
      if (updatable_flag)
	updatable_flag = TRUE;

      if (prepare_flag)
	{
	  if (db_query_produce_updatable_result (session, stmt_id) <= 0)
	    {
	      updatable_flag = FALSE;
	    }
	  else
	    {
	      q_result->include_oid = TRUE;
	    }
	}

      column_info = db_get_query_type_list (session, stmt_id);
      if (column_info == NULL)
	{
	  return ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
	}

      net_buf_cp_byte (net_buf, updatable_flag);

      num_cols = 0;
      net_buf_cp_int (net_buf, num_cols, &num_col_offset);
      for (col = column_info; col != NULL; col = db_query_format_next (col))
	{
	  char set_type;
	  unsigned char cas_type;
	  int precision;
	  short scale;
	  char *temp_column = NULL;
	  char charset;

	  temp_column = (char *) REALLOC (null_type_column, num_cols + 1);
	  if (temp_column == NULL)
	    {
	      if (null_type_column != NULL)
		{
		  FREE_MEM (null_type_column);
		}
	      FREE_MEM (col_update_info);
	      return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	    }
	  null_type_column = temp_column;
	  null_type_column[num_cols] = 0;

	  if (stripped_column_name)
	    {
	      col_name = (char *) db_query_format_name (col);
	    }
	  else
	    {
	      col_name = (char *) db_query_format_original_name (col);
	      if (strchr (col_name, '*') != NULL)
		{
		  col_name = (char *) db_query_format_name (col);
		}
	    }
	  class_name = (char *) db_query_format_class_name (col);
	  attr_name = (char *) db_query_format_attr_name (col);

	  if (updatable_flag)
	    {
	      col_update_info =
		(T_COL_UPDATE_INFO *) REALLOC (col_update_info, sizeof (T_COL_UPDATE_INFO) * (num_cols + 1));
	      if (col_update_info == NULL)
		{
		  updatable_flag = FALSE;
		}
	      else
		{
		  hm_col_update_info_clear (&(col_update_info[num_cols]));

		  col_update_info[num_cols].updatable = FALSE;
		  if (db_query_format_col_type (col) == DB_COL_NAME)
		    {
		      ALLOC_COPY_STRLEN (col_update_info[num_cols].attr_name, attr_name);
		      ALLOC_COPY_STRLEN (col_update_info[num_cols].class_name, class_name);
		      if (col_update_info[num_cols].attr_name != NULL && col_update_info[num_cols].class_name != NULL)
			{
			  col_update_info[num_cols].updatable = TRUE;
			}
		    }
		}
	    }

	  if (updatable_flag == FALSE || col_update_info[num_cols].updatable == FALSE)
	    {
	      attr_name = (char *) "";
	    }

	  domain = column_domain (col, q_result, num_cols, client_version);
	  db_type = TP_DOMAIN_TYPE (domain);


	  if (TP_IS_SET_TYPE (db_type))
	    {
	      set_type = get_set_domain (domain, NULL, NULL, NULL, &charset);

	      cas_type = set_extended_cas_type ((T_CCI_U_TYPE) set_type, db_type);
	      precision = 0;
	      scale = 0;
	    }
	  else
	    {
	      cas_type = set_extended_cas_type (CCI_U_TYPE_UNKNOWN, db_type);
	      precision = db_domain_precision (domain);
	      scale = (short) db_domain_scale (domain);
	      charset = db_domain_codeset (domain);
	    }

	  if (IS_NULL_CAS_TYPE (cas_type))
	    {
	      null_type_column[num_cols] = 1;
	    }

	  /*
	   * if (cas_type == CCI_U_TYPE_CHAR && precision < 0)
	   *   precision = 0;
	   */

	  if (CAS_SHM_CFG (max_string_length) >= 0)
	    {
	      if (precision < 0 || precision > CAS_SHM_CFG (max_string_length))
		{
		  precision = CAS_SHM_CFG (max_string_length);
		}
	    }


	  set_column_info (net_buf, cas_type, scale, precision, charset, col_name, attr_name, class_name,
			   db_query_format_attribute (col), client_version);

	  num_cols++;
	}

      q_result->null_type_column = null_type_column;
      if (q_result->result == NULL)
	{
	  /* the PREPARE reply: the column info a client holds until an execution sends it again */
	  FREE_MEM (q_result->untyped_column);
	  q_result->num_untyped_column = 0;
	  if (num_cols > 0 && (q_result->untyped_column = (char *) MALLOC (num_cols)) != NULL)
	    {
	      memcpy (q_result->untyped_column, null_type_column, num_cols);
	      q_result->num_untyped_column = num_cols;
	    }
	}
      net_buf_overwrite_int (net_buf, num_col_offset, num_cols);
      if (column_info)
	{
	  db_query_format_free (column_info);
	}
      q_result->col_updatable = updatable_flag;
      q_result->num_column = num_cols;
      q_result->col_update_info = col_update_info;
    }
  else if (stmt_type == CUBRID_STMT_CALL || stmt_type == CUBRID_STMT_GET_STATS || stmt_type == CUBRID_STMT_EVALUATE)
    {
      q_result->null_type_column = (char *) MALLOC (1);
      if (q_result->null_type_column == NULL)
	{
	  return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	}
      q_result->null_type_column[0] = 1;

      updatable_flag = 0;
      net_buf_cp_byte (net_buf, updatable_flag);
      net_buf_cp_int (net_buf, 1, NULL);
      prepare_column_info_set (net_buf, 0, 0, 0, CAS_SCHEMA_DEFAULT_CHARSET, "", "", 0, 0, 0, 0, 0, 0, 0, "", "", 0,
			       client_version);
    }
  else
    {
      updatable_flag = 0;
      net_buf_cp_byte (net_buf, updatable_flag);
      net_buf_cp_int (net_buf, 0, NULL);
    }

  return 0;
}

/*
 * column_domain () - CBRD-27679: the domain of a result column the client receives: the compiled one, or for a column
 *   the PREPARE reply left untyped (a bind, a session variable, a NULL) the column's domain in the result of the plan
 *   the execution ran, for a PROTOCOL_V13 or later client (an older one keeps the column info it has always received).
 *   The PREPARE reply decides, not the compiled list at the execution: an EXECUTE statement compiles the list again
 *   with its values.
 */
static DB_DOMAIN *
column_domain (DB_QUERY_TYPE * col, const T_QUERY_RESULT * q_result, int col_idx, T_BROKER_VERSION client_version)
{
  const DB_QUERY_RESULT *result = (const DB_QUERY_RESULT *) q_result->result;

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V13) && col_idx < q_result->num_untyped_column
      && q_result->untyped_column[col_idx] && result != NULL && result->type == T_SELECT)
    {
      /* an OID-including result carries the row's OID in its first list column (cursor_get_tuple_value) */
      const int list_idx = col_idx + (result->res.s.cursor_id.is_oid_included ? 1 : 0);
      if (list_idx < result->res.s.cursor_id.list_id.type_list.type_cnt)
	{
	  return result->res.s.cursor_id.list_id.type_list.domp[list_idx];
	}
    }
  return db_query_format_domain (col);
}

/*
 * column_types_vary () - CBRD-27679: whether an execution sends a PROTOCOL_V13 or later client the column info again:
 *   when the PREPARE reply left a result column untyped, which column_domain types by the plan the execution ran. It
 *   is sent at every such execution, not only when the types change: under a SHARD proxy connections share one handle
 *   and its PREPARE reply, so the handle cannot know which column info the requesting client holds.
 */
static bool
column_types_vary (const T_QUERY_RESULT * q_result, T_BROKER_VERSION client_version)
{
  int i;

  if (!DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V13) || q_result->stmt_type != CUBRID_STMT_SELECT)
    {
      return false;
    }

  for (i = 0; i < q_result->num_untyped_column; i++)
    {
      if (q_result->untyped_column[i])
	{
	  return true;
	}
    }

  return false;
}

static int
execute_info_set (T_SRV_HANDLE * srv_handle, T_NET_BUF * net_buf, T_BROKER_VERSION client_version, char exec_flag)
{
  int i, tuple_count, error;
  char stmt_type;
  T_OBJECT ins_oid;
  DB_VALUE val;
  DB_OBJECT *ins_obj_p;
  int retval = 0;
  CACHE_TIME srv_cache_time;

  net_buf_cp_int (net_buf, srv_handle->num_q_result, NULL);

  for (i = 0; i < srv_handle->num_q_result; i++)
    {
      stmt_type = srv_handle->q_result[i].stmt_type;
      tuple_count = srv_handle->q_result[i].tuple_count;

      net_buf_cp_byte (net_buf, stmt_type);
      net_buf_cp_int (net_buf, tuple_count, NULL);

      if (stmt_type == CUBRID_STMT_INSERT && srv_handle->q_result[i].result != NULL)
	{
	  DB_QUERY_RESULT *qres = (DB_QUERY_RESULT *) srv_handle->q_result[i].result;

	  if (qres->type == T_SELECT)
	    {
	      /* result of a GET_GENERATED_KEYS request, server insert */
	      memset (&ins_oid, 0, sizeof (T_OBJECT));
	    }
	  else
	    {
	      error = db_query_get_tuple_value ((DB_QUERY_RESULT *) srv_handle->q_result[i].result, 0, &val);
	      if (error < 0)
		{
		  memset (&ins_oid, 0, sizeof (T_OBJECT));
		}
	      else
		{
		  if (DB_VALUE_DOMAIN_TYPE (&val) == DB_TYPE_OBJECT)
		    {
		      ins_obj_p = db_get_object (&val);
		      dbobj_to_casobj (ins_obj_p, &ins_oid);
		      db_value_clear (&val);
		    }
		  else if (DB_VALUE_DOMAIN_TYPE (&val) == DB_TYPE_SEQUENCE)
		    {
		      /* result of a GET_GENERATED_KEYS request, client insert */
		      DB_VALUE value;
		      DB_SEQ *seq = db_get_set (&val);

		      if (seq != NULL && db_col_size (seq) == 1)
			{
			  db_col_get (seq, 0, &value);
			  ins_obj_p = db_get_object (&value);
			  dbobj_to_casobj (ins_obj_p, &ins_oid);
			  db_value_clear (&value);
			}
		      else
			{
			  memset (&ins_oid, 0, sizeof (T_OBJECT));
			}
		      db_value_clear (&val);
		    }
		  else
		    {
		      memset (&ins_oid, 0, sizeof (T_OBJECT));
		    }
		}
	    }
	}
      else
	{
	  memset (&ins_oid, 0, sizeof (T_OBJECT));
	}
      net_buf_cp_object (net_buf, &ins_oid);

      db_query_get_cache_time ((DB_QUERY_RESULT *) srv_handle->q_result[i].result, &srv_cache_time);
      /* send CT */
      net_buf_cp_int (net_buf, srv_cache_time.sec, NULL);
      net_buf_cp_int (net_buf, srv_cache_time.usec, NULL);
    }

  return retval;
}

static char
get_attr_type (DB_OBJECT * obj_p, char *attr_name)
{
  DB_ATTRIBUTE *attribute;
  DB_DOMAIN *attr_domain;
  char db_type;

  attribute = db_get_attribute (obj_p, attr_name);
  if (attribute == NULL)
    {
      return DB_TYPE_NULL;
    }

  attr_domain = db_attribute_domain (attribute);
  if (attr_domain == NULL)
    {
      return DB_TYPE_NULL;
    }

  db_type = TP_DOMAIN_TYPE (attr_domain);

  if (TP_IS_SET_TYPE (db_type))
    {
      if (get_set_domain (attr_domain, NULL, NULL, &db_type, NULL) < 0)
	{
	  db_type = DB_TYPE_NULL;
	}
    }

  return db_type;
}

static char *
get_domain_str (DB_DOMAIN * domain)
{
  DB_TYPE dtype;
  DB_DOMAIN *set_domain;
  DB_OBJECT *dclass;
  char precision_str[16], scale_str[16];
  int prec, scale;
  char *domain_str = NULL;
  const char *p = "";
  int size;
  int is_first = TRUE;
  const char *collection_str;
  char *set_dom_name_p;

  precision_str[0] = scale_str[0] = '\0';
  dtype = TP_DOMAIN_TYPE (domain);
  prec = db_domain_precision (domain);
  scale = db_domain_scale (domain);

  if (prec > 0)
    {
      sprintf (precision_str, "%d", prec);
    }

  if (scale > 0)
    {
      sprintf (scale_str, "%d", scale);
    }

  collection_str = NULL;

  switch (dtype)
    {
    case DB_TYPE_OBJECT:
      dclass = db_domain_class (domain);
      if (dclass == NULL)
	{
	  p = "object";
	}
      else
	{
	  p = db_get_class_name (dclass);
	}
      break;

    case DB_TYPE_SET:
      collection_str = "set";
      [[fallthrough]];
    case DB_TYPE_MULTISET:
      if (collection_str == NULL)
	{
	  collection_str = "multiset";
	}
      [[fallthrough]];
    case DB_TYPE_SEQUENCE:	/* DB_TYPE_LIST */
      if (collection_str == NULL)
	{
	  collection_str = "sequence";
	}
      set_domain = db_domain_set (domain);
      size = strlen (collection_str) + 3;

      domain_str = (char *) malloc (size);
      if (domain_str == NULL)
	{
	  return NULL;
	}

      sprintf (domain_str, "%s(", collection_str);
      for (; set_domain; set_domain = db_domain_next (set_domain))
	{
	  set_dom_name_p = get_domain_str (set_domain);
	  if (set_dom_name_p == NULL)
	    {
	      continue;
	    }

	  if (is_first == TRUE)
	    {
	      size += (strlen (set_dom_name_p) + 1);
	    }
	  else
	    {
	      size += (strlen (set_dom_name_p) + 3);
	    }

	  domain_str = (char *) realloc (domain_str, size);
	  if (domain_str == NULL)
	    {
	      FREE_MEM (set_dom_name_p);
	      return NULL;
	    }

	  if (is_first == TRUE)
	    {
	      is_first = FALSE;
	    }
	  else
	    {
	      strcat (domain_str, ", ");
	    }
	  strcat (domain_str, set_dom_name_p);
	  FREE_MEM (set_dom_name_p);
	}
      strcat (domain_str, ")");
      break;

    case DB_TYPE_NUMERIC:
      sprintf (scale_str, "%d", scale);
      [[fallthrough]];
    default:
      p = (char *) db_get_type_name (dtype);
      if (p == NULL)
	{
	  p = "";
	}
    }

  if (domain_str == NULL)
    {
      int avail_size;
      char *domain_str_p;

      size = strlen (p) + 1;
      if (precision_str[0] != '\0')
	{
	  size += strlen (precision_str) + 2;
	}

      if (scale_str[0] != '\0')
	{
	  size += strlen (scale_str) + 1;
	}

      domain_str = (char *) malloc (size);
      if (domain_str == NULL)
	{
	  return NULL;
	}

      domain_str_p = domain_str;
      avail_size = size;
      STRING_APPEND (domain_str_p, avail_size, "%s", p);
      if (precision_str[0] != '\0')
	{
	  STRING_APPEND (domain_str_p, avail_size, "(%s", precision_str);
	  if (scale_str[0] != '\0')
	    {
	      STRING_APPEND (domain_str_p, avail_size, ",%s", scale_str);
	    }
	  STRING_APPEND (domain_str_p, avail_size, ")");
	}
    }

  return domain_str;
}

static DB_OBJECT *
ux_str_to_obj (char *str)
{
  DB_OBJECT *obj;
  DB_IDENTIFIER oid;
  int page, slot, vol;
  int read;
  char del1, del2, del3;

  if (str == NULL)
    {
      return NULL;
    }

  read = sscanf (str, "%c%d%c%d%c%d", &del1, &page, &del2, &slot, &del3, &vol);
  if (read != 6)
    {
      return NULL;
    }

  if (del1 != '@' || del2 != '|' || del3 != '|')
    {
      return NULL;
    }

  if (page < 0 || slot < 0 || vol < 0)
    {
      return NULL;
    }

  oid.pageid = page;
  oid.slotid = slot;
  oid.volid = vol;
  obj = db_object (&oid);
  if (db_is_instance (obj) > 0)
    {
      return obj;
    }

  return NULL;
}

static int
sch_class_info (T_NET_BUF * net_buf, char *class_name, char pattern_flag, char v_class_flag, T_SRV_HANDLE * srv_handle,
		T_BROKER_VERSION client_version)
{
  char sql_stmt[QUERY_BUFFER_MAX], *sql_p = sql_stmt;
  int avail_size = sizeof (sql_stmt) - 1;
  int num_result;
  char schema_name[DB_MAX_SCHEMA_LENGTH] = { '\0' };
  char *class_name_only = NULL;

  ut_tolower (class_name);

  if (class_name)
    {
      char *dot = NULL;
      int len = 0;

      class_name_only = class_name;
      dot = strchr (class_name, '.');
      if (dot)
	{
	  len = STATIC_CAST (int, dot - class_name);
	  /* If the length is not correct, the username is invalid, so compare the entire class_name. */
	  if (len > 0 && len < DB_MAX_SCHEMA_LENGTH)
	    {
	      memcpy (schema_name, class_name, len);
	      schema_name[len] = '\0';
	      class_name_only = dot + 1;
	    }
	}
    }

  // *INDENT-OFF*
  STRING_APPEND (sql_p, avail_size,
	"SELECT "
	  CLASS_UNIQUE_NAME_EXPR ("is_system_class", "owner_name", "class_name")
	  " AS unique_name, "
	  "CAST ( "
	      "CASE "
		"WHEN is_system_class = 'YES' THEN 0 "
		"WHEN class_type = 'CLASS' THEN 2 "
		"ELSE 1 "
		"END "
	      "AS SHORT "
	    "), "
	  "comment "
	"FROM "
	  "db_class "
	"WHERE 1 = 1 ");
  // *INDENT-ON*

  if (v_class_flag)
    {
      STRING_APPEND (sql_p, avail_size, "AND class_type = 'VCLASS' ");
    }

  if (pattern_flag & CCI_CLASS_NAME_PATTERN_MATCH)
    {
      if (class_name_only)
	{
	  STRING_APPEND (sql_p, avail_size, "AND class_name LIKE '%s' ESCAPE '%s' ", class_name_only,
			 get_backslash_escape_string ());
	}
    }
  else
    {
      if (class_name_only == NULL)
	{
	  class_name_only = CONST_CAST (char *, "");
	}
      STRING_APPEND (sql_p, avail_size, "AND class_name = '%s' ", class_name_only);
    }

  if (*schema_name)
    {
      STRING_APPEND (sql_p, avail_size, "AND owner_name = UPPER ('%s') ", schema_name);
    }

  num_result = sch_query_execute (srv_handle, sql_stmt, net_buf);
  if (num_result < 0)
    {
      return num_result;
    }

  net_buf_cp_int (net_buf, num_result, NULL);
  schema_table_meta (net_buf);

  return 0;
}

static int
sch_attr_info (T_NET_BUF * net_buf, char *class_name, char *attr_name, char pattern_flag, char class_attr_flag,
	       T_SRV_HANDLE * srv_handle)
{
  char sql_stmt[QUERY_BUFFER_MAX], *sql_p = sql_stmt;
  int avail_size = sizeof (sql_stmt) - 1;
  int num_result;
  char schema_name[DB_MAX_SCHEMA_LENGTH] = { '\0' };
  char *class_name_only = NULL;

  ut_tolower (class_name);
  ut_tolower (attr_name);

  if (class_name)
    {
      char *dot = NULL;
      int len = 0;

      class_name_only = class_name;
      dot = strchr (class_name, '.');
      if (dot)
	{
	  len = STATIC_CAST (int, dot - class_name);
	  /* If the length is not correct, the username is invalid, so compare the entire class_name. */
	  if (len > 0 && len < DB_MAX_SCHEMA_LENGTH)
	    {
	      memcpy (schema_name, class_name, len);
	      schema_name[len] = '\0';
	      class_name_only = dot + 1;
	    }
	}
    }

  // *INDENT-OFF*
  STRING_APPEND (sql_p, avail_size,
	"SELECT "
	  CLASS_UNIQUE_NAME_EXPR (
	      "SELECT b.is_system_class FROM db_class b "
	      "WHERE b.class_name = a.class_name AND b.owner_name = a.owner_name",
	      "a.owner_name", "a.class_name")
	  " AS unique_name, "
	  "a.attr_name "
	"FROM "
	  "db_attribute a "
	"WHERE 1 = 1 ");
  // *INDENT-ON*

  if (class_attr_flag)
    {
      STRING_APPEND (sql_p, avail_size, "AND a.attr_type = 'CLASS' ");
    }
  else
    {
      STRING_APPEND (sql_p, avail_size, "AND a.attr_type in {'INSTANCE', 'SHARED'} ");
    }

  if (pattern_flag & CCI_CLASS_NAME_PATTERN_MATCH)
    {
      if (class_name_only)
	{
	  STRING_APPEND (sql_p, avail_size, "AND a.class_name LIKE '%s' ESCAPE '%s' ", class_name_only,
			 get_backslash_escape_string ());
	}
    }
  else
    {
      if (class_name_only == NULL)
	{
	  class_name_only = CONST_CAST (char *, "");
	}
      STRING_APPEND (sql_p, avail_size, "AND a.class_name = '%s' ", class_name_only);
    }

  if (pattern_flag & CCI_ATTR_NAME_PATTERN_MATCH)
    {
      if (attr_name)
	{
	  STRING_APPEND (sql_p, avail_size, "AND a.attr_name LIKE '%s' ESCAPE '%s' ", attr_name,
			 get_backslash_escape_string ());
	}
    }
  else
    {
      if (attr_name == NULL)
	{
	  attr_name = CONST_CAST (char *, "");
	}
      STRING_APPEND (sql_p, avail_size, "AND a.attr_name = '%s' ", attr_name);
    }

  if (*schema_name)
    {
      STRING_APPEND (sql_p, avail_size, "AND a.owner_name = UPPER ('%s') ", schema_name);
    }

  STRING_APPEND (sql_p, avail_size, "ORDER BY a.class_name, a.def_order ");

  num_result = sch_query_execute (srv_handle, sql_stmt, net_buf);
  if (num_result < 0)
    {
      return num_result;
    }

  net_buf_cp_int (net_buf, num_result, NULL);
  schema_attr_meta (net_buf);

  return 0;
}

static int
sch_attr_with_synonym_info (T_NET_BUF * net_buf, char *class_name, char *attr_name, char pattern_flag,
			    char class_attr_flag, T_SRV_HANDLE * srv_handle)
{
  char sql_stmt[QUERY_BUFFER_MAX], *sql_p = sql_stmt;
  int avail_size = sizeof (sql_stmt) - 1;
  int num_result = 0;
  char schema_name[DB_MAX_SCHEMA_LENGTH] = { '\0' };
  char *class_name_only = NULL;
  char synonym_sql_stmt[QUERY_BUFFER_MAX], *synonym_sql_stmt_p = synonym_sql_stmt;
  int synonym_avail_size = sizeof (synonym_sql_stmt) - 1;
  DB_QUERY_RESULT *query_result = NULL;
  DB_VALUE values[2];
  const char *target_name = NULL;
  const char *target_owner_name = NULL;
  DB_SESSION *session = NULL;
  int stmt_id = 0;
  int err_code = NO_ERROR;
  char target_class_name[DB_MAX_CLASS_LENGTH] = { '\0' };

  ut_tolower (class_name);
  ut_tolower (attr_name);

  if (class_name)
    {
      char *dot = NULL;
      int len = 0;

      class_name_only = class_name;
      dot = strchr (class_name, '.');
      if (dot)
	{
	  len = STATIC_CAST (int, dot - class_name);
	  /* If the length is not correct, the username is invalid, so compare the entire class_name. */
	  if (len > 0 && len < DB_MAX_SCHEMA_LENGTH)
	    {
	      memcpy (schema_name, class_name, len);
	      schema_name[len] = '\0';
	      class_name_only = dot + 1;
	    }
	}
    }

  if (schema_name[0] == '\0')
    {
      strncpy (schema_name, database_user, DB_MAX_SCHEMA_LENGTH - 1);
      schema_name[DB_MAX_SCHEMA_LENGTH - 1] = '\0';
    }

  if (schema_name[0] != '\0' && class_name_only != NULL)
    {
      // *INDENT-OFF*
      STRING_APPEND (synonym_sql_stmt_p, synonym_avail_size,
        "SELECT "
            "target_owner_name, "
            "target_name "
         "FROM "
             "db_synonym "
         "WHERE "
             "1 = 1 "
      );
      // *INDENT-ON*


      if (class_name_only == NULL)
	{
	  class_name_only = CONST_CAST (char *, "");
	}
      STRING_APPEND (synonym_sql_stmt_p, synonym_avail_size, "AND synonym_name = '%s' ", class_name_only);

      if (*schema_name)
	{
	  STRING_APPEND (synonym_sql_stmt_p, synonym_avail_size, "AND synonym_owner_name = UPPER ('%s') ", schema_name);
	}

      db_make_null (&values[0]);
      db_make_null (&values[1]);

      session = db_open_buffer (synonym_sql_stmt);
      if (!session)
	{
	  goto sql_error;
	}

      stmt_id = db_compile_statement (session);
      if (stmt_id < 0)
	{
	  goto sql_error;
	}

      num_result = db_execute_statement (session, stmt_id, &query_result);
      if (num_result > 0)
	{
	  err_code = db_query_first_tuple (query_result);
	  if (err_code != DB_CURSOR_SUCCESS)
	    {
	      goto sql_error;
	    }

	  err_code = db_query_get_tuple_value (query_result, 0, &values[0]);
	  if (err_code != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      goto sql_error;
	    }

	  err_code = db_query_get_tuple_value (query_result, 1, &values[1]);
	  if (err_code != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      goto sql_error;
	    }

	  assert (DB_VALUE_TYPE (&values[0]) == DB_TYPE_STRING);
	  target_owner_name = db_get_string (&values[0]);

	  assert (DB_VALUE_TYPE (&values[1]) == DB_TYPE_STRING);
	  target_name = db_get_string (&values[1]);

	  if (target_name)
	    {
	      strncpy (target_class_name, target_name, DB_MAX_CLASS_LENGTH - 1);
	    }

	  if (target_owner_name)
	    {
	      strncpy (schema_name, target_owner_name, DB_MAX_SCHEMA_LENGTH - 1);
	    }

	  db_value_clear (&values[0]);
	  db_value_clear (&values[1]);

	  if (target_class_name[0] != '\0')
	    {
	      class_name_only = target_class_name;
	    }
	}

      if (query_result != NULL)
	{
	  db_query_end (query_result);
	  query_result = NULL;
	}

      if (session != NULL)
	{
	  db_close_session (session);
	}

      if (num_result < 0)
	{
	  return num_result;
	}

      if (num_result == 0)
	{
	  net_buf_cp_int (net_buf, num_result, NULL);
	  schema_attr_meta (net_buf);

	  return 0;
	}
    }
  else
    {

      net_buf_cp_int (net_buf, 0, NULL);
      schema_attr_meta (net_buf);

      return 0;
    }

  // *INDENT-OFF*
  STRING_APPEND (sql_p, avail_size,
	"SELECT "
	  CLASS_UNIQUE_NAME_EXPR (
	      "SELECT b.is_system_class FROM db_class b "
	      "WHERE b.class_name = a.class_name AND b.owner_name = a.owner_name",
	      "a.owner_name", "a.class_name")
	  " AS unique_name, "
	  "a.attr_name "
	"FROM "
	  "db_attribute a "
	"WHERE 1 = 1 ");
  // *INDENT-ON*

  if (class_attr_flag)
    {
      STRING_APPEND (sql_p, avail_size, "AND a.attr_type = 'CLASS' ");
    }
  else
    {
      STRING_APPEND (sql_p, avail_size, "AND a.attr_type in {'INSTANCE', 'SHARED'} ");
    }

  if (class_name_only == NULL)
    {
      class_name_only = CONST_CAST (char *, "");
    }
  STRING_APPEND (sql_p, avail_size, "AND a.class_name = '%s' ", class_name_only);

  if (pattern_flag & CCI_ATTR_NAME_PATTERN_MATCH)
    {
      if (attr_name)
	{
	  STRING_APPEND (sql_p, avail_size, "AND a.attr_name LIKE '%s' ESCAPE '%s' ", attr_name,
			 get_backslash_escape_string ());
	}
    }
  else
    {
      if (attr_name == NULL)
	{
	  attr_name = CONST_CAST (char *, "");
	}
      STRING_APPEND (sql_p, avail_size, "AND a.attr_name = '%s' ", attr_name);
    }

  if (*schema_name)
    {
      STRING_APPEND (sql_p, avail_size, "AND a.owner_name = UPPER ('%s') ", schema_name);
    }

  STRING_APPEND (sql_p, avail_size, "ORDER BY a.class_name, a.def_order ");

  num_result = sch_query_execute (srv_handle, sql_stmt, net_buf);
  if (num_result < 0)
    {
      return num_result;
    }

  net_buf_cp_int (net_buf, num_result, NULL);
  schema_attr_meta (net_buf);

  return 0;

sql_error:

  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  if (session != NULL)
    {
      db_close_session (session);
    }

  db_value_clear (&values[0]);
  db_value_clear (&values[1]);

  return err_code;
}

static int
sch_queryspec (T_NET_BUF * net_buf, char *class_name, T_SRV_HANDLE * srv_handle)
{
  char sql_stmt[1024], *sql_p = sql_stmt;
  int avail_size = sizeof (sql_stmt) - 1;
  int num_result;
  char schema_name[DB_MAX_SCHEMA_LENGTH] = { '\0' };
  const char *class_name_only = NULL;

  ut_tolower (class_name);

  if (class_name)
    {
      char *dot = NULL;
      int len = 0;

      class_name_only = class_name;
      dot = strchr (class_name, '.');
      if (dot)
	{
	  len = STATIC_CAST (int, dot - class_name);
	  /* If the length is not correct, the username is invalid, so compare the entire class_name. */
	  if (len > 0 && len < DB_MAX_SCHEMA_LENGTH)
	    {
	      memcpy (schema_name, class_name, len);
	      schema_name[len] = '\0';
	      class_name_only = dot + 1;
	    }
	}
    }
  else
    {
      class_name_only = CONST_CAST (char *, "");
    }

  STRING_APPEND (sql_p, avail_size, "SELECT vclass_def FROM db_vclass WHERE vclass_name = '%s' ", class_name_only);

  if (*schema_name)
    {
      STRING_APPEND (sql_p, avail_size, "AND owner_name = UPPER ('%s') ", schema_name);
    }

  num_result = sch_query_execute (srv_handle, sql_stmt, net_buf);
  if (num_result < 0)
    {
      return num_result;
    }

  net_buf_cp_int (net_buf, num_result, NULL);
  schema_query_spec_meta (net_buf);

  return 0;
}

static void
sch_method_info (T_NET_BUF * net_buf, char *class_name, char flag, void **result)
{
  DB_OBJECT *class_obj;
  DB_METHOD *method, *method_list;
  int num_method;

  class_obj = db_find_class (class_name);

  if (flag)
    {
      method_list = db_get_class_methods (class_obj);
    }
  else
    {
      method_list = db_get_methods (class_obj);
    }

  num_method = 0;
  for (method = method_list; method; method = db_method_next (method))
    {
      num_method++;
    }

  net_buf_cp_int (net_buf, num_method, NULL);
  schema_method_meta (net_buf);

  *result = (void *) method_list;
}

static void
sch_methfile_info (T_NET_BUF * net_buf, char *class_name, void **result)
{
  DB_METHFILE *method_files, *mf;
  DB_OBJECT *class_obj;
  int num_mf;

  class_obj = db_find_class (class_name);
  method_files = db_get_method_files (class_obj);

  num_mf = 0;
  for (mf = method_files; mf; mf = db_methfile_next (mf))
    {
      num_mf++;
    }

  net_buf_cp_int (net_buf, num_mf, NULL);
  schema_methodfile_meta (net_buf);

  *result = (void *) method_files;
}

static int
sch_superclass (T_NET_BUF * net_buf, char *class_name, char flag, T_SRV_HANDLE * srv_handle)
{
  DB_OBJECT *class_obj;
  DB_OBJLIST *obj_list, *obj_tmp;
  int num_obj;
  T_CLASS_TABLE *class_table = NULL;
  int alloc_table_size = 0;
  int cls_type;

  class_obj = db_find_class (class_name);
  if (flag)
    {
      obj_list = db_get_superclasses (class_obj);
    }
  else
    {
      obj_list = db_get_subclasses (class_obj);
    }

  num_obj = 0;
  for (obj_tmp = obj_list; obj_tmp; obj_tmp = obj_tmp->next)
    {
      char *p;

      if (num_obj + 1 > alloc_table_size)
	{
	  alloc_table_size += 10;
	  class_table = (T_CLASS_TABLE *) REALLOC (class_table, sizeof (T_CLASS_TABLE) * alloc_table_size);
	  if (class_table == NULL)
	    {
	      db_objlist_free (obj_list);
	      return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	    }
	}

      p = (char *) db_get_class_name (obj_tmp->op);

      class_table[num_obj].class_name = p;
      cls_type = class_type (obj_tmp->op);
      if (cls_type < 0)
	{
	  db_objlist_free (obj_list);
	  return cls_type;
	}
      class_table[num_obj].class_type = cls_type;

      num_obj++;
    }
  db_objlist_free (obj_list);

  net_buf_cp_int (net_buf, num_obj, NULL);
  schema_superclasss_meta (net_buf);

  srv_handle->session = (void *) class_table;
  srv_handle->sch_tuple_num = num_obj;
  return 0;
}

static void
sch_constraint (T_NET_BUF * net_buf, char *class_name, void **result)
{
  DB_OBJECT *class_obj;
  DB_CONSTRAINT *constraint, *tmp_c;
  DB_ATTRIBUTE **attr;
  int num_const;
  int i;
  int type;

  class_obj = db_find_class (class_name);
  constraint = db_get_constraints (class_obj);
  num_const = 0;
  for (tmp_c = constraint; tmp_c; tmp_c = db_constraint_next (tmp_c))
    {
      type = db_constraint_type (tmp_c);
      switch (type)
	{
	case DB_CONSTRAINT_UNIQUE:
	case DB_CONSTRAINT_INDEX:
	case DB_CONSTRAINT_REVERSE_UNIQUE:
	case DB_CONSTRAINT_REVERSE_INDEX:
	  attr = db_constraint_attributes (tmp_c);
	  for (i = 0; attr[i]; i++)
	    {
	      num_const++;
	    }
	default:
	  break;
	}
    }

  net_buf_cp_int (net_buf, num_const, NULL);
  schema_constraint_meta (net_buf);

  *result = (void *) constraint;
}

static void
sch_trigger (T_NET_BUF * net_buf, char *class_name, char flag, void **result)
{
  DB_OBJLIST *all_trigger = NULL, *tmp_trigger = NULL, *tmp_t;
  int num_trig = 0;
  MOP tmp_obj;
  DB_OBJECT *obj_trigger_target = NULL;
  const char *name_trigger_target = NULL;
  const char *only_name_trigger_target = NULL;
  TR_TRIGGER *trigger = NULL;
  int error = NO_ERROR;
  bool is_pattern_match;

  is_pattern_match = (flag & CCI_CLASS_NAME_PATTERN_MATCH) ? true : false;

  if (class_name == NULL && !is_pattern_match)
    {
      goto end;
    }

  if (db_find_all_triggers (&tmp_trigger) < 0)
    {
      goto end;
    }

  if (class_name == NULL)
    {
      all_trigger = tmp_trigger;
      num_trig = db_list_length ((DB_LIST *) all_trigger);
    }
  else
    {
      char schema_name[DB_MAX_SCHEMA_LENGTH] = { '\0' };
      char *class_name_only = NULL;
      DB_OBJECT *owner = NULL;

      {
	char *dot = NULL;
	int len = 0;

	class_name_only = class_name;
	dot = strchr (class_name, '.');
	if (dot)
	  {
	    len = STATIC_CAST (int, dot - class_name);
	    /* If the length is not correct, the username is invalid, so compare the entire class_name. */
	    if (len > 0 && len < DB_MAX_SCHEMA_LENGTH)
	      {
		memcpy (schema_name, class_name, len);
		schema_name[len] = '\0';

		/* If the user does not exist, compare the entire class_name. */
		owner = db_find_user (schema_name);
		if (owner != NULL)
		  {
		    class_name_only = dot + 1;
		  }
	      }
	  }
      }

      for (tmp_t = tmp_trigger; tmp_t; tmp_t = tmp_t->next)
	{
	  tmp_obj = tmp_t->op;
	  assert (tmp_obj != NULL);

	  trigger = tr_map_trigger (tmp_obj, 1);
	  if (trigger == NULL)
	    {
	      assert (er_errid () != NO_ERROR);
	      error = er_errid ();
	      break;
	    }

	  obj_trigger_target = trigger->class_mop;
	  assert (obj_trigger_target != NULL);

	  name_trigger_target = sm_get_ch_name (obj_trigger_target);
	  if (name_trigger_target == NULL)
	    {
	      assert (er_errid () != NO_ERROR);
	      error = er_errid ();
	      break;
	    }

	  only_name_trigger_target = name_trigger_target;
	  /* If the user does not exist, compare the entire class_name. */
	  if (owner)
	    {
	      only_name_trigger_target = strchr (name_trigger_target, '.');
	      if (only_name_trigger_target)
		{
		  only_name_trigger_target = only_name_trigger_target + 1;
		}
	      else
		{
		  assert (false);
		}

	      /* If the owner is different from the specified owner, skip it. */
	      if (trigger->owner != owner)
		{
		  continue;
		}
	    }

	  if (is_pattern_match)
	    {
	      if (str_like (CONST_CAST (char *, only_name_trigger_target), class_name_only, '\\') == 1)
		{
		  error = ml_ext_add (&all_trigger, tmp_obj, NULL);
		  if (error != NO_ERROR)
		    {
		      break;
		    }
		  num_trig++;
		}
	    }
	  else
	    {
	      if (strcmp (class_name_only, only_name_trigger_target) == 0)
		{
		  error = ml_ext_add (&all_trigger, tmp_obj, NULL);
		  if (error != NO_ERROR)
		    {
		      break;
		    }
		  num_trig++;
		}
	    }
	}

      if (tmp_trigger)
	{
	  ml_ext_free (tmp_trigger);
	}

      if (error != NO_ERROR && all_trigger)
	{
	  ml_ext_free (all_trigger);
	  all_trigger = NULL;
	  num_trig = 0;
	}
    }

end:
  net_buf_cp_int (net_buf, num_trig, NULL);
  schema_trigger_meta (net_buf);

  *result = (void *) all_trigger;
}

static int
sch_class_priv (T_NET_BUF * net_buf, char *class_name, char pat_flag, T_SRV_HANDLE * srv_handle)
{
  T_PRIV_TABLE *priv_table = NULL;
  int num_tuple = 0;
  int priv_table_alloc_num = 0;
  unsigned int class_priv;

  if ((pat_flag & CCI_CLASS_NAME_PATTERN_MATCH) == 0)
    {
      DB_OBJECT *class_obj;

      num_tuple = 0;

      if (class_name)
	{
	  class_obj = db_find_class (class_name);
	  if (class_obj != NULL)
	    {
	      priv_table = (T_PRIV_TABLE *) MALLOC (sizeof (T_PRIV_TABLE) * 8);
	      if (priv_table == NULL)
		{
		  class_obj = NULL;
		  return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
		}
	      if (db_get_class_privilege (class_obj, &class_priv) >= 0)
		{
		  num_tuple = set_priv_table (class_priv, (char *) db_get_class_name (class_obj), priv_table, 0);
		}
	    }
	}
    }
  else
    {
      DB_OBJLIST *obj_list, *obj_tmp;
      char schema_name[DB_MAX_SCHEMA_LENGTH] = { '\0' };
      char *class_name_only = NULL;
      DB_OBJECT *owner = NULL;

      if (class_name)
	{
	  char *dot = NULL;
	  int len = 0;

	  class_name_only = class_name;
	  dot = strchr (class_name, '.');
	  if (dot)
	    {
	      len = STATIC_CAST (int, dot - class_name);
	      /* If the length is not correct, the username is invalid, so compare the entire class_name. */
	      if (len > 0 && len < DB_MAX_SCHEMA_LENGTH)
		{
		  memcpy (schema_name, class_name, len);
		  schema_name[len] = '\0';

		  owner = db_find_user (schema_name);
		  /* If the user does not exist, compare the entire class_name. */
		  if (owner != NULL)
		    {
		      class_name_only = dot + 1;
		    }
		}
	    }
	}

      obj_list = db_get_all_classes ();

      num_tuple = 0;
      for (obj_tmp = obj_list; obj_tmp; obj_tmp = obj_tmp->next)
	{
	  char *p, *q;

	  p = CONST_CAST (char *, db_get_class_name (obj_tmp->op));
	  q = p;
	  /* If the user does not exist, compare the entire class_name. */
	  if (owner && db_is_system_class (obj_tmp->op) == FALSE)
	    {
	      /* p: unique_name, q: class_name */
	      q = strchr (p, '.');
	      if (q)
		{
		  q = q + 1;
		}
	      else
		{
		  assert (false);
		}

	      /* If the owner is different from the specified owner, skip it. */
	      if (db_get_owner (obj_tmp->op) != owner)
		{
		  continue;
		}
	    }
	  if (class_name_only != NULL && str_like (q, class_name_only, '\\') < 1)
	    {
	      continue;
	    }

	  if (num_tuple + 8 > priv_table_alloc_num)
	    {
	      priv_table = (T_PRIV_TABLE *) REALLOC (priv_table, sizeof (T_PRIV_TABLE) * (priv_table_alloc_num + 128));
	      priv_table_alloc_num += 128;
	      if (priv_table == NULL)
		{
		  return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
		}
	    }

	  if (db_get_class_privilege (obj_tmp->op, &class_priv) >= 0)
	    {
	      num_tuple += set_priv_table (class_priv, (char *) db_get_class_name (obj_tmp->op), priv_table, num_tuple);
	    }
	}

      db_objlist_free (obj_list);
    }

  if (num_tuple == 0)
    FREE_MEM (priv_table);

  net_buf_cp_int (net_buf, num_tuple, NULL);
  schema_classpriv_meta (net_buf);

  srv_handle->session = (void *) priv_table;
  srv_handle->sch_tuple_num = num_tuple;
  return 0;
}

static int
sch_attr_priv (T_NET_BUF * net_buf, char *class_name, char *attr_name_pat, char pat_flag, T_SRV_HANDLE * srv_handle)
{
  DB_OBJECT *class_obj;
  int num_tuple = 0;
  T_PRIV_TABLE *priv_table = NULL;
  int priv_table_alloc_num = 0;
  unsigned int class_priv;
  char *attr_name;
  DB_ATTRIBUTE *attributes, *attr;

  class_obj = db_find_class (class_name);
  if (class_obj == NULL)
    {
      goto attr_priv_finale;
    }

  if (db_get_class_privilege (class_obj, &class_priv) < 0)
    {
      goto attr_priv_finale;
    }

  attributes = db_get_attributes (class_obj);
  for (attr = attributes; attr; attr = db_attribute_next (attr))
    {
      attr_name = (char *) db_attribute_name (attr);
      if (pat_flag & CCI_ATTR_NAME_PATTERN_MATCH)
	{
	  if (attr_name_pat != NULL && str_like (attr_name, attr_name_pat, '\\') < 1)
	    {
	      continue;
	    }
	}
      else
	{
	  if (attr_name_pat == NULL || strcmp (attr_name, attr_name_pat) != 0)
	    {
	      continue;
	    }
	}

      if (num_tuple + 8 > priv_table_alloc_num)
	{
	  priv_table_alloc_num += 100;
	  priv_table = (T_PRIV_TABLE *) REALLOC (priv_table, sizeof (T_PRIV_TABLE) * priv_table_alloc_num);
	  if (priv_table == NULL)
	    {
	      class_obj = NULL;
	      return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	    }
	}

      num_tuple += set_priv_table (class_priv, attr_name, priv_table, num_tuple);
    }

attr_priv_finale:

  if (num_tuple == 0)
    {
      FREE_MEM (priv_table);
    }

  net_buf_cp_int (net_buf, num_tuple, NULL);
  schema_attrpriv_meta (net_buf);

  srv_handle->session = (void *) priv_table;
  srv_handle->sch_tuple_num = num_tuple;

  class_obj = NULL;
  return 0;
}

static int
class_type (DB_OBJECT * class_obj)
{
  int error = db_is_system_class (class_obj);

  if (error < 0)
    {
      return ERROR_INFO_SET (error, DBMS_ERROR_INDICATOR);
    }
  if (error > 0)
    {
      return 0;
    }

  error = db_is_vclass (class_obj);
  if (error < 0)
    {
      return ERROR_INFO_SET (error, DBMS_ERROR_INDICATOR);
    }
  if (error > 0)
    {
      return 1;
    }

  return 2;
}

static int
class_attr_info (const char *class_name, DB_ATTRIBUTE * attr, char *attr_pattern, char pat_flag,
		 T_ATTR_TABLE * attr_table)
{
  const char *p;
  int db_type;
  DB_DOMAIN *domain;
  DB_OBJECT *class_obj;
  int set_type = CCI_U_TYPE_UNKNOWN;
  int precision;
  short scale;

  p = db_attribute_name (attr);

  domain = db_attribute_domain (attr);
  db_type = TP_DOMAIN_TYPE (domain);

  attr_table->class_name = class_name;
  attr_table->attr_name = p;

  p = db_attribute_comment (attr);
  attr_table->comment = p;

  if (TP_IS_SET_TYPE (db_type))
    {
      set_type = get_set_domain (domain, &precision, &scale, NULL, NULL);
      attr_table->domain = set_extended_cas_type ((T_CCI_U_TYPE) set_type, (DB_TYPE) db_type);
      precision = 0;
      scale = 0;
    }
  else
    {
      attr_table->domain = set_extended_cas_type (CCI_U_TYPE_UNKNOWN, (DB_TYPE) db_type);
      precision = db_domain_precision (domain);
      scale = (short) db_domain_scale (domain);
    }

  /* The codeset a character column's values are stored and compared in - what a DBLink
   * client needs to decide whether a predicate on this column can be pushed down, and
   * something the DOMAIN column cannot express.  -1 says "not applicable" so the client
   * never has to guess.
   *
   * Reported only for a collation-bearing type.  Other domains do carry a codeset field
   * (BIT/VARBIT hold INTL_CODESET_RAW_BITS, JSON holds INTL_CODESET_UTF8), but it is a
   * fixed property of the type rather than of the column, so the client reconstructs it
   * from the type instead of spending a column on it here. */
  attr_table->codeset = TP_TYPE_HAS_COLLATION (db_type) ? (short) db_domain_codeset (domain) : (short) -1;

  attr_table->scale = scale;
  attr_table->precision = precision;

  if (db_attribute_is_indexed (attr))
    {
      attr_table->indexed = 1;
    }
  else
    {
      attr_table->indexed = 0;
    }

  if (db_attribute_is_non_null (attr))
    {
      attr_table->non_null = 1;
    }
  else
    {
      attr_table->non_null = 0;
    }

  if (db_attribute_is_shared (attr))
    {
      attr_table->shared = 1;
    }
  else
    {
      attr_table->shared = 0;
    }

  if (db_attribute_is_unique (attr) || db_attribute_is_reverse_unique (attr))
    {
      attr_table->unique = 1;
    }
  else
    {
      attr_table->unique = 0;
    }

  attr_table->default_val = db_attribute_default (attr);
  class_obj = db_attribute_class (attr);
  if (class_obj == NULL)
    {
      attr_table->source_class = NULL;
    }
  else
    {
      attr_table->source_class = db_get_class_name (class_obj);
    }

  attr_table->attr_order = db_attribute_order (attr) + 1;

  attr_table->set_domain = set_type;

  if (db_attribute_is_primary_key (attr))
    {
      attr_table->is_key = 1;
    }
  else
    {
      attr_table->is_key = 0;
    }

  return 1;
}

static int
set_priv_table (unsigned int class_priv, char *name, T_PRIV_TABLE * priv_table, int index)
{
  int grant_opt, priv_type;
  int num_tuple;
  int i;

  grant_opt = class_priv >> 8;

  num_tuple = 0;
  priv_type = 1;
  for (i = 0; i < 7; i++)
    {
      if (class_priv & priv_type)
	{
	  priv_table[index].class_name = name;
	  priv_table[index].priv = priv_type;

	  if (grant_opt & priv_type)
	    {
	      priv_table[index].grant = 1;
	    }
	  else
	    {
	      priv_table[index].grant = 0;
	    }

	  num_tuple++;
	  index++;
	}
      priv_type <<= 1;
    }

  return num_tuple;
}

static int
sch_query_execute (T_SRV_HANDLE * srv_handle, char *sql_stmt, T_NET_BUF * net_buf)
{
  DB_SESSION *session = NULL;
  int stmt_id, num_result, stmt_type;
  DB_QUERY_RESULT *result = NULL;
  T_QUERY_RESULT *q_result = NULL;
  int err_code;

  lang_set_parser_use_client_charset (false);

  session = db_open_buffer (sql_stmt);
  if (!session)
    {
      lang_set_parser_use_client_charset (true);
      return ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
    }

  stmt_id = db_compile_statement (session);
  if (stmt_id < 0)
    {
      err_code = ERROR_INFO_SET (stmt_id, DBMS_ERROR_INDICATOR);
      db_close_session (session);
      return err_code;
    }

  stmt_type = db_get_statement_type (session, stmt_id);
  lang_set_parser_use_client_charset (false);
  num_result = db_execute_statement (session, stmt_id, &result);
  lang_set_parser_use_client_charset (true);


  update_query_execution_count (as_info, stmt_type);


  if (num_result < 0)
    {
      err_code = ERROR_INFO_SET (stmt_id, DBMS_ERROR_INDICATOR);
      db_close_session (session);
      return err_code;
    }

  /* success; peek the values in tuples */
  (void) db_query_set_copy_tplvalue (result, 0 /* peek */ );

  q_result = (T_QUERY_RESULT *) malloc (sizeof (T_QUERY_RESULT));
  if (q_result == NULL)
    {
      db_query_end (result);
      db_close_session (session);
      return ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
    }
  hm_qresult_clear (q_result);
  q_result->stmt_type = stmt_type;
  q_result->stmt_id = stmt_id;
  q_result->tuple_count = num_result;
  q_result->result = (void *) result;
  q_result->col_updatable = FALSE;
  q_result->include_oid = FALSE;
  q_result->col_update_info = NULL;

  srv_handle->max_col_size = -1;
  srv_handle->session = (void *) session;
  srv_handle->q_result = q_result;
  srv_handle->cur_result = (void *) srv_handle->q_result;
  srv_handle->num_q_result = 1;
  srv_handle->has_result_set = true;
  srv_handle->cur_result_index = 1;
  srv_handle->sql_stmt = NULL;

  return num_result;
}

static int
sch_direct_super_class (T_NET_BUF * net_buf, char *class_name, int pattern_flag, T_SRV_HANDLE * srv_handle)
{
  int num_result = 0;
  char sql_stmt[QUERY_BUFFER_MAX], *sql_p = sql_stmt;
  int avail_size = sizeof (sql_stmt) - 1;
  char schema_name[DB_MAX_SCHEMA_LENGTH] = { '\0' };
  char *class_name_only = NULL;

  ut_tolower (class_name);

  if (class_name)
    {
      char *dot = NULL;
      int len = 0;

      class_name_only = class_name;
      dot = strchr (class_name, '.');
      if (dot)
	{
	  len = STATIC_CAST (int, dot - class_name);
	  /* If the length is not correct, the username is invalid, so compare the entire class_name. */
	  if (len > 0 && len < DB_MAX_SCHEMA_LENGTH)
	    {
	      memcpy (schema_name, class_name, len);
	      schema_name[len] = '\0';
	      class_name_only = dot + 1;
	    }
	}
    }

  // *INDENT-OFF*
  STRING_APPEND (sql_p, avail_size,
	"SELECT "
	  CLASS_UNIQUE_NAME_EXPR (
	      "SELECT b.is_system_class FROM db_class b "
	      "WHERE b.class_name = a.class_name AND b.owner_name = a.owner_name",
	      "a.owner_name", "a.class_name")
	  " AS unique_name, "
	  CLASS_UNIQUE_NAME_EXPR (
	      "SELECT b.is_system_class FROM db_class b "
	      "WHERE b.class_name = a.super_class_name AND b.owner_name = a.super_owner_name",
	      "a.super_owner_name", "a.super_class_name")
	  " AS super_unique_name "
	"FROM "
	  "db_direct_super_class a "
	"WHERE 1 = 1 ");
  // *INDENT-ON*

  if (pattern_flag & CCI_CLASS_NAME_PATTERN_MATCH)
    {
      if (class_name_only)
	{
	  STRING_APPEND (sql_p, avail_size, "AND a.class_name LIKE '%s' ESCAPE '%s' ", class_name_only,
			 get_backslash_escape_string ());
	}
    }
  else
    {
      if (class_name_only == NULL)
	{
	  class_name_only = CONST_CAST (char *, "");
	}
      STRING_APPEND (sql_p, avail_size, "AND a.class_name = '%s' ", class_name_only);
    }

  if (*schema_name)
    {
      STRING_APPEND (sql_p, avail_size, "AND a.owner_name = UPPER ('%s') ", schema_name);
    }

  num_result = sch_query_execute (srv_handle, sql_stmt, net_buf);
  if (num_result < 0)
    {
      return num_result;
    }

  net_buf_cp_int (net_buf, num_result, NULL);
  schema_directsuper_meta (net_buf);

  return 0;
}

static int
sch_primary_key (T_NET_BUF * net_buf, char *class_name, T_SRV_HANDLE * srv_handle)
{
  char sql_stmt[QUERY_BUFFER_MAX], *sql_p = sql_stmt;
  int avail_size = sizeof (sql_stmt) - 1;
  int num_result;
  DB_OBJECT *class_object;
  char schema_name[DB_MAX_SCHEMA_LENGTH] = { '\0' };
  char *class_name_only = NULL;

  ut_tolower (class_name);

  if (class_name)
    {
      char *dot = NULL;
      int len = 0;

      class_name_only = class_name;
      dot = strchr (class_name, '.');
      if (dot)
	{
	  len = STATIC_CAST (int, dot - class_name);
	  /* If the length is not correct, the username is invalid, so compare the entire class_name. */
	  if (len > 0 && len < DB_MAX_SCHEMA_LENGTH)
	    {
	      memcpy (schema_name, class_name, len);
	      schema_name[len] = '\0';
	      class_name_only = dot + 1;
	    }
	}
    }

  /* is it existing class? */
  class_object = db_find_class (class_name);
  if (class_object == NULL)
    {
      net_buf_cp_int (net_buf, 0, NULL);
      schema_primarykey_meta (net_buf);
      return 0;
    }

  // *INDENT-OFF*
  STRING_APPEND (sql_p, avail_size,
	"SELECT "
	  CLASS_UNIQUE_NAME_EXPR (
	      "SELECT c.is_system_class FROM db_class c "
	      "WHERE c.class_name = a.class_name AND c.owner_name = a.owner_name",
	      "a.owner_name", "a.class_name")
	  " AS unique_name, "
	  "b.key_attr_name, "
	  "b.key_order + 1, "
	  "a.index_name "
	"FROM "
	  "db_index a, "
	  "db_index_key b "
	"WHERE "
	  "a.index_name = b.index_name "
	  "AND a.class_name = b.class_name "
	  "AND a.owner_name = b.owner_name "
	  "AND a.is_primary_key = 'YES' "
	  "AND a.class_name = '%s' ",
	class_name_only);
  // *INDENT-ON*

  if (*schema_name)
    {
      STRING_APPEND (sql_p, avail_size, "AND a.owner_name = UPPER ('%s') ", schema_name);
    }

  STRING_APPEND (sql_p, avail_size, "ORDER BY b.key_attr_name ");

  if ((num_result = sch_query_execute (srv_handle, sql_stmt, net_buf)) < 0)
    {
      return num_result;
    }

  net_buf_cp_int (net_buf, num_result, NULL);
  schema_primarykey_meta (net_buf);

  return 0;
}

static int
sch_schemas (T_NET_BUF * net_buf, char *schema_name, char pattern_flag, T_SRV_HANDLE * srv_handle)
{
  char sql_stmt[QUERY_BUFFER_MAX], *sql_p = sql_stmt;
  int avail_size = sizeof (sql_stmt) - 1;
  int num_result;

  /* db_user shows a user outside DBA only itself and its groups; db_auth adds the owners of what they were granted. */
  STRING_APPEND (sql_p, avail_size,
		 "SELECT name FROM (SELECT name FROM db_user UNION SELECT owner_name FROM db_auth "
		 "WHERE grantee_name IN (SELECT name FROM db_user)) s WHERE 1 = 1 ");

  if (pattern_flag & CCI_CLASS_NAME_PATTERN_MATCH)
    {
      if (schema_name)
	{
	  STRING_APPEND (sql_p, avail_size, "AND name LIKE UPPER ('%s') ESCAPE '%s' ", schema_name,
			 get_backslash_escape_string ());
	}
    }
  else
    {
      if (schema_name == NULL)
	{
	  schema_name = CONST_CAST (char *, "");
	}
      STRING_APPEND (sql_p, avail_size, "AND name = UPPER ('%s') ", schema_name);
    }

  STRING_APPEND (sql_p, avail_size, "ORDER BY name");

  num_result = sch_query_execute (srv_handle, sql_stmt, net_buf);
  if (num_result < 0)
    {
      return num_result;
    }

  net_buf_cp_int (net_buf, num_result, NULL);
  schema_schemas_meta (net_buf);

  return 0;
}

static int
sch_current_schema (T_NET_BUF * net_buf, T_SRV_HANDLE * srv_handle)
{
  char sql_stmt[] = "SELECT CURRENT_USER";
  int num_result;

  num_result = sch_query_execute (srv_handle, sql_stmt, net_buf);
  if (num_result < 0)
    {
      return num_result;
    }

  net_buf_cp_int (net_buf, num_result, NULL);
  schema_schemas_meta (net_buf);

  return 0;
}

static void
sch_append_name_condition (char **sql_p, int *avail_size, const char *column, const char *name, bool is_pattern,
			   bool to_upper)
{
  if (name == NULL)
    {
      return;
    }

  if (is_pattern && to_upper)
    {
      STRING_APPEND (*sql_p, *avail_size, "AND %s LIKE UPPER ('%s') ESCAPE '%s' ", column, name,
		     get_backslash_escape_string ());
    }
  else if (is_pattern)
    {
      STRING_APPEND (*sql_p, *avail_size, "AND %s LIKE '%s' ESCAPE '%s' ", column, name,
		     get_backslash_escape_string ());
    }
  else if (to_upper)
    {
      STRING_APPEND (*sql_p, *avail_size, "AND %s = UPPER ('%s') ", column, name);
    }
  else
    {
      STRING_APPEND (*sql_p, *avail_size, "AND %s = '%s' ", column, name);
    }
}

static int
sch_procedures (T_NET_BUF * net_buf, char *schema_name, char *sp_name, char pattern_flag, bool is_function,
		T_SRV_HANDLE * srv_handle)
{
  char sql_stmt[QUERY_BUFFER_MAX], *sql_p = sql_stmt;
  int avail_size = sizeof (sql_stmt) - 1;
  int num_result;

  ut_tolower (sp_name);

  STRING_APPEND (sql_p, avail_size,
		 "SELECT routine_schema, routine_name, routine_comment, specific_name "
		 "FROM information_schema.routines WHERE routine_type = '%s' ", is_function ? "FUNCTION" : "PROCEDURE");
  sch_append_name_condition (&sql_p, &avail_size, "routine_schema", schema_name,
			     pattern_flag & CCI_CLASS_NAME_PATTERN_MATCH, true);
  sch_append_name_condition (&sql_p, &avail_size, "routine_name", sp_name, pattern_flag & CCI_ATTR_NAME_PATTERN_MATCH,
			     false);
  STRING_APPEND (sql_p, avail_size, "ORDER BY routine_schema, routine_name, specific_name");

  num_result = sch_query_execute (srv_handle, sql_stmt, net_buf);
  if (num_result < 0)
    {
      return num_result;
    }

  net_buf_cp_int (net_buf, num_result, NULL);
  schema_procedures_meta (net_buf);

  return 0;
}

static int
sch_procedure_columns (T_NET_BUF * net_buf, char *schema_name, char *sp_name, char *param_name, char pattern_flag,
		       bool is_function, T_SRV_HANDLE * srv_handle)
{
  char sql_stmt[QUERY_BUFFER_MAX], *sql_p = sql_stmt;
  int avail_size = sizeof (sql_stmt) - 1;
  int num_result;

  ut_tolower (sp_name);
  ut_tolower (param_name);

  STRING_APPEND (sql_p, avail_size,
		 "SELECT r.routine_schema, r.routine_name, p.ordinal_position, p.parameter_name, p.parameter_mode, "
		 "p.data_type, p.parameter_default, p.parameter_comment, p.specific_name "
		 "FROM information_schema.parameters p JOIN information_schema.routines r "
		 "ON r.specific_schema = p.specific_schema AND r.specific_name = p.specific_name "
		 "WHERE r.routine_type = '%s' ", is_function ? "FUNCTION" : "PROCEDURE");
  sch_append_name_condition (&sql_p, &avail_size, "r.routine_schema", schema_name,
			     pattern_flag & CCI_CLASS_NAME_PATTERN_MATCH, true);
  sch_append_name_condition (&sql_p, &avail_size, "r.routine_name", sp_name,
			     pattern_flag & CCI_ATTR_NAME_PATTERN_MATCH, false);
  sch_append_name_condition (&sql_p, &avail_size, "LOWER (p.parameter_name)", param_name,
			     pattern_flag & CCI_PARAM_NAME_PATTERN_MATCH, false);

  if (is_function)
    {
      STRING_APPEND (sql_p, avail_size,
		     "UNION ALL SELECT routine_schema, routine_name, 0, NULL, 'RETURN', data_type, NULL, NULL, "
		     "specific_name FROM information_schema.routines WHERE routine_type = 'FUNCTION' ");
      sch_append_name_condition (&sql_p, &avail_size, "routine_schema", schema_name,
				 pattern_flag & CCI_CLASS_NAME_PATTERN_MATCH, true);
      sch_append_name_condition (&sql_p, &avail_size, "routine_name", sp_name,
				 pattern_flag & CCI_ATTR_NAME_PATTERN_MATCH, false);
    }

  STRING_APPEND (sql_p, avail_size, "ORDER BY 1, 2, 9, 3");

  num_result = sch_query_execute (srv_handle, sql_stmt, net_buf);
  if (num_result < 0)
    {
      return num_result;
    }

  net_buf_cp_int (net_buf, num_result, NULL);
  schema_procedure_columns_meta (net_buf);

  return 0;
}

static void
add_fk_info_before (T_FK_INFO_RESULT * pivot, T_FK_INFO_RESULT * pnew)
{
  assert (pivot != NULL && pnew != NULL);
  pnew->prev = pivot->prev;
  if (pnew->prev != NULL)
    {
      pnew->prev->next = pnew;
    }
  pivot->prev = pnew;
  pnew->next = pivot;
}

static void
add_fk_info_after (T_FK_INFO_RESULT * pivot, T_FK_INFO_RESULT * pnew)
{
  assert (pivot != NULL && pnew != NULL);
  pnew->next = pivot->next;
  if (pnew->next != NULL)
    {
      pnew->next->prev = pnew;
    }
  pivot->next = pnew;
  pnew->prev = pivot;
}

static T_FK_INFO_RESULT *
add_fk_info_result (T_FK_INFO_RESULT * fk_res, const char *pktable_name, const char *pkcolumn_name,
		    const char *fktable_name, const char *fkcolumn_name, short key_seq,
		    SM_FOREIGN_KEY_ACTION update_action, SM_FOREIGN_KEY_ACTION delete_action, const char *fk_name,
		    const char *pk_name, int sort_by)
{
  T_FK_INFO_RESULT *new_res, *t, *last;
  int cmp;

  assert (pktable_name != NULL && fktable_name != NULL);
  new_res = (T_FK_INFO_RESULT *) MALLOC (sizeof (T_FK_INFO_RESULT));
  if (new_res == NULL)
    {
      release_all_fk_info_results (fk_res);
      return NULL;
    }

  new_res->next = NULL;
  new_res->prev = NULL;

  new_res->pktable_name = pktable_name ? strdup (pktable_name) : NULL;
  new_res->pkcolumn_name = pkcolumn_name ? strdup (pkcolumn_name) : NULL;
  new_res->fktable_name = fktable_name ? strdup (fktable_name) : NULL;
  new_res->fkcolumn_name = fkcolumn_name ? strdup (fkcolumn_name) : NULL;
  new_res->key_seq = key_seq;
  new_res->update_action = update_action;
  new_res->delete_action = delete_action;
  new_res->fk_name = fk_name ? strdup (fk_name) : NULL;
  new_res->pk_name = pk_name ? strdup (pk_name) : NULL;

  if (fk_res == NULL)
    {
      return new_res;
    }

  /* insert new result into ordered list */
  t = last = fk_res;
  while (t != NULL)
    {
      if (sort_by == FK_INFO_SORT_BY_PKTABLE_NAME)
	{
	  cmp = intl_identifier_casecmp (t->pktable_name, new_res->pktable_name);
	}
      else
	{
	  cmp = intl_identifier_casecmp (t->fktable_name, new_res->fktable_name);
	}
      if (cmp > 0 || (cmp == 0 && t->key_seq > new_res->key_seq))
	{
	  add_fk_info_before (t, new_res);
	  if (t == fk_res)
	    {
	      fk_res = new_res;
	    }
	  break;
	}

      last = t;
      t = t->next;
    }
  if (t == NULL)
    {
      add_fk_info_after (last, new_res);
    }

  return fk_res;
}

static int
sch_imported_keys (T_NET_BUF * net_buf, char *fktable_name, void **result)
{
  DB_OBJECT *pktable_obj, *fktable_obj;
  DB_ATTRIBUTE **fk_attr = NULL, **pk_attr = NULL;
  DB_CONSTRAINT *fk_const = NULL, *pk = NULL;
  DB_CONSTRAINT *pktable_cons = NULL;
  DB_CONSTRAINT_TYPE type;
  SM_FOREIGN_KEY_INFO *fk_info;
  T_FK_INFO_RESULT *fk_res = NULL;
  const char *pktable_name, *pk_name;
  int num_fk_info = 0, error = NO_ERROR, i;

  assert (result != NULL);
  *result = (void *) NULL;

  if (fktable_name == NULL)
    {
      return ERROR_INFO_SET (CAS_ER_ARGS, CAS_ERROR_INDICATOR);
    }

  fktable_obj = db_find_class (fktable_name);
  if (fktable_obj == NULL)
    {
      /* The followings are possible situations.  - A table matching fktable_name does not exist.  - User has no
       * authorization on the table.  - Other error we do not expect. In these cases, we will send an empty result. And
       * this rule is also applied to CCI_SCH_EXPORTED_KEYS and CCI_SCH_CROSS_REFERENCE. */
      goto send_response;
    }

  for (fk_const = db_get_constraints (fktable_obj); fk_const != NULL; fk_const = db_constraint_next (fk_const))
    {
      type = db_constraint_type (fk_const);
      if (type != DB_CONSTRAINT_FOREIGN_KEY)
	{
	  continue;
	}

      fk_info = fk_const->fk_info;

      /* Find referenced table to get table name and columns. */
      pktable_obj = db_get_foreign_key_ref_class (fk_const);
      if (pktable_obj == NULL)
	{
	  error = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
	  goto exit_on_error;
	}

      pktable_name = db_get_class_name (pktable_obj);
      if (pktable_name == NULL)
	{
	  error = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
	  goto exit_on_error;
	}

      /* Judge by the return value, not by the global error state. db_get_constraints () leaves
       * ER_OBJ_NO_COMPONENTS as a warning for a class with no constraint, and a warning left by
       * an earlier request on this connection must not be reported as the error of this one. */
      pktable_cons = db_get_constraints (pktable_obj);
      if (pktable_cons == NULL)
	{
	  error = db_error_code ();
	  if (error != NO_ERROR && error != ER_OBJ_NO_COMPONENTS)
	    {
	      error = ERROR_INFO_SET (error, DBMS_ERROR_INDICATOR);
	      goto exit_on_error;
	    }
	  error = NO_ERROR;
	}

      pk = db_constraint_find_primary_key (pktable_cons);
      if (pk == NULL)
	{
	  error =
	    ERROR_INFO_SET_WITH_MSG (ER_FK_REF_CLASS_HAS_NOT_PK, DBMS_ERROR_INDICATOR,
				     "Referenced class has no primary key.");
	  goto exit_on_error;
	}

      pk_name = db_constraint_name (pk);

      pk_attr = db_constraint_attributes (pk);
      if (pk_attr == NULL)
	{
	  error =
	    ERROR_INFO_SET_WITH_MSG (ER_SM_INVALID_CONSTRAINT, DBMS_ERROR_INDICATOR, "Primary key has no attribute.");
	  goto exit_on_error;
	}

      fk_attr = db_constraint_attributes (fk_const);
      if (fk_attr == NULL)
	{
	  error =
	    ERROR_INFO_SET_WITH_MSG (ER_SM_INVALID_CONSTRAINT, DBMS_ERROR_INDICATOR, "Foreign key has no attribute.");
	  goto exit_on_error;
	}

      for (i = 0; pk_attr[i] != NULL && fk_attr[i] != NULL; i++)
	{
	  fk_res =
	    add_fk_info_result (fk_res, pktable_name, db_attribute_name (pk_attr[i]), fktable_name,
				db_attribute_name (fk_attr[i]), (short) i + 1, fk_info->update_action,
				fk_info->delete_action, fk_info->name, pk_name, FK_INFO_SORT_BY_PKTABLE_NAME);
	  if (fk_res == NULL)
	    {
	      error = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	      goto exit_on_error;
	    }

	  num_fk_info++;
	}

      /* pk_attr and fk_attr is null-terminated array. So, they should be null at this time. If one of them is not
       * null, it means that they have different number of attributes. */
      assert (pk_attr[i] == NULL && fk_attr[i] == NULL);
      if (pk_attr[i] != NULL || fk_attr[i] != NULL)
	{
	  error =
	    ERROR_INFO_SET_WITH_MSG (ER_FK_NOT_MATCH_KEY_COUNT, DBMS_ERROR_INDICATOR,
				     "The number of keys of the foreign " "key is different from that of the "
				     "primary key.");
	  goto exit_on_error;
	}
    }

  *result = (void *) fk_res;

send_response:
  net_buf_cp_int (net_buf, num_fk_info, NULL);
  schema_fk_info_meta (net_buf);

  return NO_ERROR;

exit_on_error:
  if (fk_res != NULL)
    {
      release_all_fk_info_results (fk_res);
    }
  return error;
}

static int
sch_exported_keys_or_cross_reference (T_NET_BUF * net_buf, bool find_cross_ref, char *pktable_name, char *fktable_name,
				      void **result)
{
  DB_OBJECT *pktable_obj, *fktable_obj = NULL;
  DB_ATTRIBUTE **pk_attr = NULL, **fk_attr;
  DB_CONSTRAINT *fk_const = NULL, *pk = NULL;
  SM_FOREIGN_KEY_INFO *fk_info;
  T_FK_INFO_RESULT *fk_res = NULL;
  const char *pk_name;
  int num_fk_info = 0, error = NO_ERROR, i;

  assert (result != NULL);
  *result = (void *) NULL;

  if (pktable_name == NULL)
    {
      return ERROR_INFO_SET (CAS_ER_ARGS, CAS_ERROR_INDICATOR);
    }

  pktable_obj = db_find_class (pktable_name);
  if (pktable_obj == NULL)
    {
      goto send_response;
    }

  if (find_cross_ref)
    {
      /* If find_cross_ref is true, we will try to find cross reference between primary table and foreign table.
       * Otherwise, we will find all foreign keys referring primary key of given table. */
      if (fktable_name == NULL)
	{
	  return ERROR_INFO_SET (CAS_ER_ARGS, CAS_ERROR_INDICATOR);
	}

      fktable_obj = db_find_class (fktable_name);
      if (fktable_obj == NULL)
	{
	  goto send_response;
	}
    }

  /* If there is no primary key, we will send an empty result. */
  pk = db_constraint_find_primary_key (db_get_constraints (pktable_obj));
  if (pk == NULL)
    {
      goto send_response;
    }

  pk_name = db_constraint_name (pk);

  pk_attr = db_constraint_attributes (pk);
  if (pk_attr == NULL)
    {
      return ERROR_INFO_SET_WITH_MSG (ER_SM_INVALID_CONSTRAINT, DBMS_ERROR_INDICATOR, "Primary key has no attribute.");
    }

  for (fk_info = pk->fk_info; fk_info != NULL; fk_info = fk_info->next)
    {
      if (find_cross_ref)
	{
	  if (WS_ISVID (fktable_obj) || OID_EQ (WS_REAL_OID (fktable_obj), &(fk_info->self_oid)) == false)
	    {
	      continue;
	    }
	}
      else
	{
	  fktable_obj = ws_mop (&(fk_info->self_oid), NULL);
	  if (fktable_obj == NULL)
	    {
	      error = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
	      goto exit_on_error;
	    }

	  fktable_name = (char *) db_get_class_name (fktable_obj);
	  if (fktable_name == NULL)
	    {
	      error = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
	      goto exit_on_error;
	    }
	}

      /* Traverse all constraints in foreign table to find a foreign key referring the primary key. If there is no one,
       * return an error. */
      fk_attr = NULL;
      for (fk_const = db_get_constraints (fktable_obj); fk_const != NULL; fk_const = db_constraint_next (fk_const))
	{
	  if ((int) db_constraint_type (fk_const) == (int) SM_CONSTRAINT_FOREIGN_KEY
	      && BTID_IS_EQUAL (&(fk_const->fk_info->ref_class_pk_btid), &(pk->index_btid)))
	    {
	      fk_attr = db_constraint_attributes (fk_const);
	      if (fk_attr == NULL)
		{
		  error =
		    ERROR_INFO_SET_WITH_MSG (ER_SM_INVALID_CONSTRAINT, DBMS_ERROR_INDICATOR,
					     "Foreign key has no attribute.");
		  goto exit_on_error;
		}
	      break;
	    }
	}
      if (fk_attr == NULL)
	{
	  error =
	    ERROR_INFO_SET_WITH_MSG (ER_SM_INVALID_CONSTRAINT, DBMS_ERROR_INDICATOR,
				     "Primary key has foreign key information, " "but there is no one referring it.");
	  goto exit_on_error;
	}

      for (i = 0; pk_attr[i] != NULL && fk_attr[i] != NULL; i++)
	{
	  fk_res =
	    add_fk_info_result (fk_res, pktable_name, db_attribute_name (pk_attr[i]), fktable_name,
				db_attribute_name (fk_attr[i]), (short) i + 1, fk_info->update_action,
				fk_info->delete_action, fk_info->name, pk_name, FK_INFO_SORT_BY_FKTABLE_NAME);
	  if (fk_res == NULL)
	    {
	      error = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	      goto exit_on_error;
	    }

	  num_fk_info++;
	}

      /* pk_attr and fk_attr is null-terminated array. So, they should be null at this time. If one of them is not
       * null, it means that they have different number of attributes. */
      assert (pk_attr[i] == NULL && fk_attr[i] == NULL);
      if (pk_attr[i] != NULL || fk_attr[i] != NULL)
	{
	  error =
	    ERROR_INFO_SET_WITH_MSG (ER_FK_NOT_MATCH_KEY_COUNT, DBMS_ERROR_INDICATOR,
				     "The number of keys of the foreign " "key is different from that of the "
				     "primary key.");
	  goto exit_on_error;
	}
    }

  *result = (void *) fk_res;

send_response:
  net_buf_cp_int (net_buf, num_fk_info, NULL);
  schema_fk_info_meta (net_buf);

  return NO_ERROR;

exit_on_error:
  if (fk_res != NULL)
    {
      release_all_fk_info_results (fk_res);
    }
  return error;
}

static short
constraint_dbtype_to_castype (int db_const_type)
{
  if (db_const_type == DB_CONSTRAINT_UNIQUE)
    {
      return CCI_CONSTRAINT_TYPE_UNIQUE;
    }

  if (db_const_type == DB_CONSTRAINT_REVERSE_UNIQUE)
    {
      return CCI_CONSTRAINT_TYPE_UNIQUE;
    }

  return CCI_CONSTRAINT_TYPE_INDEX;
}

/*
 * get_num_markers_from_parser () - number of input markers ('?', '?:n') the parser found
 *   return: host variable count of the parsed buffer, 0 if none was parsed
 *   session(in): a session from db_open_buffer () before it is compiled, or one the statement cache kept
 *
 * NOTE: compiling an EXECUTE statement replaces parser->host_var_count with the host variables of the
 *       statement it runs, so a new session is read before db_compile_statement (). A kept session holds
 *       one SELECT or DML statement (stmt_cache::store::make_record ()), whose compilation leaves it as parsed.
 *       The lexer takes the count, so a '?' or a quote in a string, a quoted identifier or a PL/CSQL body
 *       is not miscounted.
 */
static int
get_num_markers_from_parser (DB_SESSION * session)
{
  if (session == NULL || session->parser == NULL || session->statements == NULL)
    {
      return 0;
    }

  return session->parser->host_var_count;
}

static T_PREPARE_CALL_INFO *
make_prepare_call_info (int num_args, int is_first_out)
{
  T_PREPARE_CALL_INFO *call_info;
  DB_VALUE *ret_val = NULL;
  DB_VALUE **arg_val = NULL;
  char *param_mode = NULL;
  int i;

  call_info = (T_PREPARE_CALL_INFO *) MALLOC (sizeof (T_PREPARE_CALL_INFO));
  if (call_info == NULL)
    {
      return NULL;
    }

  memset (call_info, 0, sizeof (T_PREPARE_CALL_INFO));

  ret_val = (DB_VALUE *) MALLOC (sizeof (DB_VALUE));
  if (ret_val == NULL)
    {
      goto exit_on_error;
    }
  db_make_null (ret_val);

  if (num_args > 0)
    {
      arg_val = (DB_VALUE **) MALLOC (sizeof (DB_VALUE *) * (num_args + 1));
      if (arg_val == NULL)
	{
	  goto exit_on_error;
	}
      memset (arg_val, 0, sizeof (DB_VALUE *) * (num_args + 1));

      param_mode = (char *) MALLOC (sizeof (char) * num_args);
      if (param_mode == NULL)
	{
	  goto exit_on_error;
	}

      for (i = 0; i < num_args; i++)
	{
	  arg_val[i] = (DB_VALUE *) MALLOC (sizeof (DB_VALUE));
	  if (arg_val[i] == NULL)
	    {
	      goto exit_on_error;
	    }
	  db_make_null (arg_val[i]);
	  param_mode[i] = CCI_PARAM_MODE_UNKNOWN;
	}
    }

  call_info->dbval_ret = ret_val;
  call_info->dbval_args = arg_val;
  call_info->num_args = num_args;
  call_info->param_mode = param_mode;
  call_info->is_first_out = is_first_out;

  return call_info;

exit_on_error:
  FREE_MEM (call_info);
  FREE_MEM (ret_val);
  FREE_MEM (param_mode);
  if (arg_val != NULL)
    {
      for (i = 0; i < num_args; i++)
	{
	  FREE_MEM (arg_val[i]);
	}
      FREE_MEM (arg_val);
    }
  return NULL;
}

static int
fetch_call (T_SRV_HANDLE * srv_handle, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  T_OBJECT tuple_obj;
  DB_VALUE **out_vals, null_val, *val_ptr;
  int i;
  T_PREPARE_CALL_INFO *call_info = srv_handle->prepare_call_info;
  T_BROKER_VERSION client_version = req_info->client_version;

  if (call_info == NULL)
    {
      int err_code;
      err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);

      cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false, "fetch_call %s%d prepare_call_info is null",
		     "error:", err_info.err_number);

      NET_BUF_ERR_SET (net_buf);
      return err_code;
    }

  net_buf_cp_int (net_buf, 1, NULL);	/* tuple count */
  net_buf_cp_int (net_buf, 1, NULL);	/* cursor position */
  memset (&tuple_obj, 0, sizeof (T_OBJECT));
  net_buf_cp_object (net_buf, &tuple_obj);

  val_ptr = (DB_VALUE *) call_info->dbval_ret;
  dbval_to_net_buf (val_ptr, net_buf, 0, srv_handle->max_col_size, 1);

  out_vals = (DB_VALUE **) call_info->dbval_args;
  db_make_null (&null_val);

  for (i = 0; i < call_info->num_args; i++)
    {
      val_ptr = &null_val;
      if (call_info->param_mode[i] & CCI_PARAM_MODE_OUT)
	{
	  val_ptr = out_vals[i];
	}

      dbval_to_net_buf (val_ptr, net_buf, 0, srv_handle->max_col_size, 1);
    }

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V5))
    {
      net_buf_cp_byte (net_buf, 1);	/* fetch_end_flag */
    }

  /* the return value and the out arguments are in net_buf now and fetch_end_flag says nothing is left,
   * so the auto-commit ux_execute_call () had to skip can be done here.  a cursor is the exception: it
   * is a server side query that a commit would close, and the client reads it through its own handle.
   * is_from_current_transaction keeps a late fetch from committing a transaction this call never ran in
   * (see check_auto_commit_after_getting_result ()). */
  if (srv_handle->auto_commit_mode == TRUE && srv_handle->is_from_current_transaction
      && !call_returns_cursor (call_info))
    {
      ux_stream_result_set_commit (req_info);
    }

  return 0;
}

static int
create_srv_handle_with_query_result (T_QUERY_RESULT * src_q_result, DB_QUERY_TYPE * column_info,
				     unsigned int query_seq_num)
{
  int srv_h_id;
  int err_code = 0;
  T_SRV_HANDLE *srv_handle = NULL;
  T_QUERY_RESULT *q_result = NULL;

  srv_h_id = hm_new_srv_handle (&srv_handle, query_seq_num);
  if (srv_h_id < 0)
    {
      err_code = srv_h_id;
      goto error;
    }
  srv_handle->schema_type = -1;

  q_result = (T_QUERY_RESULT *) malloc (sizeof (T_QUERY_RESULT));
  if (q_result == NULL)
    {
      err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
      goto error;
    }
  hm_qresult_clear (q_result);
  srv_handle->q_result = q_result;

  q_result->result = src_q_result->result;
  q_result->tuple_count = db_query_tuple_count ((DB_QUERY_RESULT *) src_q_result->result);
  q_result->stmt_type = src_q_result->stmt_type;
  q_result->col_updatable = FALSE;
  q_result->include_oid = FALSE;
  q_result->num_column = src_q_result->num_column;
  q_result->column_info = column_info;
  q_result->is_holdable = src_q_result->is_holdable;

  srv_handle->cur_result = (void *) srv_handle->q_result;
  srv_handle->cur_result_index = 1;
  srv_handle->num_q_result = 1;
  srv_handle->has_result_set = true;
  srv_handle->max_row = q_result->tuple_count;

  return srv_h_id;

error:
  if (srv_handle)
    {
      hm_srv_handle_free (srv_h_id);
    }
  return err_code;
}

int
ux_create_srv_handle_with_method_query_result (DB_QUERY_RESULT * result, int stmt_type, int num_column,
					       DB_QUERY_TYPE * column_info, bool is_holdable)
{
  int srv_h_id = -1;
  int err_code = NO_ERROR;
  T_SRV_HANDLE *srv_handle = NULL;
  T_QUERY_RESULT *q_result = NULL;

  srv_h_id = hm_new_srv_handle (&srv_handle, -1);
  if (srv_h_id < 0)
    {
      err_code = srv_h_id;
      goto error;
    }
  srv_handle->schema_type = -1;

  q_result = (T_QUERY_RESULT *) malloc (sizeof (T_QUERY_RESULT));
  if (q_result == NULL)
    {
      err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
      goto error;
    }
  hm_qresult_clear (q_result);
  srv_handle->q_result = q_result;

  q_result->result = result;
  q_result->tuple_count = db_query_tuple_count ((DB_QUERY_RESULT *) result);
  q_result->stmt_type = stmt_type;
  q_result->col_updatable = FALSE;
  q_result->include_oid = FALSE;
  q_result->num_column = num_column;
  q_result->column_info = column_info;
  q_result->is_holdable = is_holdable;

  srv_handle->cur_result = (void *) srv_handle->q_result;
  srv_handle->cur_result_index = 1;
  srv_handle->num_q_result = 1;
  srv_handle->has_result_set = true;
  srv_handle->max_row = q_result->tuple_count;

  if (is_holdable)
    {
      /* Keep symmetric with hm_qresult_end (), which decrements num_holdable_results when it frees
       * a holdable result. Without this increment the counter underflows on teardown. */
      as_info->num_holdable_results++;
    }

  return srv_h_id;

error:
  if (srv_handle)
    {
      hm_srv_handle_free (srv_h_id);
    }
  return err_code;
}

int
ux_get_generated_keys (T_SRV_HANDLE * srv_handle, T_NET_BUF * net_buf)
{
  int err_code = CAS_NO_ERROR;
  DB_QUERY_RESULT *qres = NULL;

  /* only the result of an INSERT holds the objects whose keys these are; another's first column is any value */
  if (srv_handle->q_result != NULL && srv_handle->q_result->stmt_type == CUBRID_STMT_INSERT)
    {
      qres = (DB_QUERY_RESULT *) srv_handle->q_result->result;
    }

  if (qres != NULL && qres->type == T_SELECT)
    {
      return ux_get_generated_keys_server_insert (srv_handle, net_buf);
    }
  if (qres != NULL && qres->type == T_CALL)
    {
      return ux_get_generated_keys_client_insert (srv_handle, net_buf);
    }

  err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_RESULT_SET, CAS_ERROR_INDICATOR);
  NET_BUF_ERR_SET (net_buf);
  return err_code;
}

static int
ux_get_generated_keys_server_insert (T_SRV_HANDLE * srv_handle, T_NET_BUF * net_buf)
{
  T_NET_BUF *tuple_buf, temp_buf;
  DB_OBJECT *obj;
  DB_OBJECT *class_obj;
  DB_ATTRIBUTE *attributes, *attr;
  DB_VALUE oid_val, value;
  const char *attr_name = "";
  char updatable_flag = TRUE;
  int err_code = CAS_NO_ERROR;
  int num_col_offset, num_cols = 0;
  int tuple_count_offset, fetched_offset;
  int tuple_count = 0;
  T_OBJECT t_object_autoincrement;
  DB_QUERY_RESULT *qres = NULL;
  int save_stmt_type;

  qres = (DB_QUERY_RESULT *) srv_handle->q_result->result;

  assert (qres != NULL && qres->type == T_SELECT);

  /* save original statement type, since it should not create a resultset */
  save_stmt_type = srv_handle->q_result->stmt_type;

  srv_handle->q_result->stmt_type = qres->res.s.stmt_type;
  srv_handle->q_result->include_oid = 0;

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */

  /* Result Set make */
  net_buf_cp_byte (net_buf, srv_handle->q_result->stmt_type);	/* commandTypeIs */
  net_buf_cp_int (net_buf, srv_handle->q_result->tuple_count, &tuple_count_offset);	/* totalTupleNumber */
  net_buf_cp_byte (net_buf, updatable_flag);	/* isUpdatable */
  net_buf_cp_int (net_buf, 0, &num_col_offset);	/* columnNumber */

  err_code = db_query_next_tuple (qres);
  if (err_code < 0)
    {
      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
      goto ux_get_generated_keys_error;
    }

  while (qres->res.s.cursor_id.position == C_ON)
    {
      tuple_count++;

      tuple_buf = &temp_buf;
      net_buf_init (tuple_buf, cas_get_client_version ());

      err_code = db_query_get_tuple_value ((DB_QUERY_RESULT *) srv_handle->q_result->result, 0, &oid_val);
      if (err_code < 0)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  goto ux_get_generated_keys_error;
	}

      obj = db_get_object (&oid_val);
      dbobj_to_casobj (obj, &t_object_autoincrement);

      class_obj = db_get_class (obj);
      attributes = db_get_attributes (class_obj);
      num_cols = 0;

      for (attr = attributes; attr; attr = db_attribute_next (attr))
	{
	  if (db_attribute_is_auto_increment (attr))
	    {
	      attr_name = (char *) db_attribute_name (attr);
	      err_code = db_get (obj, attr_name, &value);
	      if (err_code < 0)
		{
		  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
		  goto ux_get_generated_keys_error;
		}

	      if (tuple_count == 1)
		{
		  DB_DOMAIN *domain;
		  char set_type;
		  short scale;
		  int precision;
		  int temp_type;

		  domain = db_attribute_domain (attr);
		  precision = db_domain_precision (domain);
		  scale = db_domain_scale (domain);
		  temp_type = TP_DOMAIN_TYPE (domain);
		  set_type = ux_db_type_to_cas_type (temp_type);

		  net_buf_cp_byte (net_buf, set_type);
		  net_buf_cp_short (net_buf, scale);
		  net_buf_cp_int (net_buf, precision, NULL);
		  net_buf_cp_int (net_buf, strlen (attr_name) + 1, NULL);
		  net_buf_cp_str (net_buf, attr_name, strlen (attr_name) + 1);
		}

	      /* tuple data */
	      dbval_to_net_buf (&value, tuple_buf, 1, 0, 0);
	      num_cols++;
	    }
	}
      net_buf_overwrite_int (net_buf, num_col_offset, num_cols);

      /* UTuples make */
      if (tuple_count == 1)
	{
	  net_buf_cp_int (net_buf, 1, &fetched_offset);	/* fetchedTupleNumber */
	}

      net_buf_cp_int (net_buf, tuple_count, NULL);	/* index */
      net_buf_cp_object (net_buf, &t_object_autoincrement);	/* readOID 8 byte */
      net_buf_cp_str (net_buf, tuple_buf->data + NET_BUF_HEADER_SIZE, tuple_buf->data_size);
      net_buf_clear (tuple_buf);
      net_buf_destroy (tuple_buf);

      err_code = db_query_next_tuple (qres);
      if (err_code < 0)
	{
	  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	  goto ux_get_generated_keys_error;
	}
    }

  net_buf_overwrite_int (net_buf, tuple_count_offset, tuple_count);
  if (tuple_count > 0)
    {
      net_buf_overwrite_int (net_buf, fetched_offset, tuple_count);
    }
  else
    {
      net_buf_cp_int (net_buf, 0, NULL);	/* fetchedTupleNumber */
    }

  /* restore original statement type */
  srv_handle->q_result->stmt_type = save_stmt_type;

  return NO_ERROR;

ux_get_generated_keys_error:
  srv_handle->q_result->stmt_type = save_stmt_type;
  NET_BUF_ERR_SET (net_buf);
  return err_code;
}

static int
ux_get_generated_keys_client_insert (T_SRV_HANDLE * srv_handle, T_NET_BUF * net_buf)
{
  T_NET_BUF *tuple_buf, temp_buf;
  DB_OBJECT *obj;
  DB_OBJECT *class_obj;
  DB_ATTRIBUTE *attributes, *attr;
  DB_VALUE oid_val, value;
  const char *attr_name = "";
  char updatable_flag = TRUE;
  int err_code = CAS_NO_ERROR;
  int num_col_offset, num_cols = 0;
  int tuple_count = 0;
  T_OBJECT t_object_autoincrement;
  DB_QUERY_RESULT *qres = NULL;
  DB_SEQ *seq = NULL;
  int i;

  qres = (DB_QUERY_RESULT *) srv_handle->q_result->result;

  assert (qres != NULL && qres->type == T_CALL);

  if (DB_VALUE_DOMAIN_TYPE (qres->res.c.val_ptr) == DB_TYPE_SEQUENCE)
    {
      seq = db_get_set (qres->res.c.val_ptr);
      if (seq == NULL)
	{
	  err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_RESULT_SET, CAS_ERROR_INDICATOR);
	  goto ux_get_generated_keys_error;
	}

      tuple_count = db_col_size (seq);
    }
  else if (DB_VALUE_DOMAIN_TYPE (qres->res.c.val_ptr) == DB_TYPE_OBJECT)
    {
      /* the default result, when the generated keys have not been requested */
      tuple_count = 1;
      db_make_object (&oid_val, db_get_object (qres->res.c.val_ptr));
    }
  else
    {
      err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_RESULT_SET, CAS_ERROR_INDICATOR);
      goto ux_get_generated_keys_error;
    }

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */

  /* Result Set make */
  net_buf_cp_byte (net_buf, srv_handle->q_result->stmt_type);	/* commandTypeIs */
  net_buf_cp_int (net_buf, tuple_count, NULL);	/* totalTupleNumber */
  net_buf_cp_byte (net_buf, updatable_flag);	/* isUpdatable */
  net_buf_cp_int (net_buf, 0, &num_col_offset);	/* columnNumber */

  if (tuple_count == 0)
    {
      net_buf_cp_int (net_buf, 0, NULL);	/* fetchedTupleNumber */
    }

  for (i = 0; i < tuple_count; i++)
    {
      tuple_buf = &temp_buf;
      net_buf_init (tuple_buf, CAS_PROTO_CURRENT_VER);

      if (seq != NULL)
	{
	  err_code = db_col_get (seq, i, &oid_val);
	  if (err_code < 0)
	    {
	      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
	      goto ux_get_generated_keys_error;
	    }
	}

      obj = db_get_object (&oid_val);
      dbobj_to_casobj (obj, &t_object_autoincrement);

      class_obj = db_get_class (obj);
      attributes = db_get_attributes (class_obj);
      num_cols = 0;

      for (attr = attributes; attr; attr = db_attribute_next (attr))
	{
	  if (db_attribute_is_auto_increment (attr))
	    {
	      attr_name = (char *) db_attribute_name (attr);
	      err_code = db_get (obj, attr_name, &value);
	      if (err_code < 0)
		{
		  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
		  goto ux_get_generated_keys_error;
		}

	      if (i == 0)
		{
		  DB_DOMAIN *domain;
		  char set_type;
		  short scale;
		  int precision;
		  int temp_type;

		  domain = db_attribute_domain (attr);
		  precision = db_domain_precision (domain);
		  scale = db_domain_scale (domain);
		  temp_type = TP_DOMAIN_TYPE (domain);
		  set_type = ux_db_type_to_cas_type (temp_type);

		  net_buf_cp_byte (net_buf, set_type);
		  net_buf_cp_short (net_buf, scale);
		  net_buf_cp_int (net_buf, precision, NULL);
		  net_buf_cp_int (net_buf, strlen (attr_name) + 1, NULL);
		  net_buf_cp_str (net_buf, attr_name, strlen (attr_name) + 1);
		}

	      /* tuple data */
	      dbval_to_net_buf (&value, tuple_buf, 1, 0, 0);
	      num_cols++;
	    }
	}
      net_buf_overwrite_int (net_buf, num_col_offset, num_cols);

      /* UTuples make */
      if (i == 0)
	{
	  net_buf_cp_int (net_buf, tuple_count, NULL);	/* fetchedTupleNumber */
	}

      net_buf_cp_int (net_buf, i + 1, NULL);	/* index */
      net_buf_cp_object (net_buf, &t_object_autoincrement);	/* readOID 8 byte */
      net_buf_cp_str (net_buf, tuple_buf->data + NET_BUF_HEADER_SIZE, tuple_buf->data_size);
      net_buf_clear (tuple_buf);
      net_buf_destroy (tuple_buf);
      db_value_clear (&oid_val);
    }

  return NO_ERROR;

ux_get_generated_keys_error:
  NET_BUF_ERR_SET (net_buf);
  return err_code;
}

int
ux_make_out_rs (DB_BIGINT query_id, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  T_SRV_HANDLE *srv_handle;
  int err_code;
  T_QUERY_RESULT *q_result;
  char updatable_flag = FALSE;
  int i;
  DB_QUERY_TYPE *col;
  int new_handle_id = 0;
  T_BROKER_VERSION client_version = req_info->client_version;

  cubmethod::callback_handler * callback_handler = cubmethod::get_callback_handler ();
  cubmethod::query_handler * query_handler = callback_handler->get_query_handler_by_query_id (query_id);
  if (query_handler != nullptr)
    {
      const cubmethod::query_result & qresult = query_handler->get_result ();
      DB_QUERY_RESULT *rs_result = (DB_QUERY_RESULT *) qresult.result;

      /* The cached DB_QUERY_RESULT may have been freed and its memory reused by another
       * (e.g. CALL) result before this deferred fetch. Validate the live object type/status
       * instead of trusting the cached stmt_type, otherwise a bogus 1-row(NULL) result is returned. */
      if (rs_result == NULL || rs_result->type != T_SELECT || rs_result->status == T_CLOSED)
	{
	  err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);

	  cas_log_write (0, false, "make_out_rs invalid result for query_id %lld type %d status %d %s%d",
			 (long long) query_id, (rs_result != NULL) ? rs_result->type : -1,
			 (rs_result != NULL) ? rs_result->status : -1, "error:", err_info.err_number);

	  goto ux_make_out_rs_error;
	}

      DB_QUERY_TYPE *column_info = db_get_query_type_list (query_handler->get_db_session (), qresult.stmt_id);
      new_handle_id = ux_create_srv_handle_with_method_query_result (qresult.result,
								     qresult.stmt_type,
								     qresult.num_column, column_info, true);
      if (new_handle_id < 0)
	{
	  err_code = new_handle_id;	/* preserve the specific error (e.g. MAX_PREPARED_STMT / NO_MORE_MEMORY) */
	  goto ux_make_out_rs_error;
	}
      assert (new_handle_id > 0);	/* a created handle id is 1-based; 0 is never returned */

      /* Detach the DB_QUERY_RESULT from the method query handler so the handler's
       * deferred end_qresult () does not free the same object again (double free). */
      query_handler->detach_result_for_out_rs ();
    }

  srv_handle = hm_find_srv_handle (new_handle_id);

  if (srv_handle == NULL || srv_handle->cur_result == NULL)
    {
      err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);

      cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false, "make_out_rs new_handle_id %d %s%d%s",
		     new_handle_id, "error:", err_info.err_number,
		     (srv_handle != NULL) ? " current result is null" : "");

      goto ux_make_out_rs_error;
    }

  q_result = (T_QUERY_RESULT *) srv_handle->cur_result;
  if (q_result->stmt_type != CUBRID_STMT_SELECT)
    {
      err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);

      cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false, "make_out_rs stmt_type %d %s%d",
		     q_result->stmt_type, "error:", err_info.err_number);

      goto ux_make_out_rs_error;
    }

  net_buf_cp_int (net_buf, 0, NULL);	/* result code */

  net_buf_cp_int (net_buf, new_handle_id, NULL);
  net_buf_cp_byte (net_buf, q_result->stmt_type);
  net_buf_cp_int (net_buf, srv_handle->max_row, NULL);
  net_buf_cp_byte (net_buf, updatable_flag);
  net_buf_cp_int (net_buf, q_result->num_column, NULL);

  q_result->null_type_column = (char *) MALLOC (q_result->num_column);
  if (q_result->null_type_column == NULL)
    {
      err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
      goto ux_make_out_rs_error;
    }

  for (i = 0, col = (DB_QUERY_TYPE *) q_result->column_info; i < q_result->num_column;
       i++, col = db_query_format_next (col))
    {
      char set_type;
      unsigned char cas_type;
      int precision;
      short scale;
      const char *col_name, *attr_name, *class_name;
      DB_DOMAIN *domain;
      DB_TYPE db_type;
      char charset;

      if (col == NULL)
	{
	  err_code = ERROR_INFO_SET (CAS_ER_SRV_HANDLE, CAS_ERROR_INDICATOR);

	  cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false, "make_out_rs %s%d column_info is null", "error:",
			 err_info.err_number);

	  goto ux_make_out_rs_error;
	}

      q_result->null_type_column[i] = 0;

      if (stripped_column_name)
	{
	  col_name = db_query_format_name (col);
	}
      else
	{
	  col_name = db_query_format_original_name (col);
	  if (strchr (col_name, '*') != NULL)
	    {
	      col_name = db_query_format_name (col);
	    }
	}
      class_name = db_query_format_class_name (col);
      attr_name = "";

      domain = db_query_format_domain (col);
      db_type = TP_DOMAIN_TYPE (domain);

      if (TP_IS_SET_TYPE (db_type))
	{
	  set_type = get_set_domain (domain, NULL, NULL, NULL, &charset);
	  cas_type = set_extended_cas_type ((T_CCI_U_TYPE) set_type, db_type);
	  precision = 0;
	  scale = 0;
	}
      else
	{
	  cas_type = set_extended_cas_type (CCI_U_TYPE_UNKNOWN, db_type);
	  precision = db_domain_precision (domain);
	  scale = (short) db_domain_scale (domain);
	  charset = db_domain_codeset (domain);
	}

      if (IS_NULL_CAS_TYPE (cas_type))
	{
	  q_result->null_type_column[i] = 1;
	}


      if (CAS_SHM_CFG (max_string_length) >= 0)
	{
	  if (precision < 0 || precision > CAS_SHM_CFG (max_string_length))
	    {
	      precision = CAS_SHM_CFG (max_string_length);
	    }
	}


      set_column_info (net_buf, cas_type, scale, precision, charset, col_name, attr_name, class_name,
		       db_query_format_attribute (col), client_version);
    }

  return 0;
ux_make_out_rs_error:
  if (new_handle_id > 0)
    {
      /* The server handle was created and (after detach_result_for_out_rs ()) solely owns the
       * query result. Free it here so an error after its creation does not leak the handle/result. */
      hm_srv_handle_free (new_handle_id);
    }
  NET_BUF_ERR_SET (net_buf);
  return err_code;
}

static int
get_client_result_cache_lifetime (DB_SESSION * session, int stmt_id)
{
  bool jdbc_cache_is_hint;
  int jdbc_cache_life_time = CAS_SHM_CFG (jdbc_cache_life_time);
  int isolation_level;

  if (CAS_SHM_CFG (jdbc_cache) == 0 || db_get_statement_type (session, stmt_id) != CUBRID_STMT_SELECT)
    {
      return -1;
    }

  /* the isolation level of this client, not the default of the CAS */
  ux_get_tran_setting (NULL, &isolation_level);
  if (isolation_level == TRAN_REPEATABLE_READ || isolation_level == TRAN_SERIALIZABLE)
    {
      return -1;
    }

  jdbc_cache_is_hint = db_get_jdbccachehint (session, stmt_id, &jdbc_cache_life_time);

  if (CAS_SHM_CFG (jdbc_cache_only_hint) && !jdbc_cache_is_hint)
    {
      return -1;
    }

  return jdbc_cache_life_time;
}

int
ux_auto_commit (T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{


  int err_code;
  int elapsed_sec = 0, elapsed_msec = 0;

  if (req_info->need_auto_commit == TRAN_AUTOCOMMIT)
    {
      cas_log_write (0, false, "auto_commit %s", tran_was_latest_query_committed ()? "(server)" : "(local)");
      err_code = ux_end_tran (CCI_TRAN_COMMIT, true, false);
      cas_log_write (0, false, "auto_commit %d", err_code);
      logddl_set_msg ("auto_commit %d", err_code);
    }
  else if (req_info->need_auto_commit == TRAN_AUTOROLLBACK)
    {
      cas_log_write (0, false, "auto_commit %s", tran_was_latest_query_aborted ()? "(local)" : "(server)");
      err_code = ux_end_tran (CCI_TRAN_ROLLBACK, true, false);
      cas_log_write (0, false, "auto_rollback %d", err_code);
      logddl_set_msg ("auto_rollback %d", err_code);
    }
  else
    {
      err_code = ERROR_INFO_SET (CAS_ER_INTERNAL, CAS_ERROR_INDICATOR);
    }

  if (err_code < 0)
    {
      NET_BUF_ERR_SET (net_buf);
      req_info->need_rollback = TRUE;
      errors_in_transaction++;
    }
  else
    {
      req_info->need_rollback = FALSE;
    }

  tran_timeout =
    ut_check_timeout (&tran_start_time, NULL, CAS_SHM_CFG (long_transaction_time), &elapsed_sec, &elapsed_msec);
  if (tran_timeout >= 0)
    {
      as_info->num_long_transactions %= MAX_DIAG_DATA_VALUE;
      as_info->num_long_transactions++;
    }
  if (err_code < 0 || errors_in_transaction > 0)
    {
      cas_log_end (SQL_LOG_MODE_ERROR, elapsed_sec, elapsed_msec);
      errors_in_transaction = 0;
    }
  else
    {
      if (tran_timeout >= 0 || query_timeout >= 0)
	{
	  cas_log_end (SQL_LOG_MODE_TIMEOUT, elapsed_sec, elapsed_msec);
	}
      else
	{
	  cas_log_end (SQL_LOG_MODE_NONE, elapsed_sec, elapsed_msec);
	}
    }
  gettimeofday (&tran_start_time, NULL);
  gettimeofday (&query_start_time, NULL);
  tran_timeout = 0;
  query_timeout = 0;

  return err_code;


  return -1;
}

int
get_tuple_count (T_SRV_HANDLE * srv_handle)
{
  return srv_handle->q_result->tuple_count;
}

int
ux_lobfile_new (int lobfile_type, T_NET_BUF * net_buf)
{
  DB_VALUE lobfile_dbval;
  int err_code;
  T_LOB_HANDLE cas_lobfile;
  int lobfile_handle_size;

  err_code = db_create_fbo (&lobfile_dbval, (lobfile_type == CCI_U_TYPE_BFILE) ? DB_TYPE_BFILE : DB_TYPE_CFILE);
  if (err_code < 0)
    {
      errors_in_transaction++;
      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return err_code;
    }

  /* set result */
  dblobfile_to_caslobfile (&lobfile_dbval, &cas_lobfile);
  lobfile_handle_size = NET_SIZE_INT + NET_SIZE_INT64 + NET_SIZE_INT + cas_lobfile.locator_size;
  net_buf_cp_int (net_buf, lobfile_handle_size, NULL);
  net_buf_cp_lobfile_handle (net_buf, &cas_lobfile);

  db_value_clear (&lobfile_dbval);
  return 0;
}

int
ux_lobfile_write (DB_VALUE * lobfile_dbval, INT64 offset, int size, char *data, T_NET_BUF * net_buf)
{
  DB_BIGINT size_written;
  int err_code;
  DB_ELO *elo_debug;

  elo_debug = db_get_elo (lobfile_dbval);

  err_code = db_elo_write (elo_debug, offset, data, size, &size_written);
  if (err_code < 0)
    {
      errors_in_transaction++;
      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return err_code;
    }

  /* set result: on success, bytes written */
  net_buf_cp_int (net_buf, (int) size_written, NULL);

  return 0;
}

int
ux_lobfile_read (DB_VALUE * lobfile_dbval, INT64 offset, int size, T_NET_BUF * net_buf)
{
  DB_BIGINT size_read;
  int err_code;
  char *data = NET_BUF_CURR_PTR (net_buf) + NET_SIZE_INT;
  DB_ELO *elo_debug;

  elo_debug = db_get_elo (lobfile_dbval);

  if (size < 0)
    {
      err_code = ERROR_INFO_SET (CAS_ER_ARGS, CAS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return err_code;
    }
  if (size > NET_BUF_FREE_SIZE (net_buf) - NET_SIZE_INT)
    {
      size = NET_BUF_FREE_SIZE (net_buf) - NET_SIZE_INT;
    }

  size_read = 0;
  err_code = size == 0 ? NO_ERROR : db_elo_read (elo_debug, offset, data, size, &size_read);
  if (err_code < 0)
    {
      errors_in_transaction++;
      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return err_code;
    }

  /* set result: on success, bytes read */
  net_buf_cp_int (net_buf, (int) size_read, NULL);
  net_buf->data_size += (int) size_read;

  return 0;
}

/* converting a DB_VALUE to a char taking care of nchar strings */
static const char *
convert_db_value_to_string (DB_VALUE * value, DB_VALUE * value_string)
{
  const char *val_str = NULL;
  DB_TYPE val_type;
  int err;

  val_type = db_value_type (value);

  err = db_value_coerce (value, value_string, db_type_to_db_domain (DB_TYPE_VARCHAR));
  if (err >= 0)
    {
      val_str = db_get_char (value_string);
    }

  return val_str;
}

/*
 * serialize_collection_as_string() - This function builds a string with all
 *  the values in the collection converted to string.
 * col(in): collection value
 * out(out): out string
 */
static void
serialize_collection_as_string (DB_VALUE * col, char **out)
{
  DB_COLLECTION *db_set;
  DB_VALUE value, value_string;
  int i, size;
  int needed_size = 0;
  const char *single_value = NULL;

  *out = NULL;

  if (!TP_IS_SET_TYPE (db_value_type (col)))
    {
      return;
    }

  db_set = db_get_collection (col);
  size = db_set_size (db_set);

  /* first compute the size of the result */
  for (i = 0; i < size; i++)
    {
      if (db_set_get (db_set, i, &value) != NO_ERROR)
	{
	  return;
	}

      single_value = convert_db_value_to_string (&value, &value_string);
      if (single_value == NULL)
	{
	  db_value_clear (&value);
	  return;
	}

      needed_size += strlen (single_value);

      db_value_clear (&value_string);
      db_value_clear (&value);
    }

  /* now compute the result */
  needed_size += 2 * size;	/* for ", " */
  needed_size += 2 + 1;		/* for {} and \0 */

  *out = (char *) MALLOC (needed_size);
  if (*out == NULL)
    {
      return;
    }

  strcpy (*out, "{");

  for (i = 0; i < size; i++)
    {
      if (db_set_get (db_set, i, &value) != NO_ERROR)
	{
	  FREE (*out);
	  *out = NULL;
	  return;
	}

      single_value = convert_db_value_to_string (&value, &value_string);
      if (single_value == NULL)
	{
	  db_value_clear (&value);

	  FREE (*out);
	  *out = NULL;
	  return;
	}

      strcat (*out, single_value);
      if (i != size - 1)
	{
	  strcat (*out, ", ");
	}

      db_value_clear (&value_string);
      db_value_clear (&value);
    }

  strcat (*out, "}");
}

/*
 * get_backslash_escape_string() - This function returns proper backslash escape
 * string according to the value of 'no_backslash_escapes' configuration.
 */
static char *
get_backslash_escape_string (void)
{
  if (prm_get_bool_value (PRM_ID_NO_BACKSLASH_ESCAPES))
    {
      return (char *) "\\";
    }
  else
    {
      return (char *) "\\\\";
    }
}

static bool
need_reconnect_on_rctime (void)
{
  if (shm_appl->cas_rctime > 0 && db_need_reconnect ())
    {
      if ((time (NULL) - as_info->last_connect_time) > shm_appl->cas_rctime)
	{
	  return true;
	}
    }

  return false;
}

static void
report_abnormal_host_status (int err_code)
{
  bool reset_after_endtran = false;
  char *hostlist[MAX_NUM_DB_HOSTS * 2 + 1];
  char **hostlist_p;
  char buf[LINE_MAX], *p, *last;
  int list_size = DIM (hostlist);

  if (db_get_host_list_with_given_status (hostlist, list_size, DB_HS_CONN_FAILURE) > 0)
    {
      hostlist_p = hostlist;

      p = buf;
      last = p + sizeof (buf);
      p += snprintf (p, MAX (last - p, 0), "WARNING: failed to connect to %s", *hostlist_p++);
      while (*hostlist_p != NULL)
	{
	  p += snprintf (p, MAX (last - p, 0), ", %s", *hostlist_p++);
	}
      snprintf (p, MAX (last - p, 0), ".");

      cas_log_write_and_end (0, false, "%s", buf);
    }

  if (db_get_host_list_with_given_status (hostlist, list_size, DB_HS_CONN_TIMEOUT) > 0)
    {
      hostlist_p = hostlist;

      p = buf;
      last = p + sizeof (buf);
      p += snprintf (p, MAX (last - p, 0), "WARNING: attempt to connect to %s", *hostlist_p++);
      while (*hostlist_p != NULL)
	{
	  p += snprintf (p, MAX (last - p, 0), ", %s", *hostlist_p++);
	}
      snprintf (p, MAX (last - p, 0), " timed out.");

      cas_log_write_and_end (0, false, "%s", buf);
    }

  if (db_get_host_list_with_given_status (hostlist, list_size, DB_HS_UNUSABLE_DATABASES) > 0)
    {
      hostlist_p = hostlist;

      p = buf;
      last = p + sizeof (buf);
      p += snprintf (p, MAX (last - p, 0), "WARNING: skipped unusable databases at %s", *hostlist_p++);
      while (*hostlist_p != NULL)
	{
	  p += snprintf (p, MAX (last - p, 0), ", %s", *hostlist_p++);
	}
      snprintf (p, MAX (last - p, 0), ".");

      cas_log_write_and_end (0, false, "%s", buf);
    }

  if (err_code == NO_ERROR && db_need_reconnect () == true)
    {
      if (db_does_connected_host_have_status (DB_HS_MISMATCHED_RW_MODE))
	{
	  if (shm_appl->access_mode == READ_WRITE_ACCESS_MODE)
	    {
	      reset_after_endtran = true;
	      cas_log_write_and_end (0, false, "WARNING: connected to HA standby DB host.");
	    }
	  else
	    {
	      cas_log_write_and_end (0, false, "WARNING: connected to HA active DB host.");
	    }
	}

      if (db_get_host_list_with_given_status (hostlist, list_size, DB_HS_HA_DELAYED) > 0)
	{
	  hostlist_p = hostlist;
	  p = buf;
	  last = p + sizeof (buf);
	  p += snprintf (p, MAX (last - p, 0), "WARNING: HA replication delay detected on %s", *hostlist_p++);

	  while (*hostlist_p != NULL)
	    {
	      p += snprintf (p, MAX (last - p, 0), ", %s", *hostlist_p++);
	    }
	  snprintf (p, MAX (last - p, 0), ".");

	  cas_log_write_and_end (0, false, "%s", buf);
	}

      if (db_does_connected_host_have_status (DB_HS_HA_DELAYED))
	{
	  cas_log_write_and_end (0, false, "WARNING: connected to host " "with HA replication delay.");
	}

      if (db_does_connected_host_have_status (DB_HS_NON_PREFFERED_HOSTS))
	{
	  cas_log_write_and_end (0, false, "WARNING: connected to non-preferred host.");
	}

      if (reset_after_endtran == false && shm_appl->cas_rctime > 0)
	{
	  cas_log_write_and_end (0, false, "WARNING: connection will be reset " "in %d sec(s) or later.",
				 shm_appl->cas_rctime);
	}
    }

}

/*
 * check_unexecuted_statements () - CBRD-27763: an execution that runs only the first statement of a text of several
 *   statements (execute without CCI_EXEC_QUERY_ALL, execute_call, execute_array, execute_batch) refuses the text when
 *   MULTI_STATEMENT_UNEXECUTED is ERROR, and runs its first statement only when IGNORE
 *
 *   return: NO_ERROR, or ER_IT_MULTIPLE_STATEMENT (set)
 *   srv_handle(in/out): the handle of the execution; NULL for a query of execute_batch
 *   batch_no(in): the query of execute_batch, from 1; 0 for the others
 *   num_statements(in): the statements of the text
 *
 *   note: broker_changer may change the parameter at any time, so an execution reads it here only, once, and the
 *   handle keeps the decision (statements_refused).
 *   the SQL log notes it after the line of the result (ux_log_unexecuted_statements ()), so that a line reading
 *   "execute" stays the line that starts or ends an execution for the SQL log tools (broker_log_top,
 *   broker_log_converter, ...).  a query of execute_batch has no result line: its error is logged here, and
 *   execute_batch notes the statements IGNORE skipped.
 */
static int
check_unexecuted_statements (T_SRV_HANDLE * srv_handle, int batch_no, int num_statements)
{
  if (srv_handle != NULL)
    {
      srv_handle->unexecuted_statements = num_statements;
      srv_handle->statements_refused = false;
    }

  if (CAS_SHM_CFG (multi_stmt_unexecuted) == MULTI_STMT_UNEXECUTED_IGNORE)
    {
      return NO_ERROR;
    }

  if (srv_handle != NULL)
    {
      srv_handle->statements_refused = true;
    }
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_MULTIPLE_STATEMENT, 0);
  if (batch_no > 0)
    {
      cas_log_write2 ("%s", "");	/* ends the line of the query */
      cas_log_write (0, false,
		     "batch %d error:%d the text has %d statements, so none of them ran (MULTI_STATEMENT_UNEXECUTED=ERROR)",
		     batch_no, ER_IT_MULTIPLE_STATEMENT, num_statements);
    }
  return ER_IT_MULTIPLE_STATEMENT;
}

/*
 * has_only_queries () - CBRD-27763: whether every statement of the text is a query (SELECT or a set operation of them)
 *
 *   return: true if so
 *   session(in): the session of the text; its statements need not be compiled
 */
static bool
has_only_queries (DB_SESSION * session)
{
  for (int i = 0; i < db_statement_count (session); i++)
    {
      if (session->statements[i] == NULL || !PT_IS_QUERY_NODE_TYPE (session->statements[i]->node_type))
	{
	  return false;
	}
    }
  return true;
}

/*
 * log_skipped_statements () - CBRD-27763: note in the SQL log the statements an execution under
 *   MULTI_STATEMENT_UNEXECUTED=IGNORE skipped
 *
 *   return: none
 *   seq_num(in): the query sequence number of the SQL log
 *   func_name(in): the execution: "execute", "execute_call", "execute_array" or "batch <n>"
 *   num_statements(in): the statements of the text
 */
static void
log_skipped_statements (unsigned int seq_num, const char *func_name, int num_statements)
{
  const char *per_row = (strcmp (func_name, "execute_array") == 0) ? " for each row" : "";

  cas_log_write (seq_num, false,
		 "warning: %s: the text has %d statements; only the first ran%s, the others were skipped"
		 " (MULTI_STATEMENT_UNEXECUTED=IGNORE)", func_name, num_statements, per_row);
}

/*
 * ux_log_unexecuted_statements () - CBRD-27763: after the result line of an execution, note in the SQL log that
 *   MULTI_STATEMENT_UNEXECUTED refused its text (ERROR), or the statements it skipped (IGNORE)
 *
 *   return: none
 *   srv_handle(in/out):
 *   func_name(in): "execute", "execute_call" or "execute_array"
 *   ret_code(in): the result of the execution; a first statement that failed under IGNORE has its error in the result
 *                 line, and nothing is noted
 */
void
ux_log_unexecuted_statements (T_SRV_HANDLE * srv_handle, const char *func_name, int ret_code)
{
  int num_statements;

  if (srv_handle == NULL || srv_handle->unexecuted_statements <= 1)
    {
      return;
    }

  num_statements = srv_handle->unexecuted_statements;
  srv_handle->unexecuted_statements = 0;

  if (srv_handle->statements_refused)
    {
      cas_log_write (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), false,
		     "error: %s: the text has %d statements, so none of them ran (MULTI_STATEMENT_UNEXECUTED=ERROR)",
		     func_name, num_statements);
    }
  else if (ret_code >= 0)
    {
      log_skipped_statements (SRV_HANDLE_QUERY_SEQ_NUM (srv_handle), func_name, num_statements);
    }
}

/*
 * set_host_variables ()
 *
 *   return: error code or NO_ERROR
 *   db_session(in):
 *   num_bind(in):
 *   in_values(in):
 */
static int
set_host_variables (DB_SESSION * session, int num_bind, DB_VALUE * in_values)
{
  int err_code;
  DB_CLASS_MODIFICATION_STATUS cls_status;
  int stmt_id, stmt_count;

  err_code = db_push_values (session, num_bind, in_values);
  if (err_code != NO_ERROR)
    {
      stmt_count = db_statement_count (session);
      for (stmt_id = 0; stmt_id < stmt_count; stmt_id++)
	{
	  cls_status = db_has_modified_class (session, stmt_id);
	  if (cls_status == DB_CLASS_MODIFIED)
	    {
	      err_code = ERROR_INFO_SET_FORCE (CAS_ER_STMT_POOLING, CAS_ERROR_INDICATOR);

	      return err_code;
	    }
	  else if (cls_status == DB_CLASS_ERROR)
	    {
	      assert (er_errid () != NO_ERROR);
	      err_code = er_errid ();
	      if (err_code == NO_ERROR)
		{
		  err_code = ER_FAILED;
		}
	      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);

	      return err_code;
	    }
	}

      err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
    }

  return err_code;
}

/*
 * check_result_columns () - when the execution request compiled the statement again, whether the result columns of the
 *   compilation are the ones the PREPARE reply gave the client. The result stays with the compilation, and a kept one
 *   brings its own back.
 *   return: an error, ER_QPROC_INVALID_XASLNODE for an execution refused
 *   may_refuse(in): refuse an execution of other result columns, as the server refuses a plan a DDL made invalid. A
 *                   request that only shows the plan reads no row and is not refused.
 */
static int
check_result_columns (T_SRV_HANDLE * srv_handle, DB_SESSION * session, char flag, bool may_refuse)
{
  const bool compared = srv_handle->is_prepared == TRUE && srv_handle->has_column_signature;

  if (session->column_check == DB_COLUMNS_NEW_COMPILE)
    {
      if (!compared)
	{
	  session->column_check = DB_COLUMNS_NOT_CHECKED;
	  return NO_ERROR;
	}
      UINT64 signature;
      int err_code = db_get_column_signature (session, srv_handle->q_result->stmt_id, NULL, 0, &signature);
      if (err_code != NO_ERROR)
	{
	  /* compared again at the next execution */
	  return err_code;
	}
      session->column_check = signature == srv_handle->column_signature ? DB_COLUMNS_SAME : DB_COLUMNS_DIFFERENT;
    }

  if (compared && may_refuse && session->column_check == DB_COLUMNS_DIFFERENT && !(flag & CCI_EXEC_ONLY_QUERY_PLAN)
      && !qo_need_skip_execution ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return ER_QPROC_INVALID_XASLNODE;
    }
  return NO_ERROR;
}

/*
 * compile_original_with_values () - compile the original statement of a query replace fallback again with the values
 *   bound first, for a statement that compiles only with them (db_statement_needs_bound_values ())
 *   return: the statement id, or the error
 *   num_skip(in): the statements before it, already executed, which are compiled only to reach it
 */
static int
compile_original_with_values (T_SRV_HANDLE * srv_handle, int num_bind, DB_VALUE * value_list, int num_skip, char flag)
{
  DB_SESSION *session;
  int i, stmt_id;

  hm_session_free (srv_handle);

  db_init_lexer_lineno ();
  session = db_open_buffer (srv_handle->sql_stmt);
  if (session == NULL)
    {
      return db_error_code ();
    }
  srv_handle->session = session;

  if (srv_handle->prepare_flag & CCI_PREPARE_XASL_CACHE_PINNED)
    {
      db_session_set_xasl_cache_pinned (session, true, false);
    }
  db_session_set_return_generated_keys (session, (flag & CCI_EXEC_RETURN_GENERATED_KEYS) != 0);

  stmt_id = set_host_variables (session, num_bind, value_list);
  if (stmt_id != NO_ERROR)
    {
      return stmt_id;
    }

  for (i = 0; i <= num_skip; i++)
    {
      stmt_id = db_compile_statement (session);
      if (stmt_id < 0)
	{
	  return stmt_id;
	}
    }
  return stmt_id;
}

/*
 * compile_and_check_result_columns () - compile a session variable statement for this execution and check the result
 *   columns of the compilation that executes (check_result_columns ())
 *   return: the CAS error, CAS_ER_STMT_POOLING for a refused execution under statement pooling
 */
static int
compile_and_check_result_columns (T_SRV_HANDLE * srv_handle, DB_SESSION * session, char flag)
{
  int err_code = db_compile_before_execution (session);
  if (err_code == NO_ERROR)
    {
      err_code = check_result_columns (srv_handle, session, flag, true);
    }
  if (err_code == NO_ERROR)
    {
      return NO_ERROR;
    }

  /* not executed: the next execution compiles again */
  session->compiled_before_execution = false;
  if (srv_handle->is_pooled && err_code == ER_QPROC_INVALID_XASLNODE)
    {
      return ERROR_INFO_SET_FORCE (CAS_ER_STMT_POOLING, CAS_ERROR_INDICATOR);
    }
  return ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
}

/*
 * set_extended_cas_type () - returns the extended cas type
 *			      TCCT TTTT : T = type bits, CC = collection bits
 *
 *   return: cas_type
 *   set_type(in): cas type from collection (if db_type is a collection)
 *   db_type(in): basic type
 */
static unsigned char
set_extended_cas_type (T_CCI_U_TYPE u_set_type, DB_TYPE db_type)
{
  /* todo: T_CCI_U_TYPE duplicates db types. */
  unsigned char u_set_type_lsb, u_set_type_msb;

  if (TP_IS_SET_TYPE (db_type))
    {
      unsigned char cas_ext_type;

      u_set_type_lsb = u_set_type & 0x1f;
      u_set_type_msb = (u_set_type & 0x20) << 2;

      u_set_type = (T_CCI_U_TYPE) (u_set_type_lsb | u_set_type_msb);

      cas_ext_type = CAS_TYPE_COLLECTION (db_type, u_set_type);
      return cas_ext_type;
    }

  u_set_type = (T_CCI_U_TYPE) ux_db_type_to_cas_type (db_type);

  u_set_type_lsb = u_set_type & 0x1f;
  u_set_type_msb = (u_set_type & 0x20) << 2;

  u_set_type = (T_CCI_U_TYPE) (u_set_type_lsb | u_set_type_msb);

  return u_set_type;
}

static short
encode_ext_type_to_short (T_BROKER_VERSION client_version, unsigned char cas_type)
{
  short ret_type;
  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V7))
    {
      unsigned char msb_byte, lsb_byte;

      msb_byte = cas_type & CCI_CODE_COLLECTION;
      msb_byte |= CAS_TYPE_FIRST_BYTE_PROTOCOL_MASK;

      lsb_byte = CCI_GET_COLLECTION_DOMAIN (cas_type);

      ret_type = ((short) msb_byte << 8) | ((short) lsb_byte);
    }
  else
    {
      assert (cas_type < 0x80);
      ret_type = (short) cas_type;
    }

  return ret_type;
}

//
// do_commit_after_execute () - commit transaction immediately after executing query or queries.
//
// return             : true to commit, false otherwise
// server_handle (in) : server handle
//
/* Auto-commit owed by a statement that opened a stream session; the stream
 * END pays it once the transfer is done. */
static CAS_TLS bool stream_Deferred_auto_commit = false;

/* the auto-commit a release owed while an upload was open, for the upload's close to settle */
static CAS_TLS bool stream_Release_commit_owed = false;

/* An upload (a kind whose END finishes no statement) does no work in the transaction: its bytes go to the session.
 * Given up -- refused, or aborted -- it would leave the connection marked in a transaction with nothing to end it,
 * so the connection returns to the status it had before the upload opened. */
static CAS_TLS int stream_Status_before_request = CON_STATUS_OUT_TRAN;
static CAS_TLS int stream_Status_before_upload = -1;	/* while a driver-opened upload is open */
static CAS_TLS int stream_Status_to_restore = -1;

static bool
do_commit_after_execute (const t_srv_handle & server_handle)
{
  // theoretically, when auto-commit is set to on, transactions should be committed automatically after query
  // execution.
  //
  // in practice, "immediately" after execution can be different moments. ideally, from performance point of view,
  // server commits transaction after query execution. however, that is not always possible.
  //
  // in some cases, the client does this commit. in other cases, even client cannot do commit (e.g. large result set),
  // and commit comes when cursor reaches the end of result set.
  //
  // here, it is decided when client does the commit. the curent condition is no result set.
  //
  // IMPORTANT EXCEPTION: server commit must always be followed by a client commit! when result set is small (less than
  //                      one page) and when other conditions are met too, server commits automatically.
  //

  /* A statement that opened a stream session is not finished here: the byte
   * transfer follows and the stream END ends the statement, so the commit is
   * deferred to it -- with the mode this statement ran in. */
  if (stream_from_is_open ())
    {
      stream_Deferred_auto_commit = (server_handle.auto_commit_mode == TRUE);
      ux_stream_log_open (-1);
      return false;
    }

  if (server_handle.auto_commit_mode != TRUE)
    {
      return false;
    }

  // safe-guard: do not commit an aborted query; this function should not be called for error cases.
  assert (!tran_was_latest_query_aborted ());

  if (tran_was_latest_query_committed ())
    {
      return true;
    }

  if (server_handle.has_result_set)
    {
      return false;
    }
  else
    {
      return true;
    }
}

/*
 * call_value_survives_commit () - check whether a CALL's result would still be readable after an
 *                                 auto-commit done right at the end of execute.
 *   return          : true if the value outlives the commit, false otherwise
 *   srv_handle (in) : server handle
 *   stmt_type (in)  : statement type of the result
 *
 */
static bool
call_value_survives_commit (const T_SRV_HANDLE * srv_handle, char stmt_type)
{
  return stmt_type == CUBRID_STMT_CALL && srv_handle->is_holdable;
}

/*
 * call_returns_cursor () - Check whether a CALL executed through ux_execute_call () returns a cursor.
 *   return         : true if the return value or an OUT argument contains a RESULTSET; false otherwise
 *   call_info (in) : Call info holding the return value and OUT arguments
 *
 * Note: Only the CCI_PREPARE_CALL path can return a cursor (see jsp_is_prepare_call ()).
 *       Such a cursor is a server-side query that a commit will close, so the transaction must stay open for it.
 */
static bool
call_returns_cursor (const T_PREPARE_CALL_INFO * call_info)
{
  DB_VALUE *val;
  int i;

  val = (DB_VALUE *) call_info->dbval_ret;
  if (val != NULL && DB_VALUE_DOMAIN_TYPE (val) == DB_TYPE_RESULTSET)
    {
      return true;
    }

  if (call_info->dbval_args == NULL)
    {
      return false;
    }

  for (i = 0; i < call_info->num_args; i++)
    {
      val = ((DB_VALUE **) call_info->dbval_args)[i];
      if (val != NULL && DB_VALUE_DOMAIN_TYPE (val) == DB_TYPE_RESULTSET)
	{
	  return true;
	}
    }

  return false;
}

/*
 * call_has_fetchable_output () - Check whether there are output values that the client has not yet fetched.
 *   return         : true if there is a return value or an OUT parameter to pass to the client, false otherwise
 *   call_info (in) : Call info structure holding the return value and OUT parameter information
 *
 * Note: This function inspects the information declared by the driver during the execution request.
 *       (The "?= CALL" syntax sets is_first_out, and every registered OUT parameter is recorded in param_mode.)
 *       This determines whether a fetch_call () call is still required.
 *       Until fetched, these values reside temporarily only in prepare_call_info, so an auto-commit 
 *       that frees the handle may result in data loss.
 */
static bool
call_has_fetchable_output (const T_PREPARE_CALL_INFO * call_info)
{
  int i;

  if (call_info->is_first_out)
    {
      return true;
    }

  if (call_info->param_mode == NULL)
    {
      return false;
    }

  for (i = 0; i < call_info->num_args; i++)
    {
      if (call_info->param_mode[i] & CCI_PARAM_MODE_OUT)
	{
	  return true;
	}
    }

  return false;
}

static int
recompile_statement (T_SRV_HANDLE * srv_handle)
{
  int err_code = 0;
  int stmt_id = 0;
  DB_SESSION *session = NULL;

  db_init_lexer_lineno ();
  session = db_open_buffer (srv_handle->sql_stmt);
  if (!session)
    {
      err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
      return err_code;
    }

  if (srv_handle->prepare_flag & CCI_PREPARE_XASL_CACHE_PINNED)
    {
      db_session_set_xasl_cache_pinned (session, true, false);
    }

  stmt_id = db_compile_statement (session);
  if (stmt_id < 0)
    {
      err_code = ERROR_INFO_SET (db_error_code (), DBMS_ERROR_INDICATOR);
      return err_code;
    }

  if (srv_handle->session != NULL)
    {
      db_close_session ((DB_SESSION *) srv_handle->session);
      srv_handle->session = NULL;
    }

  srv_handle->session = session;
  srv_handle->q_result->stmt_id = stmt_id;

  return err_code;
}

/*
 * ux_stream_result_set_commit () - Owe the auto-commit a finished result set pays
 *
 * A download reads in its transaction the way an open result set does, so while one is open the commit waits for
 * the last release (ux_stream_settle_release).
 */
void
ux_stream_result_set_commit (T_REQ_INFO * req_info)
{
  if (!stream_from_holds_download ())
    {
      req_info->need_auto_commit = TRAN_AUTOCOMMIT;
    }
}

/* What the SQL-log line at an upload's end reports, counted from its open. A stream a statement opened logs kind -1:
 * only its client half knows the kind, and the log names the statement already. */
static CAS_TLS struct
{
  bool open;
  int kind;
  int chunks;
  INT64 bytes;
  struct timeval open_time;
} stream_Log;

static void
ux_stream_log_open (int stream_kind)
{
  stream_Log.open = true;
  stream_Log.kind = stream_kind;
  stream_Log.chunks = 0;
  stream_Log.bytes = 0;
  gettimeofday (&stream_Log.open_time, NULL);
}

/* a chunk the CAS relayed to the server */
static void
ux_stream_log_chunk (int data_len)
{
  if (data_len > 0)
    {
      stream_Log.chunks++;
      stream_Log.bytes += data_len;
    }
}

/*
 * ux_stream_log_end () - The one SQL-log line of an upload that ended
 *   aborted(in): ended by ABORT rather than by END, a FINAL chunk or a failed one
 *   err_code(in): what the stream ended with
 *   count(in): what END returned
 */
static void
ux_stream_log_end (bool aborted, int err_code, INT64 count)
{
  struct timeval now;
  int elapsed_sec = 0, elapsed_msec = 0;
  char kind_str[24] = "";

  /* a request that found no stream open writes nothing */
  if (!stream_Log.open)
    {
      return;
    }
  stream_Log.open = false;

  gettimeofday (&now, NULL);
  ut_timeval_diff (&stream_Log.open_time, &now, &elapsed_sec, &elapsed_msec);

  /* a statement-opened stream's kind is known only to the server */
  if (stream_Log.kind >= 0)
    {
      snprintf (kind_str, sizeof (kind_str), " kind %d", stream_Log.kind);
    }

  if (aborted)
    {
      cas_log_write (0, false, "stream_abort %s%d%s bytes %lld chunks %d time %d.%03d%s",
		     err_code < 0 ? "error:" : "", err_code, kind_str, (long long) stream_Log.bytes,
		     stream_Log.chunks, elapsed_sec, elapsed_msec, get_error_log_eids (err_code));
    }
  else
    {
      cas_log_write (0, false, "stream_end %s%d%s count %lld bytes %lld chunks %d time %d.%03d%s",
		     err_code < 0 ? "error:" : "", err_code, kind_str, (long long) count,
		     (long long) stream_Log.bytes, stream_Log.chunks, elapsed_sec, elapsed_msec,
		     get_error_log_eids (err_code));
    }
}

/*
 * ux_stream_reset () - Drop the stream state this connection was carrying
 *
 * Called where the server-side session is known to be gone. Without it the
 * deferred auto-commit of a client that vanished mid-stream would be read by
 * the next client the CAS process serves.
 */
void
ux_stream_reset (void)
{
  stream_from_reset ();
  stream_Deferred_auto_commit = false;
  stream_Release_commit_owed = false;
  stream_Log.open = false;
  stream_Status_before_upload = -1;
  stream_Status_to_restore = -1;
}

/*
 * ux_stream_is_open () - Does this connection hold an open stream session?
 *
 * The reply header carries this so a driver that runs auto-commit from its own
 * side can hold its commit back the way the CAS holds its own.
 */
bool
ux_stream_is_open (void)
{
  return stream_from_is_open ();
}

/*
 * ux_stream_admits_request () - May this request run on the connection now?
 *
 * An open upload is one statement still running: only its own requests, the ones
 * that end the whole transaction (a COMMIT rolls back, see ux_end_tran) and the
 * download family, which runs no statement, are admitted.
 */
bool
ux_stream_admits_request (int func_code)
{
  if (!stream_from_is_open ())
    {
      return true;
    }

  switch (func_code)
    {
    case CAS_FC_STREAM_SEND_DATA:
    case CAS_FC_STREAM_END:
    case CAS_FC_STREAM_ABORT:
    case CAS_FC_STREAM_READ_OPEN:
    case CAS_FC_STREAM_READ:
    case CAS_FC_STREAM_RELEASE:
    case CAS_FC_INTERNAL_LOB_READ:
      /* uploads only dropped or marked; nothing runs */
    case CAS_FC_STREAM_UPLOAD_RELEASE:
    case CAS_FC_STREAM_UPLOAD_HOLD:
    case CAS_FC_END_TRAN:
    case CAS_FC_CHECK_CAS:
    case CAS_FC_END_SESSION:
    case CAS_FC_CON_CLOSE:
      return true;

    default:
      return false;
    }
}

/*
 * ux_stream_finds_no_upload () - Is this a request to go on with an upload when none is open?
 *
 * The upload was given up already, by a chunk the server refused or by the rollback that ended it, and its
 * auto-commit was settled then. Such a request does no work in the transaction, so the connection keeps the status
 * it had: marked in a transaction, an auto-commit connection would keep this CAS bound to its client with nothing
 * left to end the transaction.
 */
bool
ux_stream_finds_no_upload (int func_code)
{
  switch (func_code)
    {
    case CAS_FC_STREAM_SEND_DATA:
    case CAS_FC_STREAM_END:
    case CAS_FC_STREAM_ABORT:
      return !stream_from_is_open ();

    default:
      return false;
    }
}

/* the status the connection had before the request now being processed */
void
ux_stream_note_status_before (int con_status)
{
  stream_Status_before_request = con_status;
}

/* A request refused before it reached the server did nothing in the transaction: the connection keeps its status. */
void
ux_stream_refused_before_server (void)
{
  stream_Status_to_restore = stream_Status_before_request;
}

static void
ux_stream_give_up_upload (void)
{
  if (stream_Status_before_upload != -1)
    {
      stream_Status_to_restore = stream_Status_before_upload;
      stream_Status_before_upload = -1;
    }
}

/*
 * ux_stream_status_to_restore () - The status to set after a request that gave up an upload, or -1
 *
 * Only back out of a transaction, and only when nothing else the client holds keeps it: a download or a result set.
 */
int
ux_stream_status_to_restore (void)
{
  int status = stream_Status_to_restore;

  stream_Status_to_restore = -1;
  if (status != CON_STATUS_OUT_TRAN || stream_from_holds_download () || hm_has_result_tied_to_tran ())
    {
      return -1;
    }
  return status;
}

/*
 * refuse_stream_client_cannot_carry () - Give up a stream a statement opened for a client that does not drive it
 *
 * The bytes travel in requests 45-51, and only an execute with CCI_EXEC_STREAM promises to send them: a driver older
 * than PROTOCOL_V13 has no such requests, a SHARD proxy passes none to its CAS, and an execute without the flag may
 * come from code that runs whatever SQL it is given and has no data to send. Left open, the stream would refuse every
 * later statement of the connection (ux_stream_admits_request).
 */
static bool
refuse_stream_client_cannot_carry (T_BROKER_VERSION client_version, char flag)
{
  bool can_request = DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (client_version, PROTOCOL_V13);

  if (!stream_from_is_open () || (cas_shard_flag != ON && can_request && (flag & CCI_EXEC_STREAM)))
    {
      return false;
    }

  (void) stream_from_abort ();
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_NOT_SUPPORTED, 1,
	  cas_shard_flag == ON ? "a SHARD broker cannot carry a stream"
	  : can_request ? "the execute did not request the stream" : "the driver is too old to request a stream");
  return true;
}

/*
 * refuse_stream_opened_mid_request () - Give up a stream a statement opened with more of its request to run
 *
 * What runs next -- another statement, the batch's own commit, a rollback to the request's savepoint --
 * would run inside the stream, so a stream is opened only by a request that runs one statement.
 */
static bool
refuse_stream_opened_mid_request (void)
{
  if (!stream_from_is_open ())
    {
      return false;
    }

  (void) stream_from_abort ();
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1,
	  "a statement that opens a stream must be executed on its own");
  return true;
}

/*
 * ux_stream_give_up_after_error () - Drop the stream a failing statement opened
 *
 * It was opened for the transfer that follows, and an error reply means that transfer never comes. No statement
 * runs while a stream is open (ux_stream_admits_request), so one open here is this statement's.
 */
static void
ux_stream_give_up_after_error (void)
{
  if (stream_from_is_open ())
    {
      (void) stream_from_abort ();
      stream_Deferred_auto_commit = false;
      stream_Log.open = false;
    }
}

static int
ux_stream_error (int err_code, T_NET_BUF * net_buf)
{
  errors_in_transaction++;
  err_code = ERROR_INFO_SET (err_code, DBMS_ERROR_INDICATOR);
  NET_BUF_ERR_SET (net_buf);
  return err_code;
}

/*
 * ux_stream_init () - Open a stream session the driver asked for directly
 *   final(in): CAS_STREAM_FLAG_FINAL -- data is the whole value, and the reply is END's
 *   auto_commit(in): the connection runs in auto-commit (CAS_STREAM_FLAG_AUTO_COMMIT)
 *   data(in), data_len(in): the first chunk, or none
 *
 * The statement path does not come through here: a statement that opens a
 * stream defers its own auto-commit in do_commit_after_execute (), with the
 * mode that statement ran in. A driver-opened stream has no such statement, so
 * what END owes is settled here instead -- from the kind's own answer, which
 * the open reply carries, and the mode the driver sent.
 */
int
ux_stream_init (int stream_kind, char *config, int config_len, bool final, bool auto_commit, char *data, int data_len,
		T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  int err_code;
  INT64 count = 0;
  bool ends_unit_of_work = false;
  bool auto_commit_owed;

  /* the server cannot tell a driver's open from a statement's, so the client half answers who may open the kind */
  err_code = stream_kind_client_check_driver_open (stream_kind);
  if (err_code < 0)
    {
      ux_stream_refused_before_server ();
      return ux_stream_error (err_code, net_buf);
    }
  err_code = stream_kind_client_authorize (stream_kind, config, config_len);
  if (err_code < 0)
    {
      /* the check may have read and locked classes; in auto-commit nothing else ends that, unless something the
       * client still holds keeps the transaction */
      if (auto_commit && !stream_from_holds_download () && !hm_has_result_tied_to_tran ())
	{
	  req_info->need_auto_commit = TRAN_AUTOROLLBACK;
	}
      return ux_stream_error (err_code, net_buf);
    }
  if (stream_from_is_open ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1,
	      "a stream session is already active on this connection");
      return ux_stream_error (ER_STREAM_INVALID_USE, net_buf);
    }

  ux_stream_log_open (stream_kind);
  ux_stream_log_chunk (data_len);
  err_code = stream_from_init (stream_kind, config, config_len, final ? STREAM_FLAG_FINAL : 0, data, data_len,
			       &count, &ends_unit_of_work);
  auto_commit_owed = (ends_unit_of_work && auto_commit);
  if (!ends_unit_of_work && !(err_code == NO_ERROR && final))
    {
      /* an upload, or an open refused before it did anything */
      stream_Status_before_upload = stream_Status_before_request;
      if (err_code < 0)
	{
	  ux_stream_give_up_upload ();
	}
    }
  if (err_code < 0)
    {
      ux_stream_log_end (false, err_code, 0);
      /* the open, or a first chunk it carried, may already have put work into the transaction */
      if (auto_commit_owed)
	{
	  req_info->need_auto_commit = TRAN_AUTOROLLBACK;
	}
      return ux_stream_error (err_code, net_buf);
    }

  net_buf_cp_int (net_buf, 0, NULL);
  if (final)
    {
      ux_stream_log_end (false, NO_ERROR, count);
      if (auto_commit_owed)
	{
	  req_info->need_auto_commit = TRAN_AUTOCOMMIT;
	}
      net_buf_cp_bigint (net_buf, count, NULL);
    }
  else
    {
      stream_Deferred_auto_commit = auto_commit_owed;
    }

  return 0;
}

/*
 * ux_stream_settle_given_up () - Settle what an upload given up owes, as a rollback: what it flushed must not stay
 *   auto_commit_owed(in): the auto-commit its statement, or the driver, deferred to END
 */
static void
ux_stream_settle_given_up (bool auto_commit_owed, T_REQ_INFO * req_info)
{
  bool release_owed = stream_Release_commit_owed;

  stream_Release_commit_owed = false;
  if (auto_commit_owed || (release_owed && !stream_from_holds_download () && !hm_has_result_tied_to_tran ()))
    {
      req_info->need_auto_commit = TRAN_AUTOROLLBACK;
    }
}

int
ux_stream_send_data (char *data, int data_len, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  int err_code;

  ux_stream_log_chunk (data_len);
  err_code = stream_from_send_data (data, data_len);
  if (err_code < 0)
    {
      ux_stream_give_up_upload ();
      ux_stream_log_end (false, err_code, 0);

      /* the server dropped the session on the failed chunk, so the statement that opened the stream ends here */
      ux_stream_settle_given_up (stream_Deferred_auto_commit, req_info);
      stream_Deferred_auto_commit = false;

      return ux_stream_error (err_code, net_buf);
    }

  net_buf_cp_int (net_buf, 0, NULL);
  return 0;
}

/*
 * ux_stream_end () - End the stream, after a last chunk if the driver sent one with CAS_STREAM_FLAG_FINAL
 */
int
ux_stream_end (char *data, int data_len, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  int err_code;
  INT64 count = 0;
  bool auto_commit_owed;

  /* The statement that opened the stream deferred its auto-commit to here; it
   * is owed only if that statement ran in auto-commit mode. */
  auto_commit_owed = stream_Deferred_auto_commit;
  stream_Deferred_auto_commit = false;

  ux_stream_log_chunk (data_len);
  err_code = stream_from_end (&count, data, data_len);
  if (err_code < 0)
    {
      ux_stream_give_up_upload ();
    }
  stream_Status_before_upload = -1;
  ux_stream_log_end (false, err_code, count);
  if (err_code < 0)
    {
      ux_stream_settle_given_up (auto_commit_owed, req_info);
      return ux_stream_error (err_code, net_buf);
    }

  /* a release's commit goes with this one, or with that of the statement that uses the bytes in this transaction */
  stream_Release_commit_owed = false;
  if (auto_commit_owed)
    {
      req_info->need_auto_commit = TRAN_AUTOCOMMIT;
    }

  /* first field is the result code, as every other CAS reply has it; the
   * binding's count or the issued handle follows, 64-bit */
  net_buf_cp_int (net_buf, NO_ERROR, NULL);
  net_buf_cp_bigint (net_buf, count, NULL);
  return 0;
}

/*
 * ux_stream_abort () - Give up on the stream without ending it
 *
 * Settled as a failed chunk is (ux_stream_settle_given_up ()).
 */
int
ux_stream_abort (T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  int err_code;
  bool auto_commit_owed;

  ux_stream_give_up_upload ();
  auto_commit_owed = stream_Deferred_auto_commit;
  stream_Deferred_auto_commit = false;

  err_code = stream_from_abort ();
  ux_stream_log_end (true, err_code, 0);

  ux_stream_settle_given_up (auto_commit_owed, req_info);

  if (err_code < 0)
    {
      return ux_stream_error (err_code, net_buf);
    }

  net_buf_cp_int (net_buf, NO_ERROR, NULL);
  return 0;
}

/*
 * ux_stream_settle_release () - Pay the auto-commit a download deferred, if its release was the last tie
 *   err_code(in): the error the request ended with, or 0
 *
 * As a commit, a failed read included: a read writes nothing, and what the commit carries is the work of
 * statements the client was told had finished. While an upload is open it is owed to the upload's close. A
 * transaction the server already rolled back owes nothing, and the rollback is what brings this connection in line
 * with it.
 */
static void
ux_stream_settle_release (bool auto_commit, int err_code, T_REQ_INFO * req_info)
{
  if (ER_IS_ABORTED_DUE_TO_DEADLOCK (err_code) || ER_IS_SERVER_DOWN_ERROR (err_code))
    {
      /* the rollback ended an upload open beside the download too, and the commit it deferred is paid back as a
       * rollback; left set, it would roll back the transaction of a later ABORT or END */
      if (auto_commit || stream_Deferred_auto_commit)
	{
	  req_info->need_auto_commit = TRAN_AUTOROLLBACK;
	}
      ux_stream_reset ();
      return;
    }

  if (!auto_commit)
    {
      return;
    }

  if (stream_from_holds_download () || hm_has_result_tied_to_tran ())
    {
      return;
    }
  if (stream_from_is_open ())
    {
      stream_Release_commit_owed = true;
    }
  else
    {
      req_info->need_auto_commit = TRAN_AUTOCOMMIT;
    }
}

/* what a read request asked of the core, and what the core's reply means to the driver */
static int
ux_stream_server_read_flags (char flags)
{
  return (flags & CAS_STREAM_FLAG_RELEASE_AT_EOF) ? STREAM_FLAG_RELEASE_AT_EOF : 0;
}

static int
ux_stream_driver_read_flags (int reply_flags)
{
  return ((reply_flags & STREAM_FLAG_EOF) ? CAS_STREAM_FLAG_EOF : 0)
    | ((reply_flags & STREAM_FLAG_RELEASED) ? CAS_STREAM_FLAG_RELEASED : 0);
}

/*
 * ux_stream_read_open () - Open a download the driver asked for
 *   first_max(in): the bytes of the first piece; 0 opens only
 *   flags(in): CAS_STREAM_FLAG_RELEASE_AT_EOF, CAS_STREAM_FLAG_AUTO_COMMIT
 */
int
ux_stream_read_open (int stream_kind, char *config, int config_len, int first_max, char flags, T_NET_BUF * net_buf,
		     T_REQ_INFO * req_info)
{
  int err_code;
  INT64 handle = 0;
  char *buffer = NULL;
  int nread = 0;
  int reply_flags = 0;

  if (first_max < 0)
    {
      ux_stream_refused_before_server ();
      err_code = ERROR_INFO_SET (CAS_ER_ARGS, CAS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return err_code;
    }
  first_max = MIN (first_max, STREAM_READ_MAX_CHUNK);

  /* the client library runs the kind's authorize in stream_from_read_open () */
  err_code = stream_kind_client_check_driver_open (stream_kind);
  if (err_code < 0)
    {
      ux_stream_refused_before_server ();
      return ux_stream_error (err_code, net_buf);
    }

  if (first_max > 0)
    {
      buffer = (char *) MALLOC (first_max);
      if (buffer == NULL)
	{
	  ux_stream_refused_before_server ();
	  err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
	  NET_BUF_ERR_SET (net_buf);
	  return err_code;
	}
    }

  /* the download reads in the transaction, and its commit waits while the upload is open (ux_stream_settle_release):
   * giving the upload up must not take the connection out of it */
  if (stream_Status_before_upload != -1)
    {
      stream_Status_before_upload = CON_STATUS_IN_TRAN;
    }

  err_code = stream_from_read_open (stream_kind, config, config_len, first_max, ux_stream_server_read_flags (flags),
				    &handle, buffer, &nread, &reply_flags);
  if (err_code < 0)
    {
      FREE_MEM (buffer);
      /* the open may have started the transaction it failed in */
      ux_stream_settle_release ((flags & CAS_STREAM_FLAG_AUTO_COMMIT) != 0, err_code, req_info);
      return ux_stream_error (err_code, net_buf);
    }

  net_buf_cp_int (net_buf, 0, NULL);
  net_buf_cp_bigint (net_buf, handle, NULL);
  net_buf_cp_int (net_buf, nread, NULL);
  net_buf_cp_int (net_buf, ux_stream_driver_read_flags (reply_flags), NULL);
  if (nread > 0)
    {
      net_buf_cp_str (net_buf, buffer, nread);
    }
  FREE_MEM (buffer);

  /* a value read in one call left no handle, so nothing ties the transaction it was read in */
  if (reply_flags & STREAM_FLAG_RELEASED)
    {
      ux_stream_settle_release ((flags & CAS_STREAM_FLAG_AUTO_COMMIT) != 0, 0, req_info);
    }

  return 0;
}

/*
 * ux_internal_lob_read () - Read small internal LOB values the driver names by their locators
 *   locator_args(in): count request arguments, each a locator
 *   reply: 0, then for each value its size (int) and bytes; -1 and no bytes for a value the driver must read with
 *          STREAM_READ_OPEN (internal_lob_read_values ()), as for each past INTERNAL_LOB_READ_MAX_COUNT
 */
int
ux_internal_lob_read (int count, void **locator_args, bool auto_commit, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  /* zeroed, so that GCC 14 does not report them as uninitialized (-Wmaybe-uninitialized) */
  const char **locators = (const char **) calloc (count, sizeof (char *));
  int *locator_lens = (int *) calloc (count, sizeof (int));
  int *sizes = (int *) MALLOC (count * sizeof (int));
  char *contents = NULL;
  const char *content;
  int err_code;

  if (locators == NULL || locator_lens == NULL || sizes == NULL)
    {
      ux_stream_refused_before_server ();
      err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      goto end;
    }
  for (int i = 0; i < count; i++)
    {
      char *locator;

      net_arg_get_str (&locator, &locator_lens[i], locator_args[i]);
      locators[i] = locator;
    }

  /* as in ux_stream_read_open (): this reads in the transaction too */
  if (stream_Status_before_upload != -1)
    {
      stream_Status_before_upload = CON_STATUS_IN_TRAN;
    }

  for (int i = INTERNAL_LOB_READ_MAX_COUNT; i < count; i++)
    {
      sizes[i] = -1;
    }
  err_code = internal_lob_read_values (MIN (count, INTERNAL_LOB_READ_MAX_COUNT), locators, locator_lens, &contents,
				       sizes);
  if (err_code < 0)
    {
      ux_stream_settle_release (auto_commit, err_code, req_info);
      err_code = ux_stream_error (err_code, net_buf);
      goto end;
    }

  net_buf_cp_int (net_buf, 0, NULL);
  content = contents;
  for (int i = 0; i < count; i++)
    {
      net_buf_cp_int (net_buf, sizes[i], NULL);
      if (sizes[i] > 0)
	{
	  net_buf_cp_str (net_buf, content, sizes[i]);
	  content += sizes[i];
	}
    }
  ux_stream_settle_release (auto_commit, 0, req_info);

end:
  FREE_MEM (locators);
  FREE_MEM (locator_lens);
  FREE_MEM (sizes);
  FREE_MEM (contents);
  return err_code;
}

/*
 * ux_stream_read () - Read the next piece of a download
 *   flags(in): CAS_STREAM_FLAG_RELEASE_AT_EOF, CAS_STREAM_FLAG_AUTO_COMMIT
 *
 * A handle the CAS does not hold is gone from the server too, as ux_stream_release () assumes.
 */
int
ux_stream_read (INT64 handle, int max, char flags, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  int err_code;
  char *buffer;
  int nread = 0;
  int reply_flags = 0;
  bool auto_commit = (flags & CAS_STREAM_FLAG_AUTO_COMMIT) != 0;

  if (max <= 0)
    {
      ux_stream_refused_before_server ();
      err_code = ERROR_INFO_SET (CAS_ER_ARGS, CAS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return err_code;
    }
  if (!stream_from_holds_handle (handle))
    {
      ux_stream_refused_before_server ();
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_NOT_OPEN, 1, "unknown stream handle");
      return ux_stream_error (ER_STREAM_NOT_OPEN, net_buf);
    }
  max = MIN (max, STREAM_READ_MAX_CHUNK);

  buffer = (char *) MALLOC (max);
  if (buffer == NULL)
    {
      ux_stream_refused_before_server ();
      err_code = ERROR_INFO_SET (CAS_ER_NO_MORE_MEMORY, CAS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return err_code;
    }

  err_code = stream_from_read (handle, buffer, max, ux_stream_server_read_flags (flags), &nread, &reply_flags);
  if ((reply_flags & STREAM_FLAG_RELEASED) || ER_IS_ABORTED_DUE_TO_DEADLOCK (err_code))
    {
      ux_stream_settle_release (auto_commit, err_code, req_info);
    }
  if (err_code < 0)
    {
      FREE_MEM (buffer);
      return ux_stream_error (err_code, net_buf);
    }

  net_buf_cp_int (net_buf, 0, NULL);
  net_buf_cp_int (net_buf, nread, NULL);
  net_buf_cp_int (net_buf, ux_stream_driver_read_flags (reply_flags), NULL);
  if (nread > 0)
    {
      net_buf_cp_str (net_buf, buffer, nread);
    }
  FREE_MEM (buffer);

  return 0;
}

/*
 * ux_stream_release () - Release a download the driver holds
 *
 * A handle the CAS does not hold is released already, which is not an error.
 */
int
ux_stream_release (INT64 handle, bool auto_commit, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  int err_code = NO_ERROR;

  if (stream_from_holds_handle (handle))
    {
      err_code = stream_from_release (handle);
      ux_stream_settle_release (auto_commit, err_code, req_info);
    }

  if (err_code < 0)
    {
      return ux_stream_error (err_code, net_buf);
    }

  net_buf_cp_int (net_buf, 0, NULL);
  return 0;
}
