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
 * test_stream_ownership_paths.cpp - a connection's stream state driven along the paths of StreamOwnership
 *
 * The spec (tooling repository docs/tla/CBRD-27430-stream, StreamOwnership.tla) and its refinement map (MAP.md)
 * describe who owns what a stream leaves between two requests: the session's upload slot and download handles in
 * the server, the client half's mirror in the session's context, and what the CAS keeps of an open upload. A path
 * file is a TLC counterexample of one cfg. This test boots the server in-process on a database of its own and runs
 * the model's sessions as session threads:
 *   Begin is what driver_session_run () does for a new connection (a context, a connection entry with no socket,
 *   the client's boot, the adoption, the session's CAS state: cas_server_session_slot_begin ());
 *   UploadOpen, UploadEnd, DownloadOpen, DownloadReadOrRelease, Commit and Rollback are one request each, which the
 *   test writes on a socket pair and the session thread serves with cas_process_request (), the request frame of a
 *   session thread's loop: STREAM_INIT, STREAM_END or STREAM_ABORT, STREAM_READ_OPEN, STREAM_READ or
 *   STREAM_RELEASE, END_TRAN. The streams are of kinds the test registers: an upload that stages bytes, an upload
 *   whose END finishes its statement (uow), a download;
 *   Yield is a request served with the broker's reset flag set, which the frame answers by keeping the session when
 *   the connection holds nothing, then what driver_session_run () does to yield; Resume is its start for a kept
 *   session; Disconnect its end; Expire a round of the session control daemon.
 * After every step the code's state is compared with the model's: the client's mirror (clUp, clDl), the connection's
 * status (inTran), what the CAS keeps (casDefAC, casRelAC, casBeforeUp), the session's upload slot (srvUp), and
 * whether the step ended the transaction (trid).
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

  class stream_ownership_driver
  {
    public:
      explicit stream_ownership_driver (const model_path::path &p)
	: m_path (p)
	, m_ns (std::stoi (p.constant ("NS")))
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

      ~stream_ownership_driver ()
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

      // one request: the test writes it, the session thread serves it with the frame of its loop, the test reads
      // the reply
      bool serve (session_of_model &ses, const request &rq, std::string &why)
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
	const std::string site = ses.actor->post ([&ses]
	{
	  ses.fn_ret = cas_process_request (ses.fds[0], &ses.net_buf, &req_info, INVALID_SOCKET);
	  is_first_request = false;
	});
	if (site != model_path::scheduler::IDLE)
	  {
	    why = " " + ses.name + " went to " + (site.empty () ? "no site" : site) + " in its request";
	    return false;
	  }
	ses.reply.clear ();
	struct pollfd pfd = { ses.fds[1], POLLIN, 0 };
	if (poll (&pfd, 1, 0) > 0)
	  {
	    char reply_header[MSG_HEADER_SIZE];
	    uint32_t n;
	    if (read (ses.fds[1], reply_header, sizeof (reply_header)) != (ssize_t) sizeof (reply_header))
	      {
		why = " no reply";
		return false;
	      }
	    memcpy (&n, reply_header, 4);
	    ses.reply.resize (ntohl (n));
	    for (size_t got = 0; got < ses.reply.size ();)
	      {
		const ssize_t r = read (ses.fds[1], &ses.reply[got], ses.reply.size () - got);
		if (r <= 0)
		  {
		    why = " a short reply";
		    return false;
		  }
		got += (size_t) r;
	      }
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
	const std::string &action = m_path.steps[i].action;
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	// the session a step is of: the one whose state it changed (the step's keys name its other arguments too)
	int s = 0;
	for (const char *name :
	     { "st", "cid", "trid", "inTran", "srvUp", "clUp", "clDl", "casDefAC", "casRelAC", "casBeforeUp",
	       "clDlBuf", "hTblClosed", "tiedRes"
	     })
	  {
	    for (int k = 1; s == 0 && k <= m_ns; k++)
	      {
		if (at (from, name, k) != at (to, name, k))
		  {
		    s = k;
		  }
	      }
	  }
	if (s == 0 && m_path.steps[i].keys.size () == 1)
	  {
	    s = std::stoi (m_path.steps[i].keys[0]);
	  }
	// a read that changes nothing: of a session that holds a download
	for (int k = 1; s == 0 && action == "DownloadReadOrRelease" && k <= m_ns; k++)
	  {
	    s = at (from, "clDl", k).empty () ? 0 : k;
	  }
	if (s == 0)
	  {
	    why = " the step changes no session";
	    return false;
	  }
	session_of_model &ses = m_session[s];
	const std::string config ("\0\0\0\1", 4);

	if (action == "Begin")
	  {
	    ses.requests = 0;
	    ses.handle.clear ();
	    (void) ses.actor->post ([&ses] { begin_connection (ses, false); });
	    if (ses.error != NO_ERROR)
	      {
		why = " the connection did not begin: " + std::to_string (ses.error);
		return false;
	      }
	    return true;
	  }
	if (action == "UploadOpen")
	  {
	    const bool uow = at (to, "srvUow", s) == "TRUE", ac = at (to, "casDefAC", s) == "TRUE";
	    return serve (ses, request (CAS_FC_STREAM_INIT).i (uow ? KIND_UPLOAD_UOW : KIND_UPLOAD).s (config)
			  .c (ac ? CAS_STREAM_FLAG_AUTO_COMMIT : 0).s (""), why);
	  }
	if (action == "UploadEnd")
	  {
	    // END or ABORT: the one whose outcome in the model is this step's
	    const bool tie = !at (from, "clDl", s).empty () || at (from, "tiedRes", s) == "TRUE";
	    const bool def_ac = at (from, "casDefAC", s) == "TRUE", rel_ac = at (from, "casRelAC", s) == "TRUE";
	    const bool ended = at (from, "trid", s) != at (to, "trid", s);
	    const bool in_tran = at (to, "inTran", s) == "TRUE";
	    const bool ok_auto_end = def_ac, ab_auto_end = def_ac || (rel_ac && !tie);
	    const bool ab_restore = at (from, "casBeforeUp", s) == "out" && !tie;
	    const bool ok_fits = ended == ok_auto_end && in_tran == !ok_auto_end;
	    const bool ab_fits = ended == ab_auto_end && in_tran == (!ab_auto_end && !ab_restore);
	    // what only an ABORT sets in the model tells it from an END with the same outcome
	    const bool abort_only = to.at ("wRelDeferred") != from.at ("wRelDeferred")
				    || to.at ("wGaveUpOut") != from.at ("wGaveUpOut")
				    || to.at ("badStranded") != from.at ("badStranded");
	    const bool ok = ok_fits && !abort_only;
	    (void) ab_fits;
	    return serve (ses, request (ok ? CAS_FC_STREAM_END : CAS_FC_STREAM_ABORT), why);
	  }
	if (action == "DownloadOpen")
	  {
	    // the model's handle: the one its table gives this session in the step
	    std::string h = "1";
	    const std::vector<std::string> h_from = model_path::split (from.at ("hSess"), ':');
	    const std::vector<std::string> h_to = model_path::split (to.at ("hSess"), ':');
	    for (std::size_t k = 0; k < h_to.size (); k++)
	      {
		if (h_from[k] != h_to[k])
		  {
		    h = std::to_string (k + 1);
		  }
	      }
	    if (!serve (ses, request (CAS_FC_STREAM_READ_OPEN).i (KIND_DOWNLOAD).s (config).i (0).c (0), why))
	      {
		return false;
	      }
	    if (result_of (ses.reply) < 0 || ses.reply.size () < 12)
	      {
		why = " the download did not open: " + std::to_string (result_of (ses.reply));
		return false;
	      }
	    int64_t handle = 0;
	    for (int k = 0; k < 8; k++)
	      {
		handle = (handle << 8) | (unsigned char) ses.reply[4 + k];
	      }
	    ses.handle[h] = handle;
	    return true;
	  }
	if (action == "DownloadReadOrRelease")
	  {
	    // the handle the step is of: the one the client's set loses, or its only one
	    std::string h;
	    for (const std::string &was : model_path::split (at (from, "clDl", s), ','))
	      {
		const std::vector<std::string> now = model_path::split (at (to, "clDl", s), ',');
		if (h.empty () || std::find (now.begin (), now.end (), was) == now.end ())
		  {
		    h = was;
		  }
	      }
	    const bool rel = at (from, "clDl", s) != at (to, "clDl", s);
	    const bool ac = at (from, "trid", s) != at (to, "trid", s) || at (from, "casRelAC", s) != at (to, "casRelAC", s);
	    return serve (ses, rel ? request (CAS_FC_STREAM_RELEASE).l (ses.handle[h]).c (ac ? 1 : 0)
			  : request (CAS_FC_STREAM_READ).l (ses.handle[h]).i (1).c (0), why);
	  }
	if (action == "Commit" || action == "Rollback")
	  {
	    return serve (ses, request (CAS_FC_END_TRAN).c (action == "Commit" ? CCI_TRAN_COMMIT : CCI_TRAN_ROLLBACK), why);
	  }
	if (action == "Yield")
	  {
	    // the broker asks for the connection back: the frame keeps the session when the connection holds nothing
	    (void) ses.actor->post ([] { as_info->reset_flag = TRUE; });
	    if (!serve (ses, request (CAS_FC_GET_DB_VERSION).c (0), why))
	      {
		return false;
	      }
	    (void) ses.actor->post ([] { as_info->reset_flag = FALSE; });
	    if (ses.fn_ret != FN_KEEP_SESS)
	      {
		why = " the connection is not yielded: it holds something";
		return false;
	      }
	    (void) ses.actor->post ([&ses] { end_connection (ses, true); });
	    return true;
	  }
	if (action == "Resume")
	  {
	    ses.requests = 0;
	    ses.handle.clear ();
	    (void) ses.actor->post ([&ses] { begin_connection (ses, true); });
	    if (ses.error != NO_ERROR)
	      {
		why = " the session was not taken up again: " + std::to_string (ses.error);
		return false;
	      }
	    return true;
	  }
	if (action == "Disconnect")
	  {
	    (void) ses.actor->post ([&ses] { end_connection (ses, false); });
	    return true;
	  }
	if (action == "Expire")
	  {
	    // session_state_timeout (the test's environment gives it in seconds) passes; a round of the control daemon
	    usleep (1200 * 1000);
	    session_of_model &daemon = m_session[0];
	    (void) daemon.actor->post ([&daemon] { daemon.error = bridge_session_remove_expired_sessions (daemon.entry); });
	    return true;
	  }
	why = " no driver step for action " + action;
	return false;
      }

      bool compare (std::size_t i, std::string &why)
      {
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &model = m_path.steps[i].state;

	for (int s = 1; s <= m_ns; s++)
	  {
	    session_of_model &ses = m_session[s];
	    if (at (model, "st", s) != "run")
	      {
		continue;
	      }
	    (void) ses.actor->post ([&ses]
	    {
	      ses.cl_up = stream_from_is_open ();
	      ses.cl_dl = stream_from_holds_download ();
	      // a connection is marked in a transaction until its first request, which is answered as out of one
	      ses.in_tran = ses.requests > 0 && as_info->con_status == CON_STATUS_IN_TRAN;
	      bridge_ux_stream_state (&ses.def_ac, &ses.rel_ac, &ses.before_up);
	      ses.now_trid = LOG_FIND_TDES (ses.tran)->trid;
	    });
	    bool srv_up = false, in_use = false, pending = false;
	    int client_id = 0, handles = 0, model_handles = 0;
	    (void) bridge_session_stream_peek (ses.state, &srv_up, &client_id, &in_use, &pending, &handles);
	    for (const std::string &owner : model_path::split (model.at ("hSess"), ':'))
	      {
		model_handles += owner == std::to_string (s) ? 1 : 0;
	      }
	    const std::string before = ses.before_up == -1 ? "none" : ses.before_up == CON_STATUS_OUT_TRAN ? "out" : "in";
	    const bool ended = ses.now_trid != ses.trid;
	    ses.trid = ses.now_trid;
	    std::string code, want;
	    code = std::string ("clUp=") + (ses.cl_up ? "TRUE" : "FALSE") + " clDl=" + (ses.cl_dl ? "some" : "none") + " inTran="
		   + (ses.in_tran ? "TRUE" : "FALSE") + " casDefAC=" + (ses.def_ac ? "TRUE" : "FALSE") + " casRelAC="
		   + (ses.rel_ac ? "TRUE" : "FALSE") + " casBeforeUp=" + before + " srvUp=" + (srv_up ? "TRUE" : "FALSE")
		   + " ended=" + (ended ? "TRUE" : "FALSE") + " handles=" + std::to_string (handles);
	    // on a path of the mutant with one client state for every session, a session reads the first one's
	    const int c = m_path.constant ("Mutant") == "\"shared_cl_state\"" ? 1 : s;
	    want = "clUp=" + at (model, "clUp", c) + " clDl=" + (at (model, "clDl", c).empty () ? "none" : "some") + " inTran="
		   + at (model, "inTran", s) + " casDefAC=" + at (model, "casDefAC", s) + " casRelAC=" + at (model, "casRelAC", s)
		   + " casBeforeUp=" + at (model, "casBeforeUp", s) + " srvUp=" + at (model, "srvUp", s) + " ended="
		   + (at (from, "trid", s) != at (model, "trid", s) && at (from, "st", s) == "run" ? "TRUE" : "FALSE")
		   + " handles=" + std::to_string (model_handles);
	    if (code != want)
	      {
		why = " session " + ses.name + " in the code: " + code + "; in the model: " + want + " (reply "
		      + std::to_string (result_of (ses.reply)) + ")";
		return false;
	      }
	  }
	// the lists of download handles the clients allocated: a session that ended has freed its own
	int lists = 0;
	for (const std::string &has : model_path::split (model.at ("clDlBuf"), ':'))
	  {
	    lists += has == "TRUE" ? 1 : 0;
	  }
	if (bridge_stream_download_lists () != lists)
	  {
	    why = " " + std::to_string (bridge_stream_download_lists ()) + " clients have a list of download handles in the code, "
		  + std::to_string (lists) + " in the model";
	    return false;
	  }
	return true;
      }

      const model_path::path &m_path;
      const int m_ns;
      std::map<int, session_of_model> m_session;
  };
}

TEST (StreamOwnershipPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  // the control daemon's rounds are the test's; a session without a connection expires after a second
  setenv ("CUBRID_UNIT_TEST_SESSION_STATE_TIMEOUT", "1", 1);
  setenv ("CUBRID_UNIT_TEST_SESSION_CONTROL_PERIOD", "3600", 1);
  ASSERT_NO_FATAL_FAILURE (register_kinds ());
  ASSERT_NO_FATAL_FAILURE (boot ());
  // no thread parks: a request is one step of this model
  model_path::scheduler::instance ().install ({ "none." });

  std::string why;
  std::size_t followed;
  bool holds;
  {
    stream_ownership_driver d (p);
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
      std::cerr << "usage: test_stream_ownership_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
