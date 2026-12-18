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
 * test_thin_cancel_paths.cpp - a session's requests against the cancels that name it, driven along the paths of
 *                              ThinCancel from the server's side
 *
 * The spec (tooling repository docs/tla/CBRD-27430-B5, ThinCancel.tla) and its refinement map (MAP.md) describe the
 * requests of a session (a thin csql's, or a driver's upload) and the cancels a second connection sends, against the
 * request bracket of cas_process_request () and handle_cancel (). This test boots the server in-process on a
 * database of its own, starts the adoption manager, and is the tool (test_thin_cancel_client_paths runs the tool's
 * code): a DIRECT_CONNECT on the adoption socket makes the session, whose thread serves the requests the test writes:
 *   s, the session's thread, parked at cancel.req.begun (SrvStart: the request's start, after its interrupt clear
 *      and registry_request_begin ()), cancel.partial.sent (SrvPartial, a CAS_CSQL_CHUNK_MORE frame, by the choice
 *      cancel.partial.now) and cancel.req.done (its work done, before registry_request_end ()); SrvFinishNormal and
 *      SrvFinishInterrupted let it write its reply, which tells the two apart (ER_INTERRUPTED);
 *   c<id>, the channel thread of a cancel's connection, parked at adopt.chan.recv with the CANCEL read:
 *      SrvHandleCancel is handle_cancel () and its CANCEL_REPLY;
 *   the tool: SendReq writes the request whose kind the path's SrvStart gives (plain: a csql request; init, data,
 *      end, abort: the upload's STREAM_INIT, STREAM_SEND_DATA, STREAM_END, STREAM_ABORT; other: GET_DB_VERSION),
 *      CancelSend, SpoofCancel and DriverCancel connect a cancel and write it (a wrong session id for the spoof),
 *      RecvPartial and RecvFinal read the frames, CancelEof closes the cancel's connection;
 *   Kill is another transaction's KILL QUERY: the interrupt xlogtb_kill_or_interrupt_tran sets on the session's
 *      transaction, set by the test at any moment.
 * After every step the code's state is compared with the model's: whether a request runs (srvState), whether the
 * upload stays open (upOpen), the transaction's interrupt (tranInt), and at SrvHandleCancel whether the cancel was
 * accepted.
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path and a reject path must be left by the code before the end. The same test fails on a build with
 *     the defect planted (the mutant's patch).
 */

#include "model_path.hpp"
#include "tla_tmp.hpp"

#include "adoption.hpp"
#include "boot_sr.h"
#include "connection_defs.h"
#include "connection_globals.h"
#include "critical_section.h"
#include "db_client_type.hpp"
#include "environment_variable.h"
#include "error_manager.h"
#include "log_impl.h"
#include "message_catalog.h"
#include "stream_client.h"
#include "stream_session.hpp"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"

#undef FREE
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wredundant-decls"
#include "cas_protocol.h"
#pragma GCC diagnostic pop

#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <atomic>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

extern void bridge_net_server_init (void);

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;
  constexpr int KIND_UPLOAD = 1, KIND_VERSION = 1;

  const char *database ()
  {
    const char *name = getenv ("THIN_CANCEL_PATHS_DB");
    return name != nullptr ? name : "tcpdb";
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

  // the upload the driver's requests write: it takes every chunk
  class sink : public stream_session
  {
    public:
      int receive_chunk (THREAD_ENTRY *, const char *, int) override
      {
	return NO_ERROR;
      }
      int finish (THREAD_ENTRY *, stream_result *result) override
      {
	result->count = 0;
	return NO_ERROR;
      }
      void abort (THREAD_ENTRY *) override
      {
      }
  };

  stream_session *make_sink (THREAD_ENTRY *, const char *, int, int *error_code)
  {
    *error_code = NO_ERROR;
    return new sink ();
  }

  int authorize (const char *, int)
  {
    return NO_ERROR;
  }

  void register_kinds ()
  {
    stream_kind_desc upload = { STREAM_UPLOAD, make_sink, NULL, false, KIND_VERSION };
    stream_kind_client_desc client = { true, authorize };
    // the library registers its own consumer (the internal LOB upload, CBRD-26929) under this number at load
    stream_kind_unit_test_forget (KIND_UPLOAD);
    stream_kind_client_unit_test_forget (KIND_UPLOAD);
    ASSERT_EQ (stream_kind_register (KIND_UPLOAD, upload), NO_ERROR);
    ASSERT_EQ (stream_kind_client_register (KIND_UPLOAD, client), NO_ERROR);
  }

  // the names the driver has ready for the session's thread and for the channel thread of each cancel
  std::mutex g_names_mutex;
  std::deque<std::string> g_session_names, g_channel_names;
  std::atomic<bool> g_partial_now (false);
  // a csql request's statements park after their interrupt clear only when a cancel must land after it
  std::atomic<bool> g_stmts_park (false);

  void on_step (const char *site)
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    if (model_path::scheduler::current ().empty ())
      {
	std::string name;
	{
	  std::lock_guard<std::mutex> lock (g_names_mutex);
	  std::deque<std::string> *names = strcmp (site, "drv.sess.start") == 0 ? &g_session_names
					   : strcmp (site, "adopt.chan.start") == 0 ? &g_channel_names : nullptr;
	  if (names == nullptr || names->empty ())
	    {
	      return;
	    }
	  name = names->front ();
	  names->pop_front ();
	}
	s.bind (name);
      }
    const std::string &name = model_path::scheduler::current ();
    if ((name == "s" && strncmp (site, "cancel.", 7) == 0
	 && (strcmp (site, "cancel.stmts.begun") != 0 || g_stmts_park.load ())) || (name[0] == 'c'
	     && strcmp (site, "adopt.chan.recv") == 0))
      {
	s.park (site);
      }
  }

  void put_be32 (std::string &out, int v)
  {
    const uint32_t n = htonl ((uint32_t) v);
    out.append ((const char *) &n, 4);
  }

  // a request of the CAS protocol: the function code and its arguments, each with its length
  struct request
  {
    std::string body;

    explicit request (int func_code)
    {
      body.push_back ((char) func_code);
    }
    request &raw (const char *data, int size)
    {
      put_be32 (body, size);
      body.append (data, (size_t) size);
      return *this;
    }
    request &i (int v)
    {
      const uint32_t n = htonl ((uint32_t) v);
      return raw ((const char *) &n, 4);
    }
    request &c (char v)
    {
      return raw (&v, 1);
    }
    request &s (const std::string &v)
    {
      return raw (v.data (), (int) v.size ());
    }
    request &z (const std::string &v)
    {
      return raw (v.c_str (), (int) v.size () + 1);
    }
  };

  bool send_frame (int fd, cubconn::adoption::msg_op op, const void *body, std::size_t length)
  {
    cubconn::adoption::msg_header header;
    header.magic = cubconn::adoption::PROTO_MAGIC;
    header.op = (unsigned int) op;
    header.length = (unsigned int) length;
    return send (fd, &header, sizeof (header), MSG_NOSIGNAL) == (ssize_t) sizeof (header)
	   && (length == 0 || send (fd, body, length, MSG_NOSIGNAL) == (ssize_t) length);
  }

  bool read_exact (int fd, void *buf, std::size_t n, int ms = 5000)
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

  std::string adoption_socket ()
  {
    const char *tmp = envvar_get ("TMP");
    return std::string (tmp != nullptr && tmp[0] != '\0' ? tmp : "/tmp") + "/" + envvar_prefix () + "_adopt_"
	   + database ();
  }

  int connect_adoption ()
  {
    const std::string path = adoption_socket ();
    struct sockaddr_un addr;
    memset (&addr, 0, sizeof (addr));
    addr.sun_family = AF_UNIX;
    strncpy (addr.sun_path, path.c_str (), sizeof (addr.sun_path) - 1);
    const int fd = socket (AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0 && ::connect (fd, (struct sockaddr *) &addr, sizeof (addr)) != 0)
      {
	close (fd);
	return -1;
      }
    return fd;
  }

  std::string unquote (const std::string &v)
  {
    return v.size () >= 2 && v.front () == '"' && v.back () == '"' ? v.substr (1, v.size () - 2) : v;
  }

  class thin_cancel_driver
  {
    public:
      explicit thin_cancel_driver (const model_path::path &p)
	: m_path (p)
	, m_mutant (unquote (p.constant ("Mutant")))
      {
	model_path::scheduler::instance ().set_choice ([] (const std::string &choice, const void *, bool computed)
	{
	  if (choice == "cancel.partial.now")
	    {
	      return g_partial_now.exchange (false) || computed;
	    }
	  return computed;
	});
	m_ok = cubconn::adoption::start (database ()) == NO_ERROR && connect_tool ();
      }

      ~thin_cancel_driver ()
      {
	model_path::scheduler::instance ().set_choice (nullptr);
	model_path::scheduler::instance ().uninstall ();
	for (auto &kv : m_cancel)
	  {
	    close (kv.second);
	  }
	if (m_tool >= 0)
	  {
	    close (m_tool);
	  }
	cubconn::adoption::stop ();
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (!m_ok)
	  {
	    why = " the adoption manager or the tool's session could not be set up:" + m_setup;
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

      // the tool's connection: DIRECT_CONNECT, DIRECT_ACCEPT, the connect reply; the session is then in its loop
      bool connect_tool ()
      {
	{
	  std::lock_guard<std::mutex> lock (g_names_mutex);
	  g_session_names.push_back ("s");
	}
	m_tool = connect_adoption ();
	if (m_tool < 0)
	  {
	    m_setup = " no connection to " + adoption_socket ();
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
	if (!send_frame (m_tool, cubconn::adoption::msg_op::DIRECT_CONNECT, &body, sizeof (body)))
	  {
	    m_setup = " DIRECT_CONNECT could not be sent";
	    return false;
	  }
	cubconn::adoption::msg_header accept;
	char head[8];
	char reply[CAS_CONNECTION_REPLY_SIZE];
	if (!read_exact (m_tool, &accept, sizeof (accept), 30000)
	    || accept.op != (unsigned int) cubconn::adoption::msg_op::DIRECT_ACCEPT
	    || !read_exact (m_tool, head, 8, 30000) || !read_exact (m_tool, reply, sizeof (reply), 30000))
	  {
	    m_setup = " no DIRECT_ACCEPT and connect reply";
	    return false;
	  }
	uint32_t n;
	memcpy (&n, reply, 4);
	m_token = ntohl (n);
	bool executing, upload;
	int tran;
	if (!cubconn::adoption::bridge_adoption_sole_session (&m_token_reg, &m_session_id, &tran, &executing, &upload)
	    || m_token_reg != m_token)
	  {
	    m_setup = " the session is not the registry's one";
	    return false;
	  }
	return true;
      }

      // the kind the path's next SrvStart gives the request, and whether the upload stays open after it
      void next_request (std::size_t i, std::string &kind, bool &stays_open) const
      {
	kind = "plain";
	stays_open = false;
	for (std::size_t k = i + 1; k < m_path.steps.size (); k++)
	  {
	    if (m_path.steps[k].action.compare (0, 8, "SrvStart") == 0)
	      {
		kind = m_path.steps[k].state.at ("srvKind");
		for (std::size_t e = k + 1; e < m_path.steps.size (); e++)
		  {
		    if (m_path.steps[e].action.compare (0, 15, "SrvFinishNormal") == 0
			|| m_path.steps[e].action == "SrvFinishInterrupted")
		      {
			stays_open = m_path.steps[e].state.at ("upOpen") == "TRUE";
			break;
		      }
		  }
		return;
	      }
	  }
      }

      // the step of the session that comes next after i: its start, a partial frame or its end
      std::string next_session_step (std::size_t i) const
      {
	for (std::size_t k = i + 1; k < m_path.steps.size (); k++)
	  {
	    const std::string &a = m_path.steps[k].action;
	    if (a.compare (0, 3, "Srv") == 0 && a.compare (0, 15, "SrvHandleCancel") != 0)
	      {
		return a;
	      }
	  }
	return "";
      }

      bool session_to (const char *until, const char *what, std::string &why)
      {
	m_s_site = sched ().advance ("s");
	if (m_s_site != until)
	  {
	    why = std::string (" the session went to ") + (m_s_site.empty () ? "no site" : m_s_site) + " to " + what
		  + ", not to " + until;
	    return false;
	  }
	return true;
      }

      // one reply frame the session wrote to the tool: its body
      bool read_reply (std::string &body)
      {
	char head[8];
	if (!read_exact (m_tool, head, 8))
	  {
	    return false;
	  }
	uint32_t n;
	memcpy (&n, head, 4);
	body.assign (ntohl (n), '\0');
	return body.empty () || read_exact (m_tool, &body[0], body.size ());
      }

      static int be32 (const std::string &body, std::size_t at)
      {
	uint32_t n = 0;
	if (at + 4 <= body.size ())
	  {
	    memcpy (&n, body.data () + at, 4);
	  }
	return (int) ntohl (n);
      }

      // the reply's error is code: a CAS error ([indicator < 0][code]), or a csql reply's error record
      // ([result][status][commit] chunks, a CAS_CSQL_CHUNK_LOG chunk starting with the code)
      static bool has_code (const std::string &body, int code)
      {
	if (be32 (body, 0) < 0)
	  {
	    return be32 (body, 4) == code;
	  }
	for (std::size_t at = 9; at + 5 <= body.size ();)
	  {
	    const char tag = body[at];
	    if (tag == CAS_CSQL_CHUNK_END || tag == CAS_CSQL_CHUNK_MORE)
	      {
		break;
	      }
	    const int length = be32 (body, at + 1);
	    if (tag == CAS_CSQL_CHUNK_LOG && be32 (body, at + 5) == code)
	      {
		return true;
	      }
	    at += 5 + (std::size_t) length;
	  }
	return false;
      }

      // a cancel on a connection of its own: the model's cancel id names its channel thread
      bool send_cancel (int cid, bool right_session, std::string &why)
      {
	{
	  std::lock_guard<std::mutex> lock (g_names_mutex);
	  g_channel_names.push_back ("c" + std::to_string (cid));
	}
	const int fd = connect_adoption ();
	cubconn::adoption::session_ref_body body;
	memset (&body, 0, sizeof (body));
	body.token = m_token;
	body.session_id = right_session ? m_session_id : m_session_id + 1;
	body.client_port = 0;
	body.has_session_id = 1;
	if (fd < 0 || !send_frame (fd, cubconn::adoption::msg_op::CANCEL, &body, sizeof (body)))
	  {
	    why = " the cancel could not be sent";
	    return false;
	  }
	m_cancel[cid] = fd;
	const std::string site = sched ().site_of ("c" + std::to_string (cid));
	if (site != "adopt.chan.recv")
	  {
	    why = " the cancel's channel went to " + (site.empty () ? std::string ("no site") : site) + ", not to adopt.chan.recv";
	    return false;
	  }
	return true;
      }

      static int field (const std::string &record, const char *name)
      {
	const std::string key = "'" + std::string (name) + "': ";
	const std::size_t at = record.find (key);
	return at == std::string::npos ? 0 : std::stoi (record.substr (at + key.size ()));
      }

      // the records of a model set of cancels {'sid': s, 'req': r, 'id': c}
      static std::vector<std::string> records (const std::string &set)
      {
	std::vector<std::string> out;
	for (std::size_t at = set.find ('{'); at != std::string::npos; at = set.find ('{', at + 1))
	  {
	    out.push_back (set.substr (at, set.find ('}', at) - at + 1));
	  }
	return out;
      }

      // the cancel a step put into cancelNet (added) or took from it
      std::string cancel_of (std::size_t i, bool added) const
      {
	const std::vector<std::string> before = records (m_path.steps[i - 1].state.at ("cancelNet"));
	const std::vector<std::string> after = records (m_path.steps[i].state.at ("cancelNet"));
	const std::vector<std::string> &from = added ? after : before;
	const std::vector<std::string> &other = added ? before : after;
	for (const std::string &r : from)
	  {
	    if (std::find (other.begin (), other.end (), r) == other.end ())
	      {
		return r;
	      }
	  }
	return "";
      }

      bool take (std::size_t i, std::string &why)
      {
	const std::string &action = m_path.steps[i].action;
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;

	if (action == "Sigint" || action == "CancelWakeSend" || action == "CancelWakeDrop" || action == "Hidden"
	    || action == "RecvFinal")
	  {
	    return true;	// the tool's own; RecvFinal's frame was read with the session's end
	  }
	if (action == "SendReq")
	  {
	    return true;	// in the wire: the session reads it at SrvStart
	  }
	if (action.compare (0, 8, "SrvStart") == 0)
	  {
	    std::string kind;
	    bool stays_open;
	    next_request (i - 1, kind, stays_open);
	    const std::string config ("\0\0\0\1", 4);
	    request rq = kind == "init" ? request (CAS_FC_STREAM_INIT).i (KIND_UPLOAD).s (config)
			 .c (stays_open ? 0 : CAS_STREAM_FLAG_FINAL).s ("x")
			 : kind == "data" ? request (CAS_FC_STREAM_SEND_DATA).s ("x")
			 : kind == "end" ? request (CAS_FC_STREAM_END)
			 : kind == "abort" ? request (CAS_FC_STREAM_ABORT)
			 : kind == "other" ? request (CAS_FC_GET_DB_VERSION).c (1)
			 : request (CAS_FC_CSQL_REQUEST).i (CAS_CSQL_SUB_EXECUTE).i (0).i (0).i (1).i (0).z ("").z ("")
			 .z ("").z ("select repeat ('x', 20000); select sleep (0);").z ("");
	    std::string frame;
	    put_be32 (frame, (int) rq.body.size ());
	    frame.append ("\xff\xff\xff\xff", 4);
	    frame += rq.body;
	    if (send (m_tool, frame.data (), frame.size (), MSG_NOSIGNAL) != (ssize_t) frame.size ())
	      {
		why = " the request could not be written";
		return false;
	      }
	    m_s_site = sched ().site_of ("s", std::chrono::seconds (10));
	    if (m_s_site != "cancel.req.begun")
	      {
		why = " the session went to " + (m_s_site.empty () ? std::string ("no site") : m_s_site)
		      + " to start the request, not to cancel.req.begun";
		return false;
	      }
	    return true;
	  }
	if (action == "SrvPartial")
	  {
	    g_partial_now = true;
	    return session_to ("cancel.partial.sent", "send a partial frame", why);
	  }
	if (action == "RecvPartial")
	  {
	    std::string body;
	    if (m_partials_read > 0)
	      {
		m_partials_read--;	// read before the final frame it precedes
		return true;
	      }
	    if (!read_reply (body) || body.empty () || body.back () != CAS_CSQL_CHUNK_MORE)
	      {
		why = " the tool read no partial frame";
		return false;
	      }
	    return true;
	  }
	if (action.compare (0, 15, "SrvFinishNormal") == 0 || action == "SrvFinishInterrupted")
	  {
	    if (m_s_site != "cancel.req.done" && !session_to ("cancel.req.done", "do the request's work", why))
	      {
		return false;
	      }
	    m_s_site = sched ().advance ("s", std::chrono::milliseconds (300));	// the reply; the loop reads on
	    std::string body;
	    // a partial frame the tool has not read yet comes first
	    while (read_reply (body) && to.at ("partialRecvd") != to.at ("partialSent") && !body.empty ()
		   && body.back () == CAS_CSQL_CHUNK_MORE)
	      {
		m_partials_read++;
		body.clear ();
	      }
	    if (body.empty ())
	      {
		why = " the tool read no reply";
		return false;
	      }
	    const bool interrupted = has_code (body, ER_INTERRUPTED);
	    if (interrupted != (action == "SrvFinishInterrupted"))
	      {
		why = std::string (" the request ended ") + (interrupted ? "interrupted" : "without the interrupt") + " (reply";
		for (std::size_t b = 0; b < body.size () && b < 24; b++)
		  {
		    char hex[4];
		    snprintf (hex, sizeof (hex), " %02x", (unsigned char) body[b]);
		    why += hex;
		  }
		why += ")";
		return false;
	      }
	    return true;
	  }
	if (action == "CancelSend" || action == "SpoofCancel" || action == "DriverCancel")
	  {
	    const std::string m = cancel_of (i, true);
	    return send_cancel (field (m, "id"), field (m, "sid") != 2, why);
	  }
	if (action.compare (0, 15, "SrvHandleCancel") == 0)
	  {
	    const std::string m = cancel_of (i, false);
	    const int cid = field (m, "id");
	    const int sid = field (m, "sid");
	    // a cancel that comes too late for the request's work: the work is done first
	    if (from.at ("srvState") == "exec" && to.at ("tranInt") == "TRUE" && m_s_site != "cancel.req.done"
		&& next_session_step (i).compare (0, 15, "SrvFinishNormal") == 0
		&& !session_to ("cancel.req.done", "do the request's work before the cancel", why))
	      {
		return false;
	      }
	    // a cancel that ends the request: a csql request's statements have begun (they clear the interrupt first)
	    if (from.at ("srvState") == "exec" && from.at ("srvKind") == "plain" && m_s_site == "cancel.req.begun"
		&& next_session_step (i) == "SrvFinishInterrupted")
	      {
		g_stmts_park = true;
		const bool ok = session_to ("cancel.stmts.begun", "begin the statements before the cancel", why);
		g_stmts_park = false;
		if (!ok)
		  {
		    return false;
		  }
	      }
	    const std::string channel = "c" + std::to_string (cid);
	    (void) sched ().advance (channel, std::chrono::milliseconds (300));	// handled; the channel reads on
	    cubconn::adoption::msg_header header;
	    cubconn::adoption::cancel_reply_body reply = { 0 };
	    if (!read_exact (m_cancel[cid], &header, sizeof (header)) || !read_exact (m_cancel[cid], &reply, sizeof (reply)))
	      {
		why = " the cancel got no CANCEL_REPLY";
		return false;
	      }
	    const auto ev = to.find ("ev_cancelled");
	    const bool names = sid != 2 || m_mutant == "no_sid_check";
	    const bool acked = ev != to.end () ? ev->second == "1"
			       : names && (m_mutant != "exec_only" || from.at ("srvState") == "exec");
	    if ((reply.cancelled != 0) != acked)
	      {
		why = std::string (" the cancel was ") + (reply.cancelled != 0 ? "accepted" : "refused") + " in the code, "
		      + (acked ? "accepted" : "refused") + " in the model";
		return false;
	      }
	    if (sid != 1)
	      {
		// a driver's or another process's cancel: its connection ends with the answer
		close (m_cancel[cid]);
		m_cancel.erase (cid);
	      }
	    return true;
	  }
	if (action == "Kill")
	  {
	    std::uint32_t token;
	    unsigned int session_id;
	    int tran;
	    bool executing, upload;
	    if (!cubconn::adoption::bridge_adoption_sole_session (&token, &session_id, &tran, &executing, &upload)
		|| tran == NULL_TRAN_INDEX)
	      {
		why = " the session has no transaction to kill";
		return false;
	      }
	    (void) logtb_set_tran_index_interrupt (NULL, tran, true);
	    return true;
	  }
	if (action == "CancelEof")
	  {
	    // the tool's cancel thread read the answer and closes its connection
	    for (auto it = m_cancel.begin (); it != m_cancel.end (); ++it)
	      {
		close (it->second);
	      }
	    m_cancel.clear ();
	    return true;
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
	std::uint32_t token;
	unsigned int session_id;
	int tran;
	bool executing, upload;
	if (!cubconn::adoption::bridge_adoption_sole_session (&token, &session_id, &tran, &executing, &upload))
	  {
	    why = " the session left the registry";
	    return false;
	  }
	const bool interrupt = tran != NULL_TRAN_INDEX && LOG_FIND_TDES (tran) != NULL && LOG_FIND_TDES (tran)->interrupt;
	return !differ ("srvState", executing ? "exec" : "idle", model.at ("srvState"), why)
	       && !differ ("upOpen", upload ? "TRUE" : "FALSE", model.at ("upOpen"), why)
	       && !differ ("tranInt", interrupt ? "TRUE" : "FALSE", model.at ("tranInt"), why);
      }

      const model_path::path &m_path;
      const std::string m_mutant;
      bool m_ok = false;
      std::string m_setup;
      int m_tool = -1;
      std::uint32_t m_token = 0, m_token_reg = 0;
      unsigned int m_session_id = 0;
      std::map<int, int> m_cancel;	// the model's cancel id -> the test's end of its connection
      std::string m_s_site;
      int m_partials_read = 0;	// partial frames the test read ahead of the tool
  };
}

TEST (ThinCancelPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  signal (SIGPIPE, SIG_IGN);
  ASSERT_NO_FATAL_FAILURE (boot ());
  ASSERT_NO_FATAL_FAILURE (register_kinds ());
  model_path::scheduler::instance ().install ();
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed;
  {
    thin_cancel_driver d (p);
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
      std::cerr << "usage: test_thin_cancel_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  const std::string tmp = tla_tmp::set_cubrid_tmp (false);
  const int rc = RUN_ALL_TESTS ();
  tla_tmp::remove (tmp);
  return rc;
}
