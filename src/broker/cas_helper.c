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
 * cas_helper.c - the helper connections a CAS gets from its broker
 *
 * A parallel scan of the server whose workers call stored procedures asks the client that runs the query for helper
 * connections (METHOD_CALLBACK_START_HELPERS): connections that join the session of the client and run the SQL of
 * those procedures, one for each worker. A CAS gets them from its own broker: it connects to the broker port as a
 * client of the type CAS_CLIENT_HELPER, with the database, the user and the session of its own client. The broker
 * gives it an idle CAS or refuses at once. The CAS it gets connects to the database as for any client, joins the
 * session, and serves it (cas_main_loop ()) until the server sends it back, when the request that asked ends.
 * This CAS only keeps the sockets, and closes them when the function it runs for its client ends.
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#if !defined(WINDOWS)
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#endif /* !WINDOWS */

#include "porting.h"
#include "cas_common.h"
#include "cas_common_vars.h"
#include "cas_protocol.h"
#include "cas_log.h"
#include "cas_helper.h"
#include "broker_shm.h"
#include "dbi.h"

/* how long this CAS waits for the broker, and for a CAS it got to connect to the database */
#define CAS_HELPER_TIMEOUT_MSECS	3000
#define CAS_HELPER_MAX			64

#if !defined(WINDOWS)
static SOCKET cas_Helper_socks[CAS_HELPER_MAX];
static int cas_Helper_count = 0;

static int cas_helper_write (SOCKET sock, const char *buf, int size);
static int cas_helper_read (SOCKET sock, char *buf, int size);
static SOCKET cas_helper_connect (const char *db_info);
static bool cas_helper_read_connect_reply (SOCKET sock);

static int
cas_helper_write (SOCKET sock, const char *buf, int size)
{
  struct pollfd po = { sock, POLLOUT, 0 };
  int n;

  while (size > 0)
    {
      n = poll (&po, 1, CAS_HELPER_TIMEOUT_MSECS);
      if (n < 0 && errno == EINTR)
	{
	  continue;
	}
      if (n <= 0)
	{
	  return -1;
	}
      n = send (sock, buf, size, MSG_NOSIGNAL);
      if (n <= 0)
	{
	  return -1;
	}
      buf += n;
      size -= n;
    }
  return 0;
}

static int
cas_helper_read (SOCKET sock, char *buf, int size)
{
  struct pollfd po = { sock, POLLIN, 0 };
  int n;

  while (size > 0)
    {
      n = poll (&po, 1, CAS_HELPER_TIMEOUT_MSECS);
      if (n < 0 && errno == EINTR)
	{
	  continue;
	}
      if (n <= 0)
	{
	  return -1;
	}
      n = recv (sock, buf, size, 0);
      if (n <= 0)
	{
	  return -1;
	}
      buf += n;
      size -= n;
    }
  return 0;
}

/*
 * cas_helper_connect () - ask the broker of this CAS for a CAS, and send it what to connect to
 *   return: the socket, or INVALID_SOCKET if the broker has no idle CAS
 *   db_info(in): SRV_CON_DB_INFO_SIZE bytes
 */
