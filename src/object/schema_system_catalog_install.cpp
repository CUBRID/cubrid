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
 * schema_system_catalog_install.cpp
 */

#include "schema_system_catalog_install.hpp"

#include "schema_system_catalog.hpp"
#include "db.h"
#include "dbtype_function.h"
#include "schema_system_catalog_constants.h"
#include "sp_constants.hpp"
#include "trigger_manager.h"
#include "schema_system_metadata_builder.hpp"
#include "schema_system_metadata_definition.hpp"
#include "authenticate.h"
#include "system_parameter.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define CT_DUAL_DUMMY   "dummy"

static std::function<int (DB_VALUE *)>
make_int_value_fn (int num)
{
  return [num] (DB_VALUE* val)
  {
    return db_make_int (val, num);
  };
}

static std::function<int (DB_VALUE *)>
make_double_value_fn (double num)
{
  return [num] (DB_VALUE* val)
  {
    return db_make_double (val, num);
  };
}

static std::function<int (DB_VALUE *)>
make_numeric_value_fn (const char *str)
{
  return [str] (DB_VALUE *val)
  {
    int error_code = NO_ERROR;
    error_code = numeric_coerce_string_to_num (str, strlen (str), LANG_SYS_CODESET, val);
    if (error_code != NO_ERROR)
      {
	return error_code;
      }

    FLOAT_TO_FIXED_NUMERIC (val);
    return error_code;
  };
}

/* ========================================================================== */
/* ROW INITIALIZERS (CLASS) */
/* ========================================================================== */
static int
catcls_add_data_type (DB_OBJECT *class_mop)
{
  DB_OBJECT *obj;
  DB_VALUE val;
  int i;

  const char *names[DB_TYPE_LAST] =
  {
    "INTEGER", "FLOAT", "DOUBLE", "STRING", "OBJECT",
    "SET", "MULTISET", "SEQUENCE", "ELO", "TIME",
    "TIMESTAMP", "DATE", "MONETARY", NULL /* VARIABLE */, NULL /* SUB */,
    NULL /* POINTER */, NULL /* ERROR */, "SHORT", NULL /* VOBJ */,
    NULL /* OID */,
    NULL /* VALUE */, "NUMERIC", "BIT", "VARBIT", "CHAR",

    /*
     * DB_TYPE_NCHAR and DB_TYPE_VARNCHAR will no longer be used(NCHAR was deprecated).
     * However, to maintain compatibility with previous versions, the enum list will be preserved.
     */
    NULL /* NCHAR */, NULL /* VARNCHAR */,

    NULL /* RESULTSET */, NULL /* MIDXKEY */,
    NULL /* TABLE */,
    "BIGINT", "DATETIME",
    "BLOB", "CLOB",
    "ENUM", "TIMESTAMPTZ", "TIMESTAMPLTZ", "DATETIMETZ", "DATETIMELTZ",
    "JSON", "BFILE", "CFILE"
  };

  for (i = 0; i < DB_TYPE_LAST; i++)
    {
      if (names[i] != NULL)
	{
	  obj = db_create_internal (class_mop);
	  if (obj == NULL)
	    {
	      assert (er_errid () != NO_ERROR);
	      return er_errid ();
	    }

	  db_make_int (&val, i + 1);
	  db_put_internal (obj, "type_id", &val);

	  db_make_varchar (&val, 16, names[i], strlen (names[i]), LANG_SYS_CODESET, LANG_SYS_COLLATION);
	  db_put_internal (obj, "type_name", &val);
	}
    }

  return NO_ERROR;
}

int
catcls_add_collations (DB_OBJECT *class_mop)
{
  int i;
  int count_collations;
  int found_coll = 0;

  count_collations = lang_collation_count ();

  for (i = 0; i < LANG_MAX_COLLATIONS; i++)
    {
      LANG_COLLATION *lang_coll = lang_get_collation (i);
      DB_OBJECT *obj;
      DB_VALUE val;

      assert (lang_coll != NULL);

      if (i != 0 && lang_coll->coll.coll_id == LANG_COLL_DEFAULT)
	{
	  /* iso88591 binary collation added only once */
	  continue;
	}
      found_coll++;

      obj = db_create_internal (class_mop);
      if (obj == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}

      assert (lang_coll->coll.coll_id == i);

      db_make_int (&val, i);
      db_put_internal (obj, CT_DBCOLL_COLL_ID_COLUMN, &val);

      db_make_varchar (&val, 32, lang_coll->coll.coll_name, strlen (lang_coll->coll.coll_name), LANG_SYS_CODESET,
		       LANG_SYS_COLLATION);
      db_put_internal (obj, CT_DBCOLL_COLL_NAME_COLUMN, &val);

      db_make_int (&val, (int) (lang_coll->codeset));
      db_put_internal (obj, CT_DBCOLL_CHARSET_ID_COLUMN, &val);

      db_make_int (&val, lang_coll->built_in);
      db_put_internal (obj, CT_DBCOLL_BUILT_IN_COLUMN, &val);

      db_make_int (&val, lang_coll->coll.uca_opt.sett_expansions ? 1 : 0);
      db_put_internal (obj, CT_DBCOLL_EXPANSIONS_COLUMN, &val);

      db_make_int (&val, lang_coll->coll.count_contr);
      db_put_internal (obj, CT_DBCOLL_CONTRACTIONS_COLUMN, &val);

      db_make_int (&val, (int) (lang_coll->coll.uca_opt.sett_strength));
      db_put_internal (obj, CT_DBCOLL_UCA_STRENGTH, &val);

      assert (strlen (lang_coll->coll.checksum) == 32);
      db_make_varchar (&val, 32, lang_coll->coll.checksum, 32, LANG_SYS_CODESET, LANG_SYS_COLLATION);
      db_put_internal (obj, CT_DBCOLL_CHECKSUM_COLUMN, &val);
    }

  assert (found_coll == count_collations);

  return NO_ERROR;
}

static int
catcls_add_dual (DB_OBJECT *class_mop)
{
  DB_VALUE val;
  int error_code = NO_ERROR;
  DB_OBJECT *obj = db_create_internal (class_mop);
  const char *dummy = "X";
  if (obj == NULL)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }
  error_code = db_make_varchar (&val, 1, dummy, strlen (dummy), LANG_SYS_CODESET, LANG_SYS_COLLATION);
  if (error_code == NO_ERROR)
    {
      error_code = db_put_internal (obj, CT_DUAL_DUMMY, &val);
    }

  return error_code;
}

static int
catcls_add_charsets (DB_OBJECT *class_mop)
{
  int i;

  for (i = INTL_CODESET_BINARY; i <= INTL_CODESET_LAST; i++)
    {
      DB_OBJECT *obj;
      DB_VALUE val;
      char *charset_name;

      obj = db_create_internal (class_mop);
      if (obj == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}

      db_make_int (&val, i);
      db_put_internal (obj, CT_DBCHARSET_CHARSET_ID, &val);

      charset_name = (char *) lang_charset_cubrid_name ((INTL_CODESET) i);
      if (charset_name == NULL)
	{
	  return ER_LANG_CODESET_NOT_AVAILABLE;
	}

      db_make_varchar (&val, 32, charset_name, strlen (charset_name), LANG_SYS_CODESET, LANG_SYS_COLLATION);
      db_put_internal (obj, CT_DBCHARSET_CHARSET_NAME, &val);

      db_make_int (&val, LANG_GET_BINARY_COLLATION (i));
      db_put_internal (obj, CT_DBCHARSET_DEFAULT_COLLATION, &val);

      db_make_int (&val, INTL_CODESET_MULT (i));
      db_put_internal (obj, CT_DBCHARSET_CHAR_SIZE, &val);
    }

  return NO_ERROR;
}

/* ========================================================================== */
/* MAIN APIS */
/* ========================================================================== */

static std::vector<cubschema::system_metadata_definition>
catcls_get_class_definitions (void)
{
  using namespace cubschema;

  return
  {
    system_catalog_initializer::get_class (),
    system_catalog_initializer::get_attribute (),
    system_catalog_initializer::get_domain (),
    system_catalog_initializer::get_method (),
    system_catalog_initializer::get_meth_sig (),
    system_catalog_initializer::get_meth_arg (),
    system_catalog_initializer::get_meth_file (),
    system_catalog_initializer::get_query_spec (),
    system_catalog_initializer::get_index (),
    system_catalog_initializer::get_index_key (),
    system_catalog_initializer::get_auth (),
    system_catalog_initializer::get_trigger (),
    system_catalog_initializer::get_partition (),
    system_catalog_initializer::get_data_type (),
    system_catalog_initializer::get_stored_procedure (),
    system_catalog_initializer::get_stored_procedure_args (),
    system_catalog_initializer::get_stored_procedure_code (),
    system_catalog_initializer::get_serial (),
    system_catalog_initializer::get_ha_apply_info (),
    system_catalog_initializer::get_collation (),
    system_catalog_initializer::get_charset (),
    system_catalog_initializer::get_dual (),
    system_catalog_initializer::get_synonym (),
    system_catalog_initializer::get_server (),
    system_catalog_initializer::get_histogram (),
    system_catalog_initializer::get_global_tran (),
    system_catalog_initializer::get_ha_apply_stat (),
    system_catalog_initializer::get_ha_apply_worker_stat (),
    system_catalog_initializer::get_ha_applied_tx_marker (),
    system_catalog_initializer::get_sensitivity_label (),
    system_catalog_initializer::get_sensitivity_label_grade (),
    system_catalog_initializer::get_sensitivity_label_info_type (),
    system_catalog_initializer::get_sensitivity_label_source (),
    system_catalog_initializer::get_package (),
    system_catalog_initializer::get_package_code (),
    system_catalog_initializer::get_package_var (),
    system_catalog_initializer::get_package_exception (),
    system_catalog_initializer::get_package_cursor (),
    system_catalog_initializer::get_package_record_type ()
  };
}

