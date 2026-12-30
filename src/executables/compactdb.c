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
 * compactdb.c: utility that compacts a database
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <assert.h>

#include "porting.h"
#include "dbtype.h"
#include "load_object.h"
#include "db.h"
#include "locator_cl.h"
#include "locator_sr.h"
#include "schema_manager.h"
#include "heap_file.h"
#include "system_catalog.h"
#include "object_accessor.h"
#include "set_object.h"
#include "btree.h"
#include "message_catalog.h"
#include "network_interface_cl.h"
#include "server_interface.h"
#include "system_parameter.h"
#include "utility.h"
#include "authenticate.h"
#include "transaction_cl.h"
#include "execute_schema.h"

#include "dbtype.h"
#include "thread_manager.hpp"

static int class_objects = 0;
static int total_objects = 0;
static int failed_objects = 0;
static int failed_classes = 0;

static int compactdb_start (bool verbose_flag, char *input_filename, char **input_class_name, int input_class_length);
static void process_class (THREAD_ENTRY * thread_p, DB_OBJECT * class_, bool verbose_flag);
static int process_object (THREAD_ENTRY * thread_p, DESC_OBJ * desc_obj, OID * obj_oid, bool verbose_flag);
static int process_set (THREAD_ENTRY * thread_p, DB_SET * set);
static int process_value (THREAD_ENTRY * thread_p, DB_VALUE * value);
static DB_OBJECT *is_class (OID * obj_oid, OID * class_oid);
static int disk_update_instance (THREAD_ENTRY * thread_p, MOP classop, DESC_OBJ * obj, OID * oid);
static void compact_usage (const char *argv0);
static int object_exists (THREAD_ENTRY * thread_p, const OID * oid, bool * const exists);
static MOP *get_referring_class_mops (int *num_mops);
static int get_classes_of_deleted_references (THREAD_ENTRY * thread_p, MOP * const class_mops, const int num_class_mops,
					      OID ** class_oids, int *num_class_oids);
static int add_classes_of_deleted_references (THREAD_ENTRY * thread_p, DB_VALUE * value, OID ** class_oids,
					      int *num_class_oids, int *size_class_oids);
static int add_class_of_deleted_object (THREAD_ENTRY * thread_p, const OID * oid, OID ** class_oids,
					int *num_class_oids, int *size_class_oids);
static bool has_dropped_class (MOP * const mops, const int num_mops, const OID * const class_oids,
			       const int num_class_oids);
static void remove_processed_class_mops (MOP * const mops, int *num_mops, MOP * const processed_mops,
					 const int num_processed_mops);
static bool domain_can_hold_object (const TP_DOMAIN * domain);
static int can_reclaim_class_addresses (MOP class_mop, SM_CLASS * class_, MOP * const referring_mops,
					const int num_referring_mops, const OID * const referenced_class_oids,
					const int num_referenced_class_oids, const bool check_instance_attributes,
					bool * const any_class_can_be_referenced, bool * const can_reclaim);

extern int get_class_mops (char **class_names, int num_class, MOP ** class_list, int *num_class_list);
extern int get_class_mops_from_file (const char *input_filename, MOP ** class_list, int *num_class_mops);
extern int class_instances_can_be_referenced (MOP mop, MOP parent_mop, bool * const class_can_be_referenced,
					      bool * const any_class_can_be_referenced, MOP * const all_mops,
					      const int num_mops);

/*
 * compact_usage() - print an usage of the backup-utility
 *   return: void
 *   exec_name(in): a name of this application
 */
static void
compact_usage (const char *argv0)
{
  const char *exec_name;

  exec_name = basename ((char *) argv0);
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
  printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, 60), exec_name);
}

/*
 * compactdb - compactdb main routine
 *    return: 0 if successful, error code otherwise
 *    arg(in): a map of command line arguments
 */
int
compactdb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  const char *exec_name = arg->command_name;
  int error;
  int status = 0;
  const char *database_name;
  bool verbose_flag = 0;
  char *input_filename = NULL;
  char **tables = NULL;
  int table_size = 0;
  int i = 0;

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  verbose_flag = utility_get_option_bool_value (arg_map, COMPACT_VERBOSE_S);

  if (database_name == NULL || database_name[0] == '\0' || utility_get_option_string_table_size (arg_map) < 1)
    {
      compact_usage (arg->argv0);
      return ER_GENERIC_ERROR;
    }

  input_filename = utility_get_option_string_value (arg_map, COMPACT_INPUT_CLASS_FILE_S, 0);

  table_size = utility_get_option_string_table_size (arg_map);
  if (table_size > 1 && input_filename != NULL)
    {
      compact_usage (arg->argv0);
      return ER_GENERIC_ERROR;
    }
  else if (table_size > 1)
    {
      tables = (char **) malloc (sizeof (char *) * (table_size - 1));
      if (tables == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_FAILURE));
	  return ER_GENERIC_ERROR;
	}

      for (i = 1; i < table_size; i++)
	{
	  tables[i - 1] = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, i);
	}
    }

  AU_DISABLE_PASSWORDS ();
  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  if ((error = db_login ("DBA", NULL)) || (error = db_restart (arg->argv0, TRUE, database_name)))
    {
      PRINT_AND_LOG_ERR_MSG ("%s: %s\n\n", exec_name, db_error_string (3));
      status = error;
    }
  else
    {
      status = compactdb_start (verbose_flag, input_filename, tables, table_size - 1);
      /* failed objects alone leave no error: compactdb_start () logs their count */
      if (status != 0 && er_errid () != NO_ERROR)
	{
	  util_log_write_errstr ("%s\n", db_error_string (3));
	}
      if ((error = db_shutdown ()))
	{
	  PRINT_AND_LOG_ERR_MSG ("%s: %s\n", exec_name, db_error_string (3));
	  status = error;
	}
    }
  return status;
}

