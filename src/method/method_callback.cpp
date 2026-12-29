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

#include "method_callback.hpp"

#include "dbi.h"
#include "ddl_log.h"

#include "pl_struct_compile.hpp"
#include "method_query_util.hpp"
#include "method_struct_oid_info.hpp"

#include "parser.h"
#include "db_session.h"
#include "db.h"

#include "object_primitive.h"
#include "oid.h"

#include "transaction_cl.h"

#include "jsp_cl.h"
#include "authenticate.h"
#include "set_object.h"
#include "transform.h"
#include "execute_statement.h"
#include "schema_manager.h"
#include "network_callback_cl.hpp"
#include "intl_support.h"
#include "schema_system_catalog_constants.h"
#include "sp_catalog.hpp"
#include "sp_constants.hpp"
#include "msgcat_glossary.hpp"

#include <algorithm>

#if defined (SERVER_MODE)
#include "client_session_context.hpp"
#endif
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

using namespace cubpl;

/*
 * make_static_sql_text () - apply the text edits of a PL/CSQL static SQL to its original text
 *   return: true if the edited text is the rewritten query, false if it can not be made
 *   parser(in): parser that compiled the static SQL
 *   sql(in): original text
 *   text(out): edited text, or the error message if it can not be made
 *
 * Note: the edits are collected right after name resolution (see pt_collect_static_sql_edits ()).
 *       The edited text is compiled once more as a normal statement to make sure that it can be re-parsed at runtime
 *       with the same host variables. A text that can not be made or compiled again is an internal error: the
 *       compiled tree is not printed instead.
 */
static bool
make_static_sql_text (PARSER_CONTEXT *parser, const std::string &sql, std::string &text)
{
  int pos = 0;
  bool ok = false;

  text.clear ();

  if (parser->original_buffer == NULL || sql.compare (parser->original_buffer) != 0)
    {
      text = "internal error: the original text of the static SQL is not the text compiled";
      return false;
    }

  if (parser->static_sql_edit_status == 0 && parser->host_var_count == 0)
    {
      /* a statement whose names are not resolved here (e.g. UPDATE STATISTICS, or a DML sent to a remote server as
       * text) has no edits: the text is the one just compiled */
      text = sql;
      return true;
    }

  if (parser->static_sql_edit_status != 1)
    {
      text = "internal error: the text of the static SQL can not be made from its original text";
      return false;
    }

  for (int i = 0; i < parser->static_sql_edit_count; i++)
    {
      const PT_STATIC_SQL_EDIT &edit = parser->static_sql_edits[i];

      text.append (sql, pos, edit.start - pos);
      text.append (edit.text);
      pos = edit.end;
    }
  text.append (sql, pos, std::string::npos);

  /* an error of verifying the edited text is not an error of the static SQL: keep the error set before */
  er_stack_push ();

  DB_SESSION *session = db_open_buffer (text.c_str ());
  if (session != NULL)
    {
      /* the INTO clause must have been removed: a wrong one removed (e.g. INTO in a string literal) would leave it */
      bool has_into = false;
      /* the statements are NULL if the edited text can not be parsed */
      PT_NODE *statement = (db_statement_count (session) == 1) ? db_get_statement (session, 0) : NULL;
      PT_NODE *query = statement;

      while (query != NULL && PT_IS_QUERY (query))
	{
	  if (query->info.query.into_list != NULL)
	    {
	      has_into = true;
	      break;
	    }
	  query = (query->node_type == PT_SELECT) ? NULL : query->info.query.q.union_.arg1;
	}

      /* compile without preparing: the runtime prepares the text, and an XASL cache entry made here would let it skip
       * the planning (e.g. the query plan of SHOW TRACE would not be the one of this statement) */
      session->parser->flag.is_verifying_static_sql_text = 1;

      /* the host variables need no check here: the text has "?:N" for every index of the PL/CSQL variables, and the
       * caller checks that the compiled statement keeps all of them */
      if (statement == NULL || has_into)
	{
	  text = std::string ("internal error: the text of the static SQL made from its original text ")
		 + (statement == NULL ? "can not be parsed: " : "has an INTO clause: ") + text;
	}
      else if (db_compile_statement (session) < 0)
	{
	  text = std::string ("internal error: the text of the static SQL made from its original text can not be"
			      " compiled: ") + (er_msg () != NULL ? er_msg () : "") + " " + text;
	}
      else
	{
	  ok = true;
	}
      db_close_session (session);
    }
  else
    {
      text = "internal error: the text of the static SQL made from its original text can not be parsed: " + text;
    }
  er_stack_pop ();

  return ok;
}

static PT_NODE *
pt_find_table_access (PARSER_CONTEXT *parser, PT_NODE *tree, void *arg, int *continue_walk)
{
  bool *has_table_access;

  has_table_access = (bool *) arg;
  assert (has_table_access != NULL);

  if (tree && tree->node_type == PT_SPEC && PT_SPEC_IS_ENTITY (tree))
    {
      *has_table_access = true;
      *continue_walk = PT_STOP_WALK;
    }

  return tree;
}

namespace cubmethod
{
  static const stmt_cache_ops *lent_stmt_cache = nullptr;

  void
  set_stmt_cache_ops (const stmt_cache_ops *ops)
  {
    lent_stmt_cache = ops;
  }

  /* not a PREPARE whose flags change its session or its reply, nor a CALL, whose session does not own its text; the
   * other flags are part of the key */
  static bool
  stmt_cache_serves (int flag)
  {
    return lent_stmt_cache != nullptr
	   && (flag & (PREPARE_INCLUDE_OID | PREPARE_UPDATABLE | PREPARE_QUERY_INFO | PREPARE_XASL_CACHE_PINNED
		       | PREPARE_CALL)) == 0;
  }

  /* pushes the user named auth, or sets an error */
  static int
  push_rights (const std::string &auth, MOP &user)
  {
    user = au_find_user (auth.c_str ());
    if (user == NULL || au_perform_push_user (user) != NO_ERROR)
      {
	if (er_errid () == NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_INVALID_USER, 1, auth.c_str ());
	  }
	return er_errid ();
      }
    return NO_ERROR;
  }

  /* per thread, as the callback handler and the authentication context are */
#if defined (SERVER_MODE)
  /* a session is a thread in the server */
  static thread_local callback_rights_scope *innermost_rights_scope = nullptr;
#else
  static CUB_THREAD_LOCAL callback_rights_scope *innermost_rights_scope = nullptr;
