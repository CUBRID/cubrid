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
 * test_stream_boundary_paths.cpp - one stream request across the fold boundary, along the paths of StreamBoundary
 *
 * The spec (tooling repository docs/tla/CBRD-27430-stream, StreamBoundary.tla) and its refinement map (MAP.md)
 * describe one request of an upload from the request frame to its reply, against a cancel, a server that stops
 * taking modifications, a deadlock victim and a nested abort on the same thread. A path file is a TLC
 * counterexample of one cfg. This test boots the server in-process on a database of its own and runs the model's
 * session as a session thread that serves the requests the test writes on a socket pair with cas_process_request ():
 *   Dispatch is the frame up to the client call (parked at stream.call, before enter_server ()), EnterSrv the
 *   entry, the modification gate and the slot (stream.in_srv, or stream.exiting when the gate refuses), BodyFinish
 *   the consumer's call (stream.unusing), Unuse session_unuse_stream_session () (stream.exiting), ExitSrv
 *   exit_server () (stream.cl_post), ClPost the client half's end of the call and the reply.
 *   The upload is of a kind the test registers: its chunk parks (stream.body), where NestedAbort has the same
 *   thread do what a nested statement's rollback does to the stream (session_end_stream_session ()), and fails as
 *   a deadlock victim when the model's body does.
 *   EnvCancel is the interrupt of the session's transaction (logtb_set_tran_index_cancel ()), EnvReadOnly the
 *   transaction's modifications disabled, both by the test's thread.
 *   A download's request has no site: it is served to its end at Dispatch and its other steps are marks.
 * After every step the code's state is compared with the model's: where the thread is (pc), the session's upload
 * slot (srvUp, srvUser, srvPend), the interrupt (tdesIntr), and between two requests the client's mirror (clUp) and
 * the request's error (er).
 *   - a witness path must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the end.
 *     The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "authenticate.h"
#include "boot_cl.h"
#include "boot_sr.h"
#include "client_session_context.hpp"
#include "connection_sr.h"
#include "critical_section.h"
#include "db.h"
#include "error_manager.h"
#include "fault_injection.h"
#include "log_impl.h"
#include "log_manager.h"
#include "message_catalog.h"
#include "network_interface_cl.h"
#include "session.h"
#include "stream_client.h"
#include "stream_session.hpp"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "transaction_cl.h"
#include "tz_support.h"

// the CAS headers last: they name FREE, which page_buffer.h names too, and declare again what db.h declares
#undef FREE
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wredundant-decls"
#include "cas.h"
#include "cas_common_vars.h"
#include "cas_dispatch.h"
#include "cas_execute.h"
#include "cas_net_buf.h"
#include "cas_protocol.h"
#pragma GCC diagnostic pop

#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <poll.h>
#include <set>
#include <sys/socket.h>
#include <unistd.h>

// cas_execute.c, session.c, under CUBRID_UNIT_TEST_ENABLED
extern void bridge_ux_stream_state (bool *deferred_auto_commit, bool *release_commit_owed, int *status_before_upload);
extern bool bridge_session_stream_peek (struct session_state *state_p, bool *has_upload, int *client_id, bool *in_use,
					bool *abort_pending, int *handles);
extern int bridge_stream_download_lists (void);
extern int bridge_ux_resume_client (int client_type, const char *db_name, const char *db_user,
				    const char *program_name);
