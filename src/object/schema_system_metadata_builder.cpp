/*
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

#include "schema_system_metadata_builder.hpp"

#include "db.h"
#include "dbtype.h"
#include "authenticate.h"
#include "class_object.h"
#include "schema_template.h"
#include "schema_information_schema.hpp"
#include "schema_manager.h"
#include "locator_cl.h"
#include "schema_system_catalog.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubschema
{
  static int
  assign_signature_domains (SM_TEMPLATE *tmpl, const attribute &attr, const bool is_class_method)
  {
    const std::vector<std::string> &domains = attr.signature_domains;

    for (size_t i = 0; i < domains.size (); i++)
      {
	if (domains[i].empty ())
	  {
	    continue;
	  }

	int error_code = smt_assign_argument_domain (tmpl, attr.name.data (), is_class_method, NULL, (int) i,
			 domains[i].data (), (DB_DOMAIN *) 0);
	if (error_code != NO_ERROR)
	  {
	    return error_code;
	  }
      }

    return NO_ERROR;
  }

  static int
  add_attributes (SM_TEMPLATE *tmpl, const std::vector <attribute> &attributes)
  {
    int error_code = NO_ERROR;

    for (const auto &attr: attributes)
      {
	const char *name = attr.name.data ();
	const char *type = attr.type.data ();

	switch (attr.kind)
	  {
	  case attribute_kind::COLUMN:
	  case attribute_kind::CLASS_ATTRIBUTE:
	    error_code = smt_add_attribute_any (tmpl, name, type, NULL,
						attr.kind == attribute_kind::CLASS_ATTRIBUTE ? ID_CLASS_ATTRIBUTE : ID_ATTRIBUTE,
						false, NULL, NULL);
	    if (error_code == NO_ERROR && attr.dvalue_func)
	      {
		assert (tmpl->class_type == SM_CLASS_CT);

		DB_VALUE default_value;
		db_make_null (&default_value);
		error_code = attr.dvalue_func (&default_value);
		if (error_code == NO_ERROR)
		  {
		    error_code = smt_set_attribute_default (tmpl, name, attr.kind == attribute_kind::CLASS_ATTRIBUTE,
							    &default_value, NULL);
		  }
	      }
	    break;
	  case attribute_kind::QUERY_SPEC:
	    assert (tmpl->class_type == SM_VCLASS_CT);
	    error_code = smt_add_query_spec (tmpl, name);
	    break;
	  case attribute_kind::CLASS_METHOD:
	    error_code = smt_add_class_method (tmpl, name, type);
	    if (error_code == NO_ERROR)
	      {
		error_code = assign_signature_domains (tmpl, attr, true);
	      }
	    break;
	  case attribute_kind::METHOD:
	    assert (tmpl->class_type == SM_CLASS_CT);
	    error_code = smt_add_method (tmpl, name, type);
	    if (error_code == NO_ERROR)
	      {
		error_code = assign_signature_domains (tmpl, attr, false);
	      }
	    break;
	  default:
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	    error_code = ER_GENERIC_ERROR;
	    break;
	  }

	if (error_code != NO_ERROR)
	  {
	    assert (false);
	    return error_code;
	  }
      }

    return NO_ERROR;
  }

  static int
  apply_authorization (const MOP class_mop, const authorization &auth)
  {
    if (auth.owner == nullptr)
      {
	assert (false);
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	return ER_GENERIC_ERROR;
      }

    int error_code = au_change_class_owner_including_partitions (class_mop, auth.owner);
    if (error_code != NO_ERROR)
      {
	assert (false);
	return error_code;
      }

    for (const grant &g : auth.grants)
      {
	assert (g.target_user != nullptr);
	error_code = au_grant (DB_OBJECT_CLASS, g.target_user, class_mop, g.auth, g.with_grant_option);
	if (error_code != NO_ERROR)
	  {
	    assert (false);
	    return error_code;
	  }
      }

    return NO_ERROR;
  }

  static MOP
  create_and_mark_system_class (const std::string_view name)
  {
    if (name.empty ())
      {
	assert (false);
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	return nullptr;
      }

    MOP class_mop = nullptr;
    if (sm_is_system_class (name))
      {
	class_mop = db_create_class (name.data ());
      }
    /* an information_schema view is created under its bare name and owned by INFORMATION_SCHEMA afterwards */
    else if (sm_is_system_vclass (name) || sm_is_information_schema_views (name))
      {
	class_mop = db_create_vclass (name.data ());
      }
    else
      {
	assert (false);
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      }

    if (class_mop != nullptr)
      {
	sm_mark_system_class (class_mop, 1);
      }

    return class_mop;
  }

  static int
  add_constraints (const MOP class_mop, const std::vector <constraint> &constraints)
  {
    int error_code = NO_ERROR;

    for (const auto &c: constraints)
      {
	DB_CONSTRAINT_TYPE type = c.type;

	const char *name = nullptr;
	if (!c.name.empty ())
	  {
	    name = c.name.data();
	  }

	switch (type)
	  {
	  case DB_CONSTRAINT_INDEX:
	  case DB_CONSTRAINT_PRIMARY_KEY:
	  case DB_CONSTRAINT_UNIQUE:
	  case DB_CONSTRAINT_NOT_NULL:
	  {
	    error_code = db_add_constraint (class_mop, type, name, (const char **) c.attribute_names.data(), 0);
	  }
	  break;

	  default:
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	    error_code = ER_GENERIC_ERROR;
	    break;
	  }

	if (error_code != NO_ERROR)
	  {
	    assert (false);
	    return error_code;
	  }
      }

    return NO_ERROR;
  }

  static int
  create_heap (const MOP class_mop)
  {
    if (locator_has_heap (class_mop) == NULL)
      {
	assert (er_errid () != NO_ERROR);
	return er_errid ();
      }

    return NO_ERROR;
  }

  /*
   * defines the columns, methods and constraints of a class and creates its heap, without authorization.
   * heap_first decides whether the heap is created before or after the constraints: it decides where the heap and
   * the index files are allocated, and so the OIDs of the rows inserted later.
   */
  static int
  define_class (const MOP class_mop, const system_metadata_definition &def, const bool heap_first)
  {
    int error_code = NO_ERROR;

    if (class_mop == nullptr)
      {
	// should not happen
	assert (false);
	return ER_FAILED;
      }

    // define
    SM_TEMPLATE *tmpl = smt_edit_class_mop (class_mop, AU_ALTER);
    if (tmpl == nullptr)
      {
	ASSERT_ERROR_AND_SET (error_code);
	return error_code;
      }

    error_code = add_attributes (tmpl, def.attributes);
    if (error_code != NO_ERROR)
      {
	smt_quit (tmpl);
	return error_code;
      }

    error_code = sm_update_class (tmpl, NULL);
    if (error_code != NO_ERROR)
      {
	assert (false);
	smt_quit (tmpl);
	return error_code;
      }

    if (heap_first)
      {
	error_code = create_heap (class_mop);
	if (error_code == NO_ERROR)
	  {
	    error_code = add_constraints (class_mop, def.constraints);
	  }
      }
    else
      {
	error_code = add_constraints (class_mop, def.constraints);
	if (error_code == NO_ERROR)
	  {
	    error_code = create_heap (class_mop);
	  }
      }

    return error_code;
  }

  /*
   * the authorization classes have always had their heap created before their constraints (_db_user and its unique
   * index on name), so that a new database keeps the same OIDs for the users (DBA, PUBLIC, ...)
   */
  static int
  define_class_heap_first (const MOP class_mop, const system_metadata_definition &def)
  {
    return define_class (class_mop, def, true);
  }

  static int
  build_class (const MOP class_mop, const system_metadata_definition &def)
  {
    int error_code = define_class (class_mop, def, false);
    if (error_code != NO_ERROR)
      {
	return error_code;
      }

    error_code = apply_authorization (class_mop, def.auth);
    if (error_code != NO_ERROR)
      {
	return error_code;
      }

    if (def.row_initializer)
      {
	error_code = def.row_initializer (class_mop);
	if (error_code != NO_ERROR)
	  {
	    assert (false);
	    return error_code;
	  }
      }

    return error_code;
  }

  static int
  define_vclass (const MOP class_mop, const system_metadata_definition &def)
  {
    int error_code = NO_ERROR;

    if (class_mop == nullptr)
      {
	// should not happen
	assert (false);
	return ER_FAILED;
      }

    SM_TEMPLATE *tmpl = smt_edit_class_mop (class_mop, AU_ALTER);
    if (tmpl == nullptr)
      {
	ASSERT_ERROR_AND_SET (error_code);
	return error_code;
      }

    /* the builder also redefines an existing vclass in place, so start empty */
    smt_reset_vclass_definition (tmpl);

    error_code = add_attributes (tmpl, def.attributes);
    if (error_code != NO_ERROR)
      {
	smt_quit (tmpl);
	return error_code;
      }

    error_code = sm_update_class (tmpl, NULL);
    if (error_code != NO_ERROR)
      {
	assert (false);
	smt_quit (tmpl);
	return error_code;
      }

    return NO_ERROR;
  }

  static int
  build_vclass (const MOP class_mop, const system_metadata_definition &def)
  {
    int error_code = define_vclass (class_mop, def);
    if (error_code != NO_ERROR)
      {
	return error_code;
      }

    return apply_authorization (class_mop, def.auth);
  }

  /*
   * created_mops, when given, gets the class created for each definition (nullptr for the ones not created yet),
   * also on error
   */
  static int
  install_definitions (const std::vector<system_metadata_definition> &defs,
		       int (*build) (const MOP, const system_metadata_definition &),
		       std::vector<MOP> *created_mops = nullptr)
  {
    int error_code = NO_ERROR;
    std::vector<MOP> own_mops;
    std::vector<MOP> &class_mops = (created_mops != nullptr) ? *created_mops : own_mops;

    class_mops.assign (defs.size (), nullptr);

    /* create every class before defining any: a definition may refer to a class defined after it */
    for (size_t i = 0; i < defs.size (); i++)
      {
	class_mops[i] = create_and_mark_system_class (defs[i].name);
	if (class_mops[i] == nullptr)
	  {
	    assert (false);
	    return er_errid ();
	  }
      }

    for (size_t i = 0; i < defs.size (); i++)
      {
	error_code = build (class_mops[i], defs[i]);
	if (error_code != NO_ERROR)
	  {
	    assert (false);
	    return error_code;
	  }
      }

    return NO_ERROR;
  }

  int
  system_metadata_builder::install_classes (const std::vector<system_metadata_definition> &defs)
  {
    return install_definitions (defs, build_class);
  }

  int
  system_metadata_builder::define_classes (const std::vector<system_metadata_definition> &defs,
      std::vector<MOP> &class_mops)
  {
    return install_definitions (defs, define_class_heap_first, &class_mops);
  }

  int
  system_metadata_builder::install_vclasses (const std::vector<system_metadata_definition> &defs)
  {
    return install_definitions (defs, build_vclass);
  }

  int
  system_metadata_builder::rebuild_vclasses (const std::vector<system_metadata_definition> &defs,
      const std::string &owner_prefix)
  {
    std::vector<MOP> class_mops (defs.size (), nullptr);
    std::vector<bool> is_new (defs.size (), false);
    int error_code = NO_ERROR;

    /* create every missing vclass before defining any, as install_definitions () does */
    for (size_t i = 0; i < defs.size (); i++)
      {
	/* find the existing vclass so that it is redefined in place and its OID stays the same */
	const std::string name = owner_prefix + defs[i].name;
	class_mops[i] = db_find_class (name.c_str ());
	if (class_mops[i] != nullptr)
	  {
	    if (!db_is_vclass (class_mops[i]))
	      {
		error_code = ER_SM_NOT_A_VIRTUAL_CLASS;
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 1, name.c_str ());
		return error_code;
	      }
	    continue;
	  }
	if (er_errid () != ER_LC_UNKNOWN_CLASSNAME)
	  {
	    ASSERT_ERROR_AND_SET (error_code);
	    return error_code;
	  }

	/* a vclass the binary added: build it as createdb does */
	er_clear ();

	class_mops[i] = create_and_mark_system_class (defs[i].name);
	if (class_mops[i] == nullptr)
	  {
	    ASSERT_ERROR_AND_SET (error_code);
	    return error_code;
	  }
	is_new[i] = true;
      }

    for (size_t i = 0; i < defs.size (); i++)
      {
	if (is_new[i])
	  {
	    error_code = build_vclass (class_mops[i], defs[i]);
	  }
	else
	  {
	    /* an existing vclass keeps its privileges, including the ones a user revoked */
	    error_code = define_vclass (class_mops[i], defs[i]);
	  }
	if (error_code != NO_ERROR)
	  {
	    return error_code;
	  }

	/* a vclass has no instances, so its old representations are no longer needed */
	error_code = sm_destroy_representations (class_mops[i]);
	if (error_code != NO_ERROR)
	  {
	    return error_code;
	  }
      }

    return NO_ERROR;
  }
}
