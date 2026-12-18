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

// A hand-made client of the path a tool of another host takes to a server: cub_master's magic and the request
// for the server, then one first frame; from a network namespace of the test's choice.

#ifndef _FOLD_TEST_RAW_HPP_
#define _FOLD_TEST_RAW_HPP_

#include "fold_test_remote.hpp"
#include "fold_test_wire.hpp"

namespace fold_test
{
  namespace raw_client
  {
    struct raw_request
    {
      std::string mode;	// silent, hello, badcancel, nosidcancel, connect, utility
      int client_type = 7;
      std::string user = "dba";
      std::string password;
      int mark = 0;	// 2: "DBA on the word of my OS user"
      std::string utility = "lockdb";
      std::vector<int> ints;	// the utility's integers (zeros after them)
      std::string text;		// its first string
    };

    inline std::string be32 (int v)
    {
      return wire::be32 ((uint32_t) v);
    }

    inline std::string packet (const std::string &bytes)
    {
      return be32 ((int) bytes.size ()) + bytes;
    }

    inline std::string net_header (int type, int function, int request_id, int size)
    {
      const uint16_t f = htons ((uint16_t) function), zero = 0;
      return be32 (type) + be32 (0) + be32 (0) + be32 (-1) + be32 (request_id) + be32 (0) + std::string ((const char *) &f, 2)
	     + std::string ((const char *) &zero, 2) + be32 (size);
    }

    inline std::string field (const std::string &text, size_t size)
    {
      std::string bytes (size, '\0');
      memcpy (&bytes[0], text.data (), text.size ());
      return bytes;
    }

    // The text in a reply: its printable runs of four characters or more, joined.
    inline std::string printable (const std::string &bytes)
    {
      std::string all, run;
      for (size_t i = 0; i <= bytes.size (); i++)
	{
	  if (i < bytes.size () && bytes[i] >= ' ' && bytes[i] < 127)
	    {
	      run += bytes[i];
	      continue;
	    }
	  if (run.size () >= 4)
	    {
	      all += (all.empty () ? "" : " | ") + run;
	    }
	  run.clear ();
	}
      return all.substr (0, 200);
    }

    // Reads up to `size` bytes; what came before the end of the stream or the 20 seconds.
    inline std::string take (int fd, size_t size, bool &timed_out)
    {
      std::string bytes;
      while (bytes.size () < size)
	{
	  char buffer[4096];
	  const ssize_t n = recv (fd, buffer, std::min (sizeof (buffer), size - bytes.size ()), 0);
	  if (n < 0)
	    {
	      timed_out = true;
	      break;
	    }
	  if (n == 0)
	    {
	      break;
	    }
	  bytes.append (buffer, (size_t) n);
	}
      return bytes;
    }

