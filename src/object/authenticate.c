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
 * authenticate.c - Authorization manager
 */

#ident "$Id$"

/*
 * Note:
 * Need to remove calls to the db_ layer since there are some
 * nasty dependency problems during restart and when the server
 * crashes since we need to touch objects before the database is
 * officially open.
 */

#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <assert.h>

#include <stack>

#include "porting.h"
#include "misc_string.h"
#include "memory_alloc.h"
#include "dbtype.h"
#include "error_manager.h"
#include "work_space.h"
#include "object_primitive.h"
#include "class_object.h"
#include "schema_manager.h"
#include "authenticate.h"
#if defined (SERVER_MODE)
#include "client_session_context.hpp"
#endif
#include "object_accessor.h"
#include "encryption.h"
#include "crypt_opfunc.h"
#include "message_catalog.h"
#include "string_opfunc.h"
#include "transaction_cl.h"
#include "db.h"
#include "transform.h"
#include "schema_system_catalog_constants.h"
#include "environment_variable.h"

#include "object_print.h"
#include "optimizer.h"
#include "network_interface_cl.h"
#include "connection_defs.h"
#include "authenticate_password.hpp"
#include "printer.hpp"
#include "authenticate_access_auth.hpp"
#include "authenticate_cache.hpp"
#include "authenticate_grant.hpp"

#if defined (SUPPRESS_STRLEN_WARNING)
#define strlen(s1)  ((int) strlen(s1))
#endif /* defined (SUPPRESS_STRLEN_WARNING) */

#if defined(SA_MODE)
#include "catalog_class.h"
#endif /* SA_MODE */
#if defined (SERVER_MODE)
/* what the client printed on its own stdout and stderr goes to the client half's streams */
#define CSC_CLIENT_CONSOLE
#include "client_session_context.hpp"
#endif
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* Macro to determine if a name is system catalog class */

/*
 *
 *
 * 
 */
#if !defined (SERVER_MODE)
static CUB_THREAD_LOCAL authenticate_context *au_ctx_obj = nullptr;
#endif

int
au_login (const char *name, const char *password, bool ignore_dba_privilege)
{
  return au_ctx ()->login (name, password, ignore_dba_privilege);
}

/*
 * au_prove_password () - prove a password to the server by answering a one-time
 *   challenge. The password never leaves the client.
 *   return: NO_ERROR, ER_AU_LOGIN_DISABLED for an account that may not log in,
 *           ER_AU_REJECT_LOGIN for an unknown account or a wrong password (as
 *           perform_login () reports them, in its order), or another error
 *   user_name (in)      : account to prove
 *   des/sha1/sha2 (in)  : the password in each form it may be stored in
 */
int
au_prove_password (const char *user_name, const char *des, const char *sha1, const char *sha2)
{
#if defined (CS_MODE)
  char nonce[CSS_CDC_AUTH_NONCE_SIZE];
  char tag[CSS_CDC_AUTH_RESPONSE_SIZE];
  char salt[CSS_AU_SALT_SIZE] = { '\0' };
  char salted[AU_MAX_PASSWORD_BUF + 4];
  char stored_name[CSS_AU_NAME_SIZE] = { '\0' };
  char buffer[CSS_CDC_AUTH_NONCE_SIZE + AU_MAX_PASSWORD_BUF + 4];
  const char *form;
  char *digest = NULL;
  INT64 issued_at = 0;
  int scheme, digest_len, error;

  use_console_password = false;	/* as perform_login () starts */
  error = cau_challenge (user_name, &scheme, nonce, sizeof (nonce), &issued_at, tag, sizeof (tag), salt, sizeof (salt),
			 stored_name, sizeof (stored_name));
  if (error == ER_AU_INVALID_USER)
    {
      /* an unknown account looks the same as a wrong password, as in perform_login () */
      error = ER_AU_REJECT_LOGIN;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
    }
  if (error != NO_ERROR)
    {
      return error;
    }

  switch (scheme)
    {
    case ENCODE_PREFIX_DES:
      form = des;
      break;
    case ENCODE_PREFIX_SHA1:
      form = sha1;
      break;
    case ENCODE_PREFIX_SHA2_512:
      form = sha2;
      break;
    case ENCODE_PREFIX_SHA2_512_SALT:
      /* stored as salt + SHA2-512 (salt + SHA2-512 form + name as stored), so build
       * the same from the salt and name the server sent */
      form = "";
      if (sha2[0] != '\0' && strlen (salt) == CSS_AU_SALT_SIZE - 1 && stored_name[0] != '\0')
	{
	  encrypt_password_sha2_512_salt (stored_name, salt, sha2, salted);
	  form = salted;
	}
      break;
    default:
      form = "";		/* the account has no password */
      break;
    }

  snprintf (buffer, sizeof (buffer), "%s%s", nonce, form);
  if (crypt_sha_two (NULL, buffer, (int) strlen (buffer), 256, &digest, &digest_len, false) != NO_ERROR
      || digest == NULL)
    {
      return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
    }

  error = cau_response (user_name, nonce, issued_at, tag, digest);
  db_private_free_and_init (NULL, digest);
  if (error == ER_AU_INVALID_PASSWORD)
    {
      /* report it as perform_login () does, so csql and the utilities can still ask
       * for the password when none was given */
      use_console_password = (sha2[0] == '\0');
      error = ER_AU_REJECT_LOGIN;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
    }

  return error;
#else
  return NO_ERROR;
#endif
}