#endif

  callback_rights_scope::callback_rights_scope ()
    : m_outer (innermost_rights_scope)
    , m_user (NULL)
  {
    innermost_rights_scope = this;
  }

  callback_rights_scope::~callback_rights_scope ()
  {
    release ();
    innermost_rights_scope = m_outer;
  }

  callback_rights_scope *
  callback_rights_scope::innermost ()
  {
    return innermost_rights_scope;
  }

  int
  callback_rights_scope::switch_to (const std::string &auth)
  {
    int error;

    /* a callback may have changed the user without the stack (a login): then switch again */
    if (auth == m_auth && (m_auth.empty () || Au_user == m_user))
      {
	return NO_ERROR;
      }

    /* a request nested in a callback of this one has ended, so its own push is gone and this one is on top */
    release ();
    if (auth.empty ())
      {
	return NO_ERROR;
      }

    error = push_rights (auth, m_user);
    if (error == NO_ERROR)
      {
	m_auth = auth;
      }
    return error;
  }

  void
  callback_rights_scope::release ()
  {
    if (!m_auth.empty ())
      {
	/* restores the user this scope's push saved, whatever a callback switched to since */
	er_stack_push ();
	(void) au_perform_pop_user ();
	er_stack_pop ();
	m_auth.clear ();
	m_user = NULL;
      }
  }

  callback_handler::callback_handler (int max_query_handler)
  {
    m_query_handlers.resize (max_query_handler, nullptr);
    m_oid_handler = nullptr;
  }

  callback_handler::~callback_handler ()
  {
    if (m_oid_handler)
      {
	delete m_oid_handler;
      }
  }

  int
  callback_handler::callback_dispatch (packing_unpacker &unpacker, const std::string &auth)
  {
    m_error_ctx.clear ();

    int code;
    unpacker.unpack_int (code);

    int error = NO_ERROR;
    bool pushed = false;
    callback_rights_scope *scope = callback_rights_scope::innermost ();

    /* the callback runs with the rights of the routine that sent it */
    if (scope != nullptr)
      {
	error = scope->switch_to (auth);
      }
    else if (!auth.empty ())
      {
	MOP user;
	error = push_rights (auth, user);
	pushed = (error == NO_ERROR);
      }

    if (error != NO_ERROR)
      {
	m_error_ctx.set_error (db_error_code (), db_error_string (1), __FILE__, __LINE__);
	error = xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
	goto send;
      }

    switch (code)
      {
      case METHOD_CALLBACK_END_TRANSACTION:
	error = end_transaction (unpacker);
	break;
      case METHOD_CALLBACK_QUERY_PREPARE:
	error = prepare (unpacker);
	break;
      case METHOD_CALLBACK_QUERY_EXECUTE:
	error = execute (unpacker);
	break;
      case METHOD_CALLBACK_OID_GET:
	error = oid_get (unpacker);
	break;
      case METHOD_CALLBACK_OID_PUT:
	error = oid_put (unpacker);
	break;
      case METHOD_CALLBACK_OID_CMD:
	error = oid_cmd (unpacker);
	break;
      case METHOD_CALLBACK_COLLECTION:
	error = collection_cmd (unpacker);
	break;
      case METHOD_CALLBACK_MAKE_OUT_RS:
	error = make_out_resultset (unpacker);
	break;
      case METHOD_CALLBACK_GET_GENERATED_KEYS:
	error = generated_keys (unpacker);
	break;

      /* schema info */
      case METHOD_CALLBACK_GET_SCHEMA_INFO:
	// error = get_schema_info (unpacker);
	assert (false);
	break;

      /* compilation */
      case METHOD_CALLBACK_GET_SQL_SEMANTICS:
	error = get_sql_semantics (unpacker);
	break;
      case METHOD_CALLBACK_GET_GLOBAL_SEMANTICS:
	error = get_global_semantics (unpacker);
	break;
      case METHOD_CALLBACK_GET_CODE_BY_NAME:
	error = get_code_by_name (unpacker);
	break;
      case METHOD_CALLBACK_CHECK_EXECUTE_AUTH:
	error = check_execute_auth (unpacker);
	break;
      default:
	assert (false);
	error = ER_FAILED;
	break;
      }

    if (pushed)
      {
	au_perform_pop_user ();
      }

send:
    /* do nothing for SA_MODE */

    /* The reply carries this callback's error to the routine, which may handle it. Left here, it would be taken for
     * the error of the callback this one is nested in, whose handler reads m_error_ctx when its own work returns. */
    if (error == NO_ERROR)
      {
	m_error_ctx.clear ();
#if defined (CS_MODE)
	/* as the receive loop did for the next message (in SA_MODE the server code shares this error area) */
	er_clear ();
#endif
      }

    return error;
  }

  int
  callback_handler::end_transaction (packing_unpacker &unpacker)
  {
    int error_code = NO_ERROR;
    int command; // commit : 1, abort : 2
    unpacker.unpack_all (command);

    if (command == 1)
      {
	error_code = db_commit_transaction ();
      }
    else if (command == 2)
      {
	error_code = db_abort_transaction ();
      }
    else
      {
	assert (false);
	error_code = ER_FAILED;
      }

    if (error_code != NO_ERROR)
      {
	m_error_ctx.set_error (db_error_code (), db_error_string (1), __FILE__, __LINE__);
      }

    if (m_error_ctx.has_error())
      {
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
      }
    else
      {
	return xs_pack_and_queue (METHOD_RESPONSE_SUCCESS, 1);
      }
  }

  int
  callback_handler::prepare (packing_unpacker &unpacker)
  {
    std::string sql;
    int flag;
    TRANID tid;
    unpacker.unpack_all (sql, flag, tid);

    bool in_only_bind = (flag & PREPARE_IN_ONLY_BIND) != 0;

    /* CBRD-27976: the name is a copy for the caller to free; get it once for all the handlers compared below */
    const char *current_user_name = au_get_current_user_name ();
    std::string user_name = (current_user_name != NULL) ? current_user_name : "";
    db_string_free ((char *) current_user_name);

    /* find in m_sql_handler_map */
    query_handler *handler = get_query_handler_by_sql (sql, [&] (query_handler *h)
    {
      /* Reuse only a handler compiled with the same IN-only mark, in either direction.
       * The check of OUT arguments depends on the mark. */
      return h->get_is_occupied() == false && (h->get_tran_id () == NULL_TRANID || h->get_tran_id() == tid)
	     && h->get_user_name ().compare (user_name) == 0
	     && h->is_in_only_bind () == in_only_bind;
    });

    if (handler != nullptr && handler->is_execute_prepare () && handler->prepare_in_new_session (flag) != NO_ERROR)
      {
	m_error_ctx.set_error (db_error_code (), db_error_string (1), __FILE__, __LINE__);
	logddl_set_callback_stmt (handler->get_statement_type (), (char *) sql.c_str (), sql.size (),
				  m_error_ctx.get_error (), NULL);
	free_query_handle (handler->get_id (), true);
	handler = nullptr;
      }
    else if (handler == nullptr)
      {
	/* not found in statement handler cache: the statement cache may keep a compilation of an earlier transaction */
	int error = NO_ERROR;
	DB_SESSION *kept = stmt_cache_serves (flag) ? lent_stmt_cache->take (sql.c_str (), flag, &error) : NULL;

	handler = (error == NO_ERROR) ? new_query_handler () : nullptr;
	if (error != NO_ERROR)
	  {
	    m_error_ctx.set_error (error, db_error_string (1), __FILE__, __LINE__);
	  }
	else if (handler == nullptr)
	  {
	    // TODO: proper error code
	    m_error_ctx.set_error (METHOD_CALLBACK_ER_NO_MORE_MEMORY, NULL, __FILE__, __LINE__);
	    if (kept != NULL)
	      {
		db_close_session (kept);
	      }
	  }
	else
	  {
	    error = handler->prepare (sql, flag, kept);

	    /* an error cleared while compiling must still fail the prepare; the handler is not cached yet */
	    error = er_stmt_fail_resolve (error);
	    if (error == NO_ERROR)
	      {
		// add to statement handler cache
		m_sql_handler_map.emplace (sql, handler->get_id ());
		handler->set_tran_id (tid);
		if (kept == NULL && stmt_cache_serves (flag))
		  {
		    /* recorded now, in the transaction the compilation checked its privileges in */
		    lent_stmt_cache->record (sql.c_str (), flag, handler->get_db_session ());
		  }
	      }
	    else
	      {
		m_error_ctx.set_error (db_error_code (), db_error_string (1), __FILE__, __LINE__);
	      }
	  }
      }

    if (handler != nullptr)
      {
	handler->set_is_occupied (true);

	/* DDL audit */
	DB_SESSION *hdl_session = handler->get_db_session();
	logddl_set_callback_stmt (handler->get_statement_type(), (char *) sql.c_str (), sql.size (), m_error_ctx.get_error (),
				  ((hdl_session && hdl_session->parser) ?  & (hdl_session->parser->hide_pwd_info) : NULL));
      }

    if (m_error_ctx.has_error())
      {
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
      }
    else
      {
	return xs_pack_and_queue (METHOD_RESPONSE_SUCCESS, handler->get_prepare_info ());
      }
  }

  int
  callback_handler::execute (packing_unpacker &unpacker)
  {
    execute_request request;
    request.unpack (unpacker);
    if (unpacker.has_error ())
      {
	m_error_ctx.set_error (db_error_code (), db_error_string (1), __FILE__, __LINE__);
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
      }

    query_handler *handler = get_query_handler_by_id (request.handler_id);
    if (handler == nullptr)
      {
	// CUATION: do not change the error message below because
	//   it is used in PL server to identify this error.
	m_error_ctx.set_error (METHOD_CALLBACK_ER_NO_QUERY_HANDLER, "no query handler", __FILE__, __LINE__);
      }
    else
      {
	bool retried = !handler->is_prepared ();
	int error = retried ? handler->prepare_retry () : NO_ERROR;
	if (error == NO_ERROR)
	  {
	    error = handler->execute (request);
	  }

	/* XASL cache is not found */
	if (error == ER_QPROC_INVALID_XASLNODE && !retried)
	  {
	    m_error_ctx.clear ();
	    error = handler->prepare_retry ();
	    if (error == NO_ERROR)
	      {
		error = handler->execute (request);
	      }
	  }

	if (er_stmt_fail_get () != NO_ERROR)
	  {
	    /* an error cleared while executing must still fail the execution; close the result it may have made
	     * before its query id is registered */
	    int resolved = tran_stmt_fail_resolve (error, handler->get_result ().stmt_type);

	    if (error == NO_ERROR && resolved != NO_ERROR)
	      {
		handler->end_qresult ();
	      }
	    error = resolved;
	  }
	if (error == NO_ERROR)
	  {
	    /* register query_id for out resultset */
	    const cubmethod::query_result &qresult = handler->get_result();
	    if (qresult.stmt_type == CUBRID_STMT_SELECT)
	      {
		uint64_t qid = (uint64_t) handler->get_query_id ();
		m_qid_handler_map[qid] = request.handler_id;
	      }
	  }
	else
	  {
	    m_error_ctx.set_error (db_error_code (), db_error_string (1), __FILE__, __LINE__);
	  }

	/* DDL audit, only for a DDL: prepare set the error code of the prepare, so record the error code of the
	 * execute. Another statement leaves the handle alone: it may hold the DDL that called this SP (e.g. CREATE
	 * TABLE ... AS SELECT), which its caller logs with its own result when it ends */
	if (logddl_is_ddl_stmt_type (handler->get_statement_type ()))
	  {
	    logddl_set_err_code (m_error_ctx.get_error ());
	    logddl_write_end ();
	  }
      }

    if (m_error_ctx.has_error())
      {
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
      }
    else
      {
	return xs_pack_and_queue (METHOD_RESPONSE_SUCCESS, handler->get_execute_info ());
      }
  }

  int
  callback_handler::make_out_resultset (packing_unpacker &unpacker)
  {
    uint64_t query_id;
    unpacker.unpack_all (query_id);

    cubmethod::query_handler *query_handler = get_query_handler_by_query_id (query_id);
    if (query_handler)
      {
	const query_result &qresult = query_handler->get_result();

	make_outresult_info info;
	query_handler->set_prepare_column_list_info (info.column_infos);
	query_handler->set_qresult_info (info.qresult_info);
	return xs_pack_and_queue (METHOD_RESPONSE_SUCCESS, info);
      }

    /* unexpected error, should not be here */
    m_error_ctx.set_error (METHOD_CALLBACK_ER_INTERNAL, NULL, __FILE__, __LINE__);
    return xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
  }

  int
  callback_handler::generated_keys (packing_unpacker &unpacker)
  {
    int handler_id = -1;
    unpacker.unpack_all (handler_id);

    query_handler *handler = get_query_handler_by_id (handler_id);
    if (handler == nullptr)
      {
	// TODO: proper error code
	m_error_ctx.set_error (METHOD_CALLBACK_ER_NO_MORE_MEMORY, NULL, __FILE__, __LINE__);
	return ER_FAILED;
      }

    get_generated_keys_info info = handler->generated_keys ();
    if (m_error_ctx.has_error())
      {
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
      }
    else
      {
	return xs_pack_and_queue (METHOD_RESPONSE_SUCCESS, info);
      }
  }

