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
 * jsp_cl.cpp - Java Stored Procedure Client Module Source
 */

#ident "$Id$"

#include "config.h"

#include <assert.h>
#if !defined(WINDOWS)
#include <sys/socket.h>
#else /* not WINDOWS */
#include <winsock2.h>
#endif /* not WINDOWS */

#include <vector>
#include <functional>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

#include "authenticate.h"
#include "error_manager.h"
#include "memory_alloc.h"
#include "dbtype.h"
#include "parser.h"
#include "parser_message.h"
#include "object_domain.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "db.h"
#include "object_accessor.h"
#include "set_object.h"
#include "locator_cl.h"
#include "transaction_cl.h"
#include "schema_manager.h"
#include "numeric_opfunc.h"
#include "jsp_cl.h"
#include "system_parameter.h"
#include "network_interface_cl.h"
#include "unicode_support.h"
#include "dbtype.h"
#include "pl_comm.h"
#include "pl_struct_compile.hpp"
#include "sp_catalog.hpp"
#include "authenticate_access_auth.hpp"
#include "pl_signature.hpp"
#include "oid.h"
#include "intl_support.h"
#include "string_buffer.hpp"
#include "db_value_printer.hpp"
#include "execute_statement.h"
#include "sp_context_rules.hpp"

#define PT_NODE_PKG_COMMENT(node) \
  (((node)->info.pkg.comment == NULL) ? "" : \
   (char *) (node)->info.pkg.comment->info.value.data_value.str->bytes)

#define PT_NODE_PKG_NAME(node) \
  (((node)->info.pkg.name == NULL) ? "" : \
   (node)->info.pkg.name->info.name.original)

#define PT_NODE_SP_NAME(node) \
  (((node)->info.sp.name == NULL) ? "" : \
   (node)->info.sp.name->info.name.original)

#define PT_NODE_SP_TYPE(node) \
  ((node)->info.sp.type)

#define PT_NODE_SP_RETURN_TYPE(node) \
  ((node)->info.sp.ret_type->info.name.original)

#define PT_NODE_SP_BODY(node) \
  ((node)->info.sp.body)

#define PT_NODE_SP_LANG(node) \
  ((node)->info.sp.body->info.sp_body.lang)

#define PT_NODE_SP_ARGS(node) \
  ((node)->info.sp.param_list)

#define PT_NODE_SP_IMPL(node) \
  ((node)->info.sp.body->info.sp_body.impl->info.value.data_value.str->bytes)

#define PT_NODE_SP_JAVA_METHOD(node) \
  ((node)->info.sp.body->info.sp_body.decl->info.value.data_value.str->bytes)

#define PT_NODE_SP_AUTHID(node) \
  ((node)->info.sp.auth_id)

#define PT_NODE_SP_DETERMINISTIC_TYPE(node) \
  ((node)->info.sp.dtrm_type)

#define PT_NODE_SP_PARALLEL_ENABLE(node) \
  ((node)->info.sp.parallel_enable)

#define PT_NODE_SP_COMMENT(node) \
  (((node)->info.sp.comment == NULL) ? "" : \
   (char *) (node)->info.sp.comment->info.value.data_value.str->bytes)

#define PT_NODE_SP_ARG_NAME(node) \
  (((node)->info.sp_param.name == NULL) ? "" : \
   (node)->info.sp_param.name->info.name.original)

#define PT_NODE_SP_ARG_COMMENT(node) \
  (((node)->info.sp_param.comment == NULL) ? "" : \
   (char *) (node)->info.sp_param.comment->info.value.data_value.str->bytes)

#define MAX_CALL_COUNT  16

#define MAX_ARG_COUNT 64

static int server_port = -1;
static int call_cnt = 0;
static bool is_prepare_call[MAX_CALL_COUNT] = { false, };

static SP_TYPE_ENUM jsp_map_pt_misc_to_sp_type (PT_MISC_TYPE pt_enum);
static SP_MODE_ENUM jsp_map_pt_misc_to_sp_mode (PT_MISC_TYPE pt_enum);
static PT_MISC_TYPE jsp_map_sp_type_to_pt_misc (SP_TYPE_ENUM sp_type);
static SP_DIRECTIVE_ENUM jsp_map_pt_to_sp_authid (PT_MISC_TYPE pt_authid);
static SP_DIRECTIVE_ENUM jsp_map_pt_to_sp_dtrm_type (PT_MISC_TYPE pt_dtrm_type, SP_DIRECTIVE_ENUM directive);

static char *jsp_check_stored_procedure_name (const char *str);
static char *jsp_user_specified_name (const char *str);
static int jsp_check_overflow_args (PARSER_CONTEXT *parser, PT_NODE *node, int num_params, int num_args);
static int jsp_check_out_param_in_query (PARSER_CONTEXT *parser, PT_NODE *node, int arg_mode);
static int jsp_check_param_type_supported  (DB_TYPE type, int mode);

static int jsp_create_stored_procedure_internal (PARSER_CONTEXT *parser, PT_NODE *statement,
    bool is_system_generated);
static int drop_stored_procedure (const char *name, SP_TYPE_ENUM expected_type, bool allow_system_generated);
static int replace_stored_procedure (MOP *sp_mop_p, SP_INFO &sp_info);
static int check_stored_procedure_modifiable (const char *name, SP_TYPE_ENUM expected_type, MOP *sp_mop_p,
    MOP *owner_p, bool allow_system_generated, bool is_replace);
static int drop_stored_procedure_args (MOP sp_mop);
static int drop_stored_procedure_code (MOP sp_mop);

static const char *jsp_pl_call_name (PARSER_CONTEXT *parser, PT_NODE *node);

extern bool ssl_client;

static MOP
jsp_find_pkg (const char *unique_name)
{
  MOP mop = NULL;
  DB_VALUE value;
  int save;

  if (!unique_name || unique_name[0] == '\0')
    {
      return NULL;
    }

  AU_SAVE_AND_DISABLE (save);

  db_make_string (&value, unique_name);
  mop = db_find_unique (db_find_class (CT_PACKAGE_NAME), PKG_ATTR_UNIQUE_NAME, &value);

  if (er_errid () == ER_OBJ_OBJECT_NOT_FOUND)
    {
      er_clear ();
      AU_RESTORE (save);
      return NULL;
    }

  AU_RESTORE (save);

  return mop;
}

/*
 * jsp_is_system_generated_pkg - is the package a system generated one, such as the built-in dbms_output?
 *   return: error code
 *   pkg_mop(in): a _db_package object
 *   is_system(out): the answer
 */
int
jsp_is_system_generated_pkg (MOP pkg_mop, bool *is_system)
{
  DB_VALUE flags_val;
  int save, err;

  *is_system = false;

  AU_SAVE_AND_DISABLE (save);
  err = db_get (pkg_mop, PKG_ATTR_FLAGS, &flags_val);
  AU_RESTORE (save);
  if (err != NO_ERROR)
    {
      return err;
    }

  *is_system = (db_get_int (&flags_val) & PKG_FLAGS_SYSTEM_GENERATED) != 0;
  return NO_ERROR;
}

/*
 * jsp_is_system_generated_sp - is the routine a system generated one, such as a built-in dbms_output routine?
 *   return: error code
 *   sp_mop(in): a _db_stored_procedure object
 *   is_system(out): the answer
 */
int
jsp_is_system_generated_sp (MOP sp_mop, bool *is_system)
{
  DB_VALUE generated_val;
  int save, err;

  *is_system = false;

  AU_SAVE_AND_DISABLE (save);
  err = db_get (sp_mop, SP_ATTR_IS_SYSTEM_GENERATED, &generated_val);
  AU_RESTORE (save);
  if (err != NO_ERROR)
    {
      return err;
    }

  *is_system = !DB_IS_NULL (&generated_val) && db_get_int (&generated_val) == 1;
  return NO_ERROR;
}

/*
 * jsp_is_existing_stored_procedure
 *   return: name is exist then return true
 *                         else return false
 *   name(in): find java stored procedure name
 *
 * Note:
 */

int
jsp_is_existing_stored_procedure (const char *name)
{
  MOP mop = jsp_find_stored_procedure (name);
  if (mop == NULL)
    {
      int error = er_errid ();

      /* a lookup that failed does not tell the procedure is missing; leave the error to the caller */
      if (ER_IS_SERVER_DOWN_ERROR (error) || ER_IS_LOCK_TIMEOUT_ERROR (error) || error == ER_LK_PAGE_TIMEOUT
	  || error == ER_INTERRUPTED)
	{
	  return false;
	}
    }
  er_clear ();
  return mop != NULL;
}

/*
 * jsp_is_lookup_failure - did a routine or package lookup fail, rather than find nothing?
 *   return: true for a server down, lock timeout, page timeout or interrupt
 *   error(in): the error the lookup left
 *
 * Note: such a lookup does not tell the object is missing, so its error is left to the caller (CBRD-27549).
 */
bool
jsp_is_lookup_failure (int error)
{
  return ER_IS_SERVER_DOWN_ERROR (error) || ER_IS_LOCK_TIMEOUT_ERROR (error) || error == ER_LK_PAGE_TIMEOUT
	 || error == ER_INTERRUPTED;
}

int
jsp_is_existing_package (const char *name)
{
  MOP mop = jsp_find_package (name);
  if (mop == NULL && jsp_is_lookup_failure (er_errid ()))
    {
      return false;
    }
  er_clear ();
  return mop != NULL;
}

/*
 * jsp_find_stored_procedure
 *   return: MOP
 *   name(in): find java stored procedure name
 *
 * Note:
 */

MOP
jsp_find_stored_procedure (const char *name)
{
  MOP mop = NULL;
  DB_VALUE value;
  int save, err = NO_ERROR;
  char *checked_name;

  if (!name)
    {
      return NULL;
    }

  AU_SAVE_AND_DISABLE (save);

  checked_name = jsp_check_stored_procedure_name (name);
  db_make_string (&value, checked_name);
  mop = db_find_unique (db_find_class (CT_STORED_PROC_NAME), SP_ATTR_UNIQUE_NAME, &value);

  if (er_errid () == ER_OBJ_OBJECT_NOT_FOUND)
    {
      er_clear ();

      /* This is the case when the loaddb utility is executed with the --no-user-specified-name option as the dba user.
       * It looks for routines unloaded from versions under 11.4, which have no package routines
       * (<user>.<package>.<routine>). */
      const char *dot = strchr (checked_name, '.');
      if (db_client_type_is_loaddb_compat () /*latest compat client type */
	  && (dot == NULL || strchr (dot + 1, '.') == NULL))
	{
	  err = jsp_find_sp_of_another_owner (checked_name, &mop);
	}
      else
	{
	  err = ER_SP_NOT_EXIST;
	  // checked_name is empty when name cannot be a routine name (e.g. its owner is too long)
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, err, 1, checked_name[0] != '\0' ? checked_name : name);
	}
    }

  if (err != NO_ERROR)
    {
      mop = NULL;
    }

  free_and_init (checked_name);
  AU_RESTORE (save);

  return mop;
}

/*
 * jsp_find_package
 *   return: MOP
 *   name(in): package name (with or without owner prefix)
 *
 * Note: normalizes the name (owner prefix + downcase) like jsp_find_stored_procedure,
 *       then looks up the package object in _db_package.
 */
MOP
jsp_find_package (const char *name)
{
  if (!name)
    {
      return NULL;
    }

  char *checked_name = jsp_user_specified_name (name);
  MOP mop = jsp_find_pkg (checked_name);
  if (!mop)
    {
      if (er_errid() == NO_ERROR)
	{
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_PKG_NOT_EXIST, 1, checked_name);
	}
    }

  free_and_init (checked_name);

  return mop;
}

/*
 * jsp_find_stored_procedure_code
 *   return: MOP
 *   name(in): find java stored procedure name
 *
 * Note:
 */

MOP
jsp_find_stored_procedure_code (const char *name)
{
  MOP mop = NULL;
  DB_VALUE value;
  int save;

  if (!name)
    {
      return NULL;
    }

  AU_SAVE_AND_DISABLE (save);

  db_make_string (&value, name);
  mop = db_find_unique (db_find_class (CT_STORED_PROC_CODE_NAME), SP_CODE_ATTR_NAME, &value);

  if (er_errid () == ER_OBJ_OBJECT_NOT_FOUND)
    {
      er_clear ();
    }

  AU_RESTORE (save);

  return mop;
}

/*
 * jsp_find_sp_of_another_owner
 *   return: if fail return error code
 *   name(in): find java stored procedure name
 *   return_mop(in): retrieves the name of a java stored procedure and returns its MOP value.
 *
 * Note: This is a function for finding the unique_name of an SP when running the loaddb utility with the --no-user-specified-name option as a dba user.
 */

int
jsp_find_sp_of_another_owner (const char *name, MOP *return_mop)
{
  int error = NO_ERROR;
  DB_VALUE value;
  char other_class_name[DB_MAX_IDENTIFIER_LENGTH];
  other_class_name[0] = '\0';
  *return_mop = NULL;

  error = do_find_stored_procedure_by_query (name, other_class_name, DB_MAX_IDENTIFIER_LENGTH);
  if (other_class_name[0] != '\0')
    {
      if (db_get_client_statement_type () == CUBRID_STMT_CREATE_STORED_PROCEDURE)
	{
	  /* maybe unloaded from version 11.4+ or later */
	  db_set_client_type (DB_CLIENT_TYPE_LOADDB_UTILITY);

	  error = ER_SP_NOT_EXIST;
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, error, 1, name);

	  return error;
	}

      db_make_string (&value, other_class_name);
      *return_mop = db_find_unique (db_find_class (CT_STORED_PROC_NAME), SP_ATTR_UNIQUE_NAME, &value);
      if (er_errid () == ER_OBJ_OBJECT_NOT_FOUND)
	{
	  error = ER_SP_NOT_EXIST;
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, error, 1, other_class_name);
	}
    }

  return error;
}

/*
 * jsp_check_out_param_in_query
 *
 * Note:
 */

static int
jsp_check_out_param_in_query (PARSER_CONTEXT *parser, PT_NODE *node, int arg_mode)
{
  int error = NO_ERROR;

  assert ((node) && (node)->node_type == PT_METHOD_CALL);

  if (node->info.method_call.call_or_expr != PT_IS_CALL_STMT)
    {
      // check out parameters
      if (arg_mode != SP_MODE_IN)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SP_OUT_ARGS_EXISTS_IN_QUERY,
		      node->info.method_call.method_name->info.name.original);
	  error = ER_PT_SEMANTIC;
	}
    }

  return error;
}

/*
 * jsp_check_out_args_of_call - check the arguments for the OUT and IN OUT parameters of a CALL statement
 *   return: error code
 *   parser(in): parser context
 *   node(in): a PT_METHOD_CALL node of a CALL statement that calls a stored procedure or function
 *
 * Note: An argument for an OUT or IN OUT parameter must be a bind variable, a ? or a csql :name.
 *       A ? is rejected too when a USING clause binds it, since USING binds IN values only.
 *       That is PL/CSQL EXECUTE IMMEDIATE and a SQL EXECUTE.
 *       This runs in the semantic check so that CREATE TRIGGER and PREPARE fail early,
 *       and before hostvar_late_binding turns a ? into a value.
 *       A SQL EXECUTE is checked at each EXECUTE, not at its PREPARE.
 *       A statement already prepared or a trigger action already compiled is not checked again
 *       when the procedure is redefined.
 */

int
jsp_check_out_args_of_call (PARSER_CONTEXT *parser, PT_NODE *node)
{
  assert (node != NULL && node->node_type == PT_METHOD_CALL);

  PT_NODE *method_name_node = node->info.method_call.method_name;
  const char *name;
  if (PT_NAME_RESOLVED (method_name_node))
    {
      int custom_print_saved = parser->custom_print;
      parser->custom_print |= PT_SUPPRESS_QUOTES;
      parser->custom_print &= ~PT_PRINT_QUOTES;
      name = parser_print_tree (parser, method_name_node);
      parser->custom_print = custom_print_saved;
    }
  else
    {
      name = PT_NAME_ORIGINAL (method_name_node);
    }

  MOP mop_p = jsp_find_stored_procedure (name);
  if (mop_p == NULL)
    {
      /* A missing procedure or EXECUTE privilege is reported when the statement runs. */
      er_clear ();
      return NO_ERROR;
    }

  int save;
  AU_SAVE_AND_DISABLE (save);

  if (jsp_check_execute_authorization (mop_p) != NO_ERROR)
    {
      er_clear ();
      AU_RESTORE (save);
      return NO_ERROR;
    }

  /* If the catalog cannot be read, the check is skipped and the statement fails when it runs. */
  int error = NO_ERROR;
  bool unreadable = false;
  DB_VALUE args_val;
  db_make_null (&args_val);
  if (db_get (mop_p, SP_ATTR_ARGS, &args_val) != NO_ERROR)
    {
      unreadable = true;
    }
  else if (!DB_IS_NULL (&args_val))
    {
      DB_SET *param_set = db_get_set (&args_val);
      int num_params = set_size (param_set);

      /* Too many arguments are reported as a count error when the statement runs. */
      PT_NODE *arg = node->info.method_call.arg_list;
      if (pt_length_of_list (arg) > num_params)
	{
	  arg = NULL;
	}

      for (int i = 0; i < num_params && arg != NULL; i++, arg = arg->next)
	{
	  DB_VALUE param_val, mode_val;
	  if (set_get_element (param_set, i, &param_val) != NO_ERROR)
	    {
	      unreadable = true;
	      break;
	    }

	  MOP param_mop = db_get_object (&param_val);
	  bool read_ok = (param_mop != NULL && db_get (param_mop, SP_ARG_ATTR_MODE, &mode_val) == NO_ERROR);
	  db_value_clear (&param_val);
	  if (!read_ok)
	    {
	      unreadable = true;
	      break;
	    }

	  int mode = db_get_int (&mode_val);
	  if (mode == SP_MODE_IN)
	    {
	      continue;
	    }

	  bool in_only_bind = false;
	  if (PT_IS_HOSTVAR (arg) && parser->flag.is_in_only_bind)
	    {
	      in_only_bind = true;
	    }
	  else if (PT_IS_HOSTVAR (arg) || PT_IS_PARAMETER (arg))
	    {
	      continue;
	    }

	  /* Show the unique name from the catalog, as jsp_check_out_param_in_query does. */
	  char unique_name[DB_MAX_IDENTIFIER_LENGTH + 1] = { '\0' };
	  const char *shown_name = jsp_get_unique_name (mop_p, unique_name, DB_MAX_IDENTIFIER_LENGTH);
	  if (shown_name == NULL)
	    {
	      er_clear ();
	      shown_name = name;
	    }

	  int msg_no = MSGCAT_SEMANTIC_SP_OUT_ARG_NOT_BIND_VARIABLE;
	  if (in_only_bind)
	    {
	      msg_no = MSGCAT_SEMANTIC_SP_IN_BIND_TO_OUT_PARAM;
	    }
	  PT_ERRORmf3 (parser, arg, MSGCAT_SET_PARSER_SEMANTIC, msg_no, i + 1, shown_name,
		       (mode == SP_MODE_OUT) ? "OUT" : "IN OUT");
	  error = ER_PT_SEMANTIC;
	  break;
	}
    }
  db_value_clear (&args_val);
  if (unreadable)
    {
      er_clear ();
    }

  AU_RESTORE (save);
  return error;
}

/*
 * jsp_check_param_type_supported
 *
 * Note:
 */

static int
jsp_check_param_type_supported (DB_TYPE type, int mode)
{
  switch (type)
    {
    case DB_TYPE_INTEGER:
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_STRING:
    case DB_TYPE_OBJECT:
    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
    case DB_TYPE_TIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_DATE:
    case DB_TYPE_MONETARY:
    case DB_TYPE_SHORT:
    case DB_TYPE_NUMERIC:
    case DB_TYPE_CHAR:
    case DB_TYPE_BIGINT:
    case DB_TYPE_DATETIME:
      return NO_ERROR;
      break;

    case DB_TYPE_RESULTSET:
      if (mode != SP_MODE_OUT)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_CANNOT_INPUT_RESULTSET, 0);
	}
      else if (!jsp_is_prepare_call ())
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_CANNOT_RETURN_RESULTSET, 0);
	}
      else
	{
	  return NO_ERROR;
	}
      break;

    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_NOT_SUPPORTED_ARG_TYPE, 1, pr_type_name (type));
      break;
    }

  return er_errid ();
}

/*
 * jsp_check_return_type_supported
 *
 * Note:
 */

int
jsp_check_return_type_supported (DB_TYPE type)
{
  switch (type)
    {
    case DB_TYPE_NULL:
    case DB_TYPE_INTEGER:
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_STRING:
    case DB_TYPE_OBJECT:
    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
    case DB_TYPE_TIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_DATE:
    case DB_TYPE_MONETARY:
    case DB_TYPE_SHORT:
    case DB_TYPE_NUMERIC:
    case DB_TYPE_CHAR:
    case DB_TYPE_BIGINT:
    case DB_TYPE_DATETIME:
      return NO_ERROR;
    case DB_TYPE_RESULTSET:
      if (!jsp_is_prepare_call ())
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_CANNOT_RETURN_RESULTSET, 0);
	}
      break;

    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_NOT_SUPPORTED_RETURN_TYPE, 1, pr_type_name (type));
      break;
    }

  return er_errid ();
}

/*
 * jsp_get_return_type - Return Java Stored Procedure Type
 *   return: if fail return error code
 *           else return Java Stored Procedure Type
 *   name(in): java stored procedure name
 *
 * Note:
 */

