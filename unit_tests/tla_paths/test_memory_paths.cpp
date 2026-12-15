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
 * test_memory_paths.cpp - a session's memory limits and the server memory limit, along the paths of MemoryImpl
 *
 * The spec (tooling repository docs/tla/CBRD-27430-I8, MemoryImpl.tla) and its refinement map (MAP.md) take a
 * session from its connection through its requests, the hard limit, the reclaim or a yield, the five sections of
 * the retirement of its connection, a claim of the kept session and the session control daemon. This test boots
 * the server in-process on a database of its own; each model session (s1 a user outside the DBA group, s2 a DBA) is
 * served by two session threads in turn, the one that serves its connection and the one that retires the previous
 * one, which serve the requests the test writes on a socket pair with cas_process_request ():
 *   Connect and Claim are driver_session_run's start of a connection (a fresh login, or session_claim_kept_context
 *   and, without a kept context, a login into the session), with its login refusal; Act the swap into the kept
 *   context and the resume of its client;
 *   BeginStmt a PREPARE up to mem.request (mem.refused when the server memory limit refuses it), Grow what the
 *   statement's client half holds, by a unit of the model (UNIT bytes counted in the context's parser blocks),
 *   Hit the self check of a server call (mem.hit), ReplyStmt the rest of the request and its reply; BeginRel and
 *   ReplyRel an END_TRAN;
 *   Reclaim and Yield the end of the request loop (the reclaim decision, the drop decision of a yield), and
 *   DropBegin, KeepPub, FreeConn, Deact, DropEnd the sections of the retirement as driver_session_run runs them;
 *   Expire a round of the session control daemon; Sample what the "server-memory" daemon reads.
 * The soft and hard limits of the session's broker are Soft and Hard units and a half; a session's memory is
 * csc_memory_bytes () / UNIT.
 * After every step the code's state is compared with the model's: the sessions' contexts (live count, the memory,
 * the hard-limit and reclaim flags), the session states (reference, csc_p, csc_kept, csc_dropping), where the threads
 * are, and the server memory flag.
 *   - a witness path must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the end.
 *     The same test fails on a build with the defect planted (mutants/<Mutant>.patch).
 */

#include "model_path.hpp"

#include "adoption.hpp"
#include "authenticate.h"
#include "boot_cl.h"
#include "boot_sr.h"
#include "client_session_context.hpp"
#include "connection_sr.h"
#include "critical_section.h"
#include "db.h"
#include "error_code.h"
#include "error_manager.h"
#include "fault_injection.h"
#include "log_impl.h"
#include "log_manager.h"
#include "message_catalog.h"
#include "network_interface_cl.h"
#include "session.h"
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
#include <chrono>
#include <memory>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

// cas_execute.c, under CUBRID_UNIT_TEST_ENABLED
extern int bridge_ux_resume_client (int client_type, const char *db_name, const char *db_user,
				    const char *program_name);
