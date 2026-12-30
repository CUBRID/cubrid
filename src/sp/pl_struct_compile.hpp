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

//
// pl_struct_compile.hpp - define structures used by method feature
//

#ifndef _PL_STRUCT_COMPILE_HPP_
#define _PL_STRUCT_COMPILE_HPP_

#include "mem_block.hpp"
#include "packer.hpp"
#include "packable_object.hpp"
#include "method_struct_query.hpp"

#include <vector>
#include <string>
#include <algorithm>
#include <memory>

#define PLCSQL_COMPILE_TYPE_SP          (1)
#define PLCSQL_COMPILE_TYPE_PKG_SPEC    (2)
#define PLCSQL_COMPILE_TYPE_PKG_BODY    (3)

// Stored Procedure related
namespace cubpl
{
  using namespace std;

  struct pkg_var;           // package variable
  struct pkg_exception;     // package exception
  struct pkg_cursor;        // package cursor
  struct pkg_sp;            // package stored procedure
  struct pkg_rec_type;      // package record type

  struct pl_parameter_info;
  struct plcsql_dependency;
  struct plcsql_correlation_use;

  struct EXPORT_IMPORT plcsql_compile_request : public cubpacking::packable_object
  {
    plcsql_compile_request ();

    int type;   // PLCSQL_COMPILE_TYPE_...
    pl_str code { pl_heap_id () };
    pl_str body_code { pl_heap_id () };
    pl_str owner { pl_heap_id () };
    pl_str mode { pl_heap_id () }; /* for debugging : compile configs such as verbose */

    /* lines before the code of the user, which the compiler subtracts from the lines it reports */
    int line_offset;

    /*
     * Correlation names of a trigger, such as obj and new, declared as records at the top of
     * the procedure. When it is not empty, the compiler only checks the code and reports
     * the fields of the names it reads.
     */
    pl_vec <pl_str> correlation_names { pl_heap_id () };

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;
  };

  struct EXPORT_IMPORT plcsql_compile_response : public cubpacking::packable_object
  {
    plcsql_compile_response ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    int err_code;
    int err_line;
    int err_column;
    pl_str err_msg { pl_heap_id () };

    int type;   // PLCSQL_COMPILE_TYPE_...

    // common to sp and package spec
    pl_str class_name { pl_heap_id () };
    pl_str compile_id { pl_heap_id () };
    pl_str compiled_code { pl_heap_id () };
    pl_vec <plcsql_dependency> dependencies { pl_heap_id () };

    // only for package spec
    pl_vec <pkg_sp> sp { pl_heap_id () };
    pl_vec <pkg_var> var { pl_heap_id () };
    pl_vec <pkg_exception> exception { pl_heap_id () };
    pl_vec <pkg_cursor> cursor { pl_heap_id () };
    pl_vec <pkg_rec_type> rec_type { pl_heap_id () };

    // only for sp
    pl_str java_signature { pl_heap_id () };
    int sql_data_access;
    // filled only when the request has correlation_names
    pl_vec <plcsql_correlation_use> correlation_uses { pl_heap_id () };
  };

  struct EXPORT_IMPORT plcsql_dependency: public cubpacking::packable_object
  {
    plcsql_dependency ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    int obj_type;       // TODO: use predefined enum
    pl_str obj_uniq_name { pl_heap_id () };
  };

  /* a field of a correlation name the code reads, such as qty of :obj.qty */
  struct EXPORT_IMPORT plcsql_correlation_use: public cubpacking::packable_object
  {
    plcsql_correlation_use ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    pl_str name { pl_heap_id () };
    pl_str field { pl_heap_id () };
  };

  struct EXPORT_IMPORT sql_semantics : public cubpacking::packable_object
  {
    sql_semantics ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    int idx;
    int sql_type;
    int has_table_access;
    pl_str rewritten_query { pl_heap_id () };

    pl_vec <cubmethod::column_info> columns { pl_heap_id () };
    pl_vec <pl_parameter_info> hvs { pl_heap_id () };
    pl_vec <pl_str> into_vars { pl_heap_id () };
    pl_vec <plcsql_dependency> dependencies { pl_heap_id () };
  };

  struct EXPORT_IMPORT sql_semantics_request : public cubpacking::packable_object
  {
    sql_semantics_request ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    int code;
    pl_vec <pl_str> sqls { pl_heap_id () };
  };

  struct EXPORT_IMPORT sql_semantics_response : public cubpacking::packable_object
  {
    sql_semantics_response () = default;

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    pl_vec <sql_semantics> semantics { pl_heap_id () };
  };

