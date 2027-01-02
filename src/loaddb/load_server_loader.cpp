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
 * load_server_loader.cpp: Loader server definitions. Updated using design from fast loaddb prototype
 */

#include "load_server_loader.hpp"

#include "btree.h"
#include "dbtype.h"
#include "heap_oos.hpp"
#include "list_file.h"
#include "load_class_registry.hpp"
#include "load_db_value_converter.hpp"
#include "load_driver.hpp"
#include "load_error_handler.hpp"
#include "load_session.hpp"
#include "locator_sr.h"
#include "memory_alloc.h"
#include "object_primitive.h"
#include "partition_sr.h"
#include "query_manager.h"
#include "set_object.h"
#include "string_opfunc.h"
#include "schema_system_catalog.hpp"
#include "thread_manager.hpp"
#include "xserver_interface.h"
#include "schema_system_catalog_constants.h"
#include "memory_private_allocator.hpp"
#include "memory_segment.h"

#include <cstring>
#include <new>
#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubload
{

  server_class_installer::server_class_installer (session &session, error_handler &error_handler)
    : m_session (session)
    , m_error_handler (error_handler)
    , m_clsid (NULL_CLASS_ID)
  {
    //
  }

  void
  server_class_installer::set_class_id (class_id clsid)
  {
    m_clsid = clsid;
  }

  void
  server_class_installer::check_class (const char *class_name, int class_id)
  {
    (void) class_id;
    OID class_oid;
    cubmem::extensible_block eb;

    if (is_class_ignored (class_name))
      {
	// Silently do nothing.
	return;
      }

    to_lowercase_identifier (class_name, eb);

    const char *lower_case_class_name = eb.get_read_ptr ();
    OID first_partition_oid = OID_INITIALIZER;
    LC_FIND_CLASSNAME found = locate_class (lower_case_class_name, class_oid, first_partition_oid);

    if (found == LC_CLASSNAME_ERROR)
      {
	// e.g. the BU lock could not be granted
	m_error_handler.on_failure_with_line (LOADDB_MSG_LOAD_FAIL);
      }
    else if (found != LC_CLASSNAME_EXIST)
      {
	m_error_handler.on_failure_with_line (LOADDB_MSG_UNKNOWN_CLASS, class_name);
      }

    m_session.append_log_msg (LOADDB_MSG_CLASS_TITLE, class_name);
  }

  int
  server_class_installer::install_class (const char *class_name)
  {
    (void) class_name;

    register_class_with_attributes (class_name, NULL);

    return NO_ERROR;
  }

  void
  server_class_installer::install_class (string_type *class_name, class_command_spec_type *cmd_spec)
  {
    if (class_name == NULL || class_name->val == NULL)
      {
	return;
      }

    if (cmd_spec != NULL && (cmd_spec->attr_type == LDR_ATTRIBUTE_CLASS || cmd_spec->attr_type == LDR_ATTRIBUTE_SHARED))
      {
	int err_code = cmd_spec->attr_type == LDR_ATTRIBUTE_CLASS ? ER_LDR_CLASS_NOT_SUPPORTED : ER_LDR_SHARED_NOT_SUPPORTED;
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err_code, 0);
	m_error_handler.on_syntax_failure ();
	return;
      }

    register_class_with_attributes (class_name->val, cmd_spec);
  }

  /*
   * locate_class - find the class that the rows of a class name of the object file are loaded into, and lock it
   *
   * Without --repartitioning, it is the class of the name. With it, when the class is a partition, or when the name
   * is missing and is the name of a partition (<table>__p__<partition>) of a table that exists, the rows are loaded
   * into that table instead: a partitioned table routes them to its partitions, which may differ from the partitions
   * of the database the object file was unloaded from. A row of no partition fails. --repartitioning=LIST limits
   * this to the tables of LIST and to the partition names of LIST. A partitioned table is never the domain of an
   * object, so no row refers to the rows that move.
   * first_partition_oid is the partition of the name when the rows of that partition are routed, so that a row is
   * checked against it first; most rows still belong to it when only some partitions were changed.
   */
  LC_FIND_CLASSNAME
  server_class_installer::locate_class (const char *class_name, OID &class_oid, OID &first_partition_oid)
  {
    OID_SET_NULL (&first_partition_oid);

    if (!m_session.get_args ().repartitioning)
      {
	return locate_class_by_name (class_name, class_oid, BU_LOCK);
      }

    cubthread::entry &thread_ref = cubthread::get_entry ();
    OID target_oid = OID_INITIALIZER;
    OID partition_oid = OID_INITIALIZER;
    load_str partition_name (load_heap_id ());
    LC_FIND_CLASSNAME found = locate_class_by_name (class_name, class_oid, NULL_LOCK);

    if (found == LC_CLASSNAME_EXIST)
      {
	if (find_partition_root (class_oid, target_oid) != NO_ERROR)
	  {
	    return LC_CLASSNAME_ERROR;
	  }
	if (!OID_ISNULL (&target_oid))
	  {
	    char *name = NULL;
	    if (heap_get_class_name (&thread_ref, &class_oid, &name) != NO_ERROR)
	      {
		return LC_CLASSNAME_ERROR;
	      }
	    partition_name = name;
	    shmem_free_and_init (name);
	    COPY_OID (&partition_oid, &class_oid);
	  }
      }
    else if (found != LC_CLASSNAME_ERROR)
      {
	if (locate_table_of_partition_name (class_name, target_oid, partition_name) != NO_ERROR)
	  {
	    return LC_CLASSNAME_ERROR;
	  }
      }
    else
      {
	return found;
      }

    if (!OID_ISNULL (&target_oid))
      {
	bool is_listed = false;
	if (is_repartition_target (target_oid, partition_name, is_listed) != NO_ERROR)
	  {
	    return LC_CLASSNAME_ERROR;
	  }
	if (!is_listed)
	  {
	    OID_SET_NULL (&target_oid);
	  }
      }

    if (OID_ISNULL (&target_oid))
      {
	// nothing to move: find and lock the class of the name as without --repartitioning
	return locate_class_by_name (class_name, class_oid, BU_LOCK);
      }

    if (lock_object (&thread_ref, &target_oid, oid_Root_class_oid, BU_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
      {
	return LC_CLASSNAME_ERROR;
      }

    COPY_OID (&class_oid, &target_oid);
    COPY_OID (&first_partition_oid, &partition_oid);
    return LC_CLASSNAME_EXIST;
  }

  /*
   * find_partition_root - give the partitioned class of a partition
   *    return: error code
   *    class_oid(in): a class
   *    root_oid(out): the partitioned class when class_oid is one of its partitions, the null OID otherwise
   */
  int
  server_class_installer::find_partition_root (const OID &class_oid, OID &root_oid)
  {
    cubthread::entry &thread_ref = cubthread::get_entry ();
    OR_PARTITION *parts = nullptr;
    int count = 0;
    OID super_oid = OID_INITIALIZER;

    OID_SET_NULL (&root_oid);

    int error_code = partition_find_root_class_oid (&thread_ref, &class_oid, &super_oid);
    if (error_code != NO_ERROR)
      {
	return error_code;
      }
    if (OID_ISNULL (&super_oid) || OID_EQ (&super_oid, &class_oid))
      {
	// several superclasses, or none: not a partition
	return NO_ERROR;
      }

    // a single superclass may be a class the class inherits from
    error_code = heap_get_class_partitions (&thread_ref, &super_oid, &parts, &count);
    if (error_code != NO_ERROR)
      {
	return error_code;
      }

    // parts[0] describes the partitioned class itself
    for (int i = 1; i < count; ++i)
      {
	if (OID_EQ (&parts[i].class_oid, &class_oid))
	  {
	    COPY_OID (&root_oid, &super_oid);
	    break;
	  }
      }
    heap_clear_partition_info (&thread_ref, parts, count);

    return NO_ERROR;
  }

  /*
   * locate_table_of_partition_name - find the table of a missing class name that is a partition name
   *    return: error code
   *    class_name(in): a class name that the database does not have, in lower case
   *    target_oid(out): the class of the longest part of class_name before a "__p__" that the database has, or its
   *                     partitioned class when that class is a partition; the null OID when there is none
   *    partition_name(out): the name of that class followed by the rest of class_name, as --repartitioning=LIST
   *                         names a partition (see ldr_resolve_repartition_tables)
   */
  int
  server_class_installer::locate_table_of_partition_name (const char *class_name, OID &target_oid,
      load_str &partition_name)
  {
    static const char partition_infix[] = "__p__";
    const char *dot = strchr (class_name, '.');
    const char *name_start = (dot != NULL) ? dot + 1 : class_name;
    load_str name (load_heap_id (), class_name);

    OID_SET_NULL (&target_oid);
    partition_name.clear ();

    const std::size_t name_offset = (std::size_t) (name_start - class_name);

    // the longest part first: a table name may hold "__p__" itself
    for (std::size_t pos = name.rfind (partition_infix); pos != load_str::npos && pos > name_offset;
	 pos = name.rfind (partition_infix, pos - 1))
      {
	load_str table_name = name.substr (0, pos);
	OID class_oid = OID_INITIALIZER;

	LC_FIND_CLASSNAME found = locate_class_by_name (table_name.c_str (), class_oid, NULL_LOCK);
	if (found == LC_CLASSNAME_ERROR)
	  {
	    return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	  }
	if (found != LC_CLASSNAME_EXIST)
	  {
	    continue;
	  }

	char *found_name = NULL;
	int error_code = heap_get_class_name (&cubthread::get_entry (), &class_oid, &found_name);
	if (error_code != NO_ERROR)
	  {
	    return error_code;
	  }
	partition_name = load_str (load_heap_id (), found_name) + name.substr (pos);
	shmem_free_and_init (found_name);

	error_code = find_partition_root (class_oid, target_oid);
	if (error_code != NO_ERROR)
	  {
	    return error_code;
	  }
	if (OID_ISNULL (&target_oid))
	  {
	    COPY_OID (&target_oid, &class_oid);
	  }
	return NO_ERROR;
      }

    return NO_ERROR;
  }

  /*
   * is_repartition_target - tell whether --repartitioning applies to the rows of a class name of the object file
   *    return: error code
   *    class_oid(in): the table that the rows would be loaded into
   *    partition_name(in): the partition name of the class name, as --repartitioning=LIST names a partition; empty
   *                        when the class name is no partition name
   *    is_listed(out): true when --repartitioning has no list, or lists the table or the partition name
   */
  int
  server_class_installer::is_repartition_target (const OID &class_oid, const load_str &partition_name,
      bool &is_listed)
  {
    const load_vec<load_str> &tables = m_session.get_args ().repartition_tables;
    const load_vec<load_str> &partitions = m_session.get_args ().repartition_partitions;
    char *class_name = NULL;

    is_listed = tables.empty () && partitions.empty ();
    if (is_listed)
      {
	return NO_ERROR;
      }

    // the client replaced the names of the list with the names of their classes
    if (!partition_name.empty ()
	&& std::find (partitions.begin (), partitions.end (), partition_name) != partitions.end ())
      {
	is_listed = true;
	return NO_ERROR;
      }

    int error_code = heap_get_class_name (&cubthread::get_entry (), &class_oid, &class_name);
    if (error_code != NO_ERROR)
      {
	return error_code;
      }
    is_listed = std::find (tables.begin (), tables.end (), class_name) != tables.end ();
    shmem_free_and_init (class_name);

    return NO_ERROR;
  }

  LC_FIND_CLASSNAME
  server_class_installer::locate_class_by_name (const char *class_name, OID &class_oid, LOCK lock)
  {
    cubthread::entry &thread_ref = cubthread::get_entry ();
    LC_FIND_CLASSNAME found = LC_CLASSNAME_EXIST;
    LC_FIND_CLASSNAME found_again = LC_CLASSNAME_EXIST;

    if (strchr (class_name, '.'))
      {
	found = xlocator_find_class_oid (&thread_ref, class_name, &class_oid, lock);

	/* maybe unloaded from version 11.2+ or later */
	if (m_session.get_client_type() == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2)
	  {
	    assert (m_session.get_client_type() == thread_ref.conn_entry->client_type);
	    m_session.set_client_type (DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_4);
	  }
      }
    else if (sm_check_system_class_by_name (class_name))
      {
	found = xlocator_find_class_oid (&thread_ref, class_name, &class_oid, lock);
      }
    else
      {
	/* Added for backwards compatibility.
	 *
	 * In versions lower than 11.2, the schema name is not specified in the unloaded object file.
	 * So, if the schema name is not specified, the schema name of the current session must be specified.
	 */

	char user_specified_name[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };
	char realname[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };

	const char *user_name = m_session.get_args ().user_name.c_str ();
	assert (user_name != NULL && user_name[0] != '\0');

	snprintf (user_specified_name, DB_MAX_IDENTIFIER_LENGTH, "%s.%s", user_name, class_name);

	assert (intl_identifier_lower_string_size (user_name) < DB_MAX_USER_LENGTH);
	intl_identifier_lower (user_specified_name, realname);

	found = xlocator_find_class_oid (&thread_ref, realname, &class_oid, lock);
	if (found == LC_CLASSNAME_EXIST || found == LC_CLASSNAME_ERROR)
	  {
	    return found;
	  }

	/* This is the case when the loaddb utility is executed with the --no-user-specified-name option as the dba user. */
	if (m_session.get_client_type() == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2)
	  {
	    found_again = locate_class_for_all_users (class_name, class_oid, lock);
	    if (found_again == LC_CLASSNAME_EXIST)
	      {
		return found_again;
	      }
	  }
      }

    if (found == LC_CLASSNAME_EXIST)
      {
	return found;
      }

    return found;
  }

  LC_FIND_CLASSNAME
  server_class_installer::locate_class_for_all_users (const char *class_name, OID &class_oid, LOCK lock)
  {
#define CATCLS_USER_ATTR_IDX_NAME 10
    cubthread::entry &thread_ref = cubthread::get_entry ();
    LC_FIND_CLASSNAME found = LC_CLASSNAME_EXIST;
    HEAP_CACHE_ATTRINFO attr_info;
    HEAP_SCANCACHE scan_cache;
    MVCC_SNAPSHOT *mvcc_snapshot = NULL;
    SCAN_CODE scan_code = S_SUCCESS;
    RECDES recdes = RECDES_INITIALIZER;
    HFID hfid = HFID_INITIALIZER;
    OID inst_oid = OID_INITIALIZER;
    HEAP_ATTRVALUE *heap_value = NULL;
    const char *dot = NULL;
    const char *class_name_only = NULL;
    int error = NO_ERROR;
    int i = 0;
    bool already_found = false;

    error = heap_attrinfo_start (&thread_ref, oid_User_class_oid, -1, NULL, &attr_info);
    assert (attr_info.num_values != -1);
    if (error != NO_ERROR)
      {
	ASSERT_ERROR ();
	return LC_CLASSNAME_ERROR;
      }

    error = heap_get_class_hfid (&thread_ref, oid_User_class_oid, &hfid, NULL);
    if (error != NO_ERROR)
      {
	heap_attrinfo_end (&thread_ref, &attr_info);
	return LC_CLASSNAME_ERROR;
      }

    mvcc_snapshot = logtb_get_mvcc_snapshot (&thread_ref);
    if (mvcc_snapshot == NULL)
      {
	ASSERT_ERROR ();
	heap_attrinfo_end (&thread_ref, &attr_info);
	return LC_CLASSNAME_ERROR;
      }

    error = heap_scancache_start (&thread_ref, &scan_cache, &hfid, NULL, true, mvcc_snapshot);
    if (error != NO_ERROR)
      {
	ASSERT_ERROR ();
	heap_attrinfo_end (&thread_ref, &attr_info);
	return LC_CLASSNAME_ERROR;
      }

    /* If it is user_specified_name, remove user_name. */
    dot = strchr (class_name, '.');
    class_name_only = dot ? dot + 1 : class_name;

    while (true)
      {
	scan_code = heap_next (&thread_ref, &hfid, NULL, &inst_oid, &recdes, &scan_cache, PEEK,
			       HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	if (scan_code == S_SUCCESS)
	  {
	    // record is consumed only through the attribute layer (CBRD-26847)
	    scan_code = heap_get_visible_version (&thread_ref, &inst_oid, oid_User_class_oid, &recdes, &scan_cache,
						  PEEK, NULL_CHN, HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	    if (scan_code == S_SNAPSHOT_NOT_SATISFIED || scan_code == S_DOESNT_EXIST)
	      {
		continue;
	      }
	    else if (scan_code != S_SUCCESS)
	      {
		ASSERT_ERROR ();
		heap_scancache_end (&thread_ref, &scan_cache);
		heap_attrinfo_end (&thread_ref, &attr_info);
		return LC_CLASSNAME_ERROR;
	      }

	    error = heap_attrinfo_read_dbvalues (&thread_ref, &inst_oid, &recdes, &attr_info);
	    if (error != NO_ERROR)
	      {
		ASSERT_ERROR ();
		heap_scancache_end (&thread_ref, &scan_cache);
		heap_attrinfo_end (&thread_ref, &attr_info);
		return LC_CLASSNAME_ERROR;
	      }

	    for (i = 0, heap_value = attr_info.values; i < attr_info.num_values; i++, heap_value++)
	      {
		if (heap_value->attrid == CATCLS_USER_ATTR_IDX_NAME)
		  {
		    break;
		  }
	      }

	    if (i != attr_info.num_values)
	      {
		const char *user_name = NULL;
		char downcase_user_name[DB_MAX_USER_LENGTH] = { '\0' };
		char user_specified_name[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };

		user_name = db_get_string (&heap_value->dbvalue);
		intl_identifier_lower (user_name, downcase_user_name);
		snprintf (user_specified_name, DB_MAX_IDENTIFIER_LENGTH, "%s.%s", downcase_user_name, class_name_only);

		found = xlocator_find_class_oid (&thread_ref, user_specified_name, &class_oid, lock);
		if (found == LC_CLASSNAME_EXIST)
		  {
		    if (already_found)
		      {
			heap_scancache_end (&thread_ref, &scan_cache);
			heap_attrinfo_end (&thread_ref, &attr_info);
			return LC_CLASSNAME_DELETED;
		      }
		    else
		      {
			already_found = true;
			continue;
		      }
		  }
	      }
	  }
	else if (scan_code == S_END)
	  {
	    break;
	  }
	else
	  {
	    ASSERT_ERROR ();
	    heap_scancache_end (&thread_ref, &scan_cache);
	    heap_attrinfo_end (&thread_ref, &attr_info);
	    return LC_CLASSNAME_ERROR;
	  }
      }

    heap_scancache_end (&thread_ref, &scan_cache);
    heap_attrinfo_end (&thread_ref, &attr_info);

    if (already_found)
      {
	return LC_CLASSNAME_EXIST;
      }
    else
      {
	return LC_CLASSNAME_DELETED;
      }
#undef CATCLS_USER_ATTR_IDX_NAME
  }

  void
  server_class_installer::register_class_with_attributes (const char *class_name, class_command_spec_type *cmd_spec)
  {
    OID class_oid;
    recdes recdes;
    heap_scancache scancache;
    heap_cache_attrinfo attrinfo;
    cubthread::entry &thread_ref = cubthread::get_entry ();
    bool is_syntax_check_only = m_session.get_args ().syntax_check;
    cubmem::extensible_block eb;

    assert (m_clsid != NULL_CLASS_ID);
    OID_SET_NULL (&class_oid);

    if (m_session.is_failed ())
      {
	// return in case when class does not exists
	return;
      }

    // Make the classname lowercase
    to_lowercase_identifier (class_name, eb);

    const char *lower_case_class_name = eb.get_read_ptr ();

    // Check if we have to ignore this class.
    cubmem::heap_id sess_hid = m_session.get_heap_id ();
    if (is_class_ignored (lower_case_class_name))
      {
	load_str classname (sess_hid, lower_case_class_name);
	m_session.append_log_msg (LOADDB_MSG_IGNORED_CLASS, class_name);
	class_entry *cls_entry = load_new (sess_hid, class_entry, classname, m_clsid, true, sess_hid);
	if (cls_entry == nullptr)
	  {
	    throw std::bad_alloc ();
	  }
	m_session.get_class_registry ().register_ignored_class (cls_entry, m_clsid);
	return;
      }

    OID first_partition_oid = OID_INITIALIZER;
    LC_FIND_CLASSNAME found = locate_class (lower_case_class_name, class_oid, first_partition_oid);
    if (found == LC_CLASSNAME_ERROR)
      {
	// e.g. the BU lock could not be granted
	m_error_handler.on_failure_with_line (LOADDB_MSG_LOAD_FAIL);
	return;
      }

    if (found != LC_CLASSNAME_EXIST)
      {
	if (is_syntax_check_only)
	  {
	    // We must have the class installed already.
	    // This translates into a syntax error.
	    m_error_handler.on_error_with_line (LOADDB_MSG_UNKNOWN_CLASS, class_name);
	  }
	else
	  {
	    m_error_handler.on_failure_with_line (LOADDB_MSG_UNKNOWN_CLASS, class_name);
	  }
	return;
      }

    int error_code = heap_attrinfo_start (&thread_ref, &class_oid, -1, NULL, &attrinfo);
    assert (attrinfo.num_values != -1);
    if (error_code != NO_ERROR)
      {
	m_error_handler.on_failure_with_line (LOADDB_MSG_LOAD_FAIL);
	return;
      }
    struct attrinfo_guard
    {
      cubthread::entry &t;
      heap_cache_attrinfo &a;
      ~attrinfo_guard ()
      {
	heap_attrinfo_end (&t, &a);
      }
    } attr_guard { thread_ref, attrinfo };

    // Load workers borrow the session transaction's locks. For a partitioned class, acquire BU locks on its
    // partitions here, after the BU lock on the class itself (locate_class), since finish_line () routes its rows to
    // them. A partition has no partitions of its own, so nothing is locked here when it is loaded.
    if (attrinfo.last_classrepr->has_partition_info)
      {
	OR_PARTITION *parts = nullptr;
	int count = 0;
	error_code = heap_get_class_partitions (&thread_ref, &class_oid, &parts, &count);
	if (error_code == NO_ERROR)
	  {
	    for (int i = 0; i < count; ++i)
	      {
		if (lock_object (&thread_ref, &parts[i].class_oid, oid_Root_class_oid, BU_LOCK,
				 LK_UNCOND_LOCK) != LK_GRANTED)
		  {
		    error_code = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
		    break;
		  }
	      }
	  }
	heap_clear_partition_info (&thread_ref, parts, count);
	if (error_code != NO_ERROR)
	  {
	    m_error_handler.on_failure_with_line (LOADDB_MSG_LOAD_FAIL);
	    return;
	  }
      }

    heap_scancache_quick_start_root_hfid (&thread_ref, &scancache);
    struct scancache_guard
    {
      cubthread::entry &t;
      heap_scancache &s;
      ~scancache_guard ()
      {
	heap_scancache_end (&t, &s);
      }
    } scan_guard { thread_ref, scancache };
    SCAN_CODE scan_code = heap_get_class_record (&thread_ref, &class_oid, &recdes, &scancache, PEEK);
    if (scan_code != S_SUCCESS)
      {
	m_error_handler.on_failure_with_line (LOADDB_MSG_LOAD_FAIL);
	return;
      }

    int n_attributes = -1;
    or_attribute *or_attributes = NULL;
    attribute_type attr_type = cmd_spec != NULL ? cmd_spec->attr_type : LDR_ATTRIBUTE_DEFAULT;
    get_class_attributes (attrinfo, attr_type, or_attributes, &n_attributes);

    // sort attrib idxs by or_attrib.def_order
    // attrib_order[i] = the i-th element in or_attributes[:].def_order
    // or_attributes[:].def_order = [ 2, 0, 3, 10, 5] -> attrib_order = [ 1, 0, 2, 4, 3]
    load_vec<int> attrib_order (load_heap_id (), n_attributes);
    for (size_t i = 0; i < attrib_order.size (); ++i)
      {
	attrib_order[i] = i;
      }
    std::sort (attrib_order.begin (), attrib_order.end (), [or_attributes] (int a, int b)
    {
      return or_attributes[a].def_order < or_attributes[b].def_order;
    });

    // collect class attribute names
    load_map<load_str, or_attribute *> attr_map (load_heap_id ());
    load_vec<const attribute *> attributes (load_heap_id ());
    struct attributes_guard
    {
      cubmem::heap_id hid;
      load_vec<const attribute *> &attrs;
      bool owned = true;
      ~attributes_guard ()
      {
	if (owned)
	  {
	    for (const attribute *a : attrs)
	      {
		load_delete (hid, const_cast<attribute *> (a));
	      }
	  }
      }
    } attrs_guard { sess_hid, attributes };
    attributes.reserve ((std::size_t) n_attributes);

    for (std::size_t attr_index = 0; attr_index < (std::size_t) n_attributes; ++attr_index)
      {
	char *attr_name = NULL;
	int free_attr_name = 0;
	or_attribute *attr_repr = NULL;

	attr_repr = &or_attributes[attrib_order[attr_index]];

	error_code = or_get_attrname (&recdes, attr_repr->id, &attr_name, &free_attr_name);
	if (error_code != NO_ERROR)
	  {
	    m_error_handler.on_failure_with_line (LOADDB_MSG_LOAD_FAIL);
	    return;
	  }
	struct attr_name_guard
	{
	  cubthread::entry &t;
	  char *&p;
	  int free_flag;
	  ~attr_name_guard ()
	  {
	    if (p != NULL && free_flag == 1)
	      {
		db_private_free_and_init (&t, p);
	      }
	  }
	} name_guard { thread_ref, attr_name, free_attr_name };

	load_str attr_name_ (sess_hid, attr_name);
	if (cmd_spec == NULL)
	  {
	    // if attr_list is NULL then register attributes in default order
	    assert (attr_repr->domain != NULL);
	    const attribute *attr = load_new (sess_hid, attribute, attr_name_, attr_index, attr_repr);
	    if (attr == nullptr)
	      {
		throw std::bad_alloc ();
	      }

	    attributes.push_back (attr);
	  }
	else
	  {
	    attr_map.insert (std::make_pair (attr_name_, attr_repr));
	  }
      }

    // register attributes in specific order required by attr_list
    std::size_t attr_index = 0;
    string_type *str_attr = cmd_spec != NULL ? cmd_spec->attr_list : NULL;
    for (; str_attr != NULL; str_attr = str_attr->next, ++attr_index)
      {
	cubmem::extensible_block attr_eb;
	to_lowercase_identifier (str_attr->val, attr_eb);
	load_str attr_name_ (sess_hid, attr_eb.get_read_ptr ());

	auto found = attr_map.find (attr_name_);
	if (found == attr_map.end ())
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SM_ATTRIBUTE_NOT_FOUND, 1, attr_name_.c_str ());
	    m_error_handler.on_failure ();
	    return;
	  }

	or_attribute *attr_repr = found->second;

	assert (attr_repr != NULL && attr_repr->domain != NULL);
	const attribute *attr = load_new (sess_hid, attribute, attr_name_, attr_index, attr_repr);
	if (attr == nullptr)
	  {
	    throw std::bad_alloc ();
	  }

	attributes.push_back (attr);
	attr_map.erase (attr_name_);
      }

    // check missing non null attributes
    for (const std::pair<const load_str, or_attribute *> &attr : attr_map)
      {
	if (attr.second->is_notnull)
	  {
	    char class_attr[DB_MAX_IDENTIFIER_LENGTH * 2];

	    snprintf (class_attr, DB_MAX_IDENTIFIER_LENGTH * 2, "%s.%s", class_name, attr.first.c_str ());
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_ATTRIBUTE_CANT_BE_NULL, 1, class_attr);
	    m_error_handler.on_failure ();
	    return;
	  }
      }

    assert (std::is_sorted (attributes.begin (), attributes.end (), [] (const attribute * a, const attribute * b)
    {
      return a->get_index () < b->get_index ();
    }));
    // With --repartitioning the rows may be loaded into another class than the one of the name. Register the name of
    // that class: the client checks the authorization on it, and the messages name it.
    char *located_class_name = NULL;
    struct shmem_str_guard
    {
      char *&p;
      ~shmem_str_guard ()
      {
	if (p != NULL)
	  {
	    shmem_free_and_init (p);
	  }
      }
    } located_name_guard { located_class_name };
    if (m_session.get_args ().repartitioning
	&& heap_get_class_name (&thread_ref, &class_oid, &located_class_name) != NO_ERROR)
      {
	m_error_handler.on_failure_with_line (LOADDB_MSG_LOAD_FAIL);
	return;
      }
    m_session.get_class_registry ().register_class (located_class_name != NULL ? located_class_name :
	lower_case_class_name, m_clsid, class_oid, attributes, first_partition_oid);
    attrs_guard.owned = false;
  }

  void
  server_class_installer::get_class_attributes (heap_cache_attrinfo &attrinfo, attribute_type attr_type,
      or_attribute *&or_attributes, int *n_attributes)
  {
    *n_attributes = -1;
    switch (attr_type)
      {
      case LDR_ATTRIBUTE_CLASS:
	assert (false);
	or_attributes = attrinfo.last_classrepr->class_attrs;
	*n_attributes = attrinfo.last_classrepr->n_class_attrs;
	break;
      case LDR_ATTRIBUTE_SHARED:
	assert (false);
	or_attributes = attrinfo.last_classrepr->shared_attrs;
	*n_attributes = attrinfo.last_classrepr->n_shared_attrs;
	break;
      case LDR_ATTRIBUTE_ANY:
      case LDR_ATTRIBUTE_DEFAULT:
	or_attributes = attrinfo.last_classrepr->attributes;
	*n_attributes = attrinfo.last_classrepr->n_attributes;
	break;
      default:
	assert (false);
	break;
      }
    assert (*n_attributes >= 0);
  }

  bool
  server_class_installer::is_class_ignored (const char *classname)
  {
    if (IS_OLD_GLO_CLASS (classname))
      {
	return true;
      }

    const load_vec<load_str> &classes_ignored = m_session.get_args ().ignore_classes;
    bool is_ignored;
    cubmem::extensible_block eb;

    // Make the classname lowercase
    to_lowercase_identifier (classname, eb);

    load_str class_name (load_heap_id (), eb.get_ptr ());

    auto result = std::find (classes_ignored.begin (), classes_ignored.end (), class_name);

    is_ignored = (result != classes_ignored.end ());

    return is_ignored;
  }

  void
  server_class_installer::to_lowercase_identifier (const char *idname, cubmem::extensible_block &eb)
  {
    eb.extend_to (intl_identifier_lower_string_size (idname) + 1);

    // Make the string to be lower case and take into consideration all types of characters.
    intl_identifier_lower (idname, eb.get_ptr ());
  }

  server_object_loader::server_object_loader (session &session, error_handler &error_handler)
    : m_session (session)
    , m_error_handler (error_handler)
    , m_thread_ref (NULL)
    , m_clsid (NULL_CLASS_ID)
    , m_class_entry (NULL)
    , m_attrinfo_started (false)
    , m_attrinfo ()
    , m_db_values (load_heap_id ())
    , m_recdes_collected (load_heap_id ())
    , m_retained_bytes (0)
    , m_scancache_started (false)
    , m_scancache ()
    , m_pcontext ()
    , m_pcontext_loaded (false)
    , m_is_partitioned_class (false)
    , m_routes_internal_lobs (false)
    , m_has_internal_lobs (false)
    , m_first_partition_pos (-1)
    , m_buckets (load_heap_id ())
    , m_bucket_slots (0)
    , m_rows (0)
    , m_row_reported (false)
  {
    partition_init_pruning_context (&m_pcontext);
  }

  void
  server_object_loader::init (class_id clsid)
  {
    m_clsid = clsid;
    m_thread_ref = &cubthread::get_entry ();

    assert (m_class_entry == NULL);
    m_class_entry = m_session.get_class_registry ().get_class_entry (clsid);
    if (m_class_entry == NULL || m_class_entry->is_ignored ())
      {
	return;
      }

    const OID &class_oid = m_class_entry->get_class_oid ();

    if (!m_session.get_args ().syntax_check)
      {
	// When the class is a partition, the session holds BU on it but no lock on its partitioned class, so the
	// definition of the partitioned class is read again for every batch, into a private copy. While BU is held, the
	// definition of the class itself cannot change. A partitioned class is read the same way.
	int pruning_type = DB_NOT_PARTITIONED_CLASS;

	int error_code = partition_load_uncached_pruning_context (m_thread_ref, &class_oid, &pruning_type, &m_pcontext);
	if (error_code != NO_ERROR)
	  {
	    // Fail the session even if the error code is in the error control file: the batch is not started, so it
	    // would be skipped silently.
	    m_error_handler.on_error_with_line (LOADDB_MSG_LOAD_FAIL);
	    m_session.fail ();
	    return;
	  }

	m_pcontext_loaded = (pruning_type != DB_NOT_PARTITIONED_CLASS);
	m_is_partitioned_class = (pruning_type == DB_PARTITIONED_CLASS);

	// With --repartitioning, the rows of a partition of the object file are checked first against the partition
	// of the same name, if the partitioned class still has it.
	const OID &first_partition_oid = m_class_entry->get_first_partition_oid ();
	m_first_partition_pos = -1;
	if (m_is_partitioned_class && !OID_ISNULL (&first_partition_oid))
	  {
	    // m_pcontext.partitions[0] describes the partitioned class itself
	    for (int i = 0; i + 1 < m_pcontext.count; i++)
	      {
		if (OID_EQ (&m_pcontext.partitions[i + 1].class_oid, &first_partition_oid))
		  {
		    m_first_partition_pos = i;
		    break;
		  }
	      }
	  }
      }

    start_scancache (class_oid);
    start_attrinfo (class_oid);
    for (int i = 0; m_attrinfo_started && i < m_attrinfo.num_values; i++)
      {
	DB_TYPE type = m_attrinfo.values[i].last_attrepr->type;
	if (type == DB_TYPE_BLOB || type == DB_TYPE_CLOB)
	  {
	    m_has_internal_lobs = true;
	    break;
	  }
      }
    if (m_is_partitioned_class)
      {
	start_buckets ();
	m_routes_internal_lobs = m_has_internal_lobs;
      }

    // lock class when batch starts, check that the transaction has BU lock
    assert (lock_has_lock_on_object (&class_oid, oid_Root_class_oid, BU_LOCK));
  }

  void
  server_object_loader::destroy ()
  {
    stop_attrinfo ();
    stop_buckets ();
    stop_scancache ();

    m_recdes_collected.clear ();
    m_retained_bytes = 0;
    m_bucket_slots = 0;

    if (m_pcontext_loaded)
      {
	partition_clear_pruning_context (&m_pcontext);
	partition_init_pruning_context (&m_pcontext);
	m_pcontext_loaded = false;
      }
    m_is_partitioned_class = false;
    m_routes_internal_lobs = false;
    m_has_internal_lobs = false;
    m_first_partition_pos = -1;

    m_clsid = NULL_CLASS_ID;
    m_class_entry = NULL;
    m_thread_ref = NULL;
  }

  void
  server_object_loader::start_line (int object_id)
  {
    (void) object_id;

    /* A new row, nothing reported for it yet. report_value_error () keeps this. */
    m_row_reported = false;
    /* a literal named for the last row whose failure was never reported - the session had already failed */
    m_error_handler.clear_deferred_message ();
  }

  void
  server_object_loader::process_line (constant_type *cons)
  {
    if (m_session.is_failed ())
      {
	return;
      }

    if (m_session.get_args ().syntax_check)
      {
	++m_rows;
      }

    std::size_t attr_index = 0;
    std::size_t attr_size = m_class_entry->get_attributes_size ();

    if (cons != NULL && attr_size == 0)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_NO_CLASS_OR_NO_ATTRIBUTE, 0);
	m_error_handler.on_syntax_failure ();
	return;
      }

    for (constant_type *c = cons; c != NULL; c = c->next, attr_index++)
      {
	if (attr_index == attr_size)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_VALUE_OVERFLOW, 1, attr_index);
	    m_error_handler.on_syntax_failure ();
	    return;
	  }

	const attribute &attr = m_class_entry->get_attribute (attr_index);
	int error_code = process_constant (c, attr);
	if (error_code == NO_ERROR)
	  {
	    error_code = sink_heap (attr, get_attribute_db_value (attr_index));
	  }

	if (error_code != NO_ERROR && !report_value_error ())
	  {
	    return;
	  }
      }

    if (attr_index < attr_size)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_MISSING_ATTRIBUTES, 2, attr_size, attr_index);
	m_error_handler.on_syntax_failure ();
	return;
      }
  }

  /*
   * process_binary_line - load one row of a binary section
   *    row(in): the row, as the scanner took it out of the object file
   * Note:
   *    The counterpart of process_line () for a row unloaddb --data-format wrote. The columns of
   *    the row are taken in the order of the attributes, the way the constants of a text line are,
   *    and the errors are reported the same way.
   *
   *    A row that does not follow the layout of a binary section stops where the layout was lost:
   *    the columns behind that point cannot be told apart, so the row fails with that one error.
   */
  void
  server_object_loader::process_binary_line (const string_type *row)
  {
    if (m_session.is_failed ())
      {
	return;
      }

    if (m_session.get_args ().syntax_check)
      {
	++m_rows;
      }

    std::size_t attr_index = 0;
    std::size_t attr_size = m_class_entry->get_attributes_size ();
    binary_row_reader reader (row->val, row->size,
			      m_thread_ref->m_loaddb_driver->get_scanner ().get_format_version ());

    if (reader.has_more () && attr_size == 0)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_NO_CLASS_OR_NO_ATTRIBUTE, 0);
	m_error_handler.on_syntax_failure ();
	return;
      }

    for (; reader.has_more (); attr_index++)
      {
	binary_column col;

	if (attr_index == attr_size)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_VALUE_OVERFLOW, 1, attr_index);
	    m_error_handler.on_syntax_failure ();
	    return;
	  }

	int error_code = reader.next (col);
	if (error_code == NO_ERROR)
	  {
	    const attribute &attr = m_class_entry->get_attribute (attr_index);

	    error_code = process_binary_value (reader, col, attr);
	    if (error_code == NO_ERROR)
	      {
		error_code = sink_heap (attr, get_attribute_db_value (attr_index));
	      }
	  }

	if (error_code != NO_ERROR && !report_value_error ())
	  {
	    return;
	  }

	if (reader.is_corrupted ())
	  {
	    /* reported above, nothing behind it can be read */
	    return;
	  }
      }

    if (attr_index < attr_size)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_MISSING_ATTRIBUTES, 2, attr_size, attr_index);
	m_error_handler.on_syntax_failure ();
	return;
      }
  }

  /*
   * process_binary_value - build the value of an attribute from a column of a binary section row
   *    return: NO_ERROR or an error code
   *    reader(in/out): the row, a collection reads its elements from it
   *    col(in): the column
   *    attr(in): attribute being set
   * Note:
   *    The counterpart of process_generic_constant () and process_collection_constant ().
   */
  int
  server_object_loader::process_binary_value (binary_row_reader &reader, const binary_column &col,
      const attribute &attr)
  {
    db_value &db_val = get_attribute_db_value (attr.get_index ());

    int error_code = binary_to_db_value (reader, col, &attr, NULL, &db_val);
    if (error_code == ER_OBJ_ATTRIBUTE_CANT_BE_NULL)
      {
	/* name the class as well, as process_generic_constant () does */
	char class_attr[DB_MAX_IDENTIFIER_LENGTH * 2];

	snprintf (class_attr, DB_MAX_IDENTIFIER_LENGTH * 2, "%s.%s", m_class_entry->get_class_name (), attr.get_name ());
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 1, class_attr);
      }
    else if (error_code != NO_ERROR && er_errid () == NO_ERROR)
      {
	/* see process_generic_constant () */
	assert (false);
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      }

    return error_code;
  }

  void
  server_object_loader::finish_line ()
  {
    if (m_session.is_failed () || !m_scancache_started)
      {
	return;
      }
    if (!m_session.get_args ().syntax_check)
      {
	bool is_record_valid = true;
	bool is_rejected_after_prepare = false;
	heap_pending_record record;
	int partition_pos = -1;

	// a column the object file does not list is stored as NULL, not as its DEFAULT
	heap_attrinfo_bind_unset_to_null (&m_attrinfo);

	if (m_error_handler.current_line_has_error ())
	  {
	    is_record_valid = false;
	  }
	else if (m_routes_internal_lobs && choose_internal_lob_partition (record, partition_pos) != NO_ERROR)
	  {
	    m_error_handler.on_failure ();
	    is_record_valid = false;
	  }
	else if (prepare_record (record) != NO_ERROR)
	  {
	    m_error_handler.on_failure ();
	    is_record_valid = false;
	  }
	else if (m_is_partitioned_class)
	  {
	    // Choose the partition of the row, which also gives the record the representation id of that partition. A
	    // row of no partition fails with ER_PARTITION_NOT_EXIST, as an INSERT does. The partition key may be one of
	    // the record's out-of-row values, so it is read from the pending record.
	    RECDES recdes = record.get_recdes ();
	    const int lob_partition_pos = partition_pos;
	    if (partition_find_partition_for_load (&m_pcontext, &recdes, &record,
						   lob_partition_pos >= 0 ? lob_partition_pos : m_first_partition_pos,
						   &partition_pos) != NO_ERROR)
	      {
		m_error_handler.on_failure ();
		is_record_valid = false;
		is_rejected_after_prepare = true;
	      }
	    else if (lob_partition_pos >= 0 && partition_pos != lob_partition_pos)
	      {
		// the record's LOB values were stored in the file of another partition
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_WORK_FAILED, 0);
		m_error_handler.on_failure ();
		is_record_valid = false;
		is_rejected_after_prepare = true;
	      }
	  }
	else if (m_pcontext_loaded)
	  {
	    // A row loaded into a partition must belong to that partition. The partition key may be one of the
	    // record's out-of-row values, so the check reads them from the pending record.
	    RECDES recdes = record.get_recdes ();
	    const OID &class_oid = m_class_entry->get_class_oid ();
	    if (partition_check_record_for_partition (&m_pcontext, &class_oid, &recdes, &record) != NO_ERROR)
	      {
		m_error_handler.on_failure ();
		is_record_valid = false;
		is_rejected_after_prepare = true;
	      }
	  }

	if (m_session.is_failed ())
	  {
	    return;
	  }

	// A failure that is filtered by the error control file is not fatal; it marks the current line, and the mark
	// must be cleared so that the next line is not dropped as well.
	if (!is_record_valid)
	  {
	    m_error_handler.set_error_on_current_line (false);
	    // prepare_record () adopted the row's LOB slots; hand them back so the batch deletes the chains.
	    if (is_rejected_after_prepare
		&& m_session.internal_lob_release_record_slots (*m_thread_ref, &record.get_recdes ()) != NO_ERROR)
	      {
		m_error_handler.on_failure ();
		clear_db_values ();
		return;
	      }
	  }
	else
	  {
	    const std::size_t record_bytes = record.retained_bytes ();
	    load_vec<heap_pending_record> &queue =
		    m_is_partitioned_class ? m_buckets[partition_pos].records : m_recdes_collected;
	    const std::size_t capacity_before = queue.capacity ();
	    try
	      {
		queue.push_back (std::move (record));
	      }
	    catch (const std::bad_alloc &)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, record_bytes);
		m_error_handler.on_failure ();
		m_error_handler.set_error_on_current_line (false);
		clear_db_values ();
		return;
	      }
	    m_retained_bytes += record_bytes;
	    if (m_is_partitioned_class)
	      {
		m_bucket_slots += queue.capacity () - capacity_before;
	      }
	    /* Under HA a row's Internal LOB chains are published when the row is prepared, and the next row's
	     * preparation clears them. A row with OOS values finalized before it would log them as its own, so each
	     * row of a class with a BLOB or CLOB attribute is inserted alone, right after it is prepared. */
	    if (!HA_DISABLED () && m_has_internal_lobs)
	      {
		flush_records ();
	      }
	    // Bound the queue by both compact records and out-of-row payloads. The rows of a partitioned class are
	    // spread over the buckets of its partitions, so the slots of all their arrays are counted.
	    // A single large input may exceed the limit and is flushed immediately.
	    constexpr std::size_t retained_limit = 8 * 1024 * 1024;
	    const std::size_t queued = m_is_partitioned_class ? m_bucket_slots : m_recdes_collected.size ();
	    if (m_retained_bytes + queued * sizeof (heap_pending_record) >= retained_limit)
	      {
		flush_records ();
	      }
	  }
      }
    int64_t lineno = m_thread_ref->m_loaddb_driver->get_scanner ().lineno () + 1;
    m_session.stats_update_current_line (lineno);
    clear_db_values ();
  }

  /*
   * prepare_record - build the line's record; Internal LOB values are written while it is built
   *    return: NO_ERROR or the error
   * Note: the LOB values go to the LOB file of m_attrinfo's class, or of the partition choose_internal_lob_partition ()
   *       has set on the record.
   */
  int
  server_object_loader::prepare_record (heap_pending_record &record)
  {
    SCAN_CODE scan = heap_attrinfo_prepare_record (m_thread_ref, &m_attrinfo, nullptr, &record, false);

    return scan == S_SUCCESS ? NO_ERROR : ER_FAILED;
  }

  /*
   * choose_internal_lob_partition - choose the partition of the line's row before its record is built
   *    return: NO_ERROR or the error
   *    record(in/out): its Internal LOB values are to be stored in the LOB file of that partition
   *    partition_pos(out): position of the partition in m_pcontext
   * Note: in the LOB file of the partitioned class, they would go with a DROP of that class, e.g. after PROMOTE.
   */
  int
  server_object_loader::choose_internal_lob_partition (heap_pending_record &record, int &partition_pos)
  {
    // the record is built with the default of an attribute the line leaves out, the partition key too
    int error_code = heap_attrinfo_set_uninitialized_global (m_thread_ref, &m_attrinfo.inst_oid, NULL, &m_attrinfo);
    if (error_code == NO_ERROR)
      {
	error_code = partition_find_partition_for_load_attr_info (&m_pcontext, &m_attrinfo, &partition_pos);
      }
    if (error_code == NO_ERROR)
      {
	record.set_internal_lob_class (m_pcontext.partitions[partition_pos + 1].class_oid);
      }
    return error_code;
  }

  void
  server_object_loader::flush_records ()
  {
    // First check if we have any errors set.
    if (m_session.is_failed ())
      {
	return;
      }

    if (m_session.get_args ().syntax_check)
      {
	// Safeguard as we do not need to insert any records during syntax check.
	assert (m_recdes_collected.empty () && m_bucket_slots == 0);
	return;
      }

    // Add the classname to the scancache.
    if (m_class_entry != NULL)
      {
	m_scancache.node.classname = m_class_entry->get_class_name ();
      }

    if (!m_is_partitioned_class)
      {
	insert_records (m_scancache, m_recdes_collected);
      }
    else
      {
	// Each partition is loaded as an ordinary class, with the scan cache of its bucket.
	const std::size_t rows_before = m_rows;
	for (partition_bucket &bucket : m_buckets)
	  {
	    if (bucket.records.empty ())
	      {
		continue;
	      }

	    if (!bucket.scancache_started)
	      {
		if (heap_scancache_start_modify (m_thread_ref, &bucket.scancache, &bucket.hfid, &bucket.class_oid,
						 MULTI_ROW_INSERT, NULL) != NO_ERROR)
		  {
		    m_error_handler.on_failure ();
		    return;
		  }
		bucket.scancache_started = true;
	      }

	    insert_records (bucket.scancache, bucket.records);
	    if (m_session.is_failed ())
	      {
		return;
	      }
	    // Free the array of the emptied bucket: kept, the arrays of the partitions that sorted input fills one after
	    // another would add up past the limit (finish_line ()).
	    load_vec<heap_pending_record> (load_heap_id ()).swap (bucket.records);
	  }
	m_bucket_slots = 0;

	// An INSERT into a partitioned class also marks the class itself as modified, for the query cache
	// (locator_insert_force ()); the partitions are marked by the inserts.
	if (m_rows != rows_before && !QFILE_IS_LIST_CACHE_DISABLED)
	  {
	    qmgr_add_modified_class (m_thread_ref, &m_class_entry->get_class_oid ());
	  }
      }

    if (!m_session.is_failed ())
      {
	m_retained_bytes = 0;
      }
  }

  /*
   * insert_records - insert the collected records of one class
   *    scancache(in/out): scan cache started for the class, whose heap the records go to
   *    records(in/out): the records; cleared when they are inserted or skipped
   * Note:
   *    A failure that is not filtered fails the session, and leaves the records.
   */
  void
  server_object_loader::insert_records (heap_scancache &scancache, load_vec<heap_pending_record> &records)
  {
    int force_count = 0;
    // The destination is fixed: the heap of the class of the scan cache. A partition is loaded as an ordinary class,
    // since finish_line () has already checked that each row belongs to it, or has routed it there.
    int pruning_type = DB_NOT_PARTITIONED_CLASS;
    int op_type = MULTI_ROW_INSERT;
    bool insert_errors_filtered = false;
    OID dummy_oid;
    bool has_BU_lock = lock_has_lock_on_object (&scancache.node.class_oid, oid_Root_class_oid, BU_LOCK);
    // loaddb has already verified the foreign keys; skip re-checking them at force time.
    int force_flags = LC_FORCE_FLAG_DONT_CHECK_FK | (has_BU_lock ? LC_FORCE_FLAG_HAS_BU_LOCK : LC_FORCE_FLAG_NONE);

    if (records.empty ())
      {
	// Nothing to flush.
	return;
      }

    // A filtered error must skip only the row that raised it. locator_multi_insert_force () inserts the batch in one
    // system operation, so a filtered error raised there would discard every row of the batch. Any filtered error
    // can be raised during an insert (a unique violation, a function index that fails on a value, ...), so insert one
    // row at a time whenever an error is filtered.
    insert_errors_filtered = !m_session.get_args ().m_ignored_errors.empty ();

    /* The locator_multi_insert_force() sometimes creates the data page-based log record instead of the record-based log record. In HA, it means that the replication log cannot have an accurate LSA for each insert by loaddb. */
    if (insert_errors_filtered || !HA_DISABLED ())
      {
	// Insert one row per system operation, so that a row failed with a filtered error is rolled back alone.
	// With MULTI_ROW_INSERT, the unique stats of a rolled back row would stay in the scan cache and be applied when
	// the scan cache ends. Use SINGLE_ROW_INSERT when errors are filtered, so that its unique stats roll back with it.
	const int row_op_type = insert_errors_filtered ? SINGLE_ROW_INSERT : op_type;
	for (size_t i = 0; i < records.size (); i++)
	  {
	    log_sysop_start (m_thread_ref);
	    RECDES local_record = records[i].get_recdes ();
	    int error_code = locator_insert_force (m_thread_ref, &scancache.node.hfid, &scancache.node.class_oid,
						   &dummy_oid, &local_record, true, row_op_type, &scancache, &force_count,
						   pruning_type, NULL, NULL, UPDATE_INPLACE_NONE, NULL, force_flags,
						   false, &records[i]);
	    if (error_code != NO_ERROR)
	      {
		ASSERT_ERROR ();
		(void) heap_oos_begin_insert_publication (m_thread_ref);
		m_error_handler.on_failure ();
		log_sysop_abort (m_thread_ref);

		if (m_session.is_failed ())
		  {
		    // Error was not filtered, we abort everything.
		    return;
		  }

		// Error was filtered so we can continue.
		m_error_handler.set_error_on_current_line (false);
		if (m_session.internal_lob_release_record_slots (*m_thread_ref, &local_record) != NO_ERROR)
		  {
		    m_error_handler.on_failure ();
		    return;
		  }
		continue;
	      }

	    // We attach to outer and we continue.
	    log_sysop_attach_to_outer (m_thread_ref);
	    ++m_rows;
	  }
	records.clear ();
      }
    else
      {
	log_sysop_start (m_thread_ref);
	int error_code = locator_multi_insert_force (m_thread_ref, &scancache.node.hfid, &scancache.node.class_oid,
			 records, true, op_type, &scancache, &force_count, pruning_type, NULL, NULL,
			 UPDATE_INPLACE_NONE, true);
	if (error_code != NO_ERROR)
	  {
	    ASSERT_ERROR ();
	    (void) heap_oos_begin_insert_publication (m_thread_ref);
	    m_error_handler.on_failure ();
	    log_sysop_abort (m_thread_ref);
	    return;
	  }
	else
	  {
	    log_sysop_attach_to_outer (m_thread_ref);
	    m_rows += records.size ();
	    records.clear ();
	  }
      }
  }

  std::size_t
  server_object_loader::get_rows_number ()
  {
    return m_rows;
  }

  int
  server_object_loader::sink_heap (const attribute &attr, db_value &val)
  {
    return heap_attrinfo_set (&m_class_entry->get_class_oid (), attr.get_repr_id (), &val, &m_attrinfo);
  }

  /*
   * report_value_error - report the error a value or a collection element has just failed with
   *    return: true when the rest of the line is still to be checked, false when the load has failed
   * Note:
   *    An error the session has already failed on was reported where it happened - an object
   *    reference, or an element process_collection_constant () reported before returning to
   *    process_line (); reporting it again prints the message twice.
   *
   *    Reading on is for one case only: an error --error-control-file ignores. Nothing is
   *    said about it and the line is dropped in finish_line () either way, but an error the
   *    file does not ignore may still come later in the line, and that one has to fail the
   *    load whichever of the two came first. SA does the same.
   *
   *    An error that was reported ends the line, as it always has. --syntax-check reports
   *    without failing the session, so it is asked about separately; it also means the row
   *    is counted as failed, which the summary counts per row rather than per value.
   */
  bool
  server_object_loader::report_value_error ()
  {
    if (m_session.is_failed () || m_row_reported)
      {
	return false;
      }

    m_error_handler.on_syntax_failure ();

    if (m_session.is_failed ())
      {
	return false;
      }

    if (m_session.get_args ().syntax_check)
      {
	/*
	 * It was reported without failing the load. Remember it: an element
	 * process_collection_constant () reported comes back here through
	 * process_line (), and reporting it again would say it twice and count the
	 * row twice.
	 */
	m_row_reported = true;
	return false;
      }

    return true;
  }

  int
  server_object_loader::process_constant (constant_type *cons, const attribute &attr)
  {
    string_type *str = NULL;
    int error_code = NO_ERROR;

    switch (cons->type)
      {
      case LDR_NULL:
      case LDR_INT:
      case LDR_FLOAT:
      case LDR_DOUBLE:
      case LDR_NUMERIC:
      case LDR_DATE:
      case LDR_TIME:
      case LDR_TIMESTAMP:
      case LDR_TIMESTAMPLTZ:
      case LDR_TIMESTAMPTZ:
      case LDR_DATETIME:
      case LDR_DATETIMELTZ:
      case LDR_DATETIMETZ:
      case LDR_STR:
      case LDR_BSTR:
      case LDR_XSTR:
      case LDR_ELO_INT:
      case LDR_ELO_EXT:
      case LDR_MONETARY:
	error_code = process_generic_constant (cons, attr, false);
	break;

      case LDR_INTERNAL_LOB_REF:
	error_code = process_internal_lob_constant (cons, attr);
	break;

      case LDR_COLLECTION:
	error_code = process_collection_constant (reinterpret_cast<constant_type *> (cons->val), attr);
	break;

      case LDR_SYS_USER:
      case LDR_SYS_CLASS:
      {
	const char *class_name;
	str = reinterpret_cast<string_type *> (cons->val);

	if (str != NULL && str->val != NULL)
	  {
	    class_name = str->val;
	  }
	else
	  {
	    class_name = cons->type == LDR_SYS_USER ? CT_USER_NAME : "*system class*";
	  }

	error_code = ER_FAILED;
	m_error_handler.on_error_with_line (LOADDB_MSG_UNAUTHORIZED_CLASS, class_name);
      }
      break;

      case LDR_OID:
      case LDR_CLASS_OID:
	// Object References and Class Object Reference are not supported by server loaddb implementation
	error_code = ER_FAILED;
	m_error_handler.on_failure_with_line (LOADDB_MSG_OID_NOT_SUPPORTED);
	break;

      default:
	error_code = ER_FAILED;
	break;
      }

    return error_code;
  }

  /*
   * conv_func_for - pick the conversion for this token
   *    return: conversion function
   *    cons(in): the token
   *    attr(in): attribute being set. For an element this is the collection attribute
   *    is_element(in): true when the token is a collection element
   * Note:
   *    is_element says whether the token is a collection element rather than the attribute itself.
   *    An element is converted to the literal's natural type and cast by the collection,
   *    so it must not be looked up by attribute domain.
   */
  static conv_func &
  conv_func_for (const constant_type *cons, const attribute &attr, bool is_element)
  {
    if (is_element)
      {
	return get_elem_conv_func (cons->type);
      }

    return get_conv_func (cons->type, attr.get_domain ().type->get_id ());
  }

  int
  server_object_loader::process_generic_constant (constant_type *cons, const attribute &attr, bool is_element)
  {
    text_token tok (cons);

    db_value &db_val = get_attribute_db_value (attr.get_index ());
    conv_func &func = conv_func_for (cons, attr, is_element);

    int error_code = func (tok.text (), tok.size (), &attr, &db_val);
    if (error_code == NO_ERROR && !is_element)
      {
	/*
	 * A conversion that succeeded can still have built a null - the empty string is
	 * one under oracle_style_empty_string - and a NOT NULL column cannot take it.
	 * Not for an element: the constraint belongs to the column, not to what the
	 * collection holds.
	 */
	error_code = check_not_null (&attr, &db_val);
      }

    if (error_code == ER_DATE_CONVERSION && cons->type != LDR_STR)
      {
	/*
	 * Name the token, not the column. The file said "this is a date" and the date
	 * is the thing that would not parse, so the attribute domain names the wrong
	 * end of it: a collection attribute would call the element a set, and a
	 * DATETIME column would call a date literal a datetime. The standalone loader
	 * names the token here and this is the same answer.
	 *
	 * Not for a string. It is cast into the date column, not parsed as a date the
	 * file declared, and the standalone loader says only the cast's own error for it.
	 *
	 * Held, not said: report_value_error () says it with the error, or drops it with
	 * an error --error-control-file ignores.
	 */
	m_error_handler.defer_date_time_conversion_error (tok.text (), pr_type_name (get_token_db_type (cons->type)));
      }
    else if (error_code == ER_OBJ_ATTRIBUTE_CANT_BE_NULL)
      {
	char class_attr[DB_MAX_IDENTIFIER_LENGTH * 2];

	snprintf (class_attr, DB_MAX_IDENTIFIER_LENGTH * 2, "%s.%s", m_class_entry->get_class_name (), attr.get_name ());
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 1, class_attr);
      }
    else if (error_code != NO_ERROR && er_errid () == NO_ERROR)
      {
	/*
	 * A converter that returns a code without saying it leaves er_errid () empty,
	 * and that is what the reporting reads: is_last_error_filtered () asks
	 * er_errid (), and log_error_message () builds the text from er_msg (). The row
	 * fails with nothing written against it and the load still ends a success. Say
	 * something, so a converter that forgets fails loudly rather than silently.
	 */
	assert (false);
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      }

    return error_code;
  }

  int
  server_object_loader::process_internal_lob_constant (constant_type *cons, const attribute &attr)
  {
    string_type *str = reinterpret_cast<string_type *> (cons->val);
    const tp_domain &domain = attr.get_domain ();
    DB_TYPE expected_type = domain.type->get_id ();
    char token_type;
    char expected_token_type;
    DB_BIGINT max_length = domain.precision;
    db_value &db_val = get_attribute_db_value (attr.get_index ());

    if (str == NULL || str->val == NULL || str->size < 3 || str->val[1] != '|'
	|| (expected_type != DB_TYPE_BLOB && expected_type != DB_TYPE_CLOB))
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_DOMAIN_MISMATCH, 4, attr.get_name (),
		m_class_entry->get_class_name (), "BLOB/CLOB", domain.type->get_name ());
	return ER_LDR_DOMAIN_MISMATCH;
      }

    token_type = str->val[0];
    expected_token_type = (expected_type == DB_TYPE_BLOB) ? 'B' : 'C';
    if (token_type != expected_token_type)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_DOMAIN_CONFLICT, 1, attr.get_name ());
	return ER_OBJ_DOMAIN_CONFLICT;
      }

    if (m_session.get_args ().syntax_check)
      {
	/* the check-only client sends no payload (split ()): the reference carries its sidecar key, not a slot */
	db_make_null (&db_val);
	return NO_ERROR;
      }

    return m_session.internal_lob_payload_make_value (*m_thread_ref, m_clsid, str->val + 2, str->size - 2,
	   expected_type, max_length, &db_val);
  }

  int
  server_object_loader::process_collection_constant (constant_type *cons, const attribute &attr)
  {
    int error_code = NO_ERROR;
    const tp_domain &domain = attr.get_domain ();

    if (!TP_IS_SET_TYPE (domain.type->get_id ()))
      {
	error_code = ER_LDR_DOMAIN_MISMATCH;
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 4, attr.get_name (), m_class_entry->get_class_name (),
		pr_type_name (DB_TYPE_SET), domain.type->get_name ());

	return error_code;
      }

    DB_COLLECTION *set = set_create_with_domain (const_cast<tp_domain *> (&domain), 0);
    if (set == NULL)
      {
	error_code = er_errid ();
	assert (error_code != NO_ERROR);

	return error_code;
      }

    db_value &db_val = get_attribute_db_value (attr.get_index ());
    for (constant_type *c = cons; c != NULL; c = c->next)
      {
	switch (c->type)
	  {
	  case LDR_COLLECTION:
	    error_code = ER_LDR_NESTED_SET;
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
	    break;

	  case LDR_OID:
	  case LDR_CLASS_OID:
	    // Object References and Class Object Reference are not supported by server loaddb implementation
	    error_code = ER_FAILED;
	    m_error_handler.on_failure_with_line (LOADDB_MSG_OID_NOT_SUPPORTED);
	    break;

	  default:
	    error_code = process_generic_constant (c, attr, true);
	    break;
	  }

	if (error_code == NO_ERROR)
	  {
	    error_code = cast_elem_to_set_domain (domain.setdomain, &db_val);
	  }

	if (error_code == NO_ERROR)
	  {
	    // add element to the set (db_val will be cloned, so it is safe to reuse same variable)
	    error_code = set_add_element (set, &db_val);
	  }

	/* The element was cloned into the collection, so release whatever the conversion allocated before
	 * the next element overwrites the slot. */
	db_value_clear (&db_val);

	if (error_code != NO_ERROR)
	  {
	    /* Report the element's error here, while the collection still has elements to check. */
	    if (!report_value_error ())
	      {
		set_free (set);
		return error_code;
	      }

	    error_code = NO_ERROR;
	  }
      }

    /* An element left out above was reported, and finish_line () drops the line it is on. */
    db_make_collection (&db_val, set);

    return error_code;
  }

  void
  server_object_loader::clear_db_values ()
  {
    size_t n_values = m_db_values.size ();
    if (m_attrinfo.num_values > 0 && m_attrinfo.num_values < (int) m_db_values.size ())
      {
	n_values = (size_t) m_attrinfo.num_values;
      }

    for (size_t i = 0; i < n_values; ++i)
      {
	db_value_clear (&m_db_values[i]);
      }

    heap_attrinfo_clear_dbvalues (&m_attrinfo);
  }

  /*
   * get_attribute_db_value - the slot this attribute's value is built in
   *    return: the slot, created if this is the first value for it
   *    attr_index(in): index of the attribute on the line
   * Note:
   *    The slots are not claimed in order. A value that fails before it reaches its
   *    slot - a collection on a column that is not a collection, refused by
   *    process_collection_constant () before it builds anything - leaves that slot
   *    unclaimed, and process_line () goes on checking the rest of the line, so the
   *    next value asks for a slot past the end. Grow to the index asked for rather
   *    than by one.
   */
  db_value &
  server_object_loader::get_attribute_db_value (size_t attr_index)
  {
    if (attr_index >= m_db_values.size ())
      {
	m_db_values.resize (attr_index + 1);
      }

    return m_db_values[attr_index];
  }

  void
  server_object_loader::start_scancache (const OID &class_oid)
  {
    hfid hfid;

    int error_code = heap_get_class_hfid (m_thread_ref, &class_oid, &hfid, NULL);
    if (error_code != NO_ERROR)
      {
	m_error_handler.on_failure_with_line (LOADDB_MSG_LOAD_FAIL);
	return;
      }

    error_code = heap_scancache_start_modify (m_thread_ref, &m_scancache, &hfid, &class_oid, MULTI_ROW_INSERT, NULL);
    if (error_code != NO_ERROR)
      {
	m_error_handler.on_failure_with_line (LOADDB_MSG_LOAD_FAIL);
	return;
      }

    m_scancache_started = true;
  }

  void
  server_object_loader::stop_scancache ()
  {
    if (!m_scancache_started)
      {
	return;
      }

    end_scancache (m_scancache, m_class_entry->get_class_oid ());
    m_scancache_started = false;
  }

  /*
   * end_scancache - apply the unique statistics a scan cache collected and end it
   *    scancache(in/out): the scan cache
   *    class_oid(in): the class it was started for, for the error of a unique violation
   */
  void
  server_object_loader::end_scancache (heap_scancache &scancache, const OID &class_oid)
  {
    if (scancache.m_index_stats != NULL)
      {
	for (const auto &it : scancache.m_index_stats->get_map ())
	  {
	    if (!it.second.is_unique ())
	      {
		// We need to throw an error here and abort the load.
		BTREE_SET_UNIQUE_VIOLATION_ERROR (thread_get_thread_entry_info (), NULL, NULL, &class_oid, &it.first, NULL);
		m_error_handler.on_failure ();
		break;
	      }

	    int error = logtb_tran_update_unique_stats (thread_get_thread_entry_info (), it.first, it.second, true);
	    if (error != NO_ERROR)
	      {
		ASSERT_ERROR ();
		m_error_handler.on_failure ();
	      }
	  }
      }

    heap_scancache_end_modify (m_thread_ref, &scancache);
  }

  /*
   * start_buckets - prepare one bucket for each partition of the partitioned class being loaded
   * Note:
   *    The scan cache of a bucket is started when its first rows are inserted (flush_records), so that a batch does
   *    not start one for each of many partitions it has no rows for.
   */
  void
  server_object_loader::start_buckets ()
  {
    assert (m_is_partitioned_class && m_pcontext_loaded && m_buckets.empty ());

    const int count = m_pcontext.count - 1;
    try
      {
	m_buckets.resize (count);
      }
    catch (const std::bad_alloc &)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, count * sizeof (partition_bucket));
	m_error_handler.on_error_with_line (LOADDB_MSG_LOAD_FAIL);
	m_session.fail ();
	return;
      }

    for (int i = 0; i < count; i++)
      {
	const OR_PARTITION &partition = m_pcontext.partitions[i + 1];
	COPY_OID (&m_buckets[i].class_oid, &partition.class_oid);
	HFID_COPY (&m_buckets[i].hfid, &partition.class_hfid);
	m_buckets[i].scancache_started = false;
      }
  }

  void
  server_object_loader::stop_buckets ()
  {
    for (partition_bucket &bucket : m_buckets)
      {
	if (bucket.scancache_started)
	  {
	    end_scancache (bucket.scancache, bucket.class_oid);
	    bucket.scancache_started = false;
	  }
      }
    m_buckets.clear ();
  }

  void
  server_object_loader::start_attrinfo (const OID &class_oid)
  {
    int error_code = heap_attrinfo_start (m_thread_ref, &class_oid, -1, NULL, &m_attrinfo);
    if (error_code != NO_ERROR)
      {
	m_error_handler.on_failure_with_line (LOADDB_MSG_LOAD_FAIL);
	return;
      }

    m_attrinfo_started = true;
  }

  void
  server_object_loader::stop_attrinfo ()
  {
    if (!m_attrinfo_started)
      {
	return;
      }

    heap_attrinfo_end (m_thread_ref, &m_attrinfo);
    m_attrinfo_started = false;
  }

} // namespace cubload