/*
 * compactdb_start - compact database
 *    return: 0 if successful, error code otherwise
 *    verbose_flag(in)
 */
static int
compactdb_start (bool verbose_flag, char *input_filename, char **input_class_names, int input_class_length)
{
  LIST_MOPS *class_table = NULL;
  int i;
  MOBJ object = NULL;
  HFID *hfid = NULL;
  int status = 0;
  THREAD_ENTRY *thread_p = NULL;
  MOP *class_mops = NULL;
  int num_class_mops = 0;
  bool skip_phase3 = false;
  bool check_instance_attributes = false;
  bool any_class_can_be_referenced = false;
  bool can_reclaim = false;
  MOP *referring_mops = NULL;
  int num_referring_mops = 0;
  OID *referenced_class_oids = NULL;
  int num_referenced_class_oids = 0;
  bool skip_reclaim = false;
  bool dropped_class_referenced = false;
  int commit_error = NO_ERROR;

  /*
   * Build class name table
   */

  if (prm_get_integer_value (PRM_ID_COMPACTDB_PAGE_RECLAIM_ONLY) != 2)
    {
      if (input_filename && input_class_names && input_class_length > 0)
	{
	  return ER_FAILED;
	}

      if (input_class_names && input_class_length > 0)
	{
	  status = get_class_mops (input_class_names, input_class_length, &class_mops, &num_class_mops);
	  if (status != NO_ERROR)
	    {
	      goto clean;
	    }
	  skip_phase3 = true;
	}
      else if (input_filename)
	{
	  status = get_class_mops_from_file (input_filename, &class_mops, &num_class_mops);
	  if (status != NO_ERROR)
	    {
	      goto clean;
	    }
	  skip_phase3 = true;
	}
      else
	{
	  class_table = locator_get_all_mops (sm_Root_class_mop, DB_FETCH_QUERY_READ, NULL);
	  if (class_table == NULL)
	    {
	      goto clean;	/* error */
	    }
	  num_class_mops = class_table->num;
	  class_mops = class_table->mops;
	}
    }

  /* pass 3 also uses the thread entry, so get it before the jumps that skip pass 1 or pass 2 */
  thread_p = thread_get_thread_entry_info ();

  if (prm_get_integer_value (PRM_ID_COMPACTDB_PAGE_RECLAIM_ONLY) == 2)
    {
      goto phase3;
    }

  /*
   * A deleted object address can be reclaimed only if every reference to the object has been set to NULL. Pass 1
   * never processes the values stored in the class objects (shared and class attributes, and default values). Do not
   * reclaim the addresses of a class with a deleted instance that such a value refers to. Find them before pass 1,
   * which sets to NULL the OID of the MOP of a deleted object, and the MOP is shared by the values in the classes.
   */
  referring_mops = get_referring_class_mops (&num_referring_mops);
  if (referring_mops == NULL
      || get_classes_of_deleted_references (thread_p, referring_mops, num_referring_mops, &referenced_class_oids,
					    &num_referenced_class_oids) != NO_ERROR)
    {
      /* the addresses are not reclaimed */
      PRINT_AND_LOG_ERR_MSG ("%s\n", er_msg ());
      status = 1;
      er_clear ();
      skip_reclaim = true;
    }
  else
    {
      /* the heap file of a dropped class keeps its objects until pass 3 destroys the file */
      dropped_class_referenced =
	has_dropped_class (referring_mops, num_referring_mops, referenced_class_oids, num_referenced_class_oids);
    }

  if (prm_get_integer_value (PRM_ID_COMPACTDB_PAGE_RECLAIM_ONLY) == 1)
    {
      goto phase2;
    }

  if (verbose_flag)
    {
      printf ("%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_PASS1));
    }

  /*
   * Dump the object definitions
   */
  for (i = 0; i < num_class_mops; i++)
    {
      if (!WS_IS_DELETED (class_mops[i]) && class_mops[i] != sm_Root_class_mop)
	{
	  process_class (thread_p, class_mops[i], verbose_flag);
	}
    }

  commit_error = db_commit_transaction ();
  if (commit_error != NO_ERROR)
    {
      /* The references that were set to NULL come back, so the objects that they refer to must keep their addresses.
       * Any error counts, not only a rollback by the server: a BEFORE COMMIT trigger that rejects the commit leaves the
       * transaction uncommitted too. The error of an AFTER COMMIT trigger comes after the commit, but it cannot be told
       * from the others, and then the space is only not reclaimed. */
      PRINT_AND_LOG_ERR_MSG ("%s\n", er_msg ());
      (void) db_abort_transaction ();
      er_clear ();
      skip_reclaim = true;
    }

  if (failed_objects != 0 || failed_classes != 0 || commit_error != NO_ERROR)
    {
      if (failed_objects != 0)
	{
	  /* the objects of a failed class are not counted, and the error has been printed in process_class () */
	  printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_FAILED),
		  total_objects - failed_objects, total_objects);
	  util_log_write_errstr (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB,
						 COMPACTDB_MSG_FAILED), total_objects - failed_objects, total_objects);
	}
      status = 1;
      /*
       * A row that was not read or rewritten can still reference a deleted object, for example a row that would need
       * REC_BIGONE (CBRD-27924). Pass 2 would make the address of that object reusable, so that the reference
       * would point to the next object stored there. Skip pass 2, and in pass 3 keep the files of dropped classes.
       */
      if (verbose_flag)
	{
	  printf ("%s",
		  msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_RECLAIM_SKIPPED));
	}
      util_log_write_errstr ("%s",
			     msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB,
					     COMPACTDB_MSG_RECLAIM_SKIPPED));
      goto phase3;
    }
  else
    {
      if (verbose_flag)
	{
	  printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_PROCESSED),
		  total_objects);
	}
    }