//////////////////////////////////////////////////////////////////////////
// OID
//////////////////////////////////////////////////////////////////////////

  oid_handler *
  callback_handler::get_oid_handler ()
  {
    if (m_oid_handler == nullptr)
      {
#if defined (SERVER_MODE) && !defined (CUB_ADDRESS_SANITIZER)
	/* memory_wrapper.hpp makes new the noexcept file/line form, which returns NULL */
	m_oid_handler = new oid_handler (m_error_ctx);
#else
	m_oid_handler = new (std::nothrow) oid_handler (m_error_ctx);
#endif
	if (m_oid_handler == nullptr)
	  {
	    assert (false);
	    m_error_ctx.set_error (METHOD_CALLBACK_ER_NO_MORE_MEMORY, NULL, __FILE__, __LINE__);
	  }
      }

    return m_oid_handler;
  }

  int
  callback_handler::oid_get (packing_unpacker &unpacker)
  {
    int error = NO_ERROR;

    oid_get_request request;
    request.unpack (unpacker);

    oid_get_info info = get_oid_handler()->oid_get (request.oid, request.attr_names);
    if (m_error_ctx.has_error())
      {
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
      }
    else
      {
	return xs_pack_and_queue (METHOD_RESPONSE_SUCCESS, info);
      }
  }

  int
  callback_handler::oid_put (packing_unpacker &unpacker)
  {
    oid_put_request request;
    request.unpack (unpacker);
    if (unpacker.has_error ())
      {
	m_error_ctx.set_error (db_error_code (), db_error_string (1), __FILE__, __LINE__);
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
      }

    int result = get_oid_handler()->oid_put (request.oid, request.attr_names, request.db_values);
    if (m_error_ctx.has_error())
      {
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
      }
    else
      {
	return xs_pack_and_queue (METHOD_RESPONSE_SUCCESS, result);
      }
  }

  int
  callback_handler::oid_cmd (packing_unpacker &unpacker)
  {
    int cmd = OID_CMD_FIRST;
    unpacker.unpack_int (cmd);

    OID oid = OID_INITIALIZER;
    unpacker.unpack_oid (oid);

    std::string res; // result for OID_CLASS_NAME

    int res_code = get_oid_handler()->oid_cmd (oid, cmd, res);
    if (m_error_ctx.has_error())
      {
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
      }
    else
      {
	return xs_pack_and_queue (METHOD_RESPONSE_SUCCESS, res_code, res);
      }
  }

//////////////////////////////////////////////////////////////////////////
// Collection
//////////////////////////////////////////////////////////////////////////

  int
  callback_handler::collection_cmd (packing_unpacker &unpacker)
  {
    // args
    collection_cmd_request request;
    request.unpack (unpacker);
    if (unpacker.has_error ())
      {
	m_error_ctx.set_error (db_error_code (), db_error_string (1), __FILE__, __LINE__);
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
      }

    int result = m_oid_handler->collection_cmd (request.oid, request.command, request.index, request.attr_name,
		 request.value);

    if (m_error_ctx.has_error())
      {
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, m_error_ctx);
      }
    else
      {
	return xs_pack_and_queue (METHOD_RESPONSE_SUCCESS, result);
      }
  }

//////////////////////////////////////////////////////////////////////////
// Schema Info
//////////////////////////////////////////////////////////////////////////
  /*
  int
  callback_handler::get_schema_info (packing_unpacker &unpacker)
  {
    int error = NO_ERROR;

    schema_info_handler sch_handler (m_error_ctx);




    return error;
  }
  */

