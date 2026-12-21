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
 * shard_proxy.c -
 *
 */

#ident "$Id$"

#include <signal.h>
#include <errno.h>
#if !defined(WINDOWS)
#include <unistd.h>
#endif

/* SHARD TODO : MV include .. */
#include "porting.h"
#include "shard_proxy.h"
#include "shard_proxy_handler.h"
#include "shard_key_func.h"
#include "system_parameter.h"

#if defined(WINDOWS)
#include "broker_wsa_init.h"
#endif
#define ENDLESS 	1

/* SHARD SHM */
int appl_server_shm_id = -1;
T_SHM_APPL_SERVER *shm_as_p = NULL;
T_SHM_APPL_SERVER *shm_appl = NULL;

int proxy_id = -1;
int proxy_shm_id = -1;
T_SHM_PROXY *shm_proxy_p = NULL;
T_PROXY_INFO *proxy_info_p = NULL;

T_SHM_SHARD_USER *shm_user_p = NULL;
T_SHM_SHARD_KEY *shm_key_p = NULL;
T_SHM_SHARD_CONN *shm_conn_p = NULL;

static int proxy_shm_initialize (void);
/* END OF SHARD SHM */

/* Cleared by cleanup() on SIGTERM/SIGINT to request a graceful shutdown that is
 * carried out from the main loop. Initialised here rather than in main() so a
 * signal arriving during start-up is not overwritten afterwards.
 * volatile sig_atomic_t: written from a signal handler and polled by the loop,
 * so the compiler must not cache it. 
 */
volatile sig_atomic_t proxy_Keep_running = true;

static void cleanup (int signo);

static void proxy_set_hang_check_time (void);
static void proxy_unset_hang_check_time (void);

void
proxy_term (void)
{
#ifdef SOLARIS
  SLEEP_MILISEC (1, 0);
#endif
  proxy_handler_destroy ();
  proxy_io_destroy ();
  shard_stmt_destroy ();

  proxy_log_close ();
  proxy_access_log_close ();

  return;
}

static void
cleanup (int signo)
{

  (void) signo;

  /* Avoid async-signal-unsafe functions in signal handlers to prevent aborts; defer graceful shutdown to the main loop. */
  proxy_Keep_running = false;
}

int
proxy_shm_initialize (void)
{
  char *p;

  p = getenv (PROXY_ID_ENV_STR);
  if (p == NULL)
    {
      SHARD_ERR ("Failed to getenv(PROXY_ID_ENV_STR).");
      goto return_error;
    }
  parse_int (&proxy_id, p, 10);

  p = getenv (PROXY_SHM_KEY_STR);
  if (p == NULL)
    {
      SHARD_ERR ("Failed to getenv(PROXY_SHM_KEY_STR).");
      goto return_error;
    }
  parse_int (&proxy_shm_id, p, 10);

  shm_proxy_p = (T_SHM_PROXY *) uw_shm_open (proxy_shm_id, SHM_PROXY, SHM_MODE_ADMIN);
  if (shm_proxy_p == NULL)
    {
      SHARD_ERR ("Failed to get shm proxy.");
      goto return_error;
    }

  proxy_info_p = shard_shm_find_proxy_info (shm_proxy_p, proxy_id);
  if (proxy_info_p == NULL)
    {
      SHARD_ERR ("Failed to get proxy info.");
      goto return_error;
    }

  shm_as_p = (T_SHM_APPL_SERVER *) uw_shm_open (proxy_info_p->appl_server_shm_id, SHM_APPL_SERVER, SHM_MODE_ADMIN);
  if (shm_as_p == NULL)
    {
      SHARD_ERR ("Failed to open shared memory. " "(SHM_APPL_SERVER, shm_key:%d).", appl_server_shm_id);
      goto return_error;
    }

  shm_user_p = shard_metadata_get_user (shm_proxy_p);
  if (shm_user_p == NULL)
    {
      SHARD_ERR ("Failed to get shm metadata user info.");
      goto return_error;
    }

  shm_key_p = shard_metadata_get_key (shm_proxy_p);
  if (shm_key_p == NULL)
    {
      SHARD_ERR ("Failed to get shm metadata shard key info.");
      goto return_error;
    }

  shm_conn_p = shard_metadata_get_conn (shm_proxy_p);
  if (shm_conn_p == NULL)
    {
      SHARD_ERR ("Failed to get shm metadata connection info.");
      goto return_error;
    }

  return 0;

return_error:
  SHARD_ERR ("Failed to initialize shard shared memory.");

  return -1;
}

