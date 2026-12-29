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
 * sp_catalog.cpp - Implement stored procedure related system catalog's row sturcture and initializer
*/

#include "sp_catalog.hpp"

#include <vector>

#include "jsp_cl.h"
#include "authenticate.h"
#include "object_domain.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "db.h"
#include "object_accessor.h"
#include "set_object.h"
#include "locator_cl.h"
#include "sp_constants.hpp"
#include "transaction_cl.h"
#include "schema_manager.h"
#include "dbtype.h"
#include "schema_system_catalog_constants.h"    // for SP_ATTR_TARGET_METHOD_LEN

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

// the system package that the built-in stored procedures belong to
#define SP_DBMS_OUTPUT_PKG_UNIQUE_NAME  "public.dbms_output"
#define SP_DBMS_OUTPUT_PKG_NAME         "dbms_output"

// memory representation of built-in stored procedures
static std::vector <sp_info> sp_builtin_definition;

static const std::vector<std::string> sp_entry_names
{
#define MAP_LIST_ITEM(item)     SP_ATTR_##item,
  SP_ATTR_LIST
#undef MAP_LIST_ITEM
};

static const std::vector<std::string> sp_args_entry_names
{
#define MAP_LIST_ITEM(item)     SP_ARG_ATTR_##item,
  SP_ARG_ATTR_LIST
#undef MAP_LIST_ITEM
};

static const std::vector<std::string> sp_code_entry_names
{
#define MAP_LIST_ITEM(item)     SP_CODE_ATTR_##item,
  SP_CODE_ATTR_LIST
#undef MAP_LIST_ITEM
};

static int sp_add_stored_procedure_internal (MOP *mop_p, SP_INFO &info, MOP sp_mop, bool has_savepoint);
static int sp_builtin_init ();
static MOP sp_find_pkg_item (const char *class_name, const char *attr_pkg_of, const char *attr_name,
			     const char *pkg_unique_name, const char *name);