//////////////////////////////////////////////////////////////////////////
// Compile
//////////////////////////////////////////////////////////////////////////

  static bool
  is_supported_dbtype (const DB_TYPE type)
  {
    bool res = false;
    switch (type)
      {
      case DB_TYPE_INTEGER:
      case DB_TYPE_SHORT:
      case DB_TYPE_BIGINT:
      case DB_TYPE_FLOAT:
      case DB_TYPE_DOUBLE:
      case DB_TYPE_MONETARY:
      case DB_TYPE_NUMERIC:
      case DB_TYPE_CHAR:
      case DB_TYPE_STRING:
      case DB_TYPE_DATE:
      case DB_TYPE_TIME:
      case DB_TYPE_TIMESTAMP:
      case DB_TYPE_DATETIME:
      case DB_TYPE_SET:
      case DB_TYPE_MULTISET:
      case DB_TYPE_SEQUENCE:
      case DB_TYPE_OID:
      case DB_TYPE_OBJECT:
      case DB_TYPE_RESULTSET:
      case DB_TYPE_NULL:
	res = true;
	break;
      // unsupported types
      case DB_TYPE_BIT:
      case DB_TYPE_VARBIT:
      case DB_TYPE_TABLE:
      case DB_TYPE_BLOB:
      case DB_TYPE_CLOB:
      case DB_TYPE_BFILE:
      case DB_TYPE_CFILE:
      case DB_TYPE_TIMESTAMPTZ:
      case DB_TYPE_TIMESTAMPLTZ:
      case DB_TYPE_DATETIMETZ:
      case DB_TYPE_DATETIMELTZ:
      case DB_TYPE_JSON:
      case DB_TYPE_ENUMERATION:
	res = false;
	break;

      // obsolete, internal, unused type
      case DB_TYPE_ELO:
      case DB_TYPE_VARIABLE:
      case DB_TYPE_SUB:
      case DB_TYPE_POINTER:
      case DB_TYPE_ERROR:
      case DB_TYPE_VOBJ:
      case DB_TYPE_DB_VALUE:
      case DB_TYPE_MIDXKEY:
      default:
	assert (false);
	break;
      }
    return res;
  }

  int
  callback_handler::get_sql_semantics (packing_unpacker &unpacker)
  {
    sql_semantics_request request;
    unpacker.unpack_all (request);
    int i = -1;
    int error = NO_ERROR;

    std::vector<sql_semantics> semantics_vec;
    for (const std::string &s : request.sqls)
      {
	i++;
	query_handler *handler = new_query_handler ();
	if (handler == nullptr)
	  {
	    break;
	  }

	sql_semantics semantics;
	semantics.idx = i;

	er_clear ();
	m_error_ctx.clear ();

	error = handler->prepare_compile (s);
	if (error == NO_ERROR && m_error_ctx.has_error () == false)
	  {
	    bool has_table_access;
	    DB_SESSION *db_session = handler->get_db_session ();
	    const prepare_info &info = handler->get_prepare_info ();

	    semantics.sql_type = info.stmt_type;

	    PARSER_CONTEXT *parser = db_get_parser (db_session);
	    PT_NODE *stmt = db_get_statement (db_session, 0);

	    /* the rewritten query is embedded verbatim in the compiled PL/CSQL class and re-parsed at runtime:
	     * the original text with a host variable for each PL/CSQL variable */
	    std::string edited_text;

	    if (make_static_sql_text (parser, s, edited_text))
	      {
		semantics.rewritten_query = edited_text;
	      }
	    else
	      {
		error = ER_FAILED;
		semantics.sql_type = error;
		semantics.rewritten_query = edited_text;
	      }

	    has_table_access = false;
	    (void) parser_walk_tree (parser, stmt, pt_find_table_access, &has_table_access, NULL, NULL);
	    semantics.has_table_access = has_table_access ? 1 : 0;

	    const std::vector<column_info> &column_infos = info.column_infos;
	    for (const column_info &c_info : column_infos)
	      {
		semantics.columns.emplace_back (c_info);
	      }

	    // into variable
	    char **external_into_label = db_session->parser->external_into_label;
	    if (external_into_label)
	      {
		for (int i = 0; i < db_session->parser->external_into_label_cnt; i++)
		  {
		    semantics.into_vars.push_back (external_into_label[i]);
		    free (external_into_label[i]);
		  }
		free (external_into_label);
	      }
	    db_session->parser->external_into_label = NULL;
	    db_session->parser->external_into_label_cnt = 0;

	    // host/automatic variables
	    DB_MARKER *marker = db_get_input_markers (db_session, 1);
	    if (marker)
	      {
		/* The following way of getting markers_cnt is unreliable:
		 *      it does not match the actual number of markers sometimes (CBRD-25606)
		 * TODO: figure out why.

		int markers_cnt = parser->host_var_count + parser->auto_param_count;

		 * Instead, we count the actual number of markers as follows.
		*/
		int markers_cnt = 0;
		int max_index = -1;
		DB_MARKER *marker_save = marker;
		do
		  {
		    markers_cnt++;
		    max_index = MAX (max_index, marker->info.host_var.index);
		    marker = db_marker_next (marker);
		  }
		while (marker);
		marker = marker_save;

		/* the text keeps the index of a PL/CSQL variable that a rewrite removed from the compiled statement */
		semantics.hvs.resize (MAX (markers_cnt, max_index + 1));

		do
		  {
		    int idx = marker->info.host_var.index;
		    if (idx >= (int) semantics.hvs.size ())
		      {
			error = ER_FAILED;
			semantics.sql_type = error;
			semantics.rewritten_query = "internal error: a host variable marker index is out of valid range";
			break;
		      }

		    if (semantics.hvs[idx].mode != 0)
		      {
			error = ER_FAILED;
			semantics.sql_type = error;
			semantics.rewritten_query = "internal error: two different host variable markers have the same index";
			break;
		      }
		    semantics.hvs[idx].mode = 1;

		    if (marker->info.host_var.label)
		      {
			semantics.hvs[idx].name.assign ((char *) marker->info.host_var.label);
		      }

		    TP_DOMAIN *hv_expected_domain = NULL;
		    if (idx >= parser->host_var_count)
		      {
			// auto parameterized
			hv_expected_domain = marker->expected_domain;
		      }
		    else
		      {
			hv_expected_domain = db_session->parser->host_var_expected_domains[idx];
		      }

		    // safe guard
		    if (hv_expected_domain == NULL)
		      {
			hv_expected_domain = pt_node_to_db_domain (parser, marker, NULL);
		      }

		    semantics.hvs[idx].type = TP_DOMAIN_TYPE (hv_expected_domain);
		    semantics.hvs[idx].precision = db_domain_precision (hv_expected_domain);
		    semantics.hvs[idx].scale = (short) db_domain_scale (hv_expected_domain);
		    semantics.hvs[idx].charset = db_domain_codeset (hv_expected_domain);

		    if (semantics.hvs[idx].type != DB_TYPE_NULL)
		      {
			db_value_clone (& (db_session->parser->host_variables[idx]), & (semantics.hvs[idx].value));
		      }
		    else
		      {
			db_make_null (& (semantics.hvs[idx].value));
		      }

		    marker = db_marker_next (marker);
		  }
		while (marker);
	      }

	    if (error == NO_ERROR)
	      {
		/* the host variables in the text are "?:N" with the indexes of the PL/CSQL variables, and each of them
		 * needs its value. a PL/CSQL variable removed from the compiled statement (e.g. with an ORDER BY of
		 * an IN subquery, or with an unused column of a merged derived table) has no marker: it is bound by its
		 * label, and the statement compiled again at runtime removes it again */
		const PT_STATIC_SQL_HOST_VAR *pl_vars = parser->static_sql_host_vars;
		bool all_bound = true;

		for (int k = 0; all_bound && k < parser->host_var_count; k++)
		  {
		    all_bound = ((size_t) k < semantics.hvs.size () && semantics.hvs[k].mode != 0)
				|| (pl_vars != NULL && pl_vars[k].label != NULL);
		  }

		if (all_bound)
		  {
		    /* auto-parameterized values (the indexes after them) are not in the text, where they are literals */
		    semantics.hvs.resize (parser->host_var_count);

		    for (int k = 0; k < parser->host_var_count; k++)
		      {
			if (semantics.hvs[k].mode == 0)
			  {
			    semantics.hvs[k].mode = 1;
			    semantics.hvs[k].name.assign (pl_vars[k].label);
			  }
		      }
		  }
		else
		  {
		    error = ER_FAILED;
		    semantics.sql_type = error;
		    semantics.rewritten_query = "internal error: a host variable of the static SQL is not bound";
		  }
	      }
	  }
	else
	  {
	    error = ER_FAILED;
	    semantics.sql_type = m_error_ctx.get_error ();
	    semantics.rewritten_query = m_error_ctx.get_error_msg ();
	  }

	semantics_vec.push_back (semantics);
	free_query_handle (handler->get_id (), true);

	if (error != NO_ERROR)
	  {
	    break;
	  }
      }

    for (sql_semantics &s : semantics_vec)
      {
	for (const cubpl::pl_parameter_info &hv : s.hvs)
	  {
	    if (is_supported_dbtype ((DB_TYPE) hv.type) == false)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_NOT_SUPPORTED_ARG_TYPE, 1, pr_type_name ((DB_TYPE) hv.type));
	      }
	  }

	if (er_errid () != NO_ERROR)
	  {
	    s.columns.clear ();
	    s.hvs.clear ();
	    s.into_vars.clear ();

	    error = s.sql_type = er_errid ();
	    s.rewritten_query = er_msg ();
	  }
      }

    sql_semantics_response response;
    response.semantics = std::move (semantics_vec);

    if (error == NO_ERROR)
      {
	return xs_pack_and_queue (METHOD_RESPONSE_SUCCESS, response);
      }
    else
      {
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, response);
      }
  }

  static int
  find_routine_of_type (const char *uniq_name, bool wants_function, MOP &routine_mop, bool err_when_not_found)
  {

    int err = NO_ERROR;
    MOP found;
    int save;
    DB_VALUE val;

    found = jsp_find_stored_procedure (uniq_name);
    if (found)
      {
	AU_SAVE_AND_DISABLE (save);
	err = db_get (found, SP_ATTR_SP_TYPE, &val);
	if (err == NO_ERROR)
	  {
	    int sp_type = db_get_int (&val);
	    if ((sp_type == SP_TYPE_FUNCTION) == wants_function)
	      {
		routine_mop = found;
	      }
	    else if (err_when_not_found)
	      {
		err = ER_SP_INVALID_TYPE;
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 2, uniq_name, wants_function ? "PROCEDURE" : "FUNCTION");
	      }
	  }
	AU_RESTORE (save);
      }
    else
      {
	assert (er_errid () != NO_ERROR);
	if (err_when_not_found || jsp_is_lookup_failure (er_errid ()))
	  {
	    err = er_errid();
	  }
	else
	  {
	    er_clear();
	  }
      }

    return err;
  }

  static void
  split_str (const std::string &name, size_t &start_pos, std::string &out_name)
  {
    size_t dot_pos = name.find ('.', start_pos);
    if (dot_pos != std::string::npos)
      {
	out_name = name.substr (start_pos, dot_pos - start_pos);
	start_pos = dot_pos + 1;        // for the next call
      }
    else
      {
	out_name = name.substr (start_pos);
      }
  }

  /*
   * identifier_fits () - can this name be held by an identifier buffer?
   *   return: true if it fits
   *   name(in): a name the PL server sent, or one built from it here
   *
   * Note: The PL server sends a qualified name that it joined from parts. Each part passed the
   *       parser's length check (see pt_check_identifier ()), but their join did not, so
   *       <user>.<package>.<routine> can be longer than any identifier buffer here holds.
   *       sm_downcase_name () and sm_user_specified_name () only assert on that, which means a
   *       release build writes past the buffer, so such a name has to be refused before it
   *       reaches them. Nothing is lost by refusing: a unique name that long cannot be created
   *       in the first place (see ER_PKG_PROC_UNIQ_NAME_TOO_LONG in jsp_cl.cpp).
   *
   *       The bound is the one the parser applies to a single identifier, and it is one less than
   *       the smallest buffer below, so no call can overflow. The size is measured after case
   *       conversion because that is what gets written, and in UTF-8 it may grow.
   */
  static bool
  identifier_fits (const std::string &name)
  {
    return intl_identifier_lower_string_size (name.c_str ()) < DB_MAX_IDENTIFIER_LENGTH;
  }

  /*
   * user_specified_name_fits () - can this name be given to sm_user_specified_name ()?
   *   return: true if it fits
   *   name(in): <name> or <owner>.<name>
   *
   * Note: Beside the whole, sm_user_specified_name () only asserts that the owner and the name of
   *       <owner>.<name> fit their parts of an identifier, so they are checked here as well
   *       (see jsp_user_specified_name () in jsp_cl.cpp). A user or an object with a name that long
   *       cannot exist, so a name refused here would not be found anyway.
   */
  static bool
  user_specified_name_fits (const std::string &name)
  {
    size_t dot;
    return identifier_fits (name)
	   && ((dot = name.find ('.')) == std::string::npos
	       || (dot < SM_MAX_USER_LENGTH && name.size () - dot - 1 < SM_MAX_IDENTIFIER_LENGTH - SM_MAX_USER_LENGTH));
  }

  // reported for a name identifier_fits () refused. The PL server turns it into a compile error
  // carrying the line and column of the name (see ParseTreeConverter.askServerSemanticQuestions).
  static const char *TOO_LONG_NAME_MSG = "Qualified name is too long. it must be shorter than 255 bytes.";

  static bool
  prepend_user_name (std::string &name, char *buf, int buf_size)
  {
    char uniq_name[DB_MAX_IDENTIFIER_LENGTH];
    std::string pkg, temp;
    size_t start_pos = 0;
    split_str (name, start_pos, pkg);
    assert (start_pos); // name has a dot
    if (sm_user_specified_name (pkg.c_str(), uniq_name, sizeof (uniq_name)) == NULL) // prepend the current user name
      {
	return false;
      }
    temp = uniq_name;
    temp += ".";
    temp += name.substr (start_pos);
    // copy the user prepened string regardless of whether the result is true or false
    sm_downcase_name (temp.c_str(), buf, buf_size);

    // A system class name cannot be a package name. sm_user_specified_name () does not prepend the
    // current user name to it, and temp is then the same as name.
    if (sm_check_system_class_by_name (pkg))
      {
	return false;
      }

    return identifier_fits (temp);
  }

  static void
  get_string_attr (MOP mop, const char *attr_name, std::string &out)
  {
    DB_VALUE val;
    if (db_get (mop, attr_name, &val) == NO_ERROR)
      {
	const char *str = db_get_string (&val);
	if (str != NULL)
	  {
	    out.assign (str);
	  }
	pr_clear_value (&val);
      }
  }

  // Replace an EXECUTE authorization failure on routine_mop with one that names what EXECUTE is to be
  // granted on: the routine, or for a package member, its package.
  static void
  set_execute_auth_error (MOP routine_mop)
  {
    if (er_errid () != ER_AU_EXECUTE_FAILURE)
      {
	return;
      }

    std::string name;
    int kind = MSGCAT_GLOSSARY_PROCEDURE;
    MOP pkg_mop = NULL;
    if (jsp_get_package_of_member (routine_mop, &pkg_mop) == NO_ERROR && pkg_mop != NULL)
      {
	get_string_attr (pkg_mop, PKG_ATTR_UNIQUE_NAME, name);
	kind = MSGCAT_GLOSSARY_PACKAGE;
      }
    else
      {
	get_string_attr (routine_mop, SP_ATTR_UNIQUE_NAME, name);
	DB_VALUE val;
	if (db_get (routine_mop, SP_ATTR_SP_TYPE, &val) == NO_ERROR)
	  {
	    if (db_get_int (&val) == SP_TYPE_FUNCTION)
	      {
		kind = MSGCAT_GLOSSARY_FUNCTION;
	      }
	    pr_clear_value (&val);
	  }
      }

    er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_SP_EXECUTE_AUTH_FAILURE, 2, MSGCAT_GET_GLOSSARY_MSG (kind),
	    name.c_str ());
  }

  // the compile_id of the code a PL/CSQL routine runs: its own code row's, or for a package member,
  // its package's.
  static int
  get_routine_compile_id (MOP routine_mop, std::string &compile_id)
  {
    DB_VALUE code, pkg_of;
    MOP code_mop = NULL, holder_mop = routine_mop;
    const char *compile_id_attr = SP_CODE_ATTR_COMPILE_ID;
    int err;

    err = db_get (routine_mop, SP_ATTR_CODE, &code);
    if (err != NO_ERROR)
      {
	return err;
      }
    if (!DB_IS_NULL (&code))
      {
	code_mop = db_get_object (&code);
      }
    else
      {
	err = db_get (routine_mop, SP_ATTR_PKG_OF, &pkg_of);
	if (err != NO_ERROR)
	  {
	    return err;
	  }
	if (!DB_IS_NULL (&pkg_of))
	  {
	    holder_mop = db_get_object (&pkg_of);
	    err = db_get (holder_mop, PKG_ATTR_CODE, &code);
	    pr_clear_value (&pkg_of);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    if (!DB_IS_NULL (&code))
	      {
		code_mop = db_get_object (&code);
		compile_id_attr = PKG_CODE_ATTR_COMPILE_ID;
	      }
	  }
      }

    if (code_mop != NULL)
      {
	DB_VALUE cid;

	// The code row can be invisible to this statement, e.g. when the routine was replaced by a transaction that
	// committed after this statement began. Leave compile_id empty then, and the caller keeps the code it has loaded.
	if (db_get (code_mop, compile_id_attr, &cid) == NO_ERROR)
	  {
	    if (db_get_string (&cid) != NULL)
	      {
		compile_id.assign (db_get_string (&cid));
	      }
	    pr_clear_value (&cid);
	  }
	else
	  {
	    err = er_errid ();
	    if (jsp_is_lookup_failure (err))
	      {
		pr_clear_value (&code);
		return err;
	      }
	    er_clear ();
	  }
      }
    pr_clear_value (&code);

    if (compile_id.empty () && !ws_is_dirty (holder_mop))
      {
	// A PL/CSQL routine always has code. The reference to it reads null, or the code row cannot be read, when the
	// routine was replaced by a transaction that committed after this statement began. Drop the row that refers to
	// the code (the routine's or its package's) from the workspace, and clear the deleted mark of the code row, so
	// that the next statement reads them again.
	ws_decache (holder_mop);
	ws_clear_uncached_deleted_marks ();
      }
    return NO_ERROR;
  }

  static int
  get_user_defined_routine_info (global_semantics_question &question, global_semantics_response_udpf &res)
  {
    int err = NO_ERROR;
    int save;
    char uniq_name[DB_MAX_IDENTIFIER_LENGTH];
    char uniq_name_1[DB_MAX_USER_LENGTH + 1 + DB_MAX_IDENTIFIER_LENGTH];  // <user> + '.' + name
    std::string &name = question.name;
    bool wants_function = (question.type == GSQT_FUNCTION);
    MOP routine_mop = NULL;

    if (!identifier_fits (name))
      {
	err = res.err_id = ER_FAILED;
	res.err_msg = TOO_LONG_NAME_MSG;
	return err;
      }

    int dot_cnt = std::count (name.begin (), name.end(), '.');
    switch (dot_cnt)
      {
      case 0: // case <name>
	sm_user_specified_name (name.c_str(), uniq_name, sizeof (uniq_name));
	break;

      case 2: // case <owner>.<package>.<name>
	sm_downcase_name (name.c_str(), uniq_name, sizeof (uniq_name));
	break;

      case 1: // case <pkg>.<name> or <user>.<name>
      {
	// <pkg>.<name> of the current user first, as jsp_resolve_routine () reads it: the name prefixed with the
	// current user name. Only if there is no such routine, <user>.<name>: the name intact.
	// find_routine_of_type () below reports a routine of the other type.
	sm_downcase_name (name.c_str(), uniq_name, sizeof (uniq_name));

	if (prepend_user_name (name, uniq_name_1, sizeof (uniq_name_1)))
	  {
	    if (jsp_find_stored_procedure (uniq_name_1) != NULL)
	      {
		strcpy (uniq_name, uniq_name_1);
		break;
	      }
	    if (jsp_is_lookup_failure (er_errid ()))
	      {
		res.err_id = err = er_errid ();
		res.err_msg = er_msg();
		return err;
	      }
	    er_clear ();
	  }

	if (jsp_find_stored_procedure (uniq_name) == NULL)
	  {
	    if (jsp_is_lookup_failure (er_errid ()))
	      {
		res.err_id = err = er_errid ();
		res.err_msg = er_msg();
		return err;
	      }
	    er_clear ();

	    res.err_id = err = ER_SP_NOT_EXIST_2;
	    const char *kind = MSGCAT_GET_GLOSSARY_MSG (wants_function ? MSGCAT_GLOSSARY_FUNCTION : MSGCAT_GLOSSARY_PROCEDURE);
	    er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, err, 4, kind, uniq_name, kind, uniq_name_1);
	    res.err_msg = er_msg();
	    return err;
	  }
      }
      break;

      default:
	res.err_id = ER_FAILED;
	res.err_msg = "Invalid parameter";
	return ER_FAILED;
      }

    err = find_routine_of_type (uniq_name, wants_function, routine_mop, true);
    if (err == NO_ERROR)
      {
	assert (routine_mop);
      }
    else
      {
	res.err_id = err;
	res.err_msg = er_msg ();
	return err;
      }

    // Now, the routine is found

    AU_SAVE_AND_DISABLE (save);
    {
      DB_VALUE temp;
      DB_VALUE return_type;
      int num_args = -1;
      err = db_get (routine_mop, SP_ATTR_ARG_COUNT, &temp);
      if (err == NO_ERROR)
	{
	  num_args = db_get_int (&temp);
	}

      pr_clear_value (&temp);
      if (num_args == -1)
	{
	  goto exit;
	}

      res.args.resize (num_args);

      DB_VALUE args;
      /* arg_mode, arg_type */
      err = db_get (routine_mop, SP_ATTR_ARGS, &args);
      if (err == NO_ERROR)
	{
	  DB_SET *param_set = db_get_set (&args);
	  DB_VALUE mode, arg_type, has_default;
	  int i;
	  for (i = 0; i < num_args; i++)
	    {
	      pl_parameter_info &param_info = res.args[i];
	      set_get_element (param_set, i, &temp);
	      DB_OBJECT *arg_mop_p = db_get_object (&temp);
	      if (arg_mop_p)
		{
		  /* a signature with defaults in place of what could not be read would compile the caller wrongly */
		  db_make_null (&mode);
		  db_make_null (&arg_type);
		  db_make_null (&has_default);
		  err = db_get (arg_mop_p, SP_ARG_ATTR_MODE, &mode);
		  if (err == NO_ERROR)
		    {
		      param_info.mode = db_get_int (&mode);
		      err = db_get (arg_mop_p, SP_ARG_ATTR_DATA_TYPE, &arg_type);
		    }

		  if (err == NO_ERROR)
		    {
		      param_info.type = db_get_int (&arg_type);
		      // a NULL default_value is DEFAULT NULL when the argument is optional
		      err = db_get (arg_mop_p, SP_ARG_ATTR_IS_OPTIONAL, &has_default);
		    }

		  if (err == NO_ERROR)
		    {
		      param_info.has_default = (!DB_IS_NULL (&has_default) && db_get_int (&has_default) == 1) ? 1 : 0;
		    }

		  pr_clear_value (&mode);
		  pr_clear_value (&arg_type);
		  pr_clear_value (&has_default);
		  pr_clear_value (&temp);

		  if (err != NO_ERROR)
		    {
		      break;
		    }
		}
	      else
		{
		  // error
		  break;
		}
	    }
	  pr_clear_value (&args);
	}

      if (err == NO_ERROR)
	{
	  err = db_get (routine_mop, SP_ATTR_RETURN_TYPE, &return_type);
	  if (err == NO_ERROR)
	    {
	      res.ret.type = db_get_int (&return_type);
	      pr_clear_value (&return_type);
	    }
	}

      DB_VALUE lang_val;
      int lang = -1;
      if (db_get (routine_mop, SP_ATTR_LANG, &lang_val) == NO_ERROR)
	{
	  lang = db_get_int (&lang_val);
	  pr_clear_value (&lang_val);
	}

      if (lang == SP_LANG_PLCSQL)
	{
	  // loaddb compiles a routine before the grants it relies on are loaded (unloaddb puts them last).
	  // The check made when the routine is called still applies.
	  if (!db_client_type_is_loaddb () && jsp_check_execute_authorization (routine_mop) != NO_ERROR)
	    {
	      set_execute_auth_error (routine_mop);
	      err = er_errid ();
	      if (err == NO_ERROR)
		{
		  err = ER_FAILED;
		}
	      goto exit;
	    }

	  get_string_attr (routine_mop, SP_ATTR_TARGET_CLASS, res.target_class);
	  get_string_attr (routine_mop, SP_ATTR_UNIQUE_NAME, res.unique_name);
	}
    }

