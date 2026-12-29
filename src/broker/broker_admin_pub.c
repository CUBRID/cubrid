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
 * broker_admin_pub.c -
 */

#ident "$Id$"

#if defined(WINDOWS)
#include <winsock2.h>
#include <windows.h>
#endif /* WINDOWS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <assert.h>

#if defined(WINDOWS)
#include <direct.h>
#include <process.h>
#include <io.h>
#else /* WINDOWS */
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#endif /* WINDOWS */

#if defined(LINUX)
#include <sys/resource.h>
#endif /* LINUX */

#include "porting.h"
#include "tcp.h"
#include "cas_common.h"
#include "cas_ssl.h"
#include "broker_ssl_cert.h"
#include "broker_shm.h"
#include "shard_metadata.h"
#include "shard_shm.h"
#include "shard_key_func.h"
#include "broker_util.h"
#include "broker_env_def.h"
#include "broker_process_size.h"
#include "broker_admin_pub.h"
#include "broker_direct.h"
#include "broker_filename.h"
#include "broker_error.h"
#include "cas_sql_log2.h"
#include "broker_acl.h"
#include "query_replace.h"
#include "chartype.h"
#include "cubrid_getopt.h"
#include "dbtype_def.h"
#include "host_lookup.h"
#include "system_parameter.h"
#include "release_string.h"

#define ADMIN_ERR_MSG_SIZE	BROKER_PATH_MAX * 2

#define MAKE_VERSION(MAJOR, MINOR)	(((MAJOR) << 8) | (MINOR))

#define SHM_OPEN_ERR_MSG(BUF, ERRCODE, OSERRCODE)			\
	do {								\
	  int	_err = ERRCODE, _os_err = OSERRCODE;			\
	  int	_msglen = 0;						\
	  char	*_msg = NULL;						\
	  if (_err == UW_ER_SHM_OPEN_MAGIC) {				\
	    sprintf(BUF, "Cannot open shared memory (Version mismatched)"); \
	  }								\
	  else {							\
	    if (_os_err > 0)						\
	      _msg = strerror(_os_err);					\
	    _msglen = sprintf(BUF, "Cannot open shared memory");	\
	    if (_msg != NULL)						\
	      _msglen += sprintf(BUF + _msglen, " (os error = %s)", _msg); \
	  }								\
	} while (0)

#define MEMBER_SIZE(TYPE, MEMBER) ((int) sizeof(((TYPE *)0)->MEMBER))

#define	ALL_PROXY	-1
#define	ALL_SHARD	-1
#define	ALL_AS		-1

T_SHM_PROXY *shm_proxy_p = NULL;

static int shard_shm_set_param_proxy (T_SHM_PROXY * proxy_p, const char *param_name, const char *param_value,
				      int proxy_id);
static int shard_shm_set_param_proxy_internal (T_PROXY_INFO * proxy_info_p, const char *param_name,
					       const char *param_value);
#if defined (ENABLE_UNUSED_FUNCTION)
static int shard_shm_set_param_shard (T_PROXY_INFO * proxy_info_p, const char *param_name, const char *param_value,
				      int shard_id);
static int shard_shm_set_param_shard_internal (T_SHARD_CONN_INFO * shard_conn_info_p, const char *param_name,
					       const char *param_value);
static int shard_shm_set_param_shard_in_proxy (T_SHM_PROXY * proxy_p, const char *param_name, const char *param_value,
					       int proxy_id, int shard_id);
#endif /* ENABLE_UNUSED_FUNCTION */
static int shard_shm_set_param_as (T_PROXY_INFO * proxy_info_p, T_SHARD_INFO * shard_info_p, const char *param_name,
				   const char *param_value, int as_number);
static int shard_shm_set_param_as_internal (T_APPL_SERVER_INFO * as_info, const char *param_name,
					    const char *param_value);
static int shard_shm_set_param_as_in_shard (T_PROXY_INFO * proxy_info_p, const char *param_name,
					    const char *param_value, int shard_id, int as_number);
static int shard_shm_set_param_as_in_proxy (T_SHM_PROXY * proxy_p, const char *param_name, const char *param_value,
					    int proxy_id, int shard_id, int as_number);
static int shard_shm_check_max_file_open_limit (T_BROKER_INFO * br_info, T_SHM_PROXY * proxy_p);
static void get_shard_db_password (T_BROKER_INFO * br_info_p);
static void get_upper_str (char *upper_str, int size, const char *value);

static void rename_error_log_file_name (char *error_log_file, struct tm *ct);

static int br_activate (T_BROKER_INFO * br_info, int master_shm_id, T_SHM_BROKER * shm_br);
static int br_inactivate (T_BROKER_INFO *);
static void as_activate (T_SHM_BROKER * shm_br, T_BROKER_INFO * br_info, T_SHM_APPL_SERVER * shm_as_p,
			 T_APPL_SERVER_INFO * as_info_p, int as_idex, char **env, int env_num);
static void as_inactivate (T_APPL_SERVER_INFO * as_info_p, char *broker_name, int shard_flag);
static int check_shard_conn (T_SHM_APPL_SERVER * shm_as_p, T_SHM_PROXY * shm_proxy_p);
static int check_shard_as_conn (T_SHM_APPL_SERVER * shm_as_p, T_SHARD_INFO * shard_info_p);

static void free_env (char **env, int env_num);
static char **make_env (char *env_file, int *env_num);

static int broker_create_dir (const char *new_dir);

static int proxy_activate (T_BROKER_INFO * br_info_p, T_SHM_PROXY * shm_proxy_p, T_SHM_APPL_SERVER * shm_as_p,
			   char **env, int env_num);
static int proxy_activate_internal (int proxy_shm_id, T_SHM_APPL_SERVER * shm_as_p, T_SHM_PROXY * shm_proxy_p,
				    int proxy_id, char **env, int env_num);
static void proxy_inactivate (T_BROKER_INFO * br_info_p, T_PROXY_INFO * proxy_info_p);

#if !defined(WINDOWS)
#if defined (ENABLE_UNUSED_FUNCTION)
static int get_cubrid_version (void);
#endif
static int admin_check_ssl_files (void);
#endif /* !WINDOWS */

static char shard_db_password_env_str[MAX_BROKER_NUM][128];

char admin_err_msg[ADMIN_ERR_MSG_SIZE];
/* set by a successful command that still needs the operator's attention */
char admin_warn_msg[ADMIN_ERR_MSG_SIZE];

#if !defined(WINDOWS) && !defined(LINUX)
extern char **environ;
#endif

#if defined(WINDOWS)
void
unix_style_path (char *path)
{
  char *p;
  for (p = path; *p; p++)
    {
      if (*p == '\\')
	*p = '/';
    }
}
#endif /* WINDOWS */

static int
broker_create_dir (const char *new_dir)
{
  char *p, path[BROKER_PATH_MAX];

  if (new_dir == NULL)
    return -1;

  strcpy (path, new_dir);
  trim (path);

#if defined(WINDOWS)
  unix_style_path (path);
#endif /* WINDOWS */

  p = path;
#if defined(WINDOWS)
  if (path[0] == '/')
    p = path + 1;
  else if (strlen (path) > 3 && path[2] == '/')
    p = path + 3;
#else /* WINDOWS */
  if (path[0] == '/')
    {
      p = path + 1;
    }
#endif /* WINDOWS */

  while (p != NULL)
    {
      p = strchr (p, '/');
      if (p != NULL)
	*p = '\0';
      if (access (path, F_OK) < 0)
	{
	  if (mkdir (path, 0777) < 0)
	    {
	      return -1;
	    }
	}
      if (p != NULL)
	{
	  *p = '/';
	  p++;
	}
    }
  return 0;
}

#if defined (ENABLE_UNUSED_FUNCTION)
int
admin_isstarted_cmd (int master_shm_id)
{
  T_SHM_BROKER *shm_br;

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_ADMIN);
  if (shm_br == NULL)
    return 0;
  uw_shm_detach (shm_br);
  return 1;
}
#endif /* ENABLE_UNUSED_FUNCTION */

int
admin_start_cmd (T_BROKER_INFO * br_info, int br_num, int master_shm_id, bool acl_flag, char *acl_file,
		 bool acl_default_policy, char *admin_log_file)
{
  int i;
  int res = 0;
  char path[BROKER_PATH_MAX];
  char upper_broker_name[BROKER_NAME_LEN];
  char hostname[CUB_MAXHOSTNAMELEN];
  T_SHM_BROKER *shm_br;
  T_SHM_APPL_SERVER *shm_as_p = NULL;
  T_SHM_PROXY *shm_proxy_p = NULL;

  admin_warn_msg[0] = '\0';

  if (br_num <= 0)
    {
#if defined(FOR_ODBC_GATEWAY)
      strcpy (admin_err_msg, "Cannot start CUBRID Gateway. (number of gateway is 0)");
#else
      strcpy (admin_err_msg, "Cannot start CUBRID Broker. (number of broker is 0)");
#endif
      return -1;
    }

#if !defined(WINDOWS)
  for (i = 0; i < br_num; i++)
    {
      if (br_info[i].service_flag == ON && br_info[i].use_SSL == ON)
	{
	  /* all brokers share one key and certificate file, so check them once, before any broker starts */
	  if (admin_check_ssl_files () < 0)
	    {
	      return -1;
	    }
	  break;
	}
    }
#endif /* !WINDOWS */

  chdir ("..");
  broker_create_dir (get_cubrid_file (FID_VAR_DIR, path, BROKER_PATH_MAX));
  broker_create_dir (get_cubrid_file (FID_CAS_TMP_DIR, path, BROKER_PATH_MAX));
  broker_create_dir (get_cubrid_file (FID_AS_PID_DIR, path, BROKER_PATH_MAX));

  if (admin_log_file != NULL)
    {
      char buf[BROKER_PATH_MAX] = { 0, };

#if defined (WINDOWS)
      if (_fullpath (buf, admin_log_file, BROKER_PATH_MAX) == NULL)
	{
	  buf[0] = '\0';
	}
#else
      snprintf (buf, BROKER_PATH_MAX, "%s", admin_log_file);
#endif /* WINDOWS */

      if (buf[0] != '\0')
	{
	  broker_create_dir (dirname (buf));
	}
    }

#if !defined(WINDOWS)
  broker_create_dir (get_cubrid_file (FID_SOCK_DIR, path, BROKER_PATH_MAX));
#endif /* !WINDOWS */


  for (i = 0; i < br_num; i++)
    {
      char dirpath[PATH_MAX];

#if !defined(WINDOWS)
      /* prevent the broker from hanging due to an excessively long socket path. check the longest names that the CASes and
       * the shard proxies of the broker use. the name of the broker's own socket (.B) is not longer than them. */
      ut_get_as_port_name (path, br_info[i].name, br_info[i].appl_server_max_num - 1, BROKER_PATH_MAX);
      if (ut_is_valid_unix_socket_path (path) && br_info[i].shard_flag == ON)
	{
	  ut_get_proxy_port_name (path, br_info[i].name, br_info[i].num_proxy - 1, BROKER_PATH_MAX);
	}
      if (!ut_is_valid_unix_socket_path (path))
	{
	  snprintf_dots_truncate (admin_err_msg, sizeof (admin_err_msg) - 1, "The socket path is too long (>%d): %s",
				  MEMBER_SIZE (struct sockaddr_un, sun_path), path);
	  return -1;
	}
#endif /* !WINDOWS */

#if defined (WINDOWS)
      snprintf (dirpath, PATH_MAX, "%s", br_info[i].log_dir);
#else
      /*
       * broker_create_dir () creates all intermediate directories indicated in the path,
       * as well as the leaf directory (.../sql_log, .../sql_log/query).
       */
      snprintf (dirpath, PATH_MAX, "%s/query", br_info[i].log_dir);
#endif

      broker_create_dir (dirpath);
      broker_create_dir (br_info[i].slow_log_dir);
      broker_create_dir (br_info[i].err_log_dir);
      broker_create_dir (br_info[i].access_log_dir);

      if (br_info[i].shard_flag == ON)
	{
	  broker_create_dir (br_info[i].proxy_log_dir);
	}
    }
  chdir (envvar_bindir_file (path, BROKER_PATH_MAX, ""));

  if (gethostname (hostname, sizeof (hostname)) < 0)
    {
      fprintf (stderr, "gethostname error: cannot get local hostname\n");
      return -1;
    }
  /* cannot execute broker initialize unless success host look-up */
  if (GETHOSTNAME (hostname, CUB_MAXHOSTNAMELEN) != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_TCP_HOST_NAME_ERROR, 2, hostname, HOSTS_FILE);
      fprintf (stderr, "%s", er_msg ());
      fflush (stderr);
      return -1;
    }

  /* create master shared memory */
  shm_br =
    broker_shm_initialize_shm_broker (master_shm_id, br_info, br_num, acl_flag, acl_file, acl_default_policy,
				      admin_log_file);

  if (shm_br == NULL)
    {
#if defined(FOR_ODBC_GATEWAY)
      strcpy (admin_err_msg, "failed to initialize gateway shared memory");
#else
      strcpy (admin_err_msg, "failed to initialize broker shared memory");
#endif
      return -1;
    }

  COPY_CUBRID_CONF (master_shm_id);

  for (i = 0; i < br_num; i++)
    {
      if (br_info[i].shard_flag == OFF)
	{
	  continue;
	}

      if (br_info[i].shard_db_password[0] == '\0')
	{
	  get_shard_db_password (&shm_br->br_info[i]);
	}

      get_upper_str (upper_broker_name, BROKER_NAME_LEN, br_info[i].name);

      snprintf (shard_db_password_env_str[i], sizeof (shard_db_password_env_str[i]), "%s_SHARD_DB_PASSWORD=",
		upper_broker_name);
      putenv (shard_db_password_env_str[i]);
    }

  for (i = 0; i < br_num; i++)
    {
      shm_as_p = NULL;
      shm_proxy_p = NULL;

      if (br_info[i].service_flag == ON)
	{
	  if (br_info[i].shard_flag == ON)

	    {
	      shm_proxy_p = shard_shm_initialize_shm_proxy (&(shm_br->br_info[i]));

	      if (shm_proxy_p == NULL)
		{
		  sprintf (admin_err_msg, "%s: failed to initialize proxy shared memory.", br_info[i].name);

		  res = -1;
		  break;
		}

	      if (shard_shm_check_max_file_open_limit (&shm_br->br_info[i], shm_proxy_p) < 0)
		{
		  res = -1;
		  break;
		}
	    }

	  shm_as_p = broker_shm_initialize_shm_as (&(shm_br->br_info[i]), shm_proxy_p);
	  if (shm_as_p == NULL)
	    {
	      sprintf (admin_err_msg, "%s: failed to initialize appl server shared memory.", br_info[i].name);

	      res = -1;
	      break;
	    }

	  if (access_control_set_shm (shm_as_p, &shm_br->br_info[i], shm_br, admin_err_msg) < 0)
	    {
	      res = -1;
	      break;
	    }

	  res = br_activate (&(shm_br->br_info[i]), master_shm_id, shm_br);

	  if (shm_br->br_info[i].shard_flag == ON && res == 0)
	    {
	      res = check_shard_conn (shm_as_p, shm_proxy_p);
	    }

	  if (res < 0)
	    {
	      break;
	    }

	  if (shm_as_p)
	    {
	      uw_shm_detach (shm_as_p);
	    }
	  if (shm_proxy_p)
	    {
	      uw_shm_detach (shm_proxy_p);
	    }

	}
    }

  if (res < 0)
    {
      char err_msg_backup[ADMIN_ERR_MSG_SIZE];
      memcpy (err_msg_backup, admin_err_msg, ADMIN_ERR_MSG_SIZE);

      /* if shm_as_p == NULL then, it is expected that failed creating shared memory */
      if (shm_as_p == NULL)
	{
	  if (shm_br->br_info[i].shard_flag == ON && shm_proxy_p)
	    {
	      uw_shm_detach (shm_proxy_p);
	      shm_proxy_p = NULL;

	      uw_shm_destroy (shm_br->br_info[i].proxy_shm_id);
	    }

	  --i;
	}

      for (; i >= 0; i--)
	{
	  br_inactivate (&(shm_br->br_info[i]));

	  uw_shm_destroy ((shm_br->br_info[i].appl_server_shm_id));
	  if (shm_br->br_info[i].shard_flag == ON)
	    {
	      uw_shm_destroy ((shm_br->br_info[i].proxy_shm_id));
	    }
	}

      memcpy (admin_err_msg, err_msg_backup, ADMIN_ERR_MSG_SIZE);
    }
  if (shm_br)
    {
      uw_shm_detach (shm_br);
    }

  if (res < 0)
    {
      uw_shm_destroy (master_shm_id);

      if (shm_as_p)
	{
	  uw_shm_detach (shm_as_p);
	}
      if (shm_proxy_p)
	{
	  uw_shm_detach (shm_proxy_p);
	}
    }
#if defined(WINDOWS)
  else
    {
      char shm_id_env_str[128];
      sprintf (shm_id_env_str, "%s=%d", MASTER_SHM_KEY_ENV_STR, master_shm_id);
      putenv (shm_id_env_str);
      run_child (NAME_UC_SHM);
    }
#endif /* WINDOWS */

  return res;
}

int
admin_stop_cmd (int master_shm_id)
{
  T_SHM_BROKER *shm_br;
  int i, res;
  char err_msg_backup[ADMIN_ERR_MSG_SIZE];

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_ADMIN);
  if (shm_br == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      return -1;
    }

#if !defined(WINDOWS)
  if (shm_br->owner_uid != getuid ())
    {
#if defined(FOR_ODBC_GATEWAY)
      strcpy (admin_err_msg, "Cannot stop CUBRID Gateway. (Not owner)\n");
#else
      strcpy (admin_err_msg, "Cannot stop CUBRID Broker. (Not owner)\n");
#endif
      return -1;
    }