static SOCKET
cas_helper_connect (const char *db_info)
{
  struct sockaddr_in addr;
  char driver_info[SRV_CON_CLIENT_INFO_SIZE];
  SOCKET sock;
  int status;
  int one = 1;

  sock = socket (AF_INET, SOCK_STREAM, 0);
  if (IS_INVALID_SOCKET (sock))
    {
      return INVALID_SOCKET;
    }

  memset (&addr, 0, sizeof (addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons ((unsigned short) shm_appl->broker_port);
  addr.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
  if (connect (sock, (struct sockaddr *) &addr, sizeof (addr)) < 0)
    {
      CLOSE_SOCKET (sock);
      return INVALID_SOCKET;
    }
  setsockopt (sock, IPPROTO_TCP, TCP_NODELAY, (char *) &one, sizeof (one));

  memset (driver_info, 0, sizeof (driver_info));
  memcpy (driver_info, SRV_CON_CLIENT_MAGIC_STR, SRV_CON_CLIENT_MAGIC_LEN);
  driver_info[SRV_CON_MSG_IDX_CLIENT_TYPE] = CAS_CLIENT_HELPER;
  driver_info[SRV_CON_MSG_IDX_PROTO_VERSION] = CAS_PROTO_PACK_CURRENT_NET_VER;
  driver_info[SRV_CON_MSG_IDX_FUNCTION_FLAG] = (char) BROKER_RENEWED_ERROR_CODE;

  /* the broker answers only to refuse; the CAS it hands the socket to answers 0 */
  if (cas_helper_write (sock, driver_info, sizeof (driver_info)) < 0
      || cas_helper_read (sock, (char *) &status, sizeof (int)) < 0 || ntohl (status) != 0
      || cas_helper_write (sock, db_info, SRV_CON_DB_INFO_SIZE) < 0)
    {
      CLOSE_SOCKET (sock);
      return INVALID_SOCKET;
    }
  return sock;
}

/*
 * cas_helper_read_connect_reply () - read what the CAS behind sock answers once it connected to the database
 *   return: whether it joined the session of this CAS
 */
static bool
cas_helper_read_connect_reply (SOCKET sock)
{
  char buf[CAS_CONNECTION_REPLY_SIZE];
  char cas_info[CAS_INFO_SIZE];
  char skip[256];
  int size, cas_pid, n;
  SESSION_ID id;

  if (cas_helper_read (sock, (char *) &size, sizeof (int)) < 0 || cas_helper_read (sock, cas_info, CAS_INFO_SIZE) < 0)
    {
      return false;
    }
  size = ntohl (size);
  if (size != CAS_CONNECTION_REPLY_SIZE)
    {
      /* an error: its indicator, its code and its message */
      while (size > 0)
	{
	  n = MIN (size, (int) sizeof (skip));
	  if (cas_helper_read (sock, skip, n) < 0)
	    {
	      break;
	    }
	  size -= n;
	}
      return false;
    }
  if (cas_helper_read (sock, buf, size) < 0)
    {
      return false;
    }

  /* an error of this size starts with its indicator, which is negative */
  memcpy (&cas_pid, buf, CAS_PID_SIZE);
  if ((int) ntohl (cas_pid) <= 0)
    {
      return false;
    }
  /* the server gives a session of its own to a connection it does not let into the one asked for */
  if (memcmp (buf + size - DRIVER_SESSION_SIZE, db_get_server_session_key (), SERVER_SESSION_KEY_SIZE) != 0)
    {
      return false;
    }
  memcpy (&id, buf + size - DRIVER_SESSION_SIZE + SERVER_SESSION_KEY_SIZE, sizeof (SESSION_ID));
  return ntohl (id) == db_get_session_id ();
}
#endif /* !WINDOWS */

/*
 * cas_helper_start () - start helper connections for the session of this CAS
 *   return: how many started
 *   db_name(in), db_user(in), db_passwd(in): what the client of this CAS connected with
 *   count(in): how many the server asks for
 */
int
cas_helper_start (const char *db_name, const char *db_user, const char *db_passwd, int count)
{
#if defined(WINDOWS)
  return 0;
#else /* WINDOWS */
  char db_info[SRV_CON_DB_INFO_SIZE];
  char *session;
  SESSION_ID id;
  SOCKET socks[CAS_HELPER_MAX];
  int n_socks = 0, started = 0;
  int i;

  /* a client that talks TLS: the broker takes no other kind, and this CAS has no TLS client */
  if (cas_shard_flag == ON || IS_SSL_CLIENT (as_info->driver_info) || db_get_session_id () == DB_EMPTY_SESSION)
    {
      return 0;
    }

  memset (db_info, 0, sizeof (db_info));
  strncpy (db_info, db_name, SRV_CON_DBNAME_SIZE - 1);
  strncpy (db_info + SRV_CON_DBNAME_SIZE, db_user, SRV_CON_DBUSER_SIZE - 1);
  strncpy (db_info + SRV_CON_DBNAME_SIZE + SRV_CON_DBUSER_SIZE, db_passwd, SRV_CON_DBPASSWD_SIZE - 1);
  /* the session, as cas_make_session_for_driver () gives it to a driver */
  session = db_info + SRV_CON_DB_INFO_SIZE - DRIVER_SESSION_SIZE;
  memcpy (session, db_get_server_session_key (), SERVER_SESSION_KEY_SIZE);
  id = htonl (db_get_session_id ());
  memcpy (session + SERVER_SESSION_KEY_SIZE, &id, sizeof (SESSION_ID));
  memcpy (session + SERVER_SESSION_KEY_SIZE + sizeof (SESSION_ID), db_get_session_secret (), SESSION_SECRET_SIZE);

  count = MIN (count, CAS_HELPER_MAX - cas_Helper_count);
  for (i = 0; i < count; i++)
    {
      socks[n_socks] = cas_helper_connect (db_info);
      if (IS_INVALID_SOCKET (socks[n_socks]))
	{
	  /* no idle CAS is left */
	  break;
	}
      n_socks++;
    }
  /* they connect to the database at the same time */
  for (i = 0; i < n_socks; i++)
    {
      if (cas_helper_read_connect_reply (socks[i]))
	{
	  cas_Helper_socks[cas_Helper_count++] = socks[i];
	  started++;
	}
      else
	{
	  CLOSE_SOCKET (socks[i]);
	}
    }

  cas_log_write (0, false, "helper connections: %d asked, %d started", count, started);
  return started;
#endif /* WINDOWS */
}

/*
 * cas_helper_release () - close the sockets of the helper connections: each CAS behind them has been sent back by
 *			   the server, or is when the request of this CAS that asked for it ends
 */
void
cas_helper_release (void)
{
#if !defined(WINDOWS)
  int i;

  for (i = 0; i < cas_Helper_count; i++)
    {
      CLOSE_SOCKET (cas_Helper_socks[i]);
    }
  cas_Helper_count = 0;
#endif /* !WINDOWS */
}
