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
// method_callback.hpp: implement callback for server-side JDBC's request
//

#ifndef _METHOD_CALLBACK_HPP_
#define _METHOD_CALLBACK_HPP_


#include <unordered_map>
#include <queue>
#include <list>

#include "method_error.hpp"
#include "method_oid_handler.hpp"
#include "method_query_handler.hpp"
#include "method_struct_invoke.hpp"
#include "method_struct_query.hpp"

#include "transaction_cl.h"

#include "packer.hpp"
#include "packable_object.hpp"

namespace cubmethod
{
  /*
   * cubmethod::callback_handler
   *
   * description
   *    This class serves as an entry point to perform CAS functions requested by Server-side JDBC.
   *
   *    * callback_dispatch() is the main public function that performs each function according to the code in the header of the request.
   *    * free_query_handle_all () frees the query handlers at the end of a transaction or a session, and hands the
   *      compilations a lent statement cache may keep to it.
   *
   */

  class EXPORT_IMPORT callback_handler
  {
    public:
      callback_handler (int max_query_handler);
      ~callback_handler ();

      callback_handler (callback_handler &&other) = delete; // Not MoveConstructible
      callback_handler (const callback_handler &copy) = delete; // Not CopyConstructible

      callback_handler &operator= (callback_handler &&other) = delete; // Not MoveAssignable
      callback_handler &operator= (const callback_handler &copy) = delete; // Not CopyAssignable

      /* main functions */
      int callback_dispatch (packing_unpacker &unpacker, const std::string &auth);

      void free_query_handle (int id, bool is_free);
      void free_query_handle_all (bool is_free);
      void free_deferred_query_handler ();
      bool has_deferred_query_handler () const
      {
	return !m_deferred_query_free_handler.empty ();
      }
      bool has_retained_resources () const;
#if defined (CUBRID_UNIT_TEST_ENABLED)
      void bridge_count_handles (int *live, int *deferred) const
      {
	*deferred = (int) m_deferred_query_free_handler.size ();
	for (const query_handler *h : m_query_handlers)
	  {
	    *live += h != nullptr ? 1 : 0;
	  }
      }
      bool bridge_count_agrees () const
      {
	int entries = 0;
	for (const query_handler *h : m_query_handlers)
	  {
	    entries += h != nullptr ? 1 : 0;
	  }
	return entries == m_live_query_handlers;
      }
#endif

      void clear_all_query_handlers ();

      /* find query handler */
      query_handler *get_query_handler_by_id (const int id);
      query_handler *get_query_handler_by_query_id (const uint64_t qid); /* used for out resultset */
      query_handler *get_query_handler_by_sql (const std::string &sql,
	  std::function<bool (query_handler *)> cond); /* used for statement handler cache */

      oid_handler *get_oid_handler ();

      std::queue <cubmem::extensible_block> &get_data_queue ();

    private:
      /* handle related to query */
      int end_transaction (packing_unpacker &unpacker);
      int prepare (packing_unpacker &unpacker);
      int execute (packing_unpacker &unpacker);
      int make_out_resultset (packing_unpacker &unpacker);
      int generated_keys (packing_unpacker &unpacker);

      /* handle related to OID */
      int oid_get (packing_unpacker &unpacker);
      int oid_put (packing_unpacker &unpacker);
      int oid_cmd (packing_unpacker &unpacker);
      int collection_cmd (packing_unpacker &unpacker);

      /* handle related to meda data */
      // int get_schema_info (packing_unpacker &unpacker);

      /* handle related to compile */
      int get_sql_semantics (packing_unpacker &unpacker);
      int get_global_semantics (packing_unpacker &unpacker);

      /* handle auth */

      /* ported from cas_handle */
      query_handler *new_query_handler ();
      void keep_compilation (query_handler *handler);

      std::multimap <std::string, int> m_sql_handler_map;
      std::unordered_map <uint64_t, int> m_qid_handler_map;

      error_context m_error_ctx;

      std::vector<query_handler *> m_query_handlers;
      int m_live_query_handlers = 0;	/* the entries of m_query_handlers that are not nullptr */
      oid_handler *m_oid_handler;

      std::queue <cubmem::extensible_block> m_data_queue;

      std::list <cubmethod::query_handler *> m_deferred_query_free_handler;
  };

  //////////////////////////////////////////////////////////////////////////
  // global functions
  //////////////////////////////////////////////////////////////////////////

  EXPORT_IMPORT callback_handler *get_callback_handler (void);

  /* A client request that handles callbacks keeps the rights it switched to for one until a callback asks for other
   * rights, a C method runs, or the request ends: nothing else the client does in between depends on the user. Without
   * one (SA_MODE, where the query goes on in this process between callbacks) a callback switches back when it is
   * done. */
  class callback_rights_scope
  {
    public:
      callback_rights_scope ();
      ~callback_rights_scope ();

      callback_rights_scope (const callback_rights_scope &) = delete;
      callback_rights_scope &operator= (const callback_rights_scope &) = delete;

      static callback_rights_scope *innermost ();

      /* an empty auth runs the callback as the user of the request */
      int switch_to (const std::string &auth);

    private:
      void release ();

      callback_rights_scope *m_outer;
      std::string m_auth;	/* the user this request pushed, empty if none */
      MOP m_user;
  };

  /* the statement cache a client lends to the SQL its stored routines prepare (stmt_cache::store) */
  struct stmt_cache_ops
  {
    /* NULL when none is kept; *error, one the PREPARE reports */
    DB_SESSION * (*take) (const char *sql, int flag, int *error);
    void (*record) (const char *sql, int flag, DB_SESSION *session);
    /* owns the session from here on */
    void (*keep) (const char *sql, int flag, DB_SESSION *session);
  };

  /* once, before any routine runs; a client that sets none keeps the compilations within a transaction only */
  EXPORT_IMPORT void set_stmt_cache_ops (const stmt_cache_ops *ops);

} // namespace cubmethod

// C declarations
extern void method_callback_final (void);
#if defined (SERVER_MODE)
extern void method_callback_session_final (void);
#endif

#endif // _METHOD_CALLBACK_HPP_