#endif /* WINDOWS */

  memcpy (err_msg_backup, admin_err_msg, ADMIN_ERR_MSG_SIZE);

  for (i = 0; i < MAX_BROKER_NUM && i < shm_br->num_broker; i++)
    {
      if (shm_br->br_info[i].service_flag == ON)
	{
	  res = br_inactivate (&(shm_br->br_info[i]));
	  if (res < 0)
	    {
#if defined(FOR_ODBC_GATEWAY)
	      sprintf (admin_err_msg, "Cannot inactivate gateway [%s]", shm_br->br_info[i].name);
#else
	      sprintf (admin_err_msg, "Cannot inactivate broker [%s]", shm_br->br_info[i].name);
#endif
	      uw_shm_detach (shm_br);
	      return -1;
	    }
	  else
	    {
	      uw_shm_destroy ((shm_br->br_info[i].appl_server_shm_id));
	      if (shm_br->br_info[i].shard_flag == ON)
		{
		  uw_shm_destroy ((shm_br->br_info[i].proxy_shm_id));
		}
	    }
	}
    }

  memcpy (admin_err_msg, err_msg_backup, ADMIN_ERR_MSG_SIZE);

  shm_br->magic = 0;
#if defined(WINDOWS)
  uw_shm_detach (shm_br);
#endif /* WINDOWS */
  uw_shm_destroy (master_shm_id);

  REMOVE_CUBRID_CONF (master_shm_id);

  return 0;
}

int
admin_add_cmd (int master_shm_id, const char *broker)
{
  T_SHM_BROKER *shm_br;
  T_SHM_APPL_SERVER *shm_appl_server;
  int i, br_index;
  int appl_shm_key = 0, as_index;
  char **env = NULL;
  int env_num;

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_ADMIN);
  if (shm_br == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      return -1;
    }
  br_index = -1;
  for (i = 0; i < shm_br->num_broker; i++)
    {
      if (strcasecmp (broker, shm_br->br_info[i].name) == 0)
	{
	  appl_shm_key = shm_br->br_info[i].appl_server_shm_id;
	  br_index = i;
	  break;
	}
    }
  if (br_index < 0)
    {
#if defined(FOR_ODBC_GATEWAY)
      sprintf (admin_err_msg, "Cannot find gateway [%s]", broker);
#else
      sprintf (admin_err_msg, "Cannot find broker [%s]", broker);
#endif
      uw_shm_detach (shm_br);
      return -1;
    }
  if (shm_br->br_info[br_index].shard_flag == ON)
    {
      uw_shm_detach (shm_br);
      return 0;
    }
  if (shm_br->br_info[br_index].direct_handoff == ON)
    {
      sprintf (admin_err_msg, "Cannot add an appl server: broker [%s] hands its connections to the database server",
	       broker);
      uw_shm_detach (shm_br);
      return -1;
    }

  if (shm_br->br_info[br_index].auto_add_appl_server == ON)
    {
      uw_shm_detach (shm_br);
      return 0;
    }

  shm_appl_server = (T_SHM_APPL_SERVER *) uw_shm_open (appl_shm_key, SHM_APPL_SERVER, SHM_MODE_ADMIN);
  if (shm_appl_server == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      uw_shm_detach (shm_br);
      return -1;
    }

  if (shm_br->br_info[br_index].appl_server_num >= shm_br->br_info[br_index].appl_server_max_num)
    {
      strcpy (admin_err_msg, "Cannot add appl server\n");
      uw_shm_detach (shm_br);
      uw_shm_detach (shm_appl_server);
      return -1;
    }

  as_index = shm_br->br_info[br_index].appl_server_num;

  (shm_br->br_info[br_index].appl_server_num)++;
  (shm_appl_server->num_appl_server)++;

  env = make_env (shm_br->br_info[br_index].source_env, &env_num);

  /* this process forks the CAS instead of the broker; give it the copy of cubrid.conf the broker loads */
  ENABLE_CUBRID_CONF_ENV (master_shm_id);

  as_activate (shm_br, &(shm_br->br_info[br_index]), shm_appl_server, &(shm_appl_server->as_info[as_index]), as_index,
	       env, env_num);

  shm_appl_server->as_info[as_index].service_flag = SERVICE_ON;

  uw_shm_detach (shm_appl_server);
  uw_shm_detach (shm_br);
  free_env (env, env_num);

  return 0;
}

int
admin_restart_cmd (int master_shm_id, const char *broker, int as_index)
{
  T_SHM_BROKER *shm_br = NULL;
  T_SHM_APPL_SERVER *shm_appl = NULL;
  int i, br_index, appl_shm_key;
  int pid;
  char **env = NULL;
  int env_num;
  char appl_server_shm_key_str[32];
  char appl_name[APPL_SERVER_NAME_MAX_SIZE];
#if !defined(WINDOWS)
  char argv0[128];
#endif /* !WINDOWS */

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_ADMIN);
  if (shm_br == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      goto restart_error;
    }
  br_index = -1;
  for (i = 0; i < shm_br->num_broker; i++)
    {
      if (strcasecmp (broker, shm_br->br_info[i].name) == 0)
	{
	  appl_shm_key = shm_br->br_info[i].appl_server_shm_id;
	  br_index = i;
	  break;
	}
    }
  if (br_index < 0)
    {
#if defined(FOR_ODBC_GATEWAY)
      sprintf (admin_err_msg, "Cannot find gateway [%s]\n", broker);
#else
      sprintf (admin_err_msg, "Cannot find broker [%s]\n", broker);
#endif
      goto restart_error;
    }
  if (shm_br->br_info[br_index].shard_flag == ON)
    {
      uw_shm_detach (shm_br);
      return 0;
    }
  if (shm_br->br_info[br_index].direct_handoff == ON)
    {
      sprintf (admin_err_msg,
	       "Cannot restart an appl server: broker [%s] hands its connections to the database server\n", broker);
      goto restart_error;
    }

  shm_appl = (T_SHM_APPL_SERVER *) uw_shm_open (appl_shm_key, SHM_APPL_SERVER, SHM_MODE_ADMIN);
  if (shm_appl == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      goto restart_error;
    }

  if (as_index < 1 || as_index > shm_br->br_info[br_index].appl_server_max_num)
    {
      strcpy (admin_err_msg, "Cannot restart appl server\n");
      goto restart_error;
    }
  as_index--;

  if (shm_appl->as_info[as_index].service_flag != SERVICE_ON)
    {
      uw_shm_detach (shm_appl);
      uw_shm_detach (shm_br);
      return 0;
    }

  if (IS_APPL_SERVER_TYPE_CAS (shm_br->br_info[br_index].appl_server))
    {
      /* A CAS that exits on SIGTERM writes pid 0 and UTS_STATUS_RESTART, and the broker may start a new CAS for it
       * before the kill returns. Leave the socket and pid files to the broker, and once the CAS can no longer
       * write here, have the broker restart whatever CAS the entry holds. */
      ut_kill_process (shm_appl->as_info[as_index].pid);

      shm_appl->as_info[as_index].uts_status = UTS_STATUS_RESTART;
      uw_shm_detach (shm_appl);
      uw_shm_detach (shm_br);
      return 0;
    }

  /* mutex entry section */
  shm_appl->as_info[as_index].mutex_flag[SHM_MUTEX_ADMIN] = TRUE;
  shm_appl->as_info[as_index].mutex_turn = SHM_MUTEX_BROKER;
  while ((shm_appl->as_info[as_index].mutex_flag[SHM_MUTEX_BROKER] == TRUE)
	 && (shm_appl->as_info[as_index].mutex_turn == SHM_MUTEX_BROKER))
    {				/* no-op */
#if defined(WINDOWS)
      int a;
      a = 0;
#endif /* WINDOWS */
    }

  shm_appl->as_info[as_index].uts_status = UTS_STATUS_BUSY;

  if (shm_appl->as_info[as_index].pid)
    {
      ut_kill_as_process (shm_appl->as_info[as_index].pid, shm_br->br_info[br_index].name, as_index,
			  shm_appl->shard_flag);
    }

  SLEEP_SEC (1);

  env = make_env (shm_br->br_info[br_index].source_env, &env_num);

  shm_appl->as_info[as_index].service_ready_flag = FALSE;

#if defined(WINDOWS)
  pid = 0;
#else /* WINDOWS */
  pid = fork ();
  if (pid < 0)
    {
      perror ("fork");
    }
#endif /* !WINDOWS */

  if (pid == 0)
    {
      if (env != NULL)
	{
	  for (i = 0; i < env_num; i++)
	    putenv (env[i]);
	}

      sprintf (appl_server_shm_key_str, "%s=%d", APPL_SERVER_SHM_KEY_STR, shm_br->br_info[br_index].appl_server_shm_id);
      putenv (appl_server_shm_key_str);
      strcpy (appl_name, shm_appl->appl_server_name);

#if !defined(WINDOWS)
      snprintf (argv0, sizeof (argv0) - 1, "%s_%s_%d", shm_br->br_info[br_index].name, appl_name, as_index + 1);
      uw_shm_detach (shm_br);
      uw_shm_detach (shm_appl);
#endif /* !WINDOWS */

#if defined(WINDOWS)
      pid = run_child (appl_name);
#else /* WINDOWS */
      if (execle (appl_name, argv0, NULL, environ) < 0)
	{
	  perror ("execle");
	}
      exit (0);
#endif /* !WINDOWS */
    }

  if (ut_is_appl_server_ready (pid, &shm_appl->as_info[as_index].service_ready_flag) == false)
    {
      snprintf_dots_truncate (admin_err_msg, ADMIN_ERR_MSG_SIZE, "Could not start the application server: %s\n",
			      shm_appl->appl_server_name);
      goto restart_error;
    }

  shm_appl->as_info[as_index].uts_status = UTS_STATUS_IDLE;
  shm_appl->as_info[as_index].pid = pid;

  shm_appl->as_info[as_index].reset_flag = FALSE;
  shm_appl->as_info[as_index].psize = getsize (shm_appl->as_info[as_index].pid);
  shm_appl->as_info[as_index].psize_time = time (NULL);
  shm_appl->as_info[as_index].last_access_time = time (NULL);
  shm_appl->as_info[as_index].transaction_start_time = (time_t) 0;
  shm_appl->as_info[as_index].clt_appl_name[0] = '\0';
  shm_appl->as_info[as_index].clt_req_path_info[0] = '\0';
  shm_appl->as_info[as_index].database_name[0] = '\0';
  shm_appl->as_info[as_index].database_host[0] = '\0';
  shm_appl->as_info[as_index].last_connect_time = 0;

  memset (&shm_appl->as_info[as_index].cas_clt_ip[0], 0x0, sizeof (shm_appl->as_info[as_index].cas_clt_ip));
  shm_appl->as_info[as_index].cas_clt_port = 0;
  shm_appl->as_info[as_index].driver_version[0] = '\0';

  /* mutex exit section */
  shm_appl->as_info[as_index].mutex_flag[SHM_MUTEX_ADMIN] = FALSE;

  uw_shm_detach (shm_appl);
  uw_shm_detach (shm_br);
  free_env (env, env_num);

  return 0;

restart_error:
  if (shm_appl)
    {
      uw_shm_detach (shm_appl);
    }
  if (shm_br)
    {
      uw_shm_detach (shm_br);
    }
  if (env)
    {
      free_env (env, env_num);
    }

  return -1;
}


int
admin_drop_cmd (int master_shm_id, const char *broker)
{
  T_SHM_BROKER *shm_br;
  T_SHM_APPL_SERVER *shm_appl_server;
  int br_index, i, appl_shm_key, as_index;

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_ADMIN);
  if (shm_br == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      return -1;
    }
  br_index = -1;
  for (i = 0; i < shm_br->num_broker; i++)
    {
      if (strcasecmp (broker, shm_br->br_info[i].name) == 0)
	{
	  appl_shm_key = shm_br->br_info[i].appl_server_shm_id;
	  br_index = i;
	  break;
	}
    }
  if (br_index < 0)
    {
#if defined(FOR_ODBC_GATEWAY)
      sprintf (admin_err_msg, "Cannot find gateway [%s]", broker);
#else
      sprintf (admin_err_msg, "Cannot find broker [%s]", broker);
#endif
      uw_shm_detach (shm_br);
      return -1;
    }
  if (shm_br->br_info[br_index].shard_flag == ON)
    {
      uw_shm_detach (shm_br);
      return 0;
    }
  if (shm_br->br_info[br_index].direct_handoff == ON)
    {
      sprintf (admin_err_msg, "Cannot drop an appl server: broker [%s] hands its connections to the database server",
	       broker);
      uw_shm_detach (shm_br);
      return -1;
    }

  shm_appl_server = (T_SHM_APPL_SERVER *) uw_shm_open (appl_shm_key, SHM_APPL_SERVER, SHM_MODE_ADMIN);
  if (shm_appl_server == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      uw_shm_detach (shm_br);
      return -1;
    }

  if (shm_br->br_info[br_index].appl_server_num <= 0)
    {
      strcpy (admin_err_msg, "Cannot drop appl server");
      uw_shm_detach (shm_br);
      uw_shm_detach (shm_appl_server);
      return -1;
    }

  if (shm_br->br_info[br_index].auto_add_appl_server == ON)
    goto finale;

  as_index = shm_br->br_info[br_index].appl_server_num - 1;
  shm_appl_server->as_info[as_index].service_flag = SERVICE_OFF;

  while (1)
    {
      if (shm_appl_server->as_info[as_index].service_flag == SERVICE_OFF_ACK)
	break;
      SLEEP_MILISEC (0, 500);
    }

  (shm_br->br_info[br_index].appl_server_num)--;
  (shm_appl_server->num_appl_server)--;

  as_inactivate (&shm_appl_server->as_info[as_index], shm_br->br_info[br_index].name, shm_appl_server->shard_flag);

finale:
  uw_shm_detach (shm_br);
  uw_shm_detach (shm_appl_server);

  return 0;
}

int
admin_on_cmd (int master_shm_id, const char *broker_name)
{
  int i, res = 0;
  char upper_broker_name[BROKER_NAME_LEN];
  T_SHM_BROKER *shm_br;
  T_SHM_APPL_SERVER *shm_as_p = NULL;
  T_SHM_PROXY *shm_proxy_p = NULL;

  admin_warn_msg[0] = '\0';

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_ADMIN);
  if (shm_br == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      return -1;
    }

  for (i = 0; i < shm_br->num_broker; i++)
    {
      if (shm_br->br_info[i].shard_flag == OFF)
	{
	  continue;
	}

      get_upper_str (upper_broker_name, BROKER_NAME_LEN, shm_br->br_info[i].name);

      snprintf (shard_db_password_env_str[i], sizeof (shard_db_password_env_str[i]), "%s_SHARD_DB_PASSWORD=",
		upper_broker_name);
      putenv (shard_db_password_env_str[i]);
    }

  ENABLE_CUBRID_CONF_ENV (master_shm_id);

  for (i = 0; i < shm_br->num_broker; i++)
    {
      shm_proxy_p = NULL;

      if (strcmp (shm_br->br_info[i].name, broker_name) == 0)
	{
	  if (shm_br->br_info[i].service_flag == ON)
	    {
#if defined(FOR_ODBC_GATEWAY)
	      sprintf (admin_err_msg, "Gateway[%s] is already running", broker_name);
#else
	      sprintf (admin_err_msg, "Broker[%s] is already running", broker_name);
#endif
	      uw_shm_detach (shm_br);
	      return -1;
	    }
	  else
	    {
#if !defined(WINDOWS)
	      if (shm_br->br_info[i].use_SSL == ON && admin_check_ssl_files () < 0)
		{
		  uw_shm_detach (shm_br);
		  return -1;
		}
#endif /* !WINDOWS */

	      if (shm_br->br_info[i].shard_flag == ON)
		{
		  shm_proxy_p = shard_shm_initialize_shm_proxy (&(shm_br->br_info[i]));

		  if (shm_proxy_p == NULL)
		    {
		      sprintf (admin_err_msg, "%s: failed to initialize proxy", broker_name);

		      res = -1;
		      break;
		    }

		  if (shard_shm_check_max_file_open_limit (&shm_br->br_info[i], shm_proxy_p) < 0)
		    {
		      res = -1;
		      break;
		    }
		}

	      shm_as_p = broker_shm_initialize_shm_as (&(shm_br->br_info[i]), shm_proxy_p);
	      if (shm_as_p == NULL)
		{
		  sprintf (admin_err_msg, "%s: cannot create shared memory", broker_name);

		  res = -1;
		  break;
		}

	      if (access_control_set_shm (shm_as_p, &shm_br->br_info[i], shm_br, admin_err_msg) < 0)
		{
		  res = -1;
		  break;
		}

	      res = br_activate (&(shm_br->br_info[i]), master_shm_id, shm_br);

	      if (shm_br->br_info[i].shard_flag == ON && res == 0)
		{
		  res = check_shard_conn (shm_as_p, shm_proxy_p);
		}
	    }
	  break;
	}
    }

  if (res < 0)
    {
      char err_msg_backup[ADMIN_ERR_MSG_SIZE];

      /* if shm_as_p == NULL then, it is expected that failed creating shared memory */
      if (shm_as_p == NULL)
	{
	  if (shm_br->br_info[i].shard_flag == ON && shm_proxy_p)
	    {
	      uw_shm_detach (shm_proxy_p);

	      uw_shm_destroy (shm_br->br_info[i].proxy_shm_id);
	    }

	  uw_shm_detach (shm_br);

	  return -1;
	}

      memcpy (err_msg_backup, admin_err_msg, ADMIN_ERR_MSG_SIZE);

      br_inactivate (&(shm_br->br_info[i]));

      uw_shm_destroy ((shm_br->br_info[i].appl_server_shm_id));
      if (shm_br->br_info[i].shard_flag == ON)
	{
	  uw_shm_destroy ((shm_br->br_info[i].proxy_shm_id));
	}

      memcpy (admin_err_msg, err_msg_backup, ADMIN_ERR_MSG_SIZE);
    }

  if (i >= shm_br->num_broker)
    {
#if defined(FOR_ODBC_GATEWAY)
      sprintf (admin_err_msg, "Cannot find gateway [%s]", broker_name);
#else
      sprintf (admin_err_msg, "Cannot find broker [%s]", broker_name);
#endif
      res = -1;
    }

  uw_shm_detach (shm_br);
  if (shm_as_p)
    {
      uw_shm_detach (shm_as_p);
    }
  if (shm_proxy_p)
    {
      uw_shm_detach (shm_proxy_p);
    }

  return res;
}

int
admin_off_cmd (int master_shm_id, const char *broker_name)
{
  int i, res;
  T_SHM_BROKER *shm_br;

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_ADMIN);
  if (shm_br == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      return -1;
    }

#if !defined(WINDOWS)
  if (shm_br->owner_uid != getuid ())
    {
#if defined(FOR_ODBC_GATEWAY)
      strcpy (admin_err_msg, "Cannot stop gateway. (Not owner)");
#else
      strcpy (admin_err_msg, "Cannot stop broker. (Not owner)");
#endif
      return -1;
    }