int
jsp_get_return_type (const char *name)
{
  DB_OBJECT *mop_p;
  DB_VALUE return_type;
  int err;
  int save;

  AU_SAVE_AND_DISABLE (save);

  mop_p = jsp_find_stored_procedure (name);
  if (mop_p == NULL)
    {
      AU_RESTORE (save);

      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  err = db_get (mop_p, SP_ATTR_RETURN_TYPE, &return_type);
  if (err != NO_ERROR)
    {
      AU_RESTORE (save);
      return err;
    }

  AU_RESTORE (save);
  return db_get_int (&return_type);
}

/*
 * jsp_get_sp_type - Return Java Stored Procedure Type
 *   return: if fail return error code
 *           else return Java Stored Procedure Type
 *   name(in): java stored procedure name
 *
 * Note:
 */

int
jsp_get_sp_type (const char *name)
{
  DB_OBJECT *mop_p;
  DB_VALUE sp_type_val;
  int err;
  int save;

  AU_SAVE_AND_DISABLE (save);

  mop_p = jsp_find_stored_procedure (name);
  if (mop_p == NULL)
    {
      AU_RESTORE (save);

      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  /* check type */
  err = db_get (mop_p, SP_ATTR_SP_TYPE, &sp_type_val);
  if (err != NO_ERROR)
    {
      AU_RESTORE (save);
      return err;
    }

  AU_RESTORE (save);
  return jsp_map_sp_type_to_pt_misc ((SP_TYPE_ENUM) db_get_int (&sp_type_val));
}

/*
 * jsp_is_sp_parallel_eligible - check whether the named stored procedure may run inside
 *                               a parallel execution path
 *   return: true only when the SP carries the PARALLEL_ENABLE declaration (same policy as
 *           px_sp_is_parallel_eligible; the declaration is trusted without verification)
 *   name(in): stored procedure name
 *
 * Note: name-based catalog lookup for judges that see the parse tree instead of a
 *       pl_signature (parallel hash join). Any lookup failure means "not eligible";
 *       no error is propagated (the caller is an optimizer check).
 */
bool
jsp_is_sp_parallel_eligible (const char *name)
{
#if defined (CS_MODE)
  DB_OBJECT *mop_p;
  DB_VALUE directive_val;
  int save;
  bool eligible = false;

  AU_SAVE_AND_DISABLE (save);
  er_stack_push ();

  mop_p = jsp_find_stored_procedure (name);
  if (mop_p != NULL && db_get (mop_p, SP_ATTR_DIRECTIVE, &directive_val) == NO_ERROR)
    {
      eligible = (db_get_int (&directive_val) & SP_DIRECTIVE_ENUM::SP_DIRECTIVE_PARALLEL_ENABLE) != 0;
    }

  er_stack_pop ();
  AU_RESTORE (save);

  return eligible;
#else
  /* Only the client compiles a plan that a server can run in parallel; SA_MODE has no parallel
   * hash join at all (px_hash_join is built into the server target alone), so answering "not
   * eligible" here costs nothing. */
  (void) name;
  return false;
#endif
}

/*
 * jsp_is_sp_deterministic - whether the stored function a call node names is declared DETERMINISTIC
 *   return: true only with the DETERMINISTIC declaration; a lookup failure is false and raises no error
 *   node(in): PT_METHOD_CALL of a stored procedure or function
 *
 * Note: the result reuse check (memoize, correlated subquery cache) reads it from the parse tree, in CS and SA
 *       alike (CBRD-27993).
 */
bool
jsp_is_sp_deterministic (PARSER_CONTEXT *parser, PT_NODE *node)
{
  DB_OBJECT *mop_p;
  DB_VALUE directive_val;
  int save;
  bool deterministic = false;
  const char *name = jsp_pl_call_name (parser, node);

  if (name == NULL)
    {
      return false;
    }

  AU_SAVE_AND_DISABLE (save);
  er_stack_push ();

  mop_p = jsp_find_stored_procedure (name);
  if (mop_p != NULL && db_get (mop_p, SP_ATTR_DIRECTIVE, &directive_val) == NO_ERROR)
    {
      deterministic = (db_get_int (&directive_val) & SP_DIRECTIVE_ENUM::SP_DIRECTIVE_DETERMINISTIC) != 0;
    }

  er_stack_pop ();
  AU_RESTORE (save);

  return deterministic;
}

bool
jsp_get_call_params (PARSER_CONTEXT *parser, PT_NODE *node, DB_TYPE &return_type, std::vector<sp_arg_info> &params)
{
  DB_OBJECT *mop_p, *arg_mop_p;
  DB_VALUE value, args, elem;
  DB_SET *param_set;
  int save, num_args = 0, i;
  bool readable = false;
  const char *name = jsp_pl_call_name (parser, node);

  params.clear ();
  return_type = DB_TYPE_NULL;
  if (name == NULL)
    {
      return false;
    }

  db_make_null (&args);
  db_make_null (&elem);

  AU_SAVE_AND_DISABLE (save);
  er_stack_push ();

  mop_p = jsp_find_stored_procedure (name);
  if (mop_p == NULL || jsp_check_execute_authorization (mop_p) != NO_ERROR
      || db_get (mop_p, SP_ATTR_RETURN_TYPE, &value) != NO_ERROR)
    {
      goto end;
    }
  return_type = (DB_TYPE) db_get_int (&value);
  pr_clear_value (&value);

  if (db_get (mop_p, SP_ATTR_ARG_COUNT, &value) != NO_ERROR)
    {
      goto end;
    }
  num_args = db_get_int (&value);
  pr_clear_value (&value);

  if (num_args > 0)
    {
      if (db_get (mop_p, SP_ATTR_ARGS, &args) != NO_ERROR)
	{
	  goto end;
	}
      param_set = db_get_set (&args);
      for (i = 0; i < num_args; i++)
	{
	  sp_arg_info param;

	  if (set_get_element (param_set, i, &elem) != NO_ERROR)
	    {
	      goto end;
	    }
	  arg_mop_p = db_get_object (&elem);
	  if (arg_mop_p == NULL || db_get (arg_mop_p, SP_ARG_ATTR_MODE, &value) != NO_ERROR)
	    {
	      goto end;
	    }
	  param.mode = (SP_MODE_ENUM) db_get_int (&value);
	  pr_clear_value (&value);

	  if (db_get (arg_mop_p, SP_ARG_ATTR_DATA_TYPE, &value) != NO_ERROR)
	    {
	      goto end;
	    }
	  param.data_type = (DB_TYPE) db_get_int (&value);
	  pr_clear_value (&value);

	  if (db_get (arg_mop_p, SP_ARG_ATTR_ARG_NAME, &value) != NO_ERROR)
	    {
	      goto end;
	    }
	  if (!DB_IS_NULL (&value))
	    {
	      param.arg_name = db_get_string (&value);
	    }
	  pr_clear_value (&value);

	  params.push_back (param);
	  pr_clear_value (&elem);
	}
    }
  readable = true;

end:
  pr_clear_value (&elem);
  pr_clear_value (&args);
  er_stack_pop ();
  AU_RESTORE (save);

  if (!readable)
    {
      params.clear ();
      return_type = DB_TYPE_NULL;
    }
  return readable;
}

/* the catalog name of the routine a PT_METHOD_CALL calls */
static const char *
jsp_pl_call_name (PARSER_CONTEXT *parser, PT_NODE *node)
{
  PT_NODE *method_name_node = node->info.method_call.method_name;
  const char *name;

  if (method_name_node == NULL)
    {
      return NULL;
    }
  if (PT_NAME_RESOLVED (method_name_node))
    {
      int custom_print_saved = parser->custom_print;
      parser->custom_print |= PT_SUPPRESS_QUOTES;
      parser->custom_print &= ~PT_PRINT_QUOTES;
      name = parser_print_tree (parser, method_name_node);
      parser->custom_print = custom_print_saved;
    }
  else
    {
      name = PT_NAME_ORIGINAL (method_name_node);
    }
  return name;
}

MOP
jsp_get_owner (MOP mop_p)
{
  int save;
  DB_VALUE value;

  AU_SAVE_AND_DISABLE (save);

  /* check type */
  int err = db_get (mop_p, SP_ATTR_OWNER, &value);
  if (err != NO_ERROR)
    {
      AU_RESTORE (save);
      return NULL;
    }

  MOP owner = db_get_object (&value);

  AU_RESTORE (save);
  return owner;
}

char *
jsp_get_unique_name (MOP mop_p, char *buf, int buf_size)
{
  int save;
  DB_VALUE value;
  int err = NO_ERROR;

  assert (buf != NULL);
  assert (buf_size > 0);

  if (mop_p == NULL)
    {
      ERROR_SET_WARNING (err, ER_SM_INVALID_ARGUMENTS);
      buf[0] = '\0';
      return NULL;
    }

  AU_SAVE_AND_DISABLE (save);

  /* check type */
  err = db_get (mop_p, CT_COMMON_ATTR_UNIQUE_NAME, &value);
  if (err != NO_ERROR)
    {
      AU_RESTORE (save);
      return NULL;
    }

  strncpy (buf, db_get_string (&value), buf_size);
  pr_clear_value (&value);

  AU_RESTORE (save);
  return buf;
}

/*
 * jsp_get_owner_name - Return Java Stored Procedure'S Owner nmae
 *   return: if fail return MULL
 *           else return Java Stored Procedure Type
 *   name(in): java stored procedure name
 *
 * Note:
 */

char *
jsp_get_owner_name (const char *name, char *buf, int buf_size)
{
  DB_OBJECT *mop_p;
  DB_VALUE value;
  int err;
  int save;

  assert (buf != NULL);
  assert (buf_size > 0);

  if (name == NULL || name[0] == '\0')
    {
      ERROR_SET_WARNING (err, ER_SM_INVALID_ARGUMENTS);
      buf[0] = '\0';
      return NULL;
    }

  AU_SAVE_AND_DISABLE (save);

  mop_p = jsp_find_stored_procedure (name);
  if (mop_p == NULL)
    {
      AU_RESTORE (save);

      assert (er_errid () != NO_ERROR);
      return NULL;
    }

  /* check type */
  err = db_get (mop_p, SP_ATTR_OWNER, &value);
  if (err != NO_ERROR)
    {
      AU_RESTORE (save);
      return NULL;
    }

  MOP owner = db_get_object (&value);
  if (owner != NULL)
    {
      DB_VALUE value2;
      err = db_get (owner, "name", &value2);
      if (err == NO_ERROR)
	{
	  strncpy (buf, db_get_string (&value2), buf_size);
	}
      pr_clear_value (&value2);
    }
  pr_clear_value (&value);

  AU_RESTORE (save);
  return buf;
}



static PT_MISC_TYPE
jsp_map_sp_type_to_pt_misc (SP_TYPE_ENUM sp_type)
{
  if (sp_type == SP_TYPE_PROCEDURE)
    {
      return PT_SP_PROCEDURE;
    }
  else
    {
      return PT_SP_FUNCTION;
    }
}

/*
 * jsp_free_arguments () - free the argument values jsp_evaluate_arguments () made
 *   arg_list(in): the argument list of the CALL
 *   args(in/out): the argument values, emptied
 */
static void
jsp_free_arguments (PT_NODE *arg_list, std::vector <std::reference_wrapper <DB_VALUE>> &args)
{
  PT_NODE *vc = arg_list;

  for (int i = 0; i < (int) args.size () && vc != NULL; i++, vc = vc->next)
    {
      DB_VALUE &arg = args[i];

      if (PT_IS_CONST (vc))
	{
	  /* the value belongs to the parse tree or the host variables, so free only the buffer packing it attached */
	  pr_clear_compressed_string (&arg);
	}
      else
	{
	  db_value_clear (&arg);
	  free (&arg);
	}
    }
  args.clear ();
}

static int
jsp_evaluate_arguments (PARSER_CONTEXT *parser, PT_NODE *statement,
			std::vector <std::reference_wrapper <DB_VALUE>> &args)
{
  assert (statement);
  assert (statement->node_type == PT_METHOD_CALL);

  PT_NODE *vc = statement->info.method_call.arg_list;
  while (vc)
    {
      DB_VALUE *db_value;

      /*
       * Don't clone host vars; they may actually be acting as output variables (e.g., a character array that is
       * intended to receive bytes from the method), and cloning will ensure that the results never make it to the
       * expected area.  Since pt_evaluate_tree() always clones its db_values we must not use pt_evaluate_tree() to
       * extract the db_value from a host variable; instead extract it ourselves. */
      if (PT_IS_CONST (vc))
	{
	  db_value = pt_value_to_db (parser, vc);
	}
      else
	{
	  db_value = (DB_VALUE *) malloc (sizeof (DB_VALUE));
	  if (db_value == NULL)
	    {
	      goto exit_on_error;
	    }

	  db_make_null (db_value);

	  /* must call pt_evaluate_tree */
	  pt_evaluate_tree_having_serial (parser, vc, db_value, 1);
	  if (pt_has_error (parser))
	    {
	      db_value_clear (db_value);
	      free (db_value);
	      goto exit_on_error;
	    }
	}

      args.emplace_back (std::ref (*db_value));
      vc = vc->next;
    }

  return NO_ERROR;

exit_on_error:

  jsp_free_arguments (statement->info.method_call.arg_list, args);

  return ER_FAILED;
}

/*
 * jsp_call_stored_procedure - call java stored procedure in constant folding
 *   return: call jsp failed return error code
 *   parser(in/out): parser environment
 *   statement(in): a statement node
 *
 * Note:
 */

int
jsp_call_stored_procedure (PARSER_CONTEXT *parser, PT_NODE *statement)
{
  int error = NO_ERROR;
  PT_NODE *method;
  const char *method_name;
  if (!statement || ! (method = statement->info.method_call.method_name) || method->node_type != PT_NAME)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      return er_errid ();
    }

  DB_VALUE ret_value;
  db_make_null (&ret_value);

  /* call sp */
  std::vector <std::reference_wrapper <DB_VALUE>> args;
  cubpl::pl_signature sig;
  bool flag_si_datetime = false;
  error = jsp_make_pl_signature (parser, statement, NULL, sig);
  if (error == NO_ERROR)
    {
      PT_NODE *default_next_node_list = jsp_get_default_expr_node_list (parser, sig, &flag_si_datetime);
      if (default_next_node_list != NULL && flag_si_datetime)
	{
	  error = db_ensure_server_info (parser, SI_SYS_DATETIME);
	}
      statement->info.method_call.arg_list = parser_append_node (default_next_node_list,
					     statement->info.method_call.arg_list);
      error = jsp_evaluate_arguments (parser, statement, args);
      if (pt_has_error (parser))
	{
	  pt_report_to_ersys (parser, PT_SEMANTIC);
	  error = er_errid ();
	}
    }

  if (error == NO_ERROR && locator_get_sig_interrupt () == 0)
    {
      std::vector <DB_VALUE> out_args;
      sp_depth_guard sql_guard (sp_In_sql_depth, statement->info.method_call.call_or_expr == PT_IS_MTHD_EXPR);

      error = pl_call (sig, args, out_args, ret_value);
      if (error == NO_ERROR)
	{
	  for (int i = 0, j = 0; i < sig.arg.arg_size; i++)
	    {
	      if (sig.arg.arg_mode[i] == SP_MODE_IN)
		{
		  continue;
		}

	      DB_VALUE &arg = args[i];
	      DB_VALUE &out_arg = out_args[j++];

	      db_value_clear (&arg);
	      db_value_clone (&out_arg, &arg);
	      db_value_clear (&out_arg);
	    }
	}
    }

  jsp_free_arguments (statement->info.method_call.arg_list, args);

  if (error == NO_ERROR)
    {
      /* Save the method result and its domain */
      statement->etc = (void *) db_value_copy (&ret_value);
      statement = pt_bind_type_from_dbval (parser, statement, &ret_value);

      PT_NODE *into = statement->info.method_call.to_return_var;

      const char *into_label;
      if (into != NULL && into->node_type == PT_NAME && (into_label = into->info.name.original) != NULL)
	{
	  /* create another DB_VALUE of the new instance for the label_table */
	  DB_VALUE *ins_value = db_value_copy (&ret_value);
	  error = pt_associate_label_with_value_check_reference (into_label, ins_value);
	}
    }

#if defined (CS_MODE)
  db_value_clear (&ret_value);
#endif

  return error;
}

/*
 * jsp_drop_stored_procedure - drop java stored procedure
 *   return: Error code
 *   parser(in/out): parser environment
 *   statement(in): a statement node
 *
 * Note:
 */

#define SAVEPOINT_DROP_STORED_PROC "DROPSTOREDPROC"

int
jsp_drop_stored_procedure (PARSER_CONTEXT *parser, PT_NODE *statement)
{
  const char *name;
  PT_MISC_TYPE type;
  PT_NODE *name_list, *p;
  int i;
  int err = NO_ERROR;

  CHECK_MODIFICATION_ERROR ();

  if (prm_get_bool_value (PRM_ID_BLOCK_DDL_STATEMENT))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BLOCK_DDL_STMT, 0);
      return ER_BLOCK_DDL_STMT;
    }

  name_list = statement->info.sp.name;
  type = PT_NODE_SP_TYPE (statement);

  // one statement can name several routines: none of them may stay dropped when one fails
  err = tran_system_savepoint (SAVEPOINT_DROP_STORED_PROC);
  if (err != NO_ERROR)
    {
      return err;
    }

  for (p = name_list, i = 0; p != NULL; p = p->next)
    {
      name = (char *) p->info.name.original;
      if (name == NULL || name[0] == '\0')
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_INVALID_NAME, 0);
	  err = er_errid ();
	  break;
	}

      err = drop_stored_procedure (name, jsp_map_pt_misc_to_sp_type (type), false);
      if (err != NO_ERROR)
	{
	  break;
	}
    }

  if (err != NO_ERROR)
    {
      tran_abort_upto_system_savepoint (SAVEPOINT_DROP_STORED_PROC);
    }

  return err;
}

/*
 * jsp_default_value_string
 *   return:
 *   parser(in/out): parser environment
 *   statement(in): a default_value node
 *
 * Note:
 */
static int
jsp_default_value_string (PARSER_CONTEXT *parser, PT_NODE *node, bool &is_null, std::string &out)
{
  int error = NO_ERROR;
  is_null = false;

  DB_DEFAULT_EXPR default_expr;
  pt_get_default_expression_from_data_default_node (parser, node, &default_expr);

  out.clear ();
  if (default_expr.default_expr_type != DB_DEFAULT_NONE)
    {
      if (default_expr.default_expr_op == T_TO_CHAR)
	{
	  out.append ("TO_CHAR(");
	}

      const char *default_value_expr_type_string = db_default_expression_string (default_expr.default_expr_type);
      if (default_value_expr_type_string != NULL)
	{
	  out.append (default_value_expr_type_string);
	}
      else
	{
	  out.append (parser_print_tree (parser, node));
	}

      if (default_expr.default_expr_op == T_TO_CHAR)
	{
	  if (default_expr.default_expr_format != NULL)
	    {
	      out.append (", \'");
	      out.append (default_expr.default_expr_format);
	      out.append ("\'");
	    }

	  out.append (")");
	}
    }
  else
    {
      PT_NODE *default_value = node->info.data_default.default_value;
      DB_VALUE *value = NULL;
      // do not use initialized db value
      if (default_value->info.value.db_value_is_initialized)
	{
	  default_value->info.value.db_value_is_initialized = false;
	}

      value = pt_value_to_db (parser, default_value);

      if (!DB_IS_NULL (value))
	{
	  if (TP_IS_CHAR_TYPE (db_value_domain_type (value)))
	    {
	      if (db_get_string_size (value) > DB_MAX_DEFAULT_EXPR_LENGTH)
		{
		  pt_reset_error (parser);
		  PT_ERRORmf (parser, default_value, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SP_PARAM_DEFAULT_STR_TOO_BIG,
			      DB_MAX_DEFAULT_EXPR_LENGTH);
		  return ER_SP_PARAM_DEFAULT_STR_TOO_BIG;
		}

	      out.append (db_get_string (value));
	    }
	  else
	    {
	      DB_VALUE tmp_val;
	      error = db_value_coerce (value, &tmp_val, db_type_to_db_domain (DB_TYPE_VARCHAR));
	      if (error == NO_ERROR)
		{
		  out.append (db_get_string (&tmp_val));
		  db_value_clear (&tmp_val);
		}
	    }
	}
      else
	{
	  // empty out is considered NULL
	  is_null = true;
	}
    }

  return error;
}

static MOP
jsp_find_pkg_code (const char *unique_name)
{
  MOP mop;
  DB_VALUE value;
  int save;

  if (!unique_name || !*unique_name)
    {
      return NULL;
    }

  AU_SAVE_AND_DISABLE (save);

  db_make_string (&value, unique_name);
  mop = db_find_unique (db_find_class (CT_PACKAGE_CODE_NAME), PKG_CODE_ATTR_PKG_UNIQUE_NAME, &value);
  pr_clear_value (&value);
  if (mop == NULL)
    {
      if (er_errid() == ER_OBJ_OBJECT_NOT_FOUND)
	{
	  er_clear();
	}
    }

  AU_RESTORE (save);

  return mop;
}

static int
jsp_get_pkg_scode (const char *unique_name, DB_VALUE *value, bool for_body)
{
  int err;
  MOP mop;
  const char *ret;
  int save;

  err = NO_ERROR;

  mop = jsp_find_pkg_code (unique_name);
  if (mop == NULL)
    {
      if (er_errid() != NO_ERROR)
	{
	  return er_errid();
	}
      db_make_null (value);
      return NO_ERROR;
    }

  AU_SAVE_AND_DISABLE (save);
  err = db_get (mop, for_body ? PKG_CODE_ATTR_SCODE_BODY : PKG_CODE_ATTR_SCODE_SPEC, value);
  AU_RESTORE (save);

  return err;
}

static int
jsp_get_pkg_scode_spec (const char *unique_name, DB_VALUE *value)
{
  return jsp_get_pkg_scode (unique_name, value, false);
}

static int
jsp_get_pkg_scode_body (const char *unique_name, DB_VALUE *value)
{
  return jsp_get_pkg_scode (unique_name, value, true);
}

static int
jsp_set_pkg_scode_body_and_ocode (const char *unique_name, MOP owner, const char *scode_body, const char *ocode)
{
  int err;
  int save;
  MOP mop;
  DB_OTMPL *obt;
  DB_VALUE value;
  DB_OBJECT *object;
  bool is_new_record;

  err = NO_ERROR;
  obt = NULL;
  is_new_record = false;

  AU_SAVE_AND_DISABLE (save);    // side effect 0

  mop = jsp_find_pkg_code (unique_name);
  if (mop == NULL)
    {
      // CREATE PACKAGE has not been executed and object code cannot have been created
      assert (!ocode);

      if (er_errid() != NO_ERROR)
	{
	  err = er_errid();
	  goto cleanup0;
	}

      // insert a new record and set

      DB_OBJECT *classobj;

      classobj = db_find_class (CT_PACKAGE_CODE_NAME);
      if (classobj == NULL)
	{
	  ASSERT_ERROR_AND_SET (err);
	  goto cleanup0;
	}

      obt = dbt_create_object_internal (classobj, false);      // side effect 1
      if (obt == NULL)
	{
	  ASSERT_ERROR_AND_SET (err);
	  goto cleanup0;
	}
      is_new_record = true;

      // set the unque_name of the new record
      db_make_string (&value, unique_name);
      err = dbt_put_internal (obt, PKG_CODE_ATTR_PKG_UNIQUE_NAME, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup1;
	}

      // set the owner of the new record
      db_make_object (&value, owner);
      err = dbt_put_internal (obt, PKG_CODE_ATTR_OWNER, &value);
      if (err != NO_ERROR)
	{
	  goto cleanup1;
	}

    }
  else
    {
      // at this point, ocode may or may not be null

      // set in the existing record

      obt = dbt_edit_object (mop);      // side effect 1
      if (obt == NULL)
	{
	  ASSERT_ERROR_AND_SET (err);
	  goto cleanup0;
	}
    }

  db_make_string (&value, scode_body);
  err = dbt_put_internal (obt, PKG_CODE_ATTR_SCODE_BODY, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup1;
    }

  if (ocode)
    {
      db_make_int (&value, SPOC_JAVA_JAR);  // currently, Java Jar only
      err = dbt_put_internal (obt, PKG_CODE_ATTR_OTYPE, &value);
      if (err != NO_ERROR)
	{
	  goto cleanup1;
	}

      db_make_string (&value, ocode);
      err = dbt_put_internal (obt, PKG_CODE_ATTR_OCODE, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup1;
	}
    }

  object = dbt_finish_object (obt);
  if (!object)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup1;
    }
  obt = NULL;   // side effect 1 cleaned

  err = locator_flush_instance (object);
  if (err != NO_ERROR)
    {
      // an existing record was only edited: deleting it would throw away the package's code
      if (is_new_record)
	{
	  obj_delete (object);
	}
      goto cleanup0;
    }

  AU_RESTORE (save);
  return NO_ERROR;

cleanup1:
  assert (obt);
  dbt_abort_object (obt);

cleanup0:
  AU_RESTORE (save);

  return err;
}

static int
jsp_set_pkg_compile_id (const char *unique_name, const char *compile_id)
{
  int err;
  int save;
  MOP pkg_mop, code_mop;
  DB_OTMPL *obt;
  DB_VALUE value, current_datetime;
  DB_OBJECT *object;

  err = NO_ERROR;
  obt = NULL;

  AU_SAVE_AND_DISABLE (save);    // side effect 0

  // compile_id lives in _db_package_code, but the package's updated_time still has to move
  code_mop = jsp_find_pkg_code (unique_name);
  if (code_mop == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup0;
    }

  obt = dbt_edit_object (code_mop);      // side effect 1
  if (obt == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup0;
    }

  db_make_string (&value, compile_id);
  err = dbt_put_internal (obt, PKG_CODE_ATTR_COMPILE_ID, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup1;
    }

  object = dbt_finish_object (obt);
  if (!object)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup1;
    }
  obt = NULL;

  pkg_mop = jsp_find_pkg (unique_name);
  if (pkg_mop == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup0;
    }

  obt = dbt_edit_object (pkg_mop);      // side effect 1 (again)
  if (obt == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup0;
    }

  err = db_sys_datetime (&current_datetime);
  if (err != NO_ERROR)
    {
      goto cleanup1;
    }

  err = dbt_put_internal (obt, PKG_ATTR_UPDATED_TIME, &current_datetime);
  pr_clear_value (&current_datetime);
  if (err != NO_ERROR)
    {
      goto cleanup1;
    }

  object = dbt_finish_object (obt);
  if (!object)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup1;
    }
  obt = NULL;   // side effect 1 cleaned

  err = locator_flush_instance (object);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  AU_RESTORE (save);
  return NO_ERROR;

cleanup1:
  assert (obt);
  dbt_abort_object (obt);