authenticate_context *
au_ctx (void)
{
#if defined (SERVER_MODE)
  /* the server has no process-wide authorization: it belongs to the session
   * whose bracket the calling thread holds */
  return &csc_current ()->au_context;
#else
  if (au_ctx_obj == nullptr)
    {
      au_ctx_obj = new authenticate_context ();
    }
  return au_ctx_obj;
#endif
}

#if defined(CS_MODE) && defined(MULTI_CONN_TO_A_SERVER)
void
au_ctx_destructor (void)
{
  if (au_ctx_obj != nullptr)
    {
      delete au_ctx_obj;
      au_ctx_obj = nullptr;
    }
}
#endif

/*
 * DB_ EXTENSION FUNCTIONS
 */


/*
 * au_get_set
 *   return: error code
 *   obj(in):
 *   attname(in):
 *   set(in):
 */
int
au_get_set (MOP obj, const char *attname, DB_SET ** set)
{
  int error = NO_ERROR;
  DB_VALUE value;

  *set = NULL;
  error = obj_get (obj, attname, &value);
  if (error == NO_ERROR)
    {
      if (!TP_IS_SET_TYPE (DB_VALUE_TYPE (&value)))
	{
	  error = ER_OBJ_DOMAIN_CONFLICT;
	}
      else
	{
	  if (DB_IS_NULL (&value))
	    {
	      *set = NULL;
	    }
	  else
	    {
	      *set = db_get_set (&value);
	    }

	  /*
	   * since we almost ALWAYS end up iterating through the sets fetching
	   * objects, do a vector fetch immediately to avoid
	   * multiple server calls.
	   * Should have a sub db_ function for doing this.
	   */
	  if (*set != NULL)
	    {
	      error = db_fetch_set (*set, DB_FETCH_READ, 0);
	      if (error == NO_ERROR)
		{
		  error = set_filter (*set);
		}
	      /*
	       * shoudl be detecting the filtered elements and marking the
	       * object dirty if possible
	       */
	    }
	}
    }
  return (error);
}

/*
 * au_get_object
 *   return: error code
 *   obj(in):
 *   attname(in):
 *   mop_ptr(in):
 */
int
au_get_object (MOP obj, const char *attname, MOP * mop_ptr)
{
  int error = NO_ERROR;
  DB_VALUE value;

  *mop_ptr = NULL;
  error = obj_get (obj, attname, &value);
  if (error == NO_ERROR)
    {
      if (DB_VALUE_TYPE (&value) != DB_TYPE_OBJECT)
	{
	  error = ER_OBJ_DOMAIN_CONFLICT;
	}
      else
	{
	  if (DB_IS_NULL (&value))
	    {
	      *mop_ptr = NULL;
	    }
	  else
	    {
	      *mop_ptr = db_get_object (&value);
	    }
	}
    }
  return (error);
}

/*
 * au_set_get_obj -
 *   return: error code
 *   set(in):
 *   index(in):
 *   obj(out):
 */
int
au_set_get_obj (DB_SET * set, int index, MOP * obj)
{
  int error = NO_ERROR;
  DB_VALUE value;

  *obj = NULL;

  error = set_get_element (set, index, &value);
  if (error == NO_ERROR)
    {
      if (DB_VALUE_TYPE (&value) != DB_TYPE_OBJECT)
	{
	  error = ER_OBJ_DOMAIN_CONFLICT;
	}
      else
	{
	  if (DB_IS_NULL (&value))
	    {
	      *obj = NULL;
	    }
	  else
	    {
	      *obj = db_get_object (&value);
	    }
	}
    }

  return error;
}

/*
 * au_dump_auth() - Prints authorization info for the users visible in db_user.
 *   return: none
 *   fp(in): output file
 *
 * Note: The db_root class used to have a user attribute which was a set
 *       containing the object-id for all users.  The users attribute has been
 *       eliminated for performance reasons.  A query on the _db_user class is
 *       now used to find the users visible in db_user.
 */
