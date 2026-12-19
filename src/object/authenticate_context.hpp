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
 * authenticate_context.hpp - Define authenticate context
 *
 */

#ifndef _AUTHENTICATE_CONTEXT_HPP_
#define _AUTHENTICATE_CONTEXT_HPP_

#include <stack>

#include "porting.h"
#include "dbtype_def.h"

#include "authenticate_cache.hpp"
#include "authenticate_password.hpp" /* AU_MAX_PASSWORD_BUF */

#define AU_USER_ATTR_IS_LOGINABLE      "is_loginable"
#define AU_USER_ATTR_IS_SYSTEM_CREATED "is_system_created"

class EXPORT_IMPORT authenticate_context
{
  public:

    // TODO: these variables should be encapsulated
    //       However for backward compatiblity, define them as public member variables
    // ================================================================
    // public member variables
    // ================================================================

    /*
     * Global MOP of the authorization root object.
     * This is cached here after the database is restarted so we don't
     * have to keep looking for it.
     * legacy name: Au_root
     */
    MOP root;


    MOP root_class;     /* db_root */


    MOP authorization_class;     /* _db_authorization */


    MOP user_class;     /* db_user */

    /*
     * Au_password_class
     *
     * This is a hack until we get a proper "system" authorization
     * level.  We need to detect attempts to update or delete
     * system classes by the DBA when there is no approved
     * direct update mechanism.  This is the case for all the
     * authorization classes.  The only way they can be updated is
     * through the authorization functions or methods.
     * To avoid searching for these classes all the time, cache
     * them here.
     */
    MOP password_class; /* db_password */

    /*
     * Flag to disable authorization checking.  Only for well behaved
     * internal system functions.  Should not set this directly,
     * use the AU_SAVE_AND_DISABLE, AU_RESTORE macros instead.
     * legacy name: Au_disable
     */
    bool disable_auth_check;

    /*
    * ignore_passwords
    *
    * When this flag is set, the authorization system will ignore passwords
    * when logging in users.  This is intended for use only be system
    * defined utility programs that want to run as the DBA user but don't
    * want to require a password entry each time.  These would be protected
    * through OS file protected by the DBA rather than by the database
    * authorization mechanism.
    * This initializes to zero and is changed only by calling the function
    * au_enable_system_login().
    * legacy name: Au_ignore_passwords
    */
    bool ignore_passwords;
    bool prompt_password = false;

    /*
    * Au_dba_user, Au_public_user
    *
    * These are the two system defined user objects.
    * All users are automatically a member of the PUBLIC user and hence
    * grants to PUBLIC are visible to everyone.  The DBA is automatically
    * a member of all groups/users and hence will have all permissions.
    */
    MOP public_user;
    MOP dba_user;

    /*
     * Au_information_schema_user
     *
     * This is the system user that owns all INFORMATION_SCHEMA views.
     * This user cannot login and has read access to all system classes.
     */
    MOP information_schema_user;

    /*
     * cub_select_catalog_user
     *
     * This is the system user whose members see every row of the catalog views (db_* and INFORMATION_SCHEMA).
     * The catalog classes (_db_*) stay unreadable to them. This user cannot login.
     */
    MOP cub_select_catalog_user;

    /*
    * Au_user
    *
    * This points to the MOP of the user object of the currently
    * logged in user.  Can be overridden in special cases to change
    * system authorizations.
    */
    MOP current_user;

    /*
    * Au_user_stack
    *
    * This manages the MOP stack to track execution rights of stored procedures.
    */
    std::stack <MOP> user_stack;

    /*
     * Au_user_name, Au_user_password
     *
     * Saves the registered user name and password.
     * Login normally ocurrs before the database is restarted so all we
     * do is register the user name.  The user name will be validated
     * against the database at the time of restart.
     * Once the database has been started, we get the user information
     * directly from the user object and no longer use these variables.
     *
     * NOTE: Need to be storing the password in an encrypted string.
     */

    char Au_user_password[AU_MAX_PASSWORD_BUF + 4]; // unused

    char user_name[DB_MAX_USER_LENGTH + 4] = { '\0' };
    char user_password_des_oldstyle[AU_MAX_PASSWORD_BUF + 4] = { '\0' };
    char user_password_sha1[AU_MAX_PASSWORD_BUF + 4] = { '\0' };
    char user_password_sha2_512[AU_MAX_PASSWORD_BUF + 4] = { '\0' };

    authenticate_cache caches;

    // ================================================================
    // public member functions
    // ================================================================

    authenticate_context (void);
    ~authenticate_context ();

    void init_ctx (void); // au_init ()
    void final_ctx (void); // au_final ()

    int install (void); // au_install ()
    int start (void); // au_start ()

    int login (const char *name, const char *password, bool ignore_dba_privilege); // au_login ()

    int set_user (MOP newuser); // au_set_user ()

    int set_password (MOP user, const char *password); // au_set_password_encrypt ()
    int set_password (MOP user, const char *password, int encode, char encrypt_prefix); // au_set_password_encrypt ()

    int set_loginable (MOP user, bool loginable);
    int is_loginable_user (MOP user);

    void disable_passwords (void); // au_disable_passwords ()
    void enable_passwords (void);

    // checks
    int check_user (void);
    bool has_user_name (void);
    bool is_system_user (MOP user);
    bool is_nologin_system_user (MOP user);

    // execution rights
    int push_user (MOP user);
    int pop_user ();

    // getters
    MOP get_public_user (void);
    MOP get_dba_user (void);

    const char *get_current_user_name (void);

    const char *get_public_user_name (void);
    const char *get_user_class_name (void);

  private:
    int perform_login (const char *name, const char *password, bool ignore_dba_privilege);
    void store_password (const char *password);

    void reset (void);

    struct system_user
    {
      const char *name;
      MOP authenticate_context::*user;
      bool is_loginable;
      int (authenticate_context::*init) (MOP root_cls, MOP user_cls, MOP pass_cls, MOP auth_cls);
    };

    static const system_user system_users[];

    int create_system_users (MOP root_cls, MOP user_cls, MOP pass_cls, MOP auth_cls);
    int init_dba_user (MOP root_cls, MOP user_cls, MOP pass_cls, MOP auth_cls);
    int init_public_user (MOP root_cls, MOP user_cls, MOP pass_cls, MOP auth_cls);
    int init_information_schema_user (MOP root_cls, MOP user_cls, MOP pass_cls, MOP auth_cls);

    int find_system_users (void);
};

extern EXPORT_IMPORT authenticate_context *au_ctx (void);

#if defined (SERVER_MODE)
/* Session-owned password prompt flag in SERVER_MODE to avoid cross-session races. */
#define use_console_password (au_ctx ()->prompt_password)
#else
extern bool use_console_password;
#endif

#endif // _AUTHENTICATE_CONTEXT_HPP_