// network_interface_sr.cpp: how deep the thread is in the server half
extern thread_local unsigned int db_on_server;

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  // shortcut: kinds 1 to 3 have no consumer in the tree; move the test's kinds when one lands there
  const int KIND_UPLOAD = 1, KIND_UPLOAD_UOW = 2, KIND_DOWNLOAD = 3;
  const int KIND_VERSION = 1;

  const char *database ()
  {
    const char *name = getenv ("STREAM_PATHS_DB");
    return name != nullptr ? name : "streampathsdb";
  }

  // the boot of cub_server (net_server_start) without its network layer, as unit_tests/oos boots its server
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
    ASSERT_EQ (boot_restart_server (g_boot_thread, false, database (), false, &check_args, NULL, true), NO_ERROR);
    // an error of a driven thread would dump its call stack through addr2line, longer than a step's wait (P25)
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
    // what the server's boot does for its sessions' CAS state (net_server_start)
    cas_server_speaker_boot_init (database ());
  }

  // the test's stream consumers: an upload that takes its bytes, a download of a few bytes
  // what the next chunk of the upload does, set by the test before the step
  enum class body { OK, DEADLOCK };
  std::atomic<body> g_body { body::OK };

  // the test's stream consumers: an upload whose chunks park where the test can have their thread do more, and
  // fail as the test says; a download of a few bytes
  class sink : public stream_session
  {
    public:
      int receive_chunk (THREAD_ENTRY *thread_p, const char *, int) override
      {
	UNIT_TEST_STEP ("stream.body");
	return outcome (thread_p);
      }
      int finish (THREAD_ENTRY *thread_p, stream_result *result) override
      {
	UNIT_TEST_STEP ("stream.body");
	result->count = 0;
	return outcome (thread_p);
      }
      void abort (THREAD_ENTRY *) override
      {
	g_aborts++;
      }
      ~sink () override
      {
	g_live--;
      }
      sink ()
      {
	g_live++;
      }
      static std::atomic<int> g_aborts, g_live;

    private:
      static int outcome (THREAD_ENTRY *thread_p)
      {
	if (g_body.load () == body::DEADLOCK)
	  {
	    // as the lock manager for a deadlock victim
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_UNILATERALLY_ABORTED, 4, LOG_FIND_THREAD_TRAN_INDEX (thread_p),
		    "dba", "localhost", 0);
	    // the consumer's own code for a failed chunk: the victim's error is the thread's
	    return ER_FAILED;
	  }
	return NO_ERROR;
      }
  };
  std::atomic<int> sink::g_aborts { 0 };
  std::atomic<int> sink::g_live { 0 };

  class source : public stream_source
  {
    public:
      int read (THREAD_ENTRY *, char *buf, int max, int *nread, bool *eof) override
      {
	// never at its end: a handle is released by its release
	*nread = max > 0 ? 1 : 0;
	if (max > 0)
	  {
	    buf[0] = 'x';
	  }
	*eof = false;
	return NO_ERROR;
      }
      void close (THREAD_ENTRY *) override
      {
      }
  };

  stream_session *make_sink (THREAD_ENTRY *, const char *, int, int *error_code)
  {
    *error_code = NO_ERROR;
    return new sink ();
  }

  stream_source *make_source (THREAD_ENTRY *, const char *, int, int *error_code)
  {
    *error_code = NO_ERROR;
    return new source ();
  }

  int authorize (const char *, int)
  {
    return NO_ERROR;
  }

  void register_kinds ()
  {
    stream_kind_desc upload = { STREAM_UPLOAD, make_sink, NULL, false, KIND_VERSION };
    stream_kind_desc upload_uow = { STREAM_UPLOAD, make_sink, NULL, true, KIND_VERSION };
    stream_kind_desc download = { STREAM_DOWNLOAD, NULL, make_source, false, KIND_VERSION };
    stream_kind_client_desc client = { true, authorize };
    // the library registers its own consumers (the internal LOB's, CBRD-26929) under these numbers at load
    const int kinds[] = { KIND_UPLOAD, KIND_UPLOAD_UOW, KIND_DOWNLOAD };
    for (int kind : kinds)
      {
	stream_kind_unit_test_forget (kind);
	stream_kind_client_unit_test_forget (kind);
      }
    ASSERT_EQ (stream_kind_register (KIND_UPLOAD, upload), NO_ERROR);
    ASSERT_EQ (stream_kind_register (KIND_UPLOAD_UOW, upload_uow), NO_ERROR);
    ASSERT_EQ (stream_kind_register (KIND_DOWNLOAD, download), NO_ERROR);
    ASSERT_EQ (stream_kind_client_register (KIND_UPLOAD, client), NO_ERROR);
    ASSERT_EQ (stream_kind_client_register (KIND_UPLOAD_UOW, client), NO_ERROR);
    ASSERT_EQ (stream_kind_client_register (KIND_DOWNLOAD, client), NO_ERROR);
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
      const uint32_t n = htonl ((uint32_t) size);
      body.append ((const char *) &n, 4);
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
    request &l (int64_t v)
    {
      char b[8];
      for (int k = 0; k < 8; k++)
	{
	  b[k] = (char) ((uint64_t) v >> (56 - 8 * k));
	}
      return raw (b, 8);
    }
    request &s (const std::string &v)
    {
      return raw (v.data (), (int) v.size ());
    }
  };

  // a session of the model: its thread and what its connection made
  struct session_of_model
  {
    std::unique_ptr<model_path::actor> actor;
    std::string name;
    THREAD_ENTRY *entry = nullptr;
    CSS_CONN_ENTRY *conn = nullptr;
    client_session_context *ctx = nullptr;
    struct session_state *state = nullptr;
    int fds[2] = { -1, -1 };	// [0] the session thread's end, [1] the test's
    T_NET_BUF net_buf;
    int tran = NULL_TRAN_INDEX;
    TRANID trid = NULL_TRANID;	// of the transaction the last comparison saw
    int error = NO_ERROR;
    int requests = 0;	// served on this connection
    FN_RETURN fn_ret = FN_KEEP_CONN;
    std::string reply;	// the body of the last reply
    std::map<std::string, int64_t> handle;	// the model's handle -> the server's
    // read by the session's thread
    bool cl_up = false, cl_dl = false, in_tran = false, def_ac = false, rel_ac = false;
    int before_up = -1;
    TRANID now_trid = NULL_TRANID;
    // the driver session a yielded client presents again
    SESSION_ID id = DB_EMPTY_SESSION;
    char key[SERVER_SESSION_KEY_SIZE];
    char secret[SESSION_SECRET_SIZE];
    bool has_list = false;	// its client allocated a list of download handles
  };

  class stream_boundary_driver
  {
    public:
      explicit stream_boundary_driver (const model_path::path &p)
	: m_path (p)
	, m_ns (1)
      {
	// session 0 is the session control daemon's thread
	for (int s = 0; s <= m_ns; s++)
	  {
	    session_of_model &ses = m_session[s];
	    ses.name = s == 0 ? "d" : std::to_string (s);
	    ses.actor.reset (new model_path::actor (ses.name));
	    ses.actor->post ([&ses] { ses.entry = claim (); });
	  }
      }

      ~stream_boundary_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	for (auto &kv : m_session)
	  {
	    session_of_model &ses = kv.second;
	    (void) ses.actor->post ([&ses] { end_connection (ses, false); });
	    ses.actor.reset ();
	    if (ses.entry != nullptr)
	      {
		ses.entry->conn_entry = NULL;
		ses.entry->tran_index = NULL_TRAN_INDEX;
		ses.entry->m_status = cubthread::entry::status::TS_DEAD;
	      }
	  }
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	std::size_t i;
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	// the model starts with its session connected
	session_of_model &ses = m_session[1];
	(void) ses.actor->post ([&ses] { begin_connection (ses, false); });
	if (ses.error != NO_ERROR)
	  {
	    why = " the connection did not begin: " + std::to_string (ses.error);
	    return 0;
	  }
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (trace)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << std::endl;
	      }
	    if (!take (i, why) || !compare (i, why))
	      {
		return i;
	      }
	  }
	return i;
      }

      bool invariants_hold (std::string &why)
      {
	return true;
      }

    private:
      static THREAD_ENTRY *claim ()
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

      static std::string at (const std::map<std::string, std::string> &state, const char *name, int k)
      {
	// the k-th element of the list, which may be empty (a set with no element)
	const std::string &list = state.at (name);
	std::size_t begin = 0;
	for (int n = 1; n < k; n++)
	  {
	    begin = list.find (':', begin);
	    if (begin == std::string::npos)
	      {
		return std::string ();
	      }
	    begin++;
	  }
	const std::size_t end = list.find (':', begin);
	return list.substr (begin, end == std::string::npos ? std::string::npos : end - begin);
      }

      // as driver_session_run for a new connection, or (resume) for one whose client presents a kept session, to
      // where its request loop starts
      static void begin_connection (session_of_model &ses, bool resume)
      {
	char driver_header[SRV_CON_CLIENT_INFO_SIZE] = { 0 };
	cubconn::adoption::session_config config;

	memset (&config, 0, sizeof (config));
	memcpy (driver_header, SRV_CON_CLIENT_MAGIC_STR, strlen (SRV_CON_CLIENT_MAGIC_STR));
	driver_header[SRV_CON_MSG_IDX_CLIENT_TYPE] = CAS_CLIENT_JDBC;
	driver_header[SRV_CON_MSG_IDX_PROTO_VERSION] = (char) (CAS_PROTO_INDICATOR | CURRENT_PROTOCOL);
	driver_header[SRV_CON_MSG_IDX_FUNCTION_FLAG] = (char) (BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT);

	ses.ctx = new client_session_context ();
	csc_activate (ses.ctx);
	ses.conn = css_make_conn (INVALID_SOCKET);
	ses.conn->client_type = DB_CLIENT_TYPE_BROKER;
	(void) css_increment_num_conn (DB_CLIENT_TYPE_BROKER);
	css_insert_into_active_conn_list (ses.conn);
	ses.entry->conn_entry = ses.conn;
	db_on_server = 0;

	cas_server_session_slot_begin (CAS_CLIENT_JDBC, CAS_MAKE_PROTO_VER (driver_header), driver_header, "stream_paths",
				       "127.0.0.1", &config);
	AU_DISABLE_PASSWORDS ();
	if (resume)
	  {
	    client_session_context *kept = NULL;
	    ses.error = session_claim_kept_context (ses.entry, ses.id, ses.key, ses.secret, &kept);
	    if (ses.error != NO_ERROR)
	      {
		return;
	      }
	    csc_deactivate ();
	    csc_retire_and_delete (ses.ctx);
	    ses.ctx = kept;
	    csc_activate (ses.ctx);
	    ses.error = bridge_ux_resume_client (DB_CLIENT_TYPE_BROKER, database (), "DBA", "stream_paths");
	  }
	else
	  {
	    ses.error = db_restart_ex ("stream_paths", database (), "DBA", NULL, NULL, DB_CLIENT_TYPE_BROKER);
	    if (ses.error == NO_ERROR)
	      {
		char *const user_name = db_get_user_name ();

		ses.error = session_adopt_client_context (ses.entry, ses.ctx);
		// the user a later connection of the client must name to take the session up again
		snprintf (ses.ctx->connect_user, sizeof (ses.ctx->connect_user), "%s", user_name != NULL ? user_name : "");
		db_string_free (user_name);
	      }
	  }
	if (ses.error != NO_ERROR)
	  {
	    return;
	  }
	ses.id = db_get_session_id ();
	memcpy (ses.key, db_get_server_session_key (), SERVER_SESSION_KEY_SIZE);
	memcpy (ses.secret, db_get_session_secret (), SESSION_SECRET_SIZE);
	ses.state = ses.conn->session_p;
	ses.tran = tm_Tran_index;
	ses.trid = LOG_FIND_TDES (ses.tran)->trid;
	ux_get_default_setting ();

	// as request_loop before its first request
	memset (&ses.net_buf, 0, sizeof (ses.net_buf));
	net_buf_init (&ses.net_buf, CAS_MAKE_PROTO_VER (driver_header));
	ses.net_buf.data = (char *) malloc (NET_BUF_ALLOC_SIZE);
	ses.net_buf.alloc_size = NET_BUF_ALLOC_SIZE;
	memset (&req_info, 0, sizeof (req_info));
	req_info.client_version = CAS_MAKE_PROTO_VER (driver_header);
	memcpy (req_info.driver_info, driver_header, SRV_CON_CLIENT_INFO_SIZE);
	req_info.need_rollback = TRUE;
	is_first_request = true;
	(void) socketpair (AF_UNIX, SOCK_STREAM, 0, ses.fds);
      }

      // as driver_session_run after its request loop: a yielded connection keeps its session for its client's next
      // one, any other rolls back and ends it
      static void end_connection (session_of_model &ses, bool yielded)
      {
	if (ses.conn == nullptr)
	  {
	    return;
	  }
	if (ses.error == NO_ERROR)
	  {
	    if (!yielded)
	      {
		(void) ux_end_tran (CCI_TRAN_ROLLBACK, false, true);
	      }
	    db_set_keep_session (yielded);
	    (void) ux_end_session ();
	    if (!yielded)
	      {
		ux_stream_reset ();
	      }
	    hm_srv_handle_table_final ();
	    if (ses.conn->session_p != NULL)
	      {
		db_on_server++;
		session_destroy_attached_sessions (ses.entry, ses.conn->session_p, ses.conn->client_id);
		db_on_server--;
	      }
	    (void) boot_unregister_client (tm_Tran_index);
	    tm_Tran_index = NULL_TRAN_INDEX;
	  }
	if (ses.net_buf.data != NULL)
	  {
	    net_buf_destroy (&ses.net_buf);
	  }
	cas_server_session_slot_end ();
	ses.entry->conn_entry = NULL;
	css_prepare_shutdown_conn (ses.conn);
	css_free_conn (ses.conn);
	ses.conn = nullptr;
	ses.entry->tran_index = NULL_TRAN_INDEX;
	csc_deactivate ();
	for (int &fd : ses.fds)
	  {
	    if (fd >= 0)
	      {
		close (fd);
		fd = -1;
	      }
	  }
	memset (&ses.net_buf, 0, sizeof (ses.net_buf));
      }

      // the request goes to the session thread, which serves it with the frame of its loop as far as its first site
      bool send (session_of_model &ses, const request &rq, std::string &why)
      {
	const uint32_t size = htonl ((uint32_t) rq.body.size ());
	char header[MSG_HEADER_SIZE] = { 0 };
	memcpy (header, &size, 4);
	if (write (ses.fds[1], header, sizeof (header)) != (ssize_t) sizeof (header)
	    || write (ses.fds[1], rq.body.data (), rq.body.size ()) != (ssize_t) rq.body.size ())
	  {
	    why = " the request could not be written";
	    return false;
	  }
	ses.requests++;
	ses.reply.clear ();
	m_site = ses.actor->post ([&ses]
	{
	  ses.fn_ret = cas_process_request (ses.fds[0], &ses.net_buf, &req_info, INVALID_SOCKET);
	  is_first_request = false;
	});
	return true;
      }

      // the request's reply, once its thread is back
      void receive (session_of_model &ses)
      {
	struct pollfd pfd = { ses.fds[1], POLLIN, 0 };
	char reply_header[MSG_HEADER_SIZE];
	uint32_t n;
	if (poll (&pfd, 1, 0) > 0 && read (ses.fds[1], reply_header, sizeof (reply_header)) == (ssize_t) sizeof (reply_header))
	  {
	    memcpy (&n, reply_header, 4);
	    ses.reply.resize (ntohl (n));
	    for (size_t got = 0; got < ses.reply.size ();)
	      {
		const ssize_t r = read (ses.fds[1], &ses.reply[got], ses.reply.size () - got);
		if (r <= 0)
		  {
		    break;
		  }
		got += (size_t) r;
	      }
	  }
      }

      bool go (session_of_model &ses, const char *until, const char *what, std::string &why)
      {
	for (int k = 0; k < 8 && m_site != until && !m_site.empty () && m_site != model_path::scheduler::IDLE; k++)
	  {
	    m_site = model_path::scheduler::instance ().advance (ses.name);
	  }
	if (m_site != until)
	  {
	    why = std::string (" the thread went to ") + (m_site.empty () ? "no site" : m_site) + " to " + what + ", not to " +
		  until;
	    return false;
	  }
	return true;
      }

      // the result code a reply starts with (negative: an error)
      static int result_of (const std::string &reply)
      {
	uint32_t n = 0;
	if (reply.size () >= 4)
	  {
	    memcpy (&n, reply.data (), 4);
	  }
	return (int) ntohl (n);
      }

      bool take (std::size_t i, std::string &why)
      {
	static const char *IDLE = model_path::scheduler::IDLE;
	const std::string &action = m_path.steps[i].action;
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	session_of_model &ses = m_session[1];
	const std::string config ("\0\0\0\1", 4);
	const std::string op = to.at ("op") != "none" ? to.at ("op") : from.at ("op");
	const bool download = op == "dl_open" || op == "dl_read";

	if (action == "EnvCancel")
	  {
	    // the control channel's cancel: an interrupt of the session's transaction, as handle_cancel () sets it
	    return logtb_set_tran_index_cancel (NULL, ses.tran);
	  }
	if (action == "EnvReadOnly")
	  {
	    // the server stops taking modifications: what the gate of a request reads
	    LOG_FIND_TDES (ses.tran)->disable_modifications = 1;
	    return true;
	  }
	if (action == "Dispatch")
	  {
	    // the outcome the model gives this request's body
	    std::string out = "ok";
	    for (std::size_t k = i + 1; k < m_path.steps.size () && m_path.steps[k].action != "Dispatch"; k++)
	      {
		if (m_path.steps[k].action == "BodyFinish")
		  {
		    out = m_path.steps[k].state.at ("er");
		  }
	      }
	    g_body = out == "unilat" ? body::DEADLOCK : body::OK;
	    // an open whose body does more than open carries its first chunk
	    const std::string first = op == "init" && out != "ok" ? "x" : "";
	    request rq = op == "init" ? request (CAS_FC_STREAM_INIT).i (KIND_UPLOAD).s (config).c (0).s (first)
			 : op == "send" ? request (CAS_FC_STREAM_SEND_DATA).s ("x")
			 : op == "end" ? request (CAS_FC_STREAM_END)
			 : op == "abort" ? request (CAS_FC_STREAM_ABORT)
			 : op == "dl_open" ? request (CAS_FC_STREAM_READ_OPEN).i (KIND_DOWNLOAD).s (config).i (0).c (0)
			 : op == "dl_read" ? request (CAS_FC_STREAM_READ).l (m_handle).i (1).c (0)
			 : request (0);
	    if (op == "query")
	      {
		why = " no driver step for a query inside an upload";
		return false;
	      }
	    if (!send (ses, rq, why))
	      {
		return false;
	      }
	    if (download)
	      {
		// a download's request has no site: it is served to its end here, and the steps after it are its marks
		if (!go (ses, IDLE, "serve the download's request", why))
		  {
		    return false;
		  }
		receive (ses);
		if (op == "dl_open" && result_of (ses.reply) >= 0 && ses.reply.size () >= 12)
		  {
		    m_handle = 0;
		    for (int k = 0; k < 8; k++)
		      {
			m_handle = (m_handle << 8) | (unsigned char) ses.reply[4 + k];
		      }
		  }
		return true;
	      }
	    // a request the frame refuses comes back without a call
	    return go (ses, "stream.call", "call the server", why);
	  }
	if (download)
	  {
	    return true;
	  }
	if (action == "EnterSrv")
	  {
	    return go (ses, to.at ("pc") == "exiting" ? "stream.exiting" : "stream.in_srv", "enter the server", why);
	  }
	if (action == "NestedAbort")
	  {
	    // a nested statement of the same thread is a deadlock victim inside the chunk: what its rollback does to
	    // the stream (abort_tran_on_error)
	    if (!go (ses, "stream.body", "run the chunk", why))
	      {
		return false;
	      }
	    m_site = model_path::scheduler::instance ().inject (ses.name, [&ses] { session_end_stream_session (ses.entry); },
		     std::chrono::seconds (3));
	    if (m_site.empty () && to.at ("badSelfWait") == "TRUE")
	      {
		return true;	// the model's thread waits for the slot it holds: so does the code's
	      }
	    if (m_site != "stream.body")
	      {
		why = std::string (" the nested abort went to ") + (m_site.empty () ? "no site (it waits)" : m_site);
		return false;
	      }
	    return true;
	  }
	if (action == "BodyFinish")
	  {
	    return go (ses, to.at ("pc") == "exiting" ? "stream.exiting" : "stream.unusing", "finish the body", why);
	  }
	if (action == "Unuse")
	  {
	    return go (ses, "stream.exiting", "let the slot go", why);
	  }
	if (action == "ExitSrv")
	  {
	    return go (ses, "stream.cl_post", "leave the server", why);
	  }
	if (action == "ClPost")
	  {
	    const bool ok = go (ses, IDLE, "return to the client", why);
	    receive (ses);
	    return ok;
	  }
	why = " no driver step for action " + action;
	return false;
      }

      bool compare (std::size_t i, std::string &why)
      {
	static const std::map<std::string, std::string> site_of =
	{
	  { "idle", model_path::scheduler::IDLE }, { "dispatched", "stream.call" }, { "in_srv", "stream.in_srv" },
	  { "unusing", "stream.unusing" }, { "exiting", "stream.exiting" }, { "cl_post", "stream.cl_post" }
	};
	const std::map<std::string, std::string> &model = m_path.steps[i].state;
	session_of_model &ses = m_session[1];
	const std::string &pc = model.at ("pc"), &op = model.at ("op");
	const bool download = op == "dl_open" || op == "dl_read";
	std::string code, want;

	if (download)
	  {
	    // served to its end at Dispatch: its outcome is compared where the model has one
	    if (pc == "exiting" || pc == "cl_post")
	      {
		const bool refused = result_of (ses.reply) < 0;
		if (refused != (model.at ("er") != "ok"))
		  {
		    why = " the download's request " + std::string (refused ? "failed" : "succeeded") + " in the code (" + std::to_string (
				  result_of (ses.reply)) + "), er=" + model.at ("er") + " in the model";
		    return false;
		  }
	      }
	    return true;
	  }
	// the chunk's own site is inside the model's in_srv
	const std::string site = m_site == "stream.body" ? "stream.in_srv" : m_site;
	if (site != site_of.at (pc))
	  {
	    why = " the thread is at " + (m_site.empty () ? "no site" : m_site) + ", the model at pc=" + pc;
	    return false;
	  }
	bool srv_up = false, in_use = false, pending = false;
	int client_id = 0, handles = 0;
	const bool peeked = bridge_session_stream_peek (ses.state, &srv_up, &client_id, &in_use, &pending, &handles);
	const bool intr = logtb_get_check_interrupt (ses.entry) && LOG_FIND_TDES (ses.tran)->interrupt != 0;
	// an open reserves the slot and makes its session after: the model's EnterSrv is both
	const bool opening = pc == "in_srv" && op == "init";
	code = std::string ("srvUp=") + (srv_up || (opening
					 && in_use) ? "TRUE" : "FALSE") + " srvUser=" + (in_use ? "TRUE" : "FALSE")
	       + " srvPend=" + (pending ? "TRUE" : "FALSE") + " tdesIntr=" + (intr ? "TRUE" : "FALSE");
	want = "srvUp=" + model.at ("srvUp") + " srvUser=" + model.at ("srvUser") + " srvPend=" + model.at ("srvPend")
	       + " tdesIntr=" + model.at ("tdesIntr");
	if (!peeked)
	  {
	    code = "the slot's mutex is held";
	  }
	if (pc == "idle")
	  {
	    // between two requests: the client's mirror and the request's error
	    bool cl_up = false, cl_dl = false;
	    (void) ses.actor->post ([&cl_up, &cl_dl] { cl_up = stream_from_is_open (); cl_dl = stream_from_holds_download (); });
	    // the error the reply tells the client: its code follows the error indicator
	    uint32_t told = 0;
	    if (result_of (ses.reply) < 0 && ses.reply.size () >= 8)
	      {
		memcpy (&told, ses.reply.data () + 4, 4);
	      }
	    const int er = result_of (ses.reply) < 0 ? (int) ntohl (told) : NO_ERROR;
	    code += std::string (" clUp=") + (cl_up ? "TRUE" : "FALSE") + " er="
		    + (er == NO_ERROR ? "ok" : er == ER_LK_UNILATERALLY_ABORTED ? "unilat" : er == ER_INTERRUPTED ? "intr"
		       : er == ER_DB_NO_MODIFICATIONS ? "ro" : "other") + " clDl=" + (cl_dl ? "TRUE" : "FALSE");
	    // the error the client is told: the model's ghost says when it is not the victim's own
	    want += " clUp=" + model.at ("clUp") + " er="
		    + (model.at ("req") == "0" ? "ok" : model.at ("badVictimCode") == "TRUE" ? "other" : model.at ("er"))
		    + " clDl=" + model.at ("clDl");
	  }
	if (code != want)
	  {
	    why = " in the code: " + code + "; in the model: " + want;
	    return false;
	  }
	// an upload's session is aborted once and deleted once (the model's abortCnt and upObj)
	if (sink::g_live.load () < 0)
	  {
	    why = " an upload's session was aborted or deleted twice";
	    return false;
	  }
	return true;
      }

      std::string m_site = model_path::scheduler::IDLE;	// where the session thread is parked
      int64_t m_handle = 0;	// of the download
      const model_path::path &m_path;
      const int m_ns;
      std::map<int, session_of_model> m_session;
  };
}

TEST (StreamBoundaryPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  // the control daemon's rounds are the test's; a session without a connection expires after a second
  setenv ("CUBRID_UNIT_TEST_SESSION_STATE_TIMEOUT", "1", 1);
  setenv ("CUBRID_UNIT_TEST_SESSION_CONTROL_PERIOD", "3600", 1);
  ASSERT_NO_FATAL_FAILURE (register_kinds ());
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "stream." });

  std::string why;
  std::size_t followed;
  bool holds;
  {
    stream_boundary_driver d (p);
    followed = d.follow (why);
    std::string inv;
    holds = d.invariants_hold (inv);
    if (!holds)
      {
	why += " | invariant: " + inv;
      }
  }
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);

  if (p.is_mutant () || p.expect.compare (0, 6, "reject") == 0)
    {
      // the defect's path must be left before its last state, with the invariants kept where the code left it
      EXPECT_LT (followed, p.steps.size ()) << p.cfg << ": the code followed the mutant path to the end";
      EXPECT_TRUE (holds) << p.cfg << " at step " << followed << ":" << why;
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
      EXPECT_TRUE (holds) << p.cfg << ":" << why;
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc != 2)
    {
      std::cerr << "usage: test_stream_boundary_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