void
au_dump_auth (FILE * fp)
{
  MOP user, auth;
  char *query;
  DB_QUERY_RESULT *query_result;
  DB_QUERY_ERROR query_error;
  int error;
  DB_VALUE user_val;
  const char *qp1 = "select [%s] from [%s] where [name] in (select [name] from [%s]);";

  query = (char *) malloc (strlen (qp1) + strlen (AU_USER_CLASS_NAME) * 2 + strlen (CTV_USER_NAME));

  if (query)
    {
      sprintf (query, qp1, AU_USER_CLASS_NAME, AU_USER_CLASS_NAME, CTV_USER_NAME);

      error = db_compile_and_execute_local (query, &query_result, &query_error);
      /* error is row count if not negative. */
      if (error > 0)
	{
	  while (db_query_next_tuple (query_result) == DB_CURSOR_SUCCESS)
	    {
	      if (db_query_get_tuple_value (query_result, 0, &user_val) == NO_ERROR)
		{
		  user = db_get_object (&user_val);
		  if (au_get_object (user, "authorization", &auth) == NO_ERROR)
		    {
		      au_print_grants (auth, fp);
		    }
		}
	    }
	}
      if (error >= 0)
	{
	  db_query_end (query_result);
	}
      free_and_init (query);
    }
}

/*
 * au_dump_user() - Dumps authorization information for a
 *                  particular user to a file.
 *   return: none
 *   user(in): user object
 *   fp(in): file pointer
 */
void
au_dump_user (MOP user, FILE * fp)
{
  DB_VALUE value;
  DB_SET *groups = NULL;
  MOP auth;
  int i, card;

  if (obj_get (user, "name", &value) == NO_ERROR)
    {
      fprintf (fp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_AUTHORIZATION, MSGCAT_AUTH_USER_NAME),
	       db_get_string (&value));
      pr_clear_value (&value);
    }

  groups = NULL;
  if (au_get_set (user, "direct_groups", &groups) == NO_ERROR)
    {
      fprintf (fp, "%s",
	       msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_AUTHORIZATION, MSGCAT_AUTH_USER_DIRECT_GROUPS));
      card = set_cardinality (groups);
      for (i = 0; i < card; i++)
	{
	  if (set_get_element (groups, i, &value) == NO_ERROR)
	    {
	      if (obj_get (db_get_object (&value), "name", &value) == NO_ERROR)
		{
		  fprintf (fp, "%s ", db_get_string (&value));
		  pr_clear_value (&value);
		}
	    }
	}
      fprintf (fp, "\n");
      set_free (groups);
    }

  groups = NULL;
  if (au_get_set (user, "groups", &groups) == NO_ERROR)
    {
      fprintf (fp, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_AUTHORIZATION, MSGCAT_AUTH_USER_GROUPS));
      card = set_cardinality (groups);
      for (i = 0; i < card; i++)
	{
	  if (set_get_element (groups, i, &value) == NO_ERROR)
	    {
	      if (obj_get (db_get_object (&value), "name", &value) == NO_ERROR)
		{
		  fprintf (fp, "%s ", db_get_string (&value));
		  pr_clear_value (&value);
		}
	    }
	}
      fprintf (fp, "\n");
      set_free (groups);
    }

  /* dump local grants */
  if (au_get_object (user, "authorization", &auth) == NO_ERROR)
    {
      au_print_grants (auth, fp);
    }

  /*
   * need to do a walk back through the group hierarchy and collect all
   * inherited grants and their origins
   */
}

/*
 * au_dump_to_file() - Dump all authorization information including
 *                     user/group hierarchy.
 *   return: none
 *   fp(in): file pointer
 *
 * Note: The db_root class used to have a user attribute which was a set
 *       containing the object-id for all users.  The users attribute has been
 *       eliminated for performance reasons.  A query on the _db_user class is
 *       now used to find the users visible in db_user.
 */