    // A hand-made client of the path a tool of another host takes: cub_master's magic and the request for the
    // server, then one first frame. One line: what came back and how soon (fast < 2 s, limit 3..9 s, slow).
    // from: the local address the connection leaves from ("" for the default one).
    inline std::string converse (const std::string &db, int port, const std::string &to, const std::string &source,
				 const raw_request &r)
    {
      const int fd = socket (AF_INET, SOCK_STREAM, 0);
      struct sockaddr_in address = {};
      address.sin_family = AF_INET;
      address.sin_port = htons ((uint16_t) port);
      address.sin_addr.s_addr = inet_addr (to.c_str ());
      struct timeval limit = {20, 0};
      setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
      if (!source.empty ())
	{
	  struct sockaddr_in own = {};
	  own.sin_family = AF_INET;
	  own.sin_addr.s_addr = inet_addr (source.c_str ());
	  if (bind (fd, (struct sockaddr *) &own, sizeof (own)) != 0)
	    {
	      return std::string ("bind: ") + strerror (errno);
	    }
	}
      if (connect (fd, (struct sockaddr *) &address, sizeof (address)) != 0)
	{
	  return std::string ("connect: ") + strerror (errno);
	}
      const auto say = [fd] (const std::string &bytes)
      {
	return send (fd, bytes.data (), bytes.size (), MSG_NOSIGNAL) == (ssize_t) bytes.size ();
      };
      const std::string asked = db + std::string (1, '\0') + be32 (r.client_type);
      say (packet (std::string ("\x00\x00\x00\x01\x20\x08\x11\x22", 8) + std::string (24, '\0'))
	   + packet (net_header (1, 6, 1, (int) asked.size ())) + packet (net_header (2, 0, 1,
	       (int) asked.size ())) + packet (asked));
      if (r.mode == "hello")
	{
	  say (wire::local_frame (1, wire::le32 (3) + field ("probe", 32)));
	}
      else if (r.mode == "nosidcancel")
	{
	  say (wire::local_frame (wire::OP_CANCEL, wire::le32 (1) + wire::le32 (0) + std::string (4, '\0')));
	}
      else if (r.mode == "badcancel")
	{
	  say (wire::local_frame (wire::OP_CANCEL, wire::le32 (1) + wire::le32 (1) + std::string ("\0\0\x01\0", 4)));
	}
      else if (r.mode == "connect" || r.mode == "utility")
	{
	  std::string header (10, '\0');
	  memcpy (&header[0], "CUBRK", 5);
	  header[5] = 1;
	  header[6] = (char) (0x40 | 13);
	  header[7] = (char) (0x80 | 0x40);
	  header[8] = (char) r.mark;
	  say (wire::local_frame (wire::OP_DIRECT_CONNECT, std::string (1, (char) r.client_type) + std::string (3, '\0') + header
				  + field (db, 32) + field (r.user, 32) + field (r.password, 32)
				  + field (r.client_type == 7 ? "thin_util:probe" : "thin_csql", 512) + std::string (20, '\0')));
	}
      const auto from = std::chrono::steady_clock::now ();
      bool timed_out = false;
      std::string first = take (fd, 4, timed_out), frame;
      bool framed = false;
      if (first.size () == 4 && wire::get_le32 (first, 0) == wire::PROTO_MAGIC)
	{
	  frame = take (fd, 8, timed_out);
	  framed = true;
	  if (frame.size () == 8 && wire::get_le32 (frame, 0) == wire::OP_DIRECT_ACCEPT && wire::get_le32 (frame, 4) == 0)
	    {
	      first = take (fd, 4, timed_out);	// the server took the connection: its session answers next
	      framed = first.size () == 4 && wire::get_le32 (first, 0) == wire::PROTO_MAGIC;
	      frame = framed ? take (fd, 8, timed_out) : std::string ();
	    }
	}
      const double seconds = std::chrono::duration<double> (std::chrono::steady_clock::now () - from).count ();
      const std::string when = seconds < 2 ? "fast" : (seconds >= 3 && seconds <= 9) ? "limit" : "slow";
      if (timed_out && first.size () < 4)
	{
	  return "NOTHING for 20 s";
	}
      if (first.size () < 4)
	{
	  return "EOF " + when;
	}
      if (framed)
	{
	  const uint32_t length = frame.size () == 8 ? wire::get_le32 (frame, 4) : 0;
	  const std::string value = length >= 4 ? take (fd, 4, timed_out) : std::string ();	// a reject: its reason first
	  return "FRAME op " + std::to_string (frame.size () == 8 ? wire::get_le32 (frame, 0) : 0) + " value "
		 + (value.size () == 4 ? std::to_string ((int32_t) wire::get_le32 (value, 0)) : "None") + " " + when;
	}
      const int length = (int) wire::get_be32 (first, 0);
      const std::string rest = take (fd, 12, timed_out);	// cas_info, then an error frame's indicator and code
      if (length == 32 && rest.size () >= 4 && (int) wire::get_be32 (rest, 0) == 2)
	{
	  return "MASTER_REJECT " + when;
	}
      if (r.mode == "utility" && length == 36)
	{
	  // the session is up: a utility request, and what its reply says
	  take (fd, 28, timed_out);
	  const auto arg_int = [] (int v)
	  {
	    return be32 (4) + be32 (v);
	  };
	  const auto arg_str = [] (const std::string &text)
	  {
	    return be32 ((int) text.size () + 1) + text + std::string (1, '\0');
	  };
	  std::string request = std::string (1, (char) wire::CAS_FC_CSQL_REQUEST) + arg_int (7) + arg_str (r.utility);
	  for (int i = 0; i < 8; i++)
	    {
	      request += arg_int (i < (int) r.ints.size () ? r.ints[i] : 0);
	    }
	  request += arg_str (r.text) + arg_str ("") + arg_str ("");
	  say (be32 ((int) request.size ()) + std::string (4, '\0') + request);
	  const std::string size = take (fd, 4, timed_out);
	  const std::string reply = size.size () == 4 ? take (fd, 4 + wire::get_be32 (size, 0), timed_out) : std::string ();
	  return std::string ("UTILITY ") + (reply.find ("another host") != std::string::npos ? "refused: not from another host"
					     : reply.find ("Lock Table") != std::string::npos ? "ran"
					     : reply.find ("DBA") != std::string::npos ? "refused: DBA only"
					     : "other: " + std::to_string (reply.size ()) + " bytes " + printable (reply));
	}
      const int code = rest.size () == 12 && length != 36 ? (int) wire::get_be32 (rest, 8) : 0;
      return "REPLY " + (length == 36 ? std::string ("session") : "error " + std::to_string (code)) + " " + when;
    }

    inline raw_request request (const std::string &mode, int client_type = 7, const std::string &user = "dba",
				const std::string &password = "", int mark = 0, const std::string &utility = "lockdb",
				const std::vector<int> &ints = {}, const std::string &text = "")
    {
      raw_request r;
      r.mode = mode;
      r.client_type = client_type;
      r.user = user;
      r.password = password;
      r.mark = mark;
      r.utility = utility;
      r.ints = ints;
      r.text = text;
      return r;
    }

    // The conversation from a child process inside the network namespace of `holder`.
    inline std::string from_namespace (pid_t holder, const std::string &db, int port, const std::string &to,
				       const std::string &from,
				       const raw_request &request)
    {
      int said[2];
      if (pipe (said) != 0)
	{
	  return "pipe failed";
	}
      fflush (nullptr);
      const pid_t child = fork ();
      if (child == 0)
	{
	  close (said[0]);
	  alarm (40);
	  const std::string text = remote::enter_namespace_of (holder) ? converse (db, port, to, from, request)
				   : std::string ("cannot enter the namespace: ") + strerror (errno);
	  (void) !write (said[1], text.data (), text.size ());
	  _exit (0);
	}
      close (said[1]);
      std::string text;
      char buffer[1024];
      for (ssize_t n; (n = read (said[0], buffer, sizeof (buffer))) > 0;)
	{
	  text.append (buffer, (size_t) n);
	}
      close (said[0]);
      waitpid (child, nullptr, 0);
      return text;
    }
  }
}

#endif // _FOLD_TEST_RAW_HPP_
