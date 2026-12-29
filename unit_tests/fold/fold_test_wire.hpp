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
 * fold_test_wire.hpp - a hand-made client of the server's local socket and of a broker port
 *
 * The frames a csql, a command tool and a broker send are built here byte by byte, so a test can
 * send what no real client sends (another client type, a session id that is not its own).
 */

#ifndef _FOLD_TEST_WIRE_HPP_
#define _FOLD_TEST_WIRE_HPP_

#include "fold_test_env.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cstdint>
#include <netinet/in.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <thread>

namespace fold_test
{
  namespace wire
  {
    const uint32_t PROTO_MAGIC = 0x41444F50;
    const uint32_t OP_CANCEL = 3;
    const uint32_t OP_HANDOFF_REJECT = 11;
    const uint32_t OP_DIRECT_CONNECT = 19;
    const uint32_t OP_CANCEL_REPLY = 20;
    const uint32_t OP_DIRECT_ACCEPT = 22;
    const uint32_t REJECT_NOT_AUTHORIZED = 7;
    const int CLIENT_TYPE_OTHER = 1;
    const int CLIENT_TYPE_CSQL = 2;
    const unsigned char CAS_FC_CSQL_REQUEST = 55;
    const int CAS_CSQL_SUB_SESSION_CMD = 2;
    const int CAS_CSQL_FLAG_SYSADM = 1 << 10;
    const unsigned char BROKER_SUPPORT_SESSION_CANCEL = 0x10;

    inline std::string le32 (uint32_t v)
    {
      return std::string ((const char *) &v, 4);	// the local frames are in host order (little endian)
    }

    inline std::string be32 (uint32_t v)
    {
      v = htonl (v);
      return std::string ((const char *) &v, 4);
    }

    inline std::string be16 (uint16_t v)
    {
      v = htons (v);
      return std::string ((const char *) &v, 2);
    }

    inline uint32_t get_le32 (const std::string &bytes, size_t at)
    {
      uint32_t v;
      memcpy (&v, bytes.data () + at, 4);
      return v;
    }

    inline uint32_t get_be32 (const std::string &bytes, size_t at)
    {
      return ntohl (get_le32 (bytes, at));
    }

    // A connected socket; every wait is bounded, and a failure throws (the test catches it as a failure).
    class connection
    {
      public:
	connection () = default;
	connection (const connection &) = delete;
	connection (connection &&other) : m_fd (other.m_fd)
	{
	  other.m_fd = -1;
	}

	connection &operator= (connection &&other)
	{
	  close ();
	  m_fd = other.m_fd;
	  other.m_fd = -1;
	  return *this;
	}

	~connection ()
	{
	  close ();
	}

	void close ()
	{
	  if (m_fd >= 0)
	    {
	      ::close (m_fd);
	      m_fd = -1;
	    }
	}

	static connection to_unix (const std::string &path, int seconds = 10)
	{
	  connection c;
	  c.m_fd = socket (AF_UNIX, SOCK_STREAM, 0);
	  struct sockaddr_un address = {};
	  address.sun_family = AF_UNIX;
	  strncpy (address.sun_path, path.c_str (), sizeof (address.sun_path) - 1);
	  c.set_timeout (seconds);
	  if (connect (c.m_fd, (struct sockaddr *) &address, sizeof (address)) != 0)
	    {
	      throw std::runtime_error ("connect " + path + ": " + strerror (errno));
	    }
	  return c;
	}

	static connection to_port (int port, int seconds = 10, const char *host = "127.0.0.1")
	{
	  connection c;
	  c.m_fd = socket (AF_INET, SOCK_STREAM, 0);
	  struct sockaddr_in address = {};
	  address.sin_family = AF_INET;
	  address.sin_port = htons ((uint16_t) port);
	  address.sin_addr.s_addr = inet_addr (host);
	  c.set_timeout (seconds);
	  if (connect (c.m_fd, (struct sockaddr *) &address, sizeof (address)) != 0)
	    {
	      throw std::runtime_error (std::string ("connect ") + host + ":" + std::to_string (port) + ": " + strerror (errno));
	    }
	  return c;
	}