phase2:
  if (verbose_flag)
    {
      printf ("\n");
      printf ("%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_PASS2));
    }

  if (skip_reclaim)
    {
      goto phase3;
    }

  /*
   * Pass 1 processes only the instances of the given classes, and none if it is skipped. Then do not reclaim the
   * addresses of a class whose instances can be referenced from the instances that were not processed, which is
   * decided by the attribute domains.
   */
  check_instance_attributes = (skip_phase3 || prm_get_integer_value (PRM_ID_COMPACTDB_PAGE_RECLAIM_ONLY) == 1);
  if (skip_phase3 && prm_get_integer_value (PRM_ID_COMPACTDB_PAGE_RECLAIM_ONLY) != 1)
    {
      remove_processed_class_mops (referring_mops, &num_referring_mops, class_mops, num_class_mops);
    }

  for (i = 0; i < num_class_mops; i++)
    {
      ws_find (class_mops[i], &object);
      if (object == NULL)
	{
	  continue;
	}

      if (verbose_flag)
	{
	  printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_CLASS),
		  sm_ch_name (object));
	}
      hfid = sm_ch_heap (object);
      if (hfid->vfid.fileid == NULL_FILEID)
	{
	  continue;
	}
      if (prm_get_integer_value (PRM_ID_COMPACTDB_PAGE_RECLAIM_ONLY) == 1
	  && !(((SM_CLASS *) object)->flags & SM_CLASSFLAG_REUSE_OID))
	{
	  /* pass 1 did not set the references to deleted objects to NULL, so only the addresses of a class that no
	   * reference can point to (REUSE_OID) are reclaimed */
	  continue;
	}

      if (dropped_class_referenced && class_mops[i] == sm_Root_class_mop)
	{
	  /* pass 3 keeps the heap file of the dropped class, and its pages still hold the OID of that class. Do not let
	   * a new class take the OID. */
	  continue;
	}

      if (can_reclaim_class_addresses (class_mops[i], (SM_CLASS *) object, referring_mops, num_referring_mops,
				       referenced_class_oids, num_referenced_class_oids, check_instance_attributes,
				       &any_class_can_be_referenced, &can_reclaim) != NO_ERROR)
	{
	  /* the addresses are not reclaimed */
	  PRINT_AND_LOG_ERR_MSG ("%s\n", er_msg ());
	  status = 1;
	  er_clear ();
	  continue;
	}
      if (!can_reclaim)
	{
	  continue;
	}
      (void) heap_reclaim_addresses (hfid);

    }

phase3:
  if (referring_mops != NULL)
    {
      free_and_init (referring_mops);
    }
  if (referenced_class_oids != NULL)
    {
      free_and_init (referenced_class_oids);
    }

  if (skip_phase3)
    {
      goto clean;
    }

  if (verbose_flag)
    {
      printf ("\n");
      printf ("%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_PASS3));
    }

  catalog_reclaim_space (thread_p);
  if (db_commit_transaction () == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      status = 1;
      goto clean;
    }

  /* As for pass 2: the files of dropped classes hold the objects that a row that failed in pass 1 can still
   * reference, and so can a value stored in a class object if those values were not checked (skip_reclaim) or if one
   * of them refers to such an object (dropped_class_referenced). Only the destruction by compactdb itself is
   * deferred: a later CREATE TABLE can still reuse a kept heap file (file_tracker_reuse_heap), as it can reuse any
   * marked-deleted heap file. If compactdb_page_reclaim_only is 1, the references in the rows are not checked; if it
   * is 2, the values in the class objects are not checked either. */
  if (failed_objects == 0 && failed_classes == 0 && !skip_reclaim && !dropped_class_referenced)
    {
      if (file_tracker_reclaim_marked_deleted (thread_p) != NO_ERROR)
	{
	  /* how to handle error? */
	  ASSERT_ERROR ();
	  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	}
      if (db_commit_transaction () == ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  status = 1;
	}
    }
  else if (dropped_class_referenced && failed_objects == 0 && failed_classes == 0 && !skip_reclaim)
    {
      /* it is not an error, but the space is not reclaimed until the value is changed */
      if (verbose_flag)
	{
	  printf ("%s",
		  msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB,
				  COMPACTDB_MSG_DROPPED_CLASS_REFERENCED));
	}
      util_log_write_warnstr ("%s",
			      msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB,
					      COMPACTDB_MSG_DROPPED_CLASS_REFERENCED));
    }

  /*
   * Cleanup
   */
clean:
  if (class_table)
    {
      locator_free_list_mops (class_table);
    }
  else
    {
      if (class_mops)
	{
	  for (i = 0; i < num_class_mops; i++)
	    {
	      class_mops[i] = NULL;
	    }

	  free_and_init (class_mops);
	}
    }

  return status;
}


