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
#include "schema_manager.h"
#include "object_accessor.h"
#include "set_object.h"
#include "message_catalog.h"
#include "network_interface_cl.h"
#include "server_interface.h"
#include "system_parameter.h"
#include "utility.h"
#include "authenticate.h"
#include "transaction_cl.h"
#include "execute_schema.h"
#include "object_primitive.h"

int get_class_mops (char **class_names, int num_class, MOP ** class_list, int *num_class_list);
int get_class_mops_from_file (const char *input_filename, MOP ** class_list, int *num_class_mops);
int class_instances_can_be_referenced (MOP mop, MOP parent_mop, bool * const class_can_be_referenced,
				       bool * const any_class_can_be_referenced, MOP * const all_mops,
				       const int num_mops, const bool check_instance_attributes);
static int class_referenced_by_class (MOP referenced_mop, MOP parent_mop, MOP referring_mop,
				      bool * const class_can_be_referenced, bool * const any_class_can_be_referenced,
				      const bool check_instance_attributes);
static int class_referenced_by_attributes (MOP referenced_class, MOP parent_mop, SM_ATTRIBUTE * const attributes_list,
					   bool * const class_can_be_referenced,
					   bool * const any_class_can_be_referenced);
static void class_referenced_by_domain (MOP referenced_class, TP_DOMAIN * const domain,
					bool * const class_can_be_referenced, bool * const any_class_can_be_referenced);

/*
 * get_num_requested_class - Get the number of class from specified
 * input file
 *    return: error code
 *    input_filename(in): input file name
 *    num_class(out) : pointer to returned number of classes
 */
static int
get_num_requested_class (const char *input_filename, int *num_class)
{
  FILE *input_file;
  char buffer[LINE_MAX];

  if (input_filename == NULL || num_class == NULL)
    {
      return ER_FAILED;
    }

  input_file = fopen (input_filename, "r");
  if (input_file == NULL)
    {
      perror (input_filename);
      return ER_FAILED;
    }

  *num_class = 0;
  while (fgets ((char *) buffer, LINE_MAX, input_file) != NULL)
    {
      (*num_class)++;
    }

  fclose (input_file);

  return NO_ERROR;
}

/*
 * get_class_mops - Get the list of mops of specified classes
 *    return: error code
 *    class_names(in): the names of the classes
 *    num_class(in): the number of classes
 *    class_list(out): pointer to returned list of mops
 *    num_class_list(out): pointer to returned number of mops
 */
int
get_class_mops (char **class_names, int num_class, MOP ** class_list, int *num_class_list)
{
  int i;
  char downcase_class_name[SM_MAX_IDENTIFIER_LENGTH];
  DB_OBJECT *class_ = NULL;
  const char *dot = NULL;
  int len = 0;

  if (class_names == NULL || num_class <= 0 || class_list == NULL || num_class_list == NULL)
    {
      return ER_FAILED;
    }

  *num_class_list = 0;
  *class_list = (DB_OBJECT **) malloc (DB_SIZEOF (DB_OBJECT *) * (num_class));
  if (*class_list == NULL)
    {
      return ER_FAILED;
    }

  for (i = 0; i < num_class; ++i)
    {
      (*class_list)[i] = NULL;
    }

  for (i = 0; i < num_class; i++)
    {
      const char *class_name_p = NULL;
      const char *class_name_only = NULL;
      char owner_name[DB_MAX_USER_LENGTH] = { '\0' };

      if (class_names[i] == NULL || (len = STATIC_CAST (int, strlen (class_names[i]))) == 0)
	{
	  goto error;
	}

      if (utility_check_class_name (class_names[i]) != NO_ERROR)
	{
	  goto error;
	}

      sm_qualifier_name (class_names[i], owner_name, DB_MAX_USER_LENGTH);
      class_name_only = sm_remove_qualifier_name (class_names[i]);
      if (strcasecmp (owner_name, "dba") == 0 && sm_check_system_class_by_name (class_name_only))
	{
	  class_name_p = class_name_only;
	}
      else
	{
	  class_name_p = class_names[i];
	}

      sm_user_specified_name (class_name_p, downcase_class_name, SM_MAX_IDENTIFIER_LENGTH);

      class_ = locator_find_class (downcase_class_name);
      if (class_ != NULL)
	{
	  (*class_list)[(*num_class_list)] = class_;
	  (*num_class_list)++;
	}
      else
	{
	  printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_CLASS),
		  downcase_class_name);

	  printf ("%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COMPACTDB, COMPACTDB_MSG_INVALID_CLASS));
	}
    }

  return NO_ERROR;