exit:
    AU_RESTORE (save);

    res.err_id = err;
    if (err != NO_ERROR)
      {
	res.err_msg = er_msg ();
      }

    er_clear ();
    return err;
  }

  static int
  get_serial_info (global_semantics_question &question, global_semantics_response_serial &res)
  {
    int result = NO_ERROR;
    MOP serial_class_mop, serial_mop;
    DB_IDENTIFIER serial_obj_id;

    if (!user_specified_name_fits (question.name))
      {
	res.err_id = ER_FAILED;
	res.err_msg = TOO_LONG_NAME_MSG;
	return res.err_id;
      }

    const char *serial_name = question.name.c_str ();
    serial_class_mop = sm_find_class (CT_SERIAL_NAME);

    char realname[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };
    sm_user_specified_name (serial_name, realname, DB_MAX_IDENTIFIER_LENGTH);

    serial_mop = do_get_serial_obj_id (&serial_obj_id, serial_class_mop, realname);
    if (serial_mop == NULL)
      {
	result = ER_QPROC_SERIAL_NOT_FOUND;
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_SERIAL_NOT_FOUND, 1, realname);
      }

    res.err_id = result;
    if (result != NO_ERROR)
      {
	res.err_msg = er_msg ();
      }

    er_clear();
    return result;
  }

  /*
   * separate name into qualifier and id and make them lowercase.
   * prepend qualifier with owner name if necessary.
   */
  static int
  normalize_id (const std::string &name, std::string &qualifier, std::string &id)
  {
    if (name.empty ())
      {
	return ER_FAILED;
      }

    std::string owner_name;
    std::string class_name;

    size_t start_pos = 0;
    int dot_cnt = std::count (name.begin (), name.end(), '.');
    if (dot_cnt == 2)
      {
	split_str (name, start_pos, owner_name);
	owner_name += ".";
      }
    else if (dot_cnt != 1)
      {
	return ER_FAILED;
      }

    split_str (name, start_pos, class_name);
    split_str (name, start_pos, id);

    std::string class_name_with_owner = owner_name + class_name;
    if (!user_specified_name_fits (class_name_with_owner))
      {
	return ER_FAILED;
      }

    char realname[DB_MAX_IDENTIFIER_LENGTH + 1] = { '\0' };
    if (sm_user_specified_name (class_name_with_owner.c_str (), realname, DB_MAX_IDENTIFIER_LENGTH + 1) == NULL)
      {
	return ER_FAILED;
      }

    qualifier = realname;
    transform (id.begin(), id.end(), id.begin(), ::tolower);

    return NO_ERROR;
  }

  static int
  get_id_type_info (global_semantics_question &question, global_semantics_response_id_type &res)
  {
    int err, match_cnt;
    std::string qualifier;
    std::string id;

    if (!identifier_fits (question.name))
      {
	err = res.err_id = ER_FAILED;
	res.err_msg = TOO_LONG_NAME_MSG;
	return err;
      }

    err = normalize_id (question.name, qualifier, id);
    if (err != NO_ERROR)
      {
	res.err_id = ER_FAILED;
	res.err_msg = "Invalid parameter";
	return err;
      }

    match_cnt = 0;
    DB_ATTRIBUTE *attr = db_get_attribute_by_name (qualifier.c_str(), id.c_str ());
    if (attr)
      {
	match_cnt++;
      }

    // the table may be there while the current user cannot select it: keep the message that says so
    std::string auth_err_msg;
    if (attr == NULL)
      {
	int attr_err = er_errid ();
	if (attr_err == ER_AU_SELECT_FAILURE || attr_err == ER_AU_AUTHORIZATION_FAILURE)
	  {
	    auth_err_msg = "'" + question.name + "': " + er_msg ();
	  }
      }

    MOP pkg_var = sp_find_pkg_var (qualifier.c_str(), id.c_str ());
    if (pkg_var)
      {
	match_cnt++;
      }

    if (match_cnt == 0)
      {
	err = res.err_id = ER_FAILED;
	if (!auth_err_msg.empty ())
	  {
	    res.err_msg = auth_err_msg;
	  }
	else if (sp_find_pkg_cursor (qualifier.c_str(), id.c_str ()))
	  {
#define ERR_MSG_TEMPLATE        ("'%s' is a package cursor, which cannot be used with %%TYPE yet")
	    char buffer[sizeof (ERR_MSG_TEMPLATE) + DB_MAX_IDENTIFIER_LENGTH];
	    snprintf (buffer, sizeof (buffer), ERR_MSG_TEMPLATE, question.name.c_str());
#undef ERR_MSG_TEMPLATE
	    res.err_msg = buffer;
	  }
	else
	  {
#define ERR_MSG_TEMPLATE        ("'%s' is neither a table column nor a package variable or constant")
	    char buffer[sizeof (ERR_MSG_TEMPLATE) + DB_MAX_IDENTIFIER_LENGTH];
	    snprintf (buffer, sizeof (buffer), ERR_MSG_TEMPLATE, question.name.c_str());
#undef ERR_MSG_TEMPLATE
	    res.err_msg = buffer;
	  }
	return err;
      }
    else if (match_cnt == 2)
      {
	err = res.err_id = ER_FAILED;
#define ERR_MSG_TEMPLATE        ("Ambiguous: '%s' matches both a table column and a package variable")
	char buffer[sizeof (ERR_MSG_TEMPLATE) + DB_MAX_IDENTIFIER_LENGTH];
	snprintf (buffer, sizeof (buffer), ERR_MSG_TEMPLATE, question.name.c_str());
#undef ERR_MSG_TEMPLATE
	res.err_msg = buffer;
	return err;
      }

    int db_type = DB_TYPE_NULL, prec = 0;
    short scale = 0;

    if (attr)
      {
	DB_DOMAIN *domain = db_attribute_domain (attr);
	db_type = TP_DOMAIN_TYPE (domain);
	prec = db_domain_precision (domain);
	scale = db_domain_scale (domain);
      }
    else if (pkg_var)
      {
	int save;
	DB_VALUE value;

	AU_SAVE_AND_DISABLE (save);

	err = db_get (pkg_var, PKG_VAR_ATTR_DATA_TYPE, &value);
	if (err != NO_ERROR)
	  {
	    res.err_id = err;
	    res.err_msg = er_msg();
	    AU_RESTORE (save);
	    return err;
	  }
	db_type = db_get_int (&value);

	err = db_get (pkg_var, PKG_VAR_ATTR_PREC, &value);
	if (err != NO_ERROR)
	  {
	    res.err_id = err;
	    res.err_msg = er_msg();
	    AU_RESTORE (save);
	    return err;
	  }
	prec = db_get_int (&value);

	err = db_get (pkg_var, PKG_VAR_ATTR_SCALE, &value);
	if (err != NO_ERROR)
	  {
	    res.err_id = err;
	    res.err_msg = er_msg();
	    AU_RESTORE (save);
	    return err;
	  }
	scale = (short) db_get_int (&value);

	AU_RESTORE (save);
      }
    else
      {
	assert (false); // unreachable
      }

    res.t_info = type_info (db_type, scale, prec);
    res.qid_kind = attr ? QID_TABLE_COLUMN : QID_PKG_VAR;

    return err;
  }

  int
  callback_handler::get_global_semantics (packing_unpacker &unpacker)
  {
    int error = NO_ERROR;
    global_semantics_request request;
    unpacker.unpack_all (request);

    global_semantics_response response;

    int i = 0;
    for (global_semantics_question &question : request.qsqs)
      {
	switch (question.type)
	  {
	  case GSQT_PROCEDURE:
	  case GSQT_FUNCTION:
	  {
	    auto res_ptr = std::make_unique <global_semantics_response_udpf> ();
	    res_ptr->idx = i++;
	    error = get_user_defined_routine_info (question, *res_ptr);
	    response.qs.push_back (std::move (res_ptr));
	    break;
	  }
	  case GSQT_SERIAL:
	  {
	    auto res_ptr = std::make_unique <global_semantics_response_serial> ();
	    res_ptr->idx = i++;
	    error = get_serial_info (question, *res_ptr);
	    response.qs.push_back (std::move (res_ptr));
	    break;
	  }
	  case GSQT_ID_TYPE:
	  {
	    auto res_ptr = std::make_unique <global_semantics_response_id_type> ();
	    res_ptr->idx = i++;
	    error = get_id_type_info (question, *res_ptr);
	    response.qs.push_back (std::move (res_ptr));
	    break;
	  }
	  default:
	  {
	    assert (false);
	    global_semantics_response_common error_response;
	    error = error_response.err_id = ER_FAILED;
	    error_response.err_msg = "Invalid request type";
	    error_response.idx = request.qsqs.size ();
	    auto res_ptr = std::make_unique <global_semantics_response_common> (error_response);
	    res_ptr->idx = i++;
	    response.qs.push_back (std::move (res_ptr));
	    break;
	  }
	  }

	if (error != NO_ERROR)
	  {
	    break;
	  }
      }

    if (error == NO_ERROR)
      {
	return xs_pack_and_queue (METHOD_RESPONSE_SUCCESS, response);
      }
    else
      {
	return xs_pack_and_queue (METHOD_RESPONSE_ERROR, response);
      }
  }

  int
  callback_handler::get_code_by_name (packing_unpacker &unpacker)
  {
    // Look up the object code (ocode) of a stored procedure or package by its generated Java class
    // name (Proc_/Func_/Pckg_...), so a PL/CSQL unit can resolve another unit it calls directly.
    // The lookup runs on the client where the catalog objects live; it mirrors the server-side
    // logic sp_get_code_by_name used to perform, but with plain client object APIs.
    std::string class_name;
    unpacker.unpack_all (class_name);

    bool found = false;
    std::string compile_id;
    std::string ocode;

    // a referenced unit's code must be loadable regardless of the caller's privileges
    int save;
    AU_SAVE_AND_DISABLE (save);

    // generated package class names start with "Pckg_"; SP/function classes do not
    bool is_pkg = (class_name.compare (0, 5, "Pckg_") == 0);

    DB_VALUE key;
    MOP code_mop = NULL;

    // _db_stored_procedure_code or _db_package_code, keyed by the generated class name
    db_make_string (&key, class_name.c_str ());
    code_mop = db_find_unique (db_find_class (is_pkg ? CT_PACKAGE_CODE_NAME : CT_STORED_PROC_CODE_NAME),
			       is_pkg ? PKG_CODE_ATTR_NAME : SP_CODE_ATTR_NAME, &key);
    pr_clear_value (&key);
    if (code_mop != NULL)
      {
	get_string_attr (code_mop, is_pkg ? PKG_CODE_ATTR_COMPILE_ID : SP_CODE_ATTR_COMPILE_ID, compile_id);
      }

    // db_find_unique sets ER_OBJ_OBJECT_NOT_FOUND when the key is absent; that is a normal
    // "not found" here, not an error to report back
    if (er_errid () == ER_OBJ_OBJECT_NOT_FOUND)
      {
	er_clear ();
      }
    else if (jsp_is_lookup_failure (er_errid ()))
      {
	// not a missing code row: report the error, which the statement fails with
	int err = er_errid ();

	AU_RESTORE (save);
	return xs_pack_and_queue (err);
      }
    else if (code_mop == NULL && er_errid () != NO_ERROR)
      {
	// The code row could not be read, e.g. replaced by a transaction that committed after this statement
	// began. The row is marked deleted then; clear the mark so that the next statement reads it again.
	ws_clear_uncached_deleted_marks ();
	er_clear ();
      }

    if (code_mop != NULL)
      {
	get_string_attr (code_mop, is_pkg ? PKG_CODE_ATTR_OCODE : SP_CODE_ATTR_OCODE, ocode);
	found = true;

	// The row was read with a lock, which keeps the cached copy for the rest of the transaction. Drop it, so that
	// a later statement reads the code as of its own snapshot, e.g. after a package body was replaced in place
	// by a transaction that committed after this statement began.
	if (!ws_is_dirty (code_mop))
	  {
	    ws_decache (code_mop);
	  }
      }

    AU_RESTORE (save);

    // reply framing the PL server (ClassAccess) expects: error, found, then compile_id + ocode
    // only when found
    if (found)
      {
	return xs_pack_and_queue (NO_ERROR, found, compile_id, ocode);
      }
    return xs_pack_and_queue (NO_ERROR, found);
  }

  int
  callback_handler::check_execute_auth (packing_unpacker &unpacker)
  {
    // Runtime EXECUTE check for a directly-called PL/CSQL routine/package member. This mirrors the
    // compile-time check in get_user_defined_routine_info, re-evaluated here at run time so that a
    // grant revoked after the caller was compiled takes effect. Au_user is the owner of the calling routine
    // (callback_dispatch () switches to the rights this callback carries), which is the correct principal for a
    // definer's-rights routine.
    std::string unique_name;
    unpacker.unpack_all (unique_name);

    int auth_error = NO_ERROR;
    std::string owner_name;
    int is_plcsql = 0;
    std::string compile_id;
    std::string err_msg;
    int save;

    // Take the error reason CAS already composed, so that the PL server reports it.
    auto take_error = [&auth_error, &err_msg] (int fallback)
    {
      auth_error = er_errid ();
      if (auth_error == NO_ERROR)
	{
	  auth_error = fallback;
	}
      const char *msg = er_msg ();
      if (msg != NULL)
	{
	  err_msg.assign (msg);
	}
    };

    AU_SAVE_AND_DISABLE (save);

    MOP routine_mop = jsp_find_stored_procedure (unique_name.c_str ());
    if (routine_mop == NULL)
      {
	// dropped between the caller's compilation and this execution
	take_error (ER_SP_NOT_EXIST);
      }
    else if (jsp_check_execute_authorization (routine_mop) != NO_ERROR)
      {
	set_execute_auth_error (routine_mop);
	take_error (ER_FAILED);
      }
    else
      {
	// The caller switches the execution rights to this owner before the direct call. Reading it
	// here spares a separate method call.
	MOP owner = jsp_get_owner (routine_mop);
	char *name = (owner == NULL) ? NULL : au_get_user_name (owner);
	if (name == NULL)
	  {
	    take_error (ER_FAILED);
	  }
	else
	  {
	    owner_name.assign (name);
	    ws_free_string (name);

	    DB_VALUE lang_val;
	    if (db_get (routine_mop, SP_ATTR_LANG, &lang_val) != NO_ERROR)
	      {
		take_error (ER_FAILED);
		owner_name.clear ();
	      }
	    else
	      {
		// The routine may have been replaced by a Java SP since the caller was compiled.
		is_plcsql = (db_get_int (&lang_val) == SP_LANG_PLCSQL) ? 1 : 0;
		pr_clear_value (&lang_val);

		// The caller loads the class of this code, so that a routine replaced since the caller last
		// loaded it runs as replaced, even in the same transaction.
		if (is_plcsql && get_routine_compile_id (routine_mop, compile_id) != NO_ERROR)
		  {
		    take_error (ER_FAILED);
		    owner_name.clear ();
		    is_plcsql = 0;
		  }
	      }
	  }
      }

    AU_RESTORE (save);

    // The error goes to the PL server in err_msg, where the caller may handle it. Left set, it would also fail the
    // statement in SA mode, which shares the error context with the server.
    er_clear ();

    // the owner name and compile_id are empty and is_plcsql 0 unless the check passed, compile_id is empty also
    // unless the routine is a PL/CSQL one, and the message empty unless the check failed
    return xs_pack_and_queue (auth_error, owner_name, is_plcsql, compile_id, err_msg);
  }

