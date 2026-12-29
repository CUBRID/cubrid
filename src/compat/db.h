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
 * db.h - Stubs for the SQL interface layer.
 */

#ifndef _DB_H_
#define _DB_H_

#ident "$Id$"

#include "config.h"

#include <limits.h>
#include <stdio.h>
#include "error_manager.h"
#include "intl_support.h"
#include "db_date.h"
#include "object_domain.h"
#include "trigger_manager.h"
#include "dbi.h"
#include "parser.h"
#include "log_comm.h"
#include "dbtype_def.h"
#include "db_admin.h"
#include "db_multi_threads_connections.h"

/* GLOBAL STATE */
#define DB_CONNECTION_STATUS_NOT_CONNECTED      0
#define DB_CONNECTION_STATUS_CONNECTED          1
#define DB_CONNECTION_STATUS_RESET              -1
#if defined (SERVER_MODE)
/* The folded server keeps the client half's connection state per session
 * (client_session_context), reached through the calling thread's bracket. */
// *INDENT-OFF*
struct db_qres_alloc_resource
{
  int free_qres_cnt = 0;
  int max_qres_cnt = 0;
  DB_QUERY_RESULT *free_qres_list = NULL;
};

/* db_query.c: the query results of the session (its commit ends them) */
struct db_qres_table
{
  int qres_cnt = 0;
  int qres_closed_cnt = 0;
  int entry_cnt = 0;
  DB_QUERY_RESULT **qres_list = NULL;
  db_qres_alloc_resource alloc_res;
};

struct db_cl_context
{
  int connect_status = DB_CONNECTION_STATUS_NOT_CONNECTED;
  SESSION_ID session_id = DB_EMPTY_SESSION;
  char session_secret[SESSION_SECRET_SIZE] = {};
  bool keep_session = false;
  int row_count = DB_ROW_COUNT_NOT_SET;
  char database_name[DB_MAX_IDENTIFIER_LENGTH + 1] = {};
  char program_name[PATH_MAX] = {};
  char client_ip_addr[16] = {};
  int client_type = 1;		/* DB_CLIENT_TYPE_DEFAULT (db_client_type.hpp) */
  int disable_modifications = 0;	/* what db_Disable_modifications was to a client process */
  CUBRID_STMT_TYPE client_statement_type = CUBRID_STMT_NONE;
  int is_doing_end_session = -1;
  db_qres_table qres_table;
  char *execution_plan = NULL;
  int execution_plan_length = -1;
  struct db_session *kept_trees = NULL;
  unsigned int compile_env_version = 0;
};
// *INDENT-ON*

extern struct db_cl_context *csc_db (void);
/* db_Connect_status outside a bracket (a server thread) is the server's own */
extern int *csc_db_connect_status (void);

#define db_Connect_status (*csc_db_connect_status ())
#define db_Session_id (csc_db ()->session_id)
#else /* SERVER_MODE */
extern CUB_THREAD_LOCAL int db_Connect_status;
extern CUB_THREAD_LOCAL SESSION_ID db_Session_id;
#endif /* !SERVER_MODE */

#if !defined(_DB_DISABLE_MODIFICATIONS_)
#define _DB_DISABLE_MODIFICATIONS_
extern CUB_THREAD_LOCAL int db_Disable_modifications;
#endif /* _DB_DISABLE_MODIFICATIONS_ */

/* The gate of the db_ entry points: a client's own (a read-only client type, read_only, a builtin method call in
 * progress).  A session of the folded server has its own, as a CAS process had; db_Disable_modifications there
 * is the server's (logtb_disable_update), which the transaction's gate is seeded from. */
#if defined (SERVER_MODE)
#define db_Client_disable_modifications (csc_db ()->disable_modifications)
#else
#define db_Client_disable_modifications db_Disable_modifications
#endif

#if defined (SERVER_MODE)
#define db_Database_name (csc_db ()->database_name)
#define db_Program_name (csc_db ()->program_name)
#else
extern char db_Database_name[];
extern char db_Program_name[];
#endif

