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

#ifndef _METHOD_QUERY_HPP_
#define _METHOD_QUERY_HPP_

#ident "$Id$"

#if defined (SERVER_MODE)
#error Does not belong to server module
#endif /* SERVER_MODE */

#include <string>
#include <vector>
#include <map>

#include "dbtype.h"
#include "dbtype_def.h"
#include "mem_block.hpp"
#include "method_error.hpp"
#include "method_query_result.hpp"
#include "method_struct_query.hpp"
#include "sp_context_rules.hpp"

namespace cubmethod
{
  /* PREPARE_FLAG, EXEC_FLAG are ported from cas_cci.h */
  enum PREPARE_FLAG
  {
    PREPARE_INCLUDE_OID = 0x01,
    PREPARE_UPDATABLE = 0x02,
    PREPARE_QUERY_INFO = 0x04,
    PREPARE_HOLDABLE = 0x08,
    PREPARE_XASL_CACHE_PINNED = 0x10,
    PREPARE_IN_ONLY_BIND = 0x20, /* custom for method_callback, EXECUTE IMMEDIATE binds IN only */
    PREPARE_CALL = 0x40,
    PREPARE_STATIC_SQL = 0x80 /* custom for method_callback, used by PL/CSQL compiler */
  };

  enum EXEC_FLAG
  {
    EXEC_QUERY_ALL = 0x02,
    EXEC_QUERY_INFO = 0x04,
    EXEC_ONLY_QUERY_PLAN = 0x08,
    EXEC_THREAD = 0x10,
    EXEC_RETURN_GENERATED_KEYS = 0x40
  };

#define CLASS_NAME_PATTERN_MATCH 1
#define ATTR_NAME_PATTERN_MATCH	2

  /*
   * cubmethod::query_handler
   *
   * description
   *
   *
   * how to use
   *
   */
  class EXPORT_IMPORT query_handler
  {
    public:
      query_handler (error_context &ctx, int id);
      ~query_handler ();

      /* request */
      /* kept: a compilation of sql from the statement cache, used instead of compiling it */
      int prepare (std::string sql, int flag, DB_SESSION *kept = NULL);
      int prepare_retry ();
      int prepare_in_new_session (int flag);
      int prepare_compile (const std::string &sql);

      int execute (const execute_request &request);
      get_generated_keys_info generated_keys ();

      void end_qresult ();
      void reset (); /* called after 1 iteration on method scan */

      /* getters */
      bool is_prepared () const;

      int get_id () const;
      std::string get_sql_stmt () const;
      int get_statement_type () const;
      bool is_execute_prepare () const;
      bool is_call_before_sp_ddl () const;
      std::string get_user_name () const;
      bool is_in_only_bind () const;
      int get_prepare_flag () const;

      uint64_t get_query_id () const;

      int get_num_markers ();
      bool get_is_occupied ();
      void set_is_occupied (bool flag);

      /* the compilation for the statement cache to keep, which the handler gives up; NULL when it may not be kept */
      DB_SESSION *release_compilation ();

      TRANID get_tran_id ();
      void set_tran_id (TRANID tid);

      DB_SESSION *get_db_session ();
      DB_QUERY_TYPE *get_column_info ();

      const query_result &get_result ();

      /* Relinquish ownership of the current query result's DB_QUERY_RESULT.
       * Called when the result has been handed off to an out-resultset server handle
       * (ux_make_out_rs), which becomes the sole owner responsible for freeing it.
       * Prevents a double free / dangling free by this handler's deferred end_qresult (). */
      void detach_result_for_out_rs ();

      prepare_info &get_prepare_info ();
      execute_info &get_execute_info ();

      /* set result info */
      void set_prepare_column_list_info (std::vector<column_info> &infos);
      int set_qresult_info (query_result_info &qinfo);

      /* set result info */
      void set_prepare_column_list_info (std::vector<column_info> &infos, query_result &result);
      int set_qresult_info (std::vector<query_result_info> &qinfo);

    protected:
      /* prepare */
      int prepare_query ();
      void prepare_compiled (int stmt_id);
      int prepare_call ();

      /* execute */
      int execute_internal (int flag, int max_col_size, int max_row,
			    const std::vector<DB_VALUE> &bind_values);
      int execute_internal_call (int flag, int max_col_size, int max_row,
				 const std::vector<DB_VALUE> &bind_values, const std::vector<int> &param_modes);

      int set_host_variables (int num_bind, DB_VALUE *value_list);
      bool has_stmt_result_set (char stmt_type);

      /* generated keys */
      int get_generated_keys_client_insert (get_generated_keys_info &info, DB_QUERY_RESULT &qres);
      int get_generated_keys_server_insert (get_generated_keys_info &info, DB_QUERY_RESULT &qres);
      int make_attributes_by_oid_value (get_generated_keys_info &info, const DB_VALUE &oid_val, int tuple_offset);

      /* column info */
      column_info set_column_info (int dbType, int setType, short scale, int prec, char charset, const char *col_name,
				   const char *written_col_name, const char *attr_name,
				   const char *class_name, DB_ATTRIBUTE *attr);

      /* session */
      void close_and_free_session ();

      /* etc */
      void set_dbobj_to_oid (DB_OBJECT *obj, OID *oid);

    private:
      int m_id;
      TRANID m_tid;

      /* user */
      std::string m_user;

      /* error */
      error_context &m_error_ctx;

      /* prepare info */
      std::string m_sql_stmt; /* sql statement literal */
      int m_stmt_type; /* statement type, CUBRID_STMT_TYPE or err_id */
      int m_prepare_flag;
      DB_SESSION *m_session;
      sp_stmt_category m_sp_stmt_category; /* TCL, DDL, DML or other, for sp_check_statement_allowed () */
      bool m_is_prepared;
      bool m_use_plan_cache;
      int m_num_markers; /* # of input markers */
      int m_max_col_size;
      bool m_has_result_set;

      /* statement handler cache */
      bool m_is_occupied; // Is occupied by CUBRIDServerSideStatement

      /* query id */
      uint64_t m_query_id;

      /* of the result columns of the PREPARE, a column untyped there counted only (db_get_column_signature ()) */
      UINT64 m_column_signature;

      /* jsp_sp_ddl_version () at the last compile */
      unsigned int m_sp_ddl_version;

      /* results */
      prepare_info m_prepare_info;
      execute_info m_execute_info;
      prepare_call_info m_prepare_call_info;
      query_result m_query_result;
  };
}		// namespace cubmethod
#endif				/* _METHOD_QUERY_HPP_ */