/*
 * get_referring_class_mops - get the classes whose attributes can refer to the instances to reclaim
 *    return: the array of the class mops (free it with free_and_init), or NULL on error
 *    num_mops(out): the number of the class mops
 *
 * Note: the root class and the deleted classes are excluded, as they have no attributes to check.
 */
static MOP *
get_referring_class_mops (int *num_mops)
{
  LIST_MOPS *class_table;
  MOP *mops;
  int i;

  *num_mops = 0;

  class_table = locator_get_all_mops (sm_Root_class_mop, DB_FETCH_QUERY_READ, NULL);
  if (class_table == NULL)
    {
      return NULL;
    }

  mops = (MOP *) malloc (sizeof (MOP) * (class_table->num + 1));
  if (mops == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (MOP) * (class_table->num + 1));
      locator_free_list_mops (class_table);
      return NULL;
    }

  for (i = 0; i < class_table->num; i++)
    {
      if (class_table->mops[i] != sm_Root_class_mop && !WS_IS_DELETED (class_table->mops[i]))
	{
	  mops[(*num_mops)++] = class_table->mops[i];
	}
    }

  locator_free_list_mops (class_table);

  return mops;
}

/*
 * has_dropped_class - determine whether a class of the deleted objects is dropped
 *    return: true if a class in class_oids is not in mops
 *    mops(in): all the classes except the root class (see get_referring_class_mops)
 *    num_mops(in): the number of classes in mops
 *    class_oids(in): the classes of the deleted objects (see get_classes_of_deleted_references)
 *    num_class_oids(in): the number of classes in class_oids
 */
static bool
has_dropped_class (MOP * const mops, const int num_mops, const OID * const class_oids, const int num_class_oids)
{
  int i, j;

  for (i = 0; i < num_class_oids; i++)
    {
      if (OID_EQ (&class_oids[i], WS_OID (sm_Root_class_mop)))
	{
	  /* the deleted object is a class object */
	  continue;
	}

      for (j = 0; j < num_mops; j++)
	{
	  if (OID_EQ (&class_oids[i], WS_OID (mops[j])))
	    {
	      break;
	    }
	}
      if (j == num_mops)
	{
	  return true;
	}
    }

  return false;
}

/*
 * remove_processed_class_mops - remove the classes that pass 1 has processed from the classes to check by domain
 *    return: void
 *    mops(in/out): the classes whose attributes can refer to the instances to reclaim
 *    num_mops(in/out): the number of classes in mops
 *    processed_mops(in): the classes whose instances pass 1 has processed without a failure
 *    num_processed_mops(in): the number of classes in processed_mops
 *
 * Note: no instance of a processed class refers to a deleted object any more, and the values stored in the class
 *       objects are checked by get_classes_of_deleted_references ().
 */
static void
remove_processed_class_mops (MOP * const mops, int *num_mops, MOP * const processed_mops, const int num_processed_mops)
{
  int num_kept = 0;
  int i, j;

  for (i = 0; i < *num_mops; i++)
    {
      for (j = 0; j < num_processed_mops; j++)
	{
	  if (mops[i] == processed_mops[j])
	    {
	      break;
	    }
	}
      if (j == num_processed_mops)
	{
	  mops[num_kept++] = mops[i];
	}
    }

  *num_mops = num_kept;
}

/*
 * object_exists - determine whether an object exists
 *    return: NO_ERROR or error code
 *    oid(in): the object
 *    exists(out): true if the object exists
 */
static int
object_exists (THREAD_ENTRY * thread_p, const OID * oid, bool * const exists)
{
  SCAN_CODE scan_code;
  HEAP_SCANCACHE scan_cache;
  int error_code = NO_ERROR;

  *exists = true;

  heap_scancache_quick_start (&scan_cache);
  scan_cache.mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
  /* existence probe: recdes is NULL, so no record body is consumed (CBRD-26847) */
  scan_code =
    heap_get_visible_version (thread_p, oid, NULL, NULL, &scan_cache, PEEK, NULL_CHN,
			      HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  heap_scancache_end (thread_p, &scan_cache);

  if (scan_code == S_ERROR)
    {
      ASSERT_ERROR_AND_SET (error_code);
    }
  else if (scan_code != S_SUCCESS)
    {
      /* No visible version: clear the error that the read may set. */
      er_clear ();
      *exists = false;
    }

  return error_code;
}

/*
 * get_classes_of_deleted_references - get the classes of the deleted objects referenced by the values stored in the
 *				       class objects
 *    return: NO_ERROR or error code
 *    class_mops(in): the classes to check
 *    num_class_mops(in): the number of classes in class_mops
 *    class_oids(out): the classes of the deleted objects (free it with free_and_init)
 *    num_class_oids(out): the number of classes in class_oids
 *
 * Note: the value check, unlike the domain check, does not depend on the schema changes after the value is stored.
 */
static int
get_classes_of_deleted_references (THREAD_ENTRY * thread_p, MOP * const class_mops, const int num_class_mops,
				   OID ** class_oids, int *num_class_oids)
{
  SM_CLASS *class_;
  SM_ATTRIBUTE *attributes[3];
  SM_ATTRIBUTE *att;
  int size_class_oids = 0;
  int i, j;
  int error_code = NO_ERROR;

  *class_oids = NULL;
  *num_class_oids = 0;

  for (i = 0; i < num_class_mops; i++)
    {
      class_ = (SM_CLASS *) locator_fetch_class (class_mops[i], DB_FETCH_READ);
      if (class_ == NULL)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  goto error_exit;
	}

      attributes[0] = class_->attributes;
      attributes[1] = class_->shared;
      attributes[2] = class_->class_attributes;
      for (j = 0; j < 3; j++)
	{
	  for (att = attributes[j]; att != NULL; att = (SM_ATTRIBUTE *) att->header.next)
	    {
	      error_code =
		add_classes_of_deleted_references (thread_p, &att->default_value.value, class_oids, num_class_oids,
						   &size_class_oids);
	      if (error_code != NO_ERROR)
		{
		  goto error_exit;
		}
	      error_code =
		add_classes_of_deleted_references (thread_p, &att->default_value.original_value, class_oids,
						   num_class_oids, &size_class_oids);
	      if (error_code != NO_ERROR)
		{
		  goto error_exit;
		}
	    }
	}
    }

  return NO_ERROR;

error_exit:
  if (*class_oids != NULL)
    {
      free_and_init (*class_oids);
    }
  *num_class_oids = 0;

  return error_code;
}