cleanup0:
  AU_RESTORE (save);
  return err;
}

/*
 * jsp_set_pkg_sp_sql_data_access - update sql_data_access of the routines of a package
 *   return: error code
 *   unique_name(in): unique name of the package
 *   sps(in): routines in the response of a package spec compile
 *
 * Note: The routine rows are made when the spec is created. A spec compiled without its body gives
 *       NO_SQL to every routine, so creating or dropping the body later has to update the rows.
 *       A routine name is unique in a package, so the routines are matched by name.
 */
static int
jsp_set_pkg_sp_sql_data_access (const char *unique_name, const std::vector<cubpl::pkg_sp> &sps)
{
  int err = NO_ERROR;
  int save, proc_cnt;
  MOP pkg_mop, sp_mop;
  DB_VALUE proc_cnt_val, procs_val, sp_elem, name_val, value;
  DB_SET *procs;

  AU_SAVE_AND_DISABLE (save);

  pkg_mop = jsp_find_pkg (unique_name);
  if (pkg_mop == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto exit;
    }

  err = db_get (pkg_mop, PKG_ATTR_PROCEDURE_COUNT, &proc_cnt_val);
  if (err != NO_ERROR)
    {
      goto exit;
    }
  proc_cnt = db_get_int (&proc_cnt_val);

  err = db_get (pkg_mop, PKG_ATTR_PROCEDURES, &procs_val);
  if (err != NO_ERROR)
    {
      goto exit;
    }
  procs = db_get_set (&procs_val);

  for (int i = 0; i < proc_cnt; i++)
    {
      const cubpl::pkg_sp *found = NULL;

      err = set_get_element (procs, i, &sp_elem);
      if (err != NO_ERROR)
	{
	  goto cleanup;
	}
      sp_mop = db_get_object (&sp_elem);

      err = db_get (sp_mop, SP_ATTR_SP_NAME, &name_val);
      if (err != NO_ERROR)
	{
	  pr_clear_value (&sp_elem);
	  goto cleanup;
	}
      for (const cubpl::pkg_sp &sp : sps)
	{
	  if (intl_identifier_casecmp (sp.name.c_str (), db_get_string (&name_val)) == 0)
	    {
	      found = &sp;
	      break;
	    }
	}
      pr_clear_value (&name_val);

      // the rows were made from the same spec that has just been compiled
      assert (found != NULL);
      if (found != NULL)
	{
	  db_make_int (&value, found->sql_data_access);
	  err = obj_set (sp_mop, SP_ATTR_SQL_DATA_ACCESS, &value);
	}
      pr_clear_value (&sp_elem);
      if (err != NO_ERROR)
	{
	  goto cleanup;
	}
    }

cleanup:
  pr_clear_value (&procs_val);

exit:
  AU_RESTORE (save);
  return err;
}

static int
jsp_drop_pkg_body (PARSER_CONTEXT *parser, const char *unique_name, const char *owner_name, MOP owner_mop)
{
  int err;
  MOP pkg_code_mop;
  DB_VALUE scode_body_value, scode_spec_value;
  DB_VALUE ocode_value;
  DB_OTMPL *obt;
  int save;

  err = NO_ERROR;
  obt = NULL;
  pkg_code_mop = NULL;

  AU_SAVE_AND_DISABLE (save);    // side effect 0

  // check if scode_body has been set
  {
    bool has_scode_body;

    pkg_code_mop = jsp_find_pkg_code (unique_name);
    if (pkg_code_mop)
      {
	err = db_get (pkg_code_mop, PKG_CODE_ATTR_SCODE_BODY, &scode_body_value);
	if (err != NO_ERROR)
	  {
	    goto cleanup0;
	  }

	if (DB_IS_NULL (&scode_body_value))
	  {
	    has_scode_body = false;
	  }
	else
	  {
	    has_scode_body = true;
	    pr_clear_value (&scode_body_value);
	  }
      }
    else
      {
	if (er_errid() != NO_ERROR)
	  {
	    err = er_errid();
	    goto cleanup0;
	  }
	has_scode_body = false;
      }

    if (!has_scode_body)
      {
	err = ER_PKG_BODY_NOT_EXIST;
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, unique_name);
	goto cleanup0;
      }
  }

  assert (pkg_code_mop);

  // check whether the spec code exists or not.
  // if exists, then recompile the spec without the body
  // if not exists, then drop the _db_package_code record
  {
    err = db_get (pkg_code_mop, PKG_CODE_ATTR_SCODE_SPEC, &scode_spec_value);
    if (err != NO_ERROR)
      {
	goto cleanup0;
      }

    if (DB_IS_NULL (&scode_spec_value))
      {
	// scode_spec is null. just drop the _db_package_code record.
	// all the other records related to this pkg must have not been created.
	// in other words, CREATE PACKAGE has not been executed

	err = obj_delete (pkg_code_mop);
	if (err != NO_ERROR)
	  {
	    goto cleanup0;
	  }
      }
    else
      {
	// scode_spec has been set (CREATE PACKAGE has been executed.)
	// recompile and get the ocode with only the spec

	PLCSQL_COMPILE_REQUEST pkg_compile_request;
	PLCSQL_COMPILE_RESPONSE pkg_compile_response;
	DB_OBJECT *object;

	// get a new ocode with just the scode_spec
	{
	  pkg_compile_request.type = PLCSQL_COMPILE_TYPE_PKG_SPEC;
	  pkg_compile_request.code.assign (db_get_string (&scode_spec_value));
	  pr_clear_value (&scode_spec_value);
	  pkg_compile_request.owner.assign (owner_name);

	  au_perform_push_user (owner_mop);
	  err = plcsql_compile (pkg_compile_request, pkg_compile_response);
	  au_perform_pop_user ();

	  if (err == NO_ERROR && pkg_compile_response.err_code == NO_ERROR)
	    {
	      // NOTE: the value borrows the response buffer, which outlives its use here, so it
	      //       owns nothing and needs no clearing
	      db_make_string (&ocode_value, pkg_compile_response.compiled_code.data());
	    }
	  else if (err == ER_LK_UNILATERALLY_ABORTED || er_errid () == ER_LK_UNILATERALLY_ABORTED)
	    {
	      /* as in jsp_create_stored_procedure_internal () */
	      err = ER_LK_UNILATERALLY_ABORTED;
	      goto cleanup0;
	    }
	  else
	    {
	      err = ER_PKG_COMPILE_ERROR;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, pkg_compile_response.err_msg.c_str ());
	      pt_record_error (parser, parser->statement_number, pkg_compile_response.err_line, pkg_compile_response.err_column,
			       er_msg (), NULL);
	      goto cleanup0;
	    }
	}

	err = jsp_set_pkg_compile_id (unique_name, pkg_compile_response.compile_id.data());
	if (err != NO_ERROR)
	  {
	    goto cleanup0;
	  }

	err = jsp_set_pkg_sp_sql_data_access (unique_name, pkg_compile_response.sp);
	if (err != NO_ERROR)
	  {
	    goto cleanup0;
	  }

	obt = dbt_edit_object (pkg_code_mop);
	if (obt == NULL)
	  {
	    ASSERT_ERROR_AND_SET (err);
	    goto cleanup0;
	  }     // side effect 1

	// set null to the scode_body column
	db_make_null (&scode_body_value);
	err = dbt_put_internal (obt, PKG_CODE_ATTR_SCODE_BODY, &scode_body_value);
	if (err != NO_ERROR)
	  {
	    goto cleanup1;
	  }

	// set the new ocode to the column
	err = dbt_put_internal (obt, PKG_CODE_ATTR_OCODE, &ocode_value);
	if (err != NO_ERROR)
	  {
	    goto cleanup1;
	  }

	object = dbt_finish_object (obt);
	if (!object)
	  {
	    ASSERT_ERROR_AND_SET (err);
	    goto cleanup1;
	  } // side effect 1 cleaned

	// NOTE: object is the code row that was edited, not a newly created object, so it is
	//       left alone when the flush fails
	err = locator_flush_instance (object);
	if (err != NO_ERROR)
	  {
	    goto cleanup0;
	  }
      }
  }

  AU_RESTORE (save); // side effect 0 cleaned
  return NO_ERROR;

cleanup1:
  assert (obt);
  dbt_abort_object (obt);

cleanup0:
  AU_RESTORE (save);

  return err;
}

static int
jsp_drop_pkg_member_sp (MOP pkg_mop)
{

  int err, args_cnt, proc_cnt;
  DB_VALUE args_cnt_val, proc_cnt_val, args_seq_val, procs_val, sp_elem, arg_elem;
  DB_SET *procs, *args_seq;
  MOP sp_mop, sp_code_mop, sp_arg_mop;

  err = db_get (pkg_mop, PKG_ATTR_PROCEDURE_COUNT, &proc_cnt_val);
  if (err != NO_ERROR)
    {
      goto return_;
    }
  proc_cnt = db_get_int (&proc_cnt_val);

  err = db_get (pkg_mop, PKG_ATTR_PROCEDURES, &procs_val);
  if (err != NO_ERROR)
    {
      goto return_;
    }
  procs = db_get_set (&procs_val);  // side effect 0

  db_make_null (&sp_elem);
  for (int i = 0; i < proc_cnt; i++)
    {
      // find sp
      err = set_get_element (procs, i, &sp_elem);       // side effect 1
      if (err != NO_ERROR)
	{
	  goto cleanup1;
	}
      sp_mop = db_get_object (&sp_elem);

      // NOTE: Package member procedures/functions do not have their records in _db_stored_procedure_code.
      //       Information about code is stored in _db_package_code for package member procedures/functions

      // drop from _db_stored_procedure_args
      {
	err = db_get (sp_mop, SP_ATTR_ARG_COUNT, &args_cnt_val);
	if (err != NO_ERROR)
	  {
	    goto cleanup1;
	  }
	args_cnt = db_get_int (&args_cnt_val);

	err = db_get (sp_mop, SP_ATTR_ARGS, &args_seq_val);
	if (err != NO_ERROR)
	  {
	    goto cleanup1;
	  }
	args_seq = db_get_set (&args_seq_val);

	for (int j = 0; j < args_cnt; j++)
	  {
	    err = set_get_element (args_seq, j, &arg_elem);
	    if (err != NO_ERROR)
	      {
		pr_clear_value (&args_seq_val);
		goto cleanup1;
	      }

	    sp_arg_mop = db_get_object (&arg_elem);
	    err = obj_delete (sp_arg_mop);
	    pr_clear_value (&arg_elem);
	    if (err != NO_ERROR)
	      {
		pr_clear_value (&args_seq_val);
		goto cleanup1;
	      }
	  }

	pr_clear_value (&args_seq_val);
      }

      // drop from _db_stored_procedure
      err = obj_delete (sp_mop);
      pr_clear_value (&sp_elem);
      if (err != NO_ERROR)
	{
	  goto cleanup0;
	}
    }

cleanup1:
  pr_clear_value (&sp_elem);

cleanup0:
  pr_clear_value (&procs_val);

return_:
  return err;
}

static int
jsp_drop_pkg_members (MOP pkg_mop, const char *cnt_attr, const char *members_attr)
{

  int err, cnt, i;
  DB_VALUE cnt_val, seq_val, elem;
  DB_SET *seq;
  MOP mop;

  err = db_get (pkg_mop, cnt_attr, &cnt_val);
  if (err != NO_ERROR)
    {
      return err;
    }
  cnt = db_get_int (&cnt_val);

  err = db_get (pkg_mop, members_attr, &seq_val);
  if (err != NO_ERROR)
    {
      return err;
    }

  seq = db_get_set (&seq_val);

  for (i = 0; i < cnt; i++)
    {
      err = set_get_element (seq, i, &elem);
      if (err != NO_ERROR)
	{
	  pr_clear_value (&seq_val);
	  return err;
	}

      mop = db_get_object (&elem);
      err = obj_delete (mop);
      pr_clear_value (&elem);
      if (err != NO_ERROR)
	{
	  pr_clear_value (&seq_val);
	  return err;
	}
    }

  pr_clear_value (&seq_val);

  return NO_ERROR;
}

// jsp_drop_pkg_contents - delete the rows of a package other than its _db_package row: the code row, the member
//   routines with their arguments, and the variables, exceptions, cursors and record types.
//   CREATE OR REPLACE PACKAGE uses it to overwrite the _db_package row in place: the grants on the package refer
//   to the OID of that row, so they are kept as those of a routine are (CBRD-27720).
static int
jsp_drop_pkg_contents (const char *unique_name, MOP pkg_mop)
{
  MOP mop;
  int err, save;

  err = NO_ERROR;

  AU_SAVE_AND_DISABLE (save);

  // drop the record in _db_package_code
  mop = jsp_find_pkg_code (unique_name);
  if (mop)
    {
      err = obj_delete (mop);
      if (err != NO_ERROR)
	{
	  goto cleanup0;
	}
    }
  else
    {
      if (er_errid () != NO_ERROR)
	{
	  err = er_errid ();
	  goto cleanup0;
	}
      // _db_package exists but _db_package_code doesn't, which is an unreachable state.
      // Every package created through jsp_create_pkg_spec () has a code row,
      // and packages that have none - the system generated one such as DBMS_OUTPUT - are refused above.
      assert (false);
      err = ER_GENERIC_ERROR;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
      goto cleanup0;
    }

  // drop the records in _db_stored_procedure
  err = jsp_drop_pkg_member_sp (pkg_mop);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // drop the records in _db_package_var
  err = jsp_drop_pkg_members (pkg_mop, PKG_ATTR_VARIABLE_COUNT, PKG_ATTR_VARIABLES);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // drop the records in _db_package_exception
  err = jsp_drop_pkg_members (pkg_mop, PKG_ATTR_EXCEPTION_COUNT, PKG_ATTR_EXCEPTIONS);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // drop the records in _db_package_cursor
  err = jsp_drop_pkg_members (pkg_mop, PKG_ATTR_CURSOR_COUNT, PKG_ATTR_CURSORS);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // drop the records in _db_package_record_type
  err = jsp_drop_pkg_members (pkg_mop, PKG_ATTR_RECORD_TYPE_COUNT, PKG_ATTR_RECORD_TYPES);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  AU_RESTORE (save);
  return NO_ERROR;

cleanup0:
  AU_RESTORE (save);

  return err;
}

static int
jsp_drop_pkg (const char *unique_name, MOP pkg_mop, MOP owner)
{
  int err, save;

  err = NO_ERROR;

  AU_SAVE_AND_DISABLE (save);    // side effect 0

  // clear authorization settings of the dropped package
  {
    MOP save_user;

    save_user = Au_user;
    err = AU_SET_USER (owner);
    if (err == NO_ERROR)
      {
	err = au_object_revoke_all_privileges (DB_OBJECT_PACKAGE, owner, unique_name);
      }

    // restore the user even when switching to the owner failed: au_set_user () can fail after
    // having changed the current user
    AU_SET_USER (save_user);

    if (err != NO_ERROR)
      {
	goto cleanup0;
      }

    err = au_delete_auth_of_dropping_database_object (DB_OBJECT_PACKAGE, unique_name);
    if (err != NO_ERROR)
      {
	goto cleanup0;
      }
  }

  err = jsp_drop_pkg_contents (unique_name, pkg_mop);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // drop the record in _db_package
  err = obj_delete (pkg_mop);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  AU_RESTORE (save);
  return NO_ERROR;

cleanup0:
  AU_RESTORE (save);

  return err;
}