#endif /* !WINDOWS */

  DISABLE_CUBRID_CONF_ENV (master_shm_id);

  for (i = 0; i < shm_br->num_broker; i++)
    {
      if (strcmp (shm_br->br_info[i].name, broker_name) == 0)
	{
	  if (shm_br->br_info[i].service_flag == OFF)
	    {
#if defined(FOR_ODBC_GATEWAY)
	      sprintf (admin_err_msg, "Gateway[%s] is not running", broker_name);
#else
	      sprintf (admin_err_msg, "Broker[%s] is not running", broker_name);
#endif
	      uw_shm_detach (shm_br);
	      return -1;
	    }
	  else
	    {
	      res = br_inactivate (&(shm_br->br_info[i]));
	      if (res < 0)
		{
#if defined(FOR_ODBC_GATEWAY)
		  sprintf (admin_err_msg, "Cannot inactivate gateway [%s]", broker_name);
#else
		  sprintf (admin_err_msg, "Cannot inactivate broker [%s]", broker_name);
#endif
		  uw_shm_detach (shm_br);
		  return -1;
		}
	      else
		{
		  uw_shm_destroy ((shm_br->br_info[i].appl_server_shm_id));
		  if (shm_br->br_info[i].shard_flag == ON)
		    {
		      uw_shm_destroy ((shm_br->br_info[i].proxy_shm_id));
		    }
		}
	    }
	  break;
	}
    }

  if (i >= shm_br->num_broker)
    {
#if defined(FOR_ODBC_GATEWAY)
      sprintf (admin_err_msg, "Cannot find gateway [%s]", broker_name);
#else
      sprintf (admin_err_msg, "Cannot find broker [%s]", broker_name);
#endif
      uw_shm_detach (shm_br);
      return -1;
    }

  uw_shm_detach (shm_br);
  return 0;
}

#if !defined (WINDOWS)
/*
 * admin_session_control () - ask a DIRECT_HANDOFF broker to give its conf to its sessions, or to reset them
 *   return: 0, or -1 with admin_err_msg set
 *   shm_key(in): the broker's appl shm key, which names its session control socket
 *   op(in): BRD_CONTROL_CONFIG, BRD_CONTROL_RESET or BRD_CONTROL_SESSION_LOG
 *   session_log(in): what BRD_CONTROL_SESSION_LOG changes; NULL with another op
 */
static int
admin_session_control (int shm_key, unsigned int op, const BRD_CONTROL_SESSION_LOG_BODY * session_log)
{
  char directory[BROKER_PATH_MAX];
  struct sockaddr_un address;
  struct timeval timeout = { 60, 0 };
  int fd, result = -1;

  memset (&address, 0, sizeof (address));
  address.sun_family = AF_UNIX;
  get_cubrid_file (FID_SOCK_DIR, directory, sizeof (directory));
  if ((size_t) snprintf (address.sun_path, sizeof (address.sun_path), BRD_CONTROL_SOCKET_FORMAT, directory, shm_key)
      >= sizeof (address.sun_path))
    {
      sprintf (admin_err_msg, "The broker's session control socket path is too long");
      return -1;
    }
  fd = socket (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    {
      sprintf (admin_err_msg, "Cannot open the broker's session control socket: %s", strerror (errno));
      return -1;
    }
  (void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout));
  (void) setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof (timeout));
  if (connect (fd, (struct sockaddr *) &address, sizeof (address)) != 0
      || send (fd, &op, sizeof (op), MSG_NOSIGNAL) != (ssize_t) sizeof (op)
      || (session_log != NULL
	  && send (fd, session_log, sizeof (*session_log), MSG_NOSIGNAL) != (ssize_t) sizeof (*session_log))
      || recv (fd, &result, sizeof (result), MSG_WAITALL) != (ssize_t) sizeof (result))
    {
      sprintf (admin_err_msg, "The broker did not answer on its session control socket: %s", strerror (errno));
      result = -1;
    }
  else if (result < 0)
    {
      /* the shared memory holds the new value: sessions handed over from now on have it */
      sprintf (admin_err_msg, "A database server did not answer: some sessions keep the previous setting");
    }
  else if (session_log != NULL && result == 0)
    {
      sprintf (admin_err_msg, "Invalid cas number : %d", session_log->log_index);
      result = -1;
    }
  close (fd);
  return result < 0 ? -1 : 0;
}
#endif /* !WINDOWS */

int
admin_reset_cmd (int master_shm_id, const char *broker_name)
{
  bool reset_next = FALSE;
  int i, j, k, as_index, br_index;
  T_SHM_BROKER *shm_br;
  T_SHM_APPL_SERVER *shm_as_p;
  T_SHM_PROXY *proxy_p = NULL;
  T_PROXY_INFO *proxy_info_p;
  T_SHARD_INFO *shard_info_p;

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_ADMIN);
  if (shm_br == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      return -1;
    }

  br_index = -1;
  for (i = 0; i < shm_br->num_broker; i++)
    {
      if (strcmp (shm_br->br_info[i].name, broker_name) == 0)
	{
	  if (shm_br->br_info[i].service_flag == OFF)
	    {
#if defined(FOR_ODBC_GATEWAY)
	      sprintf (admin_err_msg, "Gateway[%s] is not running", broker_name);
#else
	      sprintf (admin_err_msg, "Broker[%s] is not running", broker_name);
#endif
	      uw_shm_detach (shm_br);
	      return -1;
	    }
	  else
	    {
	      br_index = i;
	    }
	  break;
	}
    }

  if (br_index < 0)
    {
#if defined(FOR_ODBC_GATEWAY)
      sprintf (admin_err_msg, "Cannot find gateway [%s]", broker_name);
#else
      sprintf (admin_err_msg, "Cannot find broker [%s]", broker_name);
#endif
      uw_shm_detach (shm_br);
      return -1;
    }

#if !defined (WINDOWS)
  if (shm_br->br_info[br_index].direct_handoff == ON)
    {
      /* no CAS to flag: the broker tells the servers that hold its sessions */
      int result = admin_session_control (shm_br->br_info[br_index].appl_server_shm_id, BRD_CONTROL_RESET, NULL);

      uw_shm_detach (shm_br);
      return result;
    }
#endif /* !WINDOWS */

  shm_as_p =
    (T_SHM_APPL_SERVER *) uw_shm_open (shm_br->br_info[br_index].appl_server_shm_id, SHM_APPL_SERVER, SHM_MODE_ADMIN);
  if (shm_as_p == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      uw_shm_detach (shm_br);
      return -1;
    }
  assert (shm_as_p->num_appl_server <= APPL_SERVER_NUM_LIMIT);

  if (shm_br->br_info[br_index].shard_flag == ON)
    {
      proxy_p = (T_SHM_PROXY *) uw_shm_open (shm_br->br_info[br_index].proxy_shm_id, SHM_PROXY, SHM_MODE_ADMIN);

      if (proxy_p == NULL)
	{
	  SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
	  uw_shm_detach (shm_br);
	  uw_shm_detach (shm_as_p);
	  return -1;
	}

      for (j = 0; j < proxy_p->num_proxy; j++)
	{
	  proxy_info_p = shard_shm_find_proxy_info (proxy_p, j);

	  for (k = 0; k < proxy_info_p->num_shard_conn; k++)
	    {
	      shard_info_p = shard_shm_find_shard_info (proxy_info_p, k);

	      as_index = shard_info_p->num_appl_server / 2;
	      as_index = MAX (1, as_index);

	      for (i = 0; i < as_index; i++)
		{
		  shm_as_p->as_info[i + shard_info_p->as_info_index_base].reset_flag = TRUE;
		}

	      while (1)
		{
		  for (i = 0; i < as_index; i++)
		    {
		      if (shm_as_p->as_info[i + shard_info_p->as_info_index_base].reset_flag == FALSE)
			{
			  reset_next = TRUE;
			  break;
			}
		      SLEEP_MILISEC (0, 10);
		    }

		  if (reset_next)
		    {
		      break;
		    }
		}

	      for (i = as_index; i < shard_info_p->num_appl_server; i++)
		{
		  shm_as_p->as_info[i + shard_info_p->as_info_index_base].reset_flag = TRUE;
		}
	    }
	}
      uw_shm_detach (proxy_p);
    }
  else
    {
      int limit_appl_index = shm_br->br_info[br_index].appl_server_max_num;

      if (limit_appl_index > APPL_SERVER_NUM_LIMIT)
	{
	  limit_appl_index = APPL_SERVER_NUM_LIMIT;
	}

      for (i = 0; i < limit_appl_index; i++)
	{
	  shm_as_p->as_info[i].reset_flag = TRUE;
	}
    }

  uw_shm_detach (shm_as_p);
  uw_shm_detach (shm_br);
  return 0;
}

int
admin_info_cmd (int master_shm_id)
{
  T_SHM_BROKER *shm_br;

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_MONITOR);
  if (shm_br == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      return -1;
    }

  broker_config_dump (stdout, shm_br->br_info, shm_br->num_broker, master_shm_id, shm_br->admin_log_file);

  uw_shm_detach (shm_br);
  return 0;
}

/* `cubrid broker qr status [broker-name]`
 *   or
 * `cubrid broker qr <add|reload|disable|enable> <broker-name> <user@dbname/file>`.
 *
 * status lists the rules (broker optional); the other subcommands require a broker and a
 * rulepath, and act on the running broker's replace segment (see query_replace.c).
 */
int
admin_qr_cmd (int master_shm_id, QRCMD subcmd, const char *subcmd_str, const char *broker_name, const char *rulepath)
{
  T_SHM_BROKER *shm_br;
  int i, rc = 0;
  char msg[BROKER_PATH_MAX + 256];

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_MONITOR);
  if (shm_br == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      return -1;
    }

  if (subcmd == QRCMD_STATUS)
    {
      int matched = 0;

      for (i = 0; i < shm_br->num_broker; i++)
	{
	  if (broker_name != NULL && strcasecmp (broker_name, shm_br->br_info[i].name) != 0)
	    {
	      continue;
	    }
	  matched = 1;

	  fprintf (stdout, "%% %s\n", shm_br->br_info[i].name);
	  if (shm_br->br_info[i].shard_flag == ON || shm_br->br_info[i].appl_server == APPL_SERVER_CAS_CGW)
	    {
	      fprintf (stdout, "  query replace not applicable\n");
	    }
	  else if (shm_br->br_info[i].service_flag != ON)
	    {
	      fprintf (stdout, "  broker is not running\n");
	    }
	  else
	    {
	      qr_admin_dump_info (stdout, &shm_br->br_info[i]);
	    }
	  fprintf (stdout, "\n");
	}

      if (broker_name != NULL && matched == 0)
	{
	  snprintf (admin_err_msg, sizeof (admin_err_msg), "Cannot find broker [%s]", broker_name);
	  rc = -1;
	}
    }
  else
    {
      /* cubrid broker qr <add|reload|disable|enable> <broker-name> <rulepath> */
      for (i = 0; i < shm_br->num_broker; i++)
	{
	  if (strcasecmp (broker_name, shm_br->br_info[i].name) == 0)
	    {
	      break;
	    }
	}

      if (i == shm_br->num_broker)
	{
	  snprintf (admin_err_msg, sizeof (admin_err_msg), "Cannot find broker [%s]", broker_name);
	  rc = -1;
	  goto error;
	}
      else if (shm_br->br_info[i].service_flag != ON)
	{
	  snprintf (admin_err_msg, sizeof (admin_err_msg), "broker [%s] is not running", broker_name);
	  rc = -1;
	  goto error;
	}
      else if (shm_br->br_info[i].shard_flag == ON || shm_br->br_info[i].appl_server == APPL_SERVER_CAS_CGW)
	{
	  snprintf (admin_err_msg, sizeof (admin_err_msg), "query replace is not applicable for broker [%s]",
		    broker_name);
	  rc = -1;
	  goto error;
	}
      else if (shm_br->br_info[i].query_replace_rule[0] == '\0')
	{
	  /* the subcommands below resolve .qr.lock and the rule file under this directory,
	   * so it must be configured */
	  snprintf (admin_err_msg, sizeof (admin_err_msg),
		    "query replace is not enabled for broker [%s]; set QUERY_REPLACE_RULE in cubrid_broker.conf",
		    broker_name);
	  rc = -1;
	  goto error;
	}

      msg[0] = '\0';
      switch (subcmd)
	{
	case QRCMD_ADD:
	  rc = qr_admin_add (&shm_br->br_info[i], rulepath, msg, sizeof (msg));
	  break;
	case QRCMD_RELOAD:
	  rc = qr_admin_reload (&shm_br->br_info[i], rulepath, msg, sizeof (msg));
	  break;
	case QRCMD_DISABLE:
	  rc = qr_admin_disable (&shm_br->br_info[i], rulepath, msg, sizeof (msg));
	  break;
	case QRCMD_ENABLE:
	  rc = qr_admin_enable (&shm_br->br_info[i], rulepath, msg, sizeof (msg));
	  break;
	default:
	  snprintf (msg, sizeof (msg), "unknown subcommand");
	  rc = -1;
	  break;
	}

      /* a warning about an earlier command, so it is shown whether or not this one succeeded;
       * the rule log already has it */
      if (qr_admin_get_warning ()[0] != '\0')
	{
	  fprintf (stdout, "warning: %s\n", qr_admin_get_warning ());
	}

      if (rc < 0)
	{
	  char reason[BROKER_PATH_MAX + 256 + 64];

	  snprintf (admin_err_msg, sizeof (admin_err_msg), "%s", msg);
	  snprintf (reason, sizeof (reason), "qr %s failed: %s", subcmd_str, msg);
	  qr_rule_log_write (&shm_br->br_info[i], false, false, rulepath, reason);
	}
      else
	{
	  /* on success msg carries a policy warning (the rule loaded, but see the rule log) */
	  if (msg[0] != '\0')
	    {
	      fprintf (stdout, "warning: %s\n", msg);
	      qr_rule_log_write (&shm_br->br_info[i], false, true, rulepath, msg);
	    }
	  if (qr_admin_get_note ()[0] != '\0')
	    {
	      fprintf (stdout, "%s\n", qr_admin_get_note ());
	    }
	  fprintf (stdout, "Command completed successfully. Run 'qr status' to verify.\n");
	}
    }

error:
  uw_shm_detach (shm_br);

  return rc;
}

static bool
key_isdigit (const char *value)
{
  const char *p = value;

  while (char_isdigit (*p))
    {
      p++;
    }

  if (*p == '\0')
    {
      return true;
    }
  else
    {
      return false;
    }
}

static int
make_sp_value (SP_VALUE * value_p, char *shard_key)
{
  int length = (int) strlen (shard_key);
  char *end;

  if (key_isdigit (shard_key))
    {
      errno = 0;
      value_p->integer = strtoll (shard_key, &end, 10);
      if (errno == ERANGE || *end != '\0')
	{
	  return -1;
	}

      value_p->type = VT_INTEGER;
    }
  else
    {
      value_p->string.value = (char *) malloc (sizeof (char) * (length + 1));
      if (value_p->string.value == NULL)
	{
	  return -1;
	}
      memcpy (value_p->string.value, shard_key, length);
      value_p->type = VT_STRING;
      value_p->string.length = length;
      value_p->string.value[length] = '\0';
    }

  return 0;
}

static void
print_usage (void)
{
#if defined(FOR_ODBC_GATEWAY)
  printf ("shard_getid -b <gateway-name> [-f] shard-key\n");
  printf ("\t-b shard gateway name\n");
#else
  printf ("shard_getid -b <broker-name> [-f] shard-key\n");
  printf ("\t-b shard broker name\n");
#endif
  printf ("\t-f full information\n");
}