error:
  if (*class_list)
    {
      free (*class_list);
      *class_list = NULL;
    }

  if (num_class_list)
    {
      *num_class_list = 0;
    }

  return ER_FAILED;
}

/*
 * get_class_mops_from_file - Get a list of class mops from specified file
 *    return: error code
 *    input_filename(in): input file name
 *    class_list(out): pointer to returned list of class mops
 *    num_class_mops(out): pointer to returned number of mops
 */
int
get_class_mops_from_file (const char *input_filename, MOP ** class_list, int *num_class_mops)
{
  int status = NO_ERROR;
  int i = 0;
  FILE *input_file;
  char buffer[LINE_MAX];
  char **class_names = NULL;
  int num_class = 0;
  int len = 0, sub_len = 0;
  const char *dot = NULL;

  if (input_filename == NULL || class_list == NULL || num_class_mops == NULL)
    {
      return ER_FAILED;
    }

  *class_list = NULL;
  *num_class_mops = 0;
  if (get_num_requested_class (input_filename, &num_class) != NO_ERROR || num_class == 0)
    {
      return ER_FAILED;
    }

  input_file = fopen (input_filename, "r");
  if (input_file == NULL)
    {
      perror (input_filename);
      return ER_FAILED;
    }

  class_names = (char **) calloc (num_class, DB_SIZEOF (char *));
  if (class_names == NULL)
    {
      if (input_file != nullptr)
	{
	  fclose (input_file);
	}
      return ER_FAILED;
    }

  for (i = 0; i < num_class; ++i)
    {
      if (fgets ((char *) buffer, LINE_MAX, input_file) == NULL)
	{
	  status = ER_FAILED;
	  goto end;
	}

      trim (buffer);
      len = STATIC_CAST (int, strlen (buffer));
      sub_len = len;

      if (len < 1)
	{
	  status = ER_FAILED;
	  goto end;
	}

      if (utility_check_class_name (buffer) != NO_ERROR)
	{
	  status = ER_FAILED;
	  goto end;
	}

      class_names[i] = (char *) malloc (len + 1);
      if (class_names[i] == NULL)
	{
	  status = ER_FAILED;
	  goto end;
	}

      memcpy (class_names[i], buffer, len);
      class_names[i][len] = 0;
    }

  status = get_class_mops (class_names, num_class, class_list, num_class_mops);

end:

  if (input_file)
    {
      fclose (input_file);
    }

  if (class_names)
    {
      for (i = 0; i < num_class; i++)
	{
	  if (class_names[i])
	    {
	      free_and_init (class_names[i]);
	    }
	}

      free (class_names);
      class_names = NULL;
    }

  return status;
}

/*
 * class_instances_can_be_referenced - determine whether some attribute of the given classes can hold a reference to an
 *                                     instance of the class (or of its partitioned parent class)
 *    return: NO_ERROR or error code
 *    mop(in): the class whose instances are checked
 *    parent_mop(in): the partitioned parent class of mop, or NULL
 *    class_can_be_referenced(out): true if an attribute domain is the class, a superclass or a set of them
 *    any_class_can_be_referenced(in/out): set to true if an attribute domain is OBJECT without a class
 *    all_mops(in): the classes whose attributes are checked; system classes are skipped
 *    num_mops(in): the number of classes in all_mops
 *    check_instance_attributes(in): true to check the instance attributes in addition to the class attributes and the
 *                                   shared attributes
 */
int
class_instances_can_be_referenced (MOP mop, MOP parent_mop, bool * const class_can_be_referenced,
				   bool * const any_class_can_be_referenced, MOP * const all_mops, const int num_mops,
				   const bool check_instance_attributes)
{
  int error_code = NO_ERROR;
  int i = 0;

  assert (mop != NULL);
  assert (class_can_be_referenced != NULL);
  assert (any_class_can_be_referenced != NULL);
  assert (all_mops != NULL);
  assert (num_mops > 0);

  *class_can_be_referenced = false;

  for (i = 0; i < num_mops; ++i)
    {
      error_code =
	class_referenced_by_class (mop, parent_mop, all_mops[i], class_can_be_referenced, any_class_can_be_referenced,
				   check_instance_attributes);
      if (error_code != NO_ERROR)
	{
	  goto error_exit;
	}
      if (*any_class_can_be_referenced)
	{
	  break;
	}
    }

  return error_code;

error_exit:
  return error_code;
}