static int
sp_set_pkg_code (MOP *mop_out, MOP pkg_mop, const char *pkg_unique_name, MOP owner, const char *class_name,
		 const char *compile_id, const char *scode_spec, const char *scode_body, const char *ocode)
{

  DB_OTMPL *obt;
  DB_OBJECT *object, *classobj;
  DB_VALUE value;
  int err;
  bool is_new_record = false;

  // get object template to edit
  {
    MOP mop;
    DB_OBJECT *classobj;

    mop = jsp_find_pkg_code (pkg_unique_name);
    if (mop)
      {
	// it can exist because package body can have already been created
	obt = dbt_edit_object (mop);
	if (!obt)
	  {
	    ASSERT_ERROR_AND_SET (err);
	    goto error;
	  }
      }
    else
      {
	if (er_errid() != NO_ERROR)
	  {
	    err = er_errid();
	    goto error;
	  }

	classobj = db_find_class (CT_PACKAGE_CODE_NAME);
	if (classobj == NULL)
	  {
	    ASSERT_ERROR_AND_SET (err);
	    goto error;
	  }
	obt = dbt_create_object_internal (classobj, false);
	if (!obt)
	  {
	    ASSERT_ERROR_AND_SET (err);
	    goto error;
	  } // side effect 0
	is_new_record = true;
      }
  }

  // attribute pkg_unique_name
  db_make_string (&value, pkg_unique_name);
  err = dbt_put_internal (obt, PKG_CODE_ATTR_PKG_UNIQUE_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute pkg_of (a row left by CREATE PACKAGE BODY before the spec has it NULL until now)
  db_make_object (&value, pkg_mop);
  err = dbt_put_internal (obt, PKG_CODE_ATTR_PKG_OF, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute owner
  db_make_object (&value, owner);
  err = dbt_put_internal (obt, PKG_CODE_ATTR_OWNER, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute name (generated Java class name)
  db_make_string (&value, class_name);
  err = dbt_put_internal (obt, PKG_CODE_ATTR_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute compile_id
  db_make_string (&value, compile_id);
  err = dbt_put_internal (obt, PKG_CODE_ATTR_COMPILE_ID, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute stype
  db_make_int (&value, SPSC_PLCSQL);  // currently, PLCSQL only
  err = dbt_put_internal (obt, PKG_CODE_ATTR_STYPE, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute scode_spec
  db_make_string (&value, scode_spec);
  err = dbt_put_internal (obt, PKG_CODE_ATTR_SCODE_SPEC, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute scode_body (NOTE: scode_body is optional)
  if (scode_body && scode_body[0])
    {
      db_make_string (&value, scode_body);
      err = dbt_put_internal (obt, PKG_CODE_ATTR_SCODE_BODY, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup0;
	}
    }

  // attribute otype
  db_make_int (&value, SPOC_JAVA_JAR);  // currently, Java Jar only
  err = dbt_put_internal (obt, PKG_CODE_ATTR_OTYPE, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute ocode
  db_make_string (&value, ocode);
  err = dbt_put_internal (obt, PKG_CODE_ATTR_OCODE, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // finish object
  object = dbt_finish_object (obt);
  if (!object)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup0;
    }
  obt = NULL;

  // flush instance
  err = locator_flush_instance (object);
  if (err != NO_ERROR)
    {
      // an existing record was only edited: deleting it would throw away the package's code
      if (is_new_record)
	{
	  obj_delete (object);
	}
      goto error;
    }

  *mop_out = object;
  return NO_ERROR;

cleanup0:
  assert (obt);
  dbt_abort_object (obt);

error:
  return err;
}

/*
 * pl_downcase_identifier - case-convert an identifier the way the server does
 *   return: the case-converted name
 *   name(in): identifier as the PL server sent it
 *
 * Note: Names of package items arrive verbatim, as they were written in the PL/CSQL source. The
 *       server is what decides how an identifier is case-converted -- intl_identifier_lower ()
 *       follows the identifier alphabet of the database locale, which is not plain ASCII for every
 *       locale -- so the case conversion has to happen here rather than in the PL server, whose
 *       JVM would otherwise have to reproduce those rules.
 *
 *       Unlike sm_downcase_name (), this sizes its own buffer, so an identifier of any length is
 *       handled.
 */
static std::string
pl_downcase_identifier (const std::string &name)
{
  if (name.empty ())
    {
      return name;
    }

  std::string lowered;
  lowered.resize (intl_identifier_lower_string_size (name.c_str ()) + 1);
  intl_identifier_lower (name.c_str (), &lowered[0]);
  lowered.resize (strlen (lowered.c_str ()));

  return lowered;
}

/*
 * pl_downcase_leading_identifier - case-convert the identifier that leads a colon-separated entry
 *   return: the entry with its leading name case-converted
 *   entry(in): an entry of a cursor's parameters or a record type's fields, which is
 *              'name:type...' (see the column comments in schema_system_catalog_install.cpp)
 */
static std::string
pl_downcase_leading_identifier (const std::string &entry)
{
  size_t colon = entry.find (':');
  if (colon == std::string::npos)
    {
      return pl_downcase_identifier (entry);
    }

  return pl_downcase_identifier (entry.substr (0, colon)) + entry.substr (colon);
}

// the DEFAULT of a parameter of a package routine as the catalog keeps it, as for a standalone routine
struct pkg_sp_arg_default
{
  bool is_null;		// DEFAULT NULL
  std::string value;	// the value, or the default expression such as SYS_DATETIME, when not is_null
};

/*
 * jsp_eval_pkg_sp_arg_defaults - check and evaluate the DEFAULTs of the parameters of the routines of a package
 *   return: error code
 *   pkg_compile_response(in): the routines, whose parameters have the DEFAULTs as written
 *   arg_defaults(out): the DEFAULTs as the catalog keeps them, one for each parameter of the routines in order
 *
 * Note: A call through the server (a call in SQL, or a call that omits arguments in PL/CSQL) takes the DEFAULTs from
 *       the catalog. So the DEFAULT of a package routine goes through the checks of the DEFAULT of a standalone
 *       routine (see pt_check_default_value_param_for_stored_procedure ()) and is kept in the same form, before
 *       any row of the package is written.
 */
static int
jsp_eval_pkg_sp_arg_defaults (const PLCSQL_COMPILE_RESPONSE &pkg_compile_response,
			      std::vector<pkg_sp_arg_default> &arg_defaults)
{
  PARSER_CONTEXT *parser;
  int err = NO_ERROR;

  arg_defaults.clear ();

  parser = parser_create_parser ();
  if (parser == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }

  for (const cubpl::pkg_sp &sp: pkg_compile_response.sp)
    {
      for (const cubpl::pkg_sp_arg &a: sp.args)
	{
	  pkg_sp_arg_default d = { false, "" };

	  if (!a.default_value.empty ())
	    {
	      // Parse the DEFAULT as an expression of a select list. In the parameter list of CREATE PROCEDURE, the
	      // grammar of a standalone routine takes AS and END for the start and the end of the body, and cannot
	      // parse CAST (... AS ...) or CASE ... END in a DEFAULT.
	      std::string sql = "SELECT " + a.default_value + "\n";
	      PT_NODE **statements = parser_parse_string (parser, sql.c_str ());
	      PT_NODE *default_node = NULL;

	      if (statements != NULL && !pt_has_error (parser) && statements[0] != NULL && statements[1] == NULL
		  && statements[0]->node_type == PT_SELECT && statements[0]->info.query.q.select.from == NULL)
		{
		  PT_NODE *expr = statements[0]->info.query.q.select.list;
		  if (expr != NULL && expr->next == NULL && expr->alias_print == NULL)
		    {
		      statements[0]->info.query.q.select.list = NULL;
		      default_node = pt_make_data_default_expr_node (parser, expr);
		    }
		}

	      bool is_expr = (default_node != NULL);

	      if (default_node != NULL)
		{
		  // the errors below are not to show the statement made above as their context
		  parser->original_buffer = NULL;
		  default_node = pt_check_pkg_sp_param_default (parser, default_node,
				 pt_db_to_type_enum ((DB_TYPE) a.data_type));
		}

	      if (default_node == NULL || pt_has_error (parser)
		  || jsp_default_value_string (parser, default_node, d.is_null, d.value) != NO_ERROR)
		{
		  std::string err_msg = "the DEFAULT of the parameter " + pl_downcase_identifier (a.name) + " of "
					+ pl_downcase_identifier (sp.name) + ": ";

		  if (!is_expr)
		    {
		      // The syntax error has the position in the statement made above, which the user did not write.
		      // Show the DEFAULT instead.
		      err_msg += "syntax error in '" + a.default_value + "'";
		    }
		  else
		    {
		      const char *msg = NULL;
		      int stmt_no, line_no, col_no;

		      if (pt_has_error (parser))
			{
			  (void) pt_get_next_error (pt_get_errors (parser), &stmt_no, &line_no, &col_no, &msg);
			}
		      err_msg += (msg ? msg : a.default_value);
		    }
		  err = ER_PKG_COMPILE_ERROR;
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, err_msg.c_str ());
		  goto end;
		}
	    }

	  arg_defaults.push_back (d);
	}
    }

end:
  parser_free_parser (parser);
  return err;
}

static int
sp_add_pkg_sp_arg (MOP *mop_out, const int idx, const cubpl::pkg_sp_arg arg, const pkg_sp_arg_default &arg_default)
{
  std::string arg_name;

  DB_OTMPL *obt;
  DB_OBJECT *object, *classobj;
  DB_VALUE value;
  int err;

  classobj = db_find_class (CT_STORED_PROC_ARGS_NAME);
  if (classobj == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  obt = dbt_create_object_internal (classobj, false);
  if (!obt)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    } // side effect 0

  // attribute sp_of is set later

  // attribute index_of
  db_make_int (&value, idx);
  err = dbt_put_internal (obt, SP_ARG_ATTR_INDEX_OF, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute is_system_generated
  db_make_int (&value, 0);	// 0: hardcoded false
  err = dbt_put_internal (obt, SP_ARG_ATTR_IS_SYSTEM_GENERATED, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute arg_name
  arg_name = pl_downcase_identifier (arg.name);
  db_make_string (&value, arg_name.data());
  err = dbt_put_internal (obt, SP_ARG_ATTR_ARG_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute data_type
  db_make_int (&value, arg.data_type);
  err = dbt_put_internal (obt, SP_ARG_ATTR_DATA_TYPE, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute mode
  db_make_int (&value, arg.mode);
  err = dbt_put_internal (obt, SP_ARG_ATTR_MODE, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute default_value
  if (arg.default_value.length() > 0 && !arg_default.is_null)
    {
      db_make_string (&value, arg_default.value.data());
      err = dbt_put_internal (obt, SP_ARG_ATTR_DEFAULT_VALUE, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup0;
	}
    }

  // attribute is_optional
  db_make_int (&value, arg.default_value.empty() ? 0 : 1);
  err = dbt_put_internal (obt, SP_ARG_ATTR_IS_OPTIONAL, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute comment
  if (arg.comment.length() > 0)
    {
      db_make_string (&value, arg.comment.data());
      err = dbt_put_internal (obt, SP_ARG_ATTR_COMMENT, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup0;
	}
    }

  // finish object
  object = dbt_finish_object (obt);
  if (!object)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup0;
    }
  obt = NULL;

  // flush instance
  err = locator_flush_instance (object);
  if (err != NO_ERROR)
    {
      obj_delete (object);
      goto error;
    }

  *mop_out = object;
  return NO_ERROR;

cleanup0:
  assert (obt);
  dbt_abort_object (obt);

error:
  return err;
}

static int
sp_add_pkg_sp (MOP *mop_out, MOP pkg_mop, MOP owner, DB_VALUE &current_datetime,
	       const char *pkg_unique_name, const char *class_name, const cubpl::pkg_sp &sp,
	       const pkg_sp_arg_default *arg_defaults)
{
  std::string sp_name;
  DB_OTMPL *obt;
  DB_OBJECT *object, *sp_arg_obj, *classobj, *arg_classobj;
  DB_VALUE value;
  int err, n, args_cnt;
  char buffer[SP_ATTR_UNIQUE_NAME_LEN + 1];
  MOP *mop_list;

  mop_list = NULL;

  classobj = db_find_class (CT_STORED_PROC_NAME);
  if (classobj == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  obt = dbt_create_object_internal (classobj, false);
  if (!obt)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    } // side effect 0

  // attribute unique_name
  sp_name = pl_downcase_identifier (sp.name);
  n = snprintf (buffer, sizeof (buffer), "%s.%s", pkg_unique_name, sp_name.data());
  // shorter than an identifier, as required when the name is looked up (see identifier_fits () in
  // method_callback.cpp), although the attribute could hold one more byte
  if (n >= SP_ATTR_UNIQUE_NAME_LEN)
    {
      err = ER_PKG_PROC_UNIQ_NAME_TOO_LONG;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
      goto cleanup0;
    }
  db_make_string (&value, buffer);
  err = dbt_put_internal (obt, SP_ATTR_UNIQUE_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute sp_name
  db_make_string (&value, sp_name.data());
  err = dbt_put_internal (obt, SP_ATTR_SP_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute sp_type
  db_make_int (&value, sp.type);
  err = dbt_put_internal (obt, SP_ATTR_SP_TYPE, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute return_type
  db_make_int (&value, sp.return_type);
  err = dbt_put_internal (obt, SP_ATTR_RETURN_TYPE, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute lang
  db_make_int (&value, SP_LANG_PLCSQL);
  err = dbt_put_internal (obt, SP_ATTR_LANG, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute pkg_of
  db_make_object (&value, pkg_mop);
  err = dbt_put_internal (obt, SP_ATTR_PKG_OF, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute is_system_generated
  db_make_int (&value, 0);      // 0: hardcoded false
  err = dbt_put_internal (obt, SP_ATTR_IS_SYSTEM_GENERATED, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute directive
  db_make_int (&value, sp.directive);
  err = dbt_put_internal (obt, SP_ATTR_DIRECTIVE, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute target_class
  db_make_string (&value, class_name);
  err = dbt_put_internal (obt, SP_ATTR_TARGET_CLASS, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute target_method
  db_make_string (&value, sp.java_signature.data());
  err = dbt_put_internal (obt, SP_ATTR_TARGET_METHOD, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute owner
  db_make_object (&value, owner);
  err = dbt_put_internal (obt, SP_ATTR_OWNER, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute sql_data_access
  db_make_int (&value, sp.sql_data_access);
  err = dbt_put_internal (obt, SP_ATTR_SQL_DATA_ACCESS, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute comment
  if (sp.comment.length() > 0)
    {
      db_make_string (&value, sp.comment.data());
      err = dbt_put_internal (obt, SP_ATTR_COMMENT, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup0;
	}
    }

  // attribute created_time
  err = dbt_put_internal (obt, SP_ATTR_CREATED_TIME, &current_datetime);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute updated_time
  err = dbt_put_internal (obt, SP_ATTR_UPDATED_TIME, &current_datetime);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute arg_count
  args_cnt = sp.args.size();
  db_make_int (&value, args_cnt);
  err = dbt_put_internal (obt, SP_ATTR_ARG_COUNT, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  if (args_cnt > 0)
    {

      // attribute args
      mop_list = (MOP *) malloc (args_cnt * sizeof (MOP));	// side effect 1
      if (!mop_list)
	{
	  err = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, args_cnt * sizeof (MOP));
	  goto cleanup0;
	}

      DB_SET *seq;
      int i;
      DB_VALUE v;

      seq = set_create_sequence (0);
      if (!seq)
	{
	  ASSERT_ERROR_AND_SET (err);
	  goto cleanup1;
	}

      i = 0;
      for (const cubpl::pkg_sp_arg &a: sp.args)
	{
	  err = sp_add_pkg_sp_arg (&mop_list[i], i, a, arg_defaults[i]);
	  if (err != NO_ERROR)
	    {
	      set_free (seq);
	      goto cleanup1;
	    }

	  db_make_object (&v, mop_list[i]);
	  err = set_put_element (seq, i, &v);
	  pr_clear_value (&v);
	  if (err != NO_ERROR)
	    {
	      set_free (seq);
	      goto cleanup1;
	    }

	  i++;
	}

      db_make_sequence (&value, seq);
      err = dbt_put_internal (obt, SP_ATTR_ARGS, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup1;
	}
    }
  else
    {

      DB_SET *seq = set_create_sequence (0);
      if (!seq)
	{
	  ASSERT_ERROR_AND_SET (err);
	  goto cleanup0;
	}

      db_make_sequence (&value, seq);
      err = dbt_put_internal (obt, SP_ATTR_ARGS, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup0;
	}
    }

  // finish object
  object = dbt_finish_object (obt);
  if (!object)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup1;
    }
  obt = NULL;

  // flush instance
  err = locator_flush_instance (object);
  if (err != NO_ERROR)
    {
      obj_delete (object);
      goto cleanup1;
    }

  // update _db_stored_procedure_code.sp_of of sp arguments
  for (int i = 0; i < args_cnt; i++)
    {

      obt = dbt_edit_object (mop_list[i]);
      if (!obt)
	{
	  ASSERT_ERROR_AND_SET (err);
	  goto cleanup1;
	}

      db_make_object (&value, object);
      err = dbt_put_internal (obt, SP_ARG_ATTR_SP_OF, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup1;
	}

      sp_arg_obj = dbt_finish_object (obt);
      if (!sp_arg_obj)
	{
	  ASSERT_ERROR_AND_SET (err);
	  goto cleanup1;
	}
      obt = NULL;

      err = locator_flush_instance (sp_arg_obj);
      if (err != NO_ERROR)
	{
	  obj_delete (sp_arg_obj);
	  goto cleanup1;
	}
    }
  free (mop_list);

  *mop_out = object;
  return NO_ERROR;

cleanup1:
  free (mop_list);

cleanup0:
  if (obt)
    {
      dbt_abort_object (obt);
    }

error:
  return err;
}

static int
sp_add_pkg_var (MOP *mop_out, MOP pkg_mop, const cubpl::pkg_var &var)
{
  std::string var_name;

  DB_OTMPL *obt;
  DB_OBJECT *object, *classobj;
  DB_VALUE value;
  int err;

  classobj = db_find_class (CT_PACKAGE_VAR_NAME);
  if (classobj == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  obt = dbt_create_object_internal (classobj, false);
  if (!obt)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    } // side effect 0

  // attribute pkg_of
  db_make_object (&value, pkg_mop);
  err = dbt_put_internal (obt, PKG_VAR_ATTR_PKG_OF, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute name
  var_name = pl_downcase_identifier (var.name);
  db_make_string (&value, var_name.data());
  err = dbt_put_internal (obt, PKG_VAR_ATTR_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute data_type
  db_make_int (&value, var.data_type);
  err = dbt_put_internal (obt, PKG_VAR_ATTR_DATA_TYPE, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute prec
  db_make_int (&value, var.prec);
  err = dbt_put_internal (obt, PKG_VAR_ATTR_PREC, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute scale
  db_make_int (&value, var.scale);
  err = dbt_put_internal (obt, PKG_VAR_ATTR_SCALE, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute flags
  db_make_int (&value, var.flags);
  err = dbt_put_internal (obt, PKG_VAR_ATTR_FLAGS, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute comment
  if (var.comment.length() > 0)
    {
      db_make_string (&value, var.comment.data());
      err = dbt_put_internal (obt, PKG_VAR_ATTR_COMMENT, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup0;
	}
    }

  // finish object
  object = dbt_finish_object (obt);
  if (!object)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup0;
    }
  obt = NULL;

  // flush instance
  err = locator_flush_instance (object);
  if (err != NO_ERROR)
    {
      obj_delete (object);
      goto error;
    }

  *mop_out = object;
  return NO_ERROR;

cleanup0:
  assert (obt);
  dbt_abort_object (obt);

error:
  return err;
}

static int
sp_add_pkg_exception (MOP *mop_out, MOP pkg_mop, const cubpl::pkg_exception &exception)
{
  std::string exception_name;

  DB_OTMPL *obt;
  DB_OBJECT *object, *classobj;
  DB_VALUE value;
  int err;

  classobj = db_find_class (CT_PACKAGE_EXCEPTION_NAME);
  if (classobj == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  obt = dbt_create_object_internal (classobj, false);
  if (!obt)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    } // side effect 0

  // attribute pkg_of
  db_make_object (&value, pkg_mop);
  err = dbt_put_internal (obt, PKG_EXCEPTION_ATTR_PKG_OF, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute name
  exception_name = pl_downcase_identifier (exception.name);
  db_make_string (&value, exception_name.data());
  err = dbt_put_internal (obt, PKG_EXCEPTION_ATTR_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute comment
  if (exception.comment.length() > 0)
    {
      db_make_string (&value, exception.comment.data());
      err = dbt_put_internal (obt, PKG_EXCEPTION_ATTR_COMMENT, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup0;
	}
    }

  // finish object
  object = dbt_finish_object (obt);
  if (!object)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup0;
    }
  obt = NULL;

  // flush instance
  err = locator_flush_instance (object);
  if (err != NO_ERROR)
    {
      obj_delete (object);
      goto error;
    }

  *mop_out = object;
  return NO_ERROR;

cleanup0:
  assert (obt);
  dbt_abort_object (obt);

error:
  return err;
}

static int
sp_add_pkg_cursor (MOP *mop_out, MOP pkg_mop, const cubpl::pkg_cursor &cursor)
{
  std::string cursor_name;
  std::string cursor_rec_type;

  DB_OTMPL *obt;
  DB_OBJECT *object, *classobj;
  DB_VALUE value;
  int err;

  classobj = db_find_class (CT_PACKAGE_CURSOR_NAME);
  if (classobj == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  obt = dbt_create_object_internal (classobj, false);
  if (!obt)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    } // side effect 0

  // attribute pkg_of
  db_make_object (&value, pkg_mop);
  err = dbt_put_internal (obt, PKG_CURSOR_ATTR_PKG_OF, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute name
  cursor_name = pl_downcase_identifier (cursor.name);
  db_make_string (&value, cursor_name.data());
  err = dbt_put_internal (obt, PKG_CURSOR_ATTR_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute record_type
  cursor_rec_type = pl_downcase_identifier (cursor.record_type);
  db_make_string (&value, cursor_rec_type.data());
  err = dbt_put_internal (obt, PKG_CURSOR_ATTR_RECORD_TYPE, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute parameters
  {
    DB_SET *seq;
    int i;
    DB_VALUE v;

    seq = set_create_sequence (0);
    if (!seq)
      {
	ASSERT_ERROR_AND_SET (err);
	goto cleanup0;
      }

    i = 0;
    for (const std::string &p: cursor.parameters)
      {
	std::string param = pl_downcase_leading_identifier (p);
	db_make_string (&v, param.data());
	err = set_put_element (seq, i, &v);
	pr_clear_value (&v);
	if (err != NO_ERROR)
	  {
	    set_free (seq);
	    goto cleanup0;
	  }

	i++;
      }
    db_make_sequence (&value, seq);
    err = dbt_put_internal (obt, PKG_CURSOR_ATTR_PARAMETERS, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto cleanup0;
      }
  }

  // attribute comment
  if (cursor.comment.length() > 0)
    {
      db_make_string (&value, cursor.comment.data());
      err = dbt_put_internal (obt, PKG_CURSOR_ATTR_COMMENT, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup0;
	}
    }

  // finish object
  object = dbt_finish_object (obt);
  if (!object)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup0;
    }
  obt = NULL;

  // flush instance
  err = locator_flush_instance (object);
  if (err != NO_ERROR)
    {
      obj_delete (object);
      goto error;
    }

  *mop_out = object;
  return NO_ERROR;

cleanup0:
  assert (obt);
  dbt_abort_object (obt);

error:
  return err;
}

static int
sp_add_pkg_rec_type (MOP *mop_out, MOP pkg_mop, const cubpl::pkg_rec_type &rec_type)
{
  std::string rec_type_name;

  DB_OTMPL *obt;
  DB_OBJECT *object, *classobj;
  DB_VALUE value;
  int err;

  classobj = db_find_class (CT_PACKAGE_RECORD_TYPE_NAME);
  if (classobj == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  obt = dbt_create_object_internal (classobj, false);
  if (!obt)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    } // side effect 0

  // attribute pkg_of
  db_make_object (&value, pkg_mop);
  err = dbt_put_internal (obt, PKG_RECORD_TYPE_ATTR_PKG_OF, &value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute name
  rec_type_name = pl_downcase_identifier (rec_type.name);
  db_make_string (&value, rec_type_name.data());
  err = dbt_put_internal (obt, PKG_RECORD_TYPE_ATTR_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup0;
    }

  // attribute fields
  {
    DB_SET *seq;
    int i;
    DB_VALUE v;

    seq = set_create_sequence (0);
    if (!seq)
      {
	ASSERT_ERROR_AND_SET (err);
	goto cleanup0;
      }

    i = 0;
    for (const std::string &f: rec_type.fields)
      {
	std::string field = pl_downcase_leading_identifier (f);
	db_make_string (&v, field.data());
	err = set_put_element (seq, i, &v);
	pr_clear_value (&v);
	if (err != NO_ERROR)
	  {
	    set_free (seq);
	    goto cleanup0;
	  }

	i++;
      }
    db_make_sequence (&value, seq);
    err = dbt_put_internal (obt, PKG_RECORD_TYPE_ATTR_FIELDS, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto cleanup0;
      }
  }

  // attribute comment
  if (rec_type.comment.length() > 0)
    {
      db_make_string (&value, rec_type.comment.data());
      err = dbt_put_internal (obt, PKG_RECORD_TYPE_ATTR_COMMENT, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto cleanup0;
	}
    }

  // finish object
  object = dbt_finish_object (obt);
  if (!object)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup0;
    }
  obt = NULL;

  // flush instance
  err = locator_flush_instance (object);
  if (err != NO_ERROR)
    {
      obj_delete (object);
      goto error;
    }

  *mop_out = object;
  return NO_ERROR;

cleanup0:
  assert (obt);
  dbt_abort_object (obt);

error:
  return err;
}

static int
sp_add_pkg_and_related (const char *unique_name, const char *owner_name, MOP owner,
			const char *scode_spec, const char *scode_body, const char *comment,
			const PLCSQL_COMPILE_RESPONSE &pkg_compile_response, MOP pkg_mop)
{
  DB_OBJECT *classobj, *object;
  DB_OTMPL *obt;
  DB_VALUE value, current_datetime, v;
  int save, err, size, i;
  const char *pkg_name, *class_name, *compile_id;
  DB_SET *seq;
  MOP mop, code_mop;
  std::vector<pkg_sp_arg_default> arg_defaults;
  size_t n_args;

  err = NO_ERROR;
  obt = NULL;
  code_mop = NULL;
  pkg_name = unique_name + strlen (owner_name) + 1;	// +1: dot in <user>.<package>
  compile_id = pkg_compile_response.compile_id.data();
  class_name = pkg_compile_response.class_name.data();

  // before writing any row of the package
  err = jsp_eval_pkg_sp_arg_defaults (pkg_compile_response, arg_defaults);
  if (err != NO_ERROR)
    {
      return err;
    }

  err = db_sys_datetime (&current_datetime);
  if (err != NO_ERROR)
    {
      return err;
    }

  AU_SAVE_AND_DISABLE (save);    // side effect 1

  classobj = db_find_class (CT_PACKAGE_NAME);
  if (classobj == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup1;
    }

  // pkg_mop is the package that CREATE OR REPLACE PACKAGE overwrites: the caller deleted the other rows of it
  // with jsp_drop_pkg_contents ()
  if (pkg_mop == NULL)
    {
      obt = dbt_create_object_internal (classobj, false);
    }
  else
    {
      obt = dbt_edit_object (pkg_mop);
    }
  if (!obt)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup1;
    } // side effect 2

  // attribute unique_name
  db_make_string (&value, unique_name);
  err = dbt_put_internal (obt, PKG_ATTR_UNIQUE_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup2;
    }

  // attribute pkg_name
  db_make_string (&value, pkg_name);
  err = dbt_put_internal (obt, PKG_ATTR_PKG_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup2;
    }

  // attribute flags
  db_make_int (&value, 0);  // bit0 == 0: not a system generated package
  err = dbt_put_internal (obt, PKG_ATTR_FLAGS, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup2;
    }

  // attribute owner
  db_make_object (&value, owner);
  err = dbt_put_internal (obt, PKG_ATTR_OWNER, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup2;
    }

  // attribute comment
  if (comment && comment[0])
    {
      db_make_string (&value, comment);
    }
  else
    {
      db_make_null (&value);
    }
  err = dbt_put_internal (obt, PKG_ATTR_COMMENT, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto cleanup2;
    }

  // attribute created_time: a replaced package keeps it
  if (pkg_mop == NULL)
    {
      err = dbt_put_internal (obt, PKG_ATTR_CREATED_TIME, &current_datetime);
      if (err != NO_ERROR)
	{
	  goto cleanup2;
	}
    }

  // attribute updated_time
  err = dbt_put_internal (obt, PKG_ATTR_UPDATED_TIME, &current_datetime);
  if (err != NO_ERROR)
    {
      goto cleanup2;
    }

  // Create the package object before the rows referring to it, so that they get their pkg_of at
  // creation: pkg_of is part of the primary key (pkg_of, name) of the member tables.
  object = dbt_finish_object (obt);
  if (!object)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup2;
    }
  obt = NULL;

  err = locator_flush_instance (object);
  if (err != NO_ERROR)
    {
      if (pkg_mop == NULL)
	{
	  obj_delete (object);
	}
      goto cleanup1;
    }

  // the rest of the attributes refer to the rows created below
  obt = dbt_edit_object (object);
  if (!obt)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup1;
    }

  // insert or update into _db_package_code
  {
    const char *ocode = pkg_compile_response.compiled_code.data();
    err = sp_set_pkg_code (&code_mop, object, unique_name, owner, class_name, compile_id, scode_spec, scode_body,
			   ocode);
    if (err != NO_ERROR)
      {
	goto cleanup2;
      }

    db_make_object (&v, code_mop);
    err = dbt_put_internal (obt, PKG_ATTR_CODE, &v);
    pr_clear_value (&v);
    if (err != NO_ERROR)
      {
	goto cleanup2;
      }
  }

  // insert into _db_stored_procedure and _db_stored_procedure_args (NOTE: but not into _db_stored_procedure_code)
  {
    seq = set_create_sequence (0);
    if (!seq)
      {
	ASSERT_ERROR_AND_SET (err);
	goto cleanup2;
      }

    i = 0;
    n_args = 0;
    for (const cubpl::pkg_sp &sp: pkg_compile_response.sp)
      {
	err = sp_add_pkg_sp (&mop, object, owner, current_datetime, unique_name, class_name, sp,
			     arg_defaults.data () + n_args);
	n_args += sp.args.size ();
	if (err != NO_ERROR)
	  {
	    set_free (seq);
	    goto cleanup2;
	  }

	db_make_object (&v, mop);
	err = set_put_element (seq, i, &v);
	pr_clear_value (&v);
	if (err != NO_ERROR)
	  {
	    set_free (seq);
	    goto cleanup2;
	  }

	i++;
      }
    db_make_sequence (&value, seq);
    err = dbt_put_internal (obt, PKG_ATTR_PROCEDURES, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto cleanup2;
      }

    db_make_int (&value, i);
    err = dbt_put_internal (obt, PKG_ATTR_PROCEDURE_COUNT, &value);
    if (err != NO_ERROR)
      {
	goto cleanup2;
      }
  }

  // insert into _db_package_var
  {
    seq = set_create_sequence (0);
    if (!seq)
      {
	ASSERT_ERROR_AND_SET (err);
	goto cleanup2;
      }

    i = 0;
    for (const cubpl::pkg_var &var: pkg_compile_response.var)
      {

	err = sp_add_pkg_var (&mop, object, var);
	if (err != NO_ERROR)
	  {
	    set_free (seq);
	    goto cleanup2;
	  }

	db_make_object (&v, mop);
	err = set_put_element (seq, i, &v);
	pr_clear_value (&v);
	if (err != NO_ERROR)
	  {
	    set_free (seq);
	    goto cleanup2;
	  }

	i++;
      }
    db_make_sequence (&value, seq);
    err = dbt_put_internal (obt, PKG_ATTR_VARIABLES, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto cleanup2;
      }

    db_make_int (&value, i);
    err = dbt_put_internal (obt, PKG_ATTR_VARIABLE_COUNT, &value);
    if (err != NO_ERROR)
      {
	goto cleanup2;
      }
  }

  // insert into _db_package_exception
  {
    seq = set_create_sequence (0);
    if (!seq)
      {
	ASSERT_ERROR_AND_SET (err);
	goto cleanup2;
      }

    i = 0;
    for (const cubpl::pkg_exception &exc: pkg_compile_response.exception)
      {

	err = sp_add_pkg_exception (&mop, object, exc);
	if (err != NO_ERROR)
	  {
	    set_free (seq);
	    goto cleanup2;
	  }

	db_make_object (&v, mop);
	err = set_put_element (seq, i, &v);
	pr_clear_value (&v);
	if (err != NO_ERROR)
	  {
	    set_free (seq);
	    goto cleanup2;
	  }

	i++;
      }
    db_make_sequence (&value, seq);
    err = dbt_put_internal (obt, PKG_ATTR_EXCEPTIONS, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto cleanup2;
      }

    db_make_int (&value, i);
    err = dbt_put_internal (obt, PKG_ATTR_EXCEPTION_COUNT, &value);
    if (err != NO_ERROR)
      {
	goto cleanup2;
      }
  }

  // insert into _db_package_cursor
  {
    seq = set_create_sequence (0);
    if (!seq)
      {
	ASSERT_ERROR_AND_SET (err);
	goto cleanup2;
      }

    i = 0;
    for (const cubpl::pkg_cursor &cr: pkg_compile_response.cursor)
      {

	err = sp_add_pkg_cursor (&mop, object, cr);
	if (err != NO_ERROR)
	  {
	    set_free (seq);
	    goto cleanup2;
	  }

	db_make_object (&v, mop);
	err = set_put_element (seq, i, &v);
	pr_clear_value (&v);
	if (err != NO_ERROR)
	  {
	    set_free (seq);
	    goto cleanup2;
	  }

	i++;
      }
    db_make_sequence (&value, seq);
    err = dbt_put_internal (obt, PKG_ATTR_CURSORS, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto cleanup2;
      }

    db_make_int (&value, i);
    err = dbt_put_internal (obt, PKG_ATTR_CURSOR_COUNT, &value);
    if (err != NO_ERROR)
      {
	goto cleanup2;
      }
  }

  // insert into _db_package_record_type
  {
    seq = set_create_sequence (0);
    if (!seq)
      {
	ASSERT_ERROR_AND_SET (err);
	goto cleanup2;
      }

    i = 0;
    for (const cubpl::pkg_rec_type &rt: pkg_compile_response.rec_type)
      {

	err = sp_add_pkg_rec_type (&mop, object, rt);
	if (err != NO_ERROR)
	  {
	    set_free (seq);
	    goto cleanup2;
	  }

	db_make_object (&v, mop);
	err = set_put_element (seq, i, &v);
	pr_clear_value (&v);
	if (err != NO_ERROR)
	  {
	    set_free (seq);
	    goto cleanup2;
	  }

	i++;
      }
    db_make_sequence (&value, seq);
    err = dbt_put_internal (obt, PKG_ATTR_RECORD_TYPES, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto cleanup2;
      }

    db_make_int (&value, i);
    err = dbt_put_internal (obt, PKG_ATTR_RECORD_TYPE_COUNT, &value);
    if (err != NO_ERROR)
      {
	goto cleanup2;
      }
  }

  // finish object
  if (dbt_finish_object (obt) == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto cleanup2;
    }
  obt = NULL;

  // flush instance
  err = locator_flush_instance (object);
  if (err != NO_ERROR)
    {
      goto cleanup1;
    }

cleanup2:
  if (obt)
    {
      dbt_abort_object (obt);
    }

cleanup1:

  AU_RESTORE (save);
  pr_clear_value (&current_datetime);

  return err;
}

/*
 * jsp_rewrite_pkg_code - print a CREATE PACKAGE [BODY] statement to be saved as the source of the package
 *   return: CREATE OR REPLACE PACKAGE [BODY] without the owner name and the comment, or NULL with an error set
 *   parser(in): parser context
 *   statement(in): a PT_CREATE_PACKAGE node
 *
 * Note: the same rewriting as for stored procedures (CBRD-26513, CBRD-26514), so that unloaddb can print it with
 *       the owner and the comment of the catalog
 */
static const char *
jsp_rewrite_pkg_code (PARSER_CONTEXT *parser, PT_NODE *statement)
{
  const char *rewritten_code;
  int custom_print_saved = parser->custom_print;

  // quote the names as unloaddb does: a name can be a PL/CSQL keyword that is not an SQL one, such as "raise"
  parser->custom_print |= PT_PRINT_NO_SPECIFIED_USER_NAME | PT_PRINT_QUOTES;
  parser->flag.is_unloading_plcsql_def = 1;
  rewritten_code = parser_print_tree (parser, statement);
  parser->flag.is_unloading_plcsql_def = 0;

  parser->custom_print = custom_print_saved;

  return rewritten_code;
}

/*
 * jsp_compile_pkg_body - compile the body of a package with its spec, and keep what the body gives: the compile id,
 *                        the SQL data access of the routines, the body source and the object code
 *   return: error code
 *   scode_spec(in): the spec source, or NULL if the package has no spec. Then the body is only checked for its
 *                   syntax, and kept without object code.
 *   scode_body(in): the body source to compile
 *   scode_body_to_save(in): the body source to keep
 *
 * Note: The SQL statements in the body are checked against the catalog. A call in them of a routine of the same
 *       package (SELECT pk.f () ... in the body of pk) needs the rows of the package, so the body is compiled after
 *       the rows are made from the spec.
 */
static int
jsp_compile_pkg_body (PARSER_CONTEXT *parser, const char *unique_name, MOP owner_mop, const char *owner_name,
		      const char *scode_spec, const char *scode_body, const char *scode_body_to_save)
{
  int err;
  PLCSQL_COMPILE_REQUEST pkg_compile_request;
  PLCSQL_COMPILE_RESPONSE pkg_compile_response;

  if (scode_spec == NULL)
    {
      pkg_compile_request.type = PLCSQL_COMPILE_TYPE_PKG_BODY;
    }
  else
    {
      pkg_compile_request.type = PLCSQL_COMPILE_TYPE_PKG_SPEC;
      pkg_compile_request.code.assign (scode_spec);
    }
  pkg_compile_request.body_code.assign (scode_body);
  pkg_compile_request.owner.assign (owner_name);

  au_perform_push_user (owner_mop);
  err = plcsql_compile (pkg_compile_request, pkg_compile_response);
  au_perform_pop_user ();

  if (err != NO_ERROR || pkg_compile_response.err_code != NO_ERROR)
    {
      if (err == ER_LK_UNILATERALLY_ABORTED || er_errid () == ER_LK_UNILATERALLY_ABORTED)
	{
	  /* as in jsp_create_stored_procedure_internal () */
	  return ER_LK_UNILATERALLY_ABORTED;
	}

      err = ER_PKG_COMPILE_ERROR;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, pkg_compile_response.err_msg.c_str ());
      pt_record_error (parser, parser->statement_number, pkg_compile_response.err_line, pkg_compile_response.err_column,
		       er_msg (), NULL);
      return err;
    }

  if (scode_spec == NULL)
    {
      return jsp_set_pkg_scode_body_and_ocode (unique_name, owner_mop, scode_body_to_save, NULL);
    }

  err = jsp_set_pkg_compile_id (unique_name, pkg_compile_response.compile_id.data ());
  if (err != NO_ERROR)
    {
      return err;
    }

  err = jsp_set_pkg_sp_sql_data_access (unique_name, pkg_compile_response.sp);
  if (err != NO_ERROR)
    {
      return err;
    }

  return jsp_set_pkg_scode_body_and_ocode (unique_name, owner_mop, scode_body_to_save,
	 pkg_compile_response.compiled_code.data ());
}

static int
jsp_create_pkg_body (PARSER_CONTEXT *parser, PT_NODE *statement, const char *unique_name, const char *owner_name,
		     MOP owner_mop)
{
  int err;
  DB_VALUE value;
  const char *source;

  // does it already exist?
  err = jsp_get_pkg_scode_body (unique_name, &value);
  if (err != NO_ERROR)
    {
      return err;
    }
  if (!DB_IS_NULL (&value))
    {
      pr_clear_value (&value);
      if (statement->info.pkg.or_replace)
	{
	  // OK. it will be overwritten
	}
      else
	{
	  err = ER_PKG_BODY_ALREADY_EXIST;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, unique_name);
	  return err;
	}
    }

  // save the rewritten code, not the user code sent to the compiler
  source = jsp_rewrite_pkg_code (parser, statement);
  if (source == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }

  err = jsp_get_pkg_scode_spec (unique_name, &value);
  if (err != NO_ERROR)
    {
      return err;
    }

  // package spec has not been updated, and hence no spec-related updates in system tables
  assert (statement->sql_user_text && statement->sql_user_text_len);
  std::string body_code (statement->sql_user_text, statement->sql_user_text_len);
  err = jsp_compile_pkg_body (parser, unique_name, owner_mop, owner_name,
			      DB_IS_NULL (&value) ? NULL : db_get_string (&value), body_code.c_str (), source);
  pr_clear_value (&value);

  return err;
}

static int
jsp_create_pkg_spec (PARSER_CONTEXT *parser, PT_NODE *statement, const char *unique_name, const char *owner_name,
		     MOP owner_mop,
		     const char *comment)
{
  int err;
  PLCSQL_COMPILE_REQUEST pkg_compile_request;
  PLCSQL_COMPILE_RESPONSE pkg_compile_response;
  DB_VALUE scode_body_value;
  MOP pkg_mop;

  err = NO_ERROR;

  // read and keep the body code, if any
  err = jsp_get_pkg_scode_body (unique_name, &scode_body_value);
  if (err != NO_ERROR)
    {
      goto error_exit;
    }

  // does it already exist?
  pkg_mop = jsp_find_pkg (unique_name);
  if (pkg_mop)
    {
      if (statement->info.pkg.or_replace)
	{
	  // Delete everything of the existing package but its _db_package row, which sp_add_pkg_and_related ()
	  // overwrites below. The grants on the package refer to the OID of that row, so they are kept (CBRD-27720).
	  err = jsp_drop_pkg_contents (unique_name, pkg_mop);
	  if (err != NO_ERROR)
	    {
	      pr_clear_value (&scode_body_value);
	      goto error_exit;
	    }
	}
      else
	{
	  err = ER_PKG_ALREADY_EXIST;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, unique_name);
	  pr_clear_value (&scode_body_value);
	  goto error_exit;
	}
    }

  // send package compile request to PL server and receive the response

  assert (statement->sql_user_text && statement->sql_user_text_len);
  // The spec is compiled alone first, and the rows of the package are made from it. The body, if any, is compiled
  // with the spec after that (see jsp_compile_pkg_body ()).
  pkg_compile_request.type = PLCSQL_COMPILE_TYPE_PKG_SPEC;
  pkg_compile_request.code.assign (statement->sql_user_text, statement->sql_user_text_len);
  pkg_compile_request.owner.assign (owner_name);

  au_perform_push_user (owner_mop);
  err = plcsql_compile (pkg_compile_request, pkg_compile_response);
  au_perform_pop_user ();

  if (err == NO_ERROR && pkg_compile_response.err_code == NO_ERROR)
    {
      // save the rewritten spec code, not the user code sent to the compiler
      const char *source = jsp_rewrite_pkg_code (parser, statement);
      if (source == NULL)
	{
	  ASSERT_ERROR_AND_SET (err);
	  pr_clear_value (&scode_body_value);
	  goto error_exit;
	}
      err = sp_add_pkg_and_related (unique_name, owner_name, owner_mop, source, "", comment, pkg_compile_response,
				    pkg_mop);
      if (err == NO_ERROR && !DB_IS_NULL (&scode_body_value))
	{
	  // the body code is the saved one
	  err = jsp_compile_pkg_body (parser, unique_name, owner_mop, owner_name, pkg_compile_request.code.c_str (),
				      db_get_string (&scode_body_value), db_get_string (&scode_body_value));
	}
      pr_clear_value (&scode_body_value);
      if (err != NO_ERROR)
	{
	  goto error_exit;
	}
    }
  else if (err == ER_LK_UNILATERALLY_ABORTED || er_errid () == ER_LK_UNILATERALLY_ABORTED)
    {
      /* as in jsp_create_stored_procedure_internal () */
      err = ER_LK_UNILATERALLY_ABORTED;
      goto error_exit;
    }
  else
    {
      pr_clear_value (&scode_body_value);
      err = ER_PKG_COMPILE_ERROR;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, pkg_compile_response.err_msg.c_str ());
      pt_record_error (parser, parser->statement_number, pkg_compile_response.err_line, pkg_compile_response.err_column,
		       er_msg (), NULL);
      goto error_exit;
    }

  return NO_ERROR;

error_exit:
  return err;
}

/*
 * jsp_create_package
 *   return: if failed return error code else execute jsp_add_stored_procedure
 *           function
 *   parser(in/out): parser environment
 *   statement(in): a statement node
 *
 * Note:
 */

#define SAVEPOINT_CREATE_PACKAGE "CREATEPACKAGE"

int
jsp_create_package (PARSER_CONTEXT *parser, PT_NODE *statement)
{
  int err;
  const char *unique_name;
  char downcased[DB_MAX_IDENTIFIER_LENGTH + 1];
  char owner_name[DB_MAX_USER_LENGTH];
  MOP owner;

  err = NO_ERROR;
  owner_name[0] = '\0';

  CHECK_MODIFICATION_ERROR ();
  assert (!prm_get_bool_value (PRM_ID_BLOCK_DDL_STATEMENT));  // unreachable here if it is true

  // get unique_name, owner_name, and owner
  {
    unique_name = PT_NODE_PKG_NAME (statement);
    sm_downcase_name (unique_name, downcased, DB_MAX_IDENTIFIER_LENGTH + 1);
    unique_name = downcased;

    if (sm_qualifier_name (unique_name, owner_name, DB_MAX_USER_LENGTH) == NULL)
      {
	ASSERT_ERROR ();
	goto error_exit;
      }
    assert (owner_name[0]);     // package name has its owner name at this point of execution
    owner = db_find_user (owner_name);
    if (owner == NULL)
      {
	// for safeguard: it is already checked in pt_check_create_stored_procedure ()
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_INVALID_USER_NAME, 1, owner_name);
	goto error_exit;
      }
  }

  // A system generated package, such as the built-in dbms_output, cannot be created or replaced,
  // and neither can its body: the drop paths refuse it, so whatever got created could not be dropped.
  {
    MOP pkg_mop = jsp_find_pkg (unique_name);
    bool is_system = false;

    if (pkg_mop == NULL && er_errid () != NO_ERROR)
      {
	err = er_errid ();
	goto error_exit;
      }
    if (pkg_mop != NULL)
      {
	err = jsp_is_system_generated_pkg (pkg_mop, &is_system);
	if (err != NO_ERROR)
	  {
	    goto error_exit;
	  }
      }
    if (is_system)
      {
	err = ER_PKG_CREATE_NOT_ALLOWED_SYSTEM_GENERATED;
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
	goto error_exit;
      }
  }

  err = tran_system_savepoint (SAVEPOINT_CREATE_PACKAGE);
  if (err != NO_ERROR)
    {
      goto error_exit;
    }

  if (statement->info.pkg.for_body)
    {
      err = jsp_create_pkg_body (parser, statement, unique_name, owner_name, owner);
      if (err != NO_ERROR)
	{
	  goto rollback;
	}
    }
  else
    {
      const char *comment = PT_NODE_PKG_COMMENT (statement);
      err = jsp_create_pkg_spec (parser, statement, unique_name, owner_name, owner, comment);
      if (err != NO_ERROR)
	{
	  goto rollback;
	}
    }

  return NO_ERROR;

rollback:
  tran_abort_upto_system_savepoint (SAVEPOINT_CREATE_PACKAGE);

error_exit:
  return (err == NO_ERROR) ? er_errid () : err;
}

/*
 * jsp_set_pkg_comment - set the comment of a package
 *   return: error code
 *   pkg_mop(in): the _db_package row
 *   comment(in): the comment. An empty one is stored as NULL, as CREATE PACKAGE does
 */
static int
jsp_set_pkg_comment (MOP pkg_mop, const char *comment)
{
  int err, save;
  DB_VALUE value;

  AU_SAVE_AND_DISABLE (save);

  if (comment && comment[0])
    {
      db_make_string (&value, comment);
    }
  else
    {
      db_make_null (&value);
    }

  err = obj_set (pkg_mop, PKG_ATTR_COMMENT, &value);
  if (err == NO_ERROR)
    {
      err = db_put_obj_timestamps (pkg_mop, false);
    }

  AU_RESTORE (save);

  return err;
}

/*
 * jsp_rebuild_pkg - compile the stored source of a package again, and rebuild the rows of the package
 *   return: error code
 *   parser(in/out): parser environment, to record a compile error in
 *   unique_name(in): the unique name of the package
 *   pkg_mop(in): the _db_package row of the package
 *   owner(in): the owner to compile the package for and to give it to. It is the current owner for ALTER PACKAGE ...
 *              COMPILE, and the new owner for ALTER PACKAGE ... OWNER TO.
 *   owner_name(in): the downcased name of the owner
 *   new_unique_name(in): the unique name of the package under the owner. It is unique_name for the current owner.
 *
 * Note: it does what CREATE OR REPLACE PACKAGE does with the stored spec and body. The _db_package row is kept,
 *       and so are the privileges granted on it (CBRD-27720) and its comment. The other rows of the package are
 *       made again from the compile result. A compile error leaves them to the caller to roll back.
 */
static int
jsp_rebuild_pkg (PARSER_CONTEXT *parser, const char *unique_name, MOP pkg_mop, MOP owner, const char *owner_name,
		 const char *new_unique_name)
{
  int err, save;
  DB_VALUE scode_spec_value, scode_body_value, comment_value;
  PLCSQL_COMPILE_REQUEST pkg_compile_request;
  PLCSQL_COMPILE_RESPONSE pkg_compile_response;
  std::string comment;

  db_make_null (&scode_spec_value);
  db_make_null (&scode_body_value);
  db_make_null (&comment_value);

  AU_SAVE_AND_DISABLE (save);

  // the stored source and comment
  err = jsp_get_pkg_scode_spec (unique_name, &scode_spec_value);
  if (err != NO_ERROR)
    {
      goto exit;
    }
  // every package that has a _db_package row, but a system generated one, has its spec source
  assert (!DB_IS_NULL (&scode_spec_value));

  err = jsp_get_pkg_scode_body (unique_name, &scode_body_value);
  if (err != NO_ERROR)
    {
      goto exit;
    }

  err = db_get (pkg_mop, PKG_ATTR_COMMENT, &comment_value);
  if (err != NO_ERROR)
    {
      goto exit;
    }
  if (!DB_IS_NULL (&comment_value))
    {
      comment.assign (db_get_string (&comment_value));
    }

  // as jsp_create_pkg_spec () does, the spec is compiled alone first, and the body with it after the rows are made
  pkg_compile_request.type = PLCSQL_COMPILE_TYPE_PKG_SPEC;
  pkg_compile_request.code.assign (db_get_string (&scode_spec_value));
  pkg_compile_request.owner.assign (owner_name);

  // as jsp_create_pkg_spec () does, delete the rows of the package but its _db_package row before compiling it
  err = jsp_drop_pkg_contents (unique_name, pkg_mop);
  if (err != NO_ERROR)
    {
      goto exit;
    }

  au_perform_push_user (owner);
  err = plcsql_compile (pkg_compile_request, pkg_compile_response);
  au_perform_pop_user ();

  if (err != NO_ERROR || pkg_compile_response.err_code != NO_ERROR)
    {
      if (err == ER_LK_UNILATERALLY_ABORTED || er_errid () == ER_LK_UNILATERALLY_ABORTED)
	{
	  /* as in jsp_create_stored_procedure_internal () */
	  err = ER_LK_UNILATERALLY_ABORTED;
	  goto exit;
	}
      err = ER_PKG_COMPILE_ERROR;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, pkg_compile_response.err_msg.c_str ());
      pt_record_error (parser, parser->statement_number, pkg_compile_response.err_line, pkg_compile_response.err_column,
		       er_msg (), NULL);
      goto exit;
    }

  err = sp_add_pkg_and_related (new_unique_name, owner_name, owner, pkg_compile_request.code.data (), "",
				comment.c_str (), pkg_compile_response, pkg_mop);
  if (err == NO_ERROR && !DB_IS_NULL (&scode_body_value))
    {
      err = jsp_compile_pkg_body (parser, new_unique_name, owner, owner_name, pkg_compile_request.code.data (),
				  db_get_string (&scode_body_value), db_get_string (&scode_body_value));
    }

exit:
  AU_RESTORE (save);

  pr_clear_value (&scode_spec_value);
  pr_clear_value (&scode_body_value);
  pr_clear_value (&comment_value);

  return err;
}

/*
 * jsp_alter_package - ALTER PACKAGE <package> { COMPILE | [OWNER TO <user>] [COMMENT '<comment>'] }
 *   return: error code
 *   parser(in/out): parser environment
 *   statement(in): a statement node
 */

#define SAVEPOINT_ALTER_PACKAGE "ALTERPACKAGE"

int
jsp_alter_package (PARSER_CONTEXT *parser, PT_NODE *statement)
{
  int err = NO_ERROR;
  const char *unique_name;
  char downcased[DB_MAX_IDENTIFIER_LENGTH + 1];
  char owner_name[DB_MAX_USER_LENGTH];
  char new_owner_name[DB_MAX_USER_LENGTH];
  char new_unique_name[DB_MAX_IDENTIFIER_LENGTH + 1];
  char *name;
  MOP owner_mop, pkg_mop, new_owner_mop = NULL;
  bool is_system;
  bool has_savepoint = false;

  CHECK_MODIFICATION_ERROR ();
  assert (!prm_get_bool_value (PRM_ID_BLOCK_DDL_STATEMENT));  // unreachable here if it is true
  assert (statement->info.pkg.recompile || statement->info.pkg.owner || statement->info.pkg.comment);

  unique_name = PT_NODE_PKG_NAME (statement);
  sm_downcase_name (unique_name, downcased, DB_MAX_IDENTIFIER_LENGTH + 1);
  unique_name = downcased;

  owner_name[0] = '\0';
  if (sm_qualifier_name (unique_name, owner_name, DB_MAX_USER_LENGTH) == NULL)
    {
      // a system class name is left unqualified (see pt_set_user_specified_name ()),
      // and no package can have it (see pt_check_create_package ())
      assert (sm_check_system_class_by_name (unique_name));
      err = ER_PKG_NOT_EXIST;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, unique_name);
      goto exit;
    }
  assert (owner_name[0]);     // package name has its owner name at this point of execution

  // a package body created without its spec has a _db_package_code row but no _db_package row
  pkg_mop = jsp_find_pkg (unique_name);
  if (pkg_mop == NULL)
    {
      err = er_errid ();
      if (err == NO_ERROR)
	{
	  err = ER_PKG_NOT_EXIST;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, unique_name);
	}
      goto exit;
    }

  err = jsp_is_system_generated_pkg (pkg_mop, &is_system);
  if (err != NO_ERROR)
    {
      goto exit;
    }
  if (is_system)
    {
      err = ER_PKG_ALTER_NOT_ALLOWED_SYSTEM_GENERATED;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
      goto exit;
    }

  owner_mop = db_find_user (owner_name);
  if (owner_mop == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto exit;
    }

  // only a dba group member can change the owner, and only the owner or a dba group member can do the others
  if (statement->info.pkg.owner != NULL)
    {
      if (!au_is_dba_group_member (Au_user))
	{
	  err = ER_AU_DBA_ONLY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, "ALTER PACKAGE ... OWNER TO");
	  goto exit;
	}

      new_owner_mop = db_find_user (statement->info.pkg.owner->info.name.original);
      if (new_owner_mop == NULL)
	{
	  ASSERT_ERROR_AND_SET (err);
	  goto exit;
	}
    }
  else if (!ws_is_same_object (owner_mop, Au_user) && !au_is_dba_group_member (Au_user))
    {
      err = ER_PKG_DDL_NOT_ALLOWED_PRIVILEGES;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, "alter");
      goto exit;
    }

  err = tran_system_savepoint (SAVEPOINT_ALTER_PACKAGE);
  if (err != NO_ERROR)
    {
      goto exit;
    }
  has_savepoint = true;

  // changing the owner to the current one changes nothing
  if (new_owner_mop != NULL && !ws_is_same_object (new_owner_mop, owner_mop))
    {
      // the unique name of the package under the new owner
      name = au_get_user_name (new_owner_mop);
      if (name == NULL)
	{
	  ASSERT_ERROR_AND_SET (err);
	  goto exit;
	}
      sm_downcase_name (name, new_owner_name, DB_MAX_USER_LENGTH);
      db_ws_free_and_init (name);
      snprintf (new_unique_name, sizeof (new_unique_name), "%s.%s", new_owner_name, sm_remove_qualifier_name (unique_name));

      // the new owner must not have a package of the name, nor a package body created without its spec
      if (jsp_find_pkg (new_unique_name) != NULL)
	{
	  err = ER_PKG_ALREADY_EXIST;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, new_unique_name);
	  goto exit;
	}
      else if (er_errid () != NO_ERROR)
	{
	  err = er_errid ();
	  goto exit;
	}
      if (jsp_find_pkg_code (new_unique_name) != NULL)
	{
	  err = ER_PKG_BODY_ALREADY_EXIST;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, new_unique_name);
	  goto exit;
	}
      else if (er_errid () != NO_ERROR)
	{
	  err = er_errid ();
	  goto exit;
	}

      // the privileges granted by the old owner become those granted by the new owner,
      // and those granted to the new owner are revoked
      err = au_object_owner_change_privileges (DB_OBJECT_PACKAGE, pkg_mop, owner_mop, new_owner_mop, unique_name);
      if (err != NO_ERROR)
	{
	  goto exit;
	}

      // the unique name and the generated class name have the owner name, and the unqualified names in the
      // package are now resolved for the new owner
      err = jsp_rebuild_pkg (parser, unique_name, pkg_mop, new_owner_mop, new_owner_name, new_unique_name);
      if (err != NO_ERROR)
	{
	  goto exit;
	}
    }

  if (statement->info.pkg.recompile)
    {
      err = jsp_rebuild_pkg (parser, unique_name, pkg_mop, owner_mop, owner_name, unique_name);
      if (err != NO_ERROR)
	{
	  goto exit;
	}
    }

  if (statement->info.pkg.comment != NULL)
    {
      err = jsp_set_pkg_comment (pkg_mop, PT_NODE_PKG_COMMENT (statement));
      if (err != NO_ERROR)
	{
	  goto exit;
	}
    }

exit:
  if (err != NO_ERROR && has_savepoint)
    {
      tran_abort_upto_system_savepoint (SAVEPOINT_ALTER_PACKAGE);
    }

  return err;
}

/*
 * jsp_drop_package
 *   return: if failed return error code else execute jsp_add_stored_procedure
 *           function
 *   parser(in/out): parser environment
 *   statement(in): a statement node
 *
 * Note:
 */

#define SAVEPOINT_DROP_PACKAGE "DROPPACKAGE"

int
jsp_drop_package (PARSER_CONTEXT *parser, PT_NODE *statement)
{
  int err = NO_ERROR;
  char downcased[DB_MAX_IDENTIFIER_LENGTH + 1];
  char owner_name[DB_MAX_USER_LENGTH];
  MOP owner_mop, pkg_mop;

  CHECK_MODIFICATION_ERROR ();
  assert (!prm_get_bool_value (PRM_ID_BLOCK_DDL_STATEMENT));  // unreachable here if it is true

  // validate all packages before setting a savepoint
  for (PT_NODE *name_node = statement->info.pkg.name; name_node != NULL; name_node = name_node->next)
    {
      const char *unique_name = name_node->info.name.original;
      sm_downcase_name (unique_name, downcased, DB_MAX_IDENTIFIER_LENGTH + 1);
      unique_name = downcased;

      // check for duplicate names in the list
      for (PT_NODE *prev_node = statement->info.pkg.name; prev_node != name_node; prev_node = prev_node->next)
	{
	  if (intl_identifier_casecmp (unique_name, prev_node->info.name.original) == 0)
	    {
	      err = ER_PKG_DUPLICATE_NAME;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, unique_name);
	      goto error_exit;
	    }
	}

      owner_name[0] = '\0';

      if (sm_qualifier_name (unique_name, owner_name, DB_MAX_USER_LENGTH) == NULL)
	{
	  // a system class name is left unqualified (see pt_set_user_specified_name ()),
	  // and no package can have it (see pt_check_create_package ())
	  assert (sm_check_system_class_by_name (unique_name));
	  if (statement->info.pkg.if_exists)
	    {
	      continue;
	    }
	  err = statement->info.pkg.for_body ? ER_PKG_BODY_NOT_EXIST : ER_PKG_NOT_EXIST;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, unique_name);
	  goto error_exit;
	}
      assert (owner_name[0]);     // package name has its owner name at this point of execution

      owner_mop = db_find_user (owner_name);
      if (owner_mop == NULL)
	{
	  // for safeguard: it is already checked in pt_check_create_stored_procedure ()
	  err = ER_AU_INVALID_USER_NAME;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, owner_name);
	  goto error_exit;
	}

      // only the owner or a dba group member can drop it
      if (!ws_is_same_object (owner_mop, Au_user) && !au_is_dba_group_member (Au_user))
	{
	  err = ER_PKG_DDL_NOT_ALLOWED_PRIVILEGES;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, "drop");
	  goto error_exit;
	}

      // check if it is system generated
      pkg_mop = jsp_find_pkg (unique_name);
      if (pkg_mop)
	{
	  bool is_system;

	  err = jsp_is_system_generated_pkg (pkg_mop, &is_system);
	  if (err != NO_ERROR)
	    {
	      goto error_exit;
	    }

	  if (is_system)
	    {
	      err = ER_PKG_DROP_NOT_ALLOWED_SYSTEM_GENERATED;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
	      goto error_exit;
	    }
	}
      else
	{
	  if (!statement->info.pkg.for_body && !statement->info.pkg.if_exists)    // if it is dropping the spec
	    {
	      err = ER_PKG_NOT_EXIST;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, unique_name);
	      goto error_exit;
	    }
	}
    }

  err = tran_system_savepoint (SAVEPOINT_DROP_PACKAGE);
  if (err != NO_ERROR)
    {
      goto error_exit;
    }

  // drop all packages; rollback everything if any one fails
  for (PT_NODE *name_node = statement->info.pkg.name; name_node != NULL; name_node = name_node->next)
    {
      const char *unique_name = name_node->info.name.original;
      sm_downcase_name (unique_name, downcased, DB_MAX_IDENTIFIER_LENGTH + 1);
      unique_name = downcased;

      owner_name[0] = '\0';
      if (sm_qualifier_name (unique_name, owner_name, DB_MAX_USER_LENGTH) == NULL)
	{
	  assert (statement->info.pkg.if_exists);   // a system class name: see the validation above
	  continue;
	}
      owner_mop = db_find_user (owner_name);

      if (statement->info.pkg.for_body)
	{
	  err = jsp_drop_pkg_body (parser, unique_name, owner_name, owner_mop);
	  if (err == ER_PKG_BODY_NOT_EXIST && statement->info.pkg.if_exists)
	    {
	      er_clear ();
	      err = NO_ERROR;
	      continue;
	    }
	}
      else
	{
	  pkg_mop = jsp_find_pkg (unique_name);
	  if (pkg_mop == NULL)
	    {
	      assert (statement->info.pkg.if_exists);   // see the validation above
	      continue;
	    }
	  err = jsp_drop_pkg (unique_name, pkg_mop, owner_mop);
	}

      if (err != NO_ERROR)
	{
	  goto rollback;
	}
    }

  return NO_ERROR;

rollback:
  tran_abort_upto_system_savepoint (SAVEPOINT_DROP_PACKAGE);

error_exit:
  return err;
}

/*
 * jsp_create_stored_procedure
 *   return: if failed return error code else execute jsp_add_stored_procedure
 *           function
 *   parser(in/out): parser environment
 *   statement(in): a statement node
 *
 * Note:
 */

#define SAVEPOINT_CREATE_STORED_PROC "CREATESTOREDPROC"
#define SAVEPOINT_ALTER_STORED_PROC "ALTERSTOREDPROC"

int
jsp_create_stored_procedure (PARSER_CONTEXT *parser, PT_NODE *statement)
{
  return jsp_create_stored_procedure_internal (parser, statement, false);
}

/*
 * jsp_create_system_generated_procedure
 *   return: if failed return error code else NO_ERROR
 *   create_sql(in): a CREATE PROCEDURE statement
 *
 * Note: The procedure is marked as system generated, so users cannot see, alter or drop it.
 */

int
jsp_create_system_generated_procedure (const char *create_sql)
{
  PARSER_CONTEXT *parser;
  PT_NODE **statements;
  PT_NODE *statement;
  int err = NO_ERROR;

  assert (create_sql != NULL);

  parser = parser_create_parser ();
  if (parser == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }

  statements = parser_parse_string_with_escapes (parser, create_sql, false);
  if (statements == NULL || pt_has_error (parser))
    {
      pt_report_to_ersys (parser, PT_SYNTAX);
      err = er_errid ();
      goto end;
    }

  statement = statements[0];
  if (statement == NULL || statement->node_type != PT_CREATE_STORED_PROCEDURE
      || PT_NODE_SP_TYPE (statement) != PT_SP_PROCEDURE || statements[1] != NULL)
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      err = ER_GENERIC_ERROR;
      goto end;
    }

  /* store the user specified name in info.name.original, as statements from users get it */
  parser_walk_tree (parser, statement, NULL, NULL, pt_set_user_specified_name, NULL);

  statement = pt_compile (parser, statement);
  if (statement == NULL || pt_has_error (parser))
    {
      pt_report_to_ersys (parser, PT_SEMANTIC);
      err = er_errid ();
      goto end;
    }

  err = jsp_create_stored_procedure_internal (parser, statement, true);

end:
  parser_free_parser (parser);

  return err;
}

/*
 * jsp_drop_system_generated_procedure
 *   return: if failed return error code else NO_ERROR
 *   name(in): name of a procedure that jsp_create_system_generated_procedure created
 */

int
jsp_drop_system_generated_procedure (const char *name)
{
  return drop_stored_procedure (name, SP_TYPE_PROCEDURE, true);
}

/*
 * jsp_check_trigger_block
 *   return: if failed return error code else NO_ERROR
 *   check_sql(in): a CREATE PROCEDURE statement that declares the correlation names as records
 *   owner(in): owner of the trigger, whose rights the check uses
 *   owner_name(in): name of the owner
 *   names(in): the correlation names
 *   n_names(in): number of the names
 *   uses(out): the fields of the names that the block reads
 *
 * Note: The statement is only compiled up to the type check. No procedure is created.
 *       A failure, even to reach the PL server, is set as ER_SP_COMPILE_ERROR,
 *       as jsp_create_system_generated_procedure sets it.
 */

int
jsp_check_trigger_block (const char *check_sql, MOP owner, const char *owner_name, const char **names, int n_names,
			 std::vector<cubpl::plcsql_correlation_use> &uses)
{
  PLCSQL_COMPILE_REQUEST compile_request;
  PLCSQL_COMPILE_RESPONSE compile_response;
  int i;
  int err;

  assert (check_sql != NULL && owner != NULL && owner_name != NULL && n_names > 0);

  compile_request.type = PLCSQL_COMPILE_TYPE_SP;
  compile_request.code.assign (check_sql);
  compile_request.owner.assign (owner_name);
  for (i = 0; i < n_names; i++)
    {
      compile_request.correlation_names.push_back (names[i]);
    }
  compile_request.line_offset = JSP_TRIGGER_BLOCK_LINE_OFFSET;

  // checked with the rights of the owner, as a PL/CSQL procedure is compiled
  au_perform_push_user (owner);
  err = plcsql_compile (compile_request, compile_response);
  au_perform_pop_user ();

  if (err != NO_ERROR || compile_response.err_code != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_COMPILE_ERROR, 1, compile_response.err_msg.c_str ());
      return ER_SP_COMPILE_ERROR;
    }

  uses = std::move (compile_response.correlation_uses);

  return NO_ERROR;
}

/*
 * jsp_create_stored_procedure_internal
 *   return: if failed return error code else NO_ERROR
 *   parser(in/out): parser environment
 *   statement(in): a statement node
 *   is_system_generated(in): mark the procedure as one the engine created
 */

static int
jsp_create_stored_procedure_internal (PARSER_CONTEXT *parser, PT_NODE *statement, bool is_system_generated)
{
  const char *decl = NULL, *comment = NULL;
  char owner_name[DB_MAX_USER_LENGTH];
  owner_name[0] = '\0';

  PT_NODE *param_list, *p;
  PT_TYPE_ENUM ret_type = PT_TYPE_NONE;
  int lang;
  int err = NO_ERROR;
  bool has_savepoint = false;

  PLCSQL_COMPILE_REQUEST pl_sp_compile_request;
  PLCSQL_COMPILE_RESPONSE pl_sp_compile_response;

  SP_INFO sp_info;
  char *temp;
  DB_VALUE current_datetime;
  MOP sp_mop = NULL, code_mop = NULL;

  CHECK_MODIFICATION_ERROR ();
  assert (!prm_get_bool_value (PRM_ID_BLOCK_DDL_STATEMENT));    // unreachable here if it is true

  sp_info.is_system_generated = is_system_generated;

  // check PL/CSQL's AUTHID with CURRENT_USER
  sp_info.directive = jsp_map_pt_to_sp_authid (PT_NODE_SP_AUTHID (statement));
  sp_info.lang = (SP_LANG_ENUM) PT_NODE_SP_LANG (statement);
  if (sp_info.directive == SP_DIRECTIVE_RIGHTS_CALLER && sp_info.lang == SP_LANG_PLCSQL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_INVOKERS_RIGHTS_NOT_SUPPORTED, 0);
      return er_errid ();
    }

  // PARALLEL_ENABLE is refused for procedures by the parser, next to the same refusal for
  // DETERMINISTIC, so only functions reach here with the flag set
  if (PT_NODE_SP_PARALLEL_ENABLE (statement))
    {
      sp_info.directive = static_cast<SP_DIRECTIVE_ENUM> (static_cast<int> (sp_info.directive) | static_cast<int>
			  (SP_DIRECTIVE_ENUM::SP_DIRECTIVE_PARALLEL_ENABLE));
    }

  temp = jsp_check_stored_procedure_name (PT_NODE_SP_NAME (statement));
  sp_info.unique_name = temp;
  free (temp);
  if (sp_info.unique_name.empty ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_INVALID_NAME, 0);
      return er_errid ();
    }

  sp_info.sp_name = sm_remove_qualifier_name (sp_info.unique_name.data ());
  if (sp_info.sp_name.empty ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_INVALID_NAME, 0);
      return er_errid ();
    }

  sp_info.sp_type = jsp_map_pt_misc_to_sp_type (PT_NODE_SP_TYPE (statement));
  if (sp_info.sp_type == SP_TYPE_FUNCTION)
    {
      sp_info.return_type = pt_type_enum_to_db (statement->info.sp.ret_type);
      // check the deterministic_type of function
      sp_info.directive = jsp_map_pt_to_sp_dtrm_type (PT_NODE_SP_DETERMINISTIC_TYPE (statement), sp_info.directive);
    }
  else
    {
      sp_info.return_type = DB_TYPE_NULL;
    }

  // set rows for _db_stored_procedure_args
  int param_count = 0;
  param_list = PT_NODE_SP_ARGS (statement);
  for (p = param_list; p != NULL; p = p->next)
    {
      SP_ARG_INFO arg_info (sp_info.unique_name);

      arg_info.is_system_generated = sp_info.is_system_generated;
      arg_info.index_of = param_count++;
      arg_info.arg_name = PT_NODE_SP_ARG_NAME (p);
      arg_info.data_type = pt_type_enum_to_db (p->type_enum);
      arg_info.mode = jsp_map_pt_misc_to_sp_mode (p->info.sp_param.mode);

      // default value
      // coerciable is already checked in semantic_check
      PT_NODE *default_value = p->info.sp_param.default_value;
      if (default_value)
	{
	  bool is_null;
	  std::string default_value_str;
	  if (jsp_default_value_string (parser, default_value, is_null, default_value_str) == NO_ERROR)
	    {
	      if (!is_null)
		{
		  db_make_string (&arg_info.default_value, ws_copy_string (default_value_str.c_str ()));
		}
	      else
		{
		  db_make_null (&arg_info.default_value);
		}

	      arg_info.is_optional = true;
	    }
	  else
	    {
	      // MSGCAT_SEMANTIC_PREC_TOO_BIG
	      goto error_exit;
	    }
	}
      else
	{
	  db_make_null (&arg_info.default_value);
	  arg_info.is_optional = false; // explicitly
	}

      arg_info.comment = (char *) PT_NODE_SP_ARG_COMMENT (p);

      // check # of args constraint
      if (param_count > MAX_ARG_COUNT)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_TOO_MANY_ARG_COUNT, 1, sp_info.unique_name.data ());
	  goto error_exit;
	}

      sp_info.args.push_back (arg_info);
    }

  if (sm_qualifier_name (sp_info.unique_name.data (), owner_name, DB_MAX_USER_LENGTH) == NULL)
    {
      ASSERT_ERROR ();
      goto error_exit;
    }

  assert (owner_name[0]);       // package name has its owner name at this point of execution
  sp_info.owner = db_find_user (owner_name);
  if (sp_info.owner == NULL)
    {
      // for safeguard: it is already checked in pt_check_create_stored_procedure ()
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_INVALID_USER_NAME, 1, owner_name);
      goto error_exit;
    }

  if (sp_info.lang == SP_LANG_PLCSQL)
    {
      assert (statement->sql_user_text && statement->sql_user_text_len);
      pl_sp_compile_request.type = PLCSQL_COMPILE_TYPE_SP;
      pl_sp_compile_request.code.assign (statement->sql_user_text, statement->sql_user_text_len);
      pl_sp_compile_request.owner.assign ((owner_name[0] == '\0') ? au_get_current_user_name () : owner_name);
      /* a system generated procedure compiled here is always the one of a block of a trigger */
      pl_sp_compile_request.line_offset = is_system_generated ? JSP_TRIGGER_BLOCK_LINE_OFFSET : 0;

      // TODO: Only the owner's rights is supported for PL/CSQL
      au_perform_push_user (sp_info.owner);
      err = plcsql_compile (pl_sp_compile_request, pl_sp_compile_response);
      au_perform_pop_user ();

      if (err == NO_ERROR && pl_sp_compile_response.err_code == NO_ERROR)
	{
	  decl = pl_sp_compile_response.java_signature.c_str ();
	}
      else if (err == ER_LK_UNILATERALLY_ABORTED || er_errid () == ER_LK_UNILATERALLY_ABORTED)
	{
	  /* kept, so the statement fails as aborted and the client ends the transaction too */
	  err = ER_LK_UNILATERALLY_ABORTED;
	  goto error_exit;
	}
      else
	{
	  err = ER_SP_COMPILE_ERROR;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_COMPILE_ERROR, 1, pl_sp_compile_response.err_msg.c_str ());
	  pt_record_error (parser, parser->statement_number, pl_sp_compile_response.err_line, pl_sp_compile_response.err_column,
			   er_msg (),
			   NULL);
	  goto error_exit;
	}
      sp_info.sql_data_access = (SP_SQL_DATA_ACCESS_TYPE) pl_sp_compile_response.sql_data_access;
    }
  else				/* SP_LANG_JAVA */
    {
      decl = (const char *) PT_NODE_SP_JAVA_METHOD (statement);
      sp_info.sql_data_access = SP_SQL_TYPE_UNKNOWN;
    }

  if (decl)
    {
      std::string target = decl;
      sp_split_target_signature (target, sp_info.target_class, sp_info.target_method);
    }

  sp_info.comment = (char *) PT_NODE_SP_COMMENT (statement);

  if (db_get_statement_datetime (&current_datetime) != NO_ERROR)
    {
      goto error_exit;
    }
  sp_info.updated_time = *db_get_datetime (&current_datetime);

  // Everything below changes the catalog, and a failure in the middle would leave a routine
  // without its code behind, so the savepoint covers all of it and not just the drop of an
  // existing routine.
  err = tran_system_savepoint (SAVEPOINT_CREATE_STORED_PROC);
  if (err != NO_ERROR)
    {
      return err;
    }
  has_savepoint = true;

  /* check already exists */
  if (jsp_is_existing_stored_procedure (sp_info.unique_name.data ()))
    {
      if (statement->info.sp.or_replace)
	{
	  err = replace_stored_procedure (&sp_mop, sp_info);
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_ALREADY_EXIST, 1, sp_info.unique_name.data ());
	  goto error_exit;
	}
    }
  else
    {
      sp_info.created_time = *db_get_datetime (&current_datetime);
      err = sp_add_stored_procedure (&sp_mop, sp_info);
    }

  if (err != NO_ERROR)
    {
      goto error_exit;
    }

  if (!pl_sp_compile_request.code.empty ())
    {
      assert (sp_info.lang == SP_LANG_PLCSQL);
      SP_CODE_INFO code_info;

      auto now = std::chrono::system_clock::now();
      auto converted_timep = std::chrono::system_clock::to_time_t (now);
      std::stringstream stm;
      stm << std::put_time (localtime (&converted_timep), "%Y%m%d%H%M%S");


      // CBRD-26513, CBRD-26514: rewrite the user code without the user name and the comment
      const char *rewritten_code;
      {
	int custom_print_saved = parser->custom_print;

	// quote the names as unloaddb does: a name can be a PL/CSQL keyword that is not an SQL one, such as "raise"
	parser->custom_print |= PT_PRINT_NO_SPECIFIED_USER_NAME | PT_PRINT_QUOTES;
	parser->flag.is_unloading_plcsql_def = 1;
	rewritten_code = parser_print_tree (parser, statement);
	parser->flag.is_unloading_plcsql_def = 0;

	parser->custom_print = custom_print_saved;
      }
      if (rewritten_code == NULL)
	{
	  ASSERT_ERROR_AND_SET (err);
	  goto error_exit;
	}

      code_info.name = sp_info.target_class;
      code_info.compile_id = pl_sp_compile_response.compile_id;
      code_info.created_time = stm.str ();
      code_info.stype = SPSC_PLCSQL;
      code_info.scode.assign (rewritten_code, strlen (rewritten_code));
      code_info.otype = SPOC_JAVA_JAR;
      code_info.ocode = pl_sp_compile_response.compiled_code;
      code_info.owner = sp_info.owner;
      code_info.sp_of = sp_mop;
      code_info.is_system_generated = sp_info.is_system_generated ? 1 : 0;

      // sp_add_stored_procedure_code () links the two rows in both directions
      err = sp_add_stored_procedure_code (&code_mop, code_info);
      if (err != NO_ERROR)
	{
	  goto error_exit;
	}
    }

  return NO_ERROR;

error_exit:
  if (has_savepoint)
    {
      tran_abort_upto_system_savepoint (SAVEPOINT_CREATE_STORED_PROC);
    }

  return (err == NO_ERROR) ? er_errid () : err;
}

/*
 * jsp_is_function - is the routine a function?
 *   return: true if it is a function, false if it is a procedure or its type cannot be read. The error of a
 *           read that failed (see jsp_is_lookup_failure ()) is left set.
 *   sp_mop(in): a routine
 */
static bool
jsp_is_function (MOP sp_mop)
{
  DB_VALUE sp_type_val;
  int save;
  bool is_function = false;

  AU_SAVE_AND_DISABLE (save);
  if (db_get (sp_mop, SP_ATTR_SP_TYPE, &sp_type_val) == NO_ERROR)
    {
      is_function = (db_get_int (&sp_type_val) == SP_TYPE_FUNCTION);
    }
  else if (!jsp_is_lookup_failure (er_errid ()))
    {
      er_clear ();
    }
  AU_RESTORE (save);

  return is_function;
}

/*
 * jsp_find_package_routine_of_current_user - find the routine b of the package a of the current user for a name
 *                                            <a>.<b>
 *   return: error code. Finding no routine is not an error
 *   name(in): the routine name as given
 *   sp_mop_p(out): the routine found, or NULL. It is NULL unless name is <a>.<b>
 */
static int
jsp_find_package_routine_of_current_user (const char *name, MOP *sp_mop_p)
{
  const char *dot = strchr (name, '.');
  int err = NO_ERROR;

  *sp_mop_p = NULL;

  if (dot == NULL || strchr (dot + 1, '.') != NULL)
    {
      return NO_ERROR;
    }

  // A system class name cannot be a package name, and jsp_user_specified_name () would not prepend the current
  // user name to it.
  std::string pkg_name (name, dot - name);
  if (sm_check_system_class_by_name (pkg_name))
    {
      return NO_ERROR;
    }

  char *user_pkg_name = jsp_user_specified_name (pkg_name.c_str ());

  if (user_pkg_name != NULL && user_pkg_name[0] != '\0')
    {
      std::string pkg_routine_name = std::string (user_pkg_name) + dot;

      *sp_mop_p = jsp_find_stored_procedure (pkg_routine_name.c_str ());
      if (*sp_mop_p == NULL)
	{
	  if (er_errid () != ER_SP_NOT_EXIST)
	    {
	      ASSERT_ERROR_AND_SET (err);
	    }
	  else
	    {
	      er_clear ();
	    }
	}
    }

  free_and_init (user_pkg_name);
  return err;
}

/*
 * jsp_resolve_routine - find the routine that a name written by the user refers to
 *   return: error code
 *   name(in): the routine name as given: <routine>, <a>.<b>, or <user>.<package>.<routine>
 *   functions_only(in): count functions only. A routine called in an expression must be a function
 *   sp_mop_p(out): the routine found
 *
 * Note: <a>.<b> reads as <user>.<routine> or as <package>.<routine> of the current user, the two
 *       readings that get_user_defined_routine_info () in method_callback.cpp tries too. A name
 *       matching both is ambiguous. The routines are counted whether or not the current user may
 *       execute them, so that the name refers to the same routine for every user.
 *
 *       With functions_only, a procedure is not counted. If no function is found but a procedure
 *       is, the procedure is returned so that the caller can report that a procedure cannot be
 *       called in an expression.
 *
 *       If no routine is found, the error of looking the name up as <user>.<routine> is set.
 */
int
jsp_resolve_routine (const char *name, bool functions_only, MOP *sp_mop_p)
{
  MOP sp_mop, pkg_routine_mop;
  int err;

  *sp_mop_p = NULL;

  // <package>.<routine> of the current user
  err = jsp_find_package_routine_of_current_user (name, &pkg_routine_mop);
  if (err != NO_ERROR)
    {
      return err;
    }

  // <routine>, <user>.<routine>, or <user>.<package>.<routine>
  sp_mop = jsp_find_stored_procedure (name);
  if (sp_mop == NULL)
    {
      if (er_errid () != ER_SP_NOT_EXIST || pkg_routine_mop == NULL)
	{
	  ASSERT_ERROR_AND_SET (err);
	  return err;
	}
      er_clear ();
    }

  if (sp_mop == pkg_routine_mop)
    {
      // both readings are the same routine: dbms_output.<routine> of the user public
      pkg_routine_mop = NULL;
    }

  if (sp_mop != NULL && pkg_routine_mop != NULL && functions_only)
    {
      bool is_function = jsp_is_function (sp_mop);
      bool is_pkg_function = jsp_is_function (pkg_routine_mop);

      err = er_errid ();
      if (jsp_is_lookup_failure (err))
	{
	  return err;
	}

      if (is_function != is_pkg_function)
	{
	  // only one of them is a function
	  if (is_pkg_function)
	    {
	      sp_mop = NULL;
	    }
	  else
	    {
	      pkg_routine_mop = NULL;
	    }
	}
      else if (!is_function)
	{
	  // two procedures: report the one read as <user>.<routine>, which cannot be called here either
	  pkg_routine_mop = NULL;
	}
    }

  if (sp_mop != NULL && pkg_routine_mop != NULL)
    {
      err = ER_SP_AMBIGUOUS_NAME;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, name);
      return err;
    }

  *sp_mop_p = (sp_mop != NULL) ? sp_mop : pkg_routine_mop;
  return NO_ERROR;
}

