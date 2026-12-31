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

#include "schema_system_catalog.hpp"
#include "memory_private_allocator.hpp"
#include "memory_segment.h"

#include "db.h"
#include "authenticate_constants.h"
#include "dbtype_function.h"
#include "error_manager.h"
#include "identifier_store.hpp"
#include "oid.h"
#include "schema_information_schema.hpp"
#include "schema_system_catalog_constants.h"
#if defined (SA_MODE)
#include "authenticate.h"
#include "schema_manager.h"
#endif
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

using namespace cubbase;

namespace cubschema
{
  static const cubmem::vector<cubmem::string> sm_system_class_names = [] ()
  {
    const cubmem::heap_id hid = shmem_heap_id_unlimited (SHMEM_ID_BOOT_CONFIG);
    const char *const raw_names[] =
    {
      ROOTCLASS_NAME,			// "Rootclass"
      CT_DUAL_NAME,			// "dual"
      CT_ROOT_NAME,			// "db_root"
      CT_USER_NAME,			// "_db_user"
      CT_PASSWORD_NAME,			// "_db_password"
      CT_AUTHORIZATION_NAME,		// "_db_authorization"
      CT_CLASS_NAME,			// "_db_class"
      CT_ATTRIBUTE_NAME,		// "_db_attribute"
      CT_DOMAIN_NAME,			// "_db_domain"
      CT_METHOD_NAME,			// "_db_method"
      CT_METHSIG_NAME,			// "_db_meth_sig"
      CT_METHARG_NAME,			// "_db_meth_arg"
      CT_METHFILE_NAME,			// "_db_meth_file"
      CT_QUERYSPEC_NAME,		// "_db_query_spec"
      CT_INDEX_NAME,			// "_db_index"
      CT_INDEXKEY_NAME,			// "_db_index_key"
      CT_DATATYPE_NAME,			// "_db_data_type"
      CT_CLASSAUTH_NAME,		// "_db_auth"
      CT_PARTITION_NAME,		// "_db_partition"
      CT_STORED_PROC_NAME,		// "_db_stored_procedure"
      CT_STORED_PROC_ARGS_NAME,		// "_db_stored_procedure_args"
      CT_STORED_PROC_CODE_NAME,		// "_db_stored_procedure_code"
      CT_SERIAL_NAME,			// "_db_serial"
      CT_HA_APPLY_INFO_NAME,		// "_db_ha_apply_info"
      CT_COLLATION_NAME,		// "_db_collation"
      CT_CHARSET_NAME,			// "_db_charset"
      CT_SERVER_NAME,			// "_db_server"
      CT_SYNONYM_NAME,			// "_db_synonym"
      CT_GLOBAL_TRAN_NAME,		// "_db_global_tran"
      CT_HA_APPLY_STAT_NAME,		// "_db_ha_apply_stat"
      CT_HA_APPLY_WORKER_STAT_NAME,	// "_db_ha_apply_worker_stat"
      CT_HA_APPLIED_TX_MARKER_NAME,	// "_db_ha_applied_tx_marker"
      CT_TRIGGER_NAME,			// "_db_trigger"
      CT_HISTOGRAM_NAME,		// "_db_histogram"
      CT_SENSITIVITY_LABEL_NAME,	// "_db_sensitivity_label"
      CT_SENSITIVITY_LABEL_GRADE_NAME,	// "_db_sensitivity_label_grade"
      CT_SENSITIVITY_LABEL_INFO_TYPE_NAME,	// "_db_sensitivity_label_info_type"
      CT_SENSITIVITY_LABEL_SOURCE_NAME,	// "_db_sensitivity_label_source"
      CT_PACKAGE_NAME,			// "_db_package"
      CT_PACKAGE_CODE_NAME,		// "_db_package_code"
      CT_PACKAGE_VAR_NAME,		// "_db_package_var"
      CT_PACKAGE_EXCEPTION_NAME,	// "_db_package_exception"
      CT_PACKAGE_CURSOR_NAME,		// "_db_package_cursor"
      CT_PACKAGE_RECORD_TYPE_NAME	// "_db_package_record_type"
    };
    cubmem::vector<cubmem::string> v (hid);
    v.reserve (sizeof (raw_names) / sizeof (raw_names[0]));
    for (const char *n : raw_names)
      {
	v.emplace_back (hid, n);
      }
    return v;
  } ();

