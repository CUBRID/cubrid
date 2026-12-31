/*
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
 * master_connector.cpp
 */

#include "connection_globals.h"
#include "system_parameter.h"
#include "object_representation.h"
#include "log_common_impl.h"
#include "log_lsa.hpp"
#include "log_manager.h"
#include "heartbeat.h"
#include "error_manager.h"
#include "master_connector.hpp"
#include "server_support.h"
#include "filesys_temp.hpp"
#include "connection_sr.h"
#include "tcp.h"
#include "buffer.hpp"
#include "packet_buffer.hpp"
#include "epoll.hpp"
#include "span.hpp"
#include "porting.h"

#include <tuple>
#include <cstdint>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include <poll.h>
#include <chrono>
#include <string>
#include <type_traits>

#include "memory_private_allocator.hpp"
#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if 0
#define er_log_conn(...) er_log_debug (__VA_ARGS__)
#else
#define er_log_conn(...)
#endif

#define NEXT_STATE(c, x) do { \
    er_log_conn (__FILE__, __LINE__, "fd = %d, set state = %d\n", c->m_conn ? c->m_conn->fd : -1, state::x); \
    (c->m_state = state::x); \
} while (0)

namespace cubconn::master
{
  /* the minimum interval between attempts to re-establish the connection with master */
  static constexpr std::chrono::milliseconds REESTABLISH_INTERVAL { 5 * 1000 };
  /* the longest wait in the event loop */
  static constexpr int EVENT_WAIT_TIMEOUT_MSEC = 5 * 1000;
  /* how long to wait for master to connect to the unix domain socket of this server */
  static constexpr std::chrono::milliseconds UNIXSOCKET_ACCEPT_TIMEOUT { 30 * 1000 };
  /* how long the handshake (until the path of the unix domain socket is sent) waits while master sends nothing */
  static constexpr std::chrono::milliseconds HANDSHAKE_TIMEOUT { 60 * 1000 };

  static bool
  is_valid_early_client_type (int client_type)
  {
    return client_type >= DB_CLIENT_TYPE_DEFAULT && client_type < DB_CLIENT_TYPE_MAX;
  }

  /* Master connector uses Main_entry_p (TT_MASTER) instead of claiming a separate entry. */
  /* It is still registered here for consistency with other connection components.	  */
  REGISTER_CONNECTION (master_connector, 0);

  connector::connector () :
    m_stop (false),
    m_eventfd_context (nullptr),
    m_entry (nullptr),
    m_unixsocket (INVALID_SOCKET),
    m_master_state (master_state::CLOSED),
    m_master_port (0),
    m_registered_once (false),
    m_start_failed (false),
    m_next_reestablish (std::chrono::steady_clock::time_point::min ()),
    m_handshake_deadline (std::chrono::steady_clock::time_point::max ()),
    m_connection_pool (nullptr)
  {
    context *ctx;

    m_context.reset ();

    m_eventfd = eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (m_eventfd == -1)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector: failed to create eventfd\n");
	assert_release (false);
	return;
      }

