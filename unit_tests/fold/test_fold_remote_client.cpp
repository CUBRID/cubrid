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

// A client of another host that is not the tool: it asks for an unloaddb or a loaddb that names paths
// of the SERVER's host, and plays the tool for the file operations the server sends back. The server
// opens nothing itself: a refused operation fails the request and leaves no file, and what the client
// answers is all the server reads. Compared with golden/remote_client/.

#include "fold_test_golden.hpp"
#include "fold_test_remote.hpp"
#include "fold_test_wire.hpp"

#include <netinet/in.h>

using namespace fold_test;

namespace
{
  const char *SUITE = "remote_client";
  const std::string LIE = "%class [r693x] ([a])\n1\n";	// what the client says the object file holds

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string P (const std::string &name)
  {
    return (R ().dir / "tmp" / name).string ();
  }

  int32_t int_at (const std::string &bytes, size_t at)
  {
    return at + 4 <= bytes.size () ? (int32_t) wire::get_be32 (bytes, at) : 0;
  }

  std::string be16 (int v)
  {
    const uint16_t n = htons ((uint16_t) v);
    return std::string ((const char *) &n, 2);
  }

  std::string net_header (int type, int function, int request_id, int size)
  {
    return wire::be32 ((uint32_t) type) + wire::be32 (0) + wire::be32 (0) + wire::be32 ((uint32_t) -1)
	   + wire::be32 ((uint32_t) request_id) + wire::be32 (0) + be16 (function) + be16 (0) + wire::be32 ((uint32_t) size);
  }

  std::string packet (const std::string &bytes)
  {
    return wire::be32 ((uint32_t) bytes.size ()) + bytes;
  }

  std::string field (const std::string &text, size_t size)
  {
    std::string bytes (size, '\0');
    memcpy (&bytes[0], text.data (), text.size ());
    return bytes;
  }

  std::string arg_int (int v)
  {
    return wire::be32 (4) + wire::be32 ((uint32_t) v);
  }

  std::string arg_str (const std::string &text)
  {
    return wire::be32 ((uint32_t) text.size () + 1) + text + std::string (1, '\0');
  }