  static const cubmem::vector<cubmem::string> sm_system_vclass_names = [] ()
  {
    const cubmem::heap_id hid = shmem_heap_id_unlimited (SHMEM_ID_BOOT_CONFIG);
    const char *const raw_names[] =
    {
      CTV_CLASS_NAME,			// "db_class"
      CTV_SUPER_CLASS_NAME,		// "db_direct_super_class"
      CTV_VCLASS_NAME,			// "db_vclass"
      CTV_ATTRIBUTE_NAME,		// "db_attribute"
      CTV_ATTR_SD_NAME,			// "db_attr_setdomain_elm"
      CTV_METHOD_NAME,			// "db_method"
      CTV_METHARG_NAME,			// "db_meth_arg"
      CTV_METHARG_SD_NAME,		// "db_meth_arg_setdomain_elm"
      CTV_METHFILE_NAME,		// "db_meth_file"
      CTV_INDEX_NAME,			// "db_index"
      CTV_INDEXKEY_NAME,		// "db_index_key"
      CTV_AUTH_NAME,			// "db_auth"
      CTV_TRIGGER_NAME,			// "db_trigger"
      CTV_PARTITION_NAME,		// "db_partition"
      CTV_STORED_PROC_NAME,		// "db_stored_procedure"
      CTV_STORED_PROC_ARGS_NAME,	// "db_stored_procedure_args"
      CTV_SERIAL_NAME,			// "db_serial"
      CTV_HA_APPLY_INFO_NAME,		// "db_ha_apply_info"
      CTV_COLLATION_NAME,		// "db_collation"
      CTV_USER_NAME,			// "db_user"
      CTV_AUTHORIZATION_NAME,		// "db_authorization"
      CTV_CHARSET_NAME,			// "db_charset"
      CTV_SERVER_NAME,			// "db_server"
      CTV_SYNONYM_NAME,			// "db_synonym"
      CTV_HISTOGRAM_NAME,		// "db_histogram"
      CTV_SENSITIVITY_LABEL_NAME,	// "db_sensitivity_label"
      CTV_SENSITIVITY_LABEL_GRADE_NAME,	// "db_sensitivity_label_grade"
      CTV_SENSITIVITY_LABEL_INFO_TYPE_NAME,	// "db_sensitivity_label_info_type"
      CTV_SENSITIVITY_LABEL_SOURCE_NAME,	// "db_sensitivity_label_source"
      CTV_PACKAGE_NAME,		// "db_package"
      CTV_PACKAGE_CODE_NAME		// "db_package_code"
    };
    const auto &info_names = get_information_schema_view_names ();
    cubmem::vector<cubmem::string> v (hid);
    v.reserve (sizeof (raw_names) / sizeof (raw_names[0]) + info_names.size ());
    for (const char *n : raw_names)
      {
	v.emplace_back (hid, n);
      }

    cubmem::string prefix (hid, AU_INFORMATION_SCHEMA_USER_NAME);
    prefix.push_back ('.');
    for (const auto &name : info_names)
      {
	v.push_back (prefix + name);
      }
    return v;
  } ();

  static const identifier_store sm_catalog_class_names (sm_system_class_names);
  static const identifier_store sm_catalog_vclass_names (sm_system_vclass_names);
}

bool sm_check_system_class_by_name (const std::string_view name)
{
  return identifier_store::check_identifier_is_valid (name)
	 && (sm_is_system_class (name) || sm_is_system_vclass (name));
}

bool sm_is_system_class (const std::string_view name)
{
  return cubschema::sm_catalog_class_names.is_exists (name);
}

bool sm_is_system_vclass (const std::string_view name)
{
  return cubschema::sm_catalog_vclass_names.is_exists (name);
}

#if defined (SA_MODE)
int
sm_mark_system_classes (void)
{
  int error = NO_ERROR;
  int au_save;

  const cubmem::vector<cubmem::string> *name_lists[] =
  { &cubschema::sm_system_class_names, &cubschema::sm_system_vclass_names };

  AU_SAVE_AND_DISABLE (au_save);

  for (const cubmem::vector<cubmem::string> *names : name_lists)
    {
      for (const cubmem::string &name : *names)
	{
	  MOP class_mop = db_find_class (name.c_str ());
	  if (class_mop == NULL)
	    {
	      er_clear ();
	      continue;
	    }

	  error = sm_mark_system_class (class_mop, 1);
	  if (error != NO_ERROR)
	    {
	      goto end;
	    }
	}
    }

end:
  AU_RESTORE (au_save);
  return error;
}

/*
 * sm_drop_stale_system_vclasses () - drop the system vclasses the running binary no longer defines
 *   return: error code
 */
int
sm_drop_stale_system_vclasses (void)
{
  int error = NO_ERROR;
  int au_save;
  DB_OBJLIST *classes, *cl;
  cubmem::vector<MOP> stale (cubmem::req_heap_id (SHMEM_ID_CATALOG_REPR));

  AU_SAVE_AND_DISABLE (au_save);

  classes = db_get_all_vclasses ();
  if (classes == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      AU_RESTORE (au_save);
      return error;
    }

  for (cl = classes; cl != NULL; cl = cl->next)
    {
      if (sm_is_system_class (cl->op) && !sm_is_system_vclass (sm_get_ch_name (cl->op)))
	{
	  stale.push_back (cl->op);
	}
    }
  db_objlist_free (classes);

  for (MOP class_mop : stale)
    {
      error = db_drop_class (class_mop);
      if (error != NO_ERROR)
	{
	  break;
	}
    }

  AU_RESTORE (au_save);
  return error;
}
#endif
