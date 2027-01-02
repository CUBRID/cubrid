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
 * pl_executor.hpp
 */

#ifndef _PL_EXECUTOR_HPP_
#define _PL_EXECUTOR_HPP_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "pl_execution_stack_context.hpp"
#include "pl_signature.hpp"
#include "pl_session.hpp"

// forward definitions
struct regu_variable_list_node;

namespace cubpl
{
  struct invoke_java : public cubpacking::packable_object
  {
    invoke_java () = delete;
    invoke_java (int tran_id, const pl_signature *sig, bool tc, bool no_sql);

    void pack (cubpacking::packer &serializator) const override;
    void unpack (cubpacking::unpacker &deserializator) override;
    size_t get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const override;

    int tran_id;

    pl_str signature { pl_heap_id () };
    pl_str compile_id { pl_heap_id () };
    pl_str auth { pl_heap_id () };
    int lang;
    int num_args;
    pl_vec<int> arg_mode { pl_heap_id () };
    pl_vec<int> arg_type { pl_heap_id () };
    int result_type;

    bool transaction_control; // TODO: wrap it with proper structs
    /* This invocation may not use the server-side default connection. Told to the PL server so it
     * refuses jdbc:default:connection outright, before a Connection object exists: that object is
     * cached per session (Context), so concurrent px workers would otherwise share one and
     * corrupt its state. The server-side callback guard remains the backstop. */
    bool no_server_side_sql;
  };

  class executor
  {
    public:
      executor () = delete; // Not DefaultConstructible
      executor (const pl_signature &sig);

      executor (executor &&other) = delete; // Not MoveConstructible
      executor (const executor &copy) = delete; // Not CopyConstructible

      executor &operator= (executor &&other) = delete; // Not MoveAssignable
      executor &operator= (const executor &copy) = delete; // Not CopyAssignable

      ~executor ();

      // args
      int fetch_args_peek (regu_variable_list_node *val_list_p, VAL_DESCR *val_desc_p, OID *obj_oid_p,
			   QFILE_TUPLE_RECORD *tplrec, int num_default_args); // QUERY
      int fetch_args_peek (pl_vec <std::reference_wrapper <DB_VALUE>> args); // CALL

      // execute
      int execute (DB_VALUE &value);

      // getter
      pl_vec <DB_VALUE> &get_out_args ();
      execution_stack *get_stack ();

    private:
      execution_stack *m_stack = nullptr;
      const pl_signature &m_sig;	// read-only: px workers share the caller's signature

      pl_vec <std::reference_wrapper <DB_VALUE>> m_args { pl_heap_id () };
      pl_vec <DB_VALUE> m_out_args { pl_heap_id () };

      // the rights of the callers of the routines this one called directly (see callback_change_exec_rights ())
      pl_vec <pl_str> m_caller_auths { pl_heap_id () };

      // check
      int check_unsupported_dbtype ();
      bool is_supported_dbtype (const DB_VALUE &val);

      void handle_type_resultset (DB_VALUE &returnval);

      // command handling
      int request_invoke_command ();
      int response_invoke_command (DB_VALUE &value);

      int response_result (int code, DB_VALUE &returnval);
      int response_callback_command ();

      int callback_change_exec_rights (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_get_db_parameter (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_prepare (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_execute (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_fetch (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_oid_get (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_oid_put (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_oid_cmd (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_collection_cmd (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_make_outresult (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_get_generated_keys (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_end_transaction (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_change_auth_rights (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_get_code_attr (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_get_code_by_name (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_check_execute_auth (cubthread::entry &thread_ref, packing_unpacker &unpacker);
      int callback_set_pl_session_param (cubthread::entry &thread_ref, packing_unpacker &unpacker);
  };
}

#endif