	int local_port () const
	{
	  struct sockaddr_in address = {};
	  socklen_t length = sizeof (address);
	  getsockname (m_fd, (struct sockaddr *) &address, &length);
	  return ntohs (address.sin_port);
	}

	void send (const std::string &bytes)
	{
	  size_t done = 0;
	  while (done < bytes.size ())
	    {
	      const ssize_t n = ::send (m_fd, bytes.data () + done, bytes.size () - done, MSG_NOSIGNAL);
	      if (n <= 0)
		{
		  throw std::runtime_error (std::string ("send: ") + strerror (errno));
		}
	      done += (size_t) n;
	    }
	}

	std::string read (size_t size)
	{
	  std::string bytes (size, '\0');
	  size_t done = 0;
	  while (done < size)
	    {
	      const ssize_t n = recv (m_fd, &bytes[done], size - done, 0);
	      if (n <= 0)
		{
		  throw std::runtime_error (n == 0 ? std::string ("end of stream after ") + std::to_string (done)
					    + " of " + std::to_string (size) + " bytes"
					    : std::string ("recv: ") + strerror (errno));
		}
	      done += (size_t) n;
	    }
	  return bytes;
	}

      private:
	int m_fd = -1;

	void set_timeout (int seconds)
	{
	  struct timeval limit = {seconds, 0};
	  setsockopt (m_fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
	  setsockopt (m_fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof (limit));
	}
    };

    // A port that only counts who dialed it and closes at once: the alternate host of a driver.
    class dial_counter
    {
      public:
	explicit dial_counter (int port)
	{
	  m_fd = socket (AF_INET, SOCK_STREAM, 0);
	  int on = 1;
	  setsockopt (m_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof (on));
	  struct sockaddr_in address = {};
	  address.sin_family = AF_INET;
	  address.sin_port = htons ((uint16_t) port);
	  address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	  if (bind (m_fd, (struct sockaddr *) &address, sizeof (address)) != 0 || listen (m_fd, 16) != 0)
	    {
	      ADD_FAILURE () << "listen on " << port << ": " << strerror (errno);
	    }
	  m_thread = std::thread ([this]
	  {
	    for (;;)
	      {
		const int c = accept (m_fd, nullptr, nullptr);
		if (c < 0)
		  {
		    return;
		  }
		m_dials++;
		::close (c);
	      }
	  });
	}

	~dial_counter ()
	{
	  shutdown (m_fd, SHUT_RDWR);
	  ::close (m_fd);
	  m_thread.join ();
	}

	// The dials since the last call.
	int take ()
	{
	  return m_dials.exchange (0);
	}

      private:
	int m_fd = -1;
	std::atomic<int> m_dials {0};
	std::thread m_thread;
    };

    // The 10 bytes a driver opens with: "CUBRK", the client type (CCI), the protocol version and its flags.
    inline std::string driver_header ()
    {
      return std::string ("CUBRK") + std::string ("\x01\x4d\x03\x00\x00", 5);
    }

    // The 628 bytes that follow: database, user, password, url.
    inline std::string db_info (const std::string &db, const std::string &user = "dba", const std::string &password = "")
    {
      std::string bytes (628, '\0');
      bytes.replace (0, db.size (), db);
      bytes.replace (32, user.size (), user);
      bytes.replace (64, password.size (), password);
      bytes.replace (96, 9, "thin_csql");
      return bytes;
    }

    inline std::string local_frame (uint32_t op, const std::string &body)
    {
      return le32 (PROTO_MAGIC) + le32 (op) + le32 ((uint32_t) body.size ()) + body;
    }

    struct session
    {
      connection socket;
      uint32_t token = 0;	// the cancel token of the connect reply
      uint32_t id = 0;		// the session id of the connect reply
    };

    inline std::string local_socket_path (const root &r)
    {
      return (r.dir / "tmp" / ("CUBRID_adopt_" + r.db)).string ();
    }

