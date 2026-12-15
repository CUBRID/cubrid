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
 * test_dispatch_paths.cpp - one broker in front of two databases, driven along the paths of Dispatch
 *
 * The spec (tooling repository docs/tla/CBRD-27430-isolation, Dispatch.tla) and its refinement map (MAP.md) describe
 * how a stalled server holds up only its own database's connections: the receiver's dials before the ack, the
 * routing of a connection to its database's lane and the lane's bound, the lane's dial and HANDOFF, a server's reply
 * or its stall. This test runs the broker's code (broker_direct.cpp) in its process; each database's server is a stub
 * of the test on the database's adoption socket that answers a HELLO (with an ADMISSION refusing the broker's type
 * when the path's Refusing has it) or a HANDOFF only when the path's Reply says so, and stalls (closes the channel)
 * at the path's Timeout: the code then takes the branch of a request that failed, as after connection_timeout.
 *   r, the receiver: bridge_brd_admits () (no_server_admits), parked at isl.recv.dialing after it started a dial
 *      thread per listening server (Arrive), to its return (RecvGo); the dial threads are the code's own;
 *   rt, the dispatch thread: brd_route_job () of a job the test queued (RouteStep);
 *   lA, lB, the lanes: bridge_brd_lane_run_one () (TakeC), parked at isl.chan.wait after a request left (a dial's
 *      HELLO, a HANDOFF), at brd.disp.channel after the dial (Resume of a dial), and at their return (Resume).
 * Model database A is the stub isla, B islb; connection c the job of client port 42000 + its place in Conns. After every step
 * the code's state is compared with the model's: the live channels (ch), the connections each lane holds (the
 * model's q and work), the receiver's answer and the routing's refusals.
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path and a reject path must be left by the code before the end. The same test fails on a build with
 *     the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "adoption.hpp"
#include "environment_variable.h"
#include "error_manager.h"
#include "message_catalog.h"
#include "system_parameter.h"

#undef FREE
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wredundant-decls"
#include "cas_protocol.h"
#include "broker_config.h"
#include "broker_shm.h"
#include "broker_max_heap.h"
#include "broker_direct.h"
#pragma GCC diagnostic pop

#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

extern bool bridge_brd_queue_job (int job_id, const char *db_info);
extern bool bridge_brd_admits (void);
extern bool bridge_brd_lane_run_one (const char *db_name);
extern int bridge_brd_lane_held (const char *db_name);

namespace
{
  std::string g_path_file;
  constexpr const char *IDLE = model_path::scheduler::IDLE;
  constexpr int PORT_BASE = 42000;

  std::string db_of (const std::string &x)
  {
    return x == "A" ? "isla" : "islb";
  }

  // the broker: its shared memory (a heap copy) and job queue; the lanes' bound is the job queue's size
  T_SHM_APPL_SERVER *g_shm = nullptr;
  std::vector<T_MAX_HEAP_NODE> g_queue;
  pthread_mutex_t g_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t g_queue_cond = PTHREAD_COND_INITIALIZER;

  bool start_broker (int bound)
  {
    g_shm = (T_SHM_APPL_SERVER *) calloc (1, sizeof (T_SHM_APPL_SERVER));
    if (g_shm == nullptr)
      {
	return false;
      }
    g_shm->access_mode = READ_WRITE_ACCESS_MODE;
    g_shm->keep_connection = KEEP_CON_ON;
    g_shm->session_timeout = 300;
    g_shm->max_string_length = -1;
    g_shm->max_prepared_stmt_count = 2000;
    g_shm->trigger_action_flag = 1;
    g_shm->statement_pooling = 1;
    g_queue.assign (bound + 1, T_MAX_HEAP_NODE ());
    return brd_init ("isbrk", g_shm, 0, "", g_queue.data (), bound, &g_queue_mutex, &g_queue_cond) == 0;
  }

  bool send_frame (int fd, cubconn::adoption::msg_op op, const void *body, std::size_t length)
  {
    cubconn::adoption::msg_header header;
    header.magic = cubconn::adoption::PROTO_MAGIC;
    header.op = (unsigned int) op;
    header.length = (unsigned int) length;
    return send (fd, &header, sizeof (header), MSG_NOSIGNAL) == (ssize_t) sizeof (header)
	   && (length == 0 || send (fd, body, length, MSG_NOSIGNAL) == (ssize_t) length);
  }

  // a database's server as the broker sees it: its adoption socket and the requests it has not answered yet
  class stub
  {
    public:
      stub (const std::string &db, bool refusing)
	: m_refusing (refusing)
      {
	const char *tmp = envvar_get ("TMP");
	m_path = std::string (tmp != nullptr && tmp[0] != '\0' ? tmp : "/tmp") + "/" + envvar_prefix () + "_adopt_" + db;
      }

      ~stub ()
      {
	{
	  std::lock_guard<std::mutex> lock (m_mutex);
	  m_closing = true;
	  for (int fd : m_conns)
	    {
	      (void) shutdown (fd, SHUT_RDWR);
	    }
	}
	if (m_listen >= 0)
	  {
	    (void) shutdown (m_listen, SHUT_RDWR);
	    close (m_listen);
	  }
	for (std::thread &t : m_threads)
	  {
	    t.join ();
	  }
	(void) unlink (m_path.c_str ());
      }

      bool listen_on ()
      {
	struct sockaddr_un addr;
	memset (&addr, 0, sizeof (addr));
	addr.sun_family = AF_UNIX;
	if (m_path.size () >= sizeof (addr.sun_path))
	  {
	    return false;
	  }
	strcpy (addr.sun_path, m_path.c_str ());
	(void) unlink (m_path.c_str ());
	const int fd = socket (AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0 || bind (fd, (struct sockaddr *) &addr, sizeof (addr)) != 0 || listen (fd, 8) != 0)
	  {
	    return false;
	  }
	m_listen = fd;
	m_threads.emplace_back ([this, fd] { accept_loop (fd); });
	return true;
      }

      // Reply: the oldest request gets its answer (a HELLO its HELLO_ACK, a HANDOFF its ACK or REJECT)
      bool answer (bool ok)
      {
	std::unique_lock<std::mutex> lock (m_mutex);
	if (!m_cv.wait_for (lock, std::chrono::seconds (5), [this] { return !m_pending.empty (); }))
	  {
	    return false;
	  }
	request r = m_pending.front ();
	m_pending.pop_front ();
	if (r.op == cubconn::adoption::msg_op::HELLO)
	  {
	    cubconn::adoption::hello_ack_body ack;
	    memset (&ack, 0, sizeof (ack));
	    ack.proto_version = cubconn::adoption::PROTO_VERSION;
	    (void) send_frame (r.fd, cubconn::adoption::msg_op::HELLO_ACK, &ack, sizeof (ack));
	    if (m_refusing)
	      {
		cubconn::adoption::admission_body no = { 0xFFFFFFFFu };
		(void) send_frame (r.fd, cubconn::adoption::msg_op::ADMISSION, &no, sizeof (no));
	      }
	    return true;
	  }
	if (ok)
	  {
	    cubconn::adoption::resync_token_body ack;
	    memset (&ack, 0, sizeof (ack));
	    ack.token = r.token;
	    ack.client_ip = r.client_ip;
	    ack.client_port = r.client_port;
	    (void) send_frame (r.fd, cubconn::adoption::msg_op::HANDOFF_ACK, &ack, sizeof (ack));
	  }
	else
	  {
	    cubconn::adoption::reject_body no;
	    memset (&no, 0, sizeof (no));
	    (void) send_frame (r.fd, cubconn::adoption::msg_op::HANDOFF_REJECT, &no, sizeof (no));
	  }
	return true;
      }

      bool pending ()
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	return !m_pending.empty ();
      }

      // Timeout: the server does not answer the oldest request; its channel ends, as the broker ends it after the wait
      bool stall ()
      {
	std::unique_lock<std::mutex> lock (m_mutex);
	if (!m_cv.wait_for (lock, std::chrono::seconds (5), [this] { return !m_pending.empty (); }))
	  {
	    return false;
	  }
	const int fd = m_pending.front ().fd;
	m_pending.pop_front ();
	(void) shutdown (fd, SHUT_RDWR);
	return true;
      }

    private:
      struct request
      {
	cubconn::adoption::msg_op op;
	int fd;
	std::uint32_t token;
	std::uint32_t client_ip;
	std::uint16_t client_port;
      };

      void accept_loop (int listen_fd)
      {
	int fd;
	while ((fd = accept (listen_fd, NULL, NULL)) >= 0)
	  {
	    std::lock_guard<std::mutex> lock (m_mutex);
	    if (m_closing)
	      {
		close (fd);
		break;
	      }
	    m_conns.insert (fd);
	    m_threads.emplace_back ([this, fd] { serve (fd); });
	  }
      }

      void serve (int fd)
      {
	for (;;)
	  {
	    cubconn::adoption::msg_header h;
	    char control[CMSG_SPACE (sizeof (int))];
	    struct iovec iov = { &h, sizeof (h) };
	    struct msghdr msg;
	    memset (&msg, 0, sizeof (msg));
	    msg.msg_iov = &iov;
	    msg.msg_iovlen = 1;
	    msg.msg_control = control;
	    msg.msg_controllen = sizeof (control);
	    if (recvmsg (fd, &msg, MSG_WAITALL) != (ssize_t) sizeof (h))
	      {
		break;
	      }
	    for (struct cmsghdr *c = CMSG_FIRSTHDR (&msg); c != NULL; c = CMSG_NXTHDR (&msg, c))
	      {
		if (c->cmsg_type == SCM_RIGHTS)
		  {
		    int passed;
		    memcpy (&passed, CMSG_DATA (c), sizeof (passed));
		    close (passed);	// the driver's connection: nobody serves it here
		  }
	      }
	    std::vector<char> body (h.length);
	    if (h.length > 0 && recv (fd, body.data (), h.length, MSG_WAITALL) != (ssize_t) h.length)
	      {
		break;
	      }
	    std::lock_guard<std::mutex> lock (m_mutex);
	    switch ((cubconn::adoption::msg_op) h.op)
	      {
	      case cubconn::adoption::msg_op::HELLO:
		m_pending.push_back ({ cubconn::adoption::msg_op::HELLO, fd, 0, 0, 0 });
		m_cv.notify_all ();
		break;
	      case cubconn::adoption::msg_op::RESYNC:
	      {
		// the same model step as the HELLO_ACK (the dial's reply): no session of this broker
		cubconn::adoption::resync_reply_body head;
		memset (&head, 0, sizeof (head));
		(void) send_frame (fd, cubconn::adoption::msg_op::RESYNC_REPLY, &head, sizeof (head));
		break;
	      }
	      case cubconn::adoption::msg_op::HANDOFF:
	      {
		cubconn::adoption::handoff_body hb;
		memset (&hb, 0, sizeof (hb));
		memcpy (&hb, body.data (), std::min (body.size (), sizeof (hb)));
		m_pending.push_back ({ cubconn::adoption::msg_op::HANDOFF, fd, hb.token, hb.client_ip, hb.client_port });
		m_cv.notify_all ();
		break;
	      }
	      default:
		break;
	      }
	  }
	std::lock_guard<std::mutex> lock (m_mutex);
	m_conns.erase (fd);
	for (auto it = m_pending.begin (); it != m_pending.end ();)
	  {
	    it = it->fd == fd ? m_pending.erase (it) : it + 1;
	  }
	close (fd);
      }

      const bool m_refusing;
      std::string m_path;
      std::mutex m_mutex;
      std::condition_variable m_cv;
      std::vector<std::thread> m_threads;
      std::set<int> m_conns;
      std::deque<request> m_pending;
      int m_listen = -1;
      bool m_closing = false;
  };

  class dispatch_driver
  {
    public:
      explicit dispatch_driver (const model_path::path &p)
	: m_path (p)
      {
	const std::string refusing = p.constant ("Refusing");
	m_ok = true;
	for (const std::string x : { "A", "B" })
	  {
	    m_stub[x].reset (new stub (db_of (x), refusing.find ("\"" + x + "\"") != std::string::npos));
	    m_ok = m_ok && m_stub[x]->listen_on ();
	    m_lane[x].reset (new model_path::actor ("l" + x));
	  }
	m_recv.reset (new model_path::actor ("r"));
	m_router.reset (new model_path::actor ("rt"));
	// the connections and their databases, in the path's names
	for (const std::string &c : parts (strip (p.constant ("Conns")), ','))
	  {
	    m_conns.push_back (c);
	  }
	for (const std::string &c : parts (strip (p.constant ("DbA")), ','))
	  {
	    m_dba.insert (c);
	  }
	model_path::scheduler::instance ().set_choice ([] (const std::string &choice, const void *, bool computed)
	{
	  if (choice == "isl.route.no_thread" || choice == "isl.chan.park")
	    {
	      return true;	// the lanes are the test's actors; a lane parks after its request left
	    }
	  return computed;
	});
      }

      ~dispatch_driver ()
      {
	for (int fd : m_clients)
	  {
	    close (fd);
	  }
      }

      // the index of the first step the code did not follow (the path's length when it followed every step)
      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (!m_ok)
	  {
	    why = " the servers' sockets could not be set up";
	    return 0;
	  }
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (getenv ("MODEL_PATH_TRACE") != NULL)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << std::endl;
	      }
	    if (!take (i, why) || !settled (m_path.steps[i].state, why))
	      {
		return i;
	      }
	  }
	if (m_path.loop_to > 0 && fair_moves (why))
	  {
	    return m_path.steps.size () - 1;
	  }
	return i;
      }

    private:
      static model_path::scheduler &sched ()
      {
	return model_path::scheduler::instance ();
      }

      static std::string strip (std::string v)
      {
	std::string out;
	for (char ch : v)
	  {
	    if (ch != '{' && ch != '}' && ch != ' ' && ch != '"')
	      {
		out += ch;
	      }
	  }
	return out;
      }

      static std::vector<std::string> parts (const std::string &v, char sep)
      {
	std::vector<std::string> out;
	std::string cur;
	for (char ch : v)
	  {
	    if (ch == sep)
	      {
		if (!cur.empty ())
		  {
		    out.push_back (cur);
		  }
		cur.clear ();
	      }
	    else
	      {
		cur += ch;
	      }
	  }
	if (!cur.empty ())
	  {
	    out.push_back (cur);
	  }
	return out;
      }

      static std::string get (const std::map<std::string, std::string> &s, const std::string &k)
      {
	auto it = s.find (k);
	return it == s.end () ? "" : it->second;
      }

      std::string db (const std::string &c) const
      {
	return m_dba.count (c) != 0 ? "A" : "B";
      }

      // the connection whose state changed from a to b at step i ("" when none)
      std::string moved (std::size_t i, const std::string &a, const std::string &b) const
      {
	for (const std::string &c : m_conns)
	  {
	    if (get (m_path.steps[i - 1].state, "st." + c) == a && (b.empty () || get (m_path.steps[i].state, "st." + c) == b))
	      {
		if (get (m_path.steps[i].state, "st." + c) != a)
		  {
		    return c;
		  }
	      }
	  }
	return "";
      }

      bool expect_site (const std::string &who, const std::string &got, const std::string &want, std::string &why)
      {
	if (got != want)
	  {
	    why = " " + who + " went to " + (got.empty () ? std::string ("no site") : got) + ", not to " + want;
	    return false;
	  }
	return true;
      }

      bool take (std::size_t i, std::string &why)
      {
	const std::string &a = m_path.steps[i].action;
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;

	if (a == "Arrive")
	  {
	    std::string c = moved (i, "new", "");
	    if (c.empty ())
	      {
		c = get (to, "recvc");
	      }
	    m_recv_conn = c;
	    m_recv_site = m_recv->post ([this] { m_admits = bridge_brd_admits (); });
	    const bool waits = get (to, "recv") == "wait";
	    if (!expect_site ("the receiver", m_recv_site, waits ? "isl.recv.dialing" : IDLE, why))
	      {
		return false;
	      }
	    return waits || answered (c, get (to, "st." + c), why);
	  }
	if (a == "RecvGo")
	  {
	    m_recv_site = sched ().advance ("r");
	    if (!expect_site ("the receiver", m_recv_site, IDLE, why))
	      {
		return false;
	      }
	    return answered (m_recv_conn, get (to, "st." + m_recv_conn), why);
	  }
	if (a == "RouteStep")
	  {
	    const std::string c = moved (i, "acked", "");
	    if (c.empty ())
	      {
		why = " no connection routed in the step";
		return false;
	      }
	    int pair[2];
	    if (socketpair (AF_UNIX, SOCK_STREAM, 0, pair) != 0)
	      {
		why = " no client connection";
		return false;
	      }
	    m_clients.push_back (pair[1]);
	    char info[cubconn::adoption::DRIVER_DB_INFO_SIZE];
	    memset (info, 0, sizeof (info));
	    const std::string name = db_of (db (c));
	    memcpy (info, name.c_str (), name.size ());
	    memcpy (info + 32, "dba", 3);
	    m_node.emplace_back (new T_MAX_HEAP_NODE ());
	    T_MAX_HEAP_NODE *n = m_node.back ().get ();
	    memset (n, 0, sizeof (*n));
	    n->id = 1000 + (int) m_node.size ();
	    n->clt_sock_fd = pair[0];
	    n->ip_addr[0] = 127;
	    n->ip_addr[3] = 1;
	    n->port = (unsigned short) (PORT_BASE + 1 + (std::find (m_conns.begin (), m_conns.end (), c) - m_conns.begin ()));
	    memcpy (n->driver_info, "CUBRK", 5);
	    n->driver_info[5] = 1;	// CAS_CLIENT_CCI
	    n->driver_info[6] = (char) (0x40 | 13);
	    n->driver_info[7] = (char) (0x80 | 0x40);
	    if (!bridge_brd_queue_job (n->id, info))
	      {
		why = " the job could not be queued";
		return false;
	      }
	    return expect_site ("the dispatch", m_router->post ([n] { brd_route_job (n); }), IDLE, why);
	  }
	if (a == "TakeC" || a == "Take")
	  {
	    std::string w;
	    for (const std::string x : { "A", "B" })
	      {
		if (get (from, "wk." + x) == "idle" && get (to, "wk." + x) != "idle")
		  {
		    w = x;
		  }
	      }
	    if (w.empty ())
	      {
		why = " no lane took a connection in the step";
		return false;
	      }
	    const std::string kind = get (to, "wk." + w);
	    if (m_lane_site[w] == "brd.disp.channel")
	      {
		// the lane dialed before (its Resume parked it after the dial): it goes on to its HANDOFF
		m_lane_site[w] = sched ().advance ("l" + w);
	      }
	    else
	      {
		const std::string name = db_of (w);
		m_lane_site[w] = m_lane[w]->post ([name] { (void) bridge_brd_lane_run_one (name.c_str ()); },
				 (kind == "dial" && get (from, "ch." + w) == "dialing") || kind == "lock" ? std::chrono::milliseconds (300)
				 : std::chrono::milliseconds (5000));
		if (kind == "dial" && get (from, "ch." + w) == "dialing")
		  {
		    // a dial is out (the receiver's): the lane waits for the database's dial mutex, at no site
		    return expect_site ("the lane of " + w, m_lane_site[w], "", why);
		  }
		if (kind == "lock")
		  {
		    // another database's dial holds the one dial mutex: the lane waits at no site
		    return expect_site ("the lane of " + w, m_lane_site[w], "", why);
		  }
		if (kind == "handoff" && m_lane_site[w] == "brd.disp.channel")
		  {
		    // the channel was live: past its channel the lane sends the HANDOFF, in the same model step
		    m_lane_site[w] = sched ().advance ("l" + w);
		  }
	      }
	    return expect_site ("the lane of " + w, m_lane_site[w], "isl.chan.wait", why);
	  }
	if (a == "Reply" || a == "ServerReply")
	  {
	    for (const std::string x : { "A", "B" })
	      {
		const bool dial = get (from, "ch." + x) == "dialing" && get (to, "ch." + x) == "live";
		const bool handoff = get (from, "hreq." + x) != "none" && get (to, "hreq." + x) == "none";
		if (dial || handoff)
		  {
		    const std::string c = get (from, "hreq." + x);
		    const bool ok = !handoff || get (to, "st." + c) == "handed";
		    if (!m_stub[x]->answer (ok))
		      {
			why = " the server of " + x + " got no request to answer";
			return false;
		      }
		    return true;
		  }
	      }
	    why = " no server's reply in the step";
	    return false;
	  }
	if (a == "Timeout" || a == "ServerTimeout")
	  {
	    // a reject path's step with its event's database changed (ev_x): that database's server stalls
	    const std::string forced = get (to, "ev_x");
	    if (!forced.empty ())
	      {
		if (!m_stub[forced]->stall ())
		  {
		    why = " the server of " + forced + " had no request to stall";
		    return false;
		  }
		return true;
	      }
	    for (const std::string x : { "A", "B" })
	      {
		if (get (from, "ch." + x) != get (to, "ch." + x) || get (from, "hreq." + x) != get (to, "hreq." + x))
		  {
		    if (!m_stub[x]->stall ())
		      {
			why = " the server of " + x + " had no request to stall";
			return false;
		      }
		    return true;
		  }
	      }
	    why = " no server's stall in the step";
	    return false;
	  }
	if (a == "Resume")
	  {
	    std::string w;
	    for (const std::string x : { "A", "B" })
	      {
		if (get (from, "wk." + x) != "idle" && get (to, "wk." + x) == "idle")
		  {
		    w = x;
		  }
	      }
	    if (w.empty ())
	      {
		why = " no lane went on in the step";
		return false;
	      }
	    const std::string kind = get (from, "wk." + w);
	    const std::string c = get (from, "wcur." + w);
	    if (kind == "dial" && get (to, "st." + c) == "q")
	      {
		// the dial ended with a channel: the lane goes on to the end of its dial (its RESYNC included)
		std::string site = m_lane_site[w].empty () ? sched ().site_of ("l" + w) : sched ().advance ("l" + w);
		while (site == "isl.chan.wait")
		  {
		    site = sched ().advance ("l" + w);
		  }
		m_lane_site[w] = site;
		return expect_site ("the lane of " + w, site, "brd.disp.channel", why);
	      }
	    m_lane_site[w] = sched ().advance ("l" + w);
	    return expect_site ("the lane of " + w, m_lane_site[w], IDLE, why);
	  }
	if (a == "Done")
	  {
	    return true;
	  }
	why = " no driver for action " + a;
	return false;
      }

      // the end of a lasso that stutters: the fair steps the test drives (the server of B answers what it was asked,
      // the receiver goes on) must leave the code where the model stays; true when the code moved on
      bool fair_moves (std::string &why)
      {
	const std::map<std::string, std::string> &last = m_path.steps.back ().state;
	if (m_stub["B"]->pending ())
	  {
	    (void) m_stub["B"]->answer (true);
	  }
	if (get (last, "recv") == "wait" && m_recv_site == "isl.recv.dialing")
	  {
	    m_recv_site = sched ().advance ("r", std::chrono::seconds (3));
	    if (m_recv_site == IDLE)
	      {
		why = " the receiver went on once the server of B answered (fair steps), the model's receiver waits forever";
		return true;
	      }
	  }
	return false;
      }

      // the receiver's answer to connection c: acked (a server takes the broker's type) or refused before the ack
      bool answered (const std::string &c, const std::string &st, std::string &why)
      {
	const bool acked = st == "acked";
	if (acked != m_admits)
	  {
	    why = " the receiver " + std::string (m_admits ? "acked " : "refused ") + c + ", the model " + st;
	    return false;
	  }
	return true;
      }

      bool settled (const std::map<std::string, std::string> &model, std::string &why)
      {
	for (int tries = 0;; tries++)
	  {
	    why.clear ();
	    if (compare (model, why) || tries >= 100)
	      {
		return why.empty ();
	      }
	    usleep (20 * 1000);
	  }
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	for (const std::string x : { "A", "B" })
	  {
	    std::uint64_t gen = 0;
	    const bool live = bridge_brd_live (db_of (x).c_str (), &gen);
	    // a lane's own dial publishes the channel when the lane goes on (its Resume): not yet while it is parked
	    const bool publishing = get (model, "wk." + x) == "dial" && m_lane_site[x] == "isl.chan.wait";
	    if (!publishing && live != (get (model, "ch." + x) == "live"))
	      {
		why = " the channel of " + x + " is " + (live ? "live" : "not live") + " in the code, " + get (model, "ch." + x)
		      + " in the model";
		return false;
	      }
	    int held = 0;
	    for (const std::string &c : m_conns)
	      {
		const std::string st = get (model, "st." + c);
		held += db (c) == x && (st == "q" || st == "work");
	      }
	    // a lane keeps the connection it worked on until it goes on (Resume), after the answer too
	    const std::string cur = get (model, "wcur." + x);
	    const std::string cst = get (model, "st." + cur);
	    held += get (model, "wk." + x) != "idle" && !cur.empty () && cur != "none"
		    && (cst == "handed" || cst == "rejected" || cst == "lost");
	    const int code = bridge_brd_lane_held (db_of (x).c_str ());
	    if (code != held)
	      {
		why = " the lane of " + x + " holds " + std::to_string (code) + " connections in the code, "
		      + std::to_string (held) + " in the model";
		return false;
	      }
	  }
	return true;
      }

      const model_path::path &m_path;
      bool m_ok = false;
      std::map<std::string, std::unique_ptr<stub>> m_stub;
      std::map<std::string, std::unique_ptr<model_path::actor>> m_lane;
      std::map<std::string, std::string> m_lane_site;
      std::unique_ptr<model_path::actor> m_recv, m_router;
      std::string m_recv_site, m_recv_conn;
      std::atomic<bool> m_admits { false };
      std::vector<std::string> m_conns;
      std::set<std::string> m_dba;
      std::vector<int> m_clients;
      std::vector<std::unique_ptr<T_MAX_HEAP_NODE>> m_node;
  };
}

