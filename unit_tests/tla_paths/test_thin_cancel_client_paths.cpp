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
 * test_thin_cancel_client_paths.cpp - a thin csql's request and its SIGINT cancel, driven along the paths of
 *                                     ThinCancel from the tool's side
 *
 * The spec (tooling repository docs/tla/CBRD-27430-B5, ThinCancel.tla) and its refinement map (MAP.md) describe a
 * thin csql's request, its reply frames and the cancel a SIGINT sends on a second connection, against the server's
 * request bracket and handle_cancel (). This binary runs the tool's code of csql_wire.c, built as in csql, and is the
 * server itself (test_thin_cancel_paths runs the server's code):
 *   m, the tool's main thread: wire_roundtrip () of one request on a socket pair whose other end is the test's,
 *      at wire.req.sent (SendReq), wire.frame.more (RecvPartial), its return (RecvFinal);
 *   cx, the cancel thread: Sigint is csql_wire_cancel () as the SIGINT handler calls it, which wakes the thread
 *      (wire.cancel.woke); CancelWakeSend to wire.cancel.taken, CancelWakeDrop to wire.cancel.dropped, CancelSend
 *      to wire.cancel.sent (the CANCEL on a connection to the adoption socket, where the test listens), CancelEof
 *      to wire.cancel.done;
 *   the server: SrvStart reads the request, SrvPartial writes a CAS_CSQL_CHUNK_MORE frame, SrvFinishNormal and
 *      SrvFinishInterrupted the final frame or the interrupt's error, SrvHandleCancel answers the CANCEL and closes.
 * After every step the code's state is compared with the model's: where the tool is (cltState), the request awaiting
 * its reply (awaiting), the semaphore (sem), where the cancel thread is (cancelState) and the partial frames read.
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path of the tool's code must be left by the code before the end. The same test fails on a build
 *     with the defect planted.
 */

#include "model_path.hpp"

#define ADOPTION_PROTOCOL_ONLY
#include "adoption.hpp"
#include "cas_protocol.h"
#include "environment_variable.h"
#include "error_code.h"
#include "error_manager.h"
#include "message_catalog.h"

#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <string>
#include <vector>

// csql_wire.c, under CUBRID_UNIT_TEST_ENABLED
extern void bridge_wire_attach (int fd, unsigned int token, unsigned int session_id, const char *db);
extern int bridge_wire_roundtrip (const char *body, int size);
extern void bridge_wire_cancel_state (int *active_gen, int *sem_count, bool *inflight);
extern "C" void csql_wire_cancel (void);

namespace
{
  std::string g_path_file;
  constexpr const char *IDLE = model_path::scheduler::IDLE;
  constexpr unsigned int TOKEN = 7, SESSION_ID = 11;

  std::string database ()
  {
    return "tcc" + std::to_string (getpid ());
  }

  void on_step (const char *site)
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    if (strncmp (site, "wire.", 5) != 0)
      {
	return;
      }
    if (model_path::scheduler::current ().empty ())
      {
	if (strncmp (site, "wire.cancel.", 12) != 0)
	  {
	    return;
	  }
	s.bind ("cx");
      }
    s.park (site);
  }

  void put_be32 (std::string &out, int v)
  {
    const uint32_t n = htonl ((uint32_t) v);
    out.append ((const char *) &n, 4);
  }

  class thin_cancel_client_driver
  {
    public:
      explicit thin_cancel_client_driver (const model_path::path &p)
	: m_path (p)
	, m_m (new model_path::actor ("m"))
      {
	int pair[2];
	m_ok = socketpair (AF_UNIX, SOCK_STREAM, 0, pair) == 0;
	if (!m_ok)
	  {
	    return;
	  }
	m_server = pair[1];
	// the adoption socket the cancel connects to (wire_adoption_socket_path)
	const char *tmp = envvar_get ("TMP");
	const std::string path = std::string (tmp != nullptr && tmp[0] != '\0' ? tmp : "/tmp") + "/" + envvar_prefix ()
				 + "_adopt_" + database ();
	m_socket_path = path;
	struct sockaddr_un addr;
	memset (&addr, 0, sizeof (addr));
	addr.sun_family = AF_UNIX;
	strncpy (addr.sun_path, path.c_str (), sizeof (addr.sun_path) - 1);
	(void) unlink (path.c_str ());
	m_listen = socket (AF_UNIX, SOCK_STREAM, 0);
	m_ok = m_listen >= 0 && bind (m_listen, (struct sockaddr *) &addr, sizeof (addr)) == 0 && listen (m_listen, 8) == 0;
	bridge_wire_attach (pair[0], TOKEN, SESSION_ID, database ().c_str ());
      }

      ~thin_cancel_client_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	for (int &fd : m_cancel_fds)
	  {
	    close (fd);
	  }
	if (m_server >= 0)
	  {
	    close (m_server);	// a roundtrip still waiting reads the end of its connection
	  }
	m_m.reset ();
	if (m_listen >= 0)
	  {
	    close (m_listen);
	    (void) unlink (m_socket_path.c_str ());
	  }
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (!m_ok)
	  {
	    why = " the test's server could not be set up";
	    return 0;
	  }
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (getenv ("MODEL_PATH_TRACE") != NULL)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << std::endl;
	      }
	    if (!take (i, why) || !compare (m_path.steps[i].state, why))
	      {
		return i;
	      }
	  }
	return i;
      }

    private:
      static model_path::scheduler &sched ()
      {
	return model_path::scheduler::instance ();
      }

      const std::string &st (std::size_t i, const char *name) const
      {
	return m_path.steps[i].state.at (name);
      }

      bool server_write (const std::string &frame)
      {
	return write (m_server, frame.data (), frame.size ()) == (ssize_t) frame.size ();
      }

      // a reply frame of the csql request: [length][CAS info] [result][status][commit] chunks
      std::string frame (bool more)
      {
	std::string body;
	put_be32 (body, 0);
	put_be32 (body, 0);
	body.push_back (0);
	body.push_back (more ? CAS_CSQL_CHUNK_MORE : CAS_CSQL_CHUNK_END);
	std::string out;
	put_be32 (out, (int) body.size ());
	out.append ("\x01\xff\xff\xff", 4);
	return out + body;
      }

      std::string error_frame (int code)
      {
	std::string body;
	put_be32 (body, -1);
	put_be32 (body, code);
	body.append ("interrupted");
	std::string out;
	put_be32 (out, (int) body.size ());
	out.append ("\x01\xff\xff\xff", 4);
	return out + body;
      }

      // the request the tool wrote: its header and body
      bool server_read_request (std::string &why)
      {
	char head[8];
	struct pollfd pfd = { m_server, POLLIN, 0 };
	if (poll (&pfd, 1, 5000) <= 0 || recv (m_server, head, 8, MSG_WAITALL) != 8)
	  {
	    why = " the server got no request";
	    return false;
	  }
	uint32_t n;
	memcpy (&n, head, 4);
	std::string body (ntohl (n), '\0');
	if (!body.empty () && recv (m_server, &body[0], body.size (), MSG_WAITALL) != (ssize_t) body.size ())
	  {
	    why = " the request's body did not come";
	    return false;
	  }
	return true;
      }

      // the cancel thread's site, idle when it waits on the semaphore
      std::string cancel_site () const
      {
	return m_cx_site;
      }

      bool cancel_to (const char *until, const char *what, std::string &why, std::chrono::milliseconds wait =
			std::chrono::seconds (5))
      {
	m_cx_site = sched ().advance ("cx", wait);
	if (m_cx_site != until)
	  {
	    why = std::string (" the cancel thread went to ") + (m_cx_site.empty () ? "no site" : m_cx_site) + " to " + what
		  + ", not to " + until;
	    return false;
	  }
	return true;
      }

      bool take (std::size_t i, std::string &why)
      {
	const std::string &action = m_path.steps[i].action;

	if (action == "SendReq")
	  {
	    const std::string body = std::string (1, (char) CAS_FC_CSQL_REQUEST) + "select 1";
	    m_status = 0;
	    m_m_site = m_m->post ([this, body] { m_status = bridge_wire_roundtrip (body.data (), (int) body.size ()); });
	    m_partials = 0;
	    return m_m_site == "wire.req.sent" || (why = " the request went to " + (m_m_site.empty () ? std::string ("no site")
		   : m_m_site) + ", not to wire.req.sent", false);
	  }
	if (action.compare (0, 8, "SrvStart") == 0)
	  {
	    return server_read_request (why);
	  }
	if (action == "SrvPartial")
	  {
	    return server_write (frame (true)) || (why = " the partial frame could not be written", false);
	  }
	if (action == "RecvPartial")
	  {
	    m_m_site = sched ().advance ("m");
	    m_partials++;
	    return m_m_site == "wire.frame.more"
		   || (why = " the tool went to " + (m_m_site.empty () ? std::string ("no site") : m_m_site)
			     + " to read the partial frame, not to wire.frame.more", false);
	  }
	if (action.compare (0, 15, "SrvFinishNormal") == 0)
	  {
	    return server_write (frame (false)) || (why = " the reply could not be written", false);
	  }
	if (action == "SrvFinishInterrupted")
	  {
	    return server_write (error_frame (ER_INTERRUPTED)) || (why = " the reply could not be written", false);
	  }
	if (action == "RecvFinal")
	  {
	    m_m_site = sched ().advance ("m");
	    if (m_m_site != IDLE)
	      {
		why = " the tool went to " + (m_m_site.empty () ? std::string ("no site") : m_m_site)
		      + " to read the final frame, not to its return";
		return false;
	      }
	    return true;
	  }
	if (action == "Sigint")
	  {
	    // the SIGINT handler's call; the cancel thread wakes from the semaphore
	    csql_wire_cancel ();
	    m_cx_site = sched ().site_of ("cx");
	    return m_cx_site == "wire.cancel.woke" || (why = " the cancel thread did not wake", false);
	  }
	if (action == "CancelWakeSend")
	  {
	    return cancel_to ("wire.cancel.taken", "take the cancel", why);
	  }
	if (action == "CancelWakeDrop")
	  {
	    if (!cancel_to ("wire.cancel.dropped", "drop the cancel", why))
	      {
		return false;
	      }
	    m_cx_site = sched ().advance ("cx", std::chrono::milliseconds (100));	// back to the semaphore
	    return true;
	  }
	if (action == "CancelSend")
	  {
	    if (!cancel_to ("wire.cancel.sent", "send the cancel", why))
	      {
		return false;
	      }
	    int fd = accept (m_listen, NULL, NULL);
	    if (fd < 0)
	      {
		why = " the cancel's connection did not come";
		return false;
	      }
	    m_cancel_fds.push_back (fd);
	    if (st (i, "cancelState") == "idle")
	      {
		// a cancel that waits for no answer (the planted no_drain): the thread is done with it
		return cancel_to ("wire.cancel.done", "end the cancel without its answer", why, std::chrono::milliseconds (500));
	      }
	    return true;
	  }
	if (action.compare (0, 15, "SrvHandleCancel") == 0)
	  {
	    // a spoofed cancel is the server's alone; the tool's own is answered and its connection closed
	    const std::string &net = st (i, "cancelNet");
	    if (m_cancel_fds.empty () || m_path.steps[i - 1].state.at ("cancelNet").find ("'sid': 1") == std::string::npos
		|| net.find ("'sid': 1") != std::string::npos)
	      {
		return true;
	      }
	    char buf[sizeof (cubconn::adoption::msg_header) + sizeof (cubconn::adoption::session_ref_body)];
	    if (recv (m_cancel_fds.front (), buf, sizeof (buf), MSG_WAITALL) != (ssize_t) sizeof (buf))
	      {
		why = " the CANCEL did not come";
		return false;
	      }
	    cubconn::adoption::session_ref_body ref;
	    memcpy (&ref, buf + sizeof (cubconn::adoption::msg_header), sizeof (ref));
	    if (ref.token != TOKEN || ref.session_id != SESSION_ID || !ref.has_session_id)
	      {
		why = " the CANCEL does not name the session";
		return false;
	      }
	    cubconn::adoption::msg_header header;
	    cubconn::adoption::cancel_reply_body reply = { 1 };
	    header.magic = cubconn::adoption::PROTO_MAGIC;
	    header.op = (unsigned int) cubconn::adoption::msg_op::CANCEL_REPLY;
	    header.length = sizeof (reply);
	    (void) send (m_cancel_fds.front (), &header, sizeof (header), MSG_NOSIGNAL);
	    (void) send (m_cancel_fds.front (), &reply, sizeof (reply), MSG_NOSIGNAL);
	    close (m_cancel_fds.front ());
	    m_cancel_fds.erase (m_cancel_fds.begin ());
	    return true;
	  }
	if (action == "CancelEof")
	  {
	    if (!cancel_to ("wire.cancel.done", "end the cancel", why))
	      {
		return false;
	      }
	    m_cx_site = sched ().advance ("cx", std::chrono::milliseconds (100));	// back to the semaphore
	    return true;
	  }
	if (action == "SpoofCancel")
	  {
	    return true;	// another process's cancel: the server's alone
	  }
	why = " no driver step for action " + action;
	return false;
      }

      bool differ (const std::string &name, const std::string &code, const std::string &model, std::string &why)
      {
	if (code != model)
	  {
	    why = " " + name + " is " + code + " in the code, " + model + " in the model";
	    return true;
	  }
	return false;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	int active = 0, sem = 0;
	bool inflight = false;
	bridge_wire_cancel_state (&active, &sem, &inflight);
	const bool waiting = m_m_site != IDLE;
	const std::string clt = waiting ? "wait" : model.at ("cltState") == "done" ? "done" : "idle";
	// a thread that woke from the semaphore has taken its count and not yet looked at the request
	const int posted = sem + (m_cx_site == "wire.cancel.woke" ? 1 : 0);
	const std::string cancel = m_cx_site == "wire.cancel.taken" ? "sending" : m_cx_site == "wire.cancel.sent" ? "wait_eof"
				   : "idle";
	return !differ ("cltState", clt, model.at ("cltState"), why)
	       && !differ ("awaiting", active != 0 ? "TRUE" : "FALSE", model.at ("awaiting"), why)
	       && !differ ("sem", std::to_string (posted), model.at ("sem"), why)
	       && !differ ("cancelState", cancel, model.at ("cancelState"), why)
	       && !differ ("partialRecvd", std::to_string (m_partials), model.at ("partialRecvd"), why);
      }

      const model_path::path &m_path;
      std::unique_ptr<model_path::actor> m_m;
      bool m_ok = false;
      int m_server = -1;
      int m_listen = -1;
      std::string m_socket_path;
      std::vector<int> m_cancel_fds;
      std::string m_m_site = IDLE;
      std::string m_cx_site;
      int m_status = 0;
      int m_partials = 0;
  };
}

