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

// U4 (#670): libcubridcs and the legacy CS request protocol are gone.
// 1. No binary or shared library in the install is, links, or names libcubridcs, and none has a
//    missing shared-library dependency.
// 2. A client speaking the legacy CS request protocol (DATA_REQUEST -> NET_SERVER_PING_WITH_HANDSHAKE)
//    is refused immediately with ER_NET_DIFFERENT_RELEASE (-547) without hanging.

#include "fold_test_env.hpp"
#include "fold_test_raw.hpp"

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  bool is_elf (const fs::path &p)
  {
    std::ifstream in (p, std::ios::binary);
    char magic[4] = {};
    in.read (magic, 4);
    return in.gcount () == 4 && magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F';
  }

  std::string pack_or_string (const std::string &s)
  {
    // CUBRID or_pack_string: 1-byte length (< 255) + bytes + NUL, padded to 4-byte boundary.
    std::string out;
    out.push_back ((char) (s.size () + 1));
    out += s;
    out.push_back ('\0');
    while (out.size () % 4 != 0)
      {
	out.push_back ('\0');
      }
    return out;
  }

  // Matches css_net_send_general: 4-byte length + 4-byte tail padding count + bytes + 8-byte alignment tail.
  std::string padded_packet (const std::string &bytes)
  {
    const int pad = (int) ((8 - (bytes.size () % 8)) & 7);
    return raw_client::be32 (4 + (int) bytes.size () + pad) + raw_client::be32 (pad) + bytes
	   + std::string ((size_t) pad, '\0');
  }
}

TEST (FoldNoLegacyCs, NoBinaryLinksOrNamesLibcubridcs)
{
  const fs::path install = R ().install;
  for (const char *sub :
       {"bin", "lib"
       })
    {
      const fs::path dir = install / sub;
      ASSERT_TRUE (fs::is_directory (dir)) << dir;
      for (const auto &entry : fs::directory_iterator (dir))
	{
	  const fs::path p = entry.path ();
	  const std::string name = p.filename ().string ();
	  EXPECT_EQ (name.find ("libcubridcs"), std::string::npos) << p;
	  if (!entry.is_regular_file () || entry.is_symlink () || !is_elf (p))
	    {
	      continue;
	    }
	  const auto rd = R ().run ({"readelf", "-d", p.string ()});
	  EXPECT_EQ (rd.status, 0) << p << ": " << rd.output;
	  EXPECT_EQ (rd.output.find ("cubridcs"), std::string::npos) << "DT_NEEDED cubridcs in " << p;

	  const auto ld = R ().run ({"ldd", p.string ()});
	  EXPECT_EQ (ld.output.find ("not found"), std::string::npos) << "missing dep in " << p << ":\n" << ld.output;

	  const std::string bytes = read_file (p);
	  EXPECT_EQ (bytes.find ("libcubridcs"), std::string::npos) << "string libcubridcs in " << p;
	}
    }
}

// A legacy CS client opens a DATA_REQUEST (2) channel through cub_master and sends
// NET_SERVER_PING_WITH_HANDSHAKE (999): the server replies immediately with ER_NET_DIFFERENT_RELEASE
// (-547) and closes the connection; the server itself stays alive.
TEST (FoldNoLegacyCs, LegacyRequestProtocolIsRefused)
{
  const pid_t server_before = R ().server_pid ();
  const int fd = socket (AF_INET, SOCK_STREAM, 0);
  ASSERT_GE (fd, 0);
  struct sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons ((uint16_t) R ().port);
  addr.sin_addr.s_addr = inet_addr ("127.0.0.1");
  struct timeval tv = {10, 0};
  setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof (tv));
  ASSERT_EQ (connect (fd, (struct sockaddr *) &addr, sizeof (addr)), 0) << strerror (errno);

  const auto send_all = [fd] (const std::string &bytes)
  {
    return send (fd, bytes.data (), bytes.size (), MSG_NOSIGNAL) == (ssize_t) bytes.size ();
  };

  // Master handshake: magic + DATA_REQUEST (2) + db\0 + client_type (BOOT_CLIENT_CSQL = 3).
  const std::string asked = R ().db + std::string (1, '\0') + raw_client::be32 (3);
  ASSERT_TRUE (send_all (raw_client::packet (std::string ("\x00\x00\x00\x01\x20\x08\x11\x22", 8)
			 + std::string (24, '\0'))
			 + raw_client::packet (raw_client::net_header (1, 2, 1, (int) asked.size ()))
			 + raw_client::packet (raw_client::net_header (2, 0, 1, (int) asked.size ()))
			 + raw_client::packet (asked)));

  // Server replies via css_send_data: 36-byte DATA_TYPE header packet + 8-byte status packet (SERVER_CONNECTED = 0).
  bool timed_out = false;
  const std::string master_hdr = raw_client::take (fd, 44, timed_out);
  ASSERT_FALSE (timed_out) << "master handshake timed out";
  ASSERT_EQ (master_hdr.size (), 44u);

  // Send NET_SERVER_PING_WITH_HANDSHAKE (999) with a legacy release string (padded wire framing).
  const std::string payload = pack_or_string ("11.4.7.0000");
  const auto t0 = std::chrono::steady_clock::now ();
  ASSERT_TRUE (send_all (padded_packet (raw_client::net_header (1, 999, 2, (int) payload.size ()))
			 + padded_packet (raw_client::net_header (2, 0, 2, (int) payload.size ()))
			 + padded_packet (payload)));

  // Server replies immediately with the error packet and release string (no hang), and ends the connection.
  char buf[4096];
  const ssize_t n = recv (fd, buf, sizeof (buf), 0);
  ssize_t more = n;
  while (more > 0)
    {
      more = recv (fd, buf, sizeof (buf), 0);
    }
  EXPECT_EQ (more, 0) << "server must close the refused connection (errno=" << errno << ")";
  const double elapsed = std::chrono::duration<double> (std::chrono::steady_clock::now () - t0).count ();
  close (fd);

  EXPECT_GT (n, 0) << "server must send error+reply immediately (errno=" << errno << ")";
  EXPECT_LT (elapsed, 5.0);
  EXPECT_EQ (R ().server_pid (), server_before);

  // Server error log records ERROR CODE = -547 (ER_NET_DIFFERENT_RELEASE).
  bool saw_547 = false;
  const fs::path log_dir = R ().dir / "log" / "server";
  for (int tries = 0; tries < 20 && !saw_547; tries++)
    {
      for (const auto &entry : fs::directory_iterator (log_dir))
	{
	  if (entry.path ().extension () == ".err"
	      && read_file (entry.path ()).find ("ERROR CODE = -547") != std::string::npos)
	    {
	      saw_547 = true;
	      break;
	    }
	}
      if (!saw_547)
	{
	  usleep (100 * 1000);
	}
    }
  EXPECT_TRUE (saw_547) << "expected ERROR CODE = -547 in server error log";
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fu4leg", root::SESSION_PARAMETERS));
}
