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

// A thin command tool is taken only from the server's OS user. The DIRECT_CONNECT frame of an admin
// utility (DBA, no password, the trust-the-OS-user flag) goes to the server's local socket from this
// user, from another user (refused by the mode of the socket file, 0700), and from another user that
// the mode does not stop (refused by the server itself: HANDOFF_REJECT, NOT_AUTHORIZED).
// The other user is a subordinate uid of this one inside a user namespace (newuidmap): no privilege.

#include "fold_test_wire.hpp"

#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <pwd.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>

#if !defined (O_PATH)
#define O_PATH 010000000	// the build's C library headers are older than the kernel
#endif

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  enum class sender { SERVER_USER, OTHER_USER, OTHER_USER_PAST_FILE_MODES };

  std::string field (const std::string &text, size_t size)
  {
    std::string bytes (size, '\0');
    memcpy (&bytes[0], text.data (), text.size ());
    return bytes;
  }

  bool read_all (int fd, void *to, size_t size)
  {
    return recv (fd, to, size, MSG_WAITALL) == (ssize_t) size;
  }

  // The frame sent to the socket `name` of the directory `dirfd`; what came back, in words.
  std::string ask (int dirfd, const std::string &name, const std::string &db)
  {
    std::string header (10, '\0');
    memcpy (&header[0], "CUBRK", 5);
    header[5] = 3;
    header[6] = (char) (0x40 | 13);
    header[7] = (char) (0x80 | 0x40);
    header[8] = 2;	// trust the OS user
    const std::string body = wire::le32 (7) + header + field (db, 32) + field ("DBA", 32) + field ("", 32)
			     + field ("thin_util:lockdb", 512) + std::string (20, '\0');	// client type 7: admin utility
    const std::string frame = wire::local_frame (wire::OP_DIRECT_CONNECT, body);
    struct sockaddr_un address;
    memset (&address, 0, sizeof (address));
    address.sun_family = AF_UNIX;
    snprintf (address.sun_path, sizeof (address.sun_path), "/proc/self/fd/%d/%s", dirfd, name.c_str ());
    const int fd = socket (AF_UNIX, SOCK_STREAM, 0);
    struct timeval limit = {10, 0};
    setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
    if (connect (fd, (struct sockaddr *) &address, sizeof (address)) != 0)
      {
	return std::string ("connect refused: ") + strerror (errno);
      }
    if (send (fd, frame.data (), frame.size (), MSG_NOSIGNAL) != (ssize_t) frame.size ())
      {
	return "send failed";
      }
    uint32_t first = 0, op_length[2] = {0, 0};
    bool framed = false;
    if (!read_all (fd, &first, 4))
      {
	return "no answer";
      }
    if (first == wire::PROTO_MAGIC)
      {
	framed = read_all (fd, op_length, 8);
	if (framed && op_length[0] == wire::OP_DIRECT_ACCEPT && op_length[1] == 0)	// the connect reply follows
	  {
	    framed = false;
	    if (read_all (fd, &first, 4) && first == wire::PROTO_MAGIC)
	      {
		framed = read_all (fd, op_length, 8);
	      }
	  }
      }
    if (!framed)
      {
	return "connect reply";
      }
    int32_t reason = -1;
    if (op_length[1] >= 4)	// a HANDOFF_REJECT: the reason, then the seat generation
      {
	read_all (fd, &reason, 4);
      }
    return "frame op " + std::to_string (op_length[0]) + " reason " + std::to_string (reason);
  }

  int first_subordinate (const char *file)
  {
    const struct passwd *me = getpwuid (getuid ());
    for (const auto &line : lines (read_file (file)))
      {
	const size_t a = line.find (':'), b = line.find (':', a + 1);
	if (me != nullptr && a != std::string::npos && b != std::string::npos && line.substr (0, a) == me->pw_name)
	  {
	    return atoi (line.substr (a + 1, b - a - 1).c_str ());
	  }
      }
    return -1;
  }

  bool run_map (const char *tool, pid_t pid, int id, int subordinate)
  {
    const pid_t helper = fork ();
    if (helper == 0)
      {
	execlp (tool, tool, std::to_string (pid).c_str (), "0", std::to_string (id).c_str (), "1", "1",
		std::to_string (subordinate).c_str (), "1", (char *) nullptr);
	_exit (127);
      }
    int status = 0;
    waitpid (helper, &status, 0);
    return WIFEXITED (status) && WEXITSTATUS (status) == 0;
  }

  // A child process sends the frame as `who` and tells what came back.
  std::string answer_to (sender who)
  {
    const fs::path directory = R ().dir / "tmp";
    chmod (directory.c_str (), 0755);	// another user may search it: a refusal is the socket file's or the server's
    int said[2], unshared[2], mapped[2];
    if (pipe (said) != 0 || pipe (unshared) != 0 || pipe (mapped) != 0)
      {
	return "pipe failed";
      }
    fflush (nullptr);
    const pid_t child = fork ();
    if (child == 0)
      {
	std::string text;
	char byte = 0;
	const int dirfd = open (directory.c_str (), O_PATH | O_DIRECTORY);
	if (who != sender::SERVER_USER)
	  {
	    if (unshare (CLONE_NEWUSER) != 0 || write (unshared[1], "1", 1) != 1 || read (mapped[0], &byte, 1) != 1 || byte != '1')
	      {
		text = "no user namespace";
	      }
	    else
	      {
		if (who == sender::OTHER_USER_PAST_FILE_MODES)
		  {
		    prctl (PR_SET_KEEPCAPS, 1);
		  }
		if (setgroups (0, nullptr) != 0 || setresgid (1, 1, 1) != 0 || setresuid (1, 1, 1) != 0)
		  {
		    text = std::string ("cannot become the other user: ") + strerror (errno);
		  }
		prctl (PR_SET_DUMPABLE, 1);	// /proc/self belongs to this user again
		if (who == sender::OTHER_USER_PAST_FILE_MODES)
		  {
		    struct __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
		    struct __user_cap_data_struct data[2];
		    memset (data, 0, sizeof (data));
		    data[0].permitted = data[0].effective = 1u << CAP_DAC_OVERRIDE;
		    if (syscall (SYS_capset, &header, data) != 0)
		      {
			text = std::string ("capset: ") + strerror (errno);
		      }
		  }
	      }
	  }
	if (text.empty ())
	  {
	    text = ask (dirfd, "CUBRID_adopt_" + R ().db, R ().db);
	  }
	(void) !write (said[1], text.data (), text.size ());
	_exit (0);
      }
    close (said[1]);
    if (who != sender::SERVER_USER)
      {
	char byte = 0;
	const bool ok = read (unshared[0], &byte, 1) == 1
			&& run_map ("newuidmap", child, (int) getuid (), first_subordinate ("/etc/subuid"))
			&& run_map ("newgidmap", child, (int) getgid (), first_subordinate ("/etc/subgid"));
	(void) !write (mapped[1], ok ? "1" : "0", 1);
      }
    std::string text;
    char buffer[512];
    for (ssize_t n; (n = read (said[0], buffer, sizeof (buffer))) > 0;)
      {
	text.append (buffer, (size_t) n);
      }
    waitpid (child, nullptr, 0);
    for (int fd :
	 {
		 said[0], unshared[0], unshared[1], mapped[0], mapped[1]
	 })
      {
	close (fd);
      }
    return text;
  }
}

TEST (FoldToolUser, ServerUserIsTaken)
{
  EXPECT_EQ (answer_to (sender::SERVER_USER), "connect reply");
}

TEST (FoldToolUser, OtherUserIsStoppedBySocketFileMode)
{
  EXPECT_EQ (answer_to (sender::OTHER_USER), "connect refused: Permission denied");
}

TEST (FoldToolUser, OtherUserPastFileModesIsRefusedByServer)
{
  EXPECT_EQ (answer_to (sender::OTHER_USER_PAST_FILE_MODES),
	     "frame op " + std::to_string (wire::OP_HANDOFF_REJECT) + " reason " + std::to_string (wire::REJECT_NOT_AUTHORIZED));
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("ftusr"));
}
