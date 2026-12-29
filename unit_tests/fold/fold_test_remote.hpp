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

// A tool of another host without another host: a network namespace of its own, made without privilege (a user
// namespace with slirp4netns). This host is HOST_FROM_NAMESPACE there, and the files are this host's.

#ifndef _FOLD_TEST_REMOTE_HPP_
#define _FOLD_TEST_REMOTE_HPP_

#include "fold_test_env.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sched.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#if !defined (SYS_setns)
#define SYS_setns 308	// x86_64; the build's C library headers are older than the kernel
#endif

namespace fold_test
{
  namespace remote
  {
    const char *const HOST_FROM_NAMESPACE = "10.0.2.2";

    static pid_t namespace_holder = -1, namespace_network = -1;

    inline void end_namespace ()
    {
      for (pid_t pid :
	   {
		   namespace_network, namespace_holder
	   })
	{
	  if (pid > 0)
	    {
	      kill (pid, SIGKILL);
	      waitpid (pid, nullptr, 0);
	    }
	}
    }

    // The process that holds the namespace, made at the first use.
    inline pid_t the_namespace ()
    {
      if (namespace_holder > 0)
	{
	  return namespace_holder;
	}
      fflush (nullptr);
      namespace_holder = fork ();
      if (namespace_holder == 0)
	{
	  execlp ("unshare", "unshare", "-r", "-n", "sleep", "600", (char *) nullptr);
	  _exit (127);
	}
      atexit (end_namespace);
      for (int i = 0; i < 200 && read_file ("/proc/" + std::to_string (namespace_holder) + "/comm") != "sleep\n"; i++)
	{
	  usleep (20 * 1000);
	}
      int ready[2];
      if (pipe (ready) != 0)
	{
	  ADD_FAILURE () << "pipe failed";
	  return namespace_holder;
	}
      namespace_network = fork ();
      if (namespace_network == 0)
	{
	  close (ready[0]);
	  const std::string fd = "--ready-fd=" + std::to_string (ready[1]), holder = std::to_string (namespace_holder);
	  if (freopen ("/dev/null", "w", stdout) == nullptr || freopen ("/dev/null", "w", stderr) == nullptr)
	    {
	      _exit (126);
	    }
	  execlp ("slirp4netns", "slirp4netns", "--configure", "--mtu=65520", fd.c_str (), holder.c_str (), "tap0",
		  (char *) nullptr);
	  _exit (127);
	}
      close (ready[1]);
      char byte = 0;
      struct pollfd p = {ready[0], POLLIN, 0};
      EXPECT_TRUE (poll (&p, 1, 10000) > 0 && read (ready[0], &byte, 1) == 1) << "slirp4netns did not come up";
      close (ready[0]);
      return namespace_holder;
    }

    // A command line as it runs inside the namespace, with no capability (the program is uid 0 of the user
    // namespace, and a file it may not read stays one).
    inline std::vector<std::string> inside (const std::vector<std::string> &args)
    {
      std::vector<std::string> all = {"nsenter", "-U", "-n", "--preserve-credentials", "-t", std::to_string (the_namespace ()),
				      "setpriv", "--bounding-set=-all"
				     };
      all.insert (all.end (), args.begin (), args.end ());
      return all;
    }

    // Two hosts: two network namespaces of one user namespace, joined by a veth pair. What runs in the near one
    // (a test root's server and its own tools) is NEAR_ADDRESS, and a program in the far one reaches it from
    // FAR_ADDRESS: the server sees a peer address that is not its host's, as from another machine. (Through the
    // slirp4netns namespace above, a server of this host sees 127.0.0.1.)
    const char *const NEAR_ADDRESS = "10.82.0.1";
    const char *const FAR_ADDRESS = "10.82.0.2";
    static pid_t near_holder = -1, far_holder = -1;

    inline void end_two_hosts ()
    {
      for (pid_t pid :
	   {
		   far_holder, near_holder
	   })
	{
	  if (pid > 0)
	    {
	      kill (pid, SIGKILL);
	      waitpid (pid, nullptr, 0);
	    }
	}
    }