    ctx = cubmem::alloc_new<context> (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE));
    if (!ctx)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector: failed to allocate memory\n");
	assert_release (false);
	return;
      }

    /* the eventfd has no connection entry. keep the descriptor itself in m_conn so that
     * ctx->m_conn->fd reads back the eventfd (fd is the first member of css_conn_entry).
     */
    ctx->m_conn = reinterpret_cast<css_conn_entry *> (cubmem::alloc_new<int> (
			  shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), m_eventfd));
    if (!ctx->m_conn)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector: failed to allocate memory\n");
	assert_release (false);
	cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), ctx);
	return;
      }
    if (!m_events.add_descriptor (m_eventfd, EPOLLIN, ctx))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector: add_descriptor failed\n");

	/* m_conn was allocated as an int. it must be released as an int. */
	cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE),
			      reinterpret_cast<int *> (ctx->m_conn));
	cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), ctx);
	assert_release (false);
	return;
      }
    /* epoll holds ctx as its user data. release it in the destructor. */
    m_eventfd_context = ctx;
  }

  connector::~connector ()
  {
    this->close_unixsocket ();

    if (m_eventfd_context != nullptr)
      {
	(void) m_events.remove_descriptor (m_eventfd);
	/* m_conn is not a real connection entry. see the constructor. */
	cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE),
			      reinterpret_cast<int *> (m_eventfd_context->m_conn));
	cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), m_eventfd_context);
      }

    if (m_eventfd != -1)
      {
	::close (m_eventfd);
      }
  }

  void connector::stop () noexcept
  {
    std::uint64_t u;
    ssize_t bytes;

    /* stop */
    m_stop = true;

    /* and wakeup */
    u = 1;
    while (true)
      {
	bytes = ::write (m_eventfd, &u, sizeof (u));
	if (bytes == sizeof (u))
	  {
	    break;
	  }

	if (bytes == 0 || (bytes > 0 && static_cast<unsigned long> (bytes) < sizeof (u)))
	  {
	    assert_release (false);
	  }

	assert (bytes < 0);

	if (errno == EINTR)
	  {
	    continue;
	  }
	if (errno == EAGAIN)
	  {
	    break;
	  }
	assert_release (false);
      }
  }

  bool connector::attach (cubthread::entry &entry) noexcept
  {
    m_entry = &entry;
    return true;
  }

  bool connector::attach (connection::pool &pool) noexcept
  {
    m_connection_pool = &pool;
    return true;
  }

  bool connector::run (int port, cubmem::string &server_name) noexcept
  {
    try
      {
	m_master_port = port;
	m_server_name = server_name;

	/* a failure below reports its own error. do not let an error left from the server boot hide it. */
	er_clear ();

	if (!this->connect (port))
	  {
	    er_log_conn (__FILE__, __LINE__, "master::connector->run: connect failed");
	    return false;
	  }

	if (!this->prepare_handshake (server_name))
	  {
	    er_log_conn (__FILE__, __LINE__, "master::connector->run: prepare_handshake failed");
	    (void) this->dispose_master_connection ();
	    return false;
	  }

	if (!this->execute ())
	  {
	    er_log_conn (__FILE__, __LINE__, "master::connector->run: execute failed");
	    return false;
	  }

	return true;
      }
    catch (const std::bad_alloc &)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->run: std::bad_alloc\n");
	return false;
      }
  }

  inline bool connector::make_nonblocking (int fd) noexcept
  {
    int flags;

    if (__builtin_expect (
		(flags = m_events.get_flags (fd)) == -1 ||
		m_events.set_flags (fd, flags | O_NONBLOCK) == -1
		, 0))
      {
	return false;
      }
    return true;
  }

  inline bool connector::opt_socket (int fd) noexcept
  {
    int value;

    /* setsockopt with IPPROTO_TCP can fail if the fd is not a TCP socket (e.g. unix domain) */

    value = static_cast<int> (prm_get_bool_value (PRM_ID_TCP_KEEPALIVE));
    setsockopt (fd, SOL_SOCKET, SO_KEEPALIVE, &value, sizeof (value));

    value = prm_get_integer_value (PRM_ID_TCP_KEEPALIVE_IDLE);
    setsockopt (fd, IPPROTO_TCP, TCP_KEEPIDLE, &value, sizeof (value));

    value = prm_get_integer_value (PRM_ID_TCP_KEEPALIVE_INTERVAL);
    setsockopt (fd, IPPROTO_TCP, TCP_KEEPINTVL, &value, sizeof (value));

    value = prm_get_integer_value (PRM_ID_TCP_KEEPALIVE_COUNT);
    setsockopt (fd, IPPROTO_TCP, TCP_KEEPCNT, &value, sizeof (value));

    return true;
  }

  inline bool connector::dispose_connection (context *ctx)
  {
    /* remove the fd which is reset by peer */
    if (!m_events.remove_descriptor (ctx->m_conn->fd))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->dispose_connection: m_events->remove_descriptor failed: %s",
		     strerror (errno));
	return false;
      }
    /* if this is an error (refuse) context, the connection entry was temporarily allocated. */
    /* DO NOT PASS it to css_free_conn (which expects a pool entry). */
    if (ctx->m_has_error)
      {
	if (!IS_INVALID_SOCKET (ctx->m_conn->fd))
	  {
	    css_shutdown_socket (ctx->m_conn->fd);
	    ctx->m_conn->fd = INVALID_SOCKET;
	  }
	cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), ctx->m_conn);
      }
    else
      {
	css_prepare_shutdown_conn (ctx->m_conn);
	css_free_conn (ctx->m_conn);
      }
    cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), ctx);

    return true;
  }

  inline bool connector::update_epoll_events (context *ctx)
  {
    std::uint32_t flags;

    flags = EPOLLIN | EPOLLRDHUP;
    if (ctx->has_data_to_send ())
      {
	flags |= EPOLLOUT;
      }

    if (!m_events.modify_descriptor (ctx->m_conn->fd, flags, ctx))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->update_epoll_events: m_events->modify_descriptor failed: %s",
		     strerror (errno));
	return false;
      }

    return true;
  }

  inline void connector::close_unixsocket () noexcept
  {
    /* callers report the cause of a failure with errno after this. do not let close/unlink overwrite it. */
    int saved_errno = errno;

    if (!IS_INVALID_SOCKET (m_unixsocket))
      {
	::close (m_unixsocket);
	m_unixsocket = INVALID_SOCKET;
      }

    if (!m_unixpath.empty ())
      {
	(void) ::unlink (m_unixpath.c_str ());
	m_unixpath.clear ();
      }

    errno = saved_errno;
  }

  inline bool connector::wait_for_master_on_unixsocket (context *ctx) noexcept
  {
    std::chrono::steady_clock::time_point deadline;
    std::chrono::milliseconds::rep remain;
    struct pollfd pfd[2];
    int rc;

    /* accept () blocks. do not wait forever if master went away before it connects to the socket. */
    pfd[0].fd = m_unixsocket;
    pfd[0].events = POLLIN;
    pfd[0].revents = 0;
    /* master connects to the socket before closing this connection. a hang-up alone means master gave up. */
    pfd[1].fd = ctx->m_conn->fd;
    pfd[1].events = POLLRDHUP;
    pfd[1].revents = 0;

    /* a signal must not restart the whole wait. not bound to the handshake deadline: master connects only after it
     * has received the path, so this wait starts here even if this process was suspended before sending it. */
    deadline = std::chrono::steady_clock::now () + UNIXSOCKET_ACCEPT_TIMEOUT;
    while (true)
      {
	remain = std::chrono::ceil<std::chrono::milliseconds> (deadline - std::chrono::steady_clock::now ()).count ();
	if (remain <= 0)
	  {
	    rc = 0;
	    break;
	  }

	rc = ::poll (pfd, 2, static_cast<int> (remain));
	if (rc < 0 && errno == EINTR)
	  {
	    continue;
	  }
	break;
      }

    if (rc >= 0 && ! (pfd[0].revents & POLLIN))
      {
	/* timed out, or the master connection was closed or broken. master connects to the socket before it
	 * closes the connection, and once connected, it registers this server. poll may have checked the socket
	 * just before master connected, so check it once more rather than closing the connection under master. */
	pfd[0].revents = 0;
	if (::poll (pfd, 1, 0) > 0 && (pfd[0].revents & POLLIN))
	  {
	    return true;
	  }

	if (rc == 0)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HB_PROCESS_EVENT, 2,
		    "Master server did not connect to the unix domain socket of this server in time",
		    m_unixpath.c_str ());
	  }
	else
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HB_PROCESS_EVENT, 2,
		    "Master server closed the connection before connecting to the unix domain socket of this server",
		    m_unixpath.c_str ());
	  }
	return false;
      }

    if (rc < 0)
      {
	er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_TCP_DATAGRAM_ACCEPT, 0);
	return false;
      }

    return true;
  }

  inline context *connector::make_context ()
  {
    context *ctx;

    ctx = cubmem::alloc_new<context> (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE));
    if (!ctx)
      {
	er_log_conn (__FILE__, __LINE__, "memory allocation failed: %s", strerror (errno));
	return nullptr;
      }
    ctx->reset ();

    return ctx;
  }

  inline int connector::connect_to_master (int port) noexcept
  {
    char hostname[CUB_MAXHOSTNAMELEN];
    int fd;

    if (GETHOSTNAME (hostname, CUB_MAXHOSTNAMELEN) != 0)
      {
	er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_ERROR_DURING_SERVER_CONNECT, 1,
			     m_server_name.c_str ());
	return -1;
      }

    /* connect to cub_master */
    fd = css_tcp_client_open ((char *) hostname, port);
    if (IS_INVALID_SOCKET (fd))
      {
	/* error has already been set. */
	er_log_conn (__FILE__, __LINE__, "master::connector->connect_to_master: failed to connect - error: %s",
		     strerror (errno));
	return -1;
      }

    return fd;
  }

  bool connector::connect (int port) noexcept
  {
    css_conn_entry *conn;
    SOCKET fd;

    fd = this->connect_to_master (port);
    if (IS_INVALID_SOCKET (fd))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->connect: failed to connect - error: %s", strerror (errno));
	return false;
      }

    assert (!this->m_events.is_nonblocking (fd));

    if (!this->make_nonblocking (fd))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->connect: make_nonblocking failed - error: %s", strerror (errno));
	er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_ERROR_DURING_SERVER_CONNECT, 1,
			     m_server_name.c_str ());
	::close (fd);
	return false;
      }

    /* make new connection */
    conn = css_make_conn (fd);
    if (!conn)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->connect: css_make_conn failed: can't recover this");
	/* css_make_conn sets no error when no entry is free, and errno is not from this failure. do not append the os error */
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_ERROR_DURING_SERVER_CONNECT, 1, m_server_name.c_str ());
	::close (fd);
	return false;
      }
    m_context.m_conn = conn;
    m_master_state = master_state::CONNECTED;

    return true;
  }

  inline void connector::set_registrant (css_server_proc_register *proc_register,
					 cubmem::string &server_name) noexcept
  {
    char *p, *last;
    char **argv;

    memcpy (proc_register->server_name, server_name.c_str (), server_name.length () + 1);
    proc_register->server_name_length = server_name.length ();
    proc_register->pid = getpid ();
    strncpy_bufsize (proc_register->exec_path, css_get_exec_path ());

    p = (char *) proc_register->args;
    last = p + proc_register->CSS_SERVER_MAX_SZ_PROC_ARGS;
    for (argv = css_get_argv (); *argv; argv++)
      {
	p += snprintf (p, MAX ((last - p), 0), "%s ", *argv);
      }
  }

  void connector::log_bad_alloc (const char *where) noexcept
  {
    auto now = std::chrono::steady_clock::now ();
    if (m_last_bad_alloc_log == std::chrono::steady_clock::time_point {}
	|| (now - m_last_bad_alloc_log) >= std::chrono::seconds (1))
      {
	m_last_bad_alloc_log = now;
	er_log_conn (__FILE__, __LINE__, "master::connector: std::bad_alloc in %s\n", where);
      }
  }

  inline bool connector::prepare_handshake (cubmem::string &server_name)
  {
    NET_HEADER *header[3];
    /* header[0]: magic number packet */
    /* header[1]: command header packet */
    /* header[2]: data header for registrant packet */
    CSS_SERVER_PROC_REGISTER *registrant;
    unsigned short request_id;
    css_conn_entry *conn;

    conn = m_context.m_conn;
    /* clear the packet buffer */
    m_context.m_sendbuf.clear ();
    header[0] = m_context.allocate<NET_HEADER> ();
    header[1] = m_context.allocate<NET_HEADER> ();
    header[2] = m_context.allocate<NET_HEADER> ();
    registrant = m_context.allocate<CSS_SERVER_PROC_REGISTER> ();
    /* cub_server magic number to be delivered to cub_master */
    std::memcpy ((char *) header[0], css_Net_magic, sizeof (css_Net_magic));
    /* make the name pakcet to register this server to cub_master */
    this->set_registrant (registrant, server_name);
    /* headers */
    request_id = css_get_request_id (conn);
    css_set_net_header (header[1], COMMAND_TYPE, SERVER_REQUEST_FROM_SERVER, request_id, sizeof (CSS_SERVER_PROC_REGISTER),
			conn->get_tran_index (), conn->invalidate_snapshot, conn->db_error);
    css_set_net_header (header[2], DATA_TYPE, 0, request_id, sizeof (CSS_SERVER_PROC_REGISTER), conn->get_tran_index (),
			conn->invalidate_snapshot, conn->db_error);
    /* register the packets */
    m_context.push_for_send ({ reinterpret_cast<std::byte *> (header[0]), sizeof (NET_HEADER) });
    m_context.push_for_send ({ reinterpret_cast<std::byte *> (header[1]), sizeof (NET_HEADER) });
    m_context.push_for_send ({ reinterpret_cast<std::byte *> (header[2]), sizeof (NET_HEADER) });
    m_context.push_for_send ({ reinterpret_cast<std::byte *> (registrant), sizeof (CSS_SERVER_PROC_REGISTER) });
    /* make the packets to msghdr */
    m_context.m_sendbuf.stamp_msghdr ();

    if (!m_events.add_descriptor (conn->fd, EPOLLIN | EPOLLOUT | EPOLLRDHUP, &m_context))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->prepare_handshake: m_events->add_descriptor failed: %s",
		     strerror (errno));
	/* epoll_ctl failed. report it with the os error, as connect () does for make_nonblocking () */
	er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_ERROR_DURING_SERVER_CONNECT, 1,
			     m_server_name.c_str ());
	return false;
      }
    m_master_state = master_state::WAIT_RESPONSE;
    m_handshake_deadline = std::chrono::steady_clock::now () + HANDSHAKE_TIMEOUT;

    return true;
  }

  inline bool connector::prepare_switch_to_unix_socket (context *ctx)
  {
    NET_HEADER *header;
    css_conn_entry *conn;

    conn = ctx->m_conn;
    /* defensive: every failure path already closes it, but never overwrite an open socket */
    this->close_unixsocket ();

    /* send the pathname for the datagram */
    /* be sure to open the datagram first.  */
    char pid_buf[32];
    std::snprintf (pid_buf, sizeof (pid_buf), "/cubrid_tcp_setup_server%d", (int) getpid ());
    m_unixpath = filesys::temp_directory_path ();
    m_unixpath += pid_buf;
    (void) ::unlink (m_unixpath.c_str ());

    /* setup unix domain socket and get the path */
    if (!css_tcp_setup_server_datagram (m_unixpath.c_str (), &m_unixsocket))
      {
	/* the socket has been closed. remove the socket file if bind succeeded */
	this->close_unixsocket ();
	css_set_server_connect_error (m_server_name.c_str ());
	return false;
      }

    /* clear the packet buffer */
    ctx->m_sendbuf.clear ();
    header = ctx->allocate<NET_HEADER> ();
    /* unix path to open new unix connection to master */
    css_set_net_header (header, DATA_TYPE, 0, conn->request_id, m_unixpath.length () + 1, conn->get_tran_index (),
			conn->invalidate_snapshot, conn->db_error);
    ctx->push_for_send ({ reinterpret_cast<std::byte *> (header), sizeof (NET_HEADER) });
    ctx->push_for_send ({ reinterpret_cast<std::byte *> (const_cast<char *> (m_unixpath.c_str ())), m_unixpath.length () + 1 });
    /* make the packets to msghdr */
    ctx->m_sendbuf.stamp_msghdr ();

    /* update the events */
    if (!this->update_epoll_events (ctx))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->execute: update_epoll_events failed: %s", strerror (errno));
	this->close_unixsocket ();
	return false;
      }
    return true;
  }

  inline bool connector::prepare_reply (context *ctx, int reason)
  {
    css_conn_entry *conn;
    NET_HEADER *header;
    int *reason_buffer;

    conn = ctx->m_conn;

    /* clear the packet buffer */
    ctx->m_sendbuf.clear ();
    header = ctx->allocate<NET_HEADER> ();
    reason_buffer = ctx->allocate<int> ();

    css_set_net_header (header, DATA_TYPE, 0, conn->request_id, sizeof (int), conn->get_tran_index (),
			conn->invalidate_snapshot, conn->db_error);
    *reinterpret_cast<int *> (reason_buffer) = htonl (reason);

    ctx->push_for_send ({ reinterpret_cast<std::byte *> (header), sizeof (NET_HEADER) });
    ctx->push_for_send ({ reinterpret_cast<std::byte *> (reason_buffer), sizeof (int) });

    /* make the packets to msghdr */
    ctx->m_sendbuf.stamp_msghdr ();

    return true;
  }

  inline bool connector::prepare_reply_refuse_connection (context *ctx, int reason)
  {
    NET_HEADER *header[2];
    css_conn_entry *conn;
    std::aligned_storage_t<1024, 8> *error_buffer;
    int *reason_buffer;
    int error_length;

    conn = ctx->m_conn;

    /* clear the packet buffer */
    ctx->m_sendbuf.clear ();
    header[0] = ctx->allocate<NET_HEADER> ();
    header[1] = ctx->allocate<NET_HEADER> ();
    reason_buffer = ctx->allocate<int> ();
    error_buffer = ctx->allocate<std::aligned_storage_t<1024, 8>> ();

    /* set reason */
    error_length = 1024;

    css_set_net_header (header[0], DATA_TYPE, 0, conn->request_id, sizeof (int), conn->get_tran_index (),
			conn->invalidate_snapshot, conn->db_error);
    *reinterpret_cast<int *> (reason_buffer) = htonl (reason);

    conn->db_error = er_errid ();
    er_get_area_error (reinterpret_cast<char *> (error_buffer), &error_length);
    css_set_net_header (header[1], ERROR_TYPE, 0, conn->request_id, error_length, conn->get_tran_index (),
			conn->invalidate_snapshot, conn->db_error);

    ctx->push_for_send ({ reinterpret_cast<std::byte *> (header[0]), sizeof (NET_HEADER) });
    ctx->push_for_send ({ reinterpret_cast<std::byte *> (reason_buffer), sizeof (int) });
    ctx->push_for_send ({ reinterpret_cast<std::byte *> (header[1]), sizeof (NET_HEADER) });
    ctx->push_for_send ({ reinterpret_cast<std::byte *> (error_buffer), static_cast<std::size_t> (error_length) });

    /* make the packets to msghdr */
    ctx->m_sendbuf.stamp_msghdr ();
    ctx->m_has_error = true;

    if (!m_events.add_descriptor (ctx->m_conn->fd, EPOLLIN | EPOLLOUT | EPOLLRDHUP, ctx))
      {
	er_log_conn (__FILE__, __LINE__,
		     "master::connector->prepare_reply_refuse_connection: m_events->add_descriptor failed: %s", strerror (errno));
	return false;
      }

    er_clear ();
    return true;
  }

  inline bool connector::prepare_heartbeat_send_request (context *ctx, CSS_SERVER_REQUEST command)
  {
    int *response;

    /* clear the packet buffer */
    ctx->m_sendbuf.clear ();
    response = ctx->allocate<int> ();
    *response = htonl (command);

    ctx->push ({ reinterpret_cast<std::byte *> (response), sizeof (int) });

    /* make the packets to msghdr */
    ctx->m_sendbuf.stamp_msghdr ();

    /* update the events */
    if (!this->update_epoll_events (ctx))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->prepare_heartbeat_send_request: update_epoll_events failed: %s",
		     strerror (errno));
	return false;
      }
    return true;
  }

  inline bool connector::prepare_heartbeat_send_request_with_data (context *ctx, CSS_SERVER_REQUEST command,
      std::byte *data, std::size_t size)
  {
#define BODY_SIZE 2048
    std::aligned_storage_t<BODY_SIZE, 8> *body;
    int *response;

    /* clear the packet buffer */
    ctx->m_sendbuf.clear ();

    response = ctx->allocate<int> ();
    *response = htonl (command);

    /* this must be fixed if you wanna store the data bigger than BODY_SIZE-bytes */
    /* you can generalize size using template */
    assert_release (size <= BODY_SIZE);
    body = ctx->allocate<std::aligned_storage_t<BODY_SIZE, 8>> ();
    std::memcpy (body, data, size);

    ctx->push ({ reinterpret_cast<std::byte *> (response), sizeof (int) });
    ctx->push ({ reinterpret_cast<std::byte *> (body), size });

    /* make the packets to msghdr */
    ctx->m_sendbuf.stamp_msghdr ();

#undef BODY_SIZE

    /* update the events */
    if (!this->update_epoll_events (ctx))
      {
	er_log_conn (__FILE__, __LINE__,
		     "master::connector->prepare_heartbeat_send_request_with_data: update_epoll_events failed: %s", strerror (errno));
	return false;
      }
    return true;
  }

  inline bool connector::prepare_heartbeat_register (context *ctx)
  {
    hbp_proc_register *hbp_register;

    hbp_register = hb_make_set_hbp_register (HB_PTYPE_SERVER);
    if (hbp_register == NULL)
      {
	er_log_conn (ARG_FILE_LINE, "master::connector->hb_make_set_hbp_register: hbp_register failed. \n");
	return false;
      }

    if (!this->prepare_heartbeat_send_request_with_data (ctx, SERVER_REGISTER_HA_PROCESS,
	reinterpret_cast<std::byte *> (hbp_register), sizeof (*hbp_register)))
      {
	shmem_heap_free (hbp_register);
	hbp_register = NULL;
	return false;
      }
    shmem_heap_free (hbp_register);
    hbp_register = NULL;
    return true;
  }

  inline bool connector::prepare_heartbeat_ha_mode (context *ctx)
  {
    int *response;

    /* clear the packet buffer */
    ctx->m_sendbuf.clear ();
    response = ctx->allocate<int> ();

    if (HA_DISABLED ())
      {
	*response = htonl (HA_SERVER_STATE_NA);
      }
    else
      {
	*response = htonl (css_ha_server_state ());
      }

    ctx->push ({ reinterpret_cast<std::byte *> (response), sizeof (int) });

    /* make the packets to msghdr */
    ctx->m_sendbuf.stamp_msghdr ();

    /* update the events */
    if (!this->update_epoll_events (ctx))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->prepare_heartbeat_ha_mode: update_epoll_events failed: %s",
		     strerror (errno));
	return false;
      }
    return true;
  }

  inline bool connector::prepare_heartbeat_log_eof (context *ctx)
  {
    static LOG_LSA prev_eof_lsa = LSA_INITIALIZER;
    alignas (8) std::byte reply[OR_LOG_LSA_ALIGNED_SIZE];

    assert (m_entry != nullptr);
    LOG_CS_ENTER_READ_MODE (m_entry);

    const LOG_LSA eof_lsa = log_get_eof_lsa ();
    (void) or_pack_log_lsa (reinterpret_cast<char *> (reply), &eof_lsa);

    LOG_CS_EXIT (m_entry);

    if (LSA_EQ (&prev_eof_lsa, &eof_lsa))
      {
	er_log_debug (ARG_FILE_LINE, "Disk failure has been occurred: prev_eof_lsa(%lld, %d), eof_lsa(%lld, %d)\n",
		      LSA_AS_ARGS (&prev_eof_lsa), LSA_AS_ARGS (&eof_lsa));
      }
    else
      {
	LSA_COPY (&prev_eof_lsa, &eof_lsa);
      }

    if (!this->prepare_heartbeat_send_request_with_data (ctx, SERVER_GET_EOF, reply, OR_LOG_LSA_ALIGNED_SIZE))
      {
	return false;
      }
    return true;
  }

  inline bool connector::switch_to_unix_socket (context *ctx)
  {
    int datagram_fd;

    /* wait to be reqeusted to connect from master */
    if (!this->wait_for_master_on_unixsocket (ctx))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->switch_to_unix_socket: master did not connect: %s",
		     strerror (errno));
	this->close_unixsocket ();
	return false;
      }

    if (!css_tcp_listen_server_datagram (m_unixsocket, &datagram_fd))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->switch_to_unix_socket: css_tcp_listen_server_datagram failed: %s",
		     strerror (errno));

	this->close_unixsocket ();
	er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_ERROR_DURING_SERVER_CONNECT, 1,
			     m_server_name.c_str ());
	return false;
      }

    /* only connected file descriptor is needed */
    this->close_unixsocket ();

    /* remove original */
    if (!m_events.remove_descriptor (ctx->m_conn->fd))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->switch_to_unix_socket: m_events->remove_descriptor failed: %s",
		     strerror (errno));
	::close (datagram_fd);
	return false;
      }

    /* release the original first. only one connection entry is reserved for master,
     * so making the new one first fails while the clients use up the others. */
    css_prepare_shutdown_conn (ctx->m_conn);
    css_free_conn (ctx->m_conn);

    /* new connection */
    ctx->m_conn = css_make_conn (datagram_fd);
    if (ctx->m_conn == nullptr)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->switch_to_unix_socket: css_make_conn failed");
	::close (datagram_fd);
	return false;
      }

    /* make new socket non-blocking */
    assert (!this->m_events.is_nonblocking (datagram_fd));
    if (!this->make_nonblocking (datagram_fd))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->switch_to_unix_socket: m_events->make_nonblocking failed: %s",
		     strerror (errno));
	return false;
      }

    if (!m_events.add_descriptor (ctx->m_conn->fd, EPOLLIN | EPOLLRDHUP, ctx))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->switch_to_unix_socket: m_events->add_descriptor failed: %s",
		     strerror (errno));
	return false;
      }

    er_log_debug (__FILE__, __LINE__, "successfully switched to unix domain socket\n");
    m_master_state = master_state::ESTABLISHED;

    return true;
  }

  inline result connector::handshake_from_master (context *ctx)
  {
    const int *buf;
    result status;
    int response;

    std::tie (status, buf) = buffered_socket::read_fixed_size<int> (ctx->m_conn->fd, ctx->m_recvbuf);
    if (status != result::Ok)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->execute: read_fixed_size returned %d", status);
	return status;
      }

    response = ntohl (*buf);
    ctx->m_recvbuf.mark_consumed ();

    er_log_debug (__FILE__, __LINE__, "cub_server received %d as response from master\n", response);

    switch (response)
      {
      case SERVER_ALREADY_EXISTS:
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_SERVER_ALREADY_EXISTS, 1, m_server_name.c_str ());
	return result::Error;

      case SERVER_REQUEST_ACCEPTED:
	er_log_debug (__FILE__, __LINE__, "successfully connected to master\n");
	if (!this->prepare_switch_to_unix_socket (ctx))
	  {
	    return result::Error;
	  }
	break;

      default:
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_ERROR_DURING_SERVER_CONNECT, 1, m_server_name.c_str ());
	return result::Error;
      }

    return result::Ok;
  }

  inline result connector::request_new_client (context *ctx)
  {
    context *new_ctx = nullptr;
    CSS_CONN_ENTRY *pre_conn = nullptr;
    CSS_CONN_ENTRY *conn = nullptr;
    unsigned short request_id;
    SOCKET new_fd;
    int client_type;
    bool pending_client_type = false;
    result status;

    /* master context goes back to waiting for next request regardless of send path */
    NEXT_STATE (ctx, RecvRequestType);
    client_type = ctx->m_pending_client_type;
    ctx->m_pending_client_type = DB_CLIENT_TYPE_UNKNOWN;

    /* receive new socket descriptor from the master */
    new_fd = css_open_new_socket_from_master (ctx->m_conn->fd, &request_id);
    er_log_conn (__FILE__, __LINE__, "master::connector->request_new_client: unpack new socket: %d\n", new_fd);
    if (IS_INVALID_SOCKET (new_fd))
      {
	er_log_debug (__FILE__, __LINE__,
		      "master::connector->request_new_client: failed to receive client socket from master. \
		      this usually indicates the master process cannot accept new connections. \
		      check master process logs and system fd limits (ulimit -n, /proc/sys/fs/file-max)");
	return result::Reset;
      }

    if (!this->opt_socket (new_fd) || !this->make_nonblocking (new_fd))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->request_new_client: %s", strerror (errno));
	::close (new_fd);

	/* this return value indicates the status of the master connection, so */
	/* return RefuseConnection and close new connections here. */
	return result::RefuseConnection;
      }

    try
      {
	/* make new context and conn */
	new_ctx = make_context ();
	if (new_ctx == nullptr)
	  {
	    pre_conn = css_make_conn (new_fd);
	    if (pre_conn != nullptr && m_entry != nullptr)
	      {
		CSS_CONN_ENTRY *prev_conn = m_entry->conn_entry;
		m_entry->conn_entry = pre_conn;
		new_ctx = make_context ();
		m_entry->conn_entry = prev_conn;
	      }
	    if (new_ctx == nullptr)
	      {
		if (pre_conn != nullptr)
		  {
		    pre_conn->fd = INVALID_SOCKET;
		    css_prepare_shutdown_conn (pre_conn);
		    css_free_conn (pre_conn);
		  }
		::close (new_fd);
		return result::RefuseConnection;
	      }
	  }

	/* check */
	if (prm_get_bool_value (PRM_ID_ACCESS_IP_CONTROL) == true && css_check_accessibility (new_fd) != NO_ERROR)
	  {
	    if (pre_conn != nullptr)
	      {
		pre_conn->fd = INVALID_SOCKET;
		css_prepare_shutdown_conn (pre_conn);
		css_free_conn (pre_conn);
		pre_conn = nullptr;
	      }
	    NEXT_STATE (ctx, RecvRequestType);
	    new_ctx->m_conn = cubmem::alloc_new<css_conn_entry> (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE));
	    if (new_ctx->m_conn == nullptr)
	      {
		css_shutdown_socket (new_fd);
		cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx);
		return result::RefuseConnection;
	      }
	    css_initialize_conn (new_ctx->m_conn, new_fd);
	    new_ctx->m_conn->request_id = request_id;
	    new_ctx->m_has_error = true;

	    if (!this->prepare_reply_refuse_connection (new_ctx, SERVER_INACCESSIBLE_IP))
	      {
		/* the fd received from master is not registered anywhere. close it here. */
		css_shutdown_socket (new_fd);
		cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx->m_conn);
		cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx);

		return result::RefuseConnection;
	      }

	    NEXT_STATE (new_ctx, SendReplyToClient);
	    return result::RefuseConnection;
	  }

	if (is_valid_early_client_type (client_type))
	  {
	    if (css_increment_num_conn ((BOOT_CLIENT_TYPE) client_type) != NO_ERROR)
	      {
		if (pre_conn != nullptr)
		  {
		    pre_conn->fd = INVALID_SOCKET;
		    css_prepare_shutdown_conn (pre_conn);
		    css_free_conn (pre_conn);
		    pre_conn = nullptr;
		  }
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_CLIENTS_EXCEEDED, 1, NUM_NORMAL_TRANS);

		new_ctx->m_conn = cubmem::alloc_new<css_conn_entry> (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE));
		if (new_ctx->m_conn == nullptr)
		  {
		    css_decrement_num_conn ((BOOT_CLIENT_TYPE) client_type);
		    css_shutdown_socket (new_fd);
		    cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx);
		    return result::RefuseConnection;
		  }
		css_initialize_conn (new_ctx->m_conn, new_fd);
		new_ctx->m_conn->request_id = request_id;
		new_ctx->m_has_error = true;

		if (!this->prepare_reply_refuse_connection (new_ctx, SERVER_CLIENTS_EXCEEDED))
		  {
		    /* the fd received from master is not registered anywhere. close it here. */
		    css_shutdown_socket (new_fd);
		    cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx->m_conn);
		    cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx);

		    return result::RefuseConnection;
		  }

		NEXT_STATE (new_ctx, SendReplyToClient);
		return result::RefuseConnection;
	      }

	    pending_client_type = true;
	  }

	conn = (pre_conn != nullptr) ? pre_conn : css_make_conn (new_fd);
	pre_conn = nullptr;
	if (conn == NULL)
	  {
	    if (pending_client_type)
	      {
		css_decrement_num_conn ((BOOT_CLIENT_TYPE) client_type);
		pending_client_type = false;
	      }

	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_CLIENTS_EXCEEDED, 1, NUM_NORMAL_TRANS);

	    new_ctx->m_conn = cubmem::alloc_new<css_conn_entry> (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE));
	    if (new_ctx->m_conn == nullptr)
	      {
		css_shutdown_socket (new_fd);
		cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx);
		return result::RefuseConnection;
	      }
	    css_initialize_conn (new_ctx->m_conn, new_fd);
	    new_ctx->m_conn->request_id = request_id;
	    new_ctx->m_has_error = true;

	    if (!this->prepare_reply_refuse_connection (new_ctx, SERVER_CLIENTS_EXCEEDED))
	      {
		/* the fd received from master is not registered anywhere. close it here. */
		css_shutdown_socket (new_fd);
		cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx->m_conn);
		cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx);

		return result::RefuseConnection;
	      }

	    NEXT_STATE (new_ctx, SendReplyToClient);
	    return result::RefuseConnection;
	  }

	new_ctx->m_conn = conn;
	conn = nullptr;
	new_ctx->m_conn->request_id = request_id;
	if (pending_client_type)
	  {
	    new_ctx->m_conn->client_type = (BOOT_CLIENT_TYPE) client_type;
	    pending_client_type = false;
	  }
	if (!this->prepare_reply (new_ctx, SERVER_CONNECTED))
	  {
	    css_prepare_shutdown_conn (new_ctx->m_conn);
	    css_free_conn (new_ctx->m_conn);
	    cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx);

	    return result::RefuseConnection;
	  }

	/* try to send and register the fd to epoll if fails. */
	status = buffered_socket::send_partial (new_ctx->m_conn->fd, new_ctx->m_sendbuf);
	if (status == result::Ok)
	  {
	    this->sent_reply_to_client (new_ctx);

	    return result::Ok;
	  }
	else if (status == result::PeerReset || status == result::Error)
	  {
	    css_prepare_shutdown_conn (new_ctx->m_conn);
	    css_free_conn (new_ctx->m_conn);
	    cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx);

	    return result::RefuseConnection;
	  }

	assert (status == result::Pending);

	if (!m_events.add_descriptor (new_ctx->m_conn->fd, EPOLLIN | EPOLLOUT | EPOLLRDHUP, new_ctx))
	  {
	    er_log_conn (__FILE__, __LINE__,
			 "master::connector->request_new_client: m_events->add_descriptor failed: %s", strerror (errno));
	    css_prepare_shutdown_conn (new_ctx->m_conn);
	    css_free_conn (new_ctx->m_conn);
	    cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx);

	    return result::RefuseConnection;
	  }

	NEXT_STATE (new_ctx, SendReplyToClient);
	return result::Ok;
      }
    catch (const std::bad_alloc &)
      {
	this->log_bad_alloc ("request_new_client");
	if (pending_client_type)
	  {
	    css_decrement_num_conn ((BOOT_CLIENT_TYPE) client_type);
	  }
	if (new_ctx != nullptr && new_ctx->m_conn != nullptr)
	  {
	    if (new_ctx->m_has_error)
	      {
		if (!IS_INVALID_SOCKET (new_ctx->m_conn->fd))
		  {
		    css_shutdown_socket (new_ctx->m_conn->fd);
		  }
		cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx->m_conn);
	      }
	    else
	      {
		css_prepare_shutdown_conn (new_ctx->m_conn);
		css_free_conn (new_ctx->m_conn);
	      }
	    new_ctx->m_conn = nullptr;
	  }
	else if (conn != nullptr)
	  {
	    css_prepare_shutdown_conn (conn);
	    css_free_conn (conn);
	  }
	else if (pre_conn != nullptr)
	  {
	    pre_conn->fd = INVALID_SOCKET;
	    css_prepare_shutdown_conn (pre_conn);
	    css_free_conn (pre_conn);
	    ::close (new_fd);
	  }
	else
	  {
	    ::close (new_fd);
	  }
	if (new_ctx != nullptr)
	  {
	    cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), new_ctx);
	  }
	return result::RefuseConnection;
      }
  }

  inline result connector::handle_request (context *ctx)
  {
    const int *buf;
    result status;
    int packed_request, request;

    std::tie (status, buf) = buffered_socket::read_fixed_size<int> (ctx->m_conn->fd, ctx->m_recvbuf);
    if (status != result::Ok)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->handle_request: read_fixed_size returned %d", status);
	return status;
      }

    packed_request = ntohl (*buf);
    request = CSS_UNPACK_SERVER_REQUEST_CODE (packed_request);
    ctx->m_pending_client_type = CSS_UNPACK_SERVER_REQUEST_CLIENT_TYPE (packed_request);
    ctx->m_recvbuf.mark_consumed ();

    er_log_conn (__FILE__, __LINE__, "cub_server received %d as request from master\n", request);

    switch (request)
      {
      case SERVER_START_NEW_CLIENT:
	NEXT_STATE (ctx, RecvNewClient);
	break;

      case SERVER_START_SHUTDOWN:
	if (!HA_DISABLED ())
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HB_PROCESS_EVENT, 2,
		    "Disconnected with the cub_master and will shut itself down", "");
	  }
	m_stop = true;
	NEXT_STATE (ctx, RecvRequestType);
	break;

      case SERVER_STOP_SHUTDOWN:
      case SERVER_SHUTDOWN_IMMEDIATE:
      case SERVER_START_TRACING:
      case SERVER_STOP_TRACING:
      case SERVER_HALT_EXECUTION:
      case SERVER_RESUME_EXECUTION:
      case SERVER_REGISTER_HA_PROCESS:
	NEXT_STATE (ctx, RecvRequestType);
	break;

      case SERVER_GET_HA_MODE:
	if (!this->prepare_heartbeat_ha_mode (ctx))
	  {
	    return result::Error;
	  }
	NEXT_STATE (ctx, SendHBToMaster);
	break;

      case SERVER_CHANGE_HA_MODE:
	NEXT_STATE (ctx, RecvHAMode);
	break;

      case SERVER_GET_EOF:
	if (!this->prepare_heartbeat_log_eof (ctx))
	  {
	    return result::Error;
	  }
	NEXT_STATE (ctx, SendHBToMaster);
	break;

      default:
	er_log_debug (__FILE__, __LINE__, "cub_server received unexpected request: %d\n", request);
	return result::Error;
      }

    return result::Ok;
  }

  inline result connector::change_ha_mode (context *ctx)
  {
    HA_SERVER_STATE state;
    const int *buf;
    result status;

    std::tie (status, buf) = buffered_socket::read_fixed_size<int> (ctx->m_conn->fd, ctx->m_recvbuf);
    if (status != result::Ok)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->change_ha_mode: read_fixed_size returned %d", status);
	return status;
      }

    state = (HA_SERVER_STATE) ntohl (*buf);
    ctx->m_recvbuf.mark_consumed ();

    er_log_debug (__FILE__, __LINE__, "cub_server received request to change ha mode = %d\n", state);

    assert (m_entry != nullptr);

    if (state == HA_SERVER_STATE_ACTIVE || state == HA_SERVER_STATE_STANDBY)
      {
	if (css_change_ha_server_state (m_entry, state, false, HA_CHANGE_MODE_IMMEDIATELY, true) != NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_ERROR_FROM_SERVER, 1, "Cannot change server HA mode");
	  }
      }
    else
      {
	er_log_debug (ARG_FILE_LINE, "ERROR : unexpected state. (state :%d). \n", state);
      }

    state = (HA_SERVER_STATE) htonl ((int) css_ha_server_state ());

    if (!this->prepare_heartbeat_send_request_with_data (ctx, SERVER_CHANGE_HA_MODE, reinterpret_cast<std::byte *> (&state),
	sizeof (state)))
      {
	return result::Error;
      }

    NEXT_STATE (ctx, SendHBToMaster);
    return result::Ok;
  }

  inline bool connector::handle_master_reception (context *ctx)
  {
    result status = result::Ok;

    switch (ctx->m_state)
      {
      case state::RecvInHandshake:
	status = this->handshake_from_master (ctx);
	if (status == result::Ok)
	  {
	    /* otherwise, wait for the rest of the response or fail below */
	    NEXT_STATE (ctx, SwitchToUnixSocket);
	  }
	break;

      case state::RecvRequestType:
	status = this->handle_request (ctx);
	/* next state have already been set in handle_request. */
	break;

      case state::RecvNewClient:
	status = this->request_new_client (ctx);
	/* next state have already been set in request_new_client. */
	break;

      case state::RecvHAMode:
	status = this->change_ha_mode (ctx);
	/* next state have already been set in change_ha_mode. */
	break;

      case state::SendInHandshake:
      case state::SwitchToUnixSocket:
      case state::SendReplyToClient:
      case state::SendHBToMaster:
	/* these will be handled in handle_master_transmission */
	break;

      default:
	er_log_conn (__FILE__, __LINE__, "master::connector->handle_master_connection failed: m_context->state: %d",
		     ctx->m_state);
	assert_release (false);
	break;
      }

    /* Is there an error */
    if (status == result::Reset)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->handle_master_transmission: protocol is messed up somewhere");
	ctx->m_recvbuf.reset ();
	ctx->m_sendbuf.clear ();
	NEXT_STATE (ctx, RecvRequestType);
      }
    else if (status == result::PeerReset)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->handle_master_connection: reset by peer");
	return false;
      }
    else if (status == result::Error)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->handle_master_connection: failed");
	return false;
      }

    return true;
  }

  inline void connector::sent_reply_to_client (context *ctx)
  {
    if (!ctx->m_has_error)
      {
	css_insert_into_active_conn_list (ctx->m_conn);

	ctx->m_conn->request_id = 0;
	try
	  {
	    m_connection_pool->dispatch (ctx->m_conn);
	  }
	catch (const std::bad_alloc &)
	  {
	    this->log_bad_alloc ("dispatch");
	    css_prepare_shutdown_conn (ctx->m_conn);
	    css_free_conn (ctx->m_conn);
	  }
      }
    else
      {
	/* In error context, this conn entry has been temporarily allocated */
	if (!IS_INVALID_SOCKET (ctx->m_conn->fd))
	  {
	    css_shutdown_socket (ctx->m_conn->fd);
	    ctx->m_conn->fd = INVALID_SOCKET;
	  }
	cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), ctx->m_conn);
      }

    ctx->m_conn = nullptr;
    cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_CONN_TABLE), ctx);
  }

  inline bool connector::handle_master_transmission (context *ctx)
  {
    result status;

    assert (ctx->m_state != state::RecvInHandshake &&
	    ctx->m_state != state::RecvRequestType &&
	    ctx->m_state != state::RecvNewClient &&
	    ctx->m_state != state::RecvHAMode);
    assert (ctx && ctx->m_conn);

    if (!ctx->has_data_to_send ())
      {
	/* no data to send */
	return true;
      }

    status = buffered_socket::send_partial (ctx->m_conn->fd, ctx->m_sendbuf);
    if (status == result::PeerReset || status == result::Error)
      {
	return false;
      }
    if (status == result::Pending)
      {
	/* pending */
	return true;
      }

    assert (status == result::Ok);

    /* fully send */
    er_log_conn (__FILE__, __LINE__, "master::connector->handle_master_transmission: fully sent the data to fd = %d\n",
		 ctx->m_conn->fd);

    /* move to next state */
    switch (ctx->m_state)
      {
      case state::SendInHandshake:
	NEXT_STATE (ctx, RecvInHandshake);
	break;

      case state::SwitchToUnixSocket:
	/* switching to unix domain socket */
	if (!this->switch_to_unix_socket (ctx))
	  {
	    er_log_conn (__FILE__, __LINE__,
			 "master::connector->handle_master_transmission: master->switch_to_unix_socket failed");
	    return false;
	  }
	/* register myself to master */
	if (!HA_DISABLED ())
	  {
	    if (!this->prepare_heartbeat_register (ctx))
	      {
		er_log_conn (__FILE__, __LINE__,
			     "master::connector->handle_master_transmission: prepare_heartbeat_register failed");
		return false;
	      }
	    NEXT_STATE (ctx, SendHBToMaster);
	  }
	else
	  {
	    m_registered_once = true;
	    NEXT_STATE (ctx, RecvRequestType);
	  }
	break;

      case state::SendReplyToClient:
	er_log_conn (__FILE__, __LINE__, "master::connector->sent_reply_to_client: remove fd = %d\n", ctx->m_conn->fd);
	if (!m_events.remove_descriptor (ctx->m_conn->fd))
	  {
	    er_log_conn (__FILE__, __LINE__, "master::connector->sent_reply_to_client: m_events->remove_descriptor failed: %s",
			 strerror (errno));
	    return false;
	  }
	this->sent_reply_to_client (ctx);
	/* return here to avoid segfault */
	return true;

      case state::SendHBToMaster:
	/* in HA mode, registered once the heartbeat registration has been sent.
	 * (master may not send any request to a server on a slave node for a long time.) */
	m_registered_once = true;
	NEXT_STATE (ctx, RecvRequestType);
	break;

      default:
	/* impossible ! */
	assert_release (false);
	break;
      }

    /* update */
    if (!ctx->has_data_to_send () && !this->update_epoll_events (ctx))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->handle_master_transmission: update_epoll_events failed: %s",
		     strerror (errno));
	return false;
      }
    return true;
  }

  inline bool connector::dispose_master_connection () noexcept
  {
    if ((m_master_state == master_state::WAIT_RESPONSE || m_master_state == master_state::ESTABLISHED)
	&& m_context.m_conn)
      {
	/* remove the fd which is reset by peer.
	 * it may not be registered if a failure happened while switching to the unix domain socket.
	 * go on in that case: the connection is released below anyway, or it could never be re-established. */
	if (!m_events.remove_descriptor (m_context.m_conn->fd))
	  {
	    er_log_conn (__FILE__, __LINE__,
			 "master::connector->dispose_master_connection: m_events->remove_descriptor failed: %s",
			 strerror (errno));
	  }
      }

    if (m_master_state != master_state::CLOSED && m_context.m_conn)
      {
	css_prepare_shutdown_conn (m_context.m_conn);
	css_free_conn (m_context.m_conn);
	m_context.m_conn = nullptr;
      }

    this->close_unixsocket ();

    m_context.reset ();
    m_master_state = master_state::CLOSED;

    return true;
  }

  inline bool connector::try_to_reestablish_with_master ()
  {
    fprintf (stderr, "try to re-establish the connection with master...\n");

    /* whatever the result, do not try again before the interval passes */
    m_next_reestablish = std::chrono::steady_clock::now () + REESTABLISH_INTERVAL;

    if (!this->dispose_master_connection ())
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->try_to_reestablish_with_master: dispose_master_connection failed");
	return false;
      }

    er_log_conn (__FILE__, __LINE__,
		 "master::connector->try_to_reestablish_with_master: reestablish the connection with master");

    if (!this->connect (m_master_port))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->try_to_reestablish_with_master: connect failed");
	return false;
      }

    if (!this->prepare_handshake (m_server_name))
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->try_to_reestablish_with_master: prepare_handshake failed");
	/* ensure state goes back to CLOSED and new conn is freed */
	(void) this->dispose_master_connection ();
	return false;
      }

    return true;
  }

  inline int connector::get_wait_timeout () const noexcept
  {
    std::chrono::steady_clock::time_point now, due;
    std::chrono::milliseconds::rep remain;

    switch (m_master_state)
      {
      case master_state::CLOSED:
	/* wake up when the next attempt to re-establish is due */
	due = m_next_reestablish;
	break;

      case master_state::WAIT_RESPONSE:
	/* wake up when the handshake times out */
	due = m_handshake_deadline;
	break;

      default:
	return EVENT_WAIT_TIMEOUT_MSEC;
      }

    now = std::chrono::steady_clock::now ();
    if (now >= due)
      {
	return 0;
      }

    /* round up so as not to wake up just before it is due */
    remain = std::chrono::ceil<std::chrono::milliseconds> (due - now).count ();
    if (remain > EVENT_WAIT_TIMEOUT_MSEC)
      {
	return EVENT_WAIT_TIMEOUT_MSEC;
      }

    return static_cast<int> (remain);
  }

  inline bool connector::disconnect (context *ctx) noexcept
  {
    /* compare the context itself. m_context.m_conn is null while the master connection is closed. */
    if (ctx == &m_context)
      {
	if (!m_registered_once)
	  {
	    /* failed to register to master while starting (e.g. the unix domain socket cannot be bound,
	     * or the same server name exists). the cause usually remains, so do not retry. fail the startup. */
	    er_log_conn (__FILE__, __LINE__, "master::connector->disconnect: registration failed at startup");
	    if (er_errid () == NO_ERROR)
	      {
		/* the failure did not report its cause (e.g. master closed the connection during the handshake) */
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HB_PROCESS_EVENT, 2,
			"The connection with master server was closed or failed before this server was registered", "");
	      }
	    m_start_failed = true;
	    m_stop = true;
	    (void) this->dispose_master_connection ();
	    return true;
	  }

	if (!HA_DISABLED ())
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HB_PROCESS_EVENT, 2,
		    "Disconnected with the cub_master and will shut itself down", "");
	    m_stop = true;
	    return true;
	  }

	/* WAIT RESPONSE or ESTABLISHED.
	 * close the connection only. execute () re-establishes it at the interval of REESTABLISH_INTERVAL. */
	(void) this->dispose_master_connection ();

	return true;
      }

    return this->dispose_connection (ctx);
  }

  inline bool connector::execute () noexcept
  {
    std::array<epoll_event, 512> events;
    context *ctx;
    int nfds, i;

    while (!m_stop)
      {
	nfds = m_events.wait (events.data (), events.size (), this->get_wait_timeout ());
	if (nfds < 0)
	  {
	    if (errno == EINTR)
	      {
		continue;
	      }
	    er_log_conn (__FILE__, __LINE__, "master::connector->execute: m_events->wait failed: %s", strerror (errno));
	    assert_release (false);
	    continue;
	  }

	if (__builtin_expect (m_master_state == master_state::CLOSED, 0)
	    && std::chrono::steady_clock::now () >= m_next_reestablish)
	  {
	    try
	      {
		/* re-establish the connection with master if it died */
		this->try_to_reestablish_with_master ();
	      }
	    catch (const std::bad_alloc &)
	      {
		this->log_bad_alloc ("reestablish");
		(void) this->dispose_master_connection ();
	      }
	  }

	for (i = 0; i < nfds; i++)
	  {
	    assert (events[i].data.ptr);

	    ctx = reinterpret_cast<context *> (events[i].data.ptr);
	    try
	      {
		if (ctx == &m_context && m_master_state == master_state::WAIT_RESPONSE
		    && ctx->m_state == state::RecvInHandshake && (events[i].events & EPOLLIN))
		  {
		    /* master is sending the response, which is read below.
		     * the deadline is for a master that sends nothing */
		    m_handshake_deadline = std::chrono::steady_clock::now () + HANDSHAKE_TIMEOUT;
		  }
		/* handle hangup/error first to avoid writes on dead sockets */
		if (events[i].events & (EPOLLHUP | EPOLLRDHUP | EPOLLERR) && ctx->m_conn->fd != m_eventfd)
		  {
		    er_log_conn (__FILE__, __LINE__, "master::connector->execute: master connection closed: %s", strerror (errno));
		    if (ctx == &m_context && (events[i].events & EPOLLIN) && ctx->m_state == state::RecvInHandshake)
		      {
			/* master may send the reason (e.g. the same server name exists) and close at once.
			 * read it so that the reason is reported. */
			(void) this->handle_master_reception (ctx);
		      }
		    if (!this->disconnect (ctx))
		      {
			return false;
		      }
		    continue;
		  }
		if (events[i].events & EPOLLIN)
		  {
		    if (ctx->m_conn->fd == m_eventfd)
		      {
			/* finalize */
			return !m_start_failed;
		      }
		    if (ctx->has_data_to_send ())
		      {
			/* don't read while there is pending data to send */
		      }
		    else if (!this->handle_master_reception (ctx))
		      {
			er_log_conn (__FILE__, __LINE__, "master::connector->execute: handle_master_reception failed: %d\n", 0);
			if (!this->disconnect (ctx))
			  {
			    return false;
			  }
			continue;
		      }
		  }
		if (events[i].events & EPOLLOUT)
		  {
		    if (!this->handle_master_transmission (ctx))
		      {
			er_log_conn (__FILE__, __LINE__, "master::connector->execute: handle_master_transmission failed");
			if (!this->disconnect (ctx))
			  {
			    return false;
			  }
			continue;
		      }
		  }
	      }
	    catch (const std::bad_alloc &)
	      {
		this->log_bad_alloc ("event");
		if (ctx != &m_context && ctx->m_conn != nullptr && ctx->m_conn->fd != m_eventfd)
		  {
		    (void) this->disconnect (ctx);
		  }
		else if (ctx == &m_context)
		  {
		    if (!m_registered_once || m_master_state == master_state::WAIT_RESPONSE)
		      {
			(void) this->disconnect (&m_context);
		      }
		    else
		      {
			ctx->m_recvbuf.reset ();
			ctx->m_sendbuf.clear ();
			NEXT_STATE (ctx, RecvRequestType);
		      }
		  }
	      }
	  }

	/* checked after the events so that a response which has already arrived (e.g. after this process was
	 * suspended for a while) is handled rather than discarded */
	if (__builtin_expect (m_master_state == master_state::WAIT_RESPONSE, 0)
	    && std::chrono::steady_clock::now () >= m_handshake_deadline)
	  {
	    try
	      {
		/* master accepted the connection but sends nothing to complete the handshake */
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HB_PROCESS_EVENT, 2,
			"Master server accepted the connection but did not answer the registration in time", "");
		if (!this->disconnect (&m_context))
		  {
		    return false;
		  }
	      }
	    catch (const std::bad_alloc &)
	      {
		this->log_bad_alloc ("handshake_deadline");
		(void) this->disconnect (&m_context);
	      }
	  }
      }

    if (m_start_failed)
      {
	er_log_conn (__FILE__, __LINE__, "master::connector->execute: failed to start");
	return false;
      }

    return true;
  }
}