    inline void read_connect_reply (session &s)
    {
      const std::string head = s.socket.read (8);	// length, then the 4 bytes of the session's state
      if (get_be32 (head, 0) != 36)
	{
	  throw std::runtime_error ("connect reply of " + std::to_string (get_be32 (head, 0)) + " bytes");
	}
      const std::string reply = s.socket.read (36);
      s.token = get_be32 (reply, 0);
      s.id = get_be32 (reply, 24);
    }

    // What a thin csql does: a DIRECT_CONNECT frame on the server's local socket.
    inline session direct_connect (const root &r, int client_type)
    {
      session s;
      s.socket = connection::to_unix (local_socket_path (r));
      s.socket.send (local_frame (OP_DIRECT_CONNECT, le32 ((uint32_t) client_type) + driver_header () + db_info (r.db)));
      const std::string accept = s.socket.read (12);
      if (get_le32 (accept, 0) != PROTO_MAGIC || get_le32 (accept, 4) != OP_DIRECT_ACCEPT || get_le32 (accept, 8) != 0)
	{
	  throw std::runtime_error ("no DIRECT_ACCEPT: op " + std::to_string (get_le32 (accept, 4)));
	}
      read_connect_reply (s);
      return s;
    }

    // What a driver does: the header and the database information on a broker's port.
    inline session broker_connect (const root &r, int broker_port)
    {
      session s;
      s.socket = connection::to_port (broker_port);
      s.socket.send (driver_header ());
      const std::string ack = s.socket.read (4);
      if (get_be32 (ack, 0) != 0)
	{
	  throw std::runtime_error ("broker ack " + std::to_string ((int) get_be32 (ack, 0)));
	}
      s.socket.send (db_info (r.db));
      read_connect_reply (s);
      return s;
    }

    // A cancel on the server's local socket; the reply says whether a session took it.
    inline int local_cancel (const root &r, uint32_t token, uint32_t session_id)
    {
      connection c = connection::to_unix (local_socket_path (r), 5);
      c.send (local_frame (OP_CANCEL, le32 (token) + le32 (session_id) + std::string ("\0\0\x01\0", 4)));
      const std::string head = c.read (12);
      if (get_le32 (head, 0) != PROTO_MAGIC || get_le32 (head, 4) != OP_CANCEL_REPLY || get_le32 (head, 8) != 4)
	{
	  throw std::runtime_error ("no CANCEL_REPLY: op " + std::to_string (get_le32 (head, 4)));
	}
      return (int) get_le32 (c.read (4), 0);
    }

    // A driver's out-of-band cancel ("QC") on the broker's port, with the session id.
    inline int broker_cancel (int broker_port, uint32_t token, int client_port, uint32_t session_id)
    {
      connection c = connection::to_port (broker_port, 5);
      c.send ("QC" + be32 (token) + be16 ((uint16_t) client_port)
	      + std::string (1, (char) BROKER_SUPPORT_SESSION_CANCEL) + std::string (1, '\0') + be32 (session_id));
      return (int) get_be32 (c.read (4), 0);
    }

    struct command_reply
    {
      int first = 0;
      int status = -1;
      std::string data;
    };

    // A csql session command (";checkpoint", ";shell ...") as the request a thin csql sends.
    inline command_reply session_command (connection &c, int flags, const std::string &line)
    {
      const auto arg_int = [] (int v)
      {
	return be32 (4) + be32 ((uint32_t) v);
      };
      const auto arg_str = [] (const std::string &text)
      {
	return be32 ((uint32_t) text.size () + 1) + text + std::string (1, '\0');
      };
      const std::string body = std::string (1, (char) CAS_FC_CSQL_REQUEST) + arg_int (CAS_CSQL_SUB_SESSION_CMD)
			       + arg_int (flags) + arg_int (0) + arg_str ("") + arg_str (line);
      c.send (be32 ((uint32_t) body.size ()) + std::string ("\xff\xff\xff\xff", 4) + body);
      const std::string head = c.read (8);
      command_reply reply;
      reply.data = c.read (get_be32 (head, 0));
      reply.first = (int) get_be32 (reply.data, 0);
      reply.status = reply.data.size () >= 8 ? (int) get_be32 (reply.data, 4) : -1;
      return reply;
    }
  }
}

#endif // _FOLD_TEST_WIRE_HPP_
