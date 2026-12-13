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
 * cm_dep_tasks.c -
 */

#if defined(WINDOWS)
#include <process.h>
#include <io.h>
#else
#include <sys/shm.h>
#endif

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <signal.h>

#include "cm_dep.h"
#include "cm_utils.h"
#include "cm_defines.h"
#include "cm_portable.h"
#include "cm_execute_sa.h"
#include "cm_defines.h"
#include "numeric_opfunc.h"
#include "perf_monitor.h"
#include "dbi.h"
#include "db_client_type.hpp"
#include "utility.h"
#include "environment_variable.h"
#include "cm_stat.h"
#include "intl_support.h"
#include "language_support.h"
#include "system_parameter.h"
#include "dbtype.h"
#include "object_primitive.h"
#include "schema_system_catalog_constants.h"
#include "authenticate.h"


#if defined(WINDOWS)
#define OP_SERVER_SHM_OPEN(SHM_KEY, HANDLE_PTR)            \
        op_server_shm_open(SHM_KEY, HANDLE_PTR)
#define OP_SERVER_SHM_DETACH(PTR, HMAP)		\
        do {                            \
          if (HMAP != NULL) {           \
            UnmapViewOfFile(PTR);       \
            CloseHandle(HMAP);          \
          }                             \
        } while (0)
static void *op_server_shm_open (int shm_key, HANDLE * hOut);
static void shm_key_to_name (int shm_key, char *name_str);
#else /* WINDOWS */
#define OP_SERVER_SHM_OPEN(SHM_KEY, HANDLE_PTR)            \
        op_server_shm_open(SHM_KEY)
#define OP_SERVER_SHM_DETACH(PTR, HMAP)    shmdt((void*)(PTR))
static void *op_server_shm_open (int shm_key);
#endif /* !WINDOWS */


#define SH_MODE 0644
#define MAX_SERVER_THREAD_COUNT         500



static int get_dbvoldir (char *vol_dir, size_t vol_dir_size, char *dbname);
static int getservershmid (char *dir, char *dbname);


#if defined(WINDOWS)
static void
shm_key_to_name (int shm_key, char *name_str)
{

  sprintf (name_str, "cubrid_shm_%d", shm_key);

}
#endif
#if defined(WINDOWS)
static void *
op_server_shm_open (int shm_key, HANDLE * hOut)
{
  LPVOID lpvMem = NULL;		/* address of shared memory */
  HANDLE hMapObject = NULL;
  char shm_name[64];

  *hOut = NULL;

  shm_key_to_name (shm_key, shm_name);

  hMapObject = OpenFileMapping (FILE_MAP_WRITE,	/* read/write access */
				FALSE,	/* inherit flag */
				shm_name);	/* name of map object */
  if (hMapObject == NULL)
    {
      return NULL;
    }

  /* Get a pointer to the file-mapped shared memory. */
  lpvMem = MapViewOfFile (hMapObject,	/* object to map view of */
			  FILE_MAP_WRITE,	/* read/write access */
			  0,	/* high offset: map from */
			  0,	/* low offset: beginning */
			  0);	/* default: map entire file */
  if (lpvMem == NULL)
    {
      CloseHandle (hMapObject);
      return NULL;
    }

  *hOut = hMapObject;
  return lpvMem;
}
#else
static void *
op_server_shm_open (int shm_key)
{
  int mid;
  void *p;

  if (shm_key < 0)
    {
      return NULL;
    }
  mid = shmget (shm_key, 0, SH_MODE);

  if (mid == -1)
    {
      return NULL;
    }

  p = shmat (mid, (char *) 0, SHM_RDONLY);
  if (p == (void *) -1)
    {
      return NULL;
    }

  return p;
}
#endif


int
cm_get_diag_data (T_CM_DIAG_MONITOR_DB_VALUE * ret_result, char *db_name, char *mon_db)
{
  int i;
  T_SHM_DIAG_INFO_SERVER *server_shm = NULL;
  T_DIAG_MONITOR_DB_VALUE server_result;

#if defined(WINDOWS)
  HANDLE shm_handle = NULL;
#endif

  if (db_name != NULL)
    {
      int server_shmid;
      char vol_dir[1024];

      if (get_dbvoldir (vol_dir, sizeof (vol_dir), db_name) != -1)
	{
	  server_shmid = getservershmid (vol_dir, db_name);
	  if (server_shmid > 0)
	    {
	      server_shm = (T_SHM_DIAG_INFO_SERVER *) OP_SERVER_SHM_OPEN (server_shmid, &shm_handle);
	    }
	}
    }

  if (server_shm && mon_db != NULL && strcmp (mon_db, "yes") == 0)
    {
      int numthread = server_shm->num_thread;
      memset (&server_result, 0, sizeof (server_result));
      for (i = 0; i < MAX_SERVER_THREAD_COUNT && i < numthread; i++)
	{
	  server_result.query_open_page += server_shm->thread[i].query_open_page;
	  server_result.query_opened_page += server_shm->thread[i].query_opened_page;
	  server_result.query_slow_query += server_shm->thread[i].query_slow_query;
	  server_result.query_full_scan += server_shm->thread[i].query_full_scan;
	  server_result.conn_cli_request += server_shm->thread[i].conn_cli_request;
	  server_result.conn_aborted_clients += server_shm->thread[i].conn_aborted_clients;
	  server_result.conn_conn_req += server_shm->thread[i].conn_conn_req;
	  server_result.conn_conn_reject += server_shm->thread[i].conn_conn_reject;
	  server_result.buffer_page_write += server_shm->thread[i].buffer_page_write;
	  server_result.buffer_page_read += server_shm->thread[i].buffer_page_read;
	  server_result.lock_deadlock += server_shm->thread[i].lock_deadlock;
	  server_result.lock_request += server_shm->thread[i].lock_request;
	}

      OP_SERVER_SHM_DETACH (server_shm, shm_handle);

      ret_result->query_open_page = server_result.query_open_page;
      ret_result->query_opened_page = server_result.query_opened_page;
      ret_result->query_slow_query = server_result.query_slow_query;
      ret_result->query_full_scan = server_result.query_full_scan;
      ret_result->lock_deadlock = server_result.lock_deadlock;
      ret_result->lock_request = server_result.lock_request;
      ret_result->conn_cli_request = server_result.conn_cli_request;
      ret_result->conn_aborted_clients = server_result.conn_aborted_clients;
      ret_result->conn_conn_req = server_result.conn_conn_req;
      ret_result->conn_conn_reject = server_result.conn_conn_reject;
      ret_result->buffer_page_write = server_result.buffer_page_write;
      ret_result->buffer_page_read = server_result.buffer_page_read;

      return 0;
    }

  return -1;

}

