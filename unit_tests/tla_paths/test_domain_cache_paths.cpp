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
 * test_domain_cache_paths.cpp - the domain lists of the sessions of one server, driven along the paths of DomainCache
 *
 * The spec (tooling repository docs/tla/CBRD-27430-B4, DomainCache.tla) and its refinement map (MAP.md) describe the
 * process's domain lists and a session's own: a domain that holds a class MOP goes to the lists of the session whose
 * workspace has the MOP, and they are freed after the workspace when the session ends with its connection. This test
 * boots the server in its process on a database of its own and makes each session of the model a direct session of a
 * thin csql (DIRECT_CONNECT on the adoption socket), whose thread runs driver_session_run:
 *   s<slot>_<n>, the n-th session thread of a slot: Begin is its connection and login; Mop, ResolveSess (ResolveProc
 *      on a planted build) and FindOid of the session's server half are work the test gives the thread while it is
 *      parked at cancel.req.begun in a request of the test (db_find_class, tp_domain_cache of an object domain of the
 *      MOP, tp_domain_find_object by the class OID); Tran is a csql request (an insert, a rollback) or the XA prepare
 *      request; EndRollback is the tool leaving: the session's end to drv.sess.conn_freed (its rollback, unless its
 *      transaction is prepared); WsFinal and FreeLists are csc_teardown's dc.ws.final and dc.lists.freed;
 *   w, a server thread without a session (FindOid of thread 0).
 * Class c is the table dc<c> the test creates first. After every step the code's state is compared with the model's:
 * each session's nodes of each class (sl, bridge_tp_session_nodes), the process lists' nodes that hold a MOP (pm) and
 * the OID-only nodes (po), where each session thread is (st) and its transaction (tran).
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path and a reject path must be left by the code before the end. The same test fails on a build with
 *     the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "adoption.hpp"
#include "boot_sr.h"
#include "client_session_context.hpp"
#include "connection_defs.h"
#include "critical_section.h"
#include "db.h"
#include "db_client_type.hpp"
#include "environment_variable.h"
#include "error_manager.h"
#include "locator_sr.h"
#include "log_impl.h"
#include "message_catalog.h"
#include "object_domain.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"
#include "work_space.h"
#include "xserver_interface.h"

#undef FREE
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wredundant-decls"
#include "cas_protocol.h"
#include "broker_cas_cci.h"
#include "broker_config.h"
#pragma GCC diagnostic pop

#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