static std::vector<cubschema::system_metadata_definition>
catcls_get_vclass_definitions (void)
{
  using namespace cubschema;

  return
  {
    system_catalog_initializer::get_view_class (),
    system_catalog_initializer::get_view_direct_super_class (),
    system_catalog_initializer::get_view_vclass (),
    system_catalog_initializer::get_view_attribute (),
    system_catalog_initializer::get_view_attr_setdomain_elm (),
    system_catalog_initializer::get_view_method (),
    system_catalog_initializer::get_view_meth_arg (),
    system_catalog_initializer::get_view_meth_arg_setdomain_elm (),
    system_catalog_initializer::get_view_meth_file (),
    system_catalog_initializer::get_view_index (),
    system_catalog_initializer::get_view_index_key (),
    system_catalog_initializer::get_view_auth (),
    system_catalog_initializer::get_view_trigger (),
    system_catalog_initializer::get_view_partition (),
    system_catalog_initializer::get_view_stored_procedure (),
    system_catalog_initializer::get_view_stored_procedure_args (),
    system_catalog_initializer::get_view_serial (),
    system_catalog_initializer::get_view_ha_apply_info (),
    system_catalog_initializer::get_view_collation (),
    system_catalog_initializer::get_view_user (),
    system_catalog_initializer::get_view_authorization (),
    system_catalog_initializer::get_view_charset (),
    system_catalog_initializer::get_view_server (),
    system_catalog_initializer::get_view_synonym (),
    system_catalog_initializer::get_view_db_histogram (),
    system_catalog_initializer::get_view_sensitivity_label (),
    system_catalog_initializer::get_view_sensitivity_label_grade (),
    system_catalog_initializer::get_view_sensitivity_label_info_type (),
    system_catalog_initializer::get_view_sensitivity_label_source (),
    system_catalog_initializer::get_view_package (),
    system_catalog_initializer::get_view_package_code ()
  };
}

int
catcls_install (void)
{
  const std::vector<cubschema::system_metadata_definition> class_defs = catcls_get_class_definitions ();
  const std::vector<cubschema::system_metadata_definition> vclass_defs = catcls_get_vclass_definitions ();
  int error_code = NO_ERROR;
  int save;

  namespace metadata_builder = cubschema::system_metadata_builder;

  AU_SAVE_AND_DISABLE (save);
  error_code = metadata_builder::install_classes (class_defs);
  if (error_code == NO_ERROR)
    {
      error_code = metadata_builder::install_vclasses (vclass_defs);
    }
  AU_RESTORE (save);

  return error_code;
}

/*
 * sm_check_vclass_names () - collect the objects whose name, after name_prefix, is a system vclass name
 *   return: error code
 *   query(in): a query that returns the name, owner name and kind of each object
 *   name_prefix(in): the owner prefix the returned names lack
 *   conflicts(out): the kind, owner and name appended for each name that is a system vclass name
 */
int
sm_check_vclass_names (const char *query, const char *name_prefix, std::vector<sm_vclass_name_conflict> &conflicts)
{
  DB_QUERY_RESULT *query_result = NULL;
  DB_QUERY_ERROR query_error;
  DB_VALUE values[3];
  int cursor;
  int error_code = NO_ERROR;
  int save;

  AU_SAVE_AND_DISABLE (save);
  error_code = db_compile_and_execute_local (query, &query_result, &query_error);
  if (error_code >= 0)
    {
      error_code = NO_ERROR;
      for (cursor = db_query_first_tuple (query_result); cursor == DB_CURSOR_SUCCESS;
	   cursor = db_query_next_tuple (query_result))
	{
	  if (db_query_get_tuple_valuelist (query_result, 3, values) != NO_ERROR)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      break;
	    }
	  const std::string name = db_get_string (&values[0]);
	  if (sm_is_system_vclass (std::string (name_prefix) + name))
	    {
	      conflicts.push_back ({db_get_string (&values[2]), db_get_string (&values[1]), name});
	    }
	  db_value_clear (&values[0]);
	  db_value_clear (&values[1]);
	  db_value_clear (&values[2]);
	}
      if (cursor == DB_CURSOR_ERROR)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	}
      db_query_end (query_result);
    }
  AU_RESTORE (save);

  return error_code;
}

int
catcls_check_vclass_names (std::vector<sm_vclass_name_conflict> &conflicts)
{
  /* a catalog vclass name is resolved without an owner, so a class or synonym of any owner takes it */
  const char *query = "SELECT [class_name], [owner].[name], CASE [class_type] WHEN 0 THEN 'table' ELSE 'view' END "
		      "FROM [" CT_CLASS_NAME "] WHERE [class_name] LIKE 'db_%' AND [is_system_class] = 0 UNION ALL "
		      "SELECT [name], [owner].[name], 'synonym' FROM [" CT_SYNONYM_NAME "] WHERE [name] LIKE 'db_%'";

  return sm_check_vclass_names (query, "", conflicts);
}

int
catcls_rebuild_vclasses (void)
{
  const std::vector<cubschema::system_metadata_definition> vclass_defs = catcls_get_vclass_definitions ();
  int error_code = NO_ERROR;
  /* the catalog vclasses are in no user schema, so their names carry no owner prefix */
  const std::string owner_prefix = "";
  int save;

  namespace metadata_builder = cubschema::system_metadata_builder;

  AU_SAVE_AND_DISABLE (save);
  error_code = metadata_builder::rebuild_vclasses (vclass_defs, owner_prefix);
  AU_RESTORE (save);

  return error_code;
}

namespace cubschema
{
  /* ========================================================================== */
  /* DEFINITION (AUTHORIZATION CLASS) */
  /* ========================================================================== */

  /*
   * The authorization classes are defined by au_install () before any user exists, so their definitions carry
   * no authorization: once the users are created, au_install () changes their owner to DBA, grants SELECT and
   * EXECUTE on db_root to PUBLIC, and grants SELECT on db_root, _db_user and _db_authorization to
   * INFORMATION_SCHEMA. _db_password gets no grant.
   */