/*
 * jsp_find_standalone_routine - find the routine that ALTER PROCEDURE/FUNCTION, change_sp_owner or
 *                               GRANT/REVOKE ... ON PROCEDURE names
 *   return: error code
 *   name(in): the routine name as given: <routine>, <a>.<b>, or <user>.<package>.<routine>
 *   op_name(in): the operation, for the error message
 *   sp_mop_p(out): the routine found
 *
 * Note: the name is read as jsp_resolve_routine () reads it, but a package routine cannot be altered or
 *       granted on its own, so <a>.<b> is the routine b of the user a when there is one. Only otherwise it is
 *       read as <package>.<routine> of the current user, so that a package routine it names is reported as such.
 */
int
jsp_find_standalone_routine (const char *name, const char *op_name, MOP *sp_mop_p)
{
  MOP sp_mop, pkg_mop = NULL;
  int err;

  *sp_mop_p = NULL;

  // <routine>, <user>.<routine>, or <user>.<package>.<routine>
  sp_mop = jsp_find_stored_procedure (name);
  if (sp_mop == NULL)
    {
      if (er_errid () != ER_SP_NOT_EXIST)
	{
	  ASSERT_ERROR_AND_SET (err);
	  return err;
	}

      // only then <package>.<routine> of the current user, to report that it cannot be the target
      er_stack_push ();
      err = jsp_find_package_routine_of_current_user (name, &sp_mop);
      if (err != NO_ERROR)
	{
	  er_stack_pop_and_keep_error ();
	  return err;
	}
      er_stack_pop ();		// back to the error of looking the name up as <user>.<routine>

      if (sp_mop == NULL)
	{
	  ASSERT_ERROR_AND_SET (err);
	  return err;
	}
      er_clear ();
    }

  // a package routine is found through <package>.<routine>, or through dbms_output.<routine>
  err = jsp_get_package_of_member (sp_mop, &pkg_mop);
  if (err != NO_ERROR)
    {
      return err;
    }
  if (pkg_mop != NULL)
    {
      err = ER_SP_PKG_ROUTINE_NOT_ALLOWED;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 2, op_name, name);
      return err;
    }

  *sp_mop_p = sp_mop;
  return NO_ERROR;
}