extern void bridge_net_server_init (void);
extern int bridge_tp_session_nodes (client_session_context *ctx, MOP class_mop);
extern int bridge_tp_process_mop_nodes (const OID *class_oid);
extern bool bridge_tp_process_oid_node (const OID *class_oid);
extern int bridge_tp_unowned_nodes (const OID *class_oid);
extern thread_local unsigned int db_on_server;
extern int bridge_session_remove_expired_sessions (THREAD_ENTRY *thread_p);

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;
  constexpr const char *IDLE = model_path::scheduler::IDLE;

  const char *database ()
  {
    const char *name = getenv ("DOMAIN_CACHE_PATHS_DB");
    return name != nullptr ? name : "dcpdb";
  }

  void boot ()
  {
    ASSERT_EQ (er_init (NULL, ER_NEVER_EXIT), NO_ERROR);
    cubthread::initialize (g_boot_thread);
    ASSERT_NE (g_boot_thread, nullptr);
    ASSERT_EQ (msgcat_init (), NO_ERROR);
    ASSERT_EQ (tz_load (), NO_ERROR);
    (void) sysprm_load_and_init (database (), NULL, SYSPRM_LOAD_ALL);
    ASSERT_EQ (sync_initialize_sync_stats (), NO_ERROR);
    ASSERT_EQ (csect_initialize_static_critical_sections (), NO_ERROR);
    CHECK_ARGS check_args = { true, true };
    bridge_net_server_init ();
    ASSERT_EQ (boot_restart_server (g_boot_thread, false, database (), false, &check_args, NULL, true), NO_ERROR);
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
  }

  // the name the next session thread of the engine takes at drv.sess.start
  std::mutex g_names_mutex;
  std::deque<std::string> g_session_names;

  bool session_site (const char *site)
  {
    return strcmp (site, "cancel.req.begun") == 0 || strcmp (site, "drv.sess.conn_freed") == 0
	   || strcmp (site, "dc.ws.final") == 0 || strcmp (site, "dc.lists.freed") == 0;
  }

  void on_step (const char *site)
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    // a session thread comes from the pool (#672): at the start of its next session it takes the name of that one
    if (model_path::scheduler::current ().empty () || strcmp (site, "drv.sess.start") == 0)
      {
	std::string name;
	{
	  std::lock_guard<std::mutex> lock (g_names_mutex);
	  if (strcmp (site, "drv.sess.start") == 0 && !g_session_names.empty ())
	    {
	      name = g_session_names.front ();
	      g_session_names.pop_front ();
	    }
	}
	if (name.empty () && model_path::scheduler::current ().empty ())
	  {
	    return;
	  }
	if (!name.empty ())
	  {
	    s.bind (name);
	  }
      }
    const std::string &who = model_path::scheduler::current ();
    if ((who[0] == 's' && session_site (site))
	|| (who == "x" && (strcmp (site, "dc.ws.final") == 0 || strcmp (site, "dc.lists.freed") == 0)))
      {
	s.park (site);
      }
  }

  THREAD_ENTRY *claim_server_entry ()
  {
    THREAD_ENTRY *e = cubthread::get_manager ()->claim_entry ();
    e->register_id ();
    e->type = TT_SERVER;
    e->tran_index = NULL_TRAN_INDEX;
    e->m_status = cubthread::entry::status::TS_RUN;
    e->shutdown = false;
    e->get_error_context ().register_thread_local ();
    return e;
  }

  void put_be32 (std::string &out, int v)
  {
    const uint32_t n = htonl ((uint32_t) v);
    out.append ((const char *) &n, 4);
  }

  struct request
  {
    std::string body;

    explicit request (int func_code)
    {
      body.push_back ((char) func_code);
    }
    request &raw (const std::string &data)
    {
      put_be32 (body, (int) data.size ());
      body += data;
      return *this;
    }
    request &i (int v)
    {
      std::string b;
      put_be32 (b, v);
      return raw (b);
    }
    request &c (char v)
    {
      return raw (std::string (1, v));
    }
    request &z (const std::string &v)
    {
      return raw (v + std::string (1, '\0'));
    }
  };

  request csql (const std::string &text, int flags)
  {
    return request (CAS_FC_CSQL_REQUEST).i (CAS_CSQL_SUB_EXECUTE).i (flags).i (0).i (1).i (0).z ("").z ("").z ("")
	   .z (text).z ("");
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

  bool read_exact (int fd, void *buf, std::size_t n, int ms = 30000)
  {
    char *p = (char *) buf;
    while (n > 0)
      {
	struct pollfd pfd = { fd, POLLIN, 0 };
	if (poll (&pfd, 1, ms) <= 0)
	  {
	    return false;
	  }
	const ssize_t r = recv (fd, p, n, 0);
	if (r <= 0)
	  {
	    return false;
	  }
	p += r;
	n -= (std::size_t) r;
      }
    return true;
  }

  class domain_cache_driver
  {
    public:
      struct session
      {
	std::string name;
	int tool = -1;
	int inc = 0;
	std::string site;	// where its thread is parked ("" in its loop, between requests)
	std::string st = "free";
	client_session_context *ctx = nullptr;
	int tran = NULL_TRAN_INDEX;
	std::map<int, MOP> mop;	// class -> the workspace's MOP
	bool aut = false;	// handed over by the test's broker with KEEP_CONNECTION=AUTO (it yields)
	std::string blob;	// the driver session its connect reply gave
	std::string ender;	// the thread that ends it: its own, or x when it expired
      };

      explicit domain_cache_driver (const model_path::path &p)
	: m_path (p)
	, m_ns (std::stoi (p.constant ("NS")))
	, m_nc (std::stoi (p.constant ("NC")))
	, m_w (new model_path::actor ("w"))
	, m_x (new model_path::actor ("x"))
      {
	m_w->post ([this] { m_w_entry = claim_server_entry (); });
	m_x->post ([this] { m_x_entry = claim_server_entry (); });
	m_ok = cubconn::adoption::start (database ()) == NO_ERROR && setup ();
      }

      ~domain_cache_driver ()
      {
	// a transaction the path left prepared ends, on a session of its own: it holds its locks across restarts
	for (std::size_t k = 0; k < m_prepared.size (); k++)
	  {
	    session &ses = m_session[100 + (int) k];
	    ses.name = "s9_" + std::to_string (k);
	    std::string why, reply;
	    if (connect (ses, why))
	      {
		(void) serve (ses, request (CAS_FC_XA_END_TRAN).raw (m_prepared[k]).c (CCI_TRAN_ROLLBACK), nullptr, reply, why);
	      }
	  }
	model_path::scheduler::instance ().uninstall ();
	for (auto &kv : m_session)
	  {
	    if (kv.second.tool >= 0)
	      {
		close (kv.second.tool);
	      }
	  }
	for (auto &kv : m_channel)
	  {
	    close (kv.second);
	  }
	if (m_listen >= 0)
	  {
	    close (m_listen);
	  }
	cubconn::adoption::stop ();
	m_w.reset ();
	m_x.reset ();
	for (THREAD_ENTRY *e : { m_w_entry, m_x_entry })
	  {
	    if (e != nullptr)
	      {
		e->tran_index = NULL_TRAN_INDEX;
		e->m_status = cubthread::entry::status::TS_DEAD;
	      }
	  }
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (!m_ok)
	  {
	    why = " the server's sessions or the test's classes could not be set up:" + m_setup;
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

      static std::string adoption_socket ()
      {
	const char *tmp = envvar_get ("TMP");
	return std::string (tmp != nullptr && tmp[0] != '\0' ? tmp : "/tmp") + "/" + envvar_prefix () + "_adopt_"
	       + database ();
      }

      // a thin csql's direct session: DIRECT_CONNECT, DIRECT_ACCEPT, the connect reply
      bool connect (session &ses, std::string &why)
      {
	{
	  std::lock_guard<std::mutex> lock (g_names_mutex);
	  g_session_names.push_back (ses.name);
	}
	const std::string path = adoption_socket ();
	struct sockaddr_un addr;
	memset (&addr, 0, sizeof (addr));
	addr.sun_family = AF_UNIX;
	strncpy (addr.sun_path, path.c_str (), sizeof (addr.sun_path) - 1);
	ses.tool = socket (AF_UNIX, SOCK_STREAM, 0);
	if (ses.tool < 0 || ::connect (ses.tool, (struct sockaddr *) &addr, sizeof (addr)) != 0)
	  {
	    why = " no connection to " + path;
	    return false;
	  }
	cubconn::adoption::direct_connect_body body;
	memset (&body, 0, sizeof (body));
	body.client_type = (unsigned char) DB_CLIENT_TYPE_CSQL;
	memcpy (body.driver_header, "CUBRK", 5);
	body.driver_header[5] = (char) CAS_CLIENT_CCI;
	body.driver_header[6] = (char) (CAS_PROTO_INDICATOR | CURRENT_PROTOCOL);
	body.driver_header[7] = (char) (BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT);
	strncpy (body.db_info, database (), SRV_CON_DBNAME_SIZE - 1);
	strncpy (body.db_info + SRV_CON_DBNAME_SIZE, "dba", SRV_CON_DBUSER_SIZE - 1);
	strncpy (body.db_info + SRV_CON_DBNAME_SIZE + SRV_CON_DBUSER_SIZE + SRV_CON_DBPASSWD_SIZE, "thin_csql",
		 SRV_CON_URL_SIZE - 1);
	cubconn::adoption::msg_header accept;
	char head[8];
	char reply[CAS_CONNECTION_REPLY_SIZE];
	if (!send_frame (ses.tool, cubconn::adoption::msg_op::DIRECT_CONNECT, &body, sizeof (body))
	    || !read_exact (ses.tool, &accept, sizeof (accept)) || accept.op != (unsigned int) cubconn::adoption::msg_op::DIRECT_ACCEPT
	    || !read_exact (ses.tool, head, 8) || !read_exact (ses.tool, reply, sizeof (reply)))
	  {
	    why = " the session " + ses.name + " was not made";
	    return false;
	  }
	return true;
      }

      // the channel's next frame of op (or a HANDOFF_REJECT); what the server pushes in between is read and left
      static bool channel_reply (int ch, cubconn::adoption::msg_op op, std::string &body,
				 cubconn::adoption::msg_op *got = nullptr)
      {
	for (int n = 0; n < 64; n++)
	  {
	    cubconn::adoption::msg_header h;
	    if (!read_exact (ch, &h, sizeof (h)))
	      {
		return false;
	      }
	    body.assign (h.length, '\0');
	    if (h.length > 0 && !read_exact (ch, &body[0], h.length))
	      {
		return false;
	      }
	    const cubconn::adoption::msg_op o = (cubconn::adoption::msg_op) h.op;
	    if (o == op || o == cubconn::adoption::msg_op::HANDOFF_REJECT)
	      {
		if (got != nullptr)
		  {
		    *got = o;
		  }
		return true;
	      }
	  }
	return false;
      }

      // the broker of a slot (each slot its own): its channel, HELLO, RESYNC
      int channel (int s)
      {
	auto it = m_channel.find (s);
	if (it != m_channel.end ())
	  {
	    return it->second;
	  }
	const std::string path = adoption_socket ();
	struct sockaddr_un addr;
	memset (&addr, 0, sizeof (addr));
	addr.sun_family = AF_UNIX;
	strncpy (addr.sun_path, path.c_str (), sizeof (addr.sun_path) - 1);
	int ch = socket (AF_UNIX, SOCK_STREAM, 0);
	cubconn::adoption::hello_body hello;
	memset (&hello, 0, sizeof (hello));
	hello.proto_version = cubconn::adoption::PROTO_VERSION;
	snprintf (hello.broker_name, sizeof (hello.broker_name), "dcb%d", s);
	std::string body;
	if (ch < 0 || ::connect (ch, (struct sockaddr *) &addr, sizeof (addr)) != 0
	    || !send_frame (ch, cubconn::adoption::msg_op::HELLO, &hello, sizeof (hello))
	    || !channel_reply (ch, cubconn::adoption::msg_op::HELLO_ACK, body)
	    || !send_frame (ch, cubconn::adoption::msg_op::RESYNC, nullptr, 0)
	    || !channel_reply (ch, cubconn::adoption::msg_op::RESYNC_REPLY, body))
	  {
	    if (ch >= 0)
	      {
		close (ch);
	      }
	    return -1;
	  }
	m_channel[s] = ch;
	return ch;
      }

      // a driver connects to the slot's broker, which hands the connection over with KEEP_CONNECTION=AUTO (as
      // brd_dispatch_job does); a resume presents the driver session it was given
      bool handoff (int s, session &ses, bool resume, std::string &why)
      {
	const int ch = channel (s);
	if (ch < 0)
	  {
	    why = " no broker channel";
	    return false;
	  }
	if (m_listen < 0)
	  {
	    struct sockaddr_in a;
	    socklen_t len = sizeof (a);
	    int on = 1;
	    m_listen = socket (AF_INET, SOCK_STREAM, 0);
	    (void) setsockopt (m_listen, SOL_SOCKET, SO_REUSEADDR, &on, sizeof (on));
	    memset (&a, 0, sizeof (a));
	    a.sin_family = AF_INET;
	    a.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	    if (bind (m_listen, (struct sockaddr *) &a, sizeof (a)) != 0 || listen (m_listen, 8) != 0
		|| getsockname (m_listen, (struct sockaddr *) &a, &len) != 0)
	      {
		why = " no listener";
		return false;
	      }
	    m_port = ntohs (a.sin_port);
	  }
	struct sockaddr_in a;
	memset (&a, 0, sizeof (a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	a.sin_port = htons ((unsigned short) m_port);
	ses.tool = socket (AF_INET, SOCK_STREAM, 0);
	int server_end = -1;
	if (::connect (ses.tool, (struct sockaddr *) &a, sizeof (a)) != 0 || (server_end = accept (m_listen, NULL, NULL)) < 0)
	  {
	    why = " the driver could not connect";
	    return false;
	  }
	struct sockaddr_in local;
	socklen_t len = sizeof (local);
	(void) getsockname (ses.tool, (struct sockaddr *) &local, &len);

	cubconn::adoption::handoff_body body;
	memset (&body, 0, sizeof (body));
	body.client_ip = htonl (INADDR_LOOPBACK);
	body.client_port = (std::uint16_t) ntohs (local.sin_port);
	body.access_mode = (std::uint8_t) READ_WRITE_ACCESS_MODE;
	body.broker_info[BROKER_INFO_DBMS_TYPE] = CAS_DBMS_CUBRID;
	body.broker_info[BROKER_INFO_KEEP_CONNECTION] = CAS_KEEP_CONNECTION_ON;
	body.broker_info[BROKER_INFO_STATEMENT_POOLING] = CAS_STATEMENT_POOLING_ON;
	memcpy (body.driver_header, "CUBRK", 5);
	body.driver_header[5] = (char) CAS_CLIENT_CCI;
	body.driver_header[6] = (char) (CAS_PROTO_INDICATOR | CURRENT_PROTOCOL);
	body.driver_header[7] = (char) (BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT);
	strncpy (body.db_info, database (), SRV_CON_DBNAME_SIZE - 1);
	strncpy (body.db_info + SRV_CON_DBNAME_SIZE, "dba", SRV_CON_DBUSER_SIZE - 1);
	body.keep_con_auto = 1;
	if (resume && ses.blob.size () == DRIVER_SESSION_SIZE)
	  {
	    memcpy (body.db_info + SRV_CON_DBNAME_SIZE + SRV_CON_DBUSER_SIZE + SRV_CON_DBPASSWD_SIZE + SRV_CON_URL_SIZE,
		    ses.blob.data (), DRIVER_SESSION_SIZE);
	  }
	body.config.seq = (std::uint64_t) ++m_job_id;
	body.token = (std::uint32_t) m_job_id;	// the token a broker draws: none of this test broker's sessions has it
	body.config.session_timeout = 300;
	body.config.max_string_length = -1;
	body.config.max_prepared_stmt_count = 2000;
	body.config.trigger_action_flag = 1;
	body.config.statement_pooling = 1;
	{
	  std::lock_guard<std::mutex> lock (g_names_mutex);
	  g_session_names.push_back (ses.name);
	}
	cubconn::adoption::msg_header header;
	header.magic = cubconn::adoption::PROTO_MAGIC;
	header.op = (std::uint32_t) cubconn::adoption::msg_op::HANDOFF;
	header.length = sizeof (body);
	struct iovec iov[2] = { { &header, sizeof (header) }, { &body, sizeof (body) } };
	char control[CMSG_SPACE (sizeof (int))];
	memset (control, 0, sizeof (control));
	struct msghdr msg;
	memset (&msg, 0, sizeof (msg));
	msg.msg_iov = iov;
	msg.msg_iovlen = 2;
	msg.msg_control = control;
	msg.msg_controllen = sizeof (control);
	struct cmsghdr *cmsg = CMSG_FIRSTHDR (&msg);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN (sizeof (int));
	memcpy (CMSG_DATA (cmsg), &server_end, sizeof (int));
	const bool sent = sendmsg (ch, &msg, MSG_NOSIGNAL) == (ssize_t) (sizeof (header) + sizeof (body));
	close (server_end);
	std::string ack;
	cubconn::adoption::msg_op got;
	if (!sent || !channel_reply (ch, cubconn::adoption::msg_op::HANDOFF_ACK, ack, &got)
	    || got != cubconn::adoption::msg_op::HANDOFF_ACK)
	  {
	    why = " the server did not take the handoff of " + ses.name;
	    return false;
	  }
	// the connect reply: CAS info, then the CAS pid, broker info, slot and the driver session
	char head[8];
	uint32_t n;
	if (!read_exact (ses.tool, head, 8))
	  {
	    why = " the session " + ses.name + " wrote no connect reply";
	    return false;
	  }
	memcpy (&n, head, 4);
	std::string reply (ntohl (n), '\0');
	if (!reply.empty () && !read_exact (ses.tool, &reply[0], reply.size ()))
	  {
	    why = " the session " + ses.name + " wrote a short connect reply";
	    return false;
	  }
	const std::size_t at_blob = CAS_PID_SIZE + cubconn::adoption::DRIVER_BROKER_INFO_SIZE + CAS_PID_SIZE;
	if (reply.size () < at_blob + DRIVER_SESSION_SIZE)
	  {
	    why = " the session " + ses.name + " was refused";
	    return false;
	  }
	ses.blob = reply.substr (at_blob, DRIVER_SESSION_SIZE);
	return true;
      }

      // whether this session of the slot yields before the slot's next session begins
      bool yields (std::size_t i, int s) const
      {
	for (std::size_t k = i + 1; k < m_path.steps.size (); k++)
	  {
	    const std::string &a = m_path.steps[k].action;
	    if ((a == "Yield" || a == "Begin") && changed (k, a == "Yield" ? "st" : "inc") == s)
	      {
		return a == "Yield";
	      }
	  }
	return false;
      }

      // one request of the session's tool, served by its thread; work, when given, runs on that thread while it is
      // parked at the request's start. Returns the reply's body.
      bool serve (session &ses, const request &rq, std::function<void ()> work, std::string &reply, std::string &why)
      {
	std::string frame;
	put_be32 (frame, (int) rq.body.size ());
	frame.append ("\xff\xff\xff\xff", 4);
	frame += rq.body;
	if (send (ses.tool, frame.data (), frame.size (), MSG_NOSIGNAL) != (ssize_t) frame.size ())
	  {
	    why = " the request could not be written";
	    return false;
	  }
	ses.site = sched ().site_of (ses.name, std::chrono::seconds (30));
	if (ses.site != "cancel.req.begun")
	  {
	    why = " the session " + ses.name + " went to " + (ses.site.empty () ? std::string ("no site") : ses.site)
		  + ", not to cancel.req.begun";
	    return false;
	  }
	if (work)
	  {
	    (void) sched ().inject (ses.name, work);
	  }
	ses.site = sched ().advance (ses.name, std::chrono::milliseconds (0));	// the reply; the loop reads on
	char head[8];
	uint32_t n;
	if (!read_exact (ses.tool, head, 8))
	  {
	    why = " the session " + ses.name + " wrote no reply";
	    return false;
	  }
	memcpy (&n, head, 4);
	reply.assign (ntohl (n), '\0');
	return reply.empty () || read_exact (ses.tool, &reply[0], reply.size ());
      }

      // the tables dc1 .. dc<NC>, made by a session of the test that ends before the path; their class OIDs
      bool setup ()
      {
	session &ses = m_setup_session;
	ses.name = "s0_0";
	std::string why, reply;
	std::string ddl;
	for (int c = 1; c <= m_nc; c++)
	  {
	    ddl += "drop table if exists dc" + std::to_string (c) + "; create table dc" + std::to_string (c) + " (a int); ";
	  }
	if (!connect (ses, why) || !serve (ses, csql (ddl, CAS_CSQL_FLAG_AUTO_COMMIT), nullptr, reply, why))
	  {
	    m_setup = why;
	    return false;
	  }
	m_oid.assign (m_nc + 1, OID ());
	for (int c = 1; c <= m_nc; c++)
	  {
	    OID *oid = &m_oid[c];
	    OID_SET_NULL (oid);
	    const std::string name = "dc" + std::to_string (c);
	    if (!serve (ses, request (CAS_FC_GET_DB_VERSION).c (1), [oid, name] ()
	    {
	      MOP mop = db_find_class (name.c_str ());
	      if (mop != NULL)
		{
		  *oid = *WS_OID (mop);
		}
	      }, reply, why) || OID_ISNULL (oid))
	      {
		m_setup = " no class " + name + why;
		return false;
	      }
	  }
	for (int c = 1; c <= m_nc; c++)
	  {
	    if (bridge_tp_process_oid_node (&m_oid[c]))
	      {
		m_setup = " the process lists have a node of dc" + std::to_string (c) + " by its OID before the path";
		return false;
	      }
	  }
	// the setup session ends to its last site
	(void) shutdown (ses.tool, SHUT_RDWR);
	for (int hop = 0; hop < 8; hop++)
	  {
	    if (sched ().advance (ses.name, std::chrono::seconds (10)).empty ())
	      {
		break;
	      }
	  }
	close (ses.tool);
	ses.tool = -1;
	return true;
      }

      // the elements of a model function written a:b, empty ones (an empty set) kept in their place
      static std::vector<std::string> fields (const std::string &v)
      {
	std::vector<std::string> out (1);
	for (char ch : v)
	  {
	    if (ch == ':')
	      {
		out.emplace_back ();
	      }
	    else
	      {
		out.back () += ch;
	      }
	  }
	return out;
      }

      int el (const std::map<std::string, std::string> &s, const char *name, int k) const
      {
	const std::vector<std::string> v = fields (s.at (name));
	if (k < 1 || k > (int) v.size ())
	  {
	    return 0;
	  }
	return std::atoi (v[k - 1].c_str ());
      }

      std::string els (const std::map<std::string, std::string> &s, const char *name, int k) const
      {
	const std::vector<std::string> v = fields (s.at (name));
	return k >= 1 && k <= (int) v.size () ? v[k - 1] : std::string ();
      }

      // the slot whose element of the function differs from the state before
      int changed (std::size_t i, const char *name) const
      {
	// a trailing empty element (an empty set) is not in the split
	const std::vector<std::string> a = fields (m_path.steps[i - 1].state.at (name));
	const std::vector<std::string> b = fields (m_path.steps[i].state.at (name));
	for (std::size_t k = 0; k < a.size () || k < b.size (); k++)
	  {
	    if ((k < a.size () ? a[k] : std::string ()) != (k < b.size () ? b[k] : std::string ()))
	      {
		return (int) k + 1;
	      }
	  }
	return 0;
      }

      // the (slot, class) of a nested function written flat (slot major), changed at step i
      bool changed_pair (std::size_t i, const char *name, int &s, int &c) const
      {
	const int k = changed (i, name);
	if (k == 0)
	  {
	    return false;
	  }
	s = (k - 1) / m_nc + 1;
	c = (k - 1) % m_nc + 1;
	return true;
      }

      // parked: lets the session go and takes its next park; running (since the reply of its last request): waits
      // for its park, which the shutdown or the yield may have made before this call, and lets it go from none
      bool session_to (session &ses, const char *until, const char *what, std::string &why, bool running = false)
      {
	ses.site = running ? sched ().site_of (ses.name, std::chrono::seconds (30))
		   : sched ().advance (ses.name, std::chrono::seconds (30));
	if (ses.site != until)
	  {
	    why = " the session " + ses.name + " went to " + (ses.site.empty () ? std::string ("no site") : ses.site) + " to "
		  + what + ", not to " + until;
	    return false;
	  }
	return true;
      }

      bool take (std::size_t i, std::string &why)
      {
	const std::string &a = m_path.steps[i].action;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	std::string reply;

	if (a == "Begin")
	  {
	    const int s = changed (i, "inc");
	    session &ses = m_session[s];
	    ses.inc++;
	    ses.name = "s" + std::to_string (s) + "_" + std::to_string (ses.inc);
	    ses.mop.clear ();
	    ses.aut = yields (i, s);
	    ses.ender = ses.name;
	    if (!(ses.aut ? handoff (s, ses, false, why) : connect (ses, why)))
	      {
		return false;
	      }
	    // its context and its transaction, read on its own thread
	    session *sp = &ses;
	    if (!serve (ses, request (CAS_FC_GET_DB_VERSION).c (1), [sp] ()
	    {
	      sp->ctx = csc_current ();
	      sp->tran = tm_Tran_index;
	      }, reply, why))
	      {
		return false;
	      }
	    ses.st = "run";
	    return true;
	  }
	if (a == "Mop")
	  {
	    int s, c;
	    if (!changed_pair (i, "maddr", s, c))
	      {
		why = " no MOP in the step";
		return false;
	      }
	    session &ses = m_session[s];
	    const std::string name = "dc" + std::to_string (c);
	    MOP *slot = &ses.mop[c];
	    return serve (ses, request (CAS_FC_GET_DB_VERSION).c (1), [slot, name] { *slot = db_find_class (name.c_str ()); },
			  reply, why)
		   && (*slot != NULL || (why = " the session found no class " + name, false));
	  }
	if (a == "ResolveSess" || a == "ResolveProc" || a == "ResolveOom")
	  {
	    // the session and class: the ones whose srefs, lists or process node the step changes; else (a domain
	    // found again) a session that has a node of a class, else one that has a MOP
	    int s = 0, c = 0;
	    const int sr = changed (i, "srefs");
	    if (sr != 0)
	      {
		s = sr;
		const std::vector<std::string> a = model_path::split (els (m_path.steps[i - 1].state, "srefs", sr), ',');
		const std::vector<std::string> b = model_path::split (els (to, "srefs", sr), ',');
		for (const std::string &x : b)
		  {
		    if (std::find (a.begin (), a.end (), x) == a.end ())
		      {
			c = std::atoi (x.c_str ());
		      }
		  }
	      }
	    if (c == 0 && !changed_pair (i, "sl", s, c))
	      {
		s = 0;
		const std::string &pm = to.at ("pm");
		if (pm != m_path.steps[i - 1].state.at ("pm") && pm.rfind ("{'c': ") != std::string::npos)
		  {
		    const std::size_t at = pm.rfind ("{'c': ");
		    c = std::atoi (pm.c_str () + at + 6);
		    s = std::atoi (pm.c_str () + pm.find ("'s': ", at) + 5);
		  }
	      }
	    for (int ps = 1; s == 0 && ps <= m_ns; ps++)
	      {
		for (int pc = 1; pc <= m_nc; pc++)
		  {
		    if (m_session[ps].st == "run" && m_session[ps].mop.count (pc) != 0
			&& (c == 0 || el (to, "sl", (ps - 1) * m_nc + pc) > 0))
		      {
			s = ps;
			c = pc;
		      }
		  }
	      }
	    if (s == 0)
	      {
		why = " no session resolves in the step";
		return false;
	      }
	    session &ses = m_session[s];
	    if (ses.tool < 0 || ses.mop.count (c) == 0)
	      {
		why = " the session of slot " + std::to_string (s) + " has no connection or no MOP of class " + std::to_string (c);
		return false;
	      }
	    MOP mop = ses.mop[c];
	    const int before = ses.ctx != nullptr ? bridge_tp_session_nodes (ses.ctx, mop) : 0;
	    if (!serve (ses, request (CAS_FC_GET_DB_VERSION).c (1), [mop] ()
	    {
	      TP_DOMAIN *d = tp_domain_construct (DB_TYPE_OBJECT, mop, 0, 0, NULL);
	      if (d != NULL)
		{
		  (void) tp_domain_cache (d);
		}
	      }, reply, why))
	      {
		return false;
	      }
	    // a trace reject's event: whether this resolution made a node
	    const auto ev = to.find ("ev_ins");
	    const bool inserted = ses.ctx != nullptr && bridge_tp_session_nodes (ses.ctx, mop) > before;
	    if (ev != to.end () && inserted != (ev->second == "1"))
	      {
		why = std::string (" the session's resolution ") + (inserted ? "made a node" : "found its node") + " in the code";
		return false;
	      }
	    return true;
	  }
	if (a == "FindOid")
	  {
	    int c = 0;
	    const std::vector<std::string> before = model_path::split (m_path.steps[i - 1].state.at ("po"), ':');
	    const std::vector<std::string> after = model_path::split (to.at ("po"), ':');
	    for (const std::string &x : after)
	      {
		if (std::find (before.begin (), before.end (), x) == before.end ())
		  {
		    c = std::atoi (x.c_str ());
		  }
	      }
	    if (c == 0 && !after.empty ())
	      {
		c = std::atoi (after.back ().c_str ());
	      }
	    OID *oid = &m_oid[c == 0 ? 1 : c];
	    auto find = [oid] ()
	    {
	      // tp_domain_find_object by the class OID, and the OID-only domain cached when there is none
	      if (tp_domain_find_object (DB_TYPE_OBJECT, oid, NULL, false) == NULL)
		{
		  TP_DOMAIN *d = tp_domain_construct (DB_TYPE_OBJECT, NULL, 0, 0, NULL);
		  if (d != NULL)
		    {
		      d->class_oid = *oid;
		      (void) tp_domain_cache (d);
		    }
		}
	    };
	    m_w->post (find);
	    return true;
	  }
	if (a == "Tran")
	  {
	    const int s = changed (i, "tran");
	    session &ses = m_session[s];
	    const std::string x = els (to, "tran", s);
	    if (x == "active")
	      {
		return serve (ses, csql ("insert into dc1 values (1);", 0), nullptr, reply, why);
	      }
	    if (x == "none")
	      {
		return serve (ses, csql ("rollback;", 0), nullptr, reply, why);
	      }
	    // prepared: a transaction with work, prepared by the XA request
	    std::string xid;
	    put_be32 (xid, 1);
	    put_be32 (xid, 4);
	    put_be32 (xid, 2);
	    xid += "dc" + std::to_string (s) + std::to_string (ses.inc) + "bq";
	    if (!serve (ses, csql ("insert into dc1 values (2);", 0), nullptr, reply, why)
		|| !serve (ses, request (CAS_FC_XA_PREPARE).raw (xid), nullptr, reply, why))
	      {
		return false;
	      }
	    uint32_t r[2] = { 0, 0 };
	    memcpy (r, reply.data (), std::min<std::size_t> (reply.size (), 8));
	    if ((int) ntohl (r[0]) < 0)
	      {
		why = " the XA prepare failed: " + std::to_string ((int) ntohl (r[0])) + " " + std::to_string ((int) ntohl (r[1]));
		return false;
	      }
	    m_prepared.push_back (xid);
	    return true;
	  }
	if (a == "EndRollback")
	  {
	    const int s = changed (i, "st");
	    session &ses = m_session[s];
	    (void) shutdown (ses.tool, SHUT_RDWR);
	    if (!session_to (ses, "drv.sess.conn_freed", "end with its connection", why, true))
	      {
		return false;
	      }
	    ses.st = "end1";
	    return true;
	  }
	if (a == "Yield")
	  {
	    // a handoff to the full server is refused: the idle session yields, keeps its context for its driver's
	    // next connection, and its thread ends with the connection
	    const int s = changed (i, "st");
	    session &ses = m_session[s];
	    struct sockaddr_in local;
	    socklen_t len = sizeof (local);
	    (void) getsockname (ses.tool, (struct sockaddr *) &local, &len);
	    bool yielded = false;
	    for (int tries = 0; tries < 50
		 && !(yielded = cubconn::adoption::bridge_adoption_yield_idle (ntohs (local.sin_port))); tries++)
	      {
		usleep (20 * 1000);
	      }
	    if (!yielded)
	      {
		why = " the session " + ses.name + " did not yield";
		return false;
	      }
	    if (!session_to (ses, "drv.sess.conn_freed", "leave its connection", why, true))
	      {
		return false;
	      }
	    for (int hop = 0; hop < 4 && !ses.site.empty (); hop++)
	      {
		ses.site = sched ().advance (ses.name, std::chrono::seconds (10));
		if (ses.site == "dc.ws.final")
		  {
		    why = " the yielded session ended: its workspace went";
		    return false;
		  }
	      }
	    close (ses.tool);
	    ses.tool = -1;
	    ses.st = "kept";
	    return true;
	  }
	if (a == "Resume")
	  {
	    // its driver's next connection claims it, on another thread, in the context it kept
	    const int s = changed (i, "st");
	    session &ses = m_session[s];
	    client_session_context *kept = ses.ctx;
	    if (!handoff (s, ses, true, why))
	      {
		return false;
	      }
	    session *sp = &ses;
	    if (!serve (ses, request (CAS_FC_GET_DB_VERSION).c (1), [sp] ()
	    {
	      sp->ctx = csc_current ();
	      sp->tran = tm_Tran_index;
	      }, reply, why))
	      {
		return false;
	      }
	    if (ses.ctx != kept)
	      {
		why = " the resumed session runs in another context than the one it kept";
		return false;
	      }
	    ses.st = "run";
	    return true;
	  }
	if (a == "Expire")
	  {
	    // nobody claims it within session_state_timeout (1 s here): the expiry thread x ends it, to its teardown
	    const int s = changed (i, "st");
	    session &ses = m_session[s];
	    usleep (1200 * 1000);
	    THREAD_ENTRY *e = m_x_entry;
	    const std::string site = m_x->post ([e] { (void) bridge_session_remove_expired_sessions (e); });
	    if (site != "dc.ws.final")
	      {
		why = " the expiry went to " + site + ", not to the session's teardown";
		return false;
	      }
	    ses.ender = "x";
	    ses.site = site;
	    ses.st = "end1";
	    return true;
	  }
	if ((a == "WsFinal" || a == "FreeLists") && m_session[changed (i, "st")].ender == "x")
	  {
	    // the expiry thread: at the teardown since Expire (it ran ws_final), then the lists
	    session &ses = m_session[changed (i, "st")];
	    if (a == "WsFinal")
	      {
		ses.st = "end2";
		return true;
	      }
	    const std::string site = sched ().advance ("x");
	    if (site != "dc.lists.freed")
	      {
		why = " the expiry went to " + site + ", not to dc.lists.freed";
		return false;
	      }
	    (void) sched ().advance ("x");	// the round's end
	    ses.ctx = nullptr;
	    ses.mop.clear ();
	    ses.st = "free";
	    ses.ender.clear ();
	    return true;
	  }
	if (a == "WsFinal" || a == "FreeListsEarly")
	  {
	    const int s = a == "WsFinal" ? changed (i, "ws") : changed (i, "sfreed");
	    session &ses = m_session[s];
	    const char *until = a == "WsFinal" ? "dc.ws.final" : "dc.lists.freed";
	    if (!session_to (ses, until, a == "WsFinal" ? "free its workspace" : "free its lists", why))
	      {
		return false;
	      }
	    ses.st = a == "WsFinal" ? "end2" : ses.st;
	    return true;
	  }
	if (a == "FreeLists")
	  {
	    const int s = changed (i, "st");
	    session &ses = m_session[s];
	    if (!session_to (ses, "dc.lists.freed", "free its lists", why))
	      {
		return false;
	      }
	    (void) sched ().advance (ses.name, std::chrono::milliseconds (300));	// the thread ends
	    close (ses.tool);
	    ses.tool = -1;
	    ses.ctx = nullptr;
	    ses.mop.clear ();
	    ses.st = "free";
	    return true;
	  }
	if (a == "EndLeave")
	  {
	    // the thread leaves without its end (the planted gc_teardown): the session's thread is gone
	    const int s = changed (i, "st");
	    session &ses = m_session[s];
	    (void) shutdown (ses.tool, SHUT_RDWR);
	    // running: its first park is waited for (session_to), each next one is let go from the last
	    ses.site = sched ().site_of (ses.name, std::chrono::seconds (10));
	    for (int hop = 0; hop < 4 && !ses.site.empty (); hop++)
	      {
		if (ses.site == "dc.ws.final")
		  {
		    why = " the session ended with its connection: its workspace went with it";
		    return false;
		  }
		ses.site = sched ().advance (ses.name, std::chrono::seconds (10));
	      }
	    ses.st = "free";
	    ses.ctx = nullptr;
	    return true;
	  }
	why = " no driver step for action " + a;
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
	int pm = 0;
	for (int c = 1; c <= m_nc; c++)
	  {
	    pm += bridge_tp_process_mop_nodes (&m_oid[c]);
	  }
	if (differ ("pm (process nodes with a MOP)", std::to_string (pm),
		    std::to_string ((int) std::count (model.at ("pm").begin (), model.at ("pm").end (), '{')),
		    why))
	  {
	    return false;
	  }
	for (int c = 1; c <= m_nc; c++)
	  {
	    const std::vector<std::string> po = model_path::split (model.at ("po"), ':');
	    const bool in_po = std::find (po.begin (), po.end (), std::to_string (c)) != po.end ();
	    if (differ ("po[" + std::to_string (c) + "]", bridge_tp_process_oid_node (&m_oid[c]) ? "TRUE" : "FALSE",
			in_po ? "TRUE" : "FALSE", why))
	      {
		why += " (class OIDs";
		for (int k = 1; k <= m_nc; k++)
		  {
		    why += " " + std::to_string (m_oid[k].volid) + "|" + std::to_string (m_oid[k].pageid) + "|"
			   + std::to_string (m_oid[k].slotid);
		  }
		why += ")";
		return false;
	      }
	  }
	for (int s = 1; s <= m_ns; s++)
	  {
	    session &ses = m_session[s];
	    if (differ ("st[" + std::to_string (s) + "]", ses.st, els (model, "st", s), why))
	      {
		return false;
	      }
	    for (int c = 1; c <= m_nc; c++)
	      {
		// a slot with no live session: lists no session owns are the model's slot 1 (its L)
		const int code = ses.ctx != nullptr && ses.st != "free" && ses.mop.count (c) != 0
				 ? bridge_tp_session_nodes (ses.ctx, ses.mop[c])
				 : (ses.ctx == nullptr || ses.st == "free") && s == 1 ? bridge_tp_unowned_nodes (&m_oid[c]) : 0;
		if (differ ("sl[" + std::to_string (s) + "][" + std::to_string (c) + "]", std::to_string (code),
			    std::to_string (el (model, "sl", (s - 1) * m_nc + c)), why))
		  {
		    return false;
		  }
	      }
	    if (ses.tran != NULL_TRAN_INDEX && ses.st != "free" && ses.st != "kept" && ses.ender != "x")
	      {
		LOG_TDES *tdes = LOG_FIND_TDES (ses.tran);
		const std::string code = tdes == NULL ? "none" : tdes->state == TRAN_UNACTIVE_2PC_PREPARE ? "xa"
					 : (tdes->state == TRAN_ACTIVE && !LSA_ISNULL (&tdes->tail_lsa)) ? "active" : "none";
		if (differ ("tran[" + std::to_string (s) + "]", code, els (model, "tran", s), why))
		  {
		    return false;
		  }
	      }
	  }
	return true;
      }

      const model_path::path &m_path;
      const int m_ns, m_nc;
      std::unique_ptr<model_path::actor> m_w, m_x;
      THREAD_ENTRY *m_w_entry = nullptr, *m_x_entry = nullptr;
      std::map<int, int> m_channel;	// slot -> the channel of its broker (dcb<slot>)
      int m_listen = -1, m_port = 0;
      bool m_ok = false;
      int m_job_id = 0;
      std::string m_setup;
      session m_setup_session;
      std::map<int, session> m_session;
      std::vector<OID> m_oid;
      std::vector<std::string> m_prepared;	// the XIDs of the transactions the path prepared
  };
}

TEST (DomainCachePath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  signal (SIGPIPE, SIG_IGN);
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ();
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed;
  {
    domain_cache_driver d (p);
    followed = d.follow (why);
    if (followed < p.steps.size () && getenv ("MODEL_PATH_TRACE") != NULL)
      {
	std::cerr << p.cfg << ": left at step " << p.steps[followed].n << " (" << p.steps[followed].action << "):" << why
		  << std::endl;
      }
  }
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);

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
      std::cerr << "usage: test_domain_cache_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  const char *dbs = getenv ("CUBRID_DATABASES");
  static std::string tmp = std::string (dbs != nullptr ? dbs : ".") + "/t";
  (void) mkdir (tmp.c_str (), 0700);
  setenv ("CUBRID_TMP", tmp.c_str (), 1);
  setenv ("CUBRID_UNIT_TEST_SESSION_STATE_TIMEOUT", "1", 1);
  return RUN_ALL_TESTS ();
}