TEST (DispatchPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  signal (SIGPIPE, SIG_IGN);
  ASSERT_EQ (er_init (NULL, ER_NEVER_EXIT), NO_ERROR);
  ASSERT_EQ (msgcat_init (), NO_ERROR);
  ASSERT_TRUE (start_broker (std::stoi (p.constant ("QMax"))));
  model_path::scheduler::instance ().install ({ "isl.", "brd.disp.channel" });

  std::string why;
  std::size_t followed;
  {
    dispatch_driver d (p);
    followed = d.follow (why);
    if (followed < p.steps.size () && getenv ("MODEL_PATH_TRACE") != NULL)
      {
	std::cerr << p.cfg << ": left at step " << p.steps[followed].n << " (" << p.steps[followed].action << "):" << why
		  << std::endl;
      }
    model_path::scheduler::instance ().uninstall ();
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
      std::cerr << "usage: test_dispatch_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // the adoption sockets of the test's servers, the only ones the broker's dials find: a directory per process (the
  // items run side by side)
  const char *dbs = getenv ("CUBRID_DATABASES");
  static std::string base = dbs != nullptr ? dbs : ".";
  static std::string tmp = base + "/i" + std::to_string (getpid ());
  (void) mkdir (base.substr (0, base.rfind ('/')).c_str (), 0700);
  (void) mkdir (base.c_str (), 0700);
  (void) mkdir (tmp.c_str (), 0700);
  setenv ("CUBRID_TMP", tmp.c_str (), 1);
  const int rc = RUN_ALL_TESTS ();
  (void) rmdir (tmp.c_str ());
  return rc;
}