/*
 * jsp_alter_stored_procedure
 *   return: if failed return error code else NO_ERROR
 *   parser(in/out): parser environment
 *   statement(in): a statement node
 *
 * Note:
 */

int
jsp_alter_stored_procedure (PARSER_CONTEXT *parser, PT_NODE *statement)
{
  int err = NO_ERROR, sp_recompile, save, lang;
  bool has_savepoint = false;
  PT_NODE *sp_name = NULL, *sp_owner = NULL, *sp_comment = NULL;
  const char *name_str = NULL, *owner_str = NULL, *comment_str = NULL, *target_cls = NULL;
  char downcase_owner_name[DB_MAX_USER_LENGTH];
  downcase_owner_name[0] = '\0';
  PT_MISC_TYPE type;
  SP_TYPE_ENUM real_type;
  MOP sp_mop = NULL, new_owner_mop = NULL, owner_mop = NULL;
  DB_VALUE user_val, sp_type_val, sp_lang_val, target_cls_val, generated_val;

  assert (statement != NULL);

  CHECK_MODIFICATION_ERROR ();

  if (prm_get_bool_value (PRM_ID_BLOCK_DDL_STATEMENT))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BLOCK_DDL_STMT, 0);
      return ER_BLOCK_DDL_STMT;
    }

  db_make_null (&user_val);
  db_make_null (&sp_type_val);
  db_make_null (&sp_lang_val);
  db_make_null (&target_cls_val);

  type = PT_NODE_SP_TYPE (statement);
  sp_name = statement->info.sp.name;
  assert (sp_name != NULL);

  sp_owner = statement->info.sp.owner;
  sp_recompile = statement->info.sp.recompile;
  sp_comment = statement->info.sp.comment;

  assert (sp_owner != NULL || sp_comment != NULL || sp_recompile);

  name_str = sp_name->info.name.original;
  assert (name_str != NULL);

  if (sp_owner != NULL)
    {
      owner_str = sp_owner->info.name.original;
      assert (owner_str != NULL);
    }

  comment_str = (char *) PT_NODE_SP_COMMENT (statement);

  AU_SAVE_AND_DISABLE (save);

  /* existence of sp */
  err = jsp_find_standalone_routine (name_str, (type == PT_SP_FUNCTION) ? "ALTER FUNCTION" : "ALTER PROCEDURE",
				     &sp_mop);
  if (err != NO_ERROR)
    {
      goto error;
    }

  err = db_get (sp_mop, SP_ATTR_IS_SYSTEM_GENERATED, &generated_val);
  if (err != NO_ERROR)
    {
      goto error;
    }

  if (1 == db_get_int (&generated_val))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_ALTER_NOT_ALLOWED_SYSTEM_GENERATED, 0);
      err = er_errid ();
      goto error;
    }

  /* check type */
  err = db_get (sp_mop, SP_ATTR_SP_TYPE, &sp_type_val);
  if (err != NO_ERROR)
    {
      goto error;
    }

  real_type = (SP_TYPE_ENUM) db_get_int (&sp_type_val);
  if (real_type != jsp_map_pt_misc_to_sp_type (type))
    {
      err = ER_SP_INVALID_TYPE;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 2, name_str,
	      real_type == SP_TYPE_FUNCTION ? "FUNCTION" : "PROCEDURE");
      goto error;
    }

  /* authentication: check before anything is changed */
  owner_mop = jsp_get_owner (sp_mop);
  if (owner_mop == NULL)
    {
      // jsp_get_owner () returns NULL only when reading the owner failed, which sets the error
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  if (!ws_is_same_object (owner_mop, Au_user) && !au_is_dba_group_member (Au_user))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_DDL_NOT_ALLOWED_PRIVILEGES, 1, "alter");
      err = er_errid ();
      goto error;
    }

  // An ALTER can carry several changes, and the owner change alone rewrites the routine's rows
  // and its code. The savepoint keeps a failure in a later change from leaving an earlier one
  // applied.
  err = tran_system_savepoint (SAVEPOINT_ALTER_STORED_PROC);
  if (err != NO_ERROR)
    {
      goto error;
    }
  has_savepoint = true;

  /* change the owner */
  if (sp_owner != NULL)
    {
      /* existence of new owner */
      new_owner_mop = db_find_user (owner_str);
      if (new_owner_mop == NULL)
	{
	  err = ER_OBJ_OBJECT_NOT_FOUND;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, owner_str);
	  goto error;
	}

      err = au_change_sp_owner_with_transfer_privileges (parser, sp_mop, new_owner_mop);
      if (err != NO_ERROR)
	{
	  goto error;
	}
    }

  /* pl/csql compile */
  if (sp_recompile)
    {
      /* check lang */
      err = db_get (sp_mop, SP_ATTR_LANG, &sp_lang_val);
      if (err != NO_ERROR)
	{
	  goto error;
	}

      lang = db_get_int (&sp_lang_val);
      if (lang == SP_LANG_PLCSQL)
	{
	  err = db_get (sp_mop, SP_ATTR_TARGET_CLASS, &target_cls_val);
	  if (err != NO_ERROR)
	    {
	      goto error;
	    }
	  target_cls = db_get_string (&target_cls_val);
	  if (target_cls == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	      err = er_errid ();
	      goto error;
	    }

	  owner_str = sm_qualifier_name (name_str, downcase_owner_name, DB_MAX_USER_LENGTH);

	  err = alter_stored_procedure_code (parser, sp_mop, target_cls, owner_str, sp_recompile);
	  if (err != NO_ERROR)
	    {
	      goto error;
	    }
	}
    }

  /* change the comment */
  if (sp_comment != NULL)
    {
      db_make_string (&user_val, comment_str);
      err = obj_set (sp_mop, SP_ATTR_COMMENT, &user_val);
      if (err != NO_ERROR)
	{
	  goto error;
	}
    }

  /* OWNER TO the current owner alone changes nothing (see au_change_sp_owner_with_transfer_privileges ()) */
  if (sp_comment == NULL && new_owner_mop != NULL && ws_is_same_object (new_owner_mop, owner_mop))
    {
      // do not update timestamp
      // nothing has happened in au_change_sp_owner_with_transfer_privileges()
    }
  else
    {
      err = db_put_obj_timestamps (sp_mop, false);
      if (err != NO_ERROR)
	{
	  goto error;
	}
    }