TEST (ThinCancelClientPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  signal (SIGPIPE, SIG_IGN);
  ASSERT_EQ (er_init (NULL, ER_NEVER_EXIT), NO_ERROR);
  ASSERT_EQ (msgcat_init (), NO_ERROR);
  model_path::scheduler::instance ().install ();
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed;
  {
    thin_cancel_client_driver d (p);
    followed = d.follow (why);
    if (followed < p.steps.size () && getenv ("MODEL_PATH_TRACE") != NULL)
      {
	std::cerr << p.cfg << ": left at step " << p.steps[followed].n << " (" << p.steps[followed].action << "):" << why
		  << std::endl;
      }
  }

  if (p.is_mutant () || p.expect.compare (0, 6, "reject") == 0)
    {
      EXPECT_LT (followed, p.steps.size ()) << p.cfg << ": the code followed the mutant path to the end";
      if (followed < p.steps.size ())
	{
	  std::cout << p.cfg << ": the code left the mutant path at step " << p.steps[followed].n << " ("
		    << p.steps[followed].action << "):" << why << std::endl;
	}
    }
  else
    {
      EXPECT_EQ (followed, p.steps.size ()) << p.cfg << ": diverged at step "
					    << (followed < p.steps.size () ? p.steps[followed].n : 0) << " ("
					    << (followed < p.steps.size () ? p.steps[followed].action : "") << "):" << why;
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc != 2)
    {
      std::cerr << "usage: test_thin_cancel_client_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // the adoption socket the test listens on, away from every server of the host
  const char *dbs = getenv ("CUBRID_DATABASES");
  static std::string base = dbs != nullptr ? dbs : ".";
  static std::string tmp = base + "/t";
  (void) mkdir (base.c_str (), 0700);
  (void) mkdir (tmp.c_str (), 0700);
  setenv ("CUBRID_TMP", tmp.c_str (), 1);
  return RUN_ALL_TESTS ();
}