/* shortcut: the database tasks reached the server through libcubridcs, which is gone; they fail until they move to CCI */
static int
db_task_unsupported (char *_dbmt_error)
{
  strcpy (_dbmt_error, "CUBRID Manager database tasks are not supported until xmilex-git/workspace#718");
  return ERR_WITH_MSG;
}

int
cm_ts_delete_user (nvplist * req, nvplist * res, char *_dbmt_error)
{
  return db_task_unsupported (_dbmt_error);
}


int
cm_tsDBMTUserLogin (nvplist * in, nvplist * out, char *_dbmt_error)
{
  return db_task_unsupported (_dbmt_error);
}

int
cm_ts_optimizedb (nvplist * req, nvplist * res, char *_dbmt_error)
{
  return db_task_unsupported (_dbmt_error);
}

int
cm_ts_class_info (nvplist * in, nvplist * out, char *_dbmt_error)
{
  return db_task_unsupported (_dbmt_error);
}

int
cm_ts_class (nvplist * in, nvplist * out, char *_dbmt_error)
{
  return db_task_unsupported (_dbmt_error);
}

int
cm_ts_get_triggerinfo (nvplist * req, nvplist * res, char *_dbmt_error)
{
  return db_task_unsupported (_dbmt_error);
}

int
cm_ts_update_attribute (nvplist * in, nvplist * out, char *_dbmt_error)
{
  return db_task_unsupported (_dbmt_error);
}

int
cm_ts_update_user (nvplist * req, nvplist * res, char *_dbmt_error)
{
  return db_task_unsupported (_dbmt_error);
}

int
cm_ts_create_user (nvplist * req, nvplist * res, char *_dbmt_error)
{
  return db_task_unsupported (_dbmt_error);
}

int
cm_ts_userinfo (nvplist * in, nvplist * out, char *_dbmt_error)
{
  return db_task_unsupported (_dbmt_error);
}

static int
get_dbvoldir (char *vol_dir, size_t vol_dir_size, char *dbname)
{
  FILE *databases_txt;
  const char *envpath;
  char db_txt[1024];
  char cbuf[2048];
  char volname[1024];
  char scan_format[128];

  if (vol_dir == NULL || dbname == NULL)
    {
      return -1;
    }
  envpath = getenv (CUBRID_DATABASES_ENV);
  if (envpath == NULL || strlen (envpath) == 0)
    {
      return -1;
    }

  snprintf (db_txt, sizeof (db_txt) - 1, "%s/%s", envpath, CUBRID_DATABASE_TXT);
  databases_txt = fopen (db_txt, "r");
  if (databases_txt == NULL)
    {
      return -1;
    }

  snprintf (scan_format, sizeof (scan_format) - 1, "%%%lus %%%lus %%*s %%*s", (unsigned long) sizeof (volname) - 1,
	    (unsigned long) vol_dir_size - 1);

  while (fgets (cbuf, sizeof (cbuf), databases_txt))
    {
      if (sscanf (cbuf, scan_format, volname, vol_dir) < 2)
	{
	  continue;
	}
      if (strcmp (volname, dbname) == 0)
	{
	  fclose (databases_txt);
	  return 1;
	}
    }

  fclose (databases_txt);
  return -1;
}

static int
getservershmid (char *dir, char *dbname)
{
  int shm_key;
  int result = 0;
  char key_file[PATH_MAX], cbuf[1024];
  FILE *fdkey_file;

  if (dir == NULL || dbname == NULL)
    {
      return -1;
    }

  snprintf (key_file, PATH_MAX - 1, "%s/%s_shm.key", dir, dbname);
  fdkey_file = fopen (key_file, "r");
  if (fdkey_file == NULL)
    {
      return -1;
    }
  if (fgets (cbuf, sizeof (cbuf), fdkey_file) == NULL)
    {
      if (fdkey_file != nullptr)
	{
	  fclose (fdkey_file);
	}
      return -1;
    }

  result = parse_int (&shm_key, cbuf, 16);
  if (result != 0)
    {
      if (fdkey_file != nullptr)
	{
	  fclose (fdkey_file);
	}
      return -1;
    }

  fclose (fdkey_file);
  return shm_key;
}