error:

  if (err != NO_ERROR && has_savepoint)
    {
      tran_abort_upto_system_savepoint (SAVEPOINT_ALTER_STORED_PROC);
    }

  pr_clear_value (&user_val);
  pr_clear_value (&sp_type_val);
  pr_clear_value (&sp_lang_val);
  pr_clear_value (&target_cls_val);
  AU_RESTORE (save);

  return err;
}

/*
 * jsp_map_pt_misc_to_sp_type
 *   return : stored procedure type ( Procedure or Function )
 *   pt_enum(in): Misc Types
 *
 * Note:
 */

static SP_TYPE_ENUM
jsp_map_pt_misc_to_sp_type (PT_MISC_TYPE pt_enum)
{
  if (pt_enum == PT_SP_PROCEDURE)
    {
      return SP_TYPE_PROCEDURE;
    }
  else
    {
      return SP_TYPE_FUNCTION;
    }
}

/*
 * jsp_map_pt_misc_to_sp_mode
 *   return : stored procedure mode ( input or output or inout )
 *   pt_enum(in) : Misc Types
 *
 * Note:
 */

static SP_MODE_ENUM
jsp_map_pt_misc_to_sp_mode (PT_MISC_TYPE pt_enum)
{
  if (pt_enum == PT_INPUT || pt_enum == PT_NOPUT)
    {
      return SP_MODE_IN;
    }
  else if (pt_enum == PT_OUTPUT)
    {
      return SP_MODE_OUT;
    }
  else
    {
      return SP_MODE_INOUT;
    }
}

static SP_DIRECTIVE_ENUM
jsp_map_pt_to_sp_authid (PT_MISC_TYPE pt_authid)
{
  assert (pt_authid == PT_AUTHID_OWNER || pt_authid == PT_AUTHID_CALLER);
  return (pt_authid == PT_AUTHID_OWNER ? SP_DIRECTIVE_ENUM::SP_DIRECTIVE_RIGHTS_OWNER :
	  SP_DIRECTIVE_ENUM::SP_DIRECTIVE_RIGHTS_CALLER);
}

static SP_DIRECTIVE_ENUM
jsp_map_pt_to_sp_dtrm_type (PT_MISC_TYPE pt_dtrm_type, SP_DIRECTIVE_ENUM directive)
{
  assert (pt_dtrm_type == PT_NOT_DETERMINISTIC || pt_dtrm_type == PT_DETERMINISTIC);

  if (pt_dtrm_type == PT_DETERMINISTIC)
    {
      directive = static_cast<SP_DIRECTIVE_ENUM> (static_cast<int> (directive) | static_cast<int>
		  (SP_DIRECTIVE_ENUM::SP_DIRECTIVE_DETERMINISTIC));
    }

  return directive;
}

/*
 * jsp_user_specified_name - sm_user_specified_name () with its bounds checked, into a new string
 *   return: the qualified name in lowercase, or an empty string if str cannot be one.
 *           Never NULL unless the allocation fails; the caller frees it.
 *   str(in) :
 *
 * Note: The parser bounds each identifier of str, but not their join, so a qualified name can be
 *       longer than an identifier buffer holds. sm_downcase_name () and sm_user_specified_name ()
 *       assert their bounds instead of checking them, which means a release build writes past the
 *       buffer, so such a name has to be refused before it reaches them. Callers already treat an
 *       empty name as invalid.
 */

static char *
jsp_user_specified_name (const char *str)
{
  char buffer[SM_MAX_IDENTIFIER_LENGTH];
  const char *dot = strchr (str, '.');

  // The total bounds the write into buffer. A name without a qualifier needs no check of its own:
  // sm_user_specified_name () refuses one too long to prepend the current user name to.
  if (intl_identifier_lower_string_size (str) >= (int) sizeof (buffer))
    {
      return strdup ("");
    }

  if (dot != NULL)
    {
      // already qualified: <owner>.<name>, or <owner>.<package>.<routine> of a package routine.
      // It only needs downcasing. sm_user_specified_name () would do the same, but it asserts that
      // the part after the first dot fits what is left of an identifier after an owner, which
      // <package>.<routine> may not.
      sm_downcase_name (str, buffer, sizeof (buffer));
    }
  else
    {
      sm_user_specified_name (str, buffer, sizeof (buffer));
    }

  return strdup (buffer);
}

/*
 * jsp_check_stored_procedure_name -
 *   return: java stored procedure name, or an empty string if str cannot be one
 *   str(in) :
 *
 * Note: convert lowercase
 */

static char *
jsp_check_stored_procedure_name (const char *str)
{
  char *name = NULL;
  static const int dbms_output_len = strlen ("dbms_output.");

  if (strncasecmp (str, "dbms_output.", dbms_output_len) == 0)
    {
      // the result is a three-part name, which is longer than a single identifier
      static const char qualifier[] = "public.dbms_output.";
      char buffer[sizeof (qualifier) - 1 + SM_MAX_IDENTIFIER_LENGTH];
      char tmp[SM_MAX_IDENTIFIER_LENGTH];
      const char *member = str + dbms_output_len;

      if (intl_identifier_lower_string_size (member) < (int) sizeof (tmp)
	  && sm_downcase_name (member, tmp, sizeof (tmp)) != NULL)
	{
	  snprintf (buffer, sizeof (buffer), "%s%s", qualifier, tmp);
	  name = strdup (buffer);
	}
      else
	{
	  name = strdup ("");
	}
    }
  else
    {
      name = jsp_user_specified_name (str);
    }

  return name;
}

/*
 * drop_stored_procedure -
 *   return: Error code
 *   name(in): jsp name
 *   expected_type(in):
 *   allow_system_generated(in): drop it even if the engine created it
 *
 * Note:
 */

static int
drop_stored_procedure (const char *name, SP_TYPE_ENUM expected_type, bool allow_system_generated)
{
  MOP sp_mop, owner, save_user;
  int save;
  int err;
  char unique_name[DB_MAX_IDENTIFIER_LENGTH + 1];
  unique_name[0] = '\0';

  AU_SAVE_AND_DISABLE (save);

  err = check_stored_procedure_modifiable (name, expected_type, &sp_mop, &owner, allow_system_generated, false);
  if (err != NO_ERROR)
    {
      goto error;
    }

  err = drop_stored_procedure_code (sp_mop);
  if (err != NO_ERROR)
    {
      goto error;
    }

  err = drop_stored_procedure_args (sp_mop);
  if (err != NO_ERROR)
    {
      goto error;
    }

  /* before deleting an object, all permissions are revoked. */
  if (jsp_get_unique_name (sp_mop, unique_name, DB_MAX_IDENTIFIER_LENGTH) == NULL)
    {
      // the revocation below is keyed by this name, so it cannot go on without it
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  save_user = Au_user;
  err = AU_SET_USER (owner);
  if (err == NO_ERROR)
    {
      err = au_object_revoke_all_privileges (DB_OBJECT_PROCEDURE, owner, unique_name);
    }

  // restore the user even when switching to the owner failed: au_set_user () can fail after
  // having changed the current user
  AU_SET_USER (save_user);

  if (err != NO_ERROR)
    {
      goto error;
    }

  err = au_delete_auth_of_dropping_database_object (DB_OBJECT_PROCEDURE, name);
  if (err != NO_ERROR)
    {
      goto error;
    }

  err = obj_delete (sp_mop);

error:
  AU_RESTORE (save);

  return err;
}

/*
 * replace_stored_procedure - replace an existing stored procedure with sp_info
 *   return: Error code
 *   sp_mop_p(out): the replaced stored procedure
 *   sp_info(in): the new definition of the stored procedure
 *
 * Note: The _db_stored_procedure row is overwritten in place instead of being dropped and created again.
 *       The privileges granted on the stored procedure refer to the OID of the row, so they are kept.
 */

static int
replace_stored_procedure (MOP *sp_mop_p, SP_INFO &sp_info)
{
  MOP sp_mop;
  int err;

  err = check_stored_procedure_modifiable (sp_info.unique_name.data (), sp_info.sp_type, &sp_mop, NULL, false, true);
  if (err != NO_ERROR)
    {
      return err;
    }

  err = drop_stored_procedure_code (sp_mop);
  if (err != NO_ERROR)
    {
      return err;
    }

  err = drop_stored_procedure_args (sp_mop);
  if (err != NO_ERROR)
    {
      return err;
    }

  err = sp_replace_stored_procedure (sp_mop, sp_info);
  if (err != NO_ERROR)
    {
      return err;
    }

  *sp_mop_p = sp_mop;
  return NO_ERROR;
}

/*
 * check_stored_procedure_modifiable - check that the current user can drop or replace the stored procedure
 *   return: Error code
 *   name(in): jsp name
 *   expected_type(in):
 *   sp_mop_p(out): the stored procedure
 *   owner_p(out): the owner of the stored procedure (can be NULL)
 *   allow_system_generated(in): accept it even if the engine created it
 *   is_replace(in): true for CREATE OR REPLACE, false for DROP; it selects the error message
 *
 * Note: It checks the existence, the owner or DBA privilege, the system generated flag and the type.
 *       ALTER does not use it.
 */

static int
check_stored_procedure_modifiable (const char *name, SP_TYPE_ENUM expected_type, MOP *sp_mop_p, MOP *owner_p,
				   bool allow_system_generated, bool is_replace)
{
  MOP sp_mop, owner;
  DB_VALUE sp_type_val, owner_val, generated_val;
  SP_TYPE_ENUM real_type;
  int save;
  int err;

  AU_SAVE_AND_DISABLE (save);

  db_make_null (&owner_val);

  sp_mop = jsp_find_stored_procedure (name);
  if (sp_mop == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  err = db_get (sp_mop, SP_ATTR_OWNER, &owner_val);
  if (err != NO_ERROR)
    {
      goto error;
    }
  owner = db_get_object (&owner_val);

  if (!ws_is_same_object (owner, Au_user) && !au_is_dba_group_member (Au_user))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_DDL_NOT_ALLOWED_PRIVILEGES, 1, is_replace ? "replace" : "drop");
      err = er_errid ();
      goto error;
    }

  err = db_get (sp_mop, SP_ATTR_IS_SYSTEM_GENERATED, &generated_val);
  if (err != NO_ERROR)
    {
      goto error;
    }

  if (!allow_system_generated && 1 == db_get_int (&generated_val))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
	      is_replace ? ER_SP_REPLACE_NOT_ALLOWED_SYSTEM_GENERATED : ER_SP_DROP_NOT_ALLOWED_SYSTEM_GENERATED, 0);
      err = er_errid ();
      goto error;
    }

  err = db_get (sp_mop, SP_ATTR_SP_TYPE, &sp_type_val);
  if (err != NO_ERROR)
    {
      goto error;
    }

  real_type = (SP_TYPE_ENUM) db_get_int (&sp_type_val);
  if (real_type != expected_type)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_INVALID_TYPE, 2, name,
	      real_type == SP_TYPE_FUNCTION ? "FUNCTION" : "PROCEDURE");
      err = er_errid ();
      goto error;
    }

  *sp_mop_p = sp_mop;
  if (owner_p != NULL)
    {
      *owner_p = owner;
    }

error:
  AU_RESTORE (save);

  pr_clear_value (&owner_val);

  return err;
}

/*
 * drop_stored_procedure_args - delete the argument rows of a stored procedure
 *   return: Error code
 *   sp_mop(in): the stored procedure
 *
 * Note:
 */

static int
drop_stored_procedure_args (MOP sp_mop)
{
  MOP arg_mop;
  DB_VALUE arg_cnt_val, args_val, temp;
  DB_SET *arg_set_p;
  int save, i, arg_cnt;
  int err;

  AU_SAVE_AND_DISABLE (save);

  db_make_null (&args_val);

  err = db_get (sp_mop, SP_ATTR_ARG_COUNT, &arg_cnt_val);
  if (err != NO_ERROR)
    {
      goto error;
    }

  arg_cnt = db_get_int (&arg_cnt_val);

  err = db_get (sp_mop, SP_ATTR_ARGS, &args_val);
  if (err != NO_ERROR)
    {
      goto error;
    }

  arg_set_p = db_get_set (&args_val);

  for (i = 0; i < arg_cnt; i++)
    {
      err = set_get_element (arg_set_p, i, &temp);
      if (err != NO_ERROR)
	{
	  goto error;
	}

      arg_mop = db_get_object (&temp);
      err = obj_delete (arg_mop);
      pr_clear_value (&temp);
      if (err != NO_ERROR)
	{
	  goto error;
	}
    }

error:
  AU_RESTORE (save);

  pr_clear_value (&args_val);

  return err;
}