static int
class_referenced_by_class (MOP referenced_mop, MOP parent_mop, MOP referring_mop, bool * const class_can_be_referenced,
			   bool * const any_class_can_be_referenced, const bool check_instance_attributes)
{
  SM_CLASS *referring_class = NULL;
  int error_code = NO_ERROR;
  SM_ATTRIBUTE *attributes_list = NULL;

  referring_class = (SM_CLASS *) locator_fetch_class (referring_mop, DB_FETCH_READ);
  if (referring_class == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
      goto error_exit;
    }

  /*
   * System classes should not point to any instances of the non-system
   * classes.
   */
  if (referring_class->flags & SM_CLASSFLAG_SYSTEM)
    {
      goto end;
    }

  attributes_list = referring_class->attributes;
  if (!check_instance_attributes)
    {
      /* The caller has already set the references held by the instances to deleted objects to NULL. */
    }
  else if (referring_class->class_type == SM_CLASS_CT)
    {
      error_code =
	class_referenced_by_attributes (referenced_mop, parent_mop, attributes_list, class_can_be_referenced,
					any_class_can_be_referenced);
      if (error_code != NO_ERROR)
	{
	  goto error_exit;
	}
      if (*any_class_can_be_referenced)
	{
	  goto end;
	}
    }
  else
    {
      /*
       * View attributes are not "real" references so we can safely ignore
       * them.
       */
    }

  attributes_list = referring_class->class_attributes;
  error_code =
    class_referenced_by_attributes (referenced_mop, parent_mop, attributes_list, class_can_be_referenced,
				    any_class_can_be_referenced);
  if (error_code != NO_ERROR)
    {
      goto error_exit;
    }
  if (*any_class_can_be_referenced)
    {
      goto end;
    }

  attributes_list = referring_class->shared;
  error_code =
    class_referenced_by_attributes (referenced_mop, parent_mop, attributes_list, class_can_be_referenced,
				    any_class_can_be_referenced);
  if (error_code != NO_ERROR)
    {
      goto error_exit;
    }
  if (*any_class_can_be_referenced)
    {
      goto end;
    }

end:
  return error_code;

error_exit:
  if (error_code == NO_ERROR)
    {
      error_code = ER_FAILED;
    }
  return error_code;
}

static int
class_referenced_by_attributes (MOP referenced_class, MOP parent_mop, SM_ATTRIBUTE * const attributes_list,
				bool * const class_can_be_referenced, bool * const any_class_can_be_referenced)
{
  SM_ATTRIBUTE *crt_attr = NULL;

  for (crt_attr = attributes_list; crt_attr != NULL; crt_attr = (SM_ATTRIBUTE *) crt_attr->header.next)
    {
      class_referenced_by_domain (referenced_class, crt_attr->domain, class_can_be_referenced,
				  any_class_can_be_referenced);
      if (*any_class_can_be_referenced)
	{
	  goto end;
	}
      if (parent_mop != NULL)
	{
	  class_referenced_by_domain (parent_mop, crt_attr->domain, class_can_be_referenced,
				      any_class_can_be_referenced);
	  if (*any_class_can_be_referenced)
	    {
	      goto end;
	    }
	}
    }

end:
  return NO_ERROR;
}

static void
class_referenced_by_domain (MOP referenced_class, TP_DOMAIN * const domain, bool * const class_can_be_referenced,
			    bool * const any_class_can_be_referenced)
{
  TP_DOMAIN *crt_domain = NULL;

  assert (domain != NULL);

  for (crt_domain = domain; crt_domain != NULL; crt_domain = db_domain_next (crt_domain))
    {
      const DB_TYPE type = TP_DOMAIN_TYPE (crt_domain);

      if (type == DB_TYPE_OBJECT)
	{
	  DB_OBJECT *class_ = db_domain_class (crt_domain);
	  if (class_ == NULL)
	    {
	      *any_class_can_be_referenced = true;
	    }
	  else if (referenced_class == class_ || db_is_subclass (referenced_class, class_) > 0)
	    {
	      *class_can_be_referenced = true;
	    }
	  else
	    {
	      /* Cannot reference instances of the given class. */
	    }
	}
      else if (pr_is_set_type (type))
	{
	  class_referenced_by_domain (referenced_class, db_domain_set (crt_domain), class_can_be_referenced,
				      any_class_can_be_referenced);
	}
      else
	{
	  /* Cannot reference an object. */
	}

      if (*any_class_can_be_referenced)
	{
	  return;
	}
    }
}