int
admin_getid_cmd (int master_shm_id, int argc, const char **argv)
{
  int i, error, optchar;
  int br_index, buf_len;
  int appl_server_shm_id;
  int shard_key_id;
  bool full_info_flag = false;
  const char *shard_key;
  const char *key_column;
  char buf[LINE_MAX];
  char line_buf[LINE_MAX];
  char broker_name[BROKER_NAME_LEN] = { 0 };
  T_BROKER_INFO *br_info_p;
  T_SHM_BROKER *shm_br = NULL;
  T_SHM_SHARD_KEY *shm_key_p = NULL;
  T_SHM_SHARD_CONN *shm_conn_p = NULL;
  T_SHARD_KEY *key_p = NULL;
  T_SHARD_KEY_RANGE *range_p = NULL;
  SP_VALUE value;

  if (argc == 3 && strcmp (argv[2], "--version") == 0)
    {
      fprintf (stderr, "VERSION %s\n", rel_build_number ());
      return 0;
    }

  while ((optchar = getopt (argc, (char *const *) argv, "b:fh?")) != EOF)
    {
      switch (optchar)
	{
	case 'b':
	  strncpy (broker_name, optarg, BROKER_NAME_LEN);
	  broker_name[BROKER_NAME_LEN - 1] = '\0';
	  break;
	case 'f':
	  full_info_flag = true;
	  break;
	case 'h':
	case '?':
	  print_usage ();
	  return 0;
	  break;
	}
    }

  if (argc < 5)
    {
      print_usage ();
      goto getid_error;
    }

  shard_key = argv[argc - 1];

  if (strcmp (broker_name, "") == 0)
    {
#if defined(FOR_ODBC_GATEWAY)
      sprintf (admin_err_msg, "Gateway name is null.\n");
#else
      sprintf (admin_err_msg, "Broker name is null.\n");
#endif
      print_usage ();
      goto getid_error;
    }

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_ADMIN);
  if (shm_br == NULL)
    {
      sprintf (admin_err_msg, "Failed to open master shared memory.\n");
      goto getid_error;
    }

  br_index = -1;
  for (i = 0; i < shm_br->num_broker; i++)
    {
      if (strcmp (shm_br->br_info[i].name, broker_name) == 0)
	{
	  if (shm_br->br_info[i].service_flag == OFF)
	    {
#if defined(FOR_ODBC_GATEWAY)
	      sprintf (admin_err_msg, "Gateway [%s] is not running.\n", broker_name);
#else
	      sprintf (admin_err_msg, "Broker [%s] is not running.\n", broker_name);
#endif
	      goto getid_error;
	    }
	  else
	    {
	      br_index = i;
	    }
	  break;
	}
    }

  if (br_index < 0)
    {
#if defined(FOR_ODBC_GATEWAY)
      sprintf (admin_err_msg, "Cannot find shard gateway [%s].\n", broker_name);
#else
      sprintf (admin_err_msg, "Cannot find shard broker [%s].\n", broker_name);
#endif
      goto getid_error;
    }

  br_info_p = &(shm_br->br_info[br_index]);

  if (br_info_p->shard_flag == OFF)
    {
      uw_shm_detach (shm_br);
      return 0;
    }

  appl_server_shm_id = br_info_p->appl_server_shm_id;

  shm_proxy_p = (T_SHM_PROXY *) uw_shm_open (br_info_p->proxy_shm_id, SHM_PROXY, SHM_MODE_ADMIN);

  if (shm_proxy_p == NULL)
    {
      sprintf (admin_err_msg, "Failed to get shm proxy info.\n");
      goto getid_error;
    }

  shm_key_p = shard_metadata_get_key (shm_proxy_p);
  if (shm_key_p == NULL)
    {
      sprintf (admin_err_msg, "Failed to get shm metadata shard key info.\n");
      goto getid_error;
    }

  shm_conn_p = shard_metadata_get_conn (shm_proxy_p);
  if (shm_conn_p == NULL)
    {
      sprintf (admin_err_msg, "Failed to get shm metadata connection info.\n");
      goto getid_error;
    }

  error = register_fn_get_shard_key ();
  if (error)
    {
      sprintf (admin_err_msg, "Failed to register shard hashing function.\n");
      goto getid_error;
    }

  error = make_sp_value (&value, (char *) shard_key);
  if (error)
    {
      sprintf (admin_err_msg, "Failed to make shard key value.\n");
      goto getid_error;
    }

  key_p = (T_SHARD_KEY *) (&(shm_key_p->shard_key[0]));
  key_column = key_p->key_column;

  shard_key_id = proxy_find_shard_id_by_hint_value (&value, key_column);
  if (shard_key_id < 0)
    {
      sprintf (admin_err_msg, "Failed to find shard key id.\n");
      goto getid_error;
    }

  range_p = shard_metadata_find_shard_range (shm_key_p, (char *) key_column, shard_key_id);
  if (range_p == NULL)
    {
      sprintf (admin_err_msg, "Unable to find shm shard range. (key:%s, key_id:%d).\n", key_column, shard_key_id);
      goto getid_error;
    }

  /* SHARD ID INFORMATION */
  buf_len = 0;
  buf_len += sprintf (buf + buf_len, "%% %s\n", broker_name);
  buf_len += sprintf (buf + buf_len, " SHARD_ID : %d, ", range_p->shard_id);
  buf_len += sprintf (buf + buf_len, "SHARD_KEY : %s", shard_key);
  if (full_info_flag == true)
    {
      buf_len += sprintf (buf + buf_len, ", KEY_COLUMN : %s", key_column);
    }
  buf_len += sprintf (buf + buf_len, "\n");
  printf ("%s", buf);

  /* SHARD KEY CONFIG */
  if (full_info_flag == true)
    {
      /* print directly: each name can be longer than buf */
      printf (" MODULAR : %d, ", shm_proxy_p->shard_key_modular);
      printf ("LIBRARY_NAME : %s, ",
	      (shm_proxy_p->shard_key_library_name[0] == 0) ? "NOT DEFINED" : shm_proxy_p->shard_key_library_name);
      printf ("FUNCTION_NAME : %s \n",
	      (shm_proxy_p->shard_key_function_name[0] == 0) ? "NOT DEFINED" : shm_proxy_p->shard_key_function_name);
    }

  /* RANGE STATISTICS */
  if (full_info_flag == true)
    {
      buf_len = 0;
      buf_len += sprintf (buf + buf_len, " RANGE STATISTICS : %s\n", key_p->key_column);
      printf ("%s", buf);

      buf_len = 0;
      buf_len += sprintf (buf + buf_len, "%5s ~ ", "MIN");
      buf_len += sprintf (buf + buf_len, "%5s : ", "MAX");
      buf_len += sprintf (buf + buf_len, "%10s", "SHARD");
      for (i = 0; i < buf_len; i++)
	{
	  line_buf[i] = '-';
	}
      line_buf[i] = '\0';
      printf ("\t%s\n", buf);
      printf ("\t%s\n", line_buf);

      buf_len = 0;
      buf_len += sprintf (buf + buf_len, "\t%5d ~ %5d : %10d\n", range_p->min, range_p->max, range_p->shard_id);
      printf ("%s\n", buf);
    }

  /* CONNECTION INFOMATION */
  if (full_info_flag == true)
    {
      buf_len = 0;
      buf_len += sprintf (buf + buf_len, " SHARD CONNECTION : \n");
      printf ("%s", buf);

      buf_len = 0;
      buf_len += sprintf (buf + buf_len, "%8s ", "SHARD_ID");
      buf_len += sprintf (buf + buf_len, "%16s ", "DB NAME");
      buf_len += sprintf (buf + buf_len, "%24s ", "CONNECTION_INFO");
      for (i = 0; i < buf_len; i++)
	{
	  line_buf[i] = '-';
	}
      line_buf[i] = '\0';
      printf ("\t%s\n", buf);
      printf ("\t%s\n", line_buf);

      for (i = 0; i < shm_conn_p->num_shard_conn; i++)
	{
	  if (range_p->shard_id == shm_conn_p->shard_conn[i].shard_id)
	    {
	      buf_len = 0;
	      buf_len += sprintf (buf + buf_len, "%8d ", shm_conn_p->shard_conn[i].shard_id);
	      buf_len += sprintf (buf + buf_len, "%16s ", shm_conn_p->shard_conn[i].db_name);
	      buf_len += sprintf (buf + buf_len, "%24s ", shm_conn_p->shard_conn[i].db_conn_info);
	      printf ("\t%s\n", buf);
	    }
	}
    }

  uw_shm_detach (shm_proxy_p);
  uw_shm_detach (shm_br);

  return 0;

getid_error:
  if (shm_br)
    {
      uw_shm_detach (shm_br);
    }
  if (shm_proxy_p)
    {
      uw_shm_detach (shm_proxy_p);
    }

  return -1;
}

#if !defined (WINDOWS)
/*
 * admin_session_log_change () - broker_changer <broker> <N> SQL_LOG <mode>: the session of a
 *                               DIRECT_HANDOFF broker that writes <broker>_<N>.sql.log takes the mode, until the
 *                               broker's SQL_LOG setting changes
 *   return: 0, or -1 with admin_err_msg set
 */
int
admin_session_log_change (int master_shm_id, const char *br_name, int log_index,
			  const char *conf_name, const char *conf_value)
{
  BRD_CONTROL_SESSION_LOG_BODY body;
  T_SHM_BROKER *shm_br;
  int i, shm_key = 0, result;

  if (strcasecmp (conf_name, "SQL_LOG") != 0)
    {
      sprintf (admin_err_msg, "Only SQL_LOG is changed for one session");
      return -1;
    }
  memset (&body, 0, sizeof (body));
  body.sql_log_mode = conf_get_value_sql_log_mode (conf_value);
  if (body.sql_log_mode < 0)
    {
      sprintf (admin_err_msg, "invalid value : %s", conf_value);
      return -1;
    }
  body.log_index = log_index;

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_ADMIN);
  if (shm_br == NULL)
    {
      sprintf (admin_err_msg, "Broker is not started.");
      return -1;
    }
  for (i = 0; i < shm_br->num_broker; i++)
    {
      if (strcasecmp (br_name, shm_br->br_info[i].name) == 0)
	{
	  break;
	}
    }
  if (i == shm_br->num_broker)
    {
      sprintf (admin_err_msg, "Cannot find Broker [%s]", br_name);
    }
  else if (shm_br->br_info[i].service_flag == OFF)
    {
      sprintf (admin_err_msg, "Broker [%s] is not running.", br_name);
    }
  else if (shm_br->br_info[i].direct_handoff != ON)
    {
      sprintf (admin_err_msg, "Broker [%s] is not a DIRECT_HANDOFF broker: it has no sessions", br_name);
    }
  else
    {
      shm_key = shm_br->br_info[i].appl_server_shm_id;
    }
  uw_shm_detach (shm_br);
  if (shm_key == 0)
    {
      return -1;
    }
  result = admin_session_control (shm_key, BRD_CONTROL_SESSION_LOG, &body);
  return result;
}
#endif /* !WINDOWS */