//////////////////////////////////////////////////////////////////////////
// Managing Query Handler Table
//////////////////////////////////////////////////////////////////////////

  query_handler *
  callback_handler::new_query_handler ()
  {
    int idx = 0;
    int handler_size = m_query_handlers.size();
    for (; idx < handler_size; idx++)
      {
	if (m_query_handlers[idx] == nullptr)
	  {
	    /* found */
	    break;
	  }
      }

#if defined (SERVER_MODE) && !defined (CUB_ADDRESS_SANITIZER)
    query_handler *handler = new query_handler (m_error_ctx, idx);
#else
    query_handler *handler = new (std::nothrow) query_handler (m_error_ctx, idx);
#endif
    if (handler == nullptr)
      {
	assert (false);
	return handler;
      }

    if (idx < handler_size)
      {
	m_query_handlers[idx] = handler;
      }
    else
      {
	m_query_handlers.push_back (handler);
      }
    m_live_query_handlers++;

    return handler;
  }

  /* the store closes a session recorded before it was last emptied, as when the CAS frees the handles after it
   * emptied the store for a client or a connection that ends */
  void
  callback_handler::keep_compilation (query_handler *handler)
  {
    DB_SESSION *session = (lent_stmt_cache != nullptr && handler != nullptr) ? handler->release_compilation () : NULL;

    if (session != NULL)
      {
	lent_stmt_cache->keep (handler->get_sql_stmt ().c_str (), handler->get_prepare_flag (), session);
      }
  }

  query_handler *
  callback_handler::get_query_handler_by_id (const int id)
  {
    if (id < 0 || id >= (int) m_query_handlers.size())
      {
	return nullptr;
      }

    return m_query_handlers[id];
  }

  void
  callback_handler::free_query_handle (int id, bool is_free)
  {
    if (id < 0 || id >= (int) m_query_handlers.size())
      {
	return;
      }
    if (m_query_handlers[id] != nullptr)
      {
	// clear <query ID -> handler ID>
	if (m_query_handlers[id]->get_query_id () != (uint64_t) (-1))
	  {
	    m_qid_handler_map.erase (m_query_handlers[id]->get_query_id ());
	  }
	if (is_free)
	  {
	    // clear <SQL string -> handler ID>
	    auto range = m_sql_handler_map.equal_range (m_query_handlers[id]->get_sql_stmt ());
	    for (auto it = range.first; it != range.second; it++)
	      {
		if (it->second == id)
		  {
		    m_sql_handler_map.erase (it);
		    break;
		  }
	      }

	    m_deferred_query_free_handler.push_back (m_query_handlers[id]);
	    m_query_handlers[id] = nullptr;
	    m_live_query_handlers--;
	  }
	else
	  {
	    m_query_handlers[id]->reset ();
	  }
      }
  }

  void
  callback_handler::free_query_handle_all (bool is_free)
  {
    /* every transaction end of a session comes here, most of them with no handle */
    if (m_live_query_handlers == 0)
      {
	assert (std::all_of (m_query_handlers.begin (), m_query_handlers.end (), [] (const query_handler *h)
	{
	  return h == nullptr;
	}));
	return;
      }
    for (int i = 0; i < (int) m_query_handlers.size(); i++)
      {
	if (is_free)
	  {
	    keep_compilation (m_query_handlers[i]);
	  }
	free_query_handle (i, is_free);
      }
  }

  void
  callback_handler::free_deferred_query_handler ()
  {
    for (auto it = m_deferred_query_free_handler.begin(); it != m_deferred_query_free_handler.end(); it++)
      {
	delete *it;
      }
    m_deferred_query_free_handler.clear();
  }

  void
  callback_handler::clear_all_query_handlers ()
  {
    /* must run before ws_final(); query_handler dtor walks ws_heap-allocated host_variables */
    for (auto it = m_deferred_query_free_handler.begin (); it != m_deferred_query_free_handler.end (); it++)
      {
	delete *it;
      }
    m_deferred_query_free_handler.clear ();

    for (size_t i = 0; i < m_query_handlers.size (); i++)
      {
	if (m_query_handlers[i] != nullptr)
	  {
	    delete m_query_handlers[i];
	    m_query_handlers[i] = nullptr;
	  }
      }
    m_query_handlers.clear ();
    m_live_query_handlers = 0;

    m_sql_handler_map.clear ();
    m_qid_handler_map.clear ();
  }

  query_handler *
  callback_handler::get_query_handler_by_query_id (const uint64_t qid)
  {
    const auto &iter = m_qid_handler_map.find (qid);
    if (iter == m_qid_handler_map.end() )
      {
	return nullptr;
      }
    else
      {
	return get_query_handler_by_id (iter->second);
      }
  }

  query_handler *
  callback_handler::get_query_handler_by_sql (const std::string &sql, std::function<bool (query_handler *)> cond)
  {
    for (auto it = m_sql_handler_map.lower_bound (sql); it != m_sql_handler_map.upper_bound (sql); it++)
      {
	query_handler *handler = get_query_handler_by_id (it->second);
	if (handler != nullptr && cond (handler))
	  {
	    /* found */
	    return handler;
	  }
      }

    return nullptr;
  }

  std::queue <cubmem::extensible_block> &
  callback_handler::get_data_queue ()
  {
    return m_data_queue;
  }

  //////////////////////////////////////////////////////////////////////////
  // Global method callback handler interface
  //////////////////////////////////////////////////////////////////////////