/*
 * add_classes_of_deleted_references - add the classes of the deleted objects referenced by a value
 *    return: NO_ERROR or error code
 *    value(in): the value to check
 *    class_oids(in/out): the classes of the deleted objects
 *    num_class_oids(in/out): the number of classes in class_oids
 *    size_class_oids(in/out): the allocated number of classes of class_oids
 */
static int
add_classes_of_deleted_references (THREAD_ENTRY * thread_p, DB_VALUE * value, OID ** class_oids, int *num_class_oids,
				   int *size_class_oids)
{
  OID *ref_oid;
  SET_ITERATOR *it;
  DB_VALUE *element_value;
  int error_code = NO_ERROR;

  switch (DB_VALUE_TYPE (value))
    {
    case DB_TYPE_OID:
    case DB_TYPE_OBJECT:
      if (DB_VALUE_TYPE (value) == DB_TYPE_OID)
	{
	  ref_oid = db_get_oid (value);
	}
      else
	{
	  if (db_get_object (value) == NULL)
	    {
	      break;
	    }
	  ref_oid = WS_OID (db_get_object (value));
	}

      if (OID_ISNULL (ref_oid) || OID_ISTEMP (ref_oid))
	{
	  break;
	}

      error_code = add_class_of_deleted_object (thread_p, ref_oid, class_oids, num_class_oids, size_class_oids);
      break;

    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
      if (db_get_set (value) == NULL)
	{
	  break;
	}

      it = set_iterate (db_get_set (value));
      if (it == NULL)
	{
	  /* the set is not checked; do not reclaim the addresses */
	  ASSERT_ERROR_AND_SET (error_code);
	  break;
	}
      while ((element_value = set_iterator_value (it)) != NULL)
	{
	  error_code =
	    add_classes_of_deleted_references (thread_p, element_value, class_oids, num_class_oids, size_class_oids);
	  if (error_code != NO_ERROR)
	    {
	      break;
	    }
	  set_iterator_next (it);
	}
      set_iterator_free (it);
      break;

    default:
      /* a value stored in a class does not hold an object reference in the other types (DB_TYPE_VOBJ for a view) */
      break;
    }

  return error_code;
}

/*
 * add_class_of_deleted_object - add the class whose heap holds the address of an object if the object is deleted
 *    return: NO_ERROR or error code
 *    oid(in): the referenced object
 *    class_oids(in/out): the classes of the deleted objects
 *    num_class_oids(in/out): the number of classes in class_oids
 *    size_class_oids(in/out): the allocated number of classes of class_oids
 *
 * Note: if the page of the address is not a heap page, no heap can reclaim the address, so no class is added.
 */
static int
add_class_of_deleted_object (THREAD_ENTRY * thread_p, const OID * oid, OID ** class_oids, int *num_class_oids,
			     int *size_class_oids)
{
  VPID vpid;
  PAGE_PTR pgptr = NULL;
  OID class_oid;
  OID *new_class_oids;
  DISK_ISVALID valid;
  bool exists = true;
  int i;
  int error_code = NO_ERROR;

  valid = HEAP_ISVALID_OID (thread_p, oid);
  if (valid == DISK_ERROR)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }
  else if (valid != DISK_VALID)
    {
      return NO_ERROR;
    }

  VPID_GET_FROM_OID (&vpid, oid);
  pgptr = pgbuf_fix (thread_p, &vpid, OLD_PAGE_MAYBE_DEALLOCATED, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  if (pgptr == NULL)
    {
      ASSERT_ERROR_AND_SET (error_code);
      if (error_code == ER_PB_BAD_PAGEID)
	{
	  /* the page is deallocated */
	  er_clear ();
	  return NO_ERROR;
	}
      return error_code;
    }

  if (pgbuf_get_page_ptype (thread_p, pgptr) != PAGE_HEAP)
    {
      pgbuf_unfix_and_init (thread_p, pgptr);
      return NO_ERROR;
    }

  error_code = heap_get_class_oid_from_page (thread_p, pgptr, &class_oid);
  pgbuf_unfix_and_init (thread_p, pgptr);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  /* the page is a heap page, so the read does not fix a deallocated page */
  error_code = object_exists (thread_p, oid, &exists);
  if (error_code != NO_ERROR || exists)
    {
      return error_code;
    }

  for (i = 0; i < *num_class_oids; i++)
    {
      if (OID_EQ (&(*class_oids)[i], &class_oid))
	{
	  return NO_ERROR;
	}
    }

  if (*num_class_oids == *size_class_oids)
    {
      new_class_oids = (OID *) realloc (*class_oids, sizeof (OID) * (*size_class_oids + 16));
      if (new_class_oids == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  sizeof (OID) * (*size_class_oids + 16));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      *class_oids = new_class_oids;
      *size_class_oids += 16;
    }

  COPY_OID (&(*class_oids)[(*num_class_oids)++], &class_oid);

  return NO_ERROR;
}