int
main (int argc, char *argv[])
{
  int error;
  const char *conf_file = NULL;

  signal (SIGTERM, cleanup);
  signal (SIGINT, cleanup);
#if !defined(WINDOWS)
  signal (SIGPIPE, SIG_IGN);
#endif

  error = proxy_shm_initialize ();
  if (error)
    {
      return error;
    }

  error = register_fn_get_shard_key ();
  if (error)
    {
      PROXY_LOG (PROXY_LOG_MODE_ERROR, "Failed to register shard hashing function.");
      return error;
    }

#if defined(WINDOWS)
  if (wsa_initialize () < 0)
    {
      PROXY_LOG (PROXY_LOG_MODE_ERROR, "Failed to initialize WSA.");
      return error;
    }
#endif

  /* SHARD TODO : initialize IO */
  error = proxy_io_initialize ();
  if (error)
    {
      PROXY_LOG (PROXY_LOG_MODE_ERROR, "Failed to initialize proxy IO.");
      return error;
    }

  error = shard_stmt_initialize (proxy_info_p->max_prepared_stmt_count);
  if (error)
    {
      PROXY_LOG (PROXY_LOG_MODE_ERROR, "Failed to initialize proxy statement pool.");
      return error;
    }

  error = proxy_handler_initialize ();
  if (error)
    {
      PROXY_LOG (PROXY_LOG_MODE_ERROR, "Failed to initialize proxy context handler.");
      return error;
    }

#if !defined(WINDOWS)
  /* load the copy of cubrid.conf made at broker start, as the CAS does (boot_restart_client),
   * so that cubrid.conf edited after the start does not change or stop a restarted proxy */
  conf_file = getenv (CUBRID_CONF_FOR_BROKER);
  if (conf_file != NULL && access (conf_file, R_OK) != 0)
    {
      conf_file = NULL;
    }
#endif

  if (sysprm_load_and_init (NULL, conf_file, SYSPRM_IGNORE_INTL_PARAMS) != NO_ERROR)
    {
      PROXY_LOG (PROXY_LOG_MODE_ERROR, "System Parameter load failed.");
      return -1;
    }

  PROXY_LOG (PROXY_LOG_MODE_ERROR, "Shard proxy started.");
  while (proxy_Keep_running)
    {
      /*
       * Since every operation in proxy main is non-blocking
       * (which is not the case in cas main),
       * proxy_set_hang_check_time is placed at the beginning and
       * proxy_unset_hang_check_time is at the end.
       */
      proxy_set_hang_check_time ();

      /* read or write */
      proxy_io_process ();

      /* process message */
      proxy_handler_process ();

      /* process timer */
      proxy_timer_process ();

      proxy_unset_hang_check_time ();
    }
  PROXY_LOG (PROXY_LOG_MODE_NOTICE, "Shard proxy going down.");

  proxy_term ();
  return 0;
}

static void
proxy_set_hang_check_time ()
{
  if (proxy_info_p != NULL && shm_as_p != NULL && shm_as_p->monitor_hang_flag)
    {
      proxy_info_p->claimed_alive_time = time (NULL);
    }
}

static void
proxy_unset_hang_check_time ()
{
  if (proxy_info_p != NULL && shm_as_p != NULL && shm_as_p->monitor_hang_flag)
    {
      proxy_info_p->claimed_alive_time = (time_t) 0;
    }
}
