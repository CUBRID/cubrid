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
 * test_token_table_paths.cpp - one broker in front of two databases, driven along the paths of TokenTable
 *
 * The spec (tooling repository docs/tla/CBRD-27430-B4, TokenTable.tla) and its refinement map (MAP.md) describe the
 * broker's token table and slot count over the sessions of several servers: equal tokens of two databases, a
 * database's SESSION_END, its channel's death, a broker restart, a server that crashes, restarts or stops answering,
 * and the query cancel. This test runs the broker's code (broker_direct.cpp) in its process; each database's server
 * is a stub of the test on the database's adoption socket, which answers the broker's HELLO, RESYNC (its live
 * sessions), HANDOFF (the token and session id the path gives) and CANCEL (the server's own check,
 * bridge_adoption_names), and sends SESSION_END when the path ends a session:
 *   dp, the lane of the job's database (#675: one per database): brd_dispatch_job () of a job the test queued, at
 *      brd.disp.start (DStart), brd.disp.channel (DDial), brd.disp.admitted (DWait), its return (DSendOk, DSendNo,
 *      DSendDead, DGiveUp by brd.seat.gave_up, a DDial of a database with no server);
 *   xd, a dial outside a job (the receiver's, broker_changer's, broker status'): bridge_brd_dial () of the database,
 *      to its return (XDial);
 *   cx, the broker's cancel helper: brd_cancel () at brd.cancel.looked and, with the one entry found,
 *      tok.cancel.found (CnLook), and its return (CnSend);
 *   the broker's draws: the token of a HANDOFF is the path's t (bridge_brd_token_source); a stub answers it with
 *      TOKEN_TAKEN when one of its sessions, or of another broker's (OStart, OEnd), has t (the server's own check,
 *      bridge_adoption_token_taken), and the dispatch draws again at brd.disp.taken (DTaken);
 *   the servers and the environment: SEnd, SCrash (the stub stops listening; its connection closes at the next
 *      message or at RDie), SRestart, Hang (a new connection's HELLO gets no answer: chan.reply.expired), RDie, Kill
 *      (bridge_brd_kill), BRestart (bridge_brd_restart).
 * Model database d is the stub tt<d>, port p the job's client port 41000 + p, token t the stub's token t. After every
 * step the code's state is compared with the model's, once the broker's readers applied what the step sent: the
 * token table (tb, bridge_brd_table), slots_used (slots), the live channels (ch), the
 * cancels the servers got and whether one interrupted a session (hit).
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
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

extern void bridge_brd_kill (const char *db_name);
extern bool bridge_brd_queue_job (int job_id, const char *db_info);
extern bool bridge_brd_restart (void);
extern bool bridge_brd_dial (const char *db_name);

namespace
{
  std::string g_path_file;
  constexpr const char *IDLE = model_path::scheduler::IDLE;
  constexpr int PORT_BASE = 41000;

  std::string db_of (int d)
  {
    return "tt" + std::to_string (d);
  }

  // the broker: its shared memory (a heap copy) and job queue
  constexpr int JOB_QUEUE_SIZE = 16;
  T_SHM_APPL_SERVER *g_shm = nullptr;
  std::vector<T_MAX_HEAP_NODE> g_queue;
  pthread_mutex_t g_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t g_queue_cond = PTHREAD_COND_INITIALIZER;

  bool start_broker ()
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
    g_queue.assign (JOB_QUEUE_SIZE + 1, T_MAX_HEAP_NODE ());
    return brd_init ("ttbrk", g_shm, 0, "", g_queue.data (), JOB_QUEUE_SIZE, &g_queue_mutex,
		     &g_queue_cond) == 0;
  }

  // the databases whose server does not answer a new connection: the broker's wait for its HELLO_ACK expires
  std::mutex g_hang_mutex;
  std::set<std::string> g_hanging;
  std::atomic<bool> g_slot_expired (false);
  // the token the broker's next draw gets: the path's t; a draw the path did not give gets one outside the model's
  std::atomic<unsigned int> g_next_token (0);
  std::atomic<unsigned int> g_stray_token (1000);
  unsigned int path_token ()
  {
    const unsigned int t = g_next_token.exchange (0);
    return t != 0 ? t : g_stray_token++;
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

  // a database's server as the broker sees it: its adoption socket, its connection with the broker, its sessions
  class stub
  {
    public:
      struct session
      {
	int port;
	int sid;
      };

      explicit stub (const std::string &db)
	: m_db (db)
      {
	const char *tmp = envvar_get ("TMP");
	m_path = std::string (tmp != nullptr && tmp[0] != '\0' ? tmp : "/tmp") + "/" + envvar_prefix () + "_adopt_" + db;
      }

      ~stub ()
      {
	{
	  std::lock_guard<std::mutex> lock (m_mutex);
	  m_closing = true;
	}
	stop_listening ();
	close_conn (m_conn);
	close_conn (m_zombie);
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

      // a crash: no more connections (the socket file stays), no session; its connection ends at its next message
      void crash ()
      {
	stop_listening ();
	std::lock_guard<std::mutex> lock (m_mutex);
	m_sessions.clear ();
	m_other.clear ();
	m_zombie = m_conn;
	m_conn = -1;
      }

      bool restart ()
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	m_answering = true;
	return listen_on ();
      }

      // the broker's reader sees the crashed server's connection end
      void die ()
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	close_conn (m_zombie);
      }

      void hang (bool hanging)
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	m_answering = !hanging;
      }

      void next_handoff (bool ack, int sid)
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	m_ack = ack;
	m_sid = sid;
      }

      // a session another broker handed over, or a DIRECT_CONNECT's, starts or ends with token t
      void other (int token, bool live)
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	if (live)
	  {
	    m_other.insert (token);
	  }
	else
	  {
	    m_other.erase (token);
	  }
      }

      // the server's own check of a session another broker or a DIRECT_CONNECT starts: a token one of its sessions has
      bool taken (int token)
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	std::vector<std::uint32_t> held (m_other.begin (), m_other.end ());
	for (const auto &kv : m_sessions)
	  {
	    held.push_back ((std::uint32_t) kv.first);
	  }
	return cubconn::adoption::bridge_adoption_token_taken (held, (std::uint32_t) token);
      }

      // a session ends: SESSION_END on the connection, when there is one
      void end (int token)
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	m_sessions.erase (token);
	if (m_conn >= 0)
	  {
	    cubconn::adoption::token_body body = { (std::uint32_t) token };
	    (void) send_frame (m_conn, cubconn::adoption::msg_op::SESSION_END, &body, sizeof (body));
	  }
      }

      std::map<int, session> sessions ()
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	return m_sessions;
      }

      int cancels () const
      {
	return m_cancels.load ();
      }

      bool hit () const
      {
	return m_hit.load ();
      }

      bool last_hit () const
      {
	return m_last_hit.load ();
      }

      bool wrong () const
      {
	return m_wrong.load ();
      }

    private:
      void stop_listening ()
      {
	const int fd = m_listen;
	m_listen = -1;
	if (fd >= 0)
	  {
	    (void) shutdown (fd, SHUT_RDWR);
	    close (fd);
	  }
      }

      static void close_conn (int &fd)
      {
	if (fd >= 0)
	  {
	    (void) shutdown (fd, SHUT_RDWR);
	    fd = -1;	// the serving thread closes it
	  }
      }

      void accept_loop (int listen_fd)
      {
	int fd;
	while ((fd = accept (listen_fd, NULL, NULL)) >= 0)
	  {
	    {
	      std::lock_guard<std::mutex> lock (m_mutex);
	      if (m_closing)
		{
		  close (fd);
		  break;
		}
	    }
	    m_threads.emplace_back ([this, fd] { serve (fd); });
	  }
      }

      void reply (int fd, cubconn::adoption::msg_op op, const void *body, std::size_t length)
      {
	(void) send_frame (fd, op, body, length);
      }

      void serve (int fd)
      {
	bool hello_answered = false;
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
	    std::unique_lock<std::mutex> lock (m_mutex);
	    if (fd == m_zombie || (m_conn != fd && hello_answered))
	      {
		break;	// the process is gone: the broker's request fails
	      }
	    switch ((cubconn::adoption::msg_op) h.op)
	      {
	      case cubconn::adoption::msg_op::HELLO:
	      {
		if (!m_answering)
		  {
		    break;	// no answer: the broker's wait expires and it closes the connection
		  }
		hello_answered = true;
		m_conn = fd;
		cubconn::adoption::hello_ack_body ack;
		memset (&ack, 0, sizeof (ack));
		ack.proto_version = cubconn::adoption::PROTO_VERSION;
		reply (fd, cubconn::adoption::msg_op::HELLO_ACK, &ack, sizeof (ack));
		break;
	      }
	      case cubconn::adoption::msg_op::RESYNC:
	      {
		std::vector<char> out (sizeof (cubconn::adoption::resync_reply_body)
				       + m_sessions.size () * sizeof (cubconn::adoption::resync_token_body));
		cubconn::adoption::resync_reply_body head;
		memset (&head, 0, sizeof (head));
		head.live_count = (std::uint32_t) m_sessions.size ();
		memcpy (out.data (), &head, sizeof (head));
		std::size_t at = sizeof (head);
		for (const auto &kv : m_sessions)
		  {
		    cubconn::adoption::resync_token_body t;
		    memset (&t, 0, sizeof (t));
		    t.token = (std::uint32_t) kv.first;
		    t.client_ip = htonl (INADDR_LOOPBACK);
		    t.client_port = (std::uint16_t) kv.second.port;
		    memcpy (out.data () + at, &t, sizeof (t));
		    at += sizeof (t);
		  }
		reply (fd, cubconn::adoption::msg_op::RESYNC_REPLY, out.data (), out.size ());
		break;
	      }
	      case cubconn::adoption::msg_op::HANDOFF:
	      {
		const cubconn::adoption::handoff_body *hb = (const cubconn::adoption::handoff_body *) body.data ();
		if (!m_ack || body.size () < sizeof (*hb))
		  {
		    cubconn::adoption::reject_body no;
		    memset (&no, 0, sizeof (no));
		    reply (fd, cubconn::adoption::msg_op::HANDOFF_REJECT, &no, sizeof (no));
		    break;
		  }
		std::vector<std::uint32_t> held (m_other.begin (), m_other.end ());
		for (const auto &kv : m_sessions)
		  {
		    held.push_back ((std::uint32_t) kv.first);
		  }
		if (cubconn::adoption::bridge_adoption_token_taken (held, hb->token))
		  {
		    cubconn::adoption::reject_body taken;
		    taken.reason = (std::int32_t) cubconn::adoption::reject_reason::TOKEN_TAKEN;
		    reply (fd, cubconn::adoption::msg_op::HANDOFF_REJECT, &taken, sizeof (taken));
		    break;
		  }
		m_sessions[(int) hb->token] = { hb->client_port, m_sid };
		cubconn::adoption::resync_token_body ack;
		memset (&ack, 0, sizeof (ack));
		ack.token = hb->token;
		ack.client_ip = hb->client_ip;
		ack.client_port = hb->client_port;
		reply (fd, cubconn::adoption::msg_op::HANDOFF_ACK, &ack, sizeof (ack));
		break;
	      }
	      case cubconn::adoption::msg_op::CANCEL:
	      {
		cubconn::adoption::session_ref_body ref;
		memcpy (&ref, body.data (), std::min (body.size (), sizeof (ref)));
		cubconn::adoption::cancel_reply_body out = { 0 };
		auto it = m_sessions.find ((int) ref.token);
		// the session that has the token now, when the request names it (the server's own check)
		m_last_hit = false;
		if (it != m_sessions.end ()
		    && cubconn::adoption::bridge_adoption_names ((unsigned short) it->second.port, (unsigned int) it->second.sid,
			it->second.sid != 0, ref))
		  {
		    m_hit = true;
		    m_last_hit = true;
		    out.cancelled = 1;
		    // the spec's own rule: the request's port (when it has one) and session id are the session's
		    const bool named = (ref.client_port == 0 || ref.client_port == it->second.port)
				       && (ref.has_session_id ? (int) ref.session_id : 0) == it->second.sid;
		    m_wrong = m_wrong.load () || !named;
		  }
		m_cancels++;
		reply (fd, cubconn::adoption::msg_op::CANCEL_REPLY, &out, sizeof (out));
		break;
	      }
	      default:
		break;
	      }
	  }
	std::lock_guard<std::mutex> lock (m_mutex);
	if (m_conn == fd)
	  {
	    m_conn = -1;
	  }
	if (m_zombie == fd)
	  {
	    m_zombie = -1;
	  }
	close (fd);
      }

      const std::string m_db;
      std::string m_path;
      std::mutex m_mutex;
      std::vector<std::thread> m_threads;
      std::map<int, session> m_sessions;
      int m_listen = -1;
      int m_conn = -1;	// the connection the broker's channel is
      int m_zombie = -1;	// the connection of a crashed incarnation, until the broker's reader sees its end
      bool m_answering = true;
      bool m_closing = false;
      bool m_ack = true;
      int m_sid = 0;
      std::set<int> m_other;	// tokens of the sessions of other brokers and of DIRECT_CONNECTs
      std::atomic<int> m_cancels { 0 };
      std::atomic<bool> m_hit { false };
      std::atomic<bool> m_last_hit { false };
      std::atomic<bool> m_wrong { false };
  };

  class token_table_driver
  {
    public:
      explicit token_table_driver (const model_path::path &p)
	: m_path (p)
	, m_nd (std::stoi (p.constant ("ND")))
	, m_nt (std::stoi (p.constant ("NT")))
	, m_dp (new model_path::actor ("dp"))
	, m_cx (new model_path::actor ("cx"))
	, m_xd (new model_path::actor ("xd"))
      {
	m_ok = true;
	for (int d = 1; d <= m_nd; d++)
	  {
	    m_stub[d].reset (new stub (db_of (d)));
	    m_ok = m_ok && m_stub[d]->listen_on ();
	  }
	bridge_brd_token_source (path_token);
	model_path::scheduler::instance ().set_choice ([] (const std::string &choice, const void *subject, bool computed)
	{
	  if (choice == "chan.reply.expired" && subject != nullptr)
	    {
	      std::lock_guard<std::mutex> lock (g_hang_mutex);
	      return g_hanging.count ((const char *) subject) != 0 || computed;
	    }
	  if (choice == "brd.seat.gave_up")
	    {
	      return g_slot_expired.load () || computed;
	    }
	  return computed;
	});
      }

      ~token_table_driver ()
      {
	// a job still waiting for a slot gives up at once (the choice hook is the scheduler's: before uninstall)
	g_slot_expired = true;
	m_dp.reset ();
	m_cx.reset ();
	model_path::scheduler::instance ().set_choice (nullptr);
	model_path::scheduler::instance ().uninstall ();
	g_slot_expired = false;
	brd_final ();
	bridge_brd_token_source (nullptr);
	g_next_token = 0;
	for (auto &kv : m_stub)
	  {
	    kv.second.reset ();
	  }
	for (int fd : m_clients)
	  {
	    close (fd);
	  }
      }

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
	return i;
      }

    private:
      static model_path::scheduler &sched ()
      {
	return model_path::scheduler::instance ();
      }

      static std::vector<std::string> parts (const std::string &v, char sep)
      {
	return model_path::split (v, sep);
      }

      // element d (from 1) of a model function written a:b, or [d][t] of a nested one, written flat (d major)
      int at (const std::map<std::string, std::string> &s, const char *name, int d, int t = 0) const
      {
	const std::vector<std::string> v = parts (s.at (name), ':');
	const int k = t == 0 ? d : (d - 1) * m_nt + t;
	if (k < 1 || k > (int) v.size ())
	  {
	    return 0;
	  }
	return v[k - 1] == "TRUE" ? 1 : v[k - 1] == "FALSE" ? 0 : std::atoi (v[k - 1].c_str ());
      }

      int changed (std::size_t i, const char *name) const
      {
	const std::vector<std::string> a = parts (m_path.steps[i - 1].state.at (name), ':');
	const std::vector<std::string> b = parts (m_path.steps[i].state.at (name), ':');
	for (std::size_t k = 0; k < a.size () && k < b.size (); k++)
	  {
	    if (a[k] != b[k])
	      {
		return (int) k + 1;
	      }
	  }
	return 0;
      }

      // the session (database, token) whose model port changed at step i
      bool changed_session (std::size_t i, int &d, int &t) const
      {
	const int k = changed (i, "sport");
	if (k == 0)
	  {
	    return false;
	  }
	d = (k - 1) / m_nt + 1;
	t = (k - 1) % m_nt + 1;
	return true;
      }

      bool dp_to (const char *until, const char *what, std::string &why)
      {
	m_dp_site = sched ().advance ("dp");
	if (m_dp_site != until)
	  {
	    why = std::string (" the dispatch went to ") + (m_dp_site.empty () ? "no site" : m_dp_site) + " to " + what
		  + ", not to " + until;
	    return false;
	  }
	return true;
      }

      void set_hanging_dials ()
      {
	std::lock_guard<std::mutex> lock (g_hang_mutex);
	g_hanging.clear ();
	const std::map<std::string, std::string> &s = m_path.steps[m_step - 1].state;
	for (int d = 1; d <= m_nd; d++)
	  {
	    if (at (s, "up", d) && !at (s, "ans", d))
	      {
		g_hanging.insert (db_of (d));
	      }
	  }
      }

      void clear_hanging_dials ()
      {
	std::lock_guard<std::mutex> lock (g_hang_mutex);
	g_hanging.clear ();
      }

      bool take (std::size_t i, std::string &why)
      {
	const std::string &a = m_path.steps[i].action;
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	m_step = i;

	if (a == "DStart")
	  {
	    const int d = std::stoi (to.at ("ddb"));
	    const int p = std::stoi (to.at ("dport"));
	    int pair[2];
	    if (socketpair (AF_UNIX, SOCK_STREAM, 0, pair) != 0)
	      {
		why = " no client connection";
		return false;
	      }
	    m_clients.push_back (pair[1]);
	    char info[cubconn::adoption::DRIVER_DB_INFO_SIZE];
	    memset (info, 0, sizeof (info));
	    memcpy (info, db_of (d).c_str (), db_of (d).size ());
	    memcpy (info + 32, "dba", 3);
	    m_node.emplace_back (new T_MAX_HEAP_NODE ());
	    T_MAX_HEAP_NODE *n = m_node.back ().get ();
	    memset (n, 0, sizeof (*n));
	    n->id = 1000 + (int) m_node.size ();
	    n->clt_sock_fd = pair[0];
	    n->ip_addr[0] = 127;
	    n->ip_addr[3] = 1;
	    n->port = (unsigned short) (PORT_BASE + p);
	    memcpy (n->driver_info, "CUBRK", 5);
	    n->driver_info[5] = 1;	// CAS_CLIENT_CCI
	    n->driver_info[6] = (char) (0x40 | 13);
	    n->driver_info[7] = (char) (0x80 | 0x40);
	    if (!bridge_brd_queue_job (n->id, info))
	      {
		why = " the job could not be queued";
		return false;
	      }
	    m_dp_site = m_dp->post ([n] { brd_dispatch_job (n); });
	    if (m_dp_site != "brd.disp.start")
	      {
		why = " the dispatch went to " + m_dp_site + ", not to brd.disp.start";
		return false;
	      }
	    return true;
	  }
	if (a == "XDial")
	  {
	    // the database whose dial state changed: its channel, or its server given up
	    int e = changed (i, "ch");
	    e = e != 0 ? e : changed (i, "lost");
	    if (e == 0)
	      {
		// a refused connect changes nothing the model shows: any database without a channel and a server
		for (int d = 1; d <= m_nd && e == 0; d++)
		  {
		    e = !at (from, "ch", d) && !at (from, "up", d) ? d : 0;
		  }
	      }
	    if (e == 0)
	      {
		why = " no database's dial in the step";
		return false;
	      }
	    const std::string db = db_of (e);
	    set_hanging_dials ();
	    const std::string site = m_xd->post ([db] { (void) bridge_brd_dial (db.c_str ()); });
	    clear_hanging_dials ();
	    if (site != IDLE)
	      {
		why = " the dial of " + db + " went to " + (site.empty () ? std::string ("no site") : site);
		return false;
	      }
	    return true;
	  }
	if (a == "DDial")
	  {
	    set_hanging_dials ();
	    m_dp_site = sched ().advance ("dp");
	    clear_hanging_dials ();
	    const std::string want = to.at ("dpc") == "wait" ? "brd.disp.channel" : IDLE;
	    if (m_dp_site != want)
	      {
		why = " the dispatch went to " + (m_dp_site.empty () ? std::string ("no site") : m_dp_site)
		      + " to dial the job's database, not to " + want;
		return false;
	      }
	    return true;
	  }
	if (a == "DWait")
	  {
	    return dp_to ("brd.disp.admitted", "take a slot", why);
	  }
	if (a == "DGiveUp")
	  {
	    g_slot_expired = true;
	    const bool ok = dp_to (IDLE, "give the job up", why);
	    g_slot_expired = false;
	    return ok;
	  }
	if (a == "DSendOk" || a == "DSendNo" || a == "DSendDead")
	  {
	    const int d = std::stoi (from.at ("ddb"));
	    if (a == "DSendOk")
	      {
		int e, t;
		if (!changed_session (i, e, t))
		  {
		    why = " no session in the step";
		    return false;
		  }
		// a trace reject's handoff logged with another token (ev_t): the broker draws that one
		const auto ev = to.find ("ev_t");
		g_next_token = (unsigned int) (ev != to.end () ? std::stoi (ev->second) : t);
		m_stub[d]->next_handoff (true, at (to, "ssid", d, t));
	      }
	    else
	      {
		m_stub[d]->next_handoff (false, 0);
	      }
	    return dp_to (IDLE, "send the HANDOFF", why);
	  }
	if (a == "DTaken")
	  {
	    // the token the step drew is the one another session of the server has
	    const int d = std::stoi (from.at ("ddb"));
	    int t = 0;
	    for (int u = 1; u <= m_nt && t == 0; u++)
	      {
		t = at (from, "oth", d, u) && !at (from, "sport", d, u) ? u : 0;
	      }
	    g_next_token = (unsigned int) t;
	    m_stub[d]->next_handoff (true, 0);
	    return dp_to ("brd.disp.taken", "draw again after TOKEN_TAKEN", why);
	  }
	if (a == "OStart" || a == "OEnd")
	  {
	    const int k = changed (i, "oth");
	    if (k == 0)
	      {
		why = " no session of another broker in the step";
		return false;
	      }
	    stub &server = *m_stub[(k - 1) / m_nt + 1];
	    const int t = (k - 1) % m_nt + 1;
	    if (a == "OStart" && server.taken (t))
	      {
		why = " the server refuses another session with token " + std::to_string (t) + ": one of its sessions has it";
		return false;
	      }
	    server.other (t, a == "OStart");
	    return true;
	  }
	if (a == "SEnd")
	  {
	    int d, t;
	    if (!changed_session (i, d, t))
	      {
		why = " no session in the step";
		return false;
	      }
	    // a trace reject's END on another database's channel
	    const auto ev = to.find ("ev_e");
	    m_stub[ev != to.end () ? std::stoi (ev->second) : d]->end (t);
	    return true;
	  }
	if (a == "SCrash")
	  {
	    m_stub[changed (i, "up")]->crash ();
	    return true;
	  }
	if (a == "SRestart")
	  {
	    return m_stub[changed (i, "up")]->restart () || (why = " the server could not listen again", false);
	  }
	if (a == "Hang")
	  {
	    const int d = changed (i, "ans");
	    m_stub[d]->hang (!at (to, "ans", d));
	    return true;
	  }
	if (a == "RDie")
	  {
	    m_stub[changed (i, "ch")]->die ();
	    return true;
	  }
	if (a == "Kill")
	  {
	    bridge_brd_kill (db_of (changed (i, "ch")).c_str ());
	    return true;
	  }
	if (a == "BRestart")
	  {
	    return bridge_brd_restart () || (why = " the broker did not start again", false);
	  }
	if (a == "CnLook")
	  {
	    const bool looked = to.at ("cpc") == "look";
	    m_cancels_before = cancels ();
	    int rq, rs, rt;
	    lookup_request (i, rt, rq, rs);
	    m_cx_site = m_cx->post ([rt, rq, rs] ()
	    {
	      unsigned char ip[4] = { 127, 0, 0, 1 };
	      (void) brd_cancel ((unsigned int) rt, ip, (unsigned short) (rq == 0 ? 0 : PORT_BASE + rq), rs != 0,
				 (unsigned int) rs);
	    });
	    if (m_cx_site != "brd.cancel.looked")
	      {
		why = " the cancel went to " + m_cx_site + ", not to brd.cancel.looked";
		return false;
	      }
	    if (looked)
	      {
		// the lookup found the one entry the model picked
		m_cx_site = sched ().advance ("cx");
		if (m_cx_site != "tok.cancel.found")
		  {
		    why = " the lookup found no single entry, the model's found one";
		    return false;
		  }
	      }
	    else
	      {
		// refused, or no entry: the helper sends nothing
		m_cx_site = sched ().advance ("cx");
		if (m_cx_site != IDLE || cancels () != m_cancels_before)
		  {
		    why = " the cancel was sent although the lookup found no single entry";
		    return false;
		  }
	      }
	    return true;
	  }
	if (a == "CnSend")
	  {
	    m_cx_site = sched ().advance ("cx");
	    if (m_cx_site != IDLE)
	      {
		why = " the cancel went to " + m_cx_site + ", not to its end";
		return false;
	      }
	    const int d = std::stoi (from.at ("ctd"));
	    const bool sent = at (from, "ch", d) && at (from, "chgen", d) == std::stoi (from.at ("cgen"));
	    if ((cancels () != m_cancels_before) != sent)
	      {
		why = std::string (" the server ") + (sent ? "got no CANCEL" : "got a CANCEL") + " in the code";
		return false;
	      }
	    // whether this cancel interrupted the session: the model's CnHits, or a trace reject's event
	    const auto ev = to.find ("ev_hit");
	    const bool hits = ev != to.end () ? ev->second == "1" : sent && cn_hits (from);
	    const bool code = sent && m_stub[d]->last_hit ();
	    if (code != hits)
	      {
		why = std::string (" the cancel ") + (code ? "interrupted" : "did not interrupt") + " the session in the code, "
		      + (hits ? "did" : "did not") + " in the model";
		return false;
	      }
	    return true;
	  }
	why = " no driver step for action " + a;
	return false;
      }

      // the model's CnHits at the state before CnSend (the path's Mutant constant included)
      bool cn_hits (const std::map<std::string, std::string> &s) const
      {
	const std::string mutant = m_path.constant ("Mutant");
	const int d = std::stoi (s.at ("ctd")), t = std::stoi (s.at ("ctok"));
	const int q = std::stoi (s.at ("cport")), sid = std::stoi (s.at ("csid"));
	const bool in_sync = at (s, "ch", d) && at (s, "up", d) && at (s, "chinc", d) == at (s, "sinc", d);
	const int port = at (s, "sport", d, t);
	return at (s, "ch", d) && at (s, "chgen", d) == std::stoi (s.at ("cgen")) && in_sync && port != 0
	       && (mutant.find ("no_port_check") != std::string::npos || q == 0 || port == q)
	       && (mutant.find ("no_sid_check") != std::string::npos || at (s, "ssid", d, t) == sid);
      }

      // the request of a CnLook: the model's (token, port, session id); a lookup the model refuses keeps the
      // cancel's variables, so its request is the one whose candidates are ambiguous
      void lookup_request (std::size_t i, int &t, int &q, int &s) const
      {
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	if (to.at ("cpc") == "look")
	  {
	    t = std::stoi (to.at ("ctok"));
	    q = std::stoi (to.at ("cport"));
	    s = std::stoi (to.at ("csid"));
	    return;
	  }
	// refused: a token with entries in several databases, asked without a port
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const int nt = std::stoi (m_path.constant ("NT"));
	t = 1;
	for (int u = 1; u <= nt; u++)
	  {
	    int n = 0;
	    for (int d = 1; d <= m_nd; d++)
	      {
		n += at (from, "tb", d, u) != 0;
	      }
	    if (n > 1)
	      {
		t = u;
		break;
	      }
	  }
	q = 0;
	s = 0;
      }

      int cancels () const
      {
	int n = 0;
	for (const auto &kv : m_stub)
	  {
	    n += kv.second->cancels ();
	  }
	return n;
      }

      bool hit () const
      {
	for (const auto &kv : m_stub)
	  {
	    if (kv.second->hit ())
	      {
		return true;
	      }
	  }
	return false;
      }

      bool wrong () const
      {
	for (const auto &kv : m_stub)
	  {
	    if (kv.second->wrong ())
	      {
		return true;
	      }
	  }
	return false;
      }

      // the comparison, once the broker's readers applied what the step sent (they run on their own)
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
	std::vector<bridge_brd_entry> entries;
	int slots = 0;
	if (!bridge_brd_table (&entries, &slots))
	  {
	    why = " no broker";
	    return false;
	  }
	const int nt = std::stoi (m_path.constant ("NT"));
	for (int d = 1; d <= m_nd; d++)
	  {
	    std::uint64_t gen;
	    if (differ ("ch[" + std::to_string (d) + "]", bridge_brd_live (db_of (d).c_str (), &gen) ? "1" : "0",
			std::to_string (at (model, "ch", d)), why))
	      {
		return false;
	      }
	    for (int t = 1; t <= nt; t++)
	      {
		std::string code = "0";
		int n = 0;
		for (const bridge_brd_entry &e : entries)
		  {
		    if (e.token == (unsigned int) t && db_of (d) == e.db_name)
		      {
			code = std::to_string ((int) e.client_port - PORT_BASE);
			n++;
		      }
		  }
		if (n > 1)
		  {
		    code += "(x" + std::to_string (n) + ")";
		  }
		if (differ ("tb[" + std::to_string (d) + "][" + std::to_string (t) + "]", code,
			    std::to_string (at (model, "tb", d, t)), why))
		  {
		    return false;
		  }
	      }
	  }
	return !differ ("the entries", std::to_string (entries.size ()), std::to_string (model_entries (model)), why)
	       && !differ ("slots", std::to_string (slots), model.at ("slots"), why)
	       && !differ ("hit", hit () ? "TRUE" : "FALSE", model.at ("hit"), why)
	       && !differ ("wrongCancel", wrong () ? "TRUE" : "FALSE", model.at ("wrongCancel"), why);
      }

      int model_entries (const std::map<std::string, std::string> &model) const
      {
	const int nt = std::stoi (m_path.constant ("NT"));
	int n = 0;
	for (int d = 1; d <= m_nd; d++)
	  {
	    for (int t = 1; t <= nt; t++)
	      {
		n += at (model, "tb", d, t) != 0;
	      }
	  }
	return n;
      }

      const model_path::path &m_path;
      const int m_nd, m_nt;
      std::unique_ptr<model_path::actor> m_dp, m_cx, m_xd;
      std::map<int, std::unique_ptr<stub>> m_stub;
      std::vector<std::unique_ptr<T_MAX_HEAP_NODE>> m_node;
      std::vector<int> m_clients;
      bool m_ok = false;
      std::size_t m_step = 0;
      std::string m_dp_site = IDLE, m_cx_site = IDLE;
      int m_cancels_before = 0;
  };
}