void
au_dump_to_file (FILE * fp)
{
  MOP user;
  DB_VALUE value;
  char *query = NULL;
  DB_QUERY_RESULT *query_result = NULL;
  DB_QUERY_ERROR query_error;
  int error = NO_ERROR;
  DB_VALUE user_val;
  const char *qp1 = "select [%s] from [%s] where [name] in (select [name] from [%s]);";
  int save;

  /* NOTE: We should be getting the real user name here ! */

  fprintf (fp, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_AUTHORIZATION, MSGCAT_AUTH_CURRENT_USER),
	   Au_user_name);

  AU_SAVE_AND_DISABLE (save);

  query = (char *) malloc (strlen (qp1) + strlen (AU_USER_CLASS_NAME) * 2 + strlen (CTV_USER_NAME));

  if (query)
    {
      sprintf (query, qp1, AU_USER_CLASS_NAME, AU_USER_CLASS_NAME, CTV_USER_NAME);

      error = db_compile_and_execute_local (query, &query_result, &query_error);
      /* error is row count if not negative. */
      if (error > 0)
	{
	  fprintf (fp, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_AUTHORIZATION, MSGCAT_AUTH_ROOT_USERS));
	  while (db_query_next_tuple (query_result) == DB_CURSOR_SUCCESS)
	    {
	      if (db_query_get_tuple_value (query_result, 0, &user_val) == NO_ERROR)
		{
		  user = db_get_object (&user_val);
		  if (obj_get (user, "name", &value) == NO_ERROR)
		    {
		      fprintf (fp, "%s ", db_get_string (&value));
		      pr_clear_value (&value);
		    }
		}
	    }
	  fprintf (fp, "\n");

	  if (db_query_first_tuple (query_result) == DB_CURSOR_SUCCESS)
	    {
	      do
		{
		  if (db_query_get_tuple_value (query_result, 0, &user_val) == NO_ERROR)
		    {
		      user = db_get_object (&user_val);
		      au_dump_user (user, fp);
		    }
		}
	      while (db_query_next_tuple (query_result) == DB_CURSOR_SUCCESS);
	    }
	  fprintf (fp, "\n");
	}
    }
  if (error >= 0 && query)
    {
      db_query_end (query_result);
    }
  if (query)
    {
      free_and_init (query);
    }

  fprintf (fp, "%s", msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_AUTHORIZATION, MSGCAT_AUTH_AUTH_TITLE));
  au_dump_auth (fp);

  AU_RESTORE (save);
}

/*
 * au_dump() -
 *   return: none
 */
void
au_dump (void)
{
  au_dump_to_file (stdout);
}

/*
 * au_check_serial_authorization - check whether the current user is able to
 *                                 modify serial object or not
 *   return: NO_ERROR if available, otherwise error code
 *   serial_object(in): serial object pointer
 */
int
au_check_serial_authorization (MOP serial_object)
{
  DB_VALUE creator_val;
  int ret_val;
  int save;

  AU_SAVE_AND_DISABLE (save);

  ret_val = db_get (serial_object, "owner", &creator_val);
  if (ret_val != NO_ERROR)
    {
      AU_RESTORE (save);
      return ret_val;
    }

  assert (!DB_IS_NULL (&creator_val));

  ret_val = au_check_owner (&creator_val);
  AU_RESTORE (save);
  if (ret_val != NO_ERROR)
    {
      ret_val = ER_QPROC_CANNOT_UPDATE_SERIAL;
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ret_val, 0);
    }

  pr_clear_value (&creator_val);
  return ret_val;
}

int
au_check_server_authorization (MOP server_object)
{
  DB_VALUE creator_val;
  int ret_val;

  ret_val = db_get (server_object, "owner", &creator_val);
  if (ret_val != NO_ERROR || DB_IS_NULL (&creator_val))
    {
      return ret_val;
    }

  ret_val = au_check_owner (&creator_val);
  if (ret_val != NO_ERROR)
    {
      ret_val = ER_DBLINK_CANNOT_UPDATE_SERVER;
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ret_val, 0);
    }

  pr_clear_value (&creator_val);
  return ret_val;
}

bool
au_is_server_authorized_user (DB_VALUE * owner_val)
{
  bool authorized;
  int save;

  /* au_check_owner () reads Au_user's "groups" bare: without this its group term drops out, and with
   * no error. Disabling here rather than in each caller keeps every caller on the same predicate. */
  AU_SAVE_AND_DISABLE (save);
  authorized = (au_check_owner (owner_val) == NO_ERROR);
  AU_RESTORE (save);

  return authorized;
}

void
au_disable_passwords (void)
{
  AU_DISABLE_PASSWORDS ();
}

int
au_set_new_timestamps (MOP obj)
{
  DB_VALUE current_datetime;
  int save;
  int error = NO_ERROR;

  if (db_sys_datetime (&current_datetime) != NO_ERROR)
    {
      return er_errid ();
    }

  AU_SAVE_AND_DISABLE (save);
  if (obj_set (obj, "created_time", &current_datetime) != NO_ERROR ||
      obj_set (obj, "updated_time", &current_datetime) != NO_ERROR)
    {
      error = er_errid ();
    }
  AU_RESTORE (save);

  return error;
}

int
au_update_timestamps (MOP obj)
{
  DB_VALUE current_datetime;
  int save;
  int error = NO_ERROR;

  if (db_sys_datetime (&current_datetime) != NO_ERROR)
    {
      return er_errid ();
    }

  AU_SAVE_AND_DISABLE (save);
  if (obj_set (obj, "updated_time", &current_datetime) != NO_ERROR)
    {
      error = er_errid ();
    }
  AU_RESTORE (save);

  return error;
}