/*
 * can_reclaim_class_addresses - determine whether the addresses of the deleted instances of a class can be reclaimed
 *    return: NO_ERROR or error code
 *    class_mop(in): the class whose addresses are reclaimed
 *    class_(in): the class object of class_mop
 *    referring_mops(in): the classes whose attributes can refer to the instances (see get_referring_class_mops)
 *    num_referring_mops(in): the number of classes in referring_mops
 *    referenced_class_oids(in): the classes of the deleted objects referenced by the values stored in the classes
 *    num_referenced_class_oids(in): the number of classes in referenced_class_oids
 *    check_instance_attributes(in): true if pass 1 has not set to NULL the references held by all the instances
 *    any_class_can_be_referenced(in/out): true if an attribute domain is OBJECT without a class
 *    can_reclaim(out): true if no reference to a deleted instance of the class can remain
 */
static int
can_reclaim_class_addresses (MOP class_mop, SM_CLASS * class_, MOP * const referring_mops,
			     const int num_referring_mops, const OID * const referenced_class_oids,
			     const int num_referenced_class_oids, const bool check_instance_attributes,
			     bool * const any_class_can_be_referenced, bool * const can_reclaim)
{
  MOP parent_mop = NULL;
  bool class_can_be_referenced = false;
  int i;
  int error_code = NO_ERROR;

  *can_reclaim = false;

  for (i = 0; i < num_referenced_class_oids; i++)
    {
      if (OID_EQ (&referenced_class_oids[i], WS_OID (class_mop)))
	{
	  /* a value stored in a class refers to a deleted instance of the class */
	  return NO_ERROR;
	}
    }

  if (class_mop == sm_Root_class_mop)
    {
      /* the heap of the root class holds the class objects; reclaim it as before */
      *can_reclaim = true;
      return NO_ERROR;
    }

  if (class_->flags & SM_CLASSFLAG_REUSE_OID)
    {
      /* no attribute can refer to the instances of a reusable OID class */
      *can_reclaim = true;
      return NO_ERROR;
    }

  if (!check_instance_attributes)
    {
      /* pass 1 has set to NULL the references held by the instances, and the values in the classes are checked */
      *can_reclaim = true;
      return NO_ERROR;
    }

  if (class_->flags & SM_CLASSFLAG_SYSTEM)
    {
      /* the instances of system classes are referenced by the instances of system classes, which are not checked */
      return NO_ERROR;
    }

  if (*any_class_can_be_referenced)
    {
      /* some attribute can refer to the instances of any class */
      return NO_ERROR;
    }

  if (num_referring_mops == 0)
    {
      *can_reclaim = true;
      return NO_ERROR;
    }

  if (class_->partition != NULL)
    {
      /* a reference to the partitioned class can point to an instance of its partition */
      error_code = do_get_partition_parent (class_mop, &parent_mop);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }

  error_code =
    class_instances_can_be_referenced (class_mop, parent_mop, &class_can_be_referenced, any_class_can_be_referenced,
				       referring_mops, num_referring_mops);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  *can_reclaim = (!class_can_be_referenced && !*any_class_can_be_referenced);

  return NO_ERROR;
}

/*
 * process_class - dump objects for given class
 *    return: void
 *    cl_no(in): class table index
 *    verbose_flag(in)
 */
static void
process_class (THREAD_ENTRY * thread_p, DB_OBJECT * class_, bool verbose_flag)
{
  int i = 0;
  SM_CLASS *class_ptr;
  LC_COPYAREA *fetch_area;	/* Area where objects are received */
  HFID *hfid;
  OID *class_oid;
  OID last_oid;
  LOCK lock = S_LOCK;		/* Lock to acquire for the above purpose */
  int nobjects, nfetched;
  LC_COPYAREA_MANYOBJS *mobjs;	/* Describe multiple objects in area */
  LC_COPYAREA_ONEOBJ *obj;	/* Describe on object in area */
  RECDES recdes;		/* Record descriptor */
  DESC_OBJ *desc_obj;		/* The object described by obj */
  int class_failed_objects;	/* failed_objects before this class */
  int class_failed_classes;	/* failed_classes before this class */

  class_objects = 0;
  class_failed_objects = failed_objects;
  class_failed_classes = failed_classes;

  /* Get the class data */
  ws_find (class_, (MOBJ *) (&class_ptr));
  if (class_ptr == NULL)
    {
      return;
    }

  class_oid = ws_oid (class_);

  if (verbose_flag)
    {
      printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_CLASS),
	      sm_ch_name ((MOBJ) class_ptr));
    }

#if defined(CUBRID_DEBUG)
  printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_OID), class_oid->volid,
	  class_oid->pageid, class_oid->slotid);