  system_metadata_definition
  system_catalog_initializer::get_root ()
  {
    /*
     * Authorization root, might not need this if we restrict the generation of
     * user and group objects but could be useful in other ways.
     */
    return system_metadata_definition (
		   // name
		   AU_ROOT_CLASS_NAME,
		   // columns
    {
      {"charset", "integer"},
      {"lang", "string"},
      {"timezone_checksum", "string"},
      // class methods (only find_user declares its argument domain)
      {attribute_kind::CLASS_METHOD, "add_user", "au_add_user_method"},
      {attribute_kind::CLASS_METHOD, "drop_user", "au_drop_user_method"},
      {attribute_kind::CLASS_METHOD, "find_user", "au_find_user_method", {"string"}},
      {attribute_kind::CLASS_METHOD, "print_authorizations", "au_describe_root_method"},
      {attribute_kind::CLASS_METHOD, "info", "au_info_method"},
      {attribute_kind::CLASS_METHOD, "change_owner", "au_change_owner_method"},
      {attribute_kind::CLASS_METHOD, "change_trigger_owner", "au_change_trigger_owner_method"},
      {attribute_kind::CLASS_METHOD, "get_owner", "au_get_owner_method"},
      {attribute_kind::CLASS_METHOD, "change_sp_owner", "au_change_sp_owner_method"}
    },
// constraints
    {},
// authorization (applied by au_install ())
    {nullptr, {}},
// initializer (au_install () creates the single root object)
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_user ()
  {
    return system_metadata_definition (
		   // name
		   AU_USER_CLASS_NAME,
		   // columns
    {
      /* If the attribute configuration is changed, the CATCLS_USER_ATTR_IDX_NAME also be changed.
       *   - CATCLS_USER_ATTR_IDX_NAME is defined in the cubload::server_class_installer::locate_class () function.
       */
      {"name", format_varchar (DB_MAX_USER_LENGTH)},
      {"id", "integer"},
      {"password", AU_PASSWORD_CLASS_NAME},
      {"direct_groups", "set of (_db_user)"},
      {"groups", "set of (_db_user)"},
      {"authorization", AU_AUTH_CLASS_NAME},
      {AU_USER_ATTR_IS_LOGINABLE, "integer"},
      {AU_USER_ATTR_IS_SYSTEM_CREATED, "integer"},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // methods (no argument domains are declared)
      {attribute_kind::METHOD, "set_password", "au_set_password_method"},
      {attribute_kind::METHOD, "set_password_encoded", "au_set_password_encoded_method"},
      {attribute_kind::METHOD, "set_password_encoded_sha1", "au_set_password_encoded_sha1_method"},
      {attribute_kind::METHOD, "add_member", "au_add_member_method"},
      {attribute_kind::METHOD, "drop_member", "au_drop_member_method"},
      {attribute_kind::METHOD, "print_authorizations", "au_describe_user_method"},
      // class methods
      {attribute_kind::CLASS_METHOD, "add_user", "au_add_user_method"},
      {attribute_kind::CLASS_METHOD, "drop_user", "au_drop_user_method"},
      {attribute_kind::CLASS_METHOD, "find_user", "au_find_user_method", {"string"}},
      {attribute_kind::CLASS_METHOD, "login", "au_login_method"}
    },
// constraints
    {
      {DB_CONSTRAINT_UNIQUE, "", {"name", nullptr}}
    },
// authorization (applied by au_install ())
    {nullptr, {}},
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_password ()
  {
    return system_metadata_definition (
		   // name
		   AU_PASSWORD_CLASS_NAME,
		   // columns
    {
      {"password", "string"},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      /* not yet implemented */
      {"expire_time", "datetime"}
    },
// constraints
    {},
// authorization (applied by au_install ())
    {nullptr, {}},
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_authorization ()
  {
    /*
     * Authorization object, the grant set could go directly in the user object
     * but it might be better to keep it separate in order to use the special
     * read-once lock for the authorization object only.
     */
    return system_metadata_definition (
		   // name
		   AU_AUTH_CLASS_NAME,
		   // columns
    {
      {"owner", AU_USER_CLASS_NAME},
      {"grants", "sequence"},
      // class methods
      {
	attribute_kind::CLASS_METHOD, "check_authorization", "au_check_authorization_method",
	{"integer", format_varchar (255), "integer"}
      }
    },
// constraints
    {},
// authorization (applied by au_install ())
    {nullptr, {}},
// initializer
    nullptr
	   );
  }

  /* ========================================================================== */
  /* DEFINITION (CLASS) */
  /* ========================================================================== */

  system_metadata_definition
  system_catalog_initializer::get_class ()
  {
    return system_metadata_definition (
		   // name
		   CT_CLASS_NAME,
		   // columns
    {
      {"class_of", "object"},
      {"unique_name", format_varchar (255)},
      {"class_name", format_varchar (255)},
      {"class_type", "integer"},
      {"is_system_class", "integer"},
      {"owner", AU_USER_CLASS_NAME},
      {"inst_attr_count", "integer"},
      {"class_attr_count", "integer"},
      {"shared_attr_count", "integer"},
      {"inst_meth_count", "integer"},
      {"class_meth_count", "integer"},
      {"collation_id", "integer"},
      {"tde_algorithm", "integer"},
      {"flags", "integer"},
      {"sub_classes", format_sequence (CT_CLASS_NAME)},
      {"super_classes", format_sequence (CT_CLASS_NAME)},
      {"inst_attrs", format_sequence (CT_ATTRIBUTE_NAME)},
      {"class_attrs", format_sequence (CT_ATTRIBUTE_NAME)},
      {"shared_attrs", format_sequence (CT_ATTRIBUTE_NAME)},
      {"inst_meths", format_sequence (CT_METHOD_NAME)},
      {"class_meths", format_sequence (CT_METHOD_NAME)},
      {"meth_files", format_sequence (CT_METHFILE_NAME)},
      {"query_specs", format_sequence (CT_QUERYSPEC_NAME)},
      {"indexes", format_sequence (CT_INDEX_NAME)},
      {"comment", format_varchar (2048)},
      {"partition", format_sequence (CT_PARTITION_NAME)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"}
    },
// constraints
    {
      /*
      *  Define the index name so that it always has the same name as the macro variable (CATCLS_INDEX_NAME)
      *  in src/storage/catalog_class.c.
      *
      *  _db_class must not have a primary key or a unique index. In the btree_key_insert_new_key function
      *  in src/storage/btree.c, it becomes assert (false) in the code below.
      *
      *    CREATE TABLE t1 (c1 INT);
      *    RENAME CLASS t1 AS t2;
      *
      *    assert ((btree_is_online_index_loading (insert_helper->purpose)) || !BTREE_IS_UNIQUE (btid_int->unique_pk)
      *            || log_is_in_crash_recovery () || btree_check_locking_for_insert_unique (thread_p, insert_helper));
      *
      *  All others should be false, and !BTREE_IS_UNIQUE (btid_int->unique_pk) should be true. However,
      *  if there is a primary key or a unique index, !BTREE_IS_UNIQUE (btid_int->unique_pk) also becomes false,
      *  and all are false. In the btree_key_insert_new_key function, analysis should be added to the operation
      *  of the primary key and unique index.
      *
      *  Currently, it is solved by creating only general indexes, not primary keys or unique indexes.
      */
      {DB_CONSTRAINT_INDEX, "i__db_class_unique_name", {"unique_name", nullptr}},
      {DB_CONSTRAINT_INDEX, "", {"class_name", "owner", nullptr}},
      {DB_CONSTRAINT_INDEX, "", {"class_of", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_attribute ()
  {
    return system_metadata_definition (
		   // name
		   CT_ATTRIBUTE_NAME,
		   // columns
    {
      {"class_of", CT_CLASS_NAME},
      {"attr_id", "integer"},
      {"attr_name", format_varchar (255)},
      {"attr_type", "integer"},
      {"from_class_of", CT_CLASS_NAME},
      {"from_attr_name", format_varchar (255)},
      {"def_order", "integer"},
      {"data_type", "integer"},
      {"default_value", format_varchar (DB_MAX_DEFAULT_EXPR_LENGTH)},
      {"domains", format_sequence (CT_DOMAIN_NAME)},
      {"is_nullable", "integer"},
      {"flags", "integer"},
      {"comment", format_varchar (2048)}
    },
// constraints
    {
      {DB_CONSTRAINT_INDEX, "", {"class_of", "attr_name", "attr_type", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_domain ()
  {
    return system_metadata_definition (
		   // name
		   CT_DOMAIN_NAME,
		   // columns
    {
      {"object_of", "object"},
      {"data_type", "integer"},
      {"prec", "integer"},
      {"scale", "integer"},
      {"class_of", CT_CLASS_NAME},
      {"code_set", "integer"},
      {"collation_id", "integer"},
      {"enumeration", format_sequence ("character varying")},
      {"set_domains", format_sequence (CT_DOMAIN_NAME)},
      {"json_schema", "string"},
    },
// constraints
    {
      {DB_CONSTRAINT_INDEX, "", {"object_of", nullptr}},
      {DB_CONSTRAINT_INDEX, "", {"data_type", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_method ()
  {
    return system_metadata_definition (
		   // name
		   CT_METHOD_NAME,
		   // columns
    {
      {"class_of", CT_CLASS_NAME},
      {"meth_name", format_varchar (255)},
      {"meth_type", "integer"},
      {"from_class_of", CT_CLASS_NAME},
      {"from_meth_name", format_varchar (255)},
      {"signatures", format_sequence (CT_METHSIG_NAME)}
    },
// constraints
    {
      {DB_CONSTRAINT_INDEX, "", {"class_of", "meth_name", nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_meth_sig ()
  {
    return system_metadata_definition (
		   // name
		   CT_METHSIG_NAME,
		   // columns
    {
      {"meth_of", CT_METHOD_NAME},
      {"func_name", format_varchar (255)},
      {"arg_count", "integer"},
      {"return_value", format_sequence (CT_METHARG_NAME)},
      {"arguments", format_sequence (CT_METHARG_NAME)}
    },
// constraints
    {
      {DB_CONSTRAINT_INDEX, "", {"meth_of", nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_meth_arg ()
  {
    return system_metadata_definition (
		   // name
		   CT_METHARG_NAME,
		   // columns
    {
      {"meth_sig_of", CT_METHSIG_NAME},
      {"data_type", "integer"},
      {"index_of", "integer"},
      {"domains", format_sequence (CT_DOMAIN_NAME)}
    },
// constraints
    {
      {DB_CONSTRAINT_INDEX, "", {"meth_sig_of", nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_meth_file ()
  {
    return system_metadata_definition (
		   // name
		   CT_METHFILE_NAME,
		   // columns
    {
      {"class_of", CT_CLASS_NAME},
      {"from_class_of", CT_CLASS_NAME},
      {"path_name", format_varchar (255)}
    },
// constraints
    {
      {DB_CONSTRAINT_INDEX, "", {"class_of", nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_query_spec ()
  {
    return system_metadata_definition (
		   // name
		   CT_QUERYSPEC_NAME,
		   // columns
    {
      {"class_of", CT_CLASS_NAME},
      {"spec", format_varchar (1073741823)},
      {"invalidated_time", "datetime"}
    },
// constraints
    {
      {DB_CONSTRAINT_INDEX, "", {"class_of", nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_index ()
  {
    return system_metadata_definition (
		   // name
		   CT_INDEX_NAME,
		   // columns
    {
      {"class_of", CT_CLASS_NAME},
      {"index_name", format_varchar (255)},
      {"is_unique", "integer"},
      {"key_count", "integer"},
      {"key_attrs", format_sequence (CT_INDEXKEY_NAME)},
      {"is_reverse", "integer"},
      {"is_primary_key", "integer"},
      {"is_foreign_key", "integer"},
      {"filter_expression", format_varchar (1073741823)},
      {"have_function", "integer"},
      {"status", "integer"},
      {"referential_class", "object"},
      {"delete_rule", "integer"},
      {"update_rule", "integer"},
      {"referential_match_option", "integer"},
      {"index_type", "integer"},
      {"options", "integer"},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
    },
// constraints
    {
      {DB_CONSTRAINT_INDEX, "", {"class_of", nullptr}},
      {DB_CONSTRAINT_INDEX, "", {"index_name", nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_index_key ()
  {
    return system_metadata_definition (
		   // name
		   CT_INDEXKEY_NAME,
		   // columns
    {
      {"index_of", CT_INDEX_NAME},
      {"key_attr_name", format_varchar (255)},
      {"key_order", "integer"},
      {"asc_desc", "integer"},
      {"key_prefix_length", "integer", make_int_value_fn (-1)},
      {"func", format_varchar (1023)}
    },
// constraints
    {
      {DB_CONSTRAINT_INDEX, "", {"index_of", nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_auth ()
  {
    return system_metadata_definition (
		   // name
		   CT_CLASSAUTH_NAME,
		   // columns
    {
      {"grantor", AU_USER_CLASS_NAME},
      {"grantee", AU_USER_CLASS_NAME},
      {"object_type", "integer"},
      {"object_of", "object"},
      {"auth_type", format_varchar (7)},
      {"is_grantable", "integer"},
      {"created_time", "datetime"},
      {"updated_time", "datetime"}
    },
// constraints
    {
      {DB_CONSTRAINT_INDEX, "", {"grantee", nullptr}},
      {DB_CONSTRAINT_INDEX, "", {"object_of", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_trigger ()
  {
    return system_metadata_definition (
		   // name
		   CT_TRIGGER_NAME,
		   // columns
    {
      {TR_ATT_UNIQUE_NAME, "string"},
      {TR_ATT_OWNER, AU_USER_CLASS_NAME},
      {TR_ATT_NAME, "string"},
      {TR_ATT_STATUS, "integer", make_int_value_fn (TR_STATUS_ACTIVE)},
      {TR_ATT_PRIORITY, "double", make_double_value_fn (TR_LOWEST_PRIORITY)},
      {TR_ATT_EVENT, "integer", make_int_value_fn (TR_EVENT_NULL)},
      {TR_ATT_CLASS, "object"},
      {TR_ATT_ATTRIBUTE, "string"},
      {TR_ATT_CLASS_ATTRIBUTE, "integer", make_int_value_fn (0)},
      {TR_ATT_CONDITION_TYPE, "integer"},
      {TR_ATT_CONDITION, "string"},
      {TR_ATT_CONDITION_TIME, "integer"},
      {TR_ATT_ACTION_TYPE, "integer"},
      {TR_ATT_ACTION, "string"},
      {TR_ATT_ACTION_TIME, "integer"},
      {TR_ATT_COMMENT, format_varchar (1024)},
      {TR_ATT_CREATED_TIME, "datetime"},
      {TR_ATT_UPDATED_TIME, "datetime"},
      {TR_ATT_ACTION_BLOCK_SP, format_varchar (255)},
      {TR_ATT_ACTION_BLOCK, "string"}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {TR_ATT_UNIQUE_NAME, nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_partition ()
  {
    return system_metadata_definition (
		   // name
		   CT_PARTITION_NAME,
		   // columns
    {
      {"class_of", CT_CLASS_NAME},
      {"pname", format_varchar (255)},
      {"ptype", "integer"},
      {"pexpr", format_varchar (2048)},
      {"pvalues", format_sequence ("")},
      {"class_partition_type", "integer"},
      {"comment", format_varchar (1024)},
    },
// constraints
    {
      {DB_CONSTRAINT_INDEX, "", {"class_of", "pname", nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_data_type ()
  {
    return system_metadata_definition (
		   // name
		   CT_DATATYPE_NAME,
		   // columns
    {
      {"type_id", "integer"},
      {"type_name", format_varchar (16)}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {"type_id", "type_name", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    catcls_add_data_type
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_stored_procedure ()
  {
    return system_metadata_definition (
		   // name
		   CT_STORED_PROC_NAME,
		   // columns
    {
      {SP_ATTR_UNIQUE_NAME, format_varchar (SP_ATTR_UNIQUE_NAME_LEN)},
      {SP_ATTR_SP_NAME, format_varchar (SP_ATTR_SP_NAME_LEN)},
      {SP_ATTR_SP_TYPE, "integer"},
      {SP_ATTR_RETURN_TYPE, "integer"},
      {SP_ATTR_ARG_COUNT, "integer"},
      {SP_ATTR_ARGS, format_sequence (CT_STORED_PROC_ARGS_NAME)},
      {SP_ATTR_LANG, "integer"},
      {SP_ATTR_PKG_OF, CT_PACKAGE_NAME},
      {SP_ATTR_IS_SYSTEM_GENERATED, "integer"},
      {SP_ATTR_DIRECTIVE, "integer"},
      {SP_ATTR_TARGET_CLASS, format_varchar (SP_ATTR_TARGET_CLASS_LEN)},
      {SP_ATTR_TARGET_METHOD, format_varchar (SP_ATTR_TARGET_METHOD_LEN)},
      {SP_ATTR_CODE, CT_STORED_PROC_CODE_NAME},
      {SP_ATTR_OWNER, AU_USER_CLASS_NAME},
      {SP_ATTR_SQL_DATA_ACCESS, "integer"},
      {SP_ATTR_COMMENT, format_varchar (SP_ATTR_COMMENT_LEN)},
      {SP_ATTR_CREATED_TIME, "datetime"},
      {SP_ATTR_UPDATED_TIME, "datetime"},
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "pk_db_stored_procedure_unique_name", {SP_ATTR_UNIQUE_NAME, nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_stored_procedure_args ()
  {
    return system_metadata_definition (
		   // name
		   CT_STORED_PROC_ARGS_NAME,
		   // columns
    {
      {SP_ARG_ATTR_SP_OF, CT_STORED_PROC_NAME},
      {SP_ARG_ATTR_INDEX_OF, "integer"},
      {SP_ARG_ATTR_IS_SYSTEM_GENERATED, "integer"},
      {SP_ARG_ATTR_ARG_NAME, format_varchar (255)},
      {SP_ARG_ATTR_DATA_TYPE, "integer"},
      {SP_ARG_ATTR_MODE, "integer"},
      {SP_ARG_ATTR_DEFAULT_VALUE, format_varchar (DB_MAX_DEFAULT_EXPR_LENGTH)},
      {SP_ARG_ATTR_IS_OPTIONAL, "integer"}, // default_value is used only when is_optional is 1
      {SP_ARG_ATTR_COMMENT, format_varchar (1024)},
      // Compact DEFAULT Tree in Base64, of a DEFAULT evaluated at each call
      {SP_ARG_ATTR_DEFAULT_EXPR, format_varchar (1073741823)},
    },
// constraints
    {
      {DB_CONSTRAINT_INDEX, "", {SP_ARG_ATTR_SP_OF, nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_stored_procedure_code ()
  {
    return system_metadata_definition (
		   // name
		   CT_STORED_PROC_CODE_NAME,
		   // columns
    {
      {SP_CODE_ATTR_NAME, format_varchar (PLCSQL_TARGET_CLASS_LEN)}, // generated Java class name (= _db_stored_procedure.target_class)
      {SP_CODE_ATTR_COMPILE_ID, format_varchar (PLCSQL_COMPILE_ID_LEN)},
      {SP_CODE_ATTR_SP_OF, CT_STORED_PROC_NAME},
      {SP_CODE_ATTR_CREATED_TIME, format_varchar (16)},
      {SP_CODE_ATTR_OWNER, AU_USER_CLASS_NAME},
      {SP_CODE_ATTR_IS_STATIC, "integer"},
      {SP_CODE_ATTR_IS_SYSTEM_GENERATED, "integer"},
      {SP_CODE_ATTR_STYPE, "integer"},
      {SP_CODE_ATTR_SCODE, format_varchar (1073741823)},
      {SP_CODE_ATTR_OTYPE, "integer"},
      {SP_CODE_ATTR_OCODE, format_varchar (1073741823)}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {SP_CODE_ATTR_NAME, nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_serial ()
  {
    return system_metadata_definition (
		   // name
		   CT_SERIAL_NAME,
		   // columns
    {
      {"unique_name", "string"},
      {"name", "string"},
      {"owner", AU_USER_CLASS_NAME},
      {"current_val", format_numeric (DB_MAX_FIXED_NUMERIC_PRECISION, 0), make_numeric_value_fn ("1")},
      {"increment_val", format_numeric (DB_MAX_FIXED_NUMERIC_PRECISION, 0), make_numeric_value_fn ("1")},
      {"max_val", format_numeric (DB_MAX_FIXED_NUMERIC_PRECISION, 0)},
      {"min_val", format_numeric (DB_MAX_FIXED_NUMERIC_PRECISION, 0)},
      {"start_val", format_numeric (DB_MAX_FIXED_NUMERIC_PRECISION, 0), make_numeric_value_fn ("1")},
      {"cyclic", "integer", make_int_value_fn (0)},
      {"started", "integer", make_int_value_fn (0)},
      {"class_name", "string"},
      {"attr_name", "string"},
      {attribute_kind::CLASS_METHOD, "change_serial_owner", "au_change_serial_owner_method"},
      {"cached_num", "integer",	make_int_value_fn (0)},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "pk_db_serial_unique_name", {"unique_name", nullptr}},
      {DB_CONSTRAINT_UNIQUE, "", {"name", "owner", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"current_val", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"increment_val", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"max_val", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"min_val", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_ha_apply_info ()
  {
    return system_metadata_definition (
		   // name
		   CT_HA_APPLY_INFO_NAME,
		   // columns
    {
      {attribute_kind::CLASS_ATTRIBUTE, "last_stream_id", "bigint", make_int_value_fn (0)},
      {"stream_id", "bigint"},
      {"db_name", format_varchar (255)},
      {"db_creation_time", "datetime"},
      {"copied_log_path", format_varchar (4096)},
      {"committed_lsa_pageid", "bigint"},
      {"committed_lsa_offset", "integer"},
      {"committed_rep_pageid", "bigint"},
      {"committed_rep_offset", "integer"},
      {"append_lsa_pageid", "bigint"},
      {"append_lsa_offset", "integer"},
      {"eof_lsa_pageid", "bigint"},
      {"eof_lsa_offset", "integer"},
      {"final_lsa_pageid", "bigint"},
      {"final_lsa_offset", "integer"},
      {"required_lsa_pageid", "bigint"},
      {"required_lsa_offset", "integer"},
      {"log_record_time", "datetime"},
      {"log_commit_time", "datetime"},
      {"last_access_time", "datetime"},
      {"status", "integer"},
      {"insert_counter", "bigint"},
      {"update_counter", "bigint"},
      {"delete_counter", "bigint"},
      {"schema_counter", "bigint"},
      {"commit_counter", "bigint"},
      {"fail_counter", "bigint"},
      {"start_time", "datetime"}
    },
// constraints
    {
      {DB_CONSTRAINT_UNIQUE, "", {"stream_id", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"stream_id", nullptr}},
      {DB_CONSTRAINT_UNIQUE, "", {"db_name", "copied_log_path", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"db_name", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"copied_log_path", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"committed_lsa_pageid", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"committed_lsa_offset", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"required_lsa_pageid", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"required_lsa_offset", nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_collation ()
  {
    return system_metadata_definition (
		   // name
		   CT_COLLATION_NAME,
		   // columns
    {
      {CT_DBCOLL_COLL_ID_COLUMN, "integer"},
      {CT_DBCOLL_COLL_NAME_COLUMN, format_varchar (32)},
      {CT_DBCOLL_CHARSET_ID_COLUMN, "integer"},
      {CT_DBCOLL_BUILT_IN_COLUMN, "integer"},
      {CT_DBCOLL_EXPANSIONS_COLUMN, "integer"},
      {CT_DBCOLL_CONTRACTIONS_COLUMN, "integer"},
      {CT_DBCOLL_UCA_STRENGTH, "integer"},
      {CT_DBCOLL_CHECKSUM_COLUMN, format_varchar (32)}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {CT_DBCOLL_COLL_ID_COLUMN, nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    catcls_add_collations
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_charset ()
  {
    return system_metadata_definition (
		   // name
		   CT_CHARSET_NAME,
		   // columns
    {
      {CT_DBCHARSET_CHARSET_ID, "integer"},
      {CT_DBCHARSET_CHARSET_NAME, format_varchar (32)},
      {CT_DBCHARSET_DEFAULT_COLLATION, "integer"},
      {CT_DBCHARSET_CHAR_SIZE, "integer"}
    },
// constraints
    {},
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    catcls_add_charsets
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_dual ()
  {
    return system_metadata_definition (
		   // name
		   CT_DUAL_NAME,
		   // columns
    {
      {CT_DUAL_DUMMY, format_varchar (1)}
    },
// constraints
    {},
// authorization
    make_authorization (Au_dba_user, {Au_public_user, Au_information_schema_user}, AU_SELECT),
// initializer
    catcls_add_dual
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_synonym ()
  {
    return system_metadata_definition (
		   // name
		   CT_SYNONYM_NAME,
		   // columns
    {
      {"unique_name", format_varchar (255)},
      {"name", format_varchar (255)},
      {"owner", AU_USER_CLASS_NAME},
      {"is_public", "integer", make_int_value_fn (0)},
      {"target_unique_name", format_varchar (255)},
      {"target_name", format_varchar (255)},
      {"target_owner", AU_USER_CLASS_NAME},
      {"comment", format_varchar (2048)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {"unique_name", nullptr}},
      {DB_CONSTRAINT_INDEX, "", {"name", "owner", "is_public", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"name", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"owner", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"is_public", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"target_unique_name", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"target_name", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"target_owner", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_server ()
  {
    return system_metadata_definition (
		   // name
		   CT_SERVER_NAME,
		   // columns
    {
      {"link_name", format_varchar (255)},
      {"host", format_varchar (255)},
      {"port", "integer"},
      {"db_name", format_varchar (255)},
      /* dblink remote user_name; kept 255 for external DBMS compatibility */
      {"user_name", format_varchar (255)},
      {"password", "string"},
      {"properties", format_varchar (2048)},
      {"owner", AU_USER_CLASS_NAME},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      {"invalidated_time", "datetime"}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {"link_name", "owner", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );


  }

  system_metadata_definition
  system_catalog_initializer::get_histogram ()
  {
    return system_metadata_definition (
		   // name
		   CT_HISTOGRAM_NAME,
		   // columns
    {
      {"class_of", "object"},
      {"key_attr", format_varchar (255)},
      {"with_fullscan","integer"},
      {"null_frequency", "double"},
      {"histogram_values", format_varbit (1073741823) }
    },
// constraints
    {
      {DB_CONSTRAINT_UNIQUE, "", {"class_of", "key_attr", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user),
// initializer
    nullptr
	   );

  }

  system_metadata_definition
  system_catalog_initializer::get_global_tran ()
  {
    return system_metadata_definition (
		   // name
		   CT_GLOBAL_TRAN_NAME,
		   // columns
    {
      {"gtrid", "integer"},
      {"bqual", "integer"},
      {"conn_url", format_varchar (512)},
      {"user_name", format_varchar (32)},
      {"password", format_varchar (256)},
      {"state", format_varchar (1)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"}
    },
// constraints
    {},
// authorization
    make_authorization (Au_dba_user),
// initializer
    nullptr
	   );
  }

  /* parallel apply statistics of each applylogdb on this node, one row per applier; see log_applier.c */
  system_metadata_definition
  system_catalog_initializer::get_ha_apply_stat ()
  {
    return system_metadata_definition (
		   // name
		   CT_HA_APPLY_STAT_NAME,
		   // columns
    {
      {"db_name", format_varchar (255)},
      {"copied_log_path", format_varchar (4096)},
      {"start_time", "datetime"},
      {"last_update_time", "datetime"},
      {"worker_count", "integer"},
      {"apply_state", format_varchar (32)},
      {"done_hold_since", "datetime"},
      {"commit_read_count", "bigint"},
      {"dispatch_direct_count", "bigint"},
      {"dispatch_parked_count", "bigint"},
      {"inflight_count", "integer"},
      {"pending_count", "integer"},
      {"task_count", "bigint"},
      {"dependency_wait_count", "bigint"},
      {"dependency_wait_usec", "bigint"},
      {"worker_wait_count", "bigint"},
      {"worker_wait_usec", "bigint"},
      {"queue_wait_usec", "bigint"},
      {"result_collect_wait_usec", "bigint"},
      {"total_task_usec", "bigint"},
      {"total_worker_busy_usec", "bigint"},
      {"out_of_order_completion_count", "bigint"},
      {"running_worker_count", "integer"},
      {"max_running_worker_count", "integer"},
      {"max_task_queue_count", "integer"},
      {"max_pending_count", "integer"},
      {"observation_usec", "bigint"},
      {"concurrency_usec", format_varchar (1024)}
    },
// constraints
    {
      {DB_CONSTRAINT_UNIQUE, "", {"db_name", "copied_log_path", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"db_name", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"copied_log_path", nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  /* per-worker statistics of each applylogdb on this node, one row per running worker; see log_applier.c */
  system_metadata_definition
  system_catalog_initializer::get_ha_apply_worker_stat ()
  {
    return system_metadata_definition (
		   // name
		   CT_HA_APPLY_WORKER_STAT_NAME,
		   // columns
    {
      {"db_name", format_varchar (255)},
      {"copied_log_path", format_varchar (4096)},
      {"worker_idx", "integer"},
      {"start_time", "datetime"},
      {"last_update_time", "datetime"},
      {"state", format_varchar (16)},
      {"applied_task_count", "bigint"},
      {"applied_row_count", "bigint"},
      {"busy_usec", "bigint"},
      {"queue_wait_usec", "bigint"},
      {"error_count", "bigint"},
      {"applying_commit_lsa_pageid", "bigint"},
      {"applying_commit_lsa_offset", "integer"},
      {"applying_master_commit_time", "datetime"},
      {"applying_since", "datetime"},
      {"last_applied_commit_lsa_pageid", "bigint"},
      {"last_applied_commit_lsa_offset", "integer"},
      {"last_applied_master_commit_time", "datetime"},
      {"last_applied_time", "datetime"},
      {"last_error_code", "integer"},
      {"last_error_time", "datetime"}
    },
// constraints
    {
      {DB_CONSTRAINT_UNIQUE, "", {"db_name", "copied_log_path", "worker_idx", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"db_name", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"copied_log_path", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"worker_idx", nullptr}},
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  /* commits an applylogdb on this node has applied above its stored position; a restart skips them. A row is keyed
   * by the largest commit LSA it covers and is a range marker (applied_lsas NULL, every commit up to the key, which
   * is the last task that applied a row) or a list marker (applied_lsas, the commits it lists: an entry is
   * "pageid:offset," for one commit or "pageid:offset-pageid:offset," for the apply units from the first to the
   * second). Written by the applier only; see LA_APPLIED_TX_MARKER_NAME in log_applier.c */
  system_metadata_definition
  system_catalog_initializer::get_ha_applied_tx_marker ()
  {
    return system_metadata_definition (
		   // name
		   CT_HA_APPLIED_TX_MARKER_NAME,
		   // columns
    {
      {"stream_id", "bigint"},
      {"commit_pageid", "bigint"},
      {"commit_offset", "integer"},
      {"applied_lsas", format_varchar (4096)}
    },
// constraints
    {
      /* a PRIMARY KEY: the applier writes a marker through the replication path, which takes only a PRIMARY KEY as
       * the replication key unless ha_enable_replication_option is set */
      {DB_CONSTRAINT_PRIMARY_KEY, "", {"stream_id", "commit_pageid", "commit_offset", nullptr}},
    },
// authorization
    make_authorization (Au_dba_user),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_sensitivity_label ()
  {
    return system_metadata_definition (
		   // name
		   CT_SENSITIVITY_LABEL_NAME,
		   // columns
    {
      {"attr_of", CT_ATTRIBUTE_NAME},
      {"grade", CT_SENSITIVITY_LABEL_GRADE_NAME},
      {"info_type", CT_SENSITIVITY_LABEL_INFO_TYPE_NAME},
      {"source", CT_SENSITIVITY_LABEL_SOURCE_NAME},
      {"labeled_by", format_varchar (DB_MAX_USER_LENGTH)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {"attr_of", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"grade", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_sensitivity_label_grade ()
  {
    return system_metadata_definition (
		   // name
		   CT_SENSITIVITY_LABEL_GRADE_NAME,
		   // columns
    {
      {"name", format_varchar (255)},
      {"grade_level", "integer"},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {"name", nullptr}},
      {DB_CONSTRAINT_UNIQUE, "", {"grade_level", nullptr}},
      {DB_CONSTRAINT_NOT_NULL, "", {"grade_level", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_sensitivity_label_info_type ()
  {
    return system_metadata_definition (
		   // name
		   CT_SENSITIVITY_LABEL_INFO_TYPE_NAME,
		   // columns
    {
      {"name", format_varchar (255)},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {"name", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_sensitivity_label_source ()
  {
    return system_metadata_definition (
		   // name
		   CT_SENSITIVITY_LABEL_SOURCE_NAME,
		   // columns
    {
      {"name", format_varchar (255)},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {"name", nullptr}}
    },
// authorization
    make_authorization (Au_dba_user, {Au_information_schema_user}, AU_SELECT),
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_package ()
  {
    return system_metadata_definition (
		   // name
		   CT_PACKAGE_NAME,
		   // columns
    {
      {PKG_ATTR_UNIQUE_NAME, format_varchar (255)},
      {PKG_ATTR_PKG_NAME, format_varchar (255)},
      {PKG_ATTR_FLAGS, "integer"}, // bit0: system pkg or not, bit1~: reserved
      {PKG_ATTR_OWNER, AU_USER_CLASS_NAME},
      {PKG_ATTR_CODE, CT_PACKAGE_CODE_NAME},
      {PKG_ATTR_PROCEDURE_COUNT, "integer"},
      {PKG_ATTR_PROCEDURES, format_sequence (CT_STORED_PROC_NAME)},
      {PKG_ATTR_VARIABLE_COUNT, "integer"},
      {PKG_ATTR_VARIABLES, format_sequence (CT_PACKAGE_VAR_NAME)},
      {PKG_ATTR_EXCEPTION_COUNT, "integer"},
      {PKG_ATTR_EXCEPTIONS, format_sequence (CT_PACKAGE_EXCEPTION_NAME)},
      {PKG_ATTR_CURSOR_COUNT, "integer"},
      {PKG_ATTR_CURSORS, format_sequence (CT_PACKAGE_CURSOR_NAME)},
      {PKG_ATTR_RECORD_TYPE_COUNT, "integer"},
      {PKG_ATTR_RECORD_TYPES, format_sequence (CT_PACKAGE_RECORD_TYPE_NAME)},
      {PKG_ATTR_COMMENT, format_varchar (1024)},
      {PKG_ATTR_CREATED_TIME, "datetime"},
      {PKG_ATTR_UPDATED_TIME, "datetime"}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {PKG_ATTR_UNIQUE_NAME, nullptr}}
    },
// authorization
    {
      // owner, grants
      Au_dba_user, {{Au_information_schema_user, AU_SELECT, false}}
    },
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_package_code ()
  {
    return system_metadata_definition (
		   // name
		   CT_PACKAGE_CODE_NAME,
		   // columns
    {
      // pkg_unique_name column is necessary even with the presence of pkg_of column because
      // package body can be defined before its package spec (CREATE PACKAGE BODY bofore CREATE PACKAGE).
      // Then, a _db_package_code record is created without a _db_package record, and pkg_of column cannot have a value.
      {PKG_CODE_ATTR_PKG_UNIQUE_NAME, format_varchar (PKG_CODE_ATTR_PKG_UNIQUE_NAME_LEN)},
      {PKG_CODE_ATTR_NAME, format_varchar (PLCSQL_TARGET_CLASS_LEN)}, // generated Java class name
      {PKG_CODE_ATTR_COMPILE_ID, format_varchar (PLCSQL_COMPILE_ID_LEN)},
      {PKG_CODE_ATTR_PKG_OF, CT_PACKAGE_NAME},
      {PKG_CODE_ATTR_OWNER, AU_USER_CLASS_NAME},
      {PKG_CODE_ATTR_STYPE, "integer"},
      {PKG_CODE_ATTR_SCODE_SPEC, "string"},
      {PKG_CODE_ATTR_SCODE_BODY, "string"},
      {PKG_CODE_ATTR_OTYPE, "integer"},
      {PKG_CODE_ATTR_OCODE, "string"}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {PKG_CODE_ATTR_PKG_UNIQUE_NAME, nullptr}},
      {DB_CONSTRAINT_UNIQUE, "u__db_package_code_name", {PKG_CODE_ATTR_NAME, nullptr}}
    },
// authorization
    {
      // owner, grants
      Au_dba_user, {}
    },
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_package_var ()
  {
    return system_metadata_definition (
		   // name
		   CT_PACKAGE_VAR_NAME,
		   // columns
    {
      {PKG_VAR_ATTR_PKG_OF, CT_PACKAGE_NAME},
      {PKG_VAR_ATTR_NAME, format_varchar (255)},
      {PKG_VAR_ATTR_DATA_TYPE, "integer"},
      {PKG_VAR_ATTR_PREC, "integer"},
      {PKG_VAR_ATTR_SCALE, "integer"},
      {PKG_VAR_ATTR_FLAGS, "integer"},     // bit0: constant or not, bit1: not null or nullable, bit2~: reserved
      {PKG_VAR_ATTR_COMMENT, format_varchar (1024)}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {PKG_VAR_ATTR_PKG_OF, PKG_VAR_ATTR_NAME, nullptr}}
    },
// authorization
    {
      // owner, grants
      Au_dba_user, {}
    },
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_package_exception ()
  {
    return system_metadata_definition (
		   // name
		   CT_PACKAGE_EXCEPTION_NAME,
		   // columns
    {
      {PKG_EXCEPTION_ATTR_PKG_OF, CT_PACKAGE_NAME},
      {PKG_EXCEPTION_ATTR_NAME, format_varchar (255)},
      {PKG_EXCEPTION_ATTR_COMMENT, format_varchar (1024)}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {PKG_EXCEPTION_ATTR_PKG_OF, PKG_EXCEPTION_ATTR_NAME, nullptr}}
    },
// authorization
    {
      // owner, grants
      Au_dba_user, {}
    },
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_package_cursor ()
  {
    return system_metadata_definition (
		   // name
		   CT_PACKAGE_CURSOR_NAME,
		   // columns
    {
      {PKG_CURSOR_ATTR_PKG_OF, CT_PACKAGE_NAME},
      {PKG_CURSOR_ATTR_NAME, format_varchar (255)},
      {PKG_CURSOR_ATTR_RECORD_TYPE, "string"},
      {PKG_CURSOR_ATTR_PARAMETERS, format_sequence ("string")}, // sequence of 'name:type' strings
      {PKG_CURSOR_ATTR_COMMENT, format_varchar (1024)}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {PKG_CURSOR_ATTR_PKG_OF, PKG_CURSOR_ATTR_NAME, nullptr}}
    },
// authorization
    {
      // owner, grants
      Au_dba_user, {}
    },
// initializer
    nullptr
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_package_record_type ()
  {
    return system_metadata_definition (
		   // name
		   CT_PACKAGE_RECORD_TYPE_NAME,
		   // columns
    {
      {PKG_RECORD_TYPE_ATTR_PKG_OF, CT_PACKAGE_NAME},
      {PKG_RECORD_TYPE_ATTR_NAME, format_varchar (255)},
      {PKG_RECORD_TYPE_ATTR_FIELDS, format_sequence ("string")}, // sequence of 'name:type:not-null-or-nullable:init-expr' strings
      {PKG_RECORD_TYPE_ATTR_COMMENT, format_varchar (1024)}
    },
// constraints
    {
      {DB_CONSTRAINT_PRIMARY_KEY, "", {PKG_RECORD_TYPE_ATTR_PKG_OF, PKG_RECORD_TYPE_ATTR_NAME, nullptr}}
    },
// authorization
    {
      // owner, grants
      Au_dba_user, {}
    },
// initializer
    nullptr
	   );
  }

  /* ========================================================================== */
  /* DEFINITION (VCLASS) */
  /* ========================================================================== */

  system_metadata_definition
  system_catalog_initializer::get_view_class ()
  {
    system_metadata_definition::attr_vec_type attributes =
    {
      {"class_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"class_type", format_varchar (6)},
      {"is_system_class", format_varchar (3)},
    };

    if (prm_get_bool_value (PRM_ID_HA_ENABLE_REPLICATION_OPTION))
      {
	attributes.emplace_back ("is_replication_class", format_varchar (3));
      }

    attributes.insert (attributes.end (),
    {
      {"tde_algorithm", format_varchar (32)},
      {"statistics_strategy", format_varchar (8)},
      {"partitioned", format_varchar (3)},
      {"is_reuse_oid_class", format_varchar (3)},
      {"collation", format_varchar (32)},
      {"comment", format_varchar (2048)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      {"checked_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_class_spec ()}
    });

    return system_metadata_definition (CTV_CLASS_NAME, attributes,
				       make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT));
  }

  system_metadata_definition
  system_catalog_initializer::get_view_direct_super_class ()
  {
    return system_metadata_definition (
		   // name
		   CTV_SUPER_CLASS_NAME,
		   // columns
    {
      {"class_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"super_class_name", format_varchar (255)},
      {"super_owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_direct_super_class_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_vclass ()
  {
    return system_metadata_definition (
		   // name
		   CTV_VCLASS_NAME,
		   // columns
    {
      {"vclass_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"vclass_def", format_varchar (1073741823)},
      {"comment", format_varchar (2048)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      {"invalidated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_vclass_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_attribute ()
  {
    return system_metadata_definition (
		   // name
		   CTV_ATTRIBUTE_NAME,
		   // columns
    {
      {"attr_name", format_varchar (255)},
      {"class_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"attr_type", format_varchar (8)},
      {"def_order", "integer"},
      {"from_class_name", format_varchar (255)},
      {"from_owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"from_attr_name", format_varchar (255)},
      {"data_type", format_varchar (9)},
      {"prec", "integer"},
      {"scale", "integer"},
      {"charset", format_varchar (32)},
      {"collation", format_varchar (32)},
      {"domain_class_name", format_varchar (255)},
      {"domain_owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"default_value", format_varchar (DB_MAX_DEFAULT_EXPR_LENGTH)},
      {"is_partition_key", format_varchar (3)},
      {"is_nullable", format_varchar (3)},
      {"is_invisible", format_varchar (3)},
      {"comment", format_varchar (1024)},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_attribute_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_attr_setdomain_elm ()
  {
    return system_metadata_definition (
		   // name
		   CTV_ATTR_SD_NAME,
		   // columns
    {
      {"attr_name", format_varchar (255)},
      {"class_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"attr_type", format_varchar (8)},
      {"data_type", format_varchar (9)},
      {"prec", "integer"},
      {"scale", "integer"},
      {"code_set", "integer"},
      {"domain_class_name", format_varchar (255)},
      {"domain_owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_attr_setdomain_elm_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_method ()
  {
    return system_metadata_definition (
		   // name
		   CTV_METHOD_NAME,
		   // columns
    {
      {"meth_name", format_varchar (255)},
      {"class_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"meth_type", format_varchar (8)},
      {"from_class_name", format_varchar (255)},
      {"from_owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"from_meth_name", format_varchar (255)},
      {"func_name", format_varchar (255)},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_method_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_meth_arg ()
  {
    return system_metadata_definition (
		   // name
		   CTV_METHARG_NAME,
		   // columns
    {
      {"meth_name", format_varchar (255)},
      {"class_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"meth_type", format_varchar (8)},
      {"index_of", "integer"},
      {"data_type", format_varchar (9)},
      {"prec", "integer"},
      {"scale", "integer"},
      {"code_set", "integer"},
      {"domain_class_name", format_varchar (255)},
      {"domain_owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_method_arg_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_meth_arg_setdomain_elm ()
  {
    return system_metadata_definition (
		   // name
		   CTV_METHARG_SD_NAME,
		   // columns
    {
      {"meth_name", format_varchar (255)},
      {"class_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"meth_type", format_varchar (8)},
      {"index_of", "integer"},
      {"data_type", format_varchar (9)},
      {"prec", "integer"},
      {"scale", "integer"},
      {"code_set", "integer"},
      {"domain_class_name", format_varchar (255)},
      {"domain_owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_meth_arg_setdomain_elm_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_meth_file ()
  {
    return system_metadata_definition (
		   // name
		   CTV_METHFILE_NAME,
		   // columns
    {
      {"class_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"path_name", format_varchar (255)},
      {"from_class_name", format_varchar (255)},
      {"from_owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_meth_file_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_index ()
  {
    return system_metadata_definition (
		   // name
		   CTV_INDEX_NAME,
		   // columns
    {
      {"index_name", format_varchar (255)},
      {"is_unique", format_varchar (3)},
      {"is_reverse", format_varchar (3)},
      {"class_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"key_count", "integer"},
      {"is_primary_key", format_varchar (3)},
      {"is_foreign_key", format_varchar (3)},
      {"filter_expression", format_varchar (1073741823)},
      {"have_function", format_varchar (3)},
      {"status", format_varchar (255)},
      {"referential_index_class_owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"referential_index_class_name", format_varchar (255)},
      {"referential_index_name", format_varchar (255)},
      {"delete_rule", format_varchar (32)},
      {"update_rule", format_varchar (32)},
      {"referential_match_option", format_varchar (7)},
      {"index_type", format_varchar (32)},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_index_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_index_key ()
  {
    return system_metadata_definition (
		   // name
		   CTV_INDEXKEY_NAME,
		   // columns
    {
      {"index_name", format_varchar (255)},
      {"class_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"key_attr_name", format_varchar (255)},
      {"key_order", "integer"},
      {"asc_desc", format_varchar (4)},
      {"key_prefix_length", "integer"},
      {"func", format_varchar (1023)},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_index_key_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  /* When a user is granted SELECT privilege,
   * that user can also view the list of privileges that other users have been granted.
   * Is this no problem? */

  system_metadata_definition
  system_catalog_initializer::get_view_auth ()
  {
    return system_metadata_definition (
		   // name
		   CTV_AUTH_NAME,
		   // columns
    {
      {"grantor_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"grantee_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"object_type", format_varchar (32)},
      {"object_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"auth_type", format_varchar (7)},
      {"is_grantable", format_varchar (3)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_auth_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_trigger ()
  {
    return system_metadata_definition (
		   // name
		   CTV_TRIGGER_NAME,
		   // columns
    {
      {"trigger_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"target_class_name", format_varchar (255)},
      {"target_owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"target_attr_name", format_varchar (255)},
      {"target_attr_type", format_varchar (8)},
      {"action_type", "integer"},
      {"action_time", "integer"},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_trigger_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_partition ()
  {
    return system_metadata_definition (
		   // name
		   CTV_PARTITION_NAME,
		   // columns
    {
      {"class_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"partition_name", format_varchar (255)},
      {"partition_class_name", format_varchar (255)},
      {"partition_type", format_varchar (32)},
      {"partition_expr", format_varchar (2048)},
      {"partition_values", "sequence of"},
      {"class_partition_type", format_varchar (32)},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_partition_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_stored_procedure ()
  {
    return system_metadata_definition (
		   // name
		   CTV_STORED_PROC_NAME,
		   // columns
    {
      {"sp_name", format_varchar (255)},
      {"pkg_name", format_varchar (255)},
      {"sp_type", format_varchar (16)},
      {"return_type", format_varchar (16)},
      {"arg_count", "integer"},
      {"lang", format_varchar (16)},
      {"authid", format_varchar (16)},
      {"is_deterministic", format_varchar (3)},
      {"is_parallel_enabled", format_varchar (3)},
      {"target", format_varchar (4096)},
      {"owner", format_varchar (DB_MAX_USER_LENGTH)},
      {"code", format_varchar (1073741823)},
      {"sql_data_access", format_varchar (17)},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_stored_procedure_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_stored_procedure_args ()
  {
    return system_metadata_definition (
		   // name
		   CTV_STORED_PROC_ARGS_NAME,
		   // columns
    {
      {"sp_name", format_varchar (255)},
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"pkg_name", format_varchar (255)},
      {"index_of", "integer"},
      {"arg_name", format_varchar (255)},
      {"data_type", format_varchar (16)},
      {"mode", format_varchar (6)},
      {"is_optional", format_varchar (3)},
      {"default_value", format_varchar (DB_MAX_DEFAULT_EXPR_LENGTH)},
      {"comment", format_varchar (1024)},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_stored_procedure_args_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_serial ()
  {
    return system_metadata_definition (
		   // name
		   CTV_SERIAL_NAME,
		   // columns
    {
      /* kept for compatibility */
      {"unique_name", format_varchar (255)},
      {"name", format_varchar (255)},
      {"owner", format_varchar (DB_MAX_USER_LENGTH)},
      {"current_val", format_numeric (DB_MAX_FIXED_NUMERIC_PRECISION, 0)},
      {"increment_val", format_numeric (DB_MAX_FIXED_NUMERIC_PRECISION, 0)},
      {"max_val", format_numeric (DB_MAX_FIXED_NUMERIC_PRECISION, 0)},
      {"min_val", format_numeric (DB_MAX_FIXED_NUMERIC_PRECISION, 0)},
      {"start_val", format_numeric (DB_MAX_FIXED_NUMERIC_PRECISION, 0)},
      {"cyclic", "integer"},
      {"started", "integer"},
      {"class_name", format_varchar (255)},
      {"attr_name", format_varchar (255)},
      {"cached_num", "integer"},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      {attribute_kind::QUERY_SPEC, sm_define_view_serial_spec ()},
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_ha_apply_info ()
  {
    return system_metadata_definition (
		   // name
		   CTV_HA_APPLY_INFO_NAME,
		   // columns
    {
      {"db_name", format_varchar (255)},
      {"db_creation_time", "datetime"},
      {"copied_log_path", format_varchar (4096)},
      {"committed_lsa_pageid", "bigint"},
      {"committed_lsa_offset", "integer"},
      {"committed_rep_pageid", "bigint"},
      {"committed_rep_offset", "integer"},
      {"append_lsa_pageid", "bigint"},
      {"append_lsa_offset", "integer"},
      {"eof_lsa_pageid", "bigint"},
      {"eof_lsa_offset", "integer"},
      {"final_lsa_pageid", "bigint"},
      {"final_lsa_offset", "integer"},
      {"required_lsa_pageid", "bigint"},
      {"required_lsa_offset", "integer"},
      {"log_record_time", "datetime"},
      {"log_commit_time", "datetime"},
      {"last_access_time", "datetime"},
      {"status", "integer"},
      {"insert_counter", "bigint"},
      {"update_counter", "bigint"},
      {"delete_counter", "bigint"},
      {"schema_counter", "bigint"},
      {"commit_counter", "bigint"},
      {"fail_counter", "bigint"},
      {"start_time", "datetime"},
      {attribute_kind::QUERY_SPEC, sm_define_view_ha_apply_info_spec ()},
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_collation ()
  {
    return system_metadata_definition (
		   // name
		   CTV_COLLATION_NAME,
		   // columns
    {
      {"coll_id", "integer"},
      {"coll_name", format_varchar (32)},
      {"charset_name", format_varchar (32)},
      {"is_builtin", format_varchar (3)},
      {"has_expansions", format_varchar (3)},
      {"contractions", "integer"},
      {"uca_strength", format_varchar (255)},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_collation_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_user ()
  {
    return system_metadata_definition (
		   // name
		   CTV_USER_NAME,
		   // columns
    {
      {"name", format_varchar (DB_MAX_USER_LENGTH)},
      {"id", "integer"},
      /* kept for compatibility; always NULL in view */
      {"password", AU_PASSWORD_CLASS_NAME},
      {"direct_groups", format_set (format_varchar (DB_MAX_USER_LENGTH))},
      {"groups", format_set (format_varchar (DB_MAX_USER_LENGTH))},
      /* kept for compatibility; always NULL in view */
      {"authorization", AU_AUTH_CLASS_NAME},
      {"is_loginable", format_varchar (3)},
      {"is_system_created", format_varchar (3)},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // class methods (only find_user and login are exposed in view)
      /*
       * Temporary: class method support in system view class for
       * compatibility. To be removed when class/instance method support
       * is officially dropped.
       */
      {attribute_kind::CLASS_METHOD, "find_user", "au_find_user_method"},
      {attribute_kind::CLASS_METHOD, "login", "au_login_method"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_user_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, (DB_AUTH) (AU_SELECT | AU_EXECUTE))
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_authorization ()
  {
    return system_metadata_definition (
		   // name
		   CTV_AUTHORIZATION_NAME,
		   // columns
    {
      /* "owner_name" by convention, but "owner" for compatibility */
      {"owner", format_varchar (DB_MAX_USER_LENGTH)},
      {"grants", "sequence of"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_authorization_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_charset ()
  {
    return system_metadata_definition (
		   // name
		   CTV_CHARSET_NAME,
		   // columns
    {
      {CT_DBCHARSET_CHARSET_ID, "integer"},
      {CT_DBCHARSET_CHARSET_NAME, format_varchar (32)},
      {CT_DBCHARSET_DEFAULT_COLLATION, format_varchar (32)},
      {CT_DBCHARSET_CHAR_SIZE, "int"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_charset_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_synonym ()
  {
    return system_metadata_definition (
		   // name
		   CTV_SYNONYM_NAME,
		   // columns
    {
      {"synonym_name", format_varchar (255)},
      {"synonym_owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"is_public_synonym", format_varchar (3)},	/* access_modifier */
      {"target_name", format_varchar (255)},
      {"target_owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"comment", format_varchar (2048)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_synonym_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_server ()
  {
    return system_metadata_definition (
		   // name
		   CTV_SERVER_NAME,
		   // columns
    {
      {"link_name", format_varchar (255)},
      {"host", format_varchar (255)},
      {"port", "integer"},
      {"db_name", format_varchar (255)},
      /* dblink remote user_name; kept 255 for external DBMS compatibility */
      {"user_name", format_varchar (255)},
      {"properties", format_varchar (2048)},
      {"owner", format_varchar (DB_MAX_USER_LENGTH)},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      {"invalidated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_server_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );

  }

  system_metadata_definition
  system_catalog_initializer::get_view_db_histogram ()
  {
    return system_metadata_definition (
		   // name
		   CTV_HISTOGRAM_NAME,
		   // columns
    {
      /* the view domain overrides the query spec result type, so class_name must be declared as a string
       * and null_frequency must match the NUMERIC (18, 12) the spec casts to (CBRD-27043) */
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"class_name", format_varchar (255)},
      {"attr_name", format_varchar (255)},
      {"scan_type", format_varchar (32)},
      {"null_frequency", format_numeric (18, 12)},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_histogram_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );

  }

  system_metadata_definition
  system_catalog_initializer::get_view_sensitivity_label ()
  {
    return system_metadata_definition (
		   // name
		   CTV_SENSITIVITY_LABEL_NAME,
		   // columns
    {
      {"owner_name", format_varchar (DB_MAX_USER_LENGTH)},
      {"class_name", format_varchar (255)},
      {"attr_name", format_varchar (255)},
      {"grade", format_varchar (255)},
      {"grade_level", "integer"},
      {"info_type", format_varchar (255)},
      {"source", format_varchar (255)},
      {"labeled_by", format_varchar (DB_MAX_USER_LENGTH)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_sensitivity_label_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );

  }

  system_metadata_definition
  system_catalog_initializer::get_view_sensitivity_label_grade ()
  {
    return system_metadata_definition (
		   // name
		   CTV_SENSITIVITY_LABEL_GRADE_NAME,
		   // columns
    {
      {"name", format_varchar (255)},
      {"grade_level", "integer"},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_sensitivity_label_grade_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );

  }

  system_metadata_definition
  system_catalog_initializer::get_view_sensitivity_label_info_type ()
  {
    return system_metadata_definition (
		   // name
		   CTV_SENSITIVITY_LABEL_INFO_TYPE_NAME,
		   // columns
    {
      {"name", format_varchar (255)},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_sensitivity_label_info_type_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );

  }

  system_metadata_definition
  system_catalog_initializer::get_view_sensitivity_label_source ()
  {
    return system_metadata_definition (
		   // name
		   CTV_SENSITIVITY_LABEL_SOURCE_NAME,
		   // columns
    {
      {"name", format_varchar (255)},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_sensitivity_label_source_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );

  }

  system_metadata_definition
  system_catalog_initializer::get_view_package ()
  {
    return system_metadata_definition (
		   // name
		   CTV_PACKAGE_NAME,
		   // columns
    {
      {"pkg_name", format_varchar (255)},
      {"owner", format_varchar (DB_MAX_USER_LENGTH)},
      {"procedure_count", "integer"},
      {"variable_count", "integer"},
      {"exception_count", "integer"},
      {"cursor_count", "integer"},
      {"record_type_count", "integer"},
      {"comment", format_varchar (1024)},
      {"created_time", "datetime"},
      {"updated_time", "datetime"},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_package_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }

  system_metadata_definition
  system_catalog_initializer::get_view_package_code ()
  {
    return system_metadata_definition (
		   // name
		   CTV_PACKAGE_CODE_NAME,
		   // columns
    {
      {"pkg_name", format_varchar (255)},
      {"owner", format_varchar (DB_MAX_USER_LENGTH)},
      {"spec_code", format_varchar (1073741823)},
      {"body_code", format_varchar (1073741823)},
      // query specs
      {attribute_kind::QUERY_SPEC, sm_define_view_package_code_spec ()}
    },
// authorization
    make_authorization (Au_dba_user, {Au_public_user}, AU_SELECT)
	   );
  }
}