TEST (TokenTablePath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  signal (SIGPIPE, SIG_IGN);
  ASSERT_EQ (er_init (NULL, ER_NEVER_EXIT), NO_ERROR);
  ASSERT_EQ (msgcat_init (), NO_ERROR);
  ASSERT_TRUE (start_broker ());
  model_path::scheduler::instance ().install ({ "brd.disp.start", "brd.disp.channel", "brd.disp.admitted",
						"brd.disp.taken", "tok.", "brd.cancel.looked" });

  std::string why;
  std::size_t followed;
  {
    token_table_driver d (p);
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
      std::cerr << "usage: test_token_table_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // the adoption sockets of the test's servers, the only ones the broker's scan finds: a directory per process (the
  // items run side by side)
  const char *dbs = getenv ("CUBRID_DATABASES");
  static std::string base = dbs != nullptr ? dbs : ".";
  static std::string tmp = base + "/t" + std::to_string (getpid ());
  // its parent too: an item run alone in a fresh unit install, before any fixture made the databases directory
  (void) mkdir (base.substr (0, base.rfind ('/')).c_str (), 0700);
  (void) mkdir (base.c_str (), 0700);
  (void) mkdir (tmp.c_str (), 0700);
  setenv ("CUBRID_TMP", tmp.c_str (), 1);
  const int rc = RUN_ALL_TESTS ();
  (void) rmdir (tmp.c_str ());
  return rc;
}