  struct EXPORT_IMPORT pl_parameter_info : public cubpacking::packable_object
  {
    pl_parameter_info ();
    ~pl_parameter_info ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    int mode; // TODO: 0 - Unknown, 1 - IN, 2 - OUT, 3 - IN/OUT
    pl_str name { pl_heap_id () };

    int type;
    int precision;
    int scale;
    int charset;
    int has_default;

    DB_VALUE value; // only for auto parameterized
  };

  enum global_semantics_question_type
  {
    GSQT_PROCEDURE = 1,
    GSQT_FUNCTION = 2,
    GSQT_SERIAL = 3,
    GSQT_ID_TYPE = 4,
  };

  // kind of <qualifier>.<id> in the answer to a GSQT_ID_TYPE question
  enum qualified_id_kind
  {
    QID_TABLE_COLUMN = 0,
    QID_PKG_VAR = 1,	// package variable or constant
  };

  struct EXPORT_IMPORT global_semantics_question : public cubpacking::packable_object
  {
    global_semantics_question () = default;

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    int type;
    pl_str name { pl_heap_id () }; // procedure, function, serial, column
  };

  struct EXPORT_IMPORT global_semantics_request : public cubpacking::packable_object
  {
    global_semantics_request ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    int code;
    pl_vec <global_semantics_question> qsqs { pl_heap_id () };
  };

  struct EXPORT_IMPORT global_semantics_response_common : public cubpacking::packable_object
  {
    global_semantics_response_common ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    int idx;
    int err_id;
    pl_str err_msg { pl_heap_id () };
  };

  struct EXPORT_IMPORT global_semantics_response_udpf : public global_semantics_response_common
  {
    global_semantics_response_udpf ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    pl_parameter_info ret;
    pl_vec <pl_parameter_info> args { pl_heap_id () };
    pl_str target_class { pl_heap_id () }; // generated Java class name of the resolved SP/package member
    pl_str unique_name { pl_heap_id () };  // canonical unique_name of the resolved routine, used for the runtime EXECUTE check
  };

  struct EXPORT_IMPORT global_semantics_response_serial : public global_semantics_response_common
  {
    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;
  };

  struct EXPORT_IMPORT global_semantics_response_id_type : public global_semantics_response_common
  {
    global_semantics_response_id_type ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    cubmethod::type_info t_info;
    int qid_kind;	// qualified_id_kind
  };

  struct EXPORT_IMPORT global_semantics_response : public cubpacking::packable_object
  {
    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    pl_vec <std::shared_ptr<global_semantics_response_common>> qs { pl_heap_id () };
  };

// Package related

  struct EXPORT_IMPORT pkg_sp_arg : public cubpacking::packable_object
  {
    pkg_sp_arg ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    pl_str name { pl_heap_id () };
    int data_type;  // NOTE: no prec and scale. SP parameters cannot have prec and scale
    int mode;
    pl_str default_value { pl_heap_id () };
    pl_str comment { pl_heap_id () };
  };

  struct EXPORT_IMPORT pkg_sp : public cubpacking::packable_object
  {
    pkg_sp ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    pl_str java_signature { pl_heap_id () };
    pl_str name { pl_heap_id () };
    int type;   // procedure or function
    int return_type;  // NOTE: no prec and scale. SP return types cannot have prec and scale
    int directive;
    int sql_data_access;
    pl_str comment { pl_heap_id () };
    pl_vec <pkg_sp_arg> args { pl_heap_id () };
  };

  struct EXPORT_IMPORT pkg_var : public cubpacking::packable_object
  {
    pkg_var ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    int data_type;
    int prec;
    int scale;
    int flags;
    pl_str name { pl_heap_id () };
    pl_str comment { pl_heap_id () };
  };

  struct EXPORT_IMPORT pkg_exception : public cubpacking::packable_object
  {
    pkg_exception ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    pl_str name { pl_heap_id () };
    pl_str comment { pl_heap_id () };
  };

  struct EXPORT_IMPORT pkg_cursor : public cubpacking::packable_object
  {
    pkg_cursor ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    pl_str name { pl_heap_id () };
    pl_str record_type { pl_heap_id () };
    pl_str comment { pl_heap_id () };
    pl_vec <pl_str> parameters { pl_heap_id () };
  };

  struct EXPORT_IMPORT pkg_rec_type : public cubpacking::packable_object
  {
    pkg_rec_type ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, size_t start_offset) const override;

    pl_str name { pl_heap_id () };
    pl_str comment { pl_heap_id () };
    pl_vec <pl_str> fields { pl_heap_id () };
  };
}

using PLCSQL_COMPILE_REQUEST = cubpl::plcsql_compile_request;
using PLCSQL_COMPILE_RESPONSE = cubpl::plcsql_compile_response;

#endif //_PL_STRUCT_COMPILE_HPP_