#endif

  /* Find the heap where the instances are stored */
  hfid = sm_ch_heap ((MOBJ) class_ptr);
  if (hfid->vfid.fileid == NULL_FILEID)
    {
      if (verbose_flag)
	{
	  printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_INSTANCES), 0);
	}
      return;
    }

  /* Flush all the instances */

  if (locator_flush_all_instances (class_, DONT_DECACHE) != NO_ERROR)
    {
      /* the instances are not processed */
      PRINT_AND_LOG_ERR_MSG ("%s\n", er_msg ());
      failed_classes++;
      er_clear ();
      if (verbose_flag)
	{
	  printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_INSTANCES), 0);
	}
      return;
    }

  nobjects = 0;
  nfetched = -1;
  OID_SET_NULL (&last_oid);

  /* Now start fetching all the instances */
  desc_obj = make_desc_obj (class_ptr, -1);
  while (nobjects != nfetched)
    {
      /* Fetch the stored record: an OOS-backed attribute stays its inline stub (DESC_OOS_KEEP_STUB), so its payload
       * is not read; the server rewrites the row from the stored record (disk_update_instance ()). */
      if (locator_fetch_all (hfid, &lock, LC_FETCH_MVCC_VERSION, class_oid, &nobjects, &nfetched, &last_oid,
			     &fetch_area, 1, -1, -1, 0, true) == NO_ERROR)
	{
	  if (fetch_area != NULL)
	    {
	      mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (fetch_area);
	      obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (mobjs);

	      for (i = 0; i < mobjs->num_objs; i++)
		{
		  class_objects++;
		  total_objects++;
		  LC_RECDES_TO_GET_ONEOBJ (fetch_area, obj, &recdes);
		  /* desc_disk_to_obj sets the flag only for a row in an old representation */
		  desc_obj->updated_flag = 0;
		  if (desc_disk_to_obj (class_, class_ptr, &recdes, desc_obj, DESC_OOS_KEEP_STUB) == NO_ERROR)
		    {
		      if (process_object (thread_p, desc_obj, &obj->oid, verbose_flag) != NO_ERROR)
			{
			  /* the object is not updated; clear the error, or desc_disk_to_obj () fails the next objects */
			  failed_objects++;
			  er_clear ();
			}
		    }
		  else
		    {
		      /* the object is not read; clear the error, or desc_disk_to_obj () fails the next objects */
		      failed_objects++;
		      er_clear ();
		    }

		  obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);
		}
	      locator_free_copy_area (fetch_area);
	    }
	  else
	    {
	      /* No more objects */
	      break;
	    }
	}
      else
	{
	  /* the remaining instances are not processed */
	  PRINT_AND_LOG_ERR_MSG ("%s\n", er_msg ());
	  failed_classes++;
	  er_clear ();
	  break;
	}
    }
  desc_free (desc_obj);

  /*
   * Now that the class has been processed, we can reclaim space in the catalog
   * and the schema.
   * Might be able to ignore failed objects here if we're sure that's
   * indicative of a corrupted object.
   */
  if (failed_objects == class_failed_objects && failed_classes == class_failed_classes)
    {
      /* every object of this class is in the last representation; a failure in another class does not matter */
      if (catalog_drop_old_representations (thread_p, class_oid) == NO_ERROR)
	{
	  (void) sm_destroy_representations (class_);
	}
    }
  /* else, should have some sort of warning message ? */

  if (verbose_flag)
    printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_INSTANCES), class_objects);

}

/*
 * domain_can_hold_object - determine whether a value of a domain can hold a reference to an object
 *    return: true if it can
 *    domain(in): the domain, or the list of the element domains of a collection
 */
static bool
domain_can_hold_object (const TP_DOMAIN * domain)
{
  for (; domain != NULL; domain = domain->next)
    {
      switch (TP_DOMAIN_TYPE (domain))
	{
	case DB_TYPE_OBJECT:
	case DB_TYPE_OID:
	case DB_TYPE_VOBJ:
	case DB_TYPE_NULL:
	case DB_TYPE_VARIABLE:
	  return true;

	case DB_TYPE_SET:
	case DB_TYPE_MULTISET:
	case DB_TYPE_SEQUENCE:
	  /* a collection without element domains holds elements of any type */
	  if (domain->setdomain == NULL || domain_can_hold_object (domain->setdomain))
	    {
	      return true;
	    }
	  break;

	default:
	  break;
	}
    }

  return false;
}

/*
 * process_object - process one object. update instance if needed
 *    return: NO_ERROR, or the error of a value that could not be processed (the object is not updated)
 *    desc_obj(in): object data
 *    obj_oid(in): object oid
 *    recdes(in): record descriptor
 *    verbose_flag(in)
 */
static int
process_object (THREAD_ENTRY * thread_p, DESC_OBJ * desc_obj, OID * obj_oid, bool verbose_flag)
{
  SM_CLASS *class_ptr;
  SM_ATTRIBUTE *attribute;
  DB_VALUE *value;
  OID *class_oid;
  int v = 0;
  int update_flag = 0;
  bool check_oos_collection = false;
  int result;

  class_ptr = desc_obj->class_;
  class_oid = ws_oid (desc_obj->classop);

#if defined(CUBRID_DEBUG)
  printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_OID), obj_oid->volid,
	  obj_oid->pageid, obj_oid->slotid);