    inline pid_t holder_of (const std::vector<std::string> &command)
    {
      std::vector<std::string> args = command;
      std::vector<char *> argv;
      for (auto &arg : args)
	{
	  argv.push_back (&arg[0]);
	}
      argv.push_back (nullptr);
      fflush (nullptr);
      const pid_t pid = fork ();
      if (pid == 0)
	{
	  execvp (argv[0], argv.data ());
	  _exit (127);
	}
      for (int i = 0; i < 200 && read_file ("/proc/" + std::to_string (pid) + "/comm") != "sleep\n"; i++)
	{
	  usleep (20 * 1000);
	}
      return pid;
    }

    inline std::vector<std::string> near_prefix ()
    {
      return {"nsenter", "-U", "-n", "--preserve-credentials", "-t", std::to_string (near_holder)};
    }

    inline std::vector<std::string> far_prefix ()
    {
      return {"nsenter", "-U", "-n", "--preserve-credentials", "-t", std::to_string (far_holder), "setpriv", "--bounding-set=-all"};
    }

    // Makes the two namespaces; false when a step failed.
    inline bool two_hosts ()
    {
      near_holder = holder_of ({"unshare", "-r", "-n", "sleep", "600"});
      atexit (end_two_hosts);
      far_holder = holder_of ({"nsenter", "-U", "--preserve-credentials", "-t", std::to_string (near_holder), "unshare", "-n", "sleep", "600"});
      const auto in_near = [] (const std::string &ip_command)
      {
	const std::string line = "nsenter -U -n --preserve-credentials -t " + std::to_string (
					 near_holder) + " /usr/sbin/ip " + ip_command
				 + " > /dev/null 2>&1";
	return system (line.c_str ()) == 0;
      };
      const auto in_far = [] (const std::string &ip_command)
      {
	const std::string line = "nsenter -U -n --preserve-credentials -t " + std::to_string (
					 far_holder) + " /usr/sbin/ip " + ip_command
				 + " > /dev/null 2>&1";
	return system (line.c_str ()) == 0;
      };
      // the host's name resolves to an address of the host: the near namespace has it too (a server registers with
      // its cub_master by that name)
      char name[256] = "";
      gethostname (name, sizeof (name) - 1);
      const struct hostent *host = gethostbyname (name);
      if (host != nullptr && host->h_addrtype == AF_INET && host->h_addr_list[0] != nullptr)
	{
	  in_near (std::string ("addr add ") + inet_ntoa (* (struct in_addr *) host->h_addr_list[0]) + "/32 dev lo");
	}
      return in_near ("link add fnear type veth peer name ffar")
	     && in_near ("link set ffar netns /proc/" + std::to_string (far_holder) + "/ns/net")
	     && in_near (std::string ("addr add ") + NEAR_ADDRESS + "/24 dev fnear") && in_near ("link set fnear up")
	     && in_near ("link set lo up") && in_far (std::string ("addr add ") + FAR_ADDRESS + "/24 dev ffar")
	     && in_far ("link set ffar up") && in_far ("link set lo up");
    }

    // The calling process (a child with one thread) moves into the user and network namespace of `holder`.
    inline bool enter_namespace_of (pid_t holder)
    {
      const std::string of = "/proc/" + std::to_string (holder) + "/ns/";
      const int user = open ((of + "user").c_str (), O_RDONLY), net = open ((of + "net").c_str (), O_RDONLY);
      return user >= 0 && net >= 0 && syscall (SYS_setns, user, CLONE_NEWUSER) == 0
	     && syscall (SYS_setns, net, CLONE_NEWNET) == 0;
    }

    // The calling process (a child with one thread) moves into the namespace.
    inline bool enter_namespace ()
    {
      const std::string of = "/proc/" + std::to_string (the_namespace ()) + "/ns/";
      const int user = open ((of + "user").c_str (), O_RDONLY), net = open ((of + "net").c_str (), O_RDONLY);
      return user >= 0 && net >= 0 && syscall (SYS_setns, user, CLONE_NEWUSER) == 0
	     && syscall (SYS_setns, net, CLONE_NEWNET) == 0;
    }
  }
}

#endif // _FOLD_TEST_REMOTE_HPP_