/*
 * drop_stored_procedure_code - delete the code row of a stored procedure
 *   return: Error code
 *   sp_mop(in): the stored procedure
 *
 * Note: Only a PL/CSQL stored procedure has a code row.
 *       The caller checks the stored procedure with check_stored_procedure_modifiable ().
 */

static int
drop_stored_procedure_code (MOP sp_mop)
{
  MOP code_mop;
  DB_VALUE lang_val, target_cls_val;
  const char *target_cls;
  int save, lang;
  int err;

  AU_SAVE_AND_DISABLE (save);

  db_make_null (&target_cls_val);

  err = db_get (sp_mop, SP_ATTR_LANG, &lang_val);
  if (err != NO_ERROR)
    {
      goto error;
    }

  lang = db_get_int (&lang_val);
  if (lang == SP_LANG_PLCSQL)
    {
      err = db_get (sp_mop, SP_ATTR_TARGET_CLASS, &target_cls_val);
      if (err != NO_ERROR)
	{
	  goto error;
	}

      target_cls = db_get_string (&target_cls_val);
      if (target_cls == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  err = er_errid ();
	  goto error;
	}

      code_mop = jsp_find_stored_procedure_code (target_cls);
      if (code_mop == NULL)
	{
	  ASSERT_ERROR_AND_SET (err);
	  goto error;
	}

#if !defined (NDEBUG)
      {
	DB_VALUE sp_owner_val, code_owner_val;

	db_make_null (&sp_owner_val);
	db_make_null (&code_owner_val);
	if (db_get (sp_mop, SP_ATTR_OWNER, &sp_owner_val) == NO_ERROR
	    && db_get (code_mop, SP_ATTR_OWNER, &code_owner_val) == NO_ERROR)
	  {
	    assert (ws_is_same_object (db_get_object (&sp_owner_val), db_get_object (&code_owner_val)));
	  }
	pr_clear_value (&sp_owner_val);
	pr_clear_value (&code_owner_val);
      }
#endif

      // TODO: If a unreloadable SP is deleted, mark a flag in PL server to block calling the deleted SP
      err = obj_delete (code_mop);
    }

error:
  AU_RESTORE (save);

  pr_clear_value (&target_cls_val);

  return err;
}

/*
 * alter_stored_procedure_code -
 *   return: Error code
 *   name(in): jsp name
 *
 * Note:
 */

int
alter_stored_procedure_code (PARSER_CONTEXT *parser, MOP sp_mop, const char *name, const char *owner_str,
			     int sp_recompile)
{
  const char *scode = NULL, *decl = NULL;
  int scode_len, save, err;
  MOP code_mop;
  DB_VALUE scode_val, value;
  PLCSQL_COMPILE_REQUEST pl_sp_compile_request;
  PLCSQL_COMPILE_RESPONSE pl_sp_compile_response;
  SP_INFO sp_info;
  SP_CODE_INFO code_info;
  DB_OBJECT *object_p;
  DB_OTMPL *obt_p = NULL;

  AU_SAVE_AND_DISABLE (save);

  db_make_null (&scode_val);
  db_make_null (&value);

  code_mop = jsp_find_stored_procedure_code (name);
  if (code_mop == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  err = db_get (code_mop, SP_CODE_ATTR_SCODE, &scode_val);
  if (err != NO_ERROR)
    {
      goto error;
    }

  scode = db_get_string (&scode_val);
  scode_len = db_get_string_size (&scode_val);

  sp_info.owner = db_find_user (owner_str);
  if (sp_info.owner == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  assert (scode && scode_len);
  pl_sp_compile_request.type = PLCSQL_COMPILE_TYPE_SP;
  pl_sp_compile_request.code.assign (scode, scode_len);
  pl_sp_compile_request.owner.assign (owner_str);
  pr_clear_value (&scode_val);

  /* the column is 1 for a procedure of a block of a trigger, and NULL for the others */
  err = db_get (code_mop, SP_CODE_ATTR_IS_SYSTEM_GENERATED, &value);
  if (err != NO_ERROR)
    {
      goto error;
    }
  if (!DB_IS_NULL (&value) && db_get_int (&value) == 1)
    {
      pl_sp_compile_request.line_offset = JSP_TRIGGER_BLOCK_LINE_OFFSET;
    }
  pr_clear_value (&value);

  // TODO: Only the owner's rights is supported for PL/CSQL
  au_perform_push_user (sp_info.owner);
  err = plcsql_compile (pl_sp_compile_request, pl_sp_compile_response);
  au_perform_pop_user ();

  if (err == NO_ERROR && pl_sp_compile_response.err_code == NO_ERROR)
    {
      decl = pl_sp_compile_response.java_signature.c_str ();
    }
  else if (err == ER_LK_UNILATERALLY_ABORTED || er_errid () == ER_LK_UNILATERALLY_ABORTED)
    {
      /* as in jsp_create_stored_procedure_internal () */
      err = ER_LK_UNILATERALLY_ABORTED;
      goto error;
    }
  else
    {
      err = ER_SP_COMPILE_ERROR;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_COMPILE_ERROR, 1, pl_sp_compile_response.err_msg.c_str ());
      pt_record_error (parser, parser->statement_number, pl_sp_compile_response.err_line, pl_sp_compile_response.err_column,
		       er_msg (),
		       NULL);
      goto error;
    }

  {
    std::string target = decl;
    sp_split_target_signature (target, sp_info.target_class, sp_info.target_method);
  }

  code_info.name = sp_info.target_class;
  code_info.compile_id = pl_sp_compile_response.compile_id;
  code_info.ocode = pl_sp_compile_response.compiled_code;

  if (sp_recompile == 1)
    {
      /* recompile */
      code_info.owner = NULL;
    }
  else
    {
      /* owner to */
      code_info.owner = sp_info.owner;
    }

  err = sp_edit_stored_procedure_code (code_mop, code_info);
  if (err != NO_ERROR)
    {
      goto error;
    }

  /* Update the target_class column in the _db_stored_procedure catalog. */
  obt_p = dbt_edit_object (sp_mop);
  if (obt_p == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  db_make_string (&value, sp_info.target_class.data ());
  err = dbt_put_internal (obt_p, SP_ATTR_TARGET_CLASS, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_string (&value, sp_info.target_method.data ());
  err = dbt_put_internal (obt_p, SP_ATTR_TARGET_METHOD, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  object_p = dbt_finish_object (obt_p);
  if (!object_p)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }
  obt_p = NULL;

  // NOTE: object_p is the routine that was edited, not a newly created object, so it is left
  //       alone when the flush fails
  err = locator_flush_instance (object_p);
  if (err != NO_ERROR)
    {
      goto error;
    }

error:
  // the template is still open when an error escapes between dbt_edit_object () and
  // dbt_finish_object ()
  if (obt_p)
    {
      dbt_abort_object (obt_p);
    }

  AU_RESTORE (save);

  pr_clear_value (&scode_val);
  pr_clear_value (&value);

  return err;
}

/*
 * jsp_set_prepare_call -
 *   return: none
 *
 * Note:
 */

void
jsp_set_prepare_call (void)
{
  int depth = tran_get_libcas_depth ();
  is_prepare_call[depth] = true;
}

/*
 * jsp_unset_prepare_call -
 *   return: none
 *
 * Note:
 */

void
jsp_unset_prepare_call (void)
{
  int depth = tran_get_libcas_depth ();
  is_prepare_call[depth] = false;
}

/*
 * jsp_is_prepare_call -
 *   return: bool
 *
 * Note:
 */

bool
jsp_is_prepare_call ()
{
  int depth = tran_get_libcas_depth ();
  return is_prepare_call[depth];
}

static int
jsp_check_overflow_args (PARSER_CONTEXT *parser, PT_NODE *node, int num_params, int num_args)
{
  if (num_args > num_params)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_INVALID_PARAM_COUNT, 2, num_params, num_args);
      return er_errid ();
    }
  else if (num_args < num_params)
    {
      // there are trailing default arguments
      return num_params - num_args;
    }
  return 0;
}

/*
 * pt_to_method_arglist () - converts a parse expression tree list of
 *                           method call arguments to method argument array
 *   return: A NULL on error occurred
 *   parser(in):
 *   target(in):
 *   node_list(in): should be parse name nodes
 *   subquery_as_attr_list(in):
 */
static int *
pt_to_method_arglist (PARSER_CONTEXT *parser, PT_NODE *target, PT_NODE *node_list, PT_NODE *subquery_as_attr_list)
{
  int *arg_list = NULL;
  int i = 1;
  int num_args = pt_length_of_list (node_list) + 1;
  PT_NODE *node;

  arg_list = (int *) db_private_alloc (NULL, num_args);
  if (!arg_list)
    {
      return NULL;
    }

  if (subquery_as_attr_list != NULL)
    {
      if (target != NULL)
	{
	  /* the method call target is the first element in the array */
	  arg_list[0] = pt_find_attribute (parser, target, subquery_as_attr_list);
	  if (arg_list[0] == -1)
	    {
	      return NULL;
	    }
	}
      else
	{
	  i = 0;
	}

      for (node = node_list; node != NULL; node = node->next)
	{
	  arg_list[i] = pt_find_attribute (parser, node, subquery_as_attr_list);
	  if (arg_list[i] == -1)
	    {
	      return NULL;
	    }
	  i++;
	}
    }
  else
    {
      for (node = node_list; node != NULL; node = node->next)
	{
	  arg_list[i] = i;
	  i++;
	}
    }

  return arg_list;
}

/*
 * jsp_make_pl_signature () - converts a parse expression tree list of pl calls to pl_signature struct
 *   return: error_code
 *   parser(in):
 *   node_list(in): should be parse pl nodes
 *   subquery_as_attr_list(in):
 *   sig(out): pl_signature struct
 */
int
jsp_make_pl_signature (PARSER_CONTEXT *parser, PT_NODE *node, PT_NODE *subquery_as_attr_list, cubpl::pl_signature &sig)
{
  int save = 0;
  int error = NO_ERROR;
  char user_name_buffer [DB_MAX_USER_LENGTH + 1];
  DB_OBJECT *mop_p = NULL;

  assert (node);

  sp_entry entry (NUM_SP_ATTR);

  {
    const char *name = jsp_pl_call_name (parser, node);

    sig.name = db_private_strdup (NULL, name);
    if (PT_IS_METHOD (node))
      {
	sig.type = PT_IS_CLASS_METHOD (node) ? PL_TYPE_CLASS_METHOD : PL_TYPE_INSTANCE_METHOD;
      }
    else
      {
	mop_p = jsp_find_stored_procedure (name);
	if (mop_p == NULL)
	  {
	    error = er_errid ();
	    assert (error != NO_ERROR);
	    goto exit;
	  }

	AU_SAVE_AND_DISABLE (save);
	entry.oid = *WS_OID (mop_p);

	// The SQL CALL path checks EXECUTE here, when the call statement is compiled. Like the
	// other callers of this check, it runs with authorization disabled so that the owner and
	// grant catalog reads succeed while the decision is still made against the current user.
	if (jsp_check_execute_authorization (mop_p) != NO_ERROR)
	  {
	    error = er_errid ();
	    if (error == NO_ERROR)
	      {
		error = ER_FAILED;
	      }
	    goto exit;
	  }

	for (int i = 0; i < NUM_SP_ATTR; i++)
	  {
	    error = obj_get (mop_p, sp_get_entry_name (i).data (), &entry.vals[i]);
	    if (error != NO_ERROR)
	      {
		goto exit;
	      }
	  }

	int lang = db_get_int (&entry.vals[INDEX_SP_ATTR_LANG]);
	sig.type = (lang == SP_LANG_PLCSQL) ? PL_TYPE_PLCSQL : PL_TYPE_JAVA_SP;

	/* semantic check */
	int directive = db_get_int (&entry.vals[INDEX_SP_ATTR_DIRECTIVE]);

	int result_type = db_get_int (&entry.vals[INDEX_SP_ATTR_RETURN_TYPE]);
	error = jsp_check_return_type_supported ((DB_TYPE) result_type);
	if (error != NO_ERROR)
	  {
	    goto exit;
	  }

	// args
	int num_params = db_get_int (&entry.vals[INDEX_SP_ATTR_ARG_COUNT]);
	DB_SET *param_set = db_get_set (&entry.vals[INDEX_SP_ATTR_ARGS]);
	error = jsp_make_pl_args (parser, node, num_params, param_set, sig);
	if (error != NO_ERROR)
	  {
	    goto exit;
	  }

#if defined (CS_MODE)
	if (directive & SP_DIRECTIVE_ENUM::SP_DIRECTIVE_PARALLEL_ENABLE)
	  {
	    sig.is_parallel_enabled = true;
	  }
	else
	  {
	    sig.is_parallel_enabled = false;
	  }
#endif

	sig.result_type = result_type;
	if (! (directive & SP_DIRECTIVE_ENUM::SP_DIRECTIVE_RIGHTS_CALLER))
	  {
	    jsp_get_owner_name (name, user_name_buffer, DB_MAX_USER_LENGTH);
	    sig.auth = db_private_strndup (NULL, user_name_buffer, DB_MAX_USER_LENGTH);
	  }
	else
	  {
	    sig.auth = db_private_strdup (NULL, au_get_current_user_name ());
	  }
      }

    // make pl_ext
    if (PT_IS_METHOD (node))
      {
	PT_NODE *dt = node->info.method_call.on_call_target->data_type;
	/* beware of virtual classes */

	sig.ext.method.class_name = (dt->info.data_type.virt_object) ? (char *) db_get_class_name (
					    dt->info.data_type.virt_object) : (char *) dt->info.data_type.entity->info.name.original;
	sig.arg.set_arg_size (pt_length_of_list (node->info.method_call.arg_list) + 1);
	sig.ext.method.arg_pos = pt_to_method_arglist (parser, node->info.method_call.on_call_target,
				 node->info.method_call.arg_list, subquery_as_attr_list);
      }
    else
      {
	sig.ext.sp.target_class_name = db_private_strdup (NULL, db_get_string (&entry.vals[INDEX_SP_ATTR_TARGET_CLASS]));
	sig.ext.sp.target_method_name = db_private_strdup (NULL, db_get_string (&entry.vals[INDEX_SP_ATTR_TARGET_METHOD]));

	// The compile_id lives with the code, and so does the code row's identity: a standalone
	// PL/CSQL routine has its own code row, a package member shares its package's one, and a
	// Java SP has neither.
	sig.ext.sp.code_oid = OID_INITIALIZER;
	if (!DB_IS_NULL (&entry.vals[INDEX_SP_ATTR_CODE]))
	  {
	    MOP code_mop = db_get_object (&entry.vals[INDEX_SP_ATTR_CODE]);
	    DB_VALUE cid;

	    sig.ext.sp.code_oid = *WS_OID (code_mop);
	    error = db_get (code_mop, SP_CODE_ATTR_COMPILE_ID, &cid);
	    if (error != NO_ERROR)
	      {
		goto exit;
	      }
	    sig.ext.sp.compile_id = db_private_strdup (NULL, db_get_string (&cid));
	    pr_clear_value (&cid);
	  }
	else if (!DB_IS_NULL (&entry.vals[INDEX_SP_ATTR_PKG_OF]))
	  {
	    // a member of a built-in package (a Java SP) has no package code row, hence no compile_id
	    MOP pkg_mop = db_get_object (&entry.vals[INDEX_SP_ATTR_PKG_OF]);
	    DB_VALUE pkg_code, cid;

	    error = db_get (pkg_mop, PKG_ATTR_CODE, &pkg_code);
	    if (error != NO_ERROR)
	      {
		goto exit;
	      }
	    if (!DB_IS_NULL (&pkg_code))
	      {
		// the code of a package member called directly from SQL is read from this row
		// (see sp_get_code_attr ())
		sig.ext.sp.code_oid = *WS_OID (db_get_object (&pkg_code));
		sig.ext.sp.is_pkg_code = true;
		error = db_get (db_get_object (&pkg_code), PKG_CODE_ATTR_COMPILE_ID, &cid);
		pr_clear_value (&pkg_code);
		if (error != NO_ERROR)
		  {
		    goto exit;
		  }
		sig.ext.sp.compile_id = db_private_strdup (NULL, db_get_string (&cid));
		pr_clear_value (&cid);
	      }
	  }

	// the PL server runs a PL/CSQL routine by its compile_id; calling one without it would fail later
	// and less clearly (or crash the server), so report the inconsistency here
	if (sig.type == PL_TYPE_PLCSQL && sig.ext.sp.compile_id == NULL)
	  {
	    error = ER_UNEXPECTED;
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, "PL/CSQL routine without a compile_id.");
	    goto exit;
	  }
      }
  }

exit:
  if (mop_p != NULL)
    {
      AU_RESTORE (save);
    }
  return error;
}

int
jsp_make_pl_args (PARSER_CONTEXT *parser, PT_NODE *node, int num_params, DB_SET *param_set, cubpl::pl_signature &sig)
{
  int error = NO_ERROR;

  DB_VALUE temp;
  db_make_null (&temp);

  {
    sig.arg.set_arg_size (num_params);

    // check default arguments
    int num_args = pt_length_of_list (node->info.method_call.arg_list);
    int num_trailing_default_args = jsp_check_overflow_args (parser, node, num_params, num_args);
    if (num_trailing_default_args < 0)
      {
	error = er_errid ();
	goto exit_on_error;
      }

    sp_entry entry (NUM_SP_ARG_ATTR);

    for (int i = 0; i < num_params; i++)
      {
	set_get_element (param_set, i, &temp);

	MOP arg_mop_p = db_get_object (&temp);
	if (arg_mop_p == NULL)
	  {
	    error = er_errid ();
	    assert (error != NO_ERROR);
	    goto exit_on_error;
	  }

	for (int i = 0; i < NUM_SP_ARG_ATTR; i++)
	  {
	    /* the previous parameter left its attribute here */
	    pr_clear_value (&entry.vals[i]);
	    error = obj_get (arg_mop_p, sp_args_get_entry_name (i).data (), &entry.vals[i]);
	    if (error != NO_ERROR)
	      {
		goto exit_on_error;
	      }
	  }

	int arg_mode = db_get_int (&entry.vals[INDEX_SP_ARG_ATTR_MODE]);
	error = jsp_check_out_param_in_query (parser, node, arg_mode);
	if (error != NO_ERROR)
	  {
	    goto exit_on_error;
	  }

	int arg_type = db_get_int (&entry.vals[INDEX_SP_ARG_ATTR_DATA_TYPE]);
	error = jsp_check_param_type_supported ((DB_TYPE) arg_type, arg_mode);
	if (error != NO_ERROR)
	  {
	    goto exit_on_error;
	  }

	const char *default_value_str = NULL;
	int default_value_size = PL_ARG_DEFAULT_NONE;

	int num_required_args = num_params - num_trailing_default_args;

	if (i >= num_required_args)
	  {
	    int is_optional = db_get_int (&entry.vals[INDEX_SP_ARG_ATTR_IS_OPTIONAL]);
	    if (is_optional == 1)
	      {
		const DB_VALUE &default_val = entry.vals[INDEX_SP_ARG_ATTR_DEFAULT_VALUE];
		if (!DB_IS_NULL (&default_val))
		  {
		    default_value_size = db_get_string_size (&default_val); // null character
		    if (default_value_size > 0)
		      {
			default_value_str = db_get_string (&default_val);
		      }
		  }
		else
		  {
		    default_value_size = PL_ARG_DEFAULT_NULL; // special value when default value is *NULL*
		  }
	      }
	    else
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_INVALID_PARAM_COUNT, 2, num_params, num_args);
		error = er_errid ();
		goto exit_on_error;
	      }
	  }

	sig.arg.arg_mode[i] = arg_mode;
	sig.arg.arg_type[i] = arg_type;

	sig.arg.arg_default_value_size[i] = default_value_size;
	if (default_value_str)
	  {
	    sig.arg.arg_default_value[i] = db_private_strndup (NULL, default_value_str, default_value_size);
	  }
      }
  }

exit_on_error:
  return error;
}

// If sp_obj is a package member, return its owning package through *pkg_mop_p; otherwise set it to
// NULL. A member's pkg_of points at its package; it is NULL for a standalone routine.
int
jsp_get_package_of_member (const MOP sp_obj, MOP *pkg_mop_p)
{
  int save, error;
  DB_VALUE pkg_of_val;

  assert (pkg_mop_p != NULL);
  *pkg_mop_p = NULL;

  AU_SAVE_AND_DISABLE (save);

  error = db_get (sp_obj, SP_ATTR_PKG_OF, &pkg_of_val);
  if (error == NO_ERROR)
    {
      if (!DB_IS_NULL (&pkg_of_val))
	{
	  *pkg_mop_p = db_get_object (&pkg_of_val);
	}
      pr_clear_value (&pkg_of_val);
    }

  AU_RESTORE (save);
  return error;
}

/*
 * jsp_check_execute_authorization
 *   return: NO_ERROR if the current user can execute sp_obj, ER_FAILED otherwise
 *   sp_obj(in): stored procedure or package object
 *
 * Note: EXECUTE is the only authorization grantable on a stored procedure or a package.
 */

int
jsp_check_execute_authorization (const MOP sp_obj)
{
  if (au_is_dba_group_member (Au_user))
    {
      return NO_ERROR;
    }

  // EXECUTE on a package member is governed by the grant on its owning package, because a
  // privilege cannot be granted on an individual member.
  MOP pkg_mop = NULL;
  int error = jsp_get_package_of_member (sp_obj, &pkg_mop);
  if (pkg_mop != NULL)
    {
      return (au_check_package_authorization (pkg_mop) == NO_ERROR) ? NO_ERROR : ER_FAILED;
    }
  else if (error != NO_ERROR)
    {
      return error;
    }

  // check execute authorization (Au_user is granted by owner)
  if (au_check_procedure_authorization (sp_obj) == NO_ERROR)
    {
      return NO_ERROR;
    }

  return ER_FAILED;
}

PT_NODE *
jsp_get_default_expr_node_list (PARSER_CONTEXT *parser, cubpl::pl_signature &sig, bool *flag_si_datetime)
{
  PT_NODE *default_next_node_list = NULL;
  PT_NODE *default_next_node = NULL;
  for (int i = 0; i < sig.arg.arg_size; i++)
    {
      if (sig.arg.arg_default_value_size[i] == PL_ARG_DEFAULT_NULL)
	{
	  default_next_node = pt_make_string_value (parser, NULL);
	}
      else if (sig.arg.arg_default_value_size[i] == 0)
	{
	  default_next_node = pt_make_string_value (parser, "");
	}
      else if (sig.arg.arg_default_value_size[i] > 0)
	{
	  DB_DEFAULT_EXPR default_expr;
	  pt_get_default_expression_from_string (parser, sig.arg.arg_default_value[i], sig.arg.arg_default_value_size[i],
						 &default_expr);
	  if (flag_si_datetime && !*flag_si_datetime && (DB_IS_DEFAULT_DATETIME_EXPR (default_expr.default_expr_type)
	      || DB_IS_DEFAULT_UUID_TIMEBASE_EXPR (default_expr.default_expr_type)))
	    {
	      *flag_si_datetime = true;
	    }

	  if (default_expr.default_expr_type != DB_DEFAULT_NONE)
	    {
	      default_next_node = pt_make_default_value_tree_from_default_expr (parser, &default_expr);
	      if (default_next_node == NULL)
		{
		  PT_ERRORm (parser, NULL, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
		  return NULL;
		}
	    }
	  else
	    {
	      default_next_node = pt_make_string_value (parser, sig.arg.arg_default_value[i]);
	    }
	}

      if (default_next_node != NULL)
	{
	  default_next_node = pt_semantic_type (parser, default_next_node, NULL);
	  if (default_next_node == NULL)
	    {
	      return NULL;
	    }

	  default_next_node_list = parser_append_node (default_next_node, default_next_node_list);
	}
    }

  return default_next_node_list;
}
