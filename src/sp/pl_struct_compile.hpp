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

namespace cubpl
{
  struct pl_parameter_info;
  struct plcsql_dependency;
  struct plcsql_correlation_use;

  struct EXPORT_IMPORT compile_request : public cubpacking::packable_object
  {
    compile_request ();

    std::string code;
    std::string owner;
    std::string mode; /* for debugging : compile configs such as verbose */

    /* lines before the code of the user, which the compiler subtracts from the lines it reports */
    int line_offset;

    /*
     * Correlation names of a trigger, such as obj and new, declared as records at the top of
     * the procedure. When it is not empty, the compiler only checks the code and reports
     * the fields of the names it reads.
     */
    std::vector <std::string> correlation_names;

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;
  };

  struct EXPORT_IMPORT compile_response : public cubpacking::packable_object
  {
    compile_response ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    int err_code;
    int err_line;
    int err_column;
    std::string err_msg;

    std::string translated_code;
    std::string register_stmt;
    std::string class_name;
    std::string java_signature;
    int sql_data_access;

    int compiled_type;
    std::string compiled_code;

    std::vector <plcsql_dependency> dependencies;
    /* filled when the request has correlation_names */
    std::vector <plcsql_correlation_use> correlation_uses;
  };

  struct EXPORT_IMPORT plcsql_dependency: public cubpacking::packable_object
  {

    plcsql_dependency ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    int obj_type;       // TODO: use predefined enum
    std::string obj_uniq_name;
  };

  /* a field of a correlation name the code reads, such as qty of :obj.qty */
  struct EXPORT_IMPORT plcsql_correlation_use: public cubpacking::packable_object
  {
    plcsql_correlation_use ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    std::string name;
    std::string field;
  };

  struct EXPORT_IMPORT sql_semantics : public cubpacking::packable_object
  {
    sql_semantics ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    int idx;
    int sql_type;
    int has_table_access;
    std::string rewritten_query;

    std::vector <cubmethod::column_info> columns;
    std::vector <pl_parameter_info> hvs;
    std::vector <std::string> into_vars;
    std::vector <plcsql_dependency> dependencies;
  };

  struct EXPORT_IMPORT sql_semantics_request : public cubpacking::packable_object
  {
    sql_semantics_request ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    int code;
    std::vector <std::string> sqls;
  };

  struct EXPORT_IMPORT sql_semantics_response : public cubpacking::packable_object
  {
    sql_semantics_response () = default;

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    std::vector <sql_semantics> semantics;
  };

  struct EXPORT_IMPORT pl_parameter_info : public cubpacking::packable_object
  {
    pl_parameter_info ();
    ~pl_parameter_info ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    int mode; // TODO: 0 - Unknown, 1 - IN, 2 - OUT, 3 - IN/OUT
    std::string name;

    int type;
    int precision;
    int scale;
    int charset;
    int has_default;

    DB_VALUE value; // only for auto parameterized
  };

  struct EXPORT_IMPORT global_semantics_question : public cubpacking::packable_object
  {
    global_semantics_question () = default;

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    int type;
    std::string name; // procedure, function, serial, column
  };

  struct EXPORT_IMPORT global_semantics_request : public cubpacking::packable_object
  {
    global_semantics_request ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    int code;
    std::vector <global_semantics_question> qsqs;
  };

  struct EXPORT_IMPORT global_semantics_response_common : public cubpacking::packable_object
  {
    global_semantics_response_common ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    int idx;
    int err_id;
    std::string err_msg;
  };

  struct EXPORT_IMPORT global_semantics_response_udpf : public global_semantics_response_common
  {
    global_semantics_response_udpf ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    pl_parameter_info ret;
    std::vector <pl_parameter_info> args;
  };

  struct EXPORT_IMPORT global_semantics_response_serial : public global_semantics_response_common
  {
    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;
  };

  struct EXPORT_IMPORT global_semantics_response_column : public global_semantics_response_common
  {
    global_semantics_response_column ();

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    cubmethod::column_info c_info;
  };

  struct EXPORT_IMPORT global_semantics_response : public cubpacking::packable_object
  {
    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    std::vector <std::shared_ptr<global_semantics_response_common>> qs;
  };
}

using PLCSQL_COMPILE_REQUEST = cubpl::compile_request;
using PLCSQL_COMPILE_RESPONSE = cubpl::compile_response;

#endif //_PL_STRUCT_COMPILE_HPP_