// TODO
static int sp_builtin_init ()
{
  if (sp_builtin_definition.size () > 0)
    {
      // already initialized
      return 0;
    }

  sp_info v;
  sp_arg_info a;
  DB_VALUE current_datetime;

  db_get_statement_datetime (&current_datetime);

  // common
  v.lang = SP_LANG_JAVA;
  v.is_system_generated = true;
  v.directive = SP_DIRECTIVE_RIGHTS_OWNER;
  v.owner = Au_public_user;
  v.sql_data_access = SP_SQL_TYPE_UNKNOWN;
  v.comment = "";
  v.target_class = "com.cubrid.plcsql.builtin.DBMS_OUTPUT";
  v.created_time = *db_get_datetime (&current_datetime);
  v.updated_time = *db_get_datetime (&current_datetime);

  a.is_system_generated = true;

  // DBMS_OUTPUT.enable
  v.unique_name = "public.dbms_output.enable";
  v.sp_name = "enable";
  v.sp_type = SP_TYPE_PROCEDURE;
  v.return_type = DB_TYPE_NULL;
  v.target_method = "enable(int)";

  // arg(0) of enable
  a.sp_name = v.sp_name;
  a.index_of = 0;
  a.arg_name = "s";
  a.data_type = DB_TYPE_INTEGER;
  a.mode = SP_MODE_IN;
  db_make_int (&a.default_value, 20000); // Oracle compatibility
  a.comment  = "";

  v.args.push_back (a);
  pr_clear_value (&a.default_value);

  //
  sp_builtin_definition.push_back (v);
  v.args.clear ();
  //

  // DBMS_OUTPUT.disable
  v.unique_name = "public.dbms_output.disable";
  v.sp_name = "disable";
  v.sp_type = SP_TYPE_PROCEDURE;
  v.return_type = DB_TYPE_NULL;
  v.target_method = "disable()";

  //
  sp_builtin_definition.push_back (v);
  v.args.clear ();
  //

  // DBMS_OUTPUT.put
  v.unique_name = "public.dbms_output.put";
  v.sp_name = "put";
  v.sp_type = SP_TYPE_PROCEDURE;
  v.return_type = DB_TYPE_NULL;
  v.target_method = "put(java.lang.String)";

  // arg(0) of put
  a.sp_name = v.sp_name;
  a.index_of = 0;
  a.arg_name = "str";
  a.data_type = DB_TYPE_STRING;
  a.mode = SP_MODE_IN;
  a.comment  = "";

  v.args.push_back (a);

  //
  sp_builtin_definition.push_back (v);
  v.args.clear ();
  //

  // DBMS_OUTPUT.put_line
  v.unique_name = "public.dbms_output.put_line";
  v.sp_name = "put_line";
  v.sp_type = SP_TYPE_PROCEDURE;
  v.return_type = DB_TYPE_NULL;
  v.target_method = "putLine(java.lang.String)";

  // arg(0) of put_line
  a.sp_name = v.sp_name;
  a.index_of = 0;
  a.arg_name = "str";
  a.data_type = DB_TYPE_STRING;
  a.mode = SP_MODE_IN;
  a.comment  = "";

  v.args.push_back (a);

  //
  sp_builtin_definition.push_back (v);
  v.args.clear ();
  //

  // DBMS_OUTPUT.new_line
  v.unique_name = "public.dbms_output.new_line";
  v.sp_name = "new_line";
  v.sp_type = SP_TYPE_PROCEDURE;
  v.return_type = DB_TYPE_NULL;
  v.target_method = "newLine()";

  //
  sp_builtin_definition.push_back (v);
  v.args.clear ();
  //

  // DBMS_OUTPUT.get_line
  v.unique_name = "public.dbms_output.get_line";
  v.sp_name = "get_line";
  v.sp_type = SP_TYPE_PROCEDURE;
  v.return_type = DB_TYPE_NULL;
  v.target_method = "getLine(java.lang.String[], int[])";

  // arg(0) of get_line
  a.sp_name = v.sp_name;
  a.index_of = 0;
  a.arg_name = "line";
  a.data_type = DB_TYPE_STRING;
  a.mode = SP_MODE_OUT;
  a.comment  = "";

  v.args.push_back (a);

  // arg(1) of get_line
  a.sp_name = v.sp_name;
  a.index_of = 1;
  a.arg_name = "status";
  a.data_type = DB_TYPE_INTEGER;
  a.mode = SP_MODE_OUT;
  a.comment  = "";

  v.args.push_back (a);

  //
  sp_builtin_definition.push_back (v);
  v.args.clear ();
  //

  // DBMS_OUTPUT.get_lines
  v.unique_name = "public.dbms_output.get_lines";
  v.sp_name = "get_lines";
  v.sp_type = SP_TYPE_PROCEDURE;
  v.return_type = DB_TYPE_NULL;
  v.target_method = "getLines(java.lang.String[], int[])";

  // arg(0) of get_lines
  a.sp_name = v.sp_name;
  a.index_of = 0;
  a.arg_name = "lines";
  a.data_type = DB_TYPE_STRING;
  a.mode = SP_MODE_OUT;
  a.comment  = "";

  v.args.push_back (a);

  // arg(1) of get_line
  a.sp_name = v.sp_name;
  a.index_of = 1;
  a.arg_name = "cnt";
  a.data_type = DB_TYPE_INTEGER;
  a.mode = SP_MODE_INOUT;
  a.comment  = "";

  v.args.push_back (a);

  //
  sp_builtin_definition.push_back (v);
  v.args.clear ();
  //

  return sp_builtin_definition.size ();
}

sp_entry::sp_entry (int size)
{
  vals.resize (size);
  for (DB_VALUE &val : vals)
    {
      db_make_null (&val);
    }
}

sp_entry::~sp_entry ()
{
  for (DB_VALUE &val : vals)
    {
      db_value_clear (&val);
    }
}

/*
 * sp_add_builtin_package - create the system package the built-in routines belong to
 *   return: error code
 *   mop_out(out): the created _db_package object
 *
 * Note: the row carries neither code nor a member list. It exists so that a built-in routine's
 *       pkg_of has a target; the member list is only read while dropping a package, and this one
 *       cannot be dropped (flags bit0 marks it as system generated).
 */