int
admin_conf_change (int master_shm_id, const char *br_name, const char *conf_name, const char *conf_value, int as_number)
{
  int i, br_index;
  T_SHM_BROKER *shm_br = NULL;
  T_SHM_APPL_SERVER *shm_as_p = NULL;
  T_BROKER_INFO *br_info_p = NULL;
  T_SHM_PROXY *shm_proxy_p = NULL;
  char path_org[BROKER_PATH_MAX] = { 0, };
  char path_new[BROKER_PATH_MAX] = { 0, };

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_ADMIN);
  if (shm_br == NULL)
    {
#if defined(FOR_ODBC_GATEWAY)
      sprintf (admin_err_msg, "Gateway is not started.");
#else
      sprintf (admin_err_msg, "Broker is not started.");
#endif
      goto set_conf_error;
    }

  br_index = -1;
  for (i = 0; i < shm_br->num_broker; i++)
    {
      if (strcasecmp (br_name, shm_br->br_info[i].name) == 0)
	{
	  br_index = i;
	  break;
	}
    }
  if (br_index < 0)
    {
#if defined(FOR_ODBC_GATEWAY)
      sprintf (admin_err_msg, "Cannot find Gateway [%s]", br_name);
#else
      sprintf (admin_err_msg, "Cannot find Broker [%s]", br_name);
#endif
      goto set_conf_error;
    }

  if (shm_br->br_info[br_index].service_flag == OFF)
    {
#if defined(FOR_ODBC_GATEWAY)
      sprintf (admin_err_msg, "Gateway [%s] is not running.", br_name);
#else
      sprintf (admin_err_msg, "Broker [%s] is not running.", br_name);
#endif
      goto set_conf_error;
    }

  br_info_p = &(shm_br->br_info[br_index]);
  shm_as_p = (T_SHM_APPL_SERVER *) uw_shm_open (br_info_p->appl_server_shm_id, SHM_APPL_SERVER, SHM_MODE_ADMIN);

  if (shm_as_p == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      goto set_conf_error;
    }
  assert (shm_as_p->num_appl_server <= APPL_SERVER_NUM_LIMIT);

  if (br_info_p->shard_flag == ON)
    {
      shm_proxy_p = (T_SHM_PROXY *) uw_shm_open (br_info_p->proxy_shm_id, SHM_PROXY, SHM_MODE_ADMIN);

      if (shm_proxy_p == NULL)
	{
	  SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
	  goto set_conf_error;
	}
    }

  if (br_info_p->direct_handoff == ON && as_number > 0)
    {
      sprintf (admin_err_msg, "A DIRECT_HANDOFF broker has no CAS: the setting is changed for the whole broker");
      goto set_conf_error;
    }

  if (strcasecmp (conf_name, "SQL_LOG") == 0)
    {
      char sql_log_mode;

      sql_log_mode = conf_get_value_sql_log_mode (conf_value);
      if (sql_log_mode < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      shm_as_p->sql_log_change_count++;

      if (br_info_p->shard_flag == ON)
	{
	  br_info_p->sql_log_mode = sql_log_mode;
	  shm_as_p->sql_log_mode = sql_log_mode;

	  if (shard_shm_set_param_as_in_proxy (shm_proxy_p, conf_name, conf_value, ALL_PROXY, ALL_SHARD, ALL_AS) < 0)
	    {
	      goto set_conf_error;
	    }
	}
      else
	{
	  if (as_number <= 0)
	    {
	      shm_br->br_info[br_index].sql_log_mode = sql_log_mode;
	      shm_as_p->sql_log_mode = sql_log_mode;
	      for (i = 0; i < shm_br->br_info[br_index].appl_server_max_num; i++)
		{
		  shm_as_p->as_info[i].cur_sql_log_mode = sql_log_mode;
		  shm_as_p->as_info[i].cas_log_reset = CAS_LOG_RESET_REOPEN;
		}
	    }
	  else
	    {
	      if (as_number > shm_as_p->num_appl_server)
		{
		  sprintf (admin_err_msg, "Invalid cas number : %d", as_number);
		  goto set_conf_error;
		}
	      shm_as_p->as_info[as_number - 1].cur_sql_log_mode = sql_log_mode;
	      shm_as_p->as_info[as_number - 1].cas_log_reset = CAS_LOG_RESET_REOPEN;
	    }
	}
    }
  else if (strcasecmp (conf_name, "SLOW_LOG") == 0)
    {
      char slow_log_mode;

      slow_log_mode = conf_get_value_table_on_off (conf_value);
      if (slow_log_mode < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      if (br_info_p->shard_flag == ON)
	{
	  br_info_p->slow_log_mode = slow_log_mode;
	  shm_as_p->slow_log_mode = slow_log_mode;

	  if (shard_shm_set_param_as_in_proxy (shm_proxy_p, conf_name, conf_value, ALL_PROXY, ALL_SHARD, ALL_AS) < 0)
	    {
	      goto set_conf_error;
	    }
	}
      else
	{
	  if (as_number <= 0)
	    {
	      shm_br->br_info[br_index].slow_log_mode = slow_log_mode;
	      shm_as_p->slow_log_mode = slow_log_mode;
	      for (i = 0; i < shm_br->br_info[br_index].appl_server_max_num; i++)
		{
		  shm_as_p->as_info[i].cur_slow_log_mode = slow_log_mode;
		  shm_as_p->as_info[i].cas_slow_log_reset = CAS_LOG_RESET_REOPEN;
		}
	    }
	  else
	    {
	      if (as_number > shm_as_p->num_appl_server)
		{
		  sprintf (admin_err_msg, "Invalid cas number : %d", as_number);
		  goto set_conf_error;
		}
	      shm_as_p->as_info[as_number - 1].cur_slow_log_mode = slow_log_mode;
	      shm_as_p->as_info[as_number - 1].cas_slow_log_reset = CAS_LOG_RESET_REOPEN;
	    }
	}
    }
  else if (strcasecmp (conf_name, "ACCESS_MODE") == 0)
    {
      char access_mode = conf_get_value_access_mode (conf_value);

      if (access_mode == -1)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      if (br_info_p->access_mode == access_mode)
	{
	  sprintf (admin_err_msg, "same as previous value : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->access_mode = access_mode;
      shm_as_p->access_mode = access_mode;

      if (br_info_p->shard_flag == ON)
	{
	  if (shard_shm_set_param_as_in_proxy (shm_proxy_p, conf_name, conf_value, ALL_PROXY, ALL_SHARD, ALL_AS) < 0)
	    {
	      goto set_conf_error;
	    }
	}
      else
	{
	  for (i = 0; i < shm_as_p->num_appl_server && i < APPL_SERVER_NUM_LIMIT; i++)
	    {
	      shm_as_p->as_info[i].reset_flag = TRUE;
	    }
	}
    }
  else if (strcasecmp (conf_name, "CONNECT_ORDER") == 0)
    {
      int connect_order;

      connect_order = conf_get_value_connect_order (conf_value);
      if (connect_order == -1)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}

      if (br_info_p->connect_order == connect_order)
	{
	  sprintf (admin_err_msg, "same as previous value : %s", conf_value);
	  goto set_conf_error;
	}

      br_info_p->connect_order = connect_order;
      shm_as_p->connect_order = connect_order;

      if (br_info_p->shard_flag == ON)
	{
	  if (shard_shm_set_param_as_in_proxy (shm_proxy_p, conf_name, conf_value, ALL_PROXY, ALL_SHARD, ALL_AS) < 0)
	    {
	      goto set_conf_error;
	    }
	}
      else
	{
	  for (i = 0; i < shm_as_p->num_appl_server && i < APPL_SERVER_NUM_LIMIT; i++)
	    {
	      shm_as_p->as_info[i].reset_flag = TRUE;
	    }
	}
    }
  else if (strcasecmp (conf_name, "MAX_NUM_DELAYED_HOSTS_LOOKUP") == 0)
    {
      int max_num_delayed_hosts_lookup = 0, result;

      result = parse_int (&max_num_delayed_hosts_lookup, conf_value, 10);

      if (result != 0 || max_num_delayed_hosts_lookup < DEFAULT_MAX_NUM_DELAYED_HOSTS_LOOKUP)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}

      if (br_info_p->max_num_delayed_hosts_lookup == max_num_delayed_hosts_lookup)
	{
	  sprintf (admin_err_msg, "same as previous value : %s", conf_value);
	  goto set_conf_error;
	}

      br_info_p->max_num_delayed_hosts_lookup = max_num_delayed_hosts_lookup;
      shm_as_p->max_num_delayed_hosts_lookup = max_num_delayed_hosts_lookup;
    }
  else if (strcasecmp (conf_name, "RECONNECT_TIME") == 0)
    {
      int rctime;

      rctime = (int) ut_time_string_to_sec (conf_value, "sec");
      if (rctime < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}

      br_info_p->cas_rctime = rctime;
      shm_as_p->cas_rctime = rctime;
    }
  else if (strcasecmp (conf_name, "SQL_LOG_USER") == 0 || strcasecmp (conf_name, "SQL_LOG_CLIENT_IP") == 0)
    {
      bool is_user = strcasecmp (conf_name, "SQL_LOG_USER") == 0;

      if (br_info_p->direct_handoff != ON)
	{
	  sprintf (admin_err_msg, "%s is a setting of a DIRECT_HANDOFF broker", conf_name);
	  goto set_conf_error;
	}
      if (strlen (conf_value) >= SQL_LOG_LIST_MAX)
	{
	  sprintf (admin_err_msg, "value is too long : %s", conf_name);
	  goto set_conf_error;
	}
      strcpy (is_user ? br_info_p->sql_log_user : br_info_p->sql_log_client_ip, conf_value);
      strcpy (is_user ? shm_as_p->sql_log_user : shm_as_p->sql_log_client_ip, conf_value);
      shm_as_p->sql_log_change_count++;
    }
  else if (strcasecmp (conf_name, "SQL_LOG_MAX_SIZE") == 0)
    {
      int sql_log_max_size;

      sql_log_max_size = (int) ut_size_string_to_kbyte (conf_value, "K");

      if (sql_log_max_size <= 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      else if (sql_log_max_size > MAX_SQL_LOG_MAX_SIZE)
	{
	  sprintf (admin_err_msg, "value is out of range : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->sql_log_max_size = sql_log_max_size;
      shm_as_p->sql_log_max_size = sql_log_max_size;
    }
  else if (strcasecmp (conf_name, "LONG_QUERY_TIME") == 0)
    {
      float long_query_time;

      long_query_time = (float) ut_time_string_to_sec (conf_value, "sec");

      if (long_query_time < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      else if (long_query_time > LONG_QUERY_TIME_LIMIT)
	{
	  sprintf (admin_err_msg, "value is out of range : %s", conf_value);
	  goto set_conf_error;
	}

      br_info_p->long_query_time = (int) (long_query_time * 1000.0);
      shm_as_p->long_query_time = (int) (long_query_time * 1000.0);
    }
  else if (strcasecmp (conf_name, "LONG_TRANSACTION_TIME") == 0)
    {
      float long_transaction_time;

      long_transaction_time = (float) ut_time_string_to_sec (conf_value, "sec");

      if (long_transaction_time < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      else if (long_transaction_time > LONG_TRANSACTION_TIME_LIMIT)
	{
	  sprintf (admin_err_msg, "value is out of range : %s", conf_value);
	  goto set_conf_error;
	}

      br_info_p->long_transaction_time = (int) (long_transaction_time * 1000.0);
      shm_as_p->long_transaction_time = (int) (long_transaction_time * 1000.0);
    }
  else if (strcasecmp (conf_name, "APPL_SERVER_MAX_SIZE") == 0)
    {
      int max_size;

      max_size = (int) ut_size_string_to_kbyte (conf_value, "M");

      if (max_size < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}

      if (max_size > 0 && max_size > (shm_br->br_info[br_index].appl_server_hard_limit))
	{
	  sprintf (admin_err_msg,
		   "CONFIGURATION WARNING - the APPL_SERVER_MAX_SIZE (%dM)"
		   " is greater than the APPL_SERVER_MAX_SIZE_HARD_LIMIT (%dM)", max_size / ONE_K,
		   shm_as_p->appl_server_hard_limit / ONE_K);
	}

      br_info_p->appl_server_max_size = max_size;
      shm_as_p->appl_server_max_size = max_size;
    }
  else if (strcasecmp (conf_name, "APPL_SERVER_MAX_SIZE_HARD_LIMIT") == 0)
    {
      int hard_limit;
      int max_hard_limit;

      hard_limit = (int) ut_size_string_to_kbyte (conf_value, "M");

      max_hard_limit = INT_MAX;
      if (hard_limit <= 0)
	{
	  sprintf (admin_err_msg, "APPL_SERVER_MAX_SIZE_HARD_LIMIT must be between 1 and %d", max_hard_limit / ONE_K);
	  goto set_conf_error;
	}

      if (hard_limit < shm_br->br_info[br_index].appl_server_max_size)
	{
	  sprintf (admin_err_msg,
		   "CONFIGURATION WARNING - the APPL_SERVER_MAX_SIZE_HARD_LIMIT (%dM) "
		   "is smaller than the APPL_SERVER_MAX_SIZE (%dM)", hard_limit / ONE_K,
		   shm_as_p->appl_server_max_size / ONE_K);
	}

      br_info_p->appl_server_hard_limit = hard_limit;
      shm_as_p->appl_server_hard_limit = hard_limit;
    }
  else if (strcasecmp (conf_name, "LOG_BACKUP") == 0)
    {
      int log_backup;

      log_backup = conf_get_value_table_on_off (conf_value);
      if (log_backup < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->log_backup = log_backup;
    }
  else if (strcasecmp (conf_name, "TIME_TO_KILL") == 0)
    {
      int time_to_kill;

      time_to_kill = (int) ut_time_string_to_sec (conf_value, "sec");
      if (time_to_kill <= 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->time_to_kill = time_to_kill;
    }
  else if (strcasecmp (conf_name, "ACCESS_LOG") == 0)
    {
      int access_log_flag;

      access_log_flag = conf_get_value_table_on_off (conf_value);
      if (access_log_flag < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->access_log = access_log_flag;
      shm_as_p->access_log = access_log_flag;
    }
  else if (strcasecmp (conf_name, "ACCESS_LOG_MAX_SIZE") == 0)
    {
      int size;

      /*
       * Use "KB" as unit, because MAX_ACCESS_LOG_MAX_SIZE uses this unit.
       * the range of the config value should be verified to avoid the invalid setting.
       */
      size = (int) ut_size_string_to_kbyte (conf_value, "K");

      if (size < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      else if (size > MAX_ACCESS_LOG_MAX_SIZE)
	{
	  sprintf (admin_err_msg, "value is out of range : %s", conf_value);
	  goto set_conf_error;
	}


      br_info_p->access_log_max_size = size;
      shm_as_p->access_log_max_size = size;
    }
  else if (strcasecmp (conf_name, "KEEP_CONNECTION") == 0)
    {
      int keep_con;

      keep_con = conf_get_value_keep_con (conf_value);
      if (keep_con < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->keep_connection = keep_con;
      shm_as_p->keep_connection = keep_con;
    }
  else if (strcasecmp (conf_name, "SQL_LOG2") == 0)
    {
      int val, result;

      result = parse_int (&val, conf_value, 10);
      if (result != 0 || val < SQL_LOG2_NONE || val > SQL_LOG2_MAX)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->sql_log2 = val;
      shm_as_p->sql_log2 = val;
    }
  else if (strcasecmp (conf_name, "STATEMENT_POOLING") == 0)
    {
      int val;

      val = conf_get_value_table_on_off (conf_value);
      if (val < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->statement_pooling = val;
      shm_as_p->statement_pooling = val;
    }
  else if (strcasecmp (conf_name, "MULTI_STATEMENT_UNEXECUTED") == 0)
    {
      int val;

      val = conf_get_value_multi_stmt_unexecuted (conf_value);
      if (val < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      /* a CAS reads it at each execution, so its connection need not be reset */
      br_info_p->multi_stmt_unexecuted = (char) val;
      shm_as_p->multi_stmt_unexecuted = (char) val;
    }
  else if (strcasecmp (conf_name, "JDBC_CACHE") == 0)
    {
      int val;

      val = conf_get_value_table_on_off (conf_value);
      if (val < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->jdbc_cache = val;
      shm_as_p->jdbc_cache = val;
    }
  else if (strcasecmp (conf_name, "JDBC_CACHE_HINT_ONLY") == 0)
    {
      int val;

      val = conf_get_value_table_on_off (conf_value);
      if (val < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->jdbc_cache_only_hint = val;
      shm_as_p->jdbc_cache_only_hint = val;
    }
  else if (strcasecmp (conf_name, "JDBC_CACHE_LIFE_TIME") == 0)
    {
      int val;

      val = atoi (conf_value);
      br_info_p->jdbc_cache_life_time = val;
      shm_as_p->jdbc_cache_life_time = val;
    }
  else if (strcasecmp (conf_name, "CCI_PCONNECT") == 0)
    {
      int val;

      val = conf_get_value_table_on_off (conf_value);
      if (val < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->cci_pconnect = val;
      shm_as_p->cci_pconnect = val;
    }
  else if (strcasecmp (conf_name, "MAX_QUERY_TIMEOUT") == 0)
    {
      int val;

      val = (int) ut_time_string_to_sec (conf_value, "sec");

      if (val < 0)
	{
	  sprintf (admin_err_msg, "invalid value: %s", conf_value);
	  goto set_conf_error;
	}
      else if (val > MAX_QUERY_TIMEOUT_LIMIT)
	{
	  sprintf (admin_err_msg, "value is out of range : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->query_timeout = val;
      shm_as_p->query_timeout = val;
    }
  else if (strcasecmp (conf_name, "SHARD_PROXY_LOG") == 0)
    {
      char proxy_log_mode;

      if (br_info_p->shard_flag == OFF)
	{
	  sprintf (admin_err_msg, "%s is only supported on shard", conf_name);
	  goto set_conf_error;
	}

      assert (shm_proxy_p != NULL);

      proxy_log_mode = conf_get_value_proxy_log_mode (conf_value);
      if (proxy_log_mode < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}

      br_info_p->proxy_log_mode = proxy_log_mode;

      if (shard_shm_set_param_proxy (shm_proxy_p, conf_name, conf_value, ALL_PROXY) < 0)
	{
	  goto set_conf_error;
	}
    }
  else if (strcasecmp (conf_name, "SHARD_PROXY_LOG_MAX_SIZE") == 0)
    {
      int proxy_log_max_size;

      if (br_info_p->shard_flag == OFF)
	{
	  sprintf (admin_err_msg, "%s is only supported on shard", conf_name);
	  goto set_conf_error;
	}

      proxy_log_max_size = (int) ut_size_string_to_kbyte (conf_value, "K");

      if (proxy_log_max_size <= 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      else if (proxy_log_max_size > MAX_PROXY_LOG_MAX_SIZE)
	{
	  sprintf (admin_err_msg, "value is out of range : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->proxy_log_max_size = proxy_log_max_size;
      shm_as_p->proxy_log_max_size = proxy_log_max_size;
    }
  else if (strcasecmp (conf_name, "TRIGGER_ACTION") == 0)
    {
      int old_val, val;

      val = conf_get_value_table_on_off (conf_value);
      if (val < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}

      old_val = br_info_p->trigger_action_flag;

      br_info_p->trigger_action_flag = val;
      shm_as_p->trigger_action_flag = val;

      if (br_info_p->shard_flag == ON)
	{
	  if (shard_shm_set_param_as_in_proxy (shm_proxy_p, conf_name, conf_value, ALL_PROXY, ALL_SHARD, ALL_AS) < 0)
	    {
	      br_info_p->trigger_action_flag = old_val;
	      shm_as_p->trigger_action_flag = old_val;
	      goto set_conf_error;
	    }
	}
      else
	{
	  for (i = 0; i < shm_as_p->num_appl_server && i < APPL_SERVER_NUM_LIMIT; i++)
	    {
	      shm_as_p->as_info[i].reset_flag = TRUE;
	    }
	}
    }
  else if (strcasecmp (conf_name, "PREFERRED_HOSTS") == 0)
    {
      char *host_name = (char *) conf_value;
      size_t host_name_len = 0;

      host_name_len = strlen (host_name);

      if (host_name_len >= BROKER_INFO_NAME_MAX || host_name_len >= SHM_APPL_SERVER_NAME_MAX)
	{
	  sprintf (admin_err_msg, "The length of the host name is too long.");
	  goto set_conf_error;
	}

      if (strncasecmp (br_info_p->preferred_hosts, host_name, host_name_len) == 0)
	{
	  sprintf (admin_err_msg, "same as previous value : %s", host_name);
	  goto set_conf_error;
	}

      strcpy (br_info_p->preferred_hosts, host_name);
      strcpy (shm_as_p->preferred_hosts, host_name);
    }
  else if (strcasecmp (conf_name, "MAX_PREPARED_STMT_COUNT") == 0)
    {
      int err_code = 0;
      int stmt_cnt = 0;

      err_code = parse_int (&stmt_cnt, conf_value, 10);
      if (err_code < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}

      if (stmt_cnt < 1)
	{
	  sprintf (admin_err_msg, "value is out of range : %s", conf_value);
	  goto set_conf_error;
	}

      if (br_info_p->max_prepared_stmt_count == stmt_cnt)
	{
	  sprintf (admin_err_msg, "same as previous value : %s", conf_value);
	  goto set_conf_error;
	}

      if (br_info_p->max_prepared_stmt_count > stmt_cnt)
	{
	  sprintf (admin_err_msg, "cannot be decreased below the previous value '%d' : %s",
		   br_info_p->max_prepared_stmt_count, conf_value);
	  goto set_conf_error;
	}

      br_info_p->max_prepared_stmt_count = stmt_cnt;
      shm_as_p->max_prepared_stmt_count = stmt_cnt;
    }
  else if (strcasecmp (conf_name, "SESSION_TIMEOUT") == 0)
    {
      int session_timeout = 0;

      session_timeout = (int) ut_time_string_to_sec ((char *) conf_value, "sec");
      if (session_timeout < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}

      if (br_info_p->session_timeout == session_timeout)
	{
	  sprintf (admin_err_msg, "same as previous value : %s", conf_value);
	  goto set_conf_error;
	}

      br_info_p->session_timeout = session_timeout;
      shm_as_p->session_timeout = session_timeout;
    }
  else if (strcasecmp (conf_name, "ERROR_LOG_DIR") == 0)
    {
      char *err_log_dir = (char *) conf_value;
      size_t err_log_dir_len = 0;

      err_log_dir_len = strlen (err_log_dir);

      if (err_log_dir_len >= CONF_LOG_FILE_LEN)
	{
	  sprintf (admin_err_msg, "The length of ERROR_LOG_DIR is too long.");
	  goto set_conf_error;
	}

      ut_cd_root_dir ();	/* change the working directory to $CUBRID */

      memset (path_org, 0x00, BROKER_PATH_MAX);
      memset (path_new, 0x00, BROKER_PATH_MAX);

      MAKE_FILEPATH (path_org, br_info_p->err_log_dir, BROKER_PATH_MAX);
      MAKE_FILEPATH (path_new, err_log_dir, BROKER_PATH_MAX);

#if defined(WINDOWS)
      if (strcasecmp (path_org, path_new) == 0)
#else
      if (strcmp (path_org, path_new) == 0)
#endif
	{
	  sprintf (admin_err_msg, "same as previous value : %s", err_log_dir);
	  goto set_conf_error;
	}

      broker_create_dir (path_new);
      if (access (path_new, F_OK) < 0)
	{
	  sprintf (admin_err_msg, "cannot access the path : %s", path_new);
	  goto set_conf_error;
	}

      ut_cd_work_dir ();	/* change the working directory to $CUBRID/bin */

      strcpy (br_info_p->err_log_dir, path_new);
      strcpy (shm_as_p->err_log_dir, path_new);

      for (i = 0; i < shm_as_p->num_appl_server && i < APPL_SERVER_NUM_LIMIT; i++)
	{
	  shm_as_p->as_info[i].cas_err_log_reset = CAS_LOG_RESET_REOPEN;
	}
    }
  else if (strcasecmp (conf_name, "LOG_DIR") == 0)
    {
      char *log_dir = (char *) conf_value;
      size_t log_dir_len = 0;

      log_dir_len = strlen (log_dir);

      if (log_dir_len >= CONF_LOG_FILE_LEN)
	{
	  sprintf (admin_err_msg, "The length of LOG_DIR is too long.");
	  goto set_conf_error;
	}

      ut_cd_root_dir ();	/* change the working directory to $CUBRID */

      memset (path_org, 0x00, BROKER_PATH_MAX);
      memset (path_new, 0x00, BROKER_PATH_MAX);

      MAKE_FILEPATH (path_org, br_info_p->log_dir, BROKER_PATH_MAX);
      MAKE_FILEPATH (path_new, log_dir, BROKER_PATH_MAX);

#if defined(WINDOWS)
      if (strcasecmp (path_org, path_new) == 0)
#else
      if (strcmp (path_org, path_new) == 0)
#endif
	{
	  sprintf (admin_err_msg, "same as previous value : %s", log_dir);
	  goto set_conf_error;
	}

      broker_create_dir (path_new);
      if (access (path_new, F_OK) < 0)
	{
	  sprintf (admin_err_msg, "cannot access the path : %s", path_new);
	  goto set_conf_error;
	}

      ut_cd_work_dir ();	/* change the working directory to $CUBRID/bin */

      strcpy (br_info_p->log_dir, path_new);
      strcpy (shm_as_p->log_dir, path_new);

      for (i = 0; i < shm_as_p->num_appl_server && i < APPL_SERVER_NUM_LIMIT; i++)
	{
	  shm_as_p->as_info[i].cas_log_reset = CAS_LOG_RESET_REOPEN;
	}
    }
  else if (strcasecmp (conf_name, "SLOW_LOG_DIR") == 0)
    {
      char *slow_log_dir = (char *) conf_value;
      size_t slow_log_dir_len = 0;

      slow_log_dir_len = strlen (slow_log_dir);

      if (slow_log_dir_len >= CONF_LOG_FILE_LEN)
	{
	  sprintf (admin_err_msg, "The length of SLOW_LOG_DIR is too long.");
	  goto set_conf_error;
	}

      ut_cd_root_dir ();	/* change the working directory to $CUBRID */

      memset (path_org, 0x00, BROKER_PATH_MAX);
      memset (path_new, 0x00, BROKER_PATH_MAX);

      MAKE_FILEPATH (path_org, br_info_p->slow_log_dir, BROKER_PATH_MAX);
      MAKE_FILEPATH (path_new, slow_log_dir, BROKER_PATH_MAX);

#if defined(WINDOWS)
      if (strcasecmp (path_org, path_new) == 0)
#else
      if (strcmp (path_org, path_new) == 0)
#endif
	{
	  sprintf (admin_err_msg, "same as previous value : %s", slow_log_dir);
	  goto set_conf_error;
	}

      broker_create_dir (path_new);
      if (access (path_new, F_OK) < 0)
	{
	  sprintf (admin_err_msg, "cannot access the path : %s", path_new);
	  goto set_conf_error;
	}

      ut_cd_work_dir ();	/* change the working directory to $CUBRID/bin */

      strcpy (br_info_p->slow_log_dir, path_new);
      strcpy (shm_as_p->slow_log_dir, path_new);

      for (i = 0; i < shm_as_p->num_appl_server && i < APPL_SERVER_NUM_LIMIT; i++)
	{
	  shm_as_p->as_info[i].cas_slow_log_reset = CAS_LOG_RESET_REOPEN;
	}
    }
  else if (strcasecmp (conf_name, "ENABLE_MONITOR_SERVER") == 0)
    {
      int monitor_server_flag;

      monitor_server_flag = conf_get_value_table_on_off (conf_value);
      if (monitor_server_flag < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", conf_value);
	  goto set_conf_error;
	}
      br_info_p->monitor_server_flag = monitor_server_flag;
      shm_as_p->monitor_server_flag = monitor_server_flag;
    }
  else
    {
      sprintf (admin_err_msg, "unknown keyword %s", conf_name);
      goto set_conf_error;
    }

#if !defined (WINDOWS)
  if (br_info_p->direct_handoff == ON
      && admin_session_control (br_info_p->appl_server_shm_id, BRD_CONTROL_CONFIG, NULL) < 0)
    {
      goto set_conf_error;
    }
#endif /* !WINDOWS */

  if (shm_proxy_p)
    {
      uw_shm_detach (shm_proxy_p);
    }
  if (shm_as_p)
    {
      uw_shm_detach (shm_as_p);
    }
  if (shm_br)
    {
      uw_shm_detach (shm_br);
    }
  return 0;

set_conf_error:
  if (shm_proxy_p)
    {
      uw_shm_detach (shm_proxy_p);
    }
  if (shm_as_p)
    {
      uw_shm_detach (shm_as_p);
    }
  if (shm_br)
    {
      uw_shm_detach (shm_br);
    }
  return -1;
}

int
admin_del_cas_log (int master_shmid, const char *broker, int asid)
{
  T_SHM_BROKER *shm_br = NULL;
  T_SHM_APPL_SERVER *shm_appl = NULL;
  int i, br_index;
  int appl_shm_key;

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shmid, SHM_BROKER, SHM_MODE_ADMIN);
  if (shm_br == NULL)
    {
      goto error;
    }

  br_index = -1;
  for (i = 0; i < shm_br->num_broker; i++)
    {
      if (strcasecmp (broker, shm_br->br_info[i].name) == 0)
	{
	  appl_shm_key = shm_br->br_info[i].appl_server_shm_id;
	  br_index = i;
	  break;
	}
    }
  if (br_index < 0)
    {
      goto error;
    }

  shm_appl = (T_SHM_APPL_SERVER *) uw_shm_open (appl_shm_key, SHM_APPL_SERVER, SHM_MODE_ADMIN);
  if (shm_appl == NULL)
    goto error;

  if (asid < 1 || asid > shm_br->br_info[br_index].appl_server_max_num)
    goto error;
  asid--;

  if (shm_appl->as_info[asid].service_flag != SERVICE_ON
      || (IS_NOT_APPL_SERVER_TYPE_CAS (shm_br->br_info[br_index].appl_server)))
    {
      goto error;
    }

  shm_appl->as_info[asid].cas_log_reset = CAS_LOG_RESET_REMOVE;

  uw_shm_detach (shm_appl);
  uw_shm_detach (shm_br);
  return 0;

error:
  if (shm_appl)
    uw_shm_detach (shm_appl);
  if (shm_br)
    uw_shm_detach (shm_br);
  return -1;
}

void
admin_init_env ()
{
  int i, j;
  char *p;
  const char *clt_envs[] = { SID_ENV_STR,
    PATH_INFO_ENV_STR,
    REQUEST_METHOD_ENV_STR,
    CONTENT_LENGTH_ENV_STR,
    DELIMITER_ENV_STR,
    OUT_FILE_NAME_ENV_STR,
    CLT_APPL_NAME_ENV_STR,
    SESSION_REQUEST_ENV_STR,
    QUERY_STRING_ENV_STR,
    REMOTE_ADDR_ENV_STR,
    NULL
  };

  for (i = 0; environ[i] != NULL; i++)
    {
      p = strchr (environ[i], '=');
      if (p == NULL)
	{
	  environ[i] = (char *) "DUMMY_ENV=VISION_THREE";
	  continue;
	}
      for (j = 0; clt_envs[j] != NULL; j++)
	{
	  if (strncmp (environ[i], clt_envs[j], strlen (clt_envs[j])) == 0)
	    {
	      environ[i] = (char *) "DUMMY_ENV=VISION_THREE";
	      break;
	    }
	}
    }
}

int
admin_acl_status_cmd (int master_shm_id, const char *broker_name)
{
  int i, j, k, m;
  int br_index;
  T_SHM_BROKER *shm_br;
  T_SHM_APPL_SERVER *shm_appl;
  char line_buf[LINE_MAX];
  char str[70];
  int len = 0;

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_MONITOR);

  if (shm_br == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      return -1;
    }

  br_index = -1;
  if (broker_name != NULL)
    {
      for (i = 0; i < shm_br->num_broker; i++)
	{
	  if (strcmp (shm_br->br_info[i].name, broker_name) == 0)
	    {
	      br_index = i;
	      break;
	    }
	}
      if (br_index == -1)
	{
#if defined(FOR_ODBC_GATEWAY)
	  sprintf (admin_err_msg, "Cannot find gateway [%s]\n", broker_name);
#else
	  sprintf (admin_err_msg, "Cannot find broker [%s]\n", broker_name);
#endif
	  uw_shm_detach (shm_br);
	  return -1;
	}
    }

  fprintf (stdout, "ACCESS_CONTROL=%s\n", (shm_br->access_control) ? "ON" : "OFF");
  fprintf (stdout, "ACCESS_CONTROL_FILE=%s\n", shm_br->access_control_file);
  fprintf (stdout, "ACCESS_CONTROL_DEFAULT_POLICY=%s\n\n", (shm_br->acl_default_policy) ? "ALLOW" : "DENY");

  if (shm_br->access_control == false || shm_br->access_control_file[0] == '\0')
    {
      uw_shm_detach (shm_br);
      return 0;
    }

  if (br_index < 0)
    {
      for (i = 0; i < shm_br->num_broker; i++)
	{
	  if (shm_br->br_info[i].service_flag == OFF)
	    {
	      continue;
	    }

	  shm_appl =
	    (T_SHM_APPL_SERVER *) uw_shm_open (shm_br->br_info[i].appl_server_shm_id, SHM_APPL_SERVER,
					       SHM_MODE_MONITOR);
	  if (shm_appl == NULL)
	    {
	      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
	      uw_shm_detach (shm_br);
	      return -1;
	    }

	  for (j = 0; j < shm_appl->num_access_info; j++)
	    {
	      fprintf (stdout, "%s:%s:%s\n", shm_appl->access_info[j].dbname, shm_appl->access_info[j].dbuser,
		       shm_appl->access_info[j].ip_files);

	      len = 0;
	      len += sprintf (line_buf + len, "%16s ", "CLIENT IP");
	      len += sprintf (line_buf + len, "%25s", "LAST ACCESS TIME");
	      fprintf (stdout, "%s\n", line_buf);

	      for (k = 0; k < len; k++)
		{
		  line_buf[k] = '=';
		}
	      line_buf[k] = '\0';
	      fprintf (stdout, "%s\n", line_buf);

	      for (k = 0; k < shm_appl->access_info[j].ip_info.num_list; k++)
		{
		  int address_index = k * IP_BYTE_COUNT;

		  len = 0;
		  for (m = 0; m < shm_appl->access_info[j].ip_info.address_list[address_index]; m++)
		    {
		      len +=
			sprintf (str + len, "%d%s",
				 shm_appl->access_info[j].ip_info.address_list[address_index + m + 1],
				 ((m != 3) ? "." : ""));
		    }

		  if (m != 4)
		    {
		      len += sprintf (str + len, "*");
		    }

		  len = sprintf (line_buf, "%16.16s ", str);

		  if (shm_appl->access_info[j].ip_info.last_access_time[k] != 0)
		    {
		      struct tm cur_tm;
		      localtime_r (&shm_appl->access_info[j].ip_info.last_access_time[k], &cur_tm);
		      cur_tm.tm_year += 1900;

		      sprintf (str, "%02d-%02d-%02d %02d:%02d:%02d", cur_tm.tm_year, cur_tm.tm_mon + 1, cur_tm.tm_mday,
			       cur_tm.tm_hour, cur_tm.tm_min, cur_tm.tm_sec);
		      len += sprintf (line_buf + len, "%25.25s", str);
		    }

		  fprintf (stdout, "%s\n", line_buf);
		}
	      fprintf (stdout, "\n");
	    }
	  fprintf (stdout, "\n");
	  uw_shm_detach (shm_appl);
	}
    }
  else
    {
      shm_appl =
	(T_SHM_APPL_SERVER *) uw_shm_open (shm_br->br_info[br_index].appl_server_shm_id, SHM_APPL_SERVER,
					   SHM_MODE_MONITOR);
      if (shm_appl == NULL)
	{
	  SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
	  uw_shm_detach (shm_br);
	  return -1;
	}

      fprintf (stdout, "[%%%s]\n", shm_appl->broker_name);

      for (j = 0; j < shm_appl->num_access_info; j++)
	{
	  fprintf (stdout, "%s:%s:%s\n", shm_appl->access_info[j].dbname, shm_appl->access_info[j].dbuser,
		   shm_appl->access_info[j].ip_files);

	  len = 0;
	  len += sprintf (line_buf + len, "%16s ", "CLIENT IP");
	  len += sprintf (line_buf + len, "%25s", "LAST ACCESS TIME");
	  fprintf (stdout, "%s\n", line_buf);

	  for (k = 0; k < len; k++)
	    {
	      line_buf[k] = '=';
	    }
	  line_buf[k] = '\0';
	  fprintf (stdout, "%s\n", line_buf);

	  for (k = 0; k < shm_appl->access_info[j].ip_info.num_list; k++)
	    {
	      int address_index = k * IP_BYTE_COUNT;

	      len = 0;
	      for (m = 0; m < shm_appl->access_info[j].ip_info.address_list[address_index]; m++)
		{
		  len +=
		    sprintf (str + len, "%d%s", shm_appl->access_info[j].ip_info.address_list[address_index + m + 1],
			     ((m != 3) ? "." : ""));
		}

	      if (m != 4)
		{
		  len += sprintf (str + len, "*");
		}

	      len = sprintf (line_buf, "%16.16s ", str);

	      if (shm_appl->access_info[j].ip_info.last_access_time[k] != 0)
		{
		  struct tm cur_tm;
		  localtime_r (&shm_appl->access_info[j].ip_info.last_access_time[k], &cur_tm);
		  cur_tm.tm_year += 1900;

		  sprintf (str, "%02d-%02d-%02d %02d:%02d:%02d", cur_tm.tm_year, cur_tm.tm_mon + 1, cur_tm.tm_mday,
			   cur_tm.tm_hour, cur_tm.tm_min, cur_tm.tm_sec);
		  len += sprintf (line_buf + len, "%25.25s", str);
		}

	      fprintf (stdout, "%s\n", line_buf);
	    }
	  fprintf (stdout, "\n");
	}
      fprintf (stdout, "\n");
      uw_shm_detach (shm_appl);
    }

  uw_shm_detach (shm_br);
  return 0;
}

int
admin_acl_reload_cmd (int master_shm_id, const char *broker_name)
{
  int i;
  int br_index;
  T_SHM_BROKER *shm_br;
  T_SHM_APPL_SERVER *shm_appl;
  char *access_file_name;

  shm_br = (T_SHM_BROKER *) uw_shm_open (master_shm_id, SHM_BROKER, SHM_MODE_ADMIN);

  if (shm_br == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      return -1;
    }

  br_index = -1;
  if (broker_name != NULL)
    {
      for (i = 0; i < shm_br->num_broker; i++)
	{
	  if (strcmp (shm_br->br_info[i].name, broker_name) == 0)
	    {
	      br_index = i;
	      break;
	    }
	}
      if (br_index == -1)
	{
#if defined(FOR_ODBC_GATEWAY)
	  sprintf (admin_err_msg, "Cannot find gateway [%s]\n", broker_name);
#else
	  sprintf (admin_err_msg, "Cannot find broker [%s]\n", broker_name);
#endif
	  uw_shm_detach (shm_br);
	  return -1;
	}
    }

  if (shm_br->access_control == false || shm_br->access_control_file[0] == '\0')
    {
      uw_shm_detach (shm_br);
      return 0;
    }

  set_cubrid_file (FID_ACCESS_CONTROL_FILE, shm_br->access_control_file);
  access_file_name = get_cubrid_file_ptr (FID_ACCESS_CONTROL_FILE);

  if (br_index < 0)
    {
      for (i = 0; i < shm_br->num_broker; i++)
	{
	  if (shm_br->br_info[i].service_flag == OFF)
	    {
	      continue;
	    }

	  shm_appl =
	    (T_SHM_APPL_SERVER *) uw_shm_open (shm_br->br_info[i].appl_server_shm_id, SHM_APPL_SERVER, SHM_MODE_ADMIN);
	  if (shm_appl == NULL)
	    {
	      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
	      uw_shm_detach (shm_br);
	      return -1;
	    }
	  if (access_control_read_config_file (shm_appl, access_file_name, admin_err_msg, shm_br) != 0)
	    {
	      uw_shm_detach (shm_appl);
	      uw_shm_detach (shm_br);
	      return -1;
	    }
	  uw_shm_detach (shm_appl);
	}
    }
  else
    {
      shm_appl =
	(T_SHM_APPL_SERVER *) uw_shm_open (shm_br->br_info[br_index].appl_server_shm_id, SHM_APPL_SERVER,
					   SHM_MODE_ADMIN);
      if (shm_appl == NULL)
	{
	  SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
	  uw_shm_detach (shm_br);
	  return -1;
	}

      if (access_control_read_config_file (shm_appl, access_file_name, admin_err_msg, shm_br) != 0)
	{
	  uw_shm_detach (shm_appl);
	  uw_shm_detach (shm_br);
	  return -1;
	}

      uw_shm_detach (shm_appl);
    }

  uw_shm_detach (shm_br);
  return 0;
}

static int
br_activate (T_BROKER_INFO * br_info, int master_shm_id, T_SHM_BROKER * shm_br)
{
  int pid, i, res = 0;
  T_SHM_APPL_SERVER *shm_appl = NULL;
  T_APPL_SERVER_INFO *as_info_p = NULL;
  char **env = NULL;
  int env_num = 0;
  char port_str[BROKER_PATH_MAX];
  char master_shm_key_str[32];
  const char *broker_exe_name;
  int broker_check_loop_count = 30;
  T_SHM_PROXY *shm_proxy_p = NULL;

  if (br_info->shard_flag == ON)
    {

      shm_proxy_p = (T_SHM_PROXY *) uw_shm_open (br_info->proxy_shm_id, SHM_PROXY, SHM_MODE_ADMIN);

      if (shm_proxy_p == NULL)
	{
	  sprintf (admin_err_msg, "%s: cannot open shared memory", br_info->name);
	  res = -1;
	  goto end;
	}
    }

  br_info->err_code = UW_ER_NO_ERROR + 1;
  br_info->os_err_code = 0;
  br_info->num_busy_count = 0;
  br_info->reject_client_count = 0;

  shm_appl = (T_SHM_APPL_SERVER *) uw_shm_open (br_info->appl_server_shm_id, SHM_APPL_SERVER, SHM_MODE_ADMIN);
  if (shm_appl == NULL)
    {
      sprintf (admin_err_msg, "%s: cannot open shared memory", br_info->name);
      res = -1;
      goto end;
    }
  assert (shm_appl->num_appl_server <= APPL_SERVER_NUM_LIMIT);

#if defined(WINDOWS)
  shm_appl->use_pdh_flag = FALSE;
  br_info->pdh_workset = 0;
  br_info->pdh_pct_cpu = 0;
#endif /* WINDOWS */

  env = make_env (br_info->source_env, &env_num);

#if !defined(WINDOWS)
  if (br_info->shard_flag == ON)
    {
      unlink (shm_appl->port_name);
    }
  signal (SIGCHLD, SIG_IGN);
#endif /* !WINDOWS */

#if !defined(WINDOWS)
  if ((pid = fork ()) < 0)
    {
      strcpy (admin_err_msg, "fork error");
      res = -1;
      goto end;
    }
#endif /* WINDOWS */

  br_info->ready_to_service = false;
#if !defined(WINDOWS)
  if (pid == 0)
    {
      signal (SIGCHLD, SIG_DFL);
#if defined(V3_ADMIN_D)
      if (admin_clt_sock_fd > 0)
	CLOSE_SOCKET (admin_clt_sock_fd);
      if (admin_srv_sock_fd > 0)
	CLOSE_SOCKET (admin_srv_sock_fd);
#endif /* V3_ADMIN_D */
#endif /* WINDOWS */

      if (env != NULL)
	{
	  for (i = 0; i < env_num; i++)
	    putenv (env[i]);
	}

      sprintf (port_str, "%s=%d", PORT_NUMBER_ENV_STR, br_info->port);
      putenv (port_str);
      sprintf (master_shm_key_str, "%s=%d", MASTER_SHM_KEY_ENV_STR, master_shm_id);
      putenv (master_shm_key_str);

      if (IS_APPL_SERVER_TYPE_CAS (br_info->appl_server))
	{
#if defined(FOR_ODBC_GATEWAY)
	  broker_exe_name = NAME_CAS_GATEWAY;
#else
	  broker_exe_name = NAME_CAS_BROKER;
#endif
	}
      else
	{
	  broker_exe_name = NAME_BROKER;
	}

#if defined(WINDOWS)
      if (IS_APPL_SERVER_TYPE_CAS (br_info->appl_server) && br_info->appl_server_port < 0)
	broker_exe_name = NAME_CAS_BROKER2;
#endif /* WINDOWS */

#if !defined(WINDOWS)
      uw_shm_detach (shm_appl);
      uw_shm_detach (shm_br);
#endif /* !WINDOWS */

#if defined(WINDOWS)
      pid = run_child (broker_exe_name);
#else /* WINDOWS */
      if (execle (broker_exe_name, broker_exe_name, NULL, environ) < 0)
	{
	  perror (broker_exe_name);
	  exit (0);
	}
      exit (0);
    }

#endif /* WINDOWS */
  if (br_info->shard_flag == ON)
    {
      if (proxy_activate (br_info, shm_proxy_p, shm_appl, env, env_num) < 0)
	{
	  res = -1;
	  goto end;
	}
    }

  SLEEP_MILISEC (0, 200);

  br_info->pid = pid;

#if defined(WINDOWS)
  shm_appl->as_port = br_info->appl_server_port;
#endif /* WINDOWS */

  if (br_info->shard_flag == ON)
    {
      for (i = 0; i < br_info->appl_server_max_num; i++)
	{
	  as_info_p = &shm_appl->as_info[i];
	  if (as_info_p->advance_activate_flag)
	    {
	      as_activate (shm_br, br_info, shm_appl, as_info_p, i, env, env_num);
	    }
	}

      for (i = 0; i < br_info->appl_server_max_num; i++)
	{
	  as_info_p = &shm_appl->as_info[i];
	  if (as_info_p->advance_activate_flag)
	    {
	      if (ut_is_appl_server_ready (as_info_p->pid, &as_info_p->service_ready_flag) == false)
		{
		  sprintf (admin_err_msg, "%s: failed to run appl server. \n", br_info->name);
		  res = -1;
		  goto end;
		}
	    }
	}
    }
  else if (br_info->direct_handoff == ON)
    {
      /* stage B1 (#117): no CAS pool — connections are handed off to the
       * database server; slots exist only as the broker's admission count */
      for (i = 0; i < br_info->appl_server_max_num; i++)
	{
	  CON_STATUS_LOCK_INIT (&(shm_appl->as_info[i]));
	}
    }
  else
    {
      for (i = 0; i < shm_appl->num_appl_server && i < APPL_SERVER_NUM_LIMIT; i++)
	{
	  as_activate (shm_br, br_info, shm_appl, &shm_appl->as_info[i], i, env, env_num);
	}
      for (; i < br_info->appl_server_max_num; i++)
	{
	  CON_STATUS_LOCK_INIT (&(shm_appl->as_info[i]));
	}
    }

  br_info->ready_to_service = true;
  br_info->service_flag = ON;

  for (i = 0; i < broker_check_loop_count; i++)
    {
      if (br_info->err_code > 0)
	{
	  SLEEP_MILISEC (0, 100);
	}
      else
	{
	  if (br_info->err_code < 0)
	    {
	      sprintf (admin_err_msg, "%s: %s", br_info->name,
		       uw_get_error_message (br_info->err_code, br_info->os_err_code));
	      res = -1;
	    }
	  break;
	}
    }

  if (i == broker_check_loop_count)
    {
      sprintf (admin_err_msg, "%s: unknown error", br_info->name);
      res = -1;
    }

end:
  if (shm_appl)
    {
      uw_shm_detach (shm_appl);
    }
  if (shm_proxy_p)
    {
      uw_shm_detach (shm_proxy_p);
    }
  if (env)
    {
      free_env (env, env_num);
    }

  return res;
}

static int
br_inactivate (T_BROKER_INFO * br_info)
{
  int res = 0;
  int as_index;
  T_SHM_APPL_SERVER *shm_appl = NULL;
  time_t cur_time = time (NULL);
  struct tm ct;
  int proxy_index;
  T_SHM_PROXY *shm_proxy_p = NULL;
  T_PROXY_INFO *proxy_info_p = NULL;
#if defined(WINDOWS)
  char acl_sem_name[BROKER_NAME_LEN];
#endif /* WINDOWS */

  if (localtime_r (&cur_time, &ct) == NULL)
    {
      res = -1;
      goto end;
    }
  ct.tm_year += 1900;

  if (br_info->pid)
    {
      ut_kill_broker_process (br_info->pid, br_info->name);

      br_info->pid = 0;

      SLEEP_MILISEC (1, 0);
    }

  shm_appl = (T_SHM_APPL_SERVER *) uw_shm_open (br_info->appl_server_shm_id, SHM_APPL_SERVER, SHM_MODE_ADMIN);

  if (shm_appl == NULL)
    {
      SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
      res = -1;
      goto end;
    }

  if (br_info->shard_flag == ON)
    {

      shm_proxy_p = (T_SHM_PROXY *) uw_shm_open (br_info->proxy_shm_id, SHM_PROXY, SHM_MODE_ADMIN);
      if (shm_proxy_p == NULL)
	{
	  SHM_OPEN_ERR_MSG (admin_err_msg, uw_get_error_code (), uw_get_os_error_code ());
	  res = -1;
	  goto end;
	}

      for (proxy_index = 0; proxy_index < shm_proxy_p->num_proxy; proxy_index++)
	{
	  proxy_info_p = shard_shm_find_proxy_info (shm_proxy_p, proxy_index);

	  proxy_inactivate (br_info, proxy_info_p);
	}
    }

  for (as_index = 0; as_index < br_info->appl_server_max_num; as_index++)
    {
      as_inactivate (&shm_appl->as_info[as_index], br_info->name, shm_appl->shard_flag);
    }

  if (br_info->log_backup == ON)
    {
      rename_error_log_file_name (br_info->error_log_file, &ct);
    }
  else
    {
      unlink (br_info->error_log_file);
    }

  br_info->num_busy_count = 0;
  br_info->service_flag = OFF;

#if defined (WINDOWS)
  MAKE_ACL_SEM_NAME (acl_sem_name, shm_appl->broker_name);
  uw_sem_destroy (acl_sem_name);
#else
  uw_sem_destroy (&shm_appl->acl_sem);
#endif

end:
  if (shm_appl)
    {
      uw_shm_detach (shm_appl);
    }
  if (shm_proxy_p)
    {
      uw_shm_detach (shm_proxy_p);
    }
  return res;
}

static void
as_activate (T_SHM_BROKER * shm_br, T_BROKER_INFO * br_info, T_SHM_APPL_SERVER * shm_appl, T_APPL_SERVER_INFO * as_info,
	     int as_index, char **env, int env_num)
{
  int pid;
  char appl_server_shm_key_env_str[32];
  char appl_name[APPL_SERVER_NAME_MAX_SIZE];
  int i;
  char as_id_env_str[32];

#if !defined(WINDOWS)
  char process_name[128];
  char port_name[BROKER_PATH_MAX];

  if (br_info->shard_flag == OFF)
    {
      ut_get_as_port_name (port_name, br_info->name, as_index, BROKER_PATH_MAX);
      unlink (port_name);
    }
#endif /* !WINDOWS */
  /* mutex variable initialize */
  as_info->mutex_flag[SHM_MUTEX_BROKER] = FALSE;
  as_info->mutex_flag[SHM_MUTEX_ADMIN] = FALSE;
  as_info->mutex_turn = SHM_MUTEX_BROKER;
  CON_STATUS_LOCK_INIT (as_info);

  as_info->num_request = 0;
  as_info->uts_status = UTS_STATUS_START;
  as_info->reset_flag = FALSE;
  as_info->clt_appl_name[0] = '\0';
  as_info->clt_req_path_info[0] = '\0';
  as_info->cur_sql_log_mode = shm_appl->sql_log_mode;
  as_info->cur_slow_log_mode = shm_appl->slow_log_mode;

  memset (&as_info->cas_clt_ip[0], 0x0, sizeof (as_info->cas_clt_ip));
  as_info->cas_clt_port = 0;
  as_info->driver_version[0] = '\0';

#if defined(WINDOWS)
  as_info->pdh_pid = 0;
  as_info->pdh_workset = 0;
  as_info->pdh_pct_cpu = 0;
#endif /* WINDOWS */

  as_info->service_ready_flag = FALSE;

#if defined(WINDOWS)
  pid = 0;
#else /* WINDOWS */
  pid = fork ();
  if (pid < 0)
    {
      perror ("fork");
    }
#endif /* !WINDOWS */

  if (pid == 0)
    {
      if (env != NULL)
	{
	  for (i = 0; i < env_num; i++)
	    putenv (env[i]);
	}

      sprintf (appl_server_shm_key_env_str, "%s=%d", APPL_SERVER_SHM_KEY_STR, br_info->appl_server_shm_id);
      putenv (appl_server_shm_key_env_str);

      snprintf (as_id_env_str, sizeof (as_id_env_str), "%s=%d", AS_ID_ENV_STR, as_index);
      putenv (as_id_env_str);

      strcpy (appl_name, shm_appl->appl_server_name);


#if !defined(WINDOWS)

      if (br_info->shard_flag == ON)
	{
	  snprintf (process_name, sizeof (process_name) - 1, "%s_%s_%d_%d_%d", shm_appl->broker_name, appl_name,
		    as_info->proxy_id + 1, as_info->shard_id, as_info->shard_cas_id + 1);
	}
      else
	{
	  snprintf (process_name, sizeof (process_name) - 1, "%s_%s_%d", br_info->name, appl_name, as_index + 1);
	}

      uw_shm_detach (shm_appl);
      uw_shm_detach (shm_br);
#endif /* !WINDOWS */

#if defined(WINDOWS)
      pid = run_child (appl_name);
#else /* WINDOWS */
      if (execle (appl_name, process_name, NULL, environ) < 0)
	{
	  perror (appl_name);
	}
      exit (0);
#endif /* WINDOWS */
    }

  if (br_info->shard_flag == OFF)
    {
      (void) ut_is_appl_server_ready (pid, &as_info->service_ready_flag);
    }

  as_info->pid = pid;
  as_info->last_access_time = time (NULL);
  as_info->transaction_start_time = (time_t) 0;
  as_info->psize_time = time (NULL);
  as_info->psize = getsize (as_info->pid);

  if (br_info->shard_flag == ON)
    {
      as_info->uts_status = UTS_STATUS_CON_WAIT;
    }
  else
    {
      as_info->uts_status = UTS_STATUS_IDLE;
    }

  as_info->service_flag = SERVICE_ON;
}

static void
as_inactivate (T_APPL_SERVER_INFO * as_info_p, char *broker_name, int shard_flag)
{
  if (as_info_p->pid <= 0)
    {
      return;
    }

  ut_kill_as_process (as_info_p->pid, broker_name, as_info_p->as_id, shard_flag);

  as_info_p->pid = 0;
  as_info_p->service_flag = SERVICE_OFF;
  as_info_p->service_ready_flag = FALSE;

  /* initialize con / uts status */
  as_info_p->uts_status = UTS_STATUS_IDLE;
  as_info_p->con_status = CON_STATUS_CLOSE;

  CON_STATUS_LOCK_DESTROY (as_info_p);

  return;
}

static int
check_shard_conn (T_SHM_APPL_SERVER * shm_as_p, T_SHM_PROXY * shm_proxy_p)
{
  T_PROXY_INFO *proxy_info_p;
  T_SHARD_INFO *shard_info_p;
  int proxy_id, shard_id;
  int num_proxy;
  int res = 0;

  assert (shm_as_p != NULL);
  assert (shm_proxy_p != NULL);

  num_proxy = shm_proxy_p->num_proxy;

  assert (num_proxy <= MAX_PROXY_NUM);

  for (proxy_id = 0; proxy_id < num_proxy; proxy_id++)
    {
      proxy_info_p = shard_shm_find_proxy_info (shm_proxy_p, proxy_id);

      for (shard_id = 0; shard_id < proxy_info_p->num_shard_conn; shard_id++)
	{
	  shard_info_p = shard_shm_find_shard_info (proxy_info_p, shard_id);

	  res = check_shard_as_conn (shm_as_p, shard_info_p);

	  if (res < 0)
	    {
	      sprintf (admin_err_msg,
		       "failed to connect database. [%s]\n\n"
		       "please check your $CUBRID/conf/cubrid_broker.conf or database status.\n\n" "[%%%s]\n"
		       "%-20s = %s\n" "%-20s = %s\n", shm_as_p->broker_name, shm_as_p->broker_name, "SHARD_DB_NAME",
		       shm_as_p->shard_conn_info[shard_id].db_name, "SHARD_DB_USER",
		       shm_as_p->shard_conn_info[shard_id].db_user);

	      return -1;
	    }
	}
    }

  return 0;
}

static int
check_shard_as_conn (T_SHM_APPL_SERVER * shm_as_p, T_SHARD_INFO * shard_info_p)
{
  int i;
  int as_id;

  for (i = 0; i < SERVICE_READY_WAIT_COUNT; i++)
    {
      for (as_id = 0; as_id < shard_info_p->min_appl_server; as_id++)
	{
	  if (shm_as_p->as_info[as_id + shard_info_p->as_info_index_base].uts_status != UTS_STATUS_CON_WAIT)
	    {
	      return 0;
	    }
	}

      SLEEP_MILISEC (0, 10);
    }

  return -1;
}

static int
proxy_activate (T_BROKER_INFO * br_info_p, T_SHM_PROXY * shm_proxy_p, T_SHM_APPL_SERVER * shm_as_p, char **env,
		int env_num)
{
  int i;
  T_PROXY_INFO *proxy_info_p = NULL;

  for (i = 0; i < shm_proxy_p->num_proxy; i++)
    {
      proxy_info_p = shard_shm_find_proxy_info (shm_proxy_p, i);

      snprintf (proxy_info_p->access_log_file, CONF_LOG_FILE_LEN - 1, "%s/%s_%d.access", CUBRID_BASE_DIR,
		br_info_p->name, (i + 1));
      dir_repath (proxy_info_p->access_log_file, CONF_LOG_FILE_LEN);

      proxy_info_p->cur_proxy_log_mode = br_info_p->proxy_log_mode;

      if (proxy_activate_internal (br_info_p->proxy_shm_id, shm_as_p, shm_proxy_p, i, env, env_num) < 0)
	{
	  return -1;
	}
    }
  return 0;
}

static int
proxy_activate_internal (int proxy_shm_id, T_SHM_APPL_SERVER * shm_as_p, T_SHM_PROXY * shm_proxy_p, int proxy_id,
			 char **env, int env_num)
{
  int pid = 0, i;
  const char *proxy_exe_name = NAME_PROXY;
  char proxy_shm_id_env_str[32];
  char proxy_id_env_str[32];

#if !defined (WINDOWS)
  char process_name[128];
#endif

  T_PROXY_INFO *proxy_info_p = NULL;
  T_SHARD_INFO *shard_info_p = NULL;

  proxy_info_p = shard_shm_find_proxy_info (shm_proxy_p, proxy_id);
  if (proxy_info_p == NULL)
    {
      return -1;
    }

  proxy_info_p->cur_client = 0;

  shard_info_p = shard_shm_find_shard_info (proxy_info_p, 0);
  if (shard_info_p == NULL)
    {
      return -1;
    }

  /* max_context should be GE max_client */
  if (proxy_info_p->max_context < proxy_info_p->max_client)
    {
      sprintf (admin_err_msg,
	       "max_client %d is greater than %d [%s]\n\n" "please check your $CUBRID/conf/cubrid_broker.conf\n\n"
	       "[%%%s]\n" "%-20s = %d\n" "%-20s = %d * %d\n", proxy_info_p->max_client, proxy_info_p->max_context,
	       shm_as_p->broker_name, shm_as_p->broker_name, "SHARD_MAX_CLIENTS", proxy_info_p->max_client,
	       "MAX_NUM_APPL_SERVER", shard_info_p->max_appl_server, proxy_info_p->max_shard);
      return -1;
    }

  ut_get_proxy_port_name (proxy_info_p->port_name, shm_as_p->broker_name, proxy_info_p->proxy_id, SHM_PROXY_NAME_MAX);

#if !defined(WINDOWS)
  unlink (proxy_info_p->port_name);

  if ((pid = fork ()) < 0)
    {
      strcpy (admin_err_msg, "fork error");

      return -1;
    }
#endif /* WINDOWS */

  if (pid == 0)
    {
#if !defined(WINDOWS)
      signal (SIGCHLD, SIG_DFL);
#endif /* !WINDOWS */

      if (env != NULL)
	{
	  for (i = 0; i < env_num; i++)
	    {
	      putenv (env[i]);
	    }
	}
      snprintf (proxy_shm_id_env_str, sizeof (proxy_shm_id_env_str), "%s=%d", PROXY_SHM_KEY_STR, proxy_shm_id);
      snprintf (proxy_id_env_str, sizeof (proxy_id_env_str), "%s=%d", PROXY_ID_ENV_STR, proxy_id);

      putenv (proxy_shm_id_env_str);
      putenv (proxy_id_env_str);

#if !defined(WINDOWS)
      snprintf (process_name, sizeof (process_name) - 1, "%s_%s_%d", shm_as_p->broker_name, proxy_exe_name,
		proxy_id + 1);
#endif /* !WINDOWS */


#if defined(WINDOWS)
      pid = run_child (proxy_exe_name);
    }
#else /* WINDOWS */
      if (execle (proxy_exe_name, process_name, NULL, environ) < 0)
	{
	  perror (process_name);
	  exit (0);
	}
      exit (0);
    }

#endif /* WINDOWS */

  SLEEP_MILISEC (0, 200);

  proxy_info_p->pid = pid;

  return 0;
}

static void
proxy_inactivate (T_BROKER_INFO * br_info_p, T_PROXY_INFO * proxy_info_p)
{
  if (proxy_info_p->pid > 0)
    {
      ut_kill_proxy_process (proxy_info_p->pid, br_info_p->name, proxy_info_p->proxy_id);
    }
  proxy_info_p->pid = 0;
  proxy_info_p->cur_client = 0;

  /* SHARD TODO : backup or remove access log file */

  return;
}

static void
free_env (char **env, int env_num)
{
  int i;

  if (env == NULL)
    {
      return;
    }

  for (i = 0; i < env_num; i++)
    {
      FREE_MEM (env[i]);
    }
  FREE_MEM (env);
}

static char **
make_env (char *env_file, int *env_num)
{
  char **env = NULL;
  char **new_env = NULL;
  int num, read_num;
  FILE *env_fp;
  char read_buf[BUFSIZ], col1[128], col2[128];

  *env_num = 0;

  if (env_file[0] == '\0')
    return NULL;

  env_fp = fopen (env_file, "r");
  if (env_fp == NULL)
    return NULL;

  num = 0;

  while (fgets (read_buf, BUFSIZ, env_fp) != NULL)
    {
      if (read_buf[0] == '#')
	continue;
      read_num = sscanf (read_buf, "%127s%127s", col1, col2);
      if (read_num != 2)
	continue;

      if (env == NULL)
	{
	  env = (char **) malloc (sizeof (char *));
	  if (env == NULL)
	    break;
	}
      else
	{
	  new_env = (char **) realloc (env, sizeof (char *) * (num + 1));
	  if (new_env == NULL)
	    {
	      for (num--; num >= 0; num--)
		FREE_MEM (env[num]);
	      FREE_MEM (env);
	      env = NULL;
	      break;
	    }
	  env = new_env;
	}

      env[num] = (char *) malloc (strlen (col1) + strlen (col2) + 2);
      if (env[num] == NULL)
	{
	  for (num--; num >= 0; num--)
	    FREE_MEM (env[num]);
	  FREE_MEM (env);
	  env = NULL;
	  break;
	}

      sprintf (env[num], "%s=%s", col1, col2);
      num++;
    }

  fclose (env_fp);

  *env_num = num;
  return env;
}

#if !defined(WINDOWS)
#if defined (ENABLE_UNUSED_FUNCTION)
static int
get_cubrid_version ()
{
  FILE *fp;
  char res_file[16];
  char cmd[32];
  int version = 0;

  strcpy (res_file, "ux_ver.uc_tmp");
  unlink (res_file);

  sprintf (cmd, "cubrid_rel > %s", res_file);
  system (cmd);

  fp = fopen (res_file, "r");
  if (fp != NULL)
    {
      char buf[1024];
      char *p;
      int major, minor;
      size_t n;

      n = fread (buf, 1, sizeof (buf) - 1, fp);
      if (n > 0 && n < sizeof (buf))
	{
	  buf[n] = '\0';
	  p = strstr (buf, "Release");
	  if (p != NULL)
	    {
	      p += 7;
	      if (sscanf (p, "%d%*c%d", &major, &minor) == 2)
		{
		  version = MAKE_VERSION (major, minor);
		}
	    }
	}
      fclose (fp);
    }
  unlink (res_file);

  return version;
}
#endif /* ENABLE_UNUSED_FUNCTION */
#endif /* !WINDOWS */

static void
rename_error_log_file_name (char *error_log_file, struct tm *ct)
{
  char cmd_buf[BUFSIZ];

  sprintf (cmd_buf, "%s.%02d%02d%02d.%02d%02d", error_log_file, ct->tm_year, ct->tm_mon + 1, ct->tm_mday, ct->tm_hour,
	   ct->tm_min);
  rename (error_log_file, cmd_buf);
}

static int
shard_shm_set_param_proxy (T_SHM_PROXY * proxy_p, const char *param_name, const char *param_value, int proxy_id)
{
  int proxy_index;
  T_PROXY_INFO *proxy_info_p = NULL;

  if (proxy_id < 0)
    {
      for (proxy_index = 0; proxy_index < proxy_p->num_proxy; proxy_index++)
	{
	  proxy_info_p = shard_shm_find_proxy_info (proxy_p, proxy_index);

	  if (shard_shm_set_param_proxy_internal (proxy_info_p, param_name, param_value) < 0)
	    {
	      return -1;
	    }
	}
    }
  else
    {
      proxy_info_p = shard_shm_find_proxy_info (proxy_p, proxy_id);

      if (proxy_info_p == NULL)
	{
	  sprintf (admin_err_msg, "Cannot find proxy info\n");
	  return -1;
	}

      if (shard_shm_set_param_proxy_internal (proxy_info_p, param_name, param_value) < 0)
	{
	  return -1;
	}
    }

  return 0;
}

static int
shard_shm_set_param_proxy_internal (T_PROXY_INFO * proxy_info_p, const char *param_name, const char *param_value)
{
  if (strcasecmp (param_name, "SHARD_PROXY_LOG") == 0)
    {
      char proxy_log_mode;

      proxy_log_mode = conf_get_value_proxy_log_mode (param_value);

      if (proxy_log_mode < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", param_value);
	  return -1;
	}

      proxy_info_p->cur_proxy_log_mode = proxy_log_mode;
    }

  return 0;
}

#if defined (ENABLE_UNUSED_FUNCTION)
static int
shard_shm_set_param_shard (T_PROXY_INFO * proxy_info_p, const char *param_name, const char *param_value, int shard_id)
{
  int i;
  T_SHM_APPL_SERVER *shm_as_p = NULL;
  T_SHARD_CONN_INFO *shard_conn_info_p = NULL;

  shm_as_p = (T_SHM_APPL_SERVER *) uw_shm_open (proxy_info_p->appl_server_shm_id, SHM_APPL_SERVER, SHM_MODE_ADMIN);
  if (shm_as_p == NULL)
    {
      return -1;
    }

  if (shard_id < 0)
    {
      for (i = 0; i < proxy_info_p->num_shard_conn; i++)
	{
	  shard_conn_info_p = &shm_as_p->shard_conn_info[i];

	  shard_shm_set_param_shard_internal (shard_conn_info_p, param_name, param_value);
	}
    }
  else if (shard_id < proxy_info_p->num_shard_conn)
    {
      shard_conn_info_p = &shm_as_p->shard_conn_info[shard_id];

      shard_shm_set_param_shard_internal (shard_conn_info_p, param_name, param_value);
    }
  else
    {
      uw_shm_detach (shm_as_p);
      return -1;
    }
  uw_shm_detach (shm_as_p);

  return 0;
}

static int
shard_shm_set_param_shard_internal (T_SHARD_CONN_INFO * shard_conn_info_p, const char *param_name,
				    const char *param_value)
{
  if (strcasecmp (param_name, "SHARD_DB_USER") == 0)
    {
      strncpy (shard_conn_info_p->db_user, param_value, sizeof (shard_conn_info_p->db_user) - 1);
    }
  else if (strcasecmp (param_name, "SHARD_DB_PASSWORD") == 0)
    {
      strncpy (shard_conn_info_p->db_password, param_value, sizeof (shard_conn_info_p->db_password) - 1);
    }

  return 0;
}

static int
shard_shm_set_param_shard_in_proxy (T_SHM_PROXY * proxy_p, const char *param_name, const char *param_value,
				    int proxy_id, int shard_id)
{
  int proxy_index;
  T_PROXY_INFO *proxy_info_p = NULL;

  if (proxy_id < 0)
    {
      for (proxy_index = 0; proxy_index < proxy_p->num_proxy; proxy_index++)
	{
	  proxy_info_p = shard_shm_find_proxy_info (proxy_p, proxy_index);

	  if (shard_shm_set_param_shard (proxy_info_p, param_name, param_value, shard_id) < 0)
	    {
	      return -1;
	    }
	}
    }
  else
    {
      proxy_info_p = shard_shm_find_proxy_info (proxy_p, proxy_id);

      if (proxy_info_p == NULL)
	{
	  sprintf (admin_err_msg, "Cannot find proxy info\n");
	  return -1;
	}

      if (shard_shm_set_param_shard (proxy_info_p, param_name, param_value, shard_id) < 0)
	{
	  return -1;
	}
    }

  return 0;
}
#endif /* ENABLE_UNUSED_FUNCTION */

static int
shard_shm_set_param_as (T_PROXY_INFO * proxy_info_p, T_SHARD_INFO * shard_info_p, const char *param_name,
			const char *param_value, int as_number)
{
  int i;
  T_SHM_APPL_SERVER *shm_as_p = NULL;

  shm_as_p = (T_SHM_APPL_SERVER *) uw_shm_open (proxy_info_p->appl_server_shm_id, SHM_APPL_SERVER, SHM_MODE_ADMIN);

  if (as_number < 0)
    {
      for (i = 0; i < shard_info_p->max_appl_server; i++)
	{
	  if (shard_shm_set_param_as_internal
	      (&shm_as_p->as_info[i + shard_info_p->as_info_index_base], param_name, param_value) < 0)
	    {
	      uw_shm_detach (shm_as_p);
	      return -1;
	    }
	}
    }
  else
    {
      if (shard_shm_set_param_as_internal
	  (&shm_as_p->as_info[as_number + shard_info_p->as_info_index_base], param_name, param_value) < 0)
	{
	  uw_shm_detach (shm_as_p);
	  return -1;
	}
    }

  uw_shm_detach (shm_as_p);
  return 0;
}

static int
shard_shm_set_param_as_internal (T_APPL_SERVER_INFO * as_info, const char *param_name, const char *param_value)
{
  if (strcasecmp (param_name, "SQL_LOG") == 0)
    {
      char sql_log_mode;

      sql_log_mode = conf_get_value_sql_log_mode (param_value);

      if (sql_log_mode < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", param_value);
	  return -1;
	}

      as_info->cur_sql_log_mode = sql_log_mode;
      as_info->cas_log_reset = CAS_LOG_RESET_REOPEN;
    }
  else if (strcasecmp (param_name, "SLOW_LOG") == 0)
    {
      char slow_log_mode;

      slow_log_mode = conf_get_value_table_on_off (param_value);

      if (slow_log_mode < 0)
	{
	  sprintf (admin_err_msg, "invalid value : %s", param_value);
	  return -1;
	}

      as_info->cur_slow_log_mode = slow_log_mode;
      as_info->cas_slow_log_reset = CAS_LOG_RESET_REOPEN;
    }
  else if (strcasecmp (param_name, "ACCESS_MODE") == 0 || strcasecmp (param_name, "CONNECT_ORDER") == 0
	   || strcasecmp (param_name, "TRIGGER_ACTION") == 0)
    {
      as_info->reset_flag = TRUE;
    }

  return 0;
}


static int
shard_shm_set_param_as_in_shard (T_PROXY_INFO * proxy_info_p, const char *param_name, const char *param_value,
				 int shard_id, int as_number)
{
  int shard_index;
  T_SHARD_INFO *shard_info_p = NULL;

  if (shard_id < 0)
    {
      for (shard_index = 0; shard_index < proxy_info_p->num_shard_conn; shard_index++)
	{
	  shard_info_p = shard_shm_find_shard_info (proxy_info_p, shard_index);

	  if (shard_shm_set_param_as (proxy_info_p, shard_info_p, param_name, param_value, as_number) < 0)
	    {
	      return -1;
	    }
	}
    }
  else
    {
      shard_info_p = shard_shm_find_shard_info (proxy_info_p, shard_id);

      if (shard_info_p == NULL)
	{
	  sprintf (admin_err_msg, "Cannot find shard info\n");
	  return -1;
	}

      if (shard_shm_set_param_as (proxy_info_p, shard_info_p, param_name, param_value, as_number) < 0)
	{
	  return -1;
	}
    }

  return 0;
}

static int
shard_shm_set_param_as_in_proxy (T_SHM_PROXY * proxy_p, const char *param_name, const char *param_value, int proxy_id,
				 int shard_id, int as_number)
{
  int proxy_index;
  T_PROXY_INFO *proxy_info_p = NULL;

  if (proxy_id < 0)
    {
      for (proxy_index = 0; proxy_index < proxy_p->num_proxy; proxy_index++)
	{
	  proxy_info_p = shard_shm_find_proxy_info (proxy_p, proxy_index);

	  if (shard_shm_set_param_as_in_shard (proxy_info_p, param_name, param_value, shard_id, as_number) < 0)
	    {
	      return -1;
	    }
	}
    }
  else
    {
      proxy_info_p = shard_shm_find_proxy_info (proxy_p, proxy_id);

      if (proxy_info_p == NULL)
	{
	  sprintf (admin_err_msg, "Cannot find proxy info\n");
	  return -1;
	}

      if (shard_shm_set_param_as_in_shard (proxy_info_p, param_name, param_value, shard_id, as_number) < 0)
	{
	  return -1;
	}
    }

  return 0;
}

static int
shard_shm_check_max_file_open_limit (T_BROKER_INFO * br_info, T_SHM_PROXY * proxy_p)
{
#if defined(LINUX)
  int error = 0;
  unsigned int required_fd_num = 0;
  T_PROXY_INFO *proxy_info_p = NULL;
  T_SHARD_INFO *shard_info_p = NULL;
  struct rlimit sys_limit;

  proxy_info_p = shard_shm_find_proxy_info (proxy_p, 0);
  if (proxy_info_p == NULL)
    {
      sprintf (admin_err_msg, "Cannot find proxy info.\n");
      return -1;
    }

  shard_info_p = shard_shm_find_shard_info (proxy_info_p, 0);
  if (shard_info_p == NULL)
    {
      sprintf (admin_err_msg, "Cannot find shard info.\n");
      return -1;
    }

  required_fd_num += proxy_info_p->max_context;
  required_fd_num += proxy_info_p->max_shard * shard_info_p->max_appl_server;
  required_fd_num += PROXY_RESERVED_FD;

  error = getrlimit (RLIMIT_NOFILE, &sys_limit);
  if (error < 0)
    {
      sprintf (admin_err_msg, "Fail to get system limit.\n");
      return -1;
    }

  if (sys_limit.rlim_cur < required_fd_num)
    {
      sprintf (admin_err_msg, "%s (current : %d, required : %d)\n",
	       "Maximum file descriptor number is less than the required value.", (int) sys_limit.rlim_cur,
	       required_fd_num);
      return -1;
    }

  if (sys_limit.rlim_max < required_fd_num)
    {
      sprintf (admin_err_msg, "%s (current : %d, required : %d)\n",
	       "Maximum file descriptor number is less than the required value.", (int) sys_limit.rlim_max,
	       required_fd_num);
      return -1;
    }
#endif /* LINUX */
  return 0;
}

static void
get_shard_db_password (T_BROKER_INFO * br_info_p)
{
  char env_str[128];
  char upper_broker_name[BROKER_NAME_LEN];
  char *p = NULL;

  get_upper_str (upper_broker_name, BROKER_NAME_LEN, br_info_p->name);

  snprintf (env_str, sizeof (env_str), "%s_SHARD_DB_PASSWORD", upper_broker_name);

  p = getenv (env_str);
  if (p != NULL)
    {
      strncpy (br_info_p->shard_db_password, p, sizeof (br_info_p->shard_db_password) - 1);
    }

  return;
}

static void
get_upper_str (char *upper_str, int size, const char *value)
{
  int i = 0;

  while (value[i] && (i < (size - 1)))
    {
      upper_str[i] = (char) toupper (value[i]);
      i++;
    }

  upper_str[i] = '\0';
}

#if !defined(WINDOWS)
/*
 * admin_check_ssl_files () - check the SSL private key and certificate before a broker with SSL=ON starts
 *   return: 0, or -1 with admin_err_msg set if only one of the key and the certificate exists, if the key is not a
 *           regular file or others may have read it, or if the missing certificate cannot be created
 *
 * Called when a broker with SSL=ON is activated, not in cas_init_ssl () which runs on every SSL connection.
 * With MANAGE_SSL_CERT, defined for cubrid_broker and cubrid_gateway, which link broker_ssl_cert.c with OpenSSL unlike
 * broker_changer and libbrokeradmin, creates the key and the certificate if both are missing, refuses a key or a
 * certificate without the other, and sets admin_warn_msg if they were created or if the certificate is for a private
 * key shipped with CUBRID. Any other unreadable file is left to the CAS, which reports it on SSL connection.
 *
 * The private key must be a regular file owned by the broker user or root. If it is owned by the broker user, which
 * may be root, group and others must have no access to it. If it is owned by root and the broker runs as another
 * user, the group may read it, so that root can manage the key and let the group of the broker user read it, but
 * others must have no access. The permission of the owner and the group of the file are not checked.
 */
static int
admin_check_ssl_files (void)
{
  char key[BROKER_PATH_MAX];
#if defined(MANAGE_SSL_CERT)
  char cert[BROKER_PATH_MAX];
  bool cert_missing;
  bool key_missing;
#endif /* MANAGE_SSL_CERT */
  struct stat sbuf;
  unsigned int mode;

  snprintf (key, sizeof (key), "%s/conf/%s", getenv ("CUBRID"), CAS_SSL_KEY_FILE);
#if defined(MANAGE_SSL_CERT)
  snprintf (cert, sizeof (cert), "%s/conf/%s", getenv ("CUBRID"), CAS_SSL_CERT_FILE);
  cert_missing = (stat (cert, &sbuf) != 0 && errno == ENOENT);
  key_missing = (stat (key, &sbuf) != 0 && errno == ENOENT);
  if (cert_missing && key_missing)
    {
      /* CUBRID ships no certificate, so the first start creates one for this host */
      if (broker_create_ssl_cert (cert, key, admin_err_msg, ADMIN_ERR_MSG_SIZE) < 0)
	{
	  return -1;
	}
      snprintf (admin_warn_msg, ADMIN_ERR_MSG_SIZE,
		"Created a private key and a self-signed SSL certificate for this host: %s. "
		"Give the certificate to the clients that verify the server certificate.", cert);
      return 0;
    }
  if (cert_missing)
    {
      snprintf (admin_err_msg, ADMIN_ERR_MSG_SIZE,
		"SSL certificate is missing, but its private key exists: %s. "
		"Provide the certificate for the key, or remove the key so that a new private key and "
		"a self-signed certificate are created, and restart the service.", key);
      return -1;
    }
  if (key_missing)
    {
      snprintf (admin_err_msg, ADMIN_ERR_MSG_SIZE,
		"SSL private key is missing, but its certificate exists: %s. "
		"Provide the private key for the certificate, or remove the certificate so that a new private key and "
		"a self-signed certificate are created, and restart the service.", cert);
      return -1;
    }
#endif /* MANAGE_SSL_CERT */

  if (stat (key, &sbuf) == 0)
    {
      if (!S_ISREG (sbuf.st_mode))
	{
	  snprintf (admin_err_msg, ADMIN_ERR_MSG_SIZE,
		    "SSL private key is not a regular file: %s. "
		    "Provide the private key as a regular file, and restart the service.", key);
	  return -1;
	}

      /* the owner can read and replace the key whatever its mode */
      if (sbuf.st_uid != geteuid () && sbuf.st_uid != 0)
	{
	  snprintf (admin_err_msg, ADMIN_ERR_MSG_SIZE,
		    "SSL private key has an invalid owner, but it must be owned by the authorized service user "
		    "or root: %s. "
		    "The key may already have been copied by its owner. Generate a new private key and certificate "
		    "as the authorized user or root, and restart the service.", key);
	  return -1;
	}

      /* group or other access means the key may have been copied already, so the operator is told to replace it,
       * not only to chmod it */
      mode = (unsigned int) (sbuf.st_mode & 0777);
      if (sbuf.st_uid == geteuid () && (mode & (S_IRWXG | S_IRWXO)) != 0)
	{
	  snprintf (admin_err_msg, ADMIN_ERR_MSG_SIZE,
		    "SSL private key permission is %04o, but it must be 0600 or 0400: %s. "
		    "The key may already have been copied by another user. "
		    "Generate a new private key and certificate, "
		    "set the key file permission to 600 or 400, and restart the service.", mode, key);
	  return -1;
	}
      if (sbuf.st_uid == 0 && (mode & (S_IWGRP | S_IXGRP | S_IRWXO)) != 0)
	{
	  snprintf (admin_err_msg, ADMIN_ERR_MSG_SIZE,
		    "SSL private key permission is %04o, but it must be 0640, 0600, 0440 or 0400 "
		    "when owned by root: %s. "
		    "The key may already have been copied by another user. "
		    "Generate a new private key and certificate, "
		    "set the key file permission to 640 or less, and restart the service.", mode, key);
	  return -1;
	}
    }

#if defined(MANAGE_SSL_CERT)
  if (broker_has_bundled_ssl_key (cert))
    {
      snprintf (admin_warn_msg, ADMIN_ERR_MSG_SIZE,
		"WARNING: the system uses the SSL private key shipped with CUBRID, which is public: %s. "
		"Anyone can impersonate this service. Generate a new private key and certificate.", key);
    }
#endif /* MANAGE_SSL_CERT */

  return 0;
}
#endif /* !WINDOWS */