/* MACROS FOR ERROR CHECKING */
/* These should be used at the start of every db_ function so we can check
   various validations before executing. */

/* CHECK CONNECT */
#if defined(SERVER_MODE)
#define CHECK_CONNECT_VOID()	/* nothing to do */
#define CHECK_CONNECT_AND_RETURN_EXPR(return_expr_)	/* nothing to do */
#else
#define CHECK_CONNECT_VOID()                                            \
  do {                                                                  \
    if (db_Connect_status != DB_CONNECTION_STATUS_CONNECTED)            \
    {                                                                   \
      er_set(ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_NO_CONNECT, 0);   \
      return;                                                           \
    }                                                                   \
  } while (0)

#define CHECK_CONNECT_AND_RETURN_EXPR(return_expr_)                     \
  do {                                                                  \
    if (db_Connect_status != DB_CONNECTION_STATUS_CONNECTED)            \
    {                                                                   \
      er_set(ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_NO_CONNECT, 0);   \
      return (return_expr_);                                            \
    }                                                                   \
  } while (0)
#endif

#define CHECK_CONNECT_ERROR()     \
  CHECK_CONNECT_AND_RETURN_EXPR((DB_TYPE) ER_OBJ_NO_CONNECT)

#define CHECK_CONNECT_NULL()      \
  CHECK_CONNECT_AND_RETURN_EXPR(NULL)

#define CHECK_CONNECT_ZERO()      \
  CHECK_CONNECT_AND_RETURN_EXPR(0)

#define CHECK_CONNECT_ZERO_TYPE(TYPE)      \
  CHECK_CONNECT_AND_RETURN_EXPR((TYPE)0)

#define CHECK_CONNECT_MINUSONE()  \
  CHECK_CONNECT_AND_RETURN_EXPR(-1)

#define CHECK_CONNECT_FALSE()     \
  CHECK_CONNECT_AND_RETURN_EXPR(false)

/* CHECK MODIFICATION */
#define CHECK_MODIFICATION_VOID()                                            \
  do {                                                                       \
    if (db_Client_disable_modifications) {                                          \
      er_set(ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DB_NO_MODIFICATIONS, 0);   \
      return;                                                                \
    }                                                                        \
  } while (0)

#define CHECK_MODIFICATION_AND_RETURN_EXPR(return_expr_)                     \
  if (db_Client_disable_modifications) {                                            \
    er_set(ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DB_NO_MODIFICATIONS, 0);     \
    return (return_expr_);                                                   \
  }

#define CHECK_MODIFICATION_ERROR()   \
  CHECK_MODIFICATION_AND_RETURN_EXPR(ER_DB_NO_MODIFICATIONS)

#define CHECK_MODIFICATION_NULL()   \
  CHECK_MODIFICATION_AND_RETURN_EXPR(NULL)

#define CHECK_MODIFICATION_MINUSONE() \
  CHECK_MODIFICATION_AND_RETURN_EXPR(-1)

#ifndef CHECK_MODIFICATION_NO_RETURN
#if defined (SA_MODE)
#define CHECK_MODIFICATION_NO_RETURN(error) \
  error = NO_ERROR;
#else /* SA_MODE */
#define CHECK_MODIFICATION_NO_RETURN(error)                                  \
  if (db_Client_disable_modifications) {                                            \
    er_set(ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DB_NO_MODIFICATIONS, 0);     \
    er_log_debug (ARG_FILE_LINE, "db_Disable_modification = %d\n",           \
		  db_Client_disable_modifications);                                  \
    error = ER_DB_NO_MODIFICATIONS;                                          \
  } else {                                                                   \
    error = NO_ERROR;                                                        \
  }
#endif /* !SA_MODE */
#endif /* CHECK_MODIFICATION_NO_RETURN */

#define CHECK_1ARG_RETURN_EXPR(obj, expr)                                      \
  do {                                                                         \
    if((obj) == NULL) {                                                        \
      er_set(ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0); \
      return (expr);                                                           \
    }                                                                          \
  } while (0)

