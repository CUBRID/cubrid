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
 * master_connector.hpp
 */

#ifndef _CONNECTION_MASTER_CONNECTOR_HPP_
#define _CONNECTION_MASTER_CONNECTOR_HPP_

#include "connection_globals.h"
#include "connection_context.hpp"
#include "connection_pool.hpp"
#include "packet_buffer.hpp"
#include "buffer.hpp"
#include "epoll.hpp"
#include "span.hpp"
#include "memory_private_allocator.hpp"
#include "memory_segment.h"
#include "porting.h"

#include <sys/socket.h>
#include <sys/epoll.h>
#include <fcntl.h>
#include <chrono>
#include <string>

namespace cubconn::master
{
  class connector
  {
    private:
      enum class master_state
      {
	CONNECTED,
	WAIT_RESPONSE,
	ESTABLISHED,
	CLOSED
      };

    public:
      connector ();
      ~connector ();

      void stop () noexcept;

      bool attach (cubthread::entry &entry) noexcept;
      bool attach (connection::pool &pool) noexcept;
      bool run (int port, cubmem::string &server_name) noexcept;

    private:
      bool m_stop;

      int m_eventfd;

      /* dummy context registered to epoll for m_eventfd.
       * it is owned by this connector and its m_conn does NOT point to a real connection entry.
       * see the constructor.
       */
      context *m_eventfd_context;

      cubsocket::epoll m_events;

      cubthread::entry *m_entry;
      context m_context;

      /* to open unix domain socket */
      cubmem::string m_unixpath { shmem_heap_id_unlimited (SHMEM_ID_CONN_TABLE) };
      SOCKET m_unixsocket;

      /* to reestablish the connection with master */
      master_state m_master_state;
      cubmem::string m_server_name { shmem_heap_id_unlimited (SHMEM_ID_CONN_TABLE) };
      int m_master_port;

      /* true once this server has been registered to master. a failure before that is a startup failure */
      bool m_registered_once;
      /* registration failed while starting. run () returns false */
      bool m_start_failed;
      /* the earliest time to try to re-establish the connection with master */
      std::chrono::steady_clock::time_point m_next_reestablish;
      /* the handshake fails if master sends nothing until this time */
      std::chrono::steady_clock::time_point m_handshake_deadline;
      std::chrono::steady_clock::time_point m_last_bad_alloc_log {};

      /* dispatch */
      connection::pool *m_connection_pool;

      void log_bad_alloc (const char *where) noexcept;

      /* socket */
      inline bool make_nonblocking (int fd) noexcept;
      inline bool opt_socket (int fd) noexcept;

      /* connection */
      inline bool dispose_connection (context *ctx);

      /* epoll */
      inline bool update_epoll_events (context *ctx);

      /* unix domain socket */
      inline void close_unixsocket () noexcept;
      inline bool wait_for_master_on_unixsocket (context *ctx) noexcept;

      /* context */
      inline context *make_context ();

      /* --------------------------------------------------------------------------- */
      /* connect								     */
      /* --------------------------------------------------------------------------- */
      inline int connect_to_master (int port) noexcept;
      inline bool connect (int port) noexcept;

      /* --------------------------------------------------------------------------- */
      /* packet prepare								     */
      /* --------------------------------------------------------------------------- */
      /* communication with master */
      inline void set_registrant (css_server_proc_register *proc, cubmem::string &server_name) noexcept;
      inline bool prepare_handshake (cubmem::string &server_name);
      inline bool prepare_switch_to_unix_socket (context *ctx);

      /* communication with client */
      inline bool prepare_reply (context *ctx, int reason);
      inline bool prepare_reply_refuse_connection (context *ctx, int reason);

      /* HB (communication with master) */
      inline bool prepare_heartbeat_send_request (context *ctx, CSS_SERVER_REQUEST command);
      inline bool prepare_heartbeat_send_request_with_data (context *ctx, CSS_SERVER_REQUEST command, std::byte *data,
	  std::size_t size);

      inline bool prepare_heartbeat_register (context *ctx);

      inline bool prepare_heartbeat_ha_mode (context *ctx);
      inline bool prepare_heartbeat_log_eof (context *ctx);

      /* --------------------------------------------------------------------------- */
      /* reception								     */
      /* --------------------------------------------------------------------------- */
      /* handshake */
      inline result handshake_from_master (context *ctx);

      /* request */
      inline result request_new_client (context *ctx);

      /* request handler */
      inline result handle_request (context *ctx);

      /* HA */
      inline result change_ha_mode (context *ctx);

      inline bool handle_master_reception (context *ctx);

      /* --------------------------------------------------------------------------- */
      /* transmission								     */
      /* --------------------------------------------------------------------------- */
      inline bool switch_to_unix_socket (context *ctx);

      inline void sent_reply_to_client (context *ctx);

      inline bool handle_master_transmission (context *ctx);

      /* --------------------------------------------------------------------------- */
      /* re-establish								     */
      /* --------------------------------------------------------------------------- */
      inline bool dispose_master_connection () noexcept;
      inline bool try_to_reestablish_with_master ();
      inline int get_wait_timeout () const noexcept;

      /* --------------------------------------------------------------------------- */
      /* main handler								     */
      /* --------------------------------------------------------------------------- */
      inline bool disconnect (context *ctx) noexcept;
      inline bool execute () noexcept;
  };
}

#endif