static int
sp_add_builtin_package (MOP *mop_out)
{
  DB_OBJECT *classobj_p, *object_p;
  DB_OTMPL *obt_p = NULL;
  DB_VALUE value, current_datetime;
  int save, err;

  AU_SAVE_AND_DISABLE (save);

  err = db_sys_datetime (&current_datetime);
  if (err != NO_ERROR)
    {
      goto error;
    }

  classobj_p = db_find_class (CT_PACKAGE_NAME);
  if (classobj_p == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  obt_p = dbt_create_object_internal (classobj_p, false);
  if (obt_p == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }

  db_make_string (&value, SP_DBMS_OUTPUT_PKG_UNIQUE_NAME);
  err = dbt_put_internal (obt_p, PKG_ATTR_UNIQUE_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_string (&value, SP_DBMS_OUTPUT_PKG_NAME);
  err = dbt_put_internal (obt_p, PKG_ATTR_PKG_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_int (&value, 1);      // bit0 == 1: system generated package
  err = dbt_put_internal (obt_p, PKG_ATTR_FLAGS, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_object (&value, Au_public_user);
  err = dbt_put_internal (obt_p, PKG_ATTR_OWNER, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  err = dbt_put_internal (obt_p, PKG_ATTR_CREATED_TIME, &current_datetime);
  if (err != NO_ERROR)
    {
      goto error;
    }

  err = dbt_put_internal (obt_p, PKG_ATTR_UPDATED_TIME, &current_datetime);
  if (err != NO_ERROR)
    {
      goto error;
    }

  object_p = dbt_finish_object (obt_p);
  if (object_p == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      goto error;
    }
  obt_p = NULL;

  err = locator_flush_instance (object_p);
  if (err != NO_ERROR)
    {
      obj_delete (object_p);
      goto error;
    }

  *mop_out = object_p;
  AU_RESTORE (save);
  pr_clear_value (&current_datetime);
  return NO_ERROR;

error:
  if (obt_p)
    {
      dbt_abort_object (obt_p);
    }
  AU_RESTORE (save);
  pr_clear_value (&current_datetime);
  return err;
}

int sp_builtin_install ()
{
  (void) sp_builtin_init ();

  int error = NO_ERROR;
  MOP pkg_mop = NULL;

  error = sp_add_builtin_package (&pkg_mop);
  if (error != NO_ERROR)
    {
      assert (false);
      return error;
    }

  for (sp_info &info : sp_builtin_definition)
    {
      // every built-in routine defined so far is a member of the DBMS_OUTPUT package
      info.pkg_of = pkg_mop;
      error = sp_add_stored_procedure_internal (NULL, info, NULL, false);
      assert (error == NO_ERROR);
    }
  return error;
}

static int
sp_check_param_type_supported (DB_TYPE domain_type, SP_MODE_ENUM mode)
{
  switch (domain_type)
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
      break;

    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_NOT_SUPPORTED_ARG_TYPE, 1, pr_type_name (domain_type));
      break;
    }

  return er_errid ();
}

int
sp_add_stored_procedure (MOP *mop_p, SP_INFO &info, bool has_savepoint)
{
  return sp_add_stored_procedure_internal (mop_p, info, NULL, has_savepoint);
}

#define SAVEPOINT_ADD_STORED_PROC "ADDSTOREDPROC"

/*
 * sp_replace_stored_procedure - overwrite an existing _db_stored_procedure row with info
 *
 * Note: The row keeps its OID, so the privileges granted on it in _db_auth and in the grantees' authorization
 *       are kept. The caller deletes the old argument rows and the old code row in advance.
 */
int
sp_replace_stored_procedure (MOP sp_mop, SP_INFO &info)
{
  assert (sp_mop != NULL);
  return sp_add_stored_procedure_internal (NULL, info, sp_mop, true);
}

/*
 * sp_add_stored_procedure_internal - write a _db_stored_procedure row and its argument rows
 *
 * Note: If sp_mop is NULL, a new row is inserted. Otherwise sp_mop is updated and its created_time is kept.
 */
static int
sp_add_stored_procedure_internal (MOP *mop_p, SP_INFO &info, MOP sp_mop, bool has_savepoint)
{
  DB_OBJECT *classobj_p, *object_p, *sp_arg_obj;
  DB_OTMPL *obt_p = NULL;
  DB_VALUE value;
  DB_SET *param = NULL;
  MOP *mop_list = NULL;
  int save, err;

  AU_SAVE_AND_DISABLE (save);

  {
    classobj_p = db_find_class (CT_STORED_PROC_NAME);
    if (classobj_p == NULL)
      {
	assert (er_errid () != NO_ERROR);
	err = er_errid ();
	goto error;
      }

    if (has_savepoint)
      {
	err = tran_system_savepoint (SAVEPOINT_ADD_STORED_PROC);
	if (err != NO_ERROR)
	  {
	    has_savepoint = false;
	    goto error;
	  }
      }

    if (sp_mop == NULL)
      {
	obt_p = dbt_create_object_internal (classobj_p, false);
      }
    else
      {
	obt_p = dbt_edit_object (sp_mop);
      }
    if (!obt_p)
      {
	assert (er_errid () != NO_ERROR);
	err = er_errid ();
	goto error;
      }

    /* unique_name */
    db_make_string (&value, info.unique_name.data ());
    err = dbt_put_internal (obt_p, SP_ATTR_UNIQUE_NAME, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    /* sp_name */
    db_make_string (&value, info.sp_name.data ());
    err = dbt_put_internal (obt_p, SP_ATTR_SP_NAME, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    db_make_int (&value, info.sp_type);
    err = dbt_put_internal (obt_p, SP_ATTR_SP_TYPE, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    err = jsp_check_return_type_supported (info.return_type);
    if (err == ER_SP_CANNOT_RETURN_RESULTSET)
      {
	// ignore this error here
	err = NO_ERROR;
	er_clear ();
      }
    else if (err != NO_ERROR)
      {
	err = er_errid ();
	goto error;
      }

    db_make_int (&value, (int) info.return_type);
    err = dbt_put_internal (obt_p, SP_ATTR_RETURN_TYPE, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    if (info.pkg_of != NULL)
      {
	db_make_object (&value, info.pkg_of);
      }
    err = dbt_put_internal (obt_p, SP_ATTR_PKG_OF, &value);
    pr_clear_value (&value);

    if (err != NO_ERROR)
      {
	goto error;
      }

    if (sp_mop != NULL)
      {
	// the caller deleted the old code row. sp_add_stored_procedure_code () sets the reference to
	// the new one, if any (a Java routine has none).
	db_make_null (&value);
	err = dbt_put_internal (obt_p, SP_ATTR_CODE, &value);
	if (err != NO_ERROR)
	  {
	    goto error;
	  }
      }

    db_make_int (&value, info.is_system_generated ? 1 : 0);
    err = dbt_put_internal (obt_p, SP_ATTR_IS_SYSTEM_GENERATED, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    db_make_int (&value, info.directive);
    err = dbt_put_internal (obt_p, SP_ATTR_DIRECTIVE, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    // args (_db_stored_procedure_args) begin
    param = set_create_sequence (0);
    if (param == NULL)
      {
	assert (er_errid () != NO_ERROR);
	err = er_errid ();
	goto error;
      }

    mop_list = (MOP *) malloc (info.args.size() * sizeof (MOP));

    int i = 0;
    for (sp_arg_info &arg: info.args)
      {
	DB_VALUE v;

	err = sp_check_param_type_supported (arg.data_type, arg.mode);
	if (err != NO_ERROR)
	  {
	    goto error;
	  }

	arg.sp_name = info.sp_name;

	err = sp_add_stored_procedure_argument (&mop_list[i], arg);
	if (err != NO_ERROR)
	  {
	    goto error;
	  }

	db_make_object (&v, mop_list[i]);
	err = set_put_element (param, i++, &v);
	pr_clear_value (&v);

	if (err != NO_ERROR)
	  {
	    goto error;
	  }
      }
    db_make_sequence (&value, param);
    err = dbt_put_internal (obt_p, SP_ATTR_ARGS, &value);
    pr_clear_value (&value);
    param = NULL;
    if (err != NO_ERROR)
      {
	goto error;
      }
    // args (_db_stored_procedure_args) end

    db_make_int (&value, (int) info.args.size ());
    err = dbt_put_internal (obt_p, SP_ATTR_ARG_COUNT, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    db_make_int (&value, info.lang);
    err = dbt_put_internal (obt_p, SP_ATTR_LANG, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    db_make_string (&value, info.target_class.data ());
    err = dbt_put_internal (obt_p, SP_ATTR_TARGET_CLASS, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    db_make_string (&value, info.target_method.data ());
    err = dbt_put_internal (obt_p, SP_ATTR_TARGET_METHOD, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    db_make_object (&value, info.owner);
    err = dbt_put_internal (obt_p, SP_ATTR_OWNER, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    db_make_int (&value, info.sql_data_access);
    err = dbt_put_internal (obt_p, SP_ATTR_SQL_DATA_ACCESS, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    if (!info.comment.empty ())
      {
	db_make_string (&value, info.comment.data ());
      }
    err = dbt_put_internal (obt_p, SP_ATTR_COMMENT, &value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    if (sp_mop == NULL)
      {
	db_make_datetime (&value, &info.created_time);
	err = dbt_put_internal (obt_p, SP_ATTR_CREATED_TIME, &value);
	pr_clear_value (&value);
	if (err != NO_ERROR)
	  {
	    goto error;
	  }
      }

    db_make_datetime (&value, &info.updated_time);
    err = dbt_put_internal (obt_p, SP_ATTR_UPDATED_TIME, &value);
    pr_clear_value (&value);
    if (err != NO_ERROR)
      {
	goto error;
      }

    object_p = dbt_finish_object (obt_p);
    if (!object_p)
      {
	assert (er_errid () != NO_ERROR);
	err = er_errid ();
	goto error;
      }
    obt_p = NULL;

    err = locator_flush_instance (object_p);
    if (err != NO_ERROR)
      {
	assert (er_errid () != NO_ERROR);
	err = er_errid ();
	if (sp_mop == NULL)
	  {
	    obj_delete (object_p);
	  }
	goto error;
      }

    if (mop_p != NULL)
      {
	*mop_p = object_p;
      }

    // args (_db_stored_procedure_args) sp_of oid begin
    for (i--; i >= 0; i--)
      {
	obt_p = dbt_edit_object (mop_list[i]);
	if (!obt_p)
	  {
	    assert (er_errid () != NO_ERROR);
	    err = er_errid ();
	    goto error;
	  }

	db_make_object (&value, object_p);
	err = dbt_put_internal (obt_p, SP_ARG_ATTR_SP_OF, &value);
	pr_clear_value (&value);
	if (err != NO_ERROR)
	  {
	    goto error;
	  }

	sp_arg_obj = dbt_finish_object (obt_p);
	if (!sp_arg_obj)
	  {
	    assert (er_errid () != NO_ERROR);
	    err = er_errid ();
	    goto error;
	  }
	obt_p = NULL;

	err = locator_flush_instance (sp_arg_obj);
	if (err != NO_ERROR)
	  {
	    assert (er_errid () != NO_ERROR);
	    err = er_errid ();
	    obj_delete (sp_arg_obj);
	    goto error;
	  }
      }
    free (mop_list);
    // args (_db_stored_procedure_args) sp_of oid end
  }

  AU_RESTORE (save);
  return NO_ERROR;

error:
  if (param)
    {
      set_free (param);
    }

  if (obt_p)
    {
      dbt_abort_object (obt_p);
    }

  if (has_savepoint)
    {
      tran_abort_upto_system_savepoint (SAVEPOINT_ADD_STORED_PROC);
    }

  AU_RESTORE (save);

  return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
}

int
sp_add_stored_procedure_argument (MOP *mop_p, SP_ARG_INFO &info)
{
  DB_OBJECT *classobj_p, *object_p;
  DB_OTMPL *obt_p = NULL;
  DB_VALUE value;
  int save;
  int err;

  db_make_null (&value);
  AU_SAVE_AND_DISABLE (save);

  classobj_p = db_find_class (CT_STORED_PROC_ARGS_NAME);
  if (classobj_p == NULL)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
      goto error;
    }

  obt_p = dbt_create_object_internal (classobj_p, false);
  if (obt_p == NULL)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
      goto error;
    }

  db_make_string (&value, info.arg_name.data ());
  err = dbt_put_internal (obt_p, SP_ARG_ATTR_ARG_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_int (&value, info.index_of);
  err = dbt_put_internal (obt_p, SP_ARG_ATTR_INDEX_OF, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_int (&value, info.is_system_generated ? 1 : 0);
  err = dbt_put_internal (obt_p, SP_ATTR_IS_SYSTEM_GENERATED, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_int (&value, info.data_type);
  err = dbt_put_internal (obt_p, SP_ARG_ATTR_DATA_TYPE, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_int (&value, info.mode);
  err = dbt_put_internal (obt_p, SP_ARG_ATTR_MODE, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_int (&value, info.is_optional);
  err = dbt_put_internal (obt_p, SP_ARG_ATTR_IS_OPTIONAL, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  err = dbt_put_internal (obt_p, SP_ARG_ATTR_DEFAULT_VALUE, &info.default_value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  if (!info.comment.empty ())
    {
      db_make_string (&value, info.comment.data ());
    }
  err = dbt_put_internal (obt_p, SP_ARG_ATTR_COMMENT, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  if (!info.default_expr.empty ())
    {
      db_make_string (&value, info.default_expr.data ());
    }
  err = dbt_put_internal (obt_p, SP_ARG_ATTR_DEFAULT_EXPR, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  object_p = dbt_finish_object (obt_p);
  if (!object_p)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
      goto error;
    }
  obt_p = NULL;

  err = locator_flush_instance (object_p);
  if (err != NO_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
      obj_delete (object_p);
      goto error;
    }

  *mop_p = object_p;

  AU_RESTORE (save);
  return NO_ERROR;

error:
  if (obt_p)
    {
      dbt_abort_object (obt_p);
    }

  AU_RESTORE (save);
  return err;
}

int
sp_add_stored_procedure_code (MOP *mop_p, SP_CODE_INFO &info)
{
  DB_OBJECT *classobj_p, *object_p;
  DB_OTMPL *obt_p = NULL;
  DB_VALUE value;
  int save;
  int err;

  AU_SAVE_AND_DISABLE (save);

  classobj_p = db_find_class (CT_STORED_PROC_CODE_NAME);
  if (classobj_p == NULL)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
      goto error;
    }

  obt_p = dbt_create_object_internal (classobj_p, false);
  if (obt_p == NULL)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
      goto error;
    }

  db_make_string (&value, info.created_time.data ());
  err = dbt_put_internal (obt_p, SP_CODE_ATTR_CREATED_TIME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_object (&value, info.owner);
  err = dbt_put_internal (obt_p, SP_ATTR_OWNER, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  /* the column stays NULL for user procedures */
  if (info.is_system_generated == 1)
    {
      db_make_int (&value, 1);
      err = dbt_put_internal (obt_p, SP_CODE_ATTR_IS_SYSTEM_GENERATED, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto error;
	}
    }

  db_make_string (&value, info.name.data ());
  err = dbt_put_internal (obt_p, SP_CODE_ATTR_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_string (&value, info.compile_id.data ());
  err = dbt_put_internal (obt_p, SP_CODE_ATTR_COMPILE_ID, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_int (&value, info.stype);
  err = dbt_put_internal (obt_p, SP_CODE_ATTR_STYPE, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_varchar (&value, DB_DEFAULT_PRECISION, info.scode.data (), info.scode.length (), lang_get_client_charset (),
		   lang_get_client_collation ());
  err = dbt_put_internal (obt_p, SP_CODE_ATTR_SCODE, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }


  db_make_int (&value, info.otype);
  err = dbt_put_internal (obt_p, SP_CODE_ATTR_OTYPE, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_varchar (&value, DB_DEFAULT_PRECISION, info.ocode.data (), info.ocode.length (), lang_get_client_charset (),
		   lang_get_client_collation ());
  err = dbt_put_internal (obt_p, SP_CODE_ATTR_OCODE, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_object (&value, info.sp_of);
  err = dbt_put_internal (obt_p, SP_CODE_ATTR_SP_OF, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  object_p = dbt_finish_object (obt_p);
  if (!object_p)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
      goto error;
    }
  obt_p = NULL;

  err = locator_flush_instance (object_p);
  if (err != NO_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
      obj_delete (object_p);
      goto error;
    }

  // the routine was created before its code row existed, so its reference to it is set here.
  // Both directions are written while authorization is disabled: a system catalog class rejects
  // a direct update otherwise.
  if (info.sp_of != NULL)
    {
      // not flushed here: it reaches the server at commit or before the next query, like any dirty object
      db_make_object (&value, object_p);
      err = obj_set (info.sp_of, SP_ATTR_CODE, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto error;
	}
    }

  if (mop_p != NULL)
    {
      *mop_p = object_p;
    }

  AU_RESTORE (save);
  return NO_ERROR;

error:
  if (obt_p)
    {
      dbt_abort_object (obt_p);
    }

  AU_RESTORE (save);
  return err;
}

int
sp_edit_stored_procedure_code (MOP code_mop, SP_CODE_INFO &info)
{
  DB_OBJECT *object_p;
  DB_OTMPL *obt_p = NULL;
  DB_VALUE value;
  int save;
  int err;

  AU_SAVE_AND_DISABLE (save);

  obt_p = dbt_edit_object (code_mop);
  if (obt_p == NULL)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
      goto error;
    }

  db_make_string (&value, info.name.data ());
  err = dbt_put_internal (obt_p, SP_CODE_ATTR_NAME, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  db_make_string (&value, info.compile_id.data ());
  err = dbt_put_internal (obt_p, SP_CODE_ATTR_COMPILE_ID, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  if (info.owner != NULL)
    {
      db_make_object (&value, info.owner);
      err = dbt_put_internal (obt_p, SP_ATTR_OWNER, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto error;
	}
    }

  db_make_varchar (&value, DB_DEFAULT_PRECISION, info.ocode.data (), info.ocode.length (), LANG_SYS_CODESET,
		   LANG_SYS_COLLATION);
  err = dbt_put_internal (obt_p, SP_CODE_ATTR_OCODE, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  object_p = dbt_finish_object (obt_p);
  if (!object_p)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
      goto error;
    }
  obt_p = NULL;

  err = locator_flush_instance (object_p);
  if (err != NO_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
      goto error;
    }

  AU_RESTORE (save);
  return NO_ERROR;

error:
  if (obt_p)
    {
      dbt_abort_object (obt_p);
    }

  AU_RESTORE (save);
  return err;
}

void
sp_split_target_signature (const std::string &s, std::string &target_cls, std::string &target_mth)
{
  std::regex RE_SPACES ("\\s+");

  auto pos_lparen = s.find_last_of ('(');
  auto pos_rparen = s.find_last_of (')');
  if (pos_lparen == std::string::npos || pos_rparen == std::string::npos)
    {
      // handle the case where '(' is not found, if necessary
      target_cls.clear();
      target_mth.clear();
      return;
    }

  std::string class_and_mth = s.substr (0, pos_lparen);
  class_and_mth = std::regex_replace (class_and_mth, RE_SPACES, ""); // remove spaces

  auto pos_dot = class_and_mth.find_last_of ('.');
  if (pos_dot == std::string::npos)
    {
      // handle the case where '.' is not found, if necessary
      target_cls.clear();
      target_mth.clear();
      return;
    }

  target_cls = class_and_mth.substr (0, pos_dot);
  target_mth = class_and_mth.substr (pos_dot + 1) + s.substr (pos_lparen); // remove spaces between method and (

  if (target_mth.length() > SP_ATTR_TARGET_METHOD_LEN)
    {
      // shorten target_mth by erasing package name prefixes in parameter types

      std::regex RE_COMMA_PACKAGE (",(java\\.lang|java\\.math|java\\.sql|cubrid\\.sql)\\.");
      std::regex RE_PAREN_PACKAGE ("\\((java\\.lang|java\\.math|java\\.sql|cubrid\\.sql)\\.");

      // param types: from '(' to ')' : parameter types
      std::string param_types = s.substr (pos_lparen, pos_rparen + 1 - pos_lparen);

      // get shorter target_mth by erasing the package name at the start of type names
      param_types = std::regex_replace (param_types, RE_SPACES, ""); // remove spaces
      param_types = std::regex_replace (param_types, RE_COMMA_PACKAGE, ",");
      param_types = std::regex_replace (param_types, RE_PAREN_PACKAGE, "(");

      size_t pos_return = s.find ("return", pos_rparen);
      if (pos_return == std::string::npos)
	{
	  target_mth = class_and_mth.substr (pos_dot + 1) + param_types;
	}
      else
	{
	  std::regex RE_PREFIX_PACKAGE ("^(java\\.lang|java\\.math|java\\.sql|cubrid\\.sql)\\.");

	  std::string ret_type = s.substr (pos_return + 6);   // 6: length of "return"
	  ret_type = std::regex_replace (ret_type, RE_SPACES, "");
	  ret_type = std::regex_replace (ret_type, RE_PREFIX_PACKAGE, "");

	  target_mth = class_and_mth.substr (pos_dot + 1) + param_types + ret_type;
	}
    }
}

std::string
sp_get_entry_name (int index)
{
  return sp_entry_names[index];
}

std::string
sp_args_get_entry_name (int index)
{
  return sp_args_entry_names[index];
}

static MOP
sp_find_pkg_item (const char *class_name, const char *attr_pkg_of, const char *attr_name,
		  const char *pkg_unique_name, const char *name)
{
  MOP pkg_classobj, pkg_mop, classobj, mop = NULL;
  DB_VALUE pkg_name_value;
  DB_VALUE value[2];
  DB_VALUE *value_ptrs[2] = { &value[0], &value[1] };
  const char *search_attrs[2] = { attr_pkg_of, attr_name };
  int au_save;

  if (!pkg_unique_name || !name)
    {
      return NULL;
    }

  pkg_classobj = db_find_class (CT_PACKAGE_NAME);
  classobj = db_find_class (class_name);
  if (pkg_classobj == NULL || classobj == NULL)
    {
      return NULL;
    }

  AU_SAVE_AND_DISABLE (au_save);

  // _db_package_var and _db_package_cursor key their rows by the package object, so the package has to be found first
  db_make_string (&pkg_name_value, pkg_unique_name);
  pkg_mop = db_find_unique (pkg_classobj, PKG_ATTR_UNIQUE_NAME, &pkg_name_value);
  if (pkg_mop == NULL)
    {
      if (er_errid () == ER_OBJ_OBJECT_NOT_FOUND)
	{
	  er_clear ();
	}
    }
  else
    {
      db_make_object (&value[0], pkg_mop);
      db_make_string (&value[1], name);
      mop = db_find_multi_unique (classobj, 2, (char **) search_attrs, value_ptrs, DB_FETCH_READ);
    }

  AU_RESTORE (au_save);

  return mop;
}

MOP
sp_find_pkg_var (const char *pkg_unique_name, const char *name)
{
  return sp_find_pkg_item (CT_PACKAGE_VAR_NAME, PKG_VAR_ATTR_PKG_OF, PKG_VAR_ATTR_NAME, pkg_unique_name, name);
}

MOP
sp_find_pkg_cursor (const char *pkg_unique_name, const char *name)
{
  return sp_find_pkg_item (CT_PACKAGE_CURSOR_NAME, PKG_CURSOR_ATTR_PKG_OF, PKG_CURSOR_ATTR_NAME, pkg_unique_name, name);
}