  // The conversation, from inside the namespace; one line for each operation the server asked and one for the
  // request's end. refuse: every operation is answered EACCES; otherwise an open succeeds, a read returns LIE
  // and a write is swallowed.
  std::string converse (const std::string &utility, const std::vector<int> &numbers, const std::string &names,
			const std::string &last, bool refuse)
  {
    static const std::map<int, std::string> operations =
    {
      {1, "open"}, {2, "read"}, {3, "write"}, {4, "close"}, {5, "remove"}, {6, "access"}, {7, "create-check"}
    };
    const std::string db = R ().db;
    const int client_type = utility == "unloaddb" ? 7 : 21;
    std::string said;
    try
      {
	auto s = wire::connection::to_port (R ().port, 20, remote::HOST_FROM_NAMESPACE);
	const std::string asked = db + std::string (1, '\0') + wire::be32 ((uint32_t) client_type);
	const std::string magic = std::string ("\x00\x00\x00\x01\x20\x08\x11\x22", 8) + std::string (24, '\0');
	s.send (packet (magic) + packet (net_header (1, 6, 1, (int) asked.size ())) + packet (net_header (2, 0, 1,
		(int) asked.size ()))
		+ packet (asked));
	std::string header (10, '\0');
	memcpy (&header[0], "CUBRK", 5);
	header[5] = 1;
	header[6] = (char) (0x40 | 13);
	header[7] = (char) (0x80 | 0x40);
	const std::string body = std::string (1, (char) client_type) + std::string (3, '\0') + header + field (db,
				 32) + field ("dba", 32)
				 + field ("", 32) + field ("thin_util:" + utility, 512) + std::string (20, '\0');
	s.send (wire::local_frame (wire::OP_DIRECT_CONNECT, body));
	std::string first = s.read (4);
	if (wire::get_le32 (first, 0) == wire::PROTO_MAGIC)
	  {
	    const std::string op_length = s.read (8);
	    if (wire::get_le32 (op_length, 0) != wire::OP_DIRECT_ACCEPT || wire::get_le32 (op_length, 4) != 0)
	      {
		return "NO SESSION: frame op " + std::to_string (wire::get_le32 (op_length, 0)) + "\n";
	      }
	    first = s.read (4);	// the server took the connection: the session's connect reply follows
	  }
	if (int_at (first, 0) != 36)
	  {
	    return "NO SESSION: first frame of " + std::to_string (int_at (first, 0)) + " bytes\n";
	  }
	s.read (12 + 28);
	std::string request = std::string (1, (char) wire::CAS_FC_CSQL_REQUEST) + arg_int (7) + arg_str (utility);
	for (int v : numbers)
	  {
	    request += arg_int (v);
	  }
	request += arg_str (db) + arg_str (names) + arg_str (last);
	s.send (wire::be32 ((uint32_t) request.size ()) + std::string (4, '\0') + request);

	std::string text;
	int handles = 0;
	for (bool end = false; !end;)
	  {
	    const int size = int_at (s.read (4), 0);
	    const std::string reply = s.read (4 + (size_t) size).substr (4);
	    if (int_at (reply, 0) < 0)
	      {
		said += "REPLY error frame " + std::to_string (int_at (reply, 4)) + " " + std::string (reply.c_str () + 8) + "\n";
		return said;
	      }
	    const int status = int_at (reply, 4);
	    for (size_t at = 9; at < reply.size ();)
	      {
		const int tag = (unsigned char) reply[at++];
		if (tag == 0 || tag == 7)
		  {
		    end = tag == 0;
		    break;
		  }
		const size_t length = (size_t) int_at (reply, at);
		const std::string chunk = reply.substr (at + 4, length);
		at += 4 + length;
		if (tag == 1 || tag == 2 || tag == 4)
		  {
		    text += chunk;
		  }
		if (tag != 11)
		  {
		    continue;
		  }
		const int op = int_at (chunk, 0), handle = int_at (chunk, 4), count = int_at (chunk, 8);
		const uint64_t offset = ((uint64_t) (uint32_t) int_at (chunk, 16) << 32) | (uint32_t) int_at (chunk, 20);
		const std::string payload = chunk.substr (24);
		const bool has_path = op == 1 || op == 5 || op == 6 || op == 7;
		const std::string path = has_path ? payload.c_str () : "";
		const auto named = operations.find (op);
		said += "ASKED " + (named != operations.end () ? named->second : std::to_string (op)) + " "
			+ (has_path ? path
			   : "handle " + std::to_string (handle) + ", " + std::to_string (op == 2 ? (size_t) count : payload.size ()) + " bytes") +
			"\n";
		std::string data;
		int answer = 0;
		if (refuse)
		  {
		    answer = -EACCES;
		  }
		else if (op == 1 && path.size () > 4 && path.compare (path.size () - 4, 4, "_lob") == 0)
		  {
		    answer = -ENOENT;	// no LOB sidecar (CBRD-26929) beside the load file: the load goes on without one
		  }
		else if (op == 1)
		  {
		    answer = handles++;
		    data = wire::be32 (0) + wire::be32 ((uint32_t) LIE.size ());
		  }
		else if (op == 2)
		  {
		    data = offset < LIE.size () ? LIE.substr ((size_t) offset, (size_t) count) : "";
		    answer = (int) data.size ();
		  }
		else if (op == 3)
		  {
		    answer = (int) payload.size ();
		  }
		s.send (wire::be32 (4 + (uint32_t) data.size ()) + std::string (4, '\xff') + wire::be32 ((uint32_t) answer) + data);
	      }
	    if (end)
	      {
		std::string joined;
		for (const auto &line : lines (text))
		  {
		    if (line.find_first_not_of (" \t\r") != std::string::npos)
		      {
			joined += (joined.empty () ? "" : " | ") + line;
		      }
		  }
		said += "REPLY status " + std::to_string (status) + " " + joined.substr (0, 300) + "\n";
	      }
	  }
      }
    catch (const std::exception &e)
      {
	said += std::string ("STOPPED: ") + e.what () + "\n";
      }
    return said;
  }