#endif

  attribute = class_ptr->attributes;
  while (attribute)
    {
      if (desc_obj->oos_stub_valid != NULL && desc_obj->oos_stub_valid[v]
	  && TP_IS_SET_TYPE (attribute->type->get_id ()) && domain_can_hold_object (attribute->domain))
	{
	  /* the collection is stored in OOS and was not read here, so its references are checked by the server */
	  check_oos_collection = true;
	}
      value = &desc_obj->values[v++];
      result = process_value (thread_p, value);
      if (result < 0)
	{
	  return result;
	}
      update_flag += result;
      attribute = (SM_ATTRIBUTE *) attribute->header.next;
    }

  if ((desc_obj->updated_flag) || (update_flag) || check_oos_collection)
    {
      /* the server does not write a row that has no reference to change and is in the last representation */
      if (verbose_flag && ((desc_obj->updated_flag) || (update_flag)))
	{
	  printf ("%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_UPDATING));
	}
      if (disk_update_instance (thread_p, desc_obj->classop, desc_obj, obj_oid) == 0)
	{
	  /* the row keeps its representation, so process_class must not drop the old representations */
	  failed_objects++;
	}
    }

  return NO_ERROR;
}


/*
 * process_value - process one value
 *    return: the number of references set to NULL (the object should be updated if it is not 0), or an error code
 *    value(in): the value to process
 */
static int
process_value (THREAD_ENTRY * thread_p, DB_VALUE * value)
{
  int return_value = 0;

  switch (DB_VALUE_TYPE (value))
    {
    case DB_TYPE_OID:
    case DB_TYPE_OBJECT:
      {
	OID *ref_oid;
	bool exists = true;

	if (DB_VALUE_TYPE (value) == DB_TYPE_OID)
	  {
	    ref_oid = db_get_oid (value);
	  }
	else
	  {
	    ref_oid = WS_OID (db_get_object (value));
	  }

	if (OID_ISNULL (ref_oid))
	  {
	    break;
	  }

#if defined(CUBRID_DEBUG)
	printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_REFOID), ref_oid->volid,
		ref_oid->pageid, ref_oid->slotid, ref_class_oid.volid, ref_class_oid.pageid, ref_class_oid.slotid);
#endif

	return_value = object_exists (thread_p, ref_oid, &exists);
	if (return_value != NO_ERROR)
	  {
	    /* The referenced object could not be read. Keep the reference. */
	    break;
	  }
	else if (!exists)
	  {
	    /* Set NULL link. */
	    OID_SET_NULL (ref_oid);
	    return_value = 1;
	    break;
	  }

	/* No updates */
	break;
      }

    case DB_TYPE_POINTER:
    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
      {
	return_value = process_set (thread_p, db_get_set (value));
	break;
      }

    case DB_TYPE_NULL:
    case DB_TYPE_BFILE:
    case DB_TYPE_CFILE:
    default:
      break;
    }

  return return_value;
}


/*
 * process_set - process one set
 *    return: the number of references set to NULL, or an error code
 *    set(in): the set to process
 */
static int
process_set (THREAD_ENTRY * thread_p, DB_SET * set)
{
  SET_ITERATOR *it;
  DB_VALUE *element_value;
  int return_value = 0;
  int error_code;

  it = set_iterate (set);
  if (it == NULL)
    {
      /* the references in the set are not set to NULL; count the object as failed */
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }
  while ((element_value = set_iterator_value (it)) != NULL)
    {
      error_code = process_value (thread_p, element_value);
      if (error_code > 0)
	{
	  return_value += error_code;
	}
      else if (error_code != NO_ERROR)
	{
	  set_iterator_free (it);
	  return error_code;
	}
      set_iterator_next (it);
    }
  set_iterator_free (it);

  return return_value;
}


/*
 * is_class - determine whether the object is actually a class.
 *    return: return the MOP of the object, otherwise NULL
 *    obj_oid(in): the object oid
 *    class_oid(in): the class oid
 */
static DB_OBJECT *
is_class (OID * obj_oid, OID * class_oid)
{
  if (OID_EQ (class_oid, WS_OID (sm_Root_class_mop)))
    {
      return ws_mop (obj_oid, NULL);
    }
  return NULL;
}

/*
 * disk_update_instance - rewrite an object instance in the last representation of its class
 *    return: 1 if the instance was rewritten, 0 on error
 *    thread_p(in): thread entry
 *    classop(in): class object
 *    obj(in): object instance
 *    oid(in): oid
 *
 * Note: The server lays out the row from the stored record, as for an UPDATE, so OOS placement and the REC_BIGONE
 *       rejection apply (CBRD-27924). A reference to a deleted object is set to NULL there, as here.
 */
static int
disk_update_instance (THREAD_ENTRY * thread_p, MOP classop, DESC_OBJ * obj, OID * oid)
{
  HFID *hfid;

  assert (oid != NULL);

  hfid = sm_ch_heap ((MOBJ) (obj->class_));
  if (HFID_IS_NULL (hfid))
    {
      printf ("%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_NO_HEAP));
      return (0);
    }

  if (boot_compact_rewrite_instance (hfid, WS_OID (classop), oid) != NO_ERROR)
    {
      printf ("%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_CANT_UPDATE));
      printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_OID), oid->volid,
	      oid->pageid, oid->slotid);
      printf ("%s\n", er_msg ());
      util_log_write_errstr ("%d|%d|%d: %s\n", oid->volid, oid->pageid, oid->slotid, er_msg ());
      /* the row is skipped: a pending error would fail the next row (desc_disk_to_obj checks er_errid ()) */
      er_clear ();
      return (0);
    }

  return 1;
}