#define CHECK_2ARGS_RETURN_EXPR(obj1, obj2, expr)                              \
  do {                                                                         \
    if((obj1) == NULL || (obj2) == NULL) {                                     \
      er_set(ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0); \
      return (expr);                                                           \
    }                                                                          \
  } while (0)

#define CHECK_3ARGS_RETURN_EXPR(obj1, obj2, obj3, expr)                        \
  do {                                                                         \
    if((obj1) == NULL || (obj2) == NULL || (obj3) == NULL) {                   \
      er_set(ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0); \
      return (expr);                                                           \
    }                                                                          \
  } while (0)

#define CHECK_1ARG_NULL(obj)        \
  CHECK_1ARG_RETURN_EXPR(obj, NULL)

#define CHECK_2ARGS_NULL(obj1, obj2)    \
  CHECK_2ARGS_RETURN_EXPR(obj1,obj2,NULL)

#define CHECK_3ARGS_NULL(obj1, obj2, obj3) \
  CHECK_3ARGS_RETURN_EXPR(obj1,obj2,obj3,NULL)

#define CHECK_1ARG_FALSE(obj)  \
  CHECK_1ARG_RETURN_EXPR(obj,false)

#define CHECK_1ARG_TRUE(obj)   \
  CHECK_1ARG_RETURN_EXPR(obj, true)

#define CHECK_1ARG_ERROR(obj)  \
  CHECK_1ARG_RETURN_EXPR(obj,ER_OBJ_INVALID_ARGUMENTS)

#define CHECK_1ARG_ERROR_WITH_TYPE(obj, TYPE)  \
  CHECK_1ARG_RETURN_EXPR(obj,(TYPE)ER_OBJ_INVALID_ARGUMENTS)

#define CHECK_1ARG_MINUSONE(obj) \
  CHECK_1ARG_RETURN_EXPR(obj,-1)

#define CHECK_2ARGS_ERROR(obj1, obj2)   \
  CHECK_2ARGS_RETURN_EXPR(obj1, obj2, ER_OBJ_INVALID_ARGUMENTS)

#define CHECK_3ARGS_ERROR(obj1, obj2, obj3) \
  CHECK_3ARGS_RETURN_EXPR(obj1, obj2, obj3, ER_OBJ_INVALID_ARGUMENTS)

#define CHECK_1ARG_ZERO(obj)     \
  CHECK_1ARG_RETURN_EXPR(obj, 0)

#define CHECK_1ARG_ZERO_WITH_TYPE(obj1, RETURN_TYPE)     \
  CHECK_1ARG_RETURN_EXPR(obj1, (RETURN_TYPE) 0)

#define CHECK_2ARGS_ZERO(obj1, obj2)    \
  CHECK_2ARGS_RETURN_EXPR(obj1,obj2, 0)

#define CHECK_1ARG_UNKNOWN(obj1)        \
  CHECK_1ARG_RETURN_EXPR(obj1, DB_TYPE_UNKNOWN)

#if defined(SA_MODE)
extern int db_init (const char *program, int print_version, const char *dbname, const char *db_path,
		    const char *vol_path, const char *log_path, const char *lobfile_path,
		    const char *host_name, const bool overwrite, const char *comments, const char *addmore_vols_file,
		    int npages, int desired_pagesize, int log_npages, int desired_log_page_size,
		    const char *lang_charset);
#endif /* SA_MODE */
extern int db_parse_one_statement (DB_SESSION * session);
#ifdef __cplusplus
extern "C"
{
#endif
  extern int parse_one_statement (int state);
#ifdef __cplusplus
}
#endif
extern int db_get_parser_line_col (DB_SESSION * session, int *line, int *col);
extern int db_get_line_of_statement (DB_SESSION * session, int stmt_id);
extern int db_get_line_col_of_1st_error (DB_SESSION * session, DB_QUERY_ERROR * linecol);
extern DB_VALUE *db_get_hostvars (DB_SESSION * session);
extern char **db_get_lock_classes (DB_SESSION * session);
extern void db_drop_all_statements (DB_SESSION * session);
extern PARSER_CONTEXT *db_get_parser (DB_SESSION * session);
extern int db_ensure_server_info (PARSER_CONTEXT * parser, int server_info_bits);
extern int db_get_statement_datetime (DB_VALUE * result_datetime);
extern DB_NODE *db_get_statement (DB_SESSION * session, int id);
extern DB_SESSION *db_make_session_for_one_statement_execution (FILE * file);
extern int db_abort_to_savepoint_internal (const char *savepoint_name);