#if defined (SERVER_MODE)
  /* the folded server: the handler is the session's (one CAS served one session); its query handles refer to the
   * session's workspace */
  callback_handler *
  get_callback_handler (void)
  {
    client_session_context *ctx = csc_current ();
    if (ctx->method_callback_handler == nullptr)
      {
	ctx->method_callback_handler = new callback_handler (100);
      }
    return ctx->method_callback_handler;
  }
#else
  /*
   * per-thread handler for multiple connections: the query handlers belong to the workspace of each thread.
   * It is allocated on first use and released by method_callback_final (). A thread_local object is not used,
   * because its destructor runs before the atexit handlers in exit () (e.g., boot_shutdown_client_at_exit ()).
   */
  static CUB_THREAD_LOCAL callback_handler *handler = nullptr;

  callback_handler *
  get_callback_handler (void)
  {
    if (handler == nullptr)
      {
	handler = new callback_handler (100);
      }
    return handler;
  }

  static void
  destroy_callback_handler (void)
  {
    if (handler != nullptr)
      {
	handler->clear_all_query_handlers ();
	delete handler;
	handler = nullptr;
      }
  }
#endif

  bool
  callback_handler::has_retained_resources () const
  {
    return !m_deferred_query_free_handler.empty () || !m_data_queue.empty () || m_live_query_handlers > 0;
  }
}

#if defined (SERVER_MODE)
/* csc_teardown, in the session's bracket, before ws_final */
void
method_callback_session_final (void)
{
  client_session_context *ctx = csc_current ();
  if (ctx->method_callback_handler != nullptr)
    {
      ctx->method_callback_handler->clear_all_query_handlers ();
      delete ctx->method_callback_handler;
      ctx->method_callback_handler = nullptr;
    }
}

/* boot_client_all_finalize (): the bracket's session, if any */
void
method_callback_final (void)
{
  if (csc_bracket_is_active ())
    {
      method_callback_session_final ();
    }
}
#else
/* called from boot_client_all_finalize () before ws_final () */
void
method_callback_final (void)
{
  cubmethod::destroy_callback_handler ();
}
#endif
