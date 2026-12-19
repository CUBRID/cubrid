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
 * test_ha_local_group_paths.cpp - non-HA hb_local_group_* state machine driven along HaLocalGroup paths
 */

#include "model_path.hpp"

#include "client_support.h"
#include "connection_cl.h"
#include "error_manager.h"
#include "heartbeat.h"
#include "master_heartbeat.h"

#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <deque>
#include <string>
#include <utility>

extern void bridge_hb_local_group_reset (void);
extern int bridge_hb_local_group_insert (const char *args, CSS_CONN_ENTRY *conn);
extern int bridge_hb_local_group_state (const char *args);

namespace
{
  std::string g_path_file;

  const char *GROUP_ARGS = "cub_admin copylogdb -L /nonexistent/local_paths/g1 -m sync localdb@localhost";

  std::string
  state_name (int s)
  {
    switch (s)
      {
      case -1:
	return "none";
      case HB_PSTATE_STARTED:
	return "started";
      case HB_PSTATE_REGISTERED:
	return "registered";
      case HB_PSTATE_DEREGISTERED:
	return "deregistered";
      default:
	return "other";
      }
  }

  bool
  send_all (int fd, const void *buf, std::size_t n)
  {
    const char *p = (const char *) buf;
    while (n > 0)
      {
	ssize_t r = send (fd, p, n, MSG_NOSIGNAL);
	if (r <= 0)
	  {
	    return false;
	  }
	p += r;
	n -= (std::size_t) r;
      }
    return true;
  }

  bool
  run_path (const model_path::path &p, std::string &why)
  {
    int sv[2] = { -1, -1 };
    if (socketpair (AF_UNIX, SOCK_STREAM, 0, sv) != 0)
      {
	why = "socketpair failed";
	return false;
      }

    CSS_CONN_ENTRY conn {};
    conn.fd = sv[0];
    conn.status = CONN_OPEN;

    bridge_hb_local_group_reset ();

    bool grp_running = false;
    std::deque<std::string> to_srv;
    std::deque<std::string> notices;

    auto cleanup = [&] ()
    {
      bridge_hb_local_group_reset ();
      close (sv[0]);
      close (sv[1]);
    };

    for (std::size_t i = 1; i < p.steps.size (); i++)
      {
	const model_path::step &st = p.steps[i];
	const std::string &act = st.action;
	if (act == "LocalStart")
	  {
	    if (bridge_hb_local_group_insert (GROUP_ARGS, &conn) != NO_ERROR)
	      {
		why = "bridge_hb_local_group_insert failed";
		cleanup ();
		return false;
	      }
	    to_srv.push_back ("START");
	  }
	else if (act == "LocalStop")
	  {
	    hb_local_group_stop (GROUP_ARGS);
	    /* drain SERVER_STOP_HA_GROUP frame sent by hb_local_group_stop */
	    char buf[sizeof (int) + HB_MAX_SZ_PROC_ARGS];
	    struct pollfd pfd = { sv[1], POLLIN, 0 };
	    if (poll (&pfd, 1, 200) <= 0 || recv (sv[1], buf, sizeof (buf), MSG_WAITALL) != (ssize_t) sizeof (buf))
	      {
		why = "expected SERVER_STOP_HA_GROUP on socket";
		cleanup ();
		return false;
	      }
	    int req = 0;
	    std::memcpy (&req, buf, sizeof (req));
	    if (ntohl (req) != SERVER_STOP_HA_GROUP)
	      {
		why = "unexpected request on socket";
		cleanup ();
		return false;
	      }
	    to_srv.push_back ("STOP");
	  }
	else if (act == "SrvRecvStart")
	  {
	    if (!to_srv.empty ())
	      {
		to_srv.pop_front ();
	      }
	    if (!grp_running)
	      {
		grp_running = true;
		notices.push_back ("STARTED");
	      }
	    else
	      {
		notices.push_back ("ENDED");
	      }
	  }
	else if (act == "SrvRecvStop")
	  {
	    if (!to_srv.empty ())
	      {
		to_srv.pop_front ();
	      }
	    if (grp_running)
	      {
		grp_running = false;
		notices.push_back ("ENDED");
	      }
	  }
	else if (act == "SrvGroupExit")
	  {
	    grp_running = false;
	    notices.push_back ("ENDED");
	  }
	else if (act == "MasterRecvNotice")
	  {
	    std::string kind = notices.front ();
	    notices.pop_front ();
	    HBP_GROUP_NOTICE notice;
	    std::memset (&notice, 0, sizeof (notice));
	    notice.started = htonl (kind == "STARTED" ? HB_GROUP_STARTED : HB_GROUP_ENDED);
	    std::strncpy (notice.args, GROUP_ARGS, sizeof (notice.args) - 1);
	    if (!send_all (sv[1], &notice, sizeof (notice)))
	      {
		why = "send notice failed";
		cleanup ();
		return false;
	      }
	    hb_local_group_notice (&conn);
	  }
	else if (act == "ServerCrash")
	  {
	    grp_running = false;
	    to_srv.clear ();
	    notices.clear ();
	  }
	else if (act == "MasterServerGone")
	  {
	    hb_local_group_server_gone (&conn);
	  }

	std::string got = state_name (bridge_hb_local_group_state (GROUP_ARGS));
	std::string want = st.state.at ("entry");
	if (got != want)
	  {
	    why = "step " + std::to_string (st.n) + " " + act + " entry got=" + got + " want=" + want;
	    cleanup ();
	    return false;
	  }
	bool want_reg = (want != "none");
	if (hb_local_group_is_registered (GROUP_ARGS) != want_reg)
	  {
	    why = "step " + std::to_string (st.n) + " " + act + " is_registered mismatch";
	    cleanup ();
	    return false;
	  }
      }

    cleanup ();
    return true;
  }
}

TEST (HaLocalGroupPaths, Follow)
{
  ASSERT_FALSE (g_path_file.empty ());
  model_path::path p = model_path::load (g_path_file);
  std::string why;
  bool followed = run_path (p, why);
  if (p.is_witness ())
    {
      EXPECT_TRUE (followed) << why;
    }
  else
    {
      EXPECT_FALSE (followed) << "mutant/reject path unexpectedly followed: " << p.cfg;
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc >= 2)
    {
      g_path_file = argv[1];
    }
  return RUN_ALL_TESTS ();
}