extern int db_error_code_test (void);

extern const char *db_error_string_test (int level);

#if defined (ENABLE_UNUSED_FUNCTION)
extern void *db_value_eh_key (DB_VALUE * value);
extern int db_value_put_db_data (DB_VALUE * value, const DB_DATA * data);
#endif
extern DB_DATA *db_value_get_db_data (DB_VALUE * value);

extern DB_OBJECT *db_create_internal (DB_OBJECT * obj);
extern DB_OBJECT *db_create_without_defaults (DB_OBJECT * obj);
extern DB_OBJECT *db_create_by_name_internal (const char *name);
extern int db_put_internal (DB_OBJECT * obj, const char *name, DB_VALUE * value);
extern DB_OTMPL *dbt_create_object_internal (DB_OBJECT * classobj, bool is_read_only);
extern int dbt_put_internal (DB_OTMPL * def, const char *name, DB_VALUE * value);
extern int db_dput_internal (DB_OBJECT * obj, DB_ATTDESC * attribute, DB_VALUE * value);
extern int dbt_dput_internal (DB_OTMPL * def, DB_ATTDESC * attribute, DB_VALUE * value);
extern DB_DOMAIN *db_attdesc_domain (DB_ATTDESC * desc);

extern int db_add_super_internal (DB_OBJECT * classobj, DB_OBJECT * super);
extern int db_add_attribute_internal (MOP class_, const char *name, const char *domain, DB_VALUE * default_value,
				      SM_NAME_SPACE name_space);
extern int db_rename_internal (DB_OBJECT * classobj, const char *name, int class_namespace, const char *newname);
extern int db_drop_attribute_internal (DB_OBJECT * classobj, const char *name);
extern DB_SESSION *db_open_buffer_local (const char *buffer);
extern void db_prepared_tree_free_all (void);
extern int db_compile_statement_local (DB_SESSION * session);
extern unsigned int db_compile_environment_version (void);
extern void db_clear_bind_values (DB_SESSION * session);
extern int db_execute_statement_local (DB_SESSION * session, int stmt, DB_QUERY_RESULT ** result);
extern int db_open_buffer_and_compile_first_statement (const char *CSQL_query, DB_QUERY_ERROR * query_error,
						       int include_oid, DB_SESSION ** session, int *stmt_no);
extern int db_compile_and_execute_local (const char *CSQL_query, void *result, DB_QUERY_ERROR * query_error);
extern int db_compile_and_execute_queries_internal (const char *CSQL_query, void *result, DB_QUERY_ERROR * query_error,
						    int include_oid, int execute, bool is_new_statement);
extern int db_execute_internal_query (const char *sql, DB_VALUE * values, int count, DB_QUERY_RESULT ** result);
extern int db_set_system_generated_statement (DB_SESSION * session);
extern void db_close_session_local (DB_SESSION * session);
extern int db_savepoint_transaction_internal (const char *savepoint_name);
extern int db_drop_set_attribute_domain (MOP class_, const char *name, int class_attribute, const char *domain);
extern BTID *db_constraint_index (DB_CONSTRAINT * constraint, BTID * index);

extern int db_col_optimize (DB_COLLECTION * col);

extern int db_get_connect_status (void);
extern void db_set_connect_status (int status);
extern int db_put_otmpl_timestamps (DB_OTMPL * otmpl, bool is_new);
extern int db_put_obj_timestamps (DB_OBJECT * obj, bool is_new);

#endif /* _DB_H_ */