  // The conversation in a child process inside the namespace.
  std::string from_another_host (const std::string &utility, const std::vector<int> &numbers, const std::string &names,
				 const std::string &last, bool refuse)
  {
    remote::the_namespace ();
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
	const std::string text = remote::enter_namespace () ? converse (utility, numbers, names, last, refuse)
				 : std::string ("cannot enter the namespace: ") + strerror (errno) + "\n";
	(void) !write (said[1], text.data (), text.size ());
	_exit (0);
      }
    close (said[1]);
    std::string text;
    char buffer[4096];
    for (ssize_t n; (n = read (said[0], buffer, sizeof (buffer))) > 0;)
      {
	text.append (buffer, (size_t) n);
      }
    close (said[0]);
    waitpid (child, nullptr, 0);
    return text;
  }

  std::string unload_asked (const std::string &directory, const std::string &prefix, bool refuse)
  {
    // an output path; text format, no threads
    return from_another_host ("unloaddb", {0x1000, 0, 100, 0, 0, -1, 0, 0}, "\n" + directory + "\n" + prefix +
			      "\ndba\nunloaddb\n\n",
			      "18\n/", refuse);
  }

  std::string load_asked (const std::string &object_file, bool refuse)
  {
    return from_another_host ("loaddb", {0, 5000, 10240, 0, 0, 0, 0, 0}, "\n\n\n" + object_file + "\n\n\n\ndba\n/\n", "",
			      refuse);
  }

  std::string first_lines (const std::string &text, size_t count)
  {
    std::string kept;
    const auto all = lines (text);
    for (size_t i = 0; i < all.size () && i < count; i++)
      {
	kept += all[i] + "\n";
      }
    return kept;
  }
}

TEST (FoldRemoteClient, UnloadIntoServerHostPathIsRefused)
{
  fs::create_directories (P ("x/srv"));
  golden::compare (SUITE, "x7", golden::normalize (R (), first_lines (unload_asked (P ("x/srv"), "rawul", true), 8)));
  EXPECT_TRUE (fs::is_empty (P ("x/srv")));	// the server made no file in the directory the request named
}

TEST (FoldRemoteClient, LoadOfServerHostFileIsRefused)
{
  fs::create_directories (P ("x/srv"));
  std::ofstream (P ("x/srv/secret")) << "secret-of-the-server\n";
  golden::compare (SUITE, "x8", golden::normalize (R (), first_lines (load_asked (P ("x/srv/secret"), true), 8)));
}

// The client answers the operations itself: the server loads what the client said, not its own file.
TEST (FoldRemoteClient, LoadReadsOnlyWhatClientAnswers)
{
  fs::create_directories (P ("x/srv"));
  std::ofstream (P ("x/srv/secret")) << "secret-of-the-server\n";
  ASSERT_EQ (R ().csql ({"-c", "CREATE TABLE r693x (a INT)"}, "").status, 0);
  golden::compare (SUITE, "x9", golden::normalize (R (), first_lines (load_asked (P ("x/srv/secret"), false), 12)));
  const auto count = R ().run ({"csql", "-u", "dba", "-l", "-c", "SELECT COUNT(*) FROM r693x", R ().db});
  EXPECT_NE (count.output.find ("count(*): 1"), std::string::npos) << count.output;
  sleep (2);
  golden::tool (R (), SUITE, "x9-after", {"cubrid", "tranlist", "-s", R ().db});
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("frcli"));
}