// network_interface_sr.cpp: how deep the thread is in the server half
extern thread_local unsigned int db_on_server;

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  // a unit of session memory in the model; a session's own memory (its workspace, its reply buffer) stays far below
  const size_t UNIT = (size_t) 256 * 1024 * 1024;
  // max_server_memory_size of the test: Sample says the server is over it, or not
  const INT64 SERVER_LIMIT_KB = 1024 * 1024;

  const char *database ()
  {
    const char *name = getenv ("MEM_PATHS_DB");
    return name != nullptr ? name : "mempathsdb";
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
    // the server memory limit, set after the boot: no sampler daemon runs, Sample sets what it read
    prm_set_bigint_value (PRM_ID_MAX_SERVER_MEMORY_SIZE, SERVER_LIMIT_KB * 1024);
    bridge_session_server_memory_set (0);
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
    request &c (char v)
    {
      return raw (&v, 1);
    }
    request &z (const std::string &v)
    {
      return raw (v.c_str (), (int) v.size () + 1);
    }
  };

  // a session thread: it serves one connection, then retires it
  struct thread_of_model
  {
    std::unique_ptr<model_path::actor> actor;
    std::string name;
    std::string site = model_path::scheduler::IDLE;
    THREAD_ENTRY *entry = nullptr;
    CSS_CONN_ENTRY *conn = nullptr;
    client_session_context *ctx = nullptr;	// its context: the one it made, or the one it claimed
    client_session_context *fresh = nullptr;	// the context a claim made before it found the kept one
    int fds[2] = { -1, -1 };	// [0] the thread's end, [1] the test's
    T_NET_BUF net_buf;
    int error = NO_ERROR;
    bool refused = false;	// its login was refused for the server memory limit
    std::string reply;
    bool decision = false;	// the outcome of its last decision (reclaim, detachable, drop, owned)
    bool active = false;	// it is inside the bracket of ctx
    bool client = false;	// its client is logged in or resumed
  };

  struct session_of_model
  {
    std::string name;
    bool dba = false;
    thread_of_model th[2];
    int srv = 0;		// the thread serving the connection
    int ret = -1;		// the thread retiring the previous connection
    SESSION_ID id = DB_EMPTY_SESSION;
    char key[SERVER_SESSION_KEY_SIZE];
    char secret[SESSION_SECRET_SIZE];
    struct session_state *state = nullptr;
    std::string grow_site;	// where the current statement grows: before its server work, or after it
    int sql = 0;		// statements prepared, each a new text (no statement cache hit)

    const char *user () const
    {
      return dba ? "DBA" : "U8P";
    }
  };

  class memory_driver
  {
    public:
      explicit memory_driver (const model_path::path &p)
	: m_path (p)
	, m_mutant (p.constant ("Mutant"))
	, m_live_base (bridge_csc_live_count ())
      {
	const std::string dba = p.constant ("Dba");
	for (int k = 1; k <= 2; k++)
	  {
	    session_of_model &ses = m_session[k];
	    ses.name = "s" + std::to_string (k);
	    ses.dba = dba.find (ses.name) != std::string::npos;
	    for (int t = 0; t < 2; t++)
	      {
		thread_of_model &th = ses.th[t];
		th.name = ses.name + (t == 0 ? "a" : "b");
		th.actor.reset (new model_path::actor (th.name));
		th.actor->post ([&th] { th.entry = claim (); });
	      }
	  }
	m_daemon.name = "d";
	m_daemon.actor.reset (new model_path::actor ("d"));
	m_daemon.actor->post ([this] { m_daemon.entry = claim (); });
	m_soft_kb = (int) (((size_t) std::stoi (p.constant ("Soft")) * UNIT + UNIT / 2) / 1024);
	m_hard_kb = (int) (((size_t) std::stoi (p.constant ("Hard")) * UNIT + UNIT / 2) / 1024);
	if (std::stoi (p.constant ("Soft")) == 0)
	  {
	    m_soft_kb = 0;
	  }
      }

      ~memory_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	for (auto &kv : m_session)
	  {
	    session_of_model &ses = kv.second;
	    // a retirement the path left half done goes to its end, then the serving connection ends
	    if (ses.ret >= 0)
	      {
		thread_of_model &r = ses.th[ses.ret];
		(void) r.actor->post ([&r, &ses] { finish_retirement (r, ses); });
	      }
	    thread_of_model &s = ses.th[ses.srv];
	    (void) s.actor->post ([&s] { end_connection (s); });
	  }
	for (auto &kv : m_session)
	  {
	    for (thread_of_model &th : kv.second.th)
	      {
		th.actor.reset ();
		bury (th.entry);
	      }
	  }
	m_daemon.actor.reset ();
	bury (m_daemon.entry);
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
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " " << m_path.steps[i].who ()
			  << std::endl;
	      }
	    if (!take (i, why) || !compare (i, why))
	      {
		if (trace)
		  {
		    std::cerr << model_path::scheduler::instance ().describe () << std::endl;
		  }
		return i;
	      }
	  }
	return i;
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

      static void bury (THREAD_ENTRY *e)
      {
	if (e != nullptr)
	  {
	    e->conn_entry = NULL;
	    e->tran_index = NULL_TRAN_INDEX;
	    e->m_status = cubthread::entry::status::TS_DEAD;
	  }
      }

      static std::string get (const std::map<std::string, std::string> &state, const std::string &name)
      {
	auto it = state.find (name);
	return it != state.end () ? it->second : std::string ();
      }

      static std::string of (const std::map<std::string, std::string> &state, const char *name, int k)
      {
	return get (state, std::string (name) + ".s" + std::to_string (k));
      }

      // ctx[c] of the model, c from 1
      static std::string ctx_of (const std::map<std::string, std::string> &state, int c)
      {
	const std::string dotted = get (state, "ctx." + std::to_string (c));
	if (!dotted.empty ())
	  {
	    return dotted;
	  }
	const std::vector<std::string> list = model_path::split (get (state, "ctx"), ':');
	return c >= 1 && (std::size_t) c <= list.size () ? list[c - 1] : std::string ();
      }

      // the session a step is about
      int session_of (std::size_t i) const
      {
	// the keys a step touched: a session's name, and the context numbers it changed
	for (const std::string &key : m_path.steps[i].keys)
	  {
	    if (key == "s1" || key == "s2")
	      {
		return key == "s1" ? 1 : 2;
	      }
	  }
	return 0;
      }

      // ----------------------------------------------------------------------------------------------------------
      // what the session threads run, as driver_session_run does

      // the CAS state of a session thread, as driver_session_run sets it before the login
      void slot_begin (thread_of_model &th)
      {
	char driver_header[SRV_CON_CLIENT_INFO_SIZE] = { 0 };
	cubconn::adoption::session_config config;

	memset (&config, 0, sizeof (config));
	// a broker's defaults (broker_config.h) for what a prepare reads
	config.statement_pooling = 1;
	config.max_prepared_stmt_count = 2000;
	config.session_timeout = 300;
	config.max_string_length = -1;
	config.long_query_time = 60000;
	config.long_transaction_time = 60000;
	config.appl_server_max_size = m_soft_kb;
	config.appl_server_hard_limit = m_hard_kb;
	memcpy (driver_header, SRV_CON_CLIENT_MAGIC_STR, strlen (SRV_CON_CLIENT_MAGIC_STR));
	driver_header[SRV_CON_MSG_IDX_CLIENT_TYPE] = CAS_CLIENT_JDBC;
	driver_header[SRV_CON_MSG_IDX_PROTO_VERSION] = (char) (CAS_PROTO_INDICATOR | CURRENT_PROTOCOL);
	driver_header[SRV_CON_MSG_IDX_FUNCTION_FLAG] = (char) (BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT);

	th.conn = css_make_conn (INVALID_SOCKET);
	th.conn->client_type = DB_CLIENT_TYPE_BROKER;
	(void) css_increment_num_conn (DB_CLIENT_TYPE_BROKER);
	css_insert_into_active_conn_list (th.conn);
	th.entry->conn_entry = th.conn;
	db_on_server = 0;
	cas_server_session_slot_begin (CAS_CLIENT_JDBC, CAS_MAKE_PROTO_VER (driver_header), driver_header, "mem_paths",
				       "127.0.0.1", &config);
	memset (&th.net_buf, 0, sizeof (th.net_buf));
	net_buf_init (&th.net_buf, CAS_MAKE_PROTO_VER (driver_header));
	th.net_buf.data = (char *) malloc (NET_BUF_ALLOC_SIZE);
	th.net_buf.alloc_size = NET_BUF_ALLOC_SIZE;
	memset (&req_info, 0, sizeof (req_info));
	req_info.client_version = CAS_MAKE_PROTO_VER (driver_header);
	memcpy (req_info.driver_info, driver_header, SRV_CON_CLIENT_INFO_SIZE);
	req_info.need_rollback = TRUE;
	is_first_request = true;
	(void) socketpair (AF_UNIX, SOCK_STREAM, 0, th.fds);
      }

      // after the login: the session's identity, and the refusal of driver_session_run at the server memory limit
      static void logged_in (thread_of_model &th, session_of_model &ses)
      {
	int used_mb, limit_mb;

	ses.id = db_get_session_id ();
	memcpy (ses.key, db_get_server_session_key (), SERVER_SESSION_KEY_SIZE);
	memcpy (ses.secret, db_get_session_secret (), SESSION_SECRET_SIZE);
	ses.state = th.conn->session_p;
	th.client = true;
	ux_get_default_setting ();
	th.refused = session_memory_server_refuses (&used_mb, &limit_mb);
      }

      // the user a later connection of the client must name to take the session up again (driver_session_run)
      static void remember_user (thread_of_model &th)
      {
	char *const user_name = db_get_user_name ();

	snprintf (th.ctx->connect_user, sizeof (th.ctx->connect_user), "%s", user_name != NULL ? user_name : "");
	db_string_free (user_name);
      }

      // Connect: a new connection logs in and its session adopts the thread's fresh context
      std::function<void ()> connect_work (thread_of_model &th, session_of_model &ses)
      {
	return [this, &th, &ses]
	{
	  th.ctx = new client_session_context ();
	  csc_activate (th.ctx);
	  th.active = true;
	  slot_begin (th);
	  AU_DISABLE_PASSWORDS ();
	  th.error = db_restart_ex ("mem_paths", database (), ses.user (), NULL, NULL, DB_CLIENT_TYPE_BROKER);
	  if (th.error != NO_ERROR)
	    {
	      return;
	    }
	  logged_in (th, ses);
	  remember_user (th);
	  if (!th.refused)
	    {
	      th.error = session_adopt_client_context (th.entry, th.ctx);
	    }
	};
      }

      // Claim: session_claim_kept_context; with the kept context the thread lets its fresh one go, without one it
      // logs in afresh into the session (apply_kept_session_id)
      std::function<void ()> claim_work (thread_of_model &th, session_of_model &ses)
      {
	return [this, &th, &ses]
	{
	  client_session_context *kept = NULL;

	  th.fresh = new client_session_context ();
	  th.ctx = th.fresh;
	  csc_activate (th.ctx);
	  th.active = true;
	  slot_begin (th);
	  AU_DISABLE_PASSWORDS ();
	  th.error = session_claim_kept_context (th.entry, ses.id, ses.key, ses.secret, &kept);
	  if (th.error != NO_ERROR)
	    {
	      return;
	    }
	  if (kept != NULL)
	    {
	      csc_deactivate ();
	      th.active = false;
	      csc_retire_and_delete (th.fresh);
	      th.fresh = nullptr;
	      th.ctx = kept;
	      return;
	    }
	  db_set_server_session_key (ses.key);
	  db_set_session_id (ses.id);
	  db_set_session_secret (ses.secret);
	  th.error = db_restart_ex ("mem_paths", database (), ses.user (), NULL, NULL, DB_CLIENT_TYPE_BROKER);
	  if (th.error != NO_ERROR)
	    {
	      return;
	    }
	  logged_in (th, ses);
	  remember_user (th);
	  if (!th.refused)
	    {
	      th.error = session_adopt_client_context (th.entry, th.ctx);
	    }
	  th.fresh = nullptr;
	};
      }

      // Act: the thread goes on in the kept context, and its client is resumed
      std::function<void ()> act_work (thread_of_model &th, session_of_model &ses)
      {
	return [&th, &ses]
	{
	  csc_activate (th.ctx);
	  th.active = true;
	  th.error = bridge_ux_resume_client (DB_CLIENT_TYPE_BROKER, database (), ses.user (), "mem_paths");
	  if (th.error == NO_ERROR)
	    {
	      logged_in (th, ses);
	    }
	};
      }

      // FreeConn: what driver_session_run's retire does from the session's end to css_free_conn
      static void free_connection (thread_of_model &th)
      {
	hm_srv_handle_table_final ();
	cas_server_session_slot_end ();
	if (th.conn->session_p != NULL)
	  {
	    db_on_server++;
	    session_destroy_attached_sessions (th.entry, th.conn->session_p, th.conn->client_id);
	    db_on_server--;
	  }
	if (th.client)
	  {
	    (void) boot_unregister_client (tm_Tran_index);
	    tm_Tran_index = NULL_TRAN_INDEX;
	    th.client = false;
	  }
	if (th.net_buf.data != NULL)
	  {
	    net_buf_destroy (&th.net_buf);
	  }
	memset (&th.net_buf, 0, sizeof (th.net_buf));
	th.entry->conn_entry = NULL;
	css_prepare_shutdown_conn (th.conn);
	css_free_conn (th.conn);
	th.conn = nullptr;
	th.entry->tran_index = NULL_TRAN_INDEX;
	for (int &fd : th.fds)
	  {
	    if (fd >= 0)
	      {
		close (fd);
		fd = -1;
	      }
	  }
      }

      // Disconnect, and the end of what the path left connected: rollback, the session ends with its connection
      static void end_connection (thread_of_model &th)
      {
	if (th.conn == nullptr)
	  {
	    return;
	  }
	if (!th.active)
	  {
	    // a claim the path left before its thread went on in the kept context (Act): the session stays kept, as
	    // driver_session_run leaves a claimed session whose login failed
	    csc_activate (th.ctx);
	    th.active = true;
	    session_rekeep_client_context (th.entry);
	  }
	else if (th.client && th.error == NO_ERROR && !th.refused)
	  {
	    (void) ux_end_tran (CCI_TRAN_ROLLBACK, false, true);
	    db_set_keep_session (false);
	    (void) ux_end_session ();
	    ux_stream_reset ();
	  }
	free_connection (th);
	csc_deactivate ();
	th.active = false;
	th.ctx = nullptr;
      }

      // the sections of a retirement the path did not take, in their order
      static void finish_retirement (thread_of_model &r, session_of_model &ses)
      {
	if (r.conn != nullptr)
	  {
	    db_set_keep_session (true);
	    (void) ux_end_session ();
	    free_connection (r);
	  }
	if (r.active)
	  {
	    csc_deactivate ();
	    r.active = false;
	  }
	r.ctx = nullptr;
	ses.ret = -1;
      }

      // ----------------------------------------------------------------------------------------------------------
      // the test's side of a session thread

      bool post (thread_of_model &th, std::function<void ()> work, const std::string &until, const char *what,
		 std::string &why)
      {
	if (th.site != model_path::scheduler::IDLE)
	  {
	    why = " " + th.name + " is at " + th.site + ", not free to " + what;
	    return false;
	  }
	th.site = th.actor->post (std::move (work));
	return go (th, until, what, why);
      }

      // lets the thread go on to the site named; the sites it passes on its way (a retire of a context it lets go, the
      // reply site of a request that ends) are not its stops, a refused request is
      bool go (thread_of_model &th, const std::string &until, const char *what, std::string &why)
      {
	for (int k = 0; k < 16 && th.site != until && !th.site.empty () && th.site != model_path::scheduler::IDLE
	     && th.site != "mem.refused" && ! (until == "mem.hit" && th.site == "mem.reply"); k++)
	  {
	    th.site = model_path::scheduler::instance ().advance (th.name);
	  }
	if (th.site != until)
	  {
	    why = " " + th.name + " went to " + (th.site.empty () ? "no site (it waits)" : th.site) + " to " + what
		  + ", not to " + until;
	    return false;
	  }
	return true;
      }

      bool send (thread_of_model &th, const request &rq, const char *what, std::string &why)
      {
	const uint32_t size = htonl ((uint32_t) rq.body.size ());
	char header[MSG_HEADER_SIZE] = { 0 };

	if (th.site != model_path::scheduler::IDLE)
	  {
	    why = " " + th.name + " is at " + th.site + ", not free to " + what;
	    return false;
	  }
	memcpy (header, &size, 4);
	if (write (th.fds[1], header, sizeof (header)) != (ssize_t) sizeof (header)
	    || write (th.fds[1], rq.body.data (), rq.body.size ()) != (ssize_t) rq.body.size ())
	  {
	    why = " the request could not be written";
	    return false;
	  }
	th.reply.clear ();
	thread_of_model *t = &th;
	th.site = th.actor->post ([t]
	{
	  (void) cas_process_request (t->fds[0], &t->net_buf, &req_info, INVALID_SOCKET);
	  is_first_request = false;
	});
	return true;
      }

      static void receive (thread_of_model &th)
      {
	struct pollfd pfd = { th.fds[1], POLLIN, 0 };
	char reply_header[MSG_HEADER_SIZE];
	uint32_t n;

	if (poll (&pfd, 1, 0) > 0 && read (th.fds[1], reply_header, sizeof (reply_header)) == (ssize_t) sizeof (reply_header))
	  {
	    memcpy (&n, reply_header, 4);
	    th.reply.resize (ntohl (n));
	    for (size_t got = 0; got < th.reply.size ();)
	      {
		const ssize_t r = read (th.fds[1], &th.reply[got], th.reply.size () - got);
		if (r <= 0)
		  {
		    break;
		  }
		got += (size_t) r;
	      }
	  }
      }

      // the n-th int of a reply (0: its result, negative for an error; 1: an error's code)
      static int int_of (const std::string &reply, int n)
      {
	uint32_t v = 0;
	if (reply.size () >= (size_t) (4 * n + 4))
	  {
	    memcpy (&v, reply.data () + 4 * n, 4);
	  }
	return (int) ntohl (v);
      }

      // does the statement whose BeginStmt is step i reach a Hit before its reply?
      bool statement_hits (std::size_t i, int k) const
      {
	for (std::size_t j = i + 1; j < m_path.steps.size (); j++)
	  {
	    if (session_of (j) != k)
	      {
		continue;
	      }
	    if (m_path.steps[j].action == "Hit")
	      {
		return true;
	      }
	    if (m_path.steps[j].action == "ReplyStmt")
	      {
		return false;
	      }
	  }
	return true;	// the path ends inside the statement: it grows where a server call can see it
      }

      void leave (session_of_model &ses)
      {
	ses.ret = ses.srv;
	ses.srv = 1 - ses.srv;
      }

      // ----------------------------------------------------------------------------------------------------------

      bool take (std::size_t i, std::string &why)
      {
	static const std::string IDLE = model_path::scheduler::IDLE;
	const std::string &action = m_path.steps[i].action;
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;

	if (action == "Finished")
	  {
	    return true;
	  }
	if (action == "Sample")
	  {
	    bridge_session_server_memory_set (to.at ("over") == "TRUE" ? 2 * SERVER_LIMIT_KB : 0);
	    return true;
	  }
	const int k = session_of (i);
	if (k == 0)
	  {
	    why = " no session for step " + action;
	    return false;
	  }
	session_of_model &ses = m_session[k];
	thread_of_model &srv = ses.th[ses.srv];

	if (action == "Connect")
	  {
	    if (!post (srv, connect_work (srv, ses), IDLE, "connect", why))
	      {
		return false;
	      }
	    if (srv.error != NO_ERROR || srv.refused)
	      {
		why = " the login " + std::string (srv.refused ? "was refused for the server memory limit" : "failed: ")
		      + (srv.refused ? "" : std::to_string (srv.error));
		return false;
	      }
	    return true;
	  }
	if (action == "Claim")
	  {
	    if (!post (srv, claim_work (srv, ses), IDLE, "claim the kept session", why))
	      {
		return false;
	      }
	    if (srv.error != NO_ERROR || srv.refused)
	      {
		why = " the claim " + std::string (srv.refused ? "logged in and was refused for the server memory limit"
						   : "failed: " + std::to_string (srv.error));
		return false;
	      }
	    return true;
	  }
	if (action == "Act")
	  {
	    if (!post (srv, act_work (srv, ses), IDLE, "go on in the kept context", why))
	      {
		return false;
	      }
	    if (srv.error != NO_ERROR || srv.refused)
	      {
		why = " the resume " + std::string (srv.refused ? "was refused for the server memory limit"
						    : "failed: " + std::to_string (srv.error));
		return false;
	      }
	    return true;
	  }
	if (action == "BeginStmt")
	  {
	    ses.grow_site = statement_hits (i, k) ? "mem.request" : "mem.reply";
	    const std::string sql = "select count(*) from db_root where " + std::to_string (++ses.sql) + " > 0";
	    // PREPARE, flag 0, no auto-commit
	    return send (srv, request (CAS_FC_PREPARE).z (sql).c (0).c (0), "prepare", why)
		   && go (srv, "mem.request", "start the statement", why);
	  }
	if (action == "Grow")
	  {
	    if (ses.grow_site == "mem.reply" && srv.site == "mem.request"
		&& !go (srv, "mem.reply", "do the statement's server work", why))
	      {
		return false;
	      }
	    srv.ctx->parser_block_bytes += UNIT;
	    return true;
	  }
	if (action == "Hit")
	  {
	    return go (srv, "mem.hit", "find the session over its hard limit", why);
	  }
	if (action == "ReplyStmt")
	  {
	    const bool hit = from.at ("hit.s" + std::to_string (k)) == "TRUE";
	    if (!go (srv, IDLE, "reply", why))
	      {
		return false;
	      }
	    receive (srv);
	    const int result = int_of (srv.reply, 0), code = int_of (srv.reply, 1);
	    if (hit != (result < 0 && code == ER_SESSION_MEMORY_HARD_LIMIT))
	      {
		why = " the reply is " + std::to_string (result) + " (" + std::to_string (code) + "), the model's statement "
		      + (hit ? "failed for the hard limit" : "succeeded");
		return false;
	      }
	    if (!hit && result < 0)
	      {
		why = " the statement failed: " + std::to_string (code);
		return false;
	      }
	    return true;
	  }
	if (action == "BeginRel")
	  {
	    return send (srv, request (CAS_FC_END_TRAN).c (CCI_TRAN_COMMIT), "commit", why)
		   && go (srv, "mem.request", "start the commit", why);
	  }
	if (action == "ReplyRel")
	  {
	    if (!go (srv, IDLE, "reply to the commit", why))
	      {
		return false;
	      }
	    receive (srv);
	    if (int_of (srv.reply, 0) < 0)
	      {
		why = " the commit failed: " + std::to_string (int_of (srv.reply, 1));
		return false;
	      }
	    return true;
	  }
	if (action == "Reclaim")
	  {
	    thread_of_model *t = &srv;
	    if (!post (srv, [t]
	    {
	      t->decision = cubconn::adoption::bridge_connection_is_detachable () && cas_server_memory_reclaim_due ();
		if (t->decision)
		  {
		    cas_server_memory_loop_end ();
		  }
	      }, IDLE, "decide the reclaim", why))
	    {
	      return false;
	    }
	    if (!srv.decision)
	      {
		why = " the code does not reclaim here";
		return false;
	      }
	    leave (ses);
	    return true;
	  }
	if (action == "Yield")
	  {
	    thread_of_model *t = &srv;
	    bool detachable = false;
	    if (!post (srv, [t, &detachable]
	    {
	      detachable = cubconn::adoption::bridge_connection_is_detachable ();
		t->decision = cas_server_memory_over_soft ();
		cas_server_memory_loop_end ();
	      }, IDLE, "decide the yield's drop", why))
	    {
	      return false;
	    }
	    const bool drop = to.at ("drop.s" + std::to_string (k)) == "TRUE";
	    if (!detachable || srv.decision != drop)
	      {
		why = std::string (" the code ") + (!detachable ? "cannot yield here" : srv.decision ? "drops the context"
						    : "keeps the context") + ", drop=" + (drop ? "TRUE" : "FALSE") + " in the model";
		return false;
	      }
	    leave (ses);
	    return true;
	  }
	if (ses.ret < 0)
	  {
	    if (action == "Disconnect")
	      {
		return post (srv, [&srv] { end_connection (srv); }, IDLE, "end the connection", why);
	      }
	    if (action == "Expire")
	      {
		return expire (i, k, why);
	      }
	    why = " no retirement for step " + action;
	    return false;
	  }
	thread_of_model &r = ses.th[ses.ret];
	if (action == "DropBegin")
	  {
	    return post (r, [&r] { session_drop_client_context_begin (r.entry); }, IDLE, "begin to drop", why);
	  }
	if (action == "KeepPub")
	  {
	    return post (r, []
	    {
	      db_set_keep_session (true);
	      (void) ux_end_session ();
	    }, IDLE, "keep the session", why);
	  }
	if (action == "FreeConn")
	  {
	    return post (r, [&r] { free_connection (r); }, IDLE, "free the connection", why);
	  }
	if (action == "Deact")
	  {
	    if (!post (r, [&r]
	    {
	      csc_deactivate ();
		r.active = false;
	      }, IDLE, "leave the bracket", why))
	    {
	      return false;
	    }
	    // the daemon's retire of a context it removed waited for the bracket: it deletes the context now
	    const int c = std::stoi (from.at ("rc.s" + std::to_string (k)));
	    if (c != 0 && ctx_of (from, c) == "dying" && !go (m_daemon, IDLE, "delete the context", why))
	      {
		return false;
	      }
	    if (to.at ("drop.s" + std::to_string (k)) != "TRUE")
	      {
		r.ctx = nullptr;
		ses.ret = -1;
	      }
	    return true;
	  }
	if (action == "DropEnd")
	  {
	    const int c = std::stoi (from.at ("rc.s" + std::to_string (k)));
	    const bool deletes = ctx_of (from, c) != ctx_of (to, c)
				 || (get (to, "ghost").find ("doubleFree") != std::string::npos
				     && get (from, "ghost").find ("doubleFree") == std::string::npos);
	    thread_of_model *t = &r;
	    session_of_model *s = &ses;
	    const std::string until = ctx_of (to, c) == "dying" ? "csc.retire" : IDLE;
	    if (!post (r, [t, s]
	    {
	      t->decision = session_drop_client_context_end (t->entry, s->id, t->ctx);
		if (t->decision)
		  {
		    csc_retire_and_delete (t->ctx);
		  }
	      }, until, "end the drop", why))
	    {
	      return false;
	    }
	    if (r.decision != deletes)
	      {
		why = std::string (" the code ") + (r.decision ? "deletes" : "keeps") + " the context, the model "
		      + (deletes ? "deletes" : "keeps") + " it";
		return false;
	      }
	    r.ctx = nullptr;
	    ses.ret = -1;
	    return true;
	  }
	if (action == "Disconnect")
	  {
	    return post (srv, [&srv] { end_connection (srv); }, IDLE, "end the connection", why);
	  }
	if (action == "Expire")
	  {
	    return expire (i, k, why);
	  }
	why = " no driver step for action " + action;
	return false;
      }

      // a round of the session control daemon that removes session k: the others with no reference are used just
      // before, so that only k's timeout ran out
      bool expire (std::size_t i, int k, std::string &why)
      {
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	const int c = std::stoi (from.at ("cscp.s" + std::to_string (k)));
	std::vector<session_of_model *> others;

	usleep (1200 * 1000);	// session_state_timeout (the test's environment gives it in seconds) passes
	for (int o = 1; o <= 2; o++)
	  {
	    if (o != k && of (from, "sess", o) == "TRUE" && of (from, "ref", o) == "0" && m_session[o].state != nullptr)
	      {
		others.push_back (&m_session[o]);
	      }
	  }
	const std::string until = c != 0 && ctx_of (to, c) == "dying" ? "csc.retire" : model_path::scheduler::IDLE;
	thread_of_model &d = m_daemon;
	if (!post (d, [&d, others]
	{
	  for (session_of_model *other : others)
	      {
		const unsigned int save_on_server = db_on_server;
		d.conn = css_make_conn (INVALID_SOCKET);
		d.conn->client_type = DB_CLIENT_TYPE_BROKER;
		(void) css_increment_num_conn (DB_CLIENT_TYPE_BROKER);
		css_insert_into_active_conn_list (d.conn);
		d.entry->conn_entry = d.conn;
		db_on_server = 1;
		(void) session_check_session (d.entry, other->id, other->secret);
		d.entry->conn_entry = NULL;
		css_prepare_shutdown_conn (d.conn);
		css_free_conn (d.conn);
		d.conn = nullptr;
		db_on_server = save_on_server;
	      }
	    d.error = bridge_session_remove_expired_sessions (d.entry);
	  }, until, "remove the session", why))
	{
	  return false;
	}
	m_session[k].state = nullptr;
	return true;
      }

      // ----------------------------------------------------------------------------------------------------------

      bool compare (std::size_t i, std::string &why)
      {
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	int used_mb, limit_mb;

	if (session_server_memory_refuses (&used_mb, &limit_mb) != (to.at ("over") == "TRUE"))
	  {
	    why = " the server memory flag differs from over=" + to.at ("over");
	    return false;
	  }
	int live = 0;
	for (int c = 1; c <= 4; c++)
	  {
	    const std::string v = ctx_of (to, c);
	    live += v == "live" || v == "dying" ? 1 : 0;
	  }
	if (bridge_csc_live_count () - m_live_base != live)
	  {
	    why = " " + std::to_string (bridge_csc_live_count () - m_live_base) + " contexts exist in the code, "
		  + std::to_string (live) + " in the model";
	    return false;
	  }
	for (int k = 1; k <= 2; k++)
	  {
	    session_of_model &ses = m_session[k];
	    const std::string st = of (to, "st", k);
	    const std::string sk = "s" + std::to_string (k);
	    if (of (to, "sess", k) == "TRUE" && ses.state != nullptr)
	      {
		int ref;
		client_session_context *csc;
		bool kept;
		(void) bridge_session_peek (ses.state, &ref, &csc, &kept);
		const bool dropping = bridge_session_csc_dropping (ses.state);
		if ((ref > 0) != (of (to, "ref", k) != "0") || kept != (of (to, "kept", k) == "TRUE")
		    || (csc != nullptr) != (of (to, "cscp", k) != "0") || dropping != (of (to, "dropping", k) == "TRUE"))
		  {
		    why = " session " + sk + " has ref " + std::to_string (ref) + ", " + (csc != nullptr ? "a" : "no") + " context, kept "
			  + (kept ? "TRUE" : "FALSE") + ", dropping " + (dropping ? "TRUE" : "FALSE") + " in the code; ref="
			  + of (to, "ref", k) + " cscp=" + of (to, "cscp", k) + " kept=" + of (to, "kept", k) + " dropping="
			  + of (to, "dropping", k) + " in the model";
		    return false;
		  }
		// the memory a kept session holds in its context
		if (st == "kept" && csc != nullptr && of (to, "rp", k) == "-")
		  {
		    const int units = (int) (csc_memory_bytes (csc) / UNIT);
		    if (std::to_string (units) != std::to_string (std::stoi (of (to, "pin", k)) + std::stoi (of (to, "loose", k))))
		      {
			why = " kept session " + sk + " holds " + std::to_string (units) + " units in the code";
			return false;
		      }
		  }
	      }
	    if (st == "att" && of (to, "act", k) == "TRUE")
	      {
		thread_of_model &srv = ses.th[ses.srv];
		const int units = (int) (csc_memory_bytes (srv.ctx) / UNIT);
		const int model = std::stoi (of (to, "pin", k)) + std::stoi (of (to, "loose", k));
		if (units != model || srv.ctx->mem_hard_hit != (of (to, "hit", k) == "TRUE")
		    || srv.ctx->mem_reclaim_due != (of (to, "due", k) == "TRUE"))
		  {
		    why = " session " + sk + " has " + std::to_string (units) + " units, hit " + (srv.ctx->mem_hard_hit ? "TRUE" : "FALSE")
			  + ", due " + (srv.ctx->mem_reclaim_due ? "TRUE" : "FALSE") + " in the code; " + std::to_string (model)
			  + " units, hit=" + of (to, "hit", k) + " due=" + of (to, "due", k) + " in the model";
		    return false;
		  }
		// C2 on the code: an END_TRAN of an open transaction is not refused (Mutant refuse_commit refuses it)
		if (srv.site == model_path::scheduler::IDLE && of (to, "req", k) == "none"
		    && (of (to, "tran", k) == "TRUE" || of (to, "fresh", k) == "TRUE") && to.at ("over") == "TRUE" && !ses.dba)
		  {
		    bool refused = false;
		    (void) srv.actor->post ([&refused] { refused = cas_server_memory_refuses_statement (CAS_FC_END_TRAN); });
		    if (refused != (m_mutant == "\"refuse_commit\""))
		      {
			why = std::string (" the code ") + (refused ? "refuses" : "takes") + " the session's END_TRAN at the limit";
			return false;
		      }
		  }
	      }
	  }
	return true;
      }

      const model_path::path &m_path;
      const std::string m_mutant;
      const int m_live_base;	// the contexts that exist before the path: the server's shared one
      int m_soft_kb = 0, m_hard_kb = 0;
      std::map<int, session_of_model> m_session;
      thread_of_model m_daemon;
  };
}

TEST (MemoryPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  // the control daemon's rounds are the test's; a session without a connection expires after a second
  setenv ("CUBRID_UNIT_TEST_SESSION_STATE_TIMEOUT", "1", 1);
  setenv ("CUBRID_UNIT_TEST_SESSION_CONTROL_PERIOD", "3600", 1);
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "mem.", "csc.retire" });

  std::string why;
  std::size_t followed;
  {
    memory_driver d (p);
    followed = d.follow (why);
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
      std::cerr << "usage: test_memory_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
