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
 * test_cdc_session_paths.cpp - the owner of the server's CDC session driven along the paths of CdcSession
 *
 * The spec (tooling repository docs/tla/CBRD-27430-cdc, CdcSession.tla) and its refinement map (MAP.md) describe which
 * fold session owns the server's one CDC session (cdc_Session_owner), how a START_SESSION of another session takes it
 * over, and how the session that lost it ends itself. A path file is a TLC counterexample of one cfg, or a recorded
 * run of the instrumented build (CdcSessionTrace). This test boots the server in-process on a database of its own and
 * runs the model's sessions as actor threads, each with a connection entry with no socket and a client context, as
 * driver_session_run () makes them for a DIRECT_CONNECT of the CDC API:
 *   Open is the session's login (db_restart_ex as DBA, or as a user outside the DBA group for NonDba);
 *   Send has no code (the client sends); StartClaim, OpAdmit and EndReq are cdc_request () with START_SESSION,
 *     GET_LOGINFO and END_SESSION, parked at cdc.served between the work and the owner's second check; OpReply lets
 *     the request go on from there; a request whose session lost CDC ends the session, as FN_CLOSE_CONN does;
 *   StartEndPrev (mutants end_*) lets a START go on from the site its mutant adds (cdc.claimed);
 *   ClientGone is the session's end without END_SESSION.
 * After every step the code's state is compared with the model's: the owner (owner), each session's connection (st)
 * and the transaction slot it holds (slot, as a one-to-one map between the model's slots and the code's indexes).
 *   - a witness path, or a recorded run, must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) or a reject must be left by the code
 *     before the end. The same test fails on a build with the defect planted (the mutant's patch).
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
#include "network.h"
#include "network_interface_cl.h"
#include "network_interface_sr.h"
#include "object_representation.h"
#include "session.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "transaction_cl.h"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <memory>
#include <set>

// network_interface_sr.cpp: how deep the thread is in the server half
extern thread_local unsigned int db_on_server;

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *NON_DBA_USER = "CDCPATHN";

  const char *database ()
  {
    const char *name = getenv ("CDC_PATHS_DB");
    return name != nullptr ? name : "cdcpathsdb";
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
    ASSERT_GT (prm_get_integer_value (PRM_ID_SUPPLEMENTAL_LOG), 0) << "the CDC producer runs only with supplemental_log";
    // an error of a driven thread would dump its call stack through addr2line, longer than a step's wait (P25)
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
  }

  // a session of the model: its thread and its connection
  struct session_of_model
  {
    std::unique_ptr<model_path::actor> actor;
    std::string name;
    std::string user = "DBA";
    THREAD_ENTRY *entry = nullptr;
    CSS_CONN_ENTRY *conn = nullptr;
    client_session_context *ctx = nullptr;
    std::string st = "none";	// what the code made of its connection: none, open, closed
    int client_id = -1;
    int tran = NULL_TRAN_INDEX;
    int error = NO_ERROR;	// of its login, or of its last request
    bool lost = false;	// its last request found that the session does not own CDC
    bool closing = false;	// its connection was marked closed while its thread was in a request
    std::string site = model_path::scheduler::IDLE;	// where it is parked after its last step
  };

  class cdc_session_driver
  {
    public:
      explicit cdc_session_driver (const model_path::path &p)
	: m_path (p)
      {
	for (const char *set :
	     { "CdcS", "NonDba", "Other"
	     })
	  {
	    for (const std::string &name : names (p.constant (set)))
	      {
		session_of_model &ses = m_session[name];
		ses.name = name;
		ses.user = std::string (set) == "NonDba" ? NON_DBA_USER : "DBA";
		if (std::string (set) == "NonDba")
		  {
		    m_non_dba.insert (name);
		  }
		ses.actor.reset (new model_path::actor (name));
		ses.actor->post ([&ses] { ses.entry = claim (); });
	      }
	  }
      }

      ~cdc_session_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	for (auto &kv : m_session)
	  {
	    session_of_model &ses = kv.second;
	    (void) ses.actor->post ([&ses] { end_connection (ses); });
	    ses.actor.reset ();
	    if (ses.entry != nullptr)
	      {
		ses.entry->conn_entry = NULL;
		ses.entry->tran_index = NULL_TRAN_INDEX;
		ses.entry->m_status = cubthread::entry::status::TS_DEAD;
	      }
	  }
	// what the last owner left: a later path of the same process starts with no owner, as a new server does
	pthread_mutex_lock (&cdc_Session_owner.lock);
	cdc_Session_owner.fd = INVALID_SOCKET;
	cdc_Session_owner.client_id = -1;
	cdc_Session_owner.busy = false;
	pthread_mutex_unlock (&cdc_Session_owner.lock);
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
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " "
			  << m_path.steps[i].who () << std::endl;
	      }
	    if (!take (i, why) || !compare (i, why))
	      {
		return i;
	      }
	  }
	return i;
      }

      // C1 on the code's state: no session of a user outside the DBA group owns CDC
      bool invariants_hold (std::string &why)
      {
	const std::string owner = code_owner ();
	if (m_non_dba.count (owner) > 0)
	  {
	    why = " " + owner + " owns CDC and its user is outside the DBA group";
	    return false;
	  }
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

      // {"a", "b"} -> a, b
      static std::vector<std::string> names (const std::string &set)
      {
	std::vector<std::string> out;
	for (std::size_t at = set.find ('"'); at != std::string::npos; at = set.find ('"', at + 1))
	  {
	    const std::size_t end = set.find ('"', at + 1);
	    out.push_back (set.substr (at + 1, end - at - 1));
	    at = end;
	  }
	return out;
      }

      // as driver_session_run for a DIRECT_CONNECT of the CDC API, to where its request loop starts
      static void begin_connection (session_of_model &ses)
      {
	ses.ctx = new client_session_context ();
	csc_activate (ses.ctx);
	ses.conn = css_make_conn (INVALID_SOCKET);
	ses.conn->client_type = DB_CLIENT_TYPE_DEFAULT;
	(void) css_increment_num_conn (DB_CLIENT_TYPE_DEFAULT);
	css_insert_into_active_conn_list (ses.conn);
	ses.entry->conn_entry = ses.conn;
	ses.client_id = ses.conn->client_id;
	db_on_server = 0;
	AU_DISABLE_PASSWORDS ();
	ses.error = db_restart_ex ("cubrid_log_api", database (), ses.user.c_str (), NULL, NULL, DB_CLIENT_TYPE_DEFAULT);
	if (ses.error == NO_ERROR)
	  {
	    ses.error = session_adopt_client_context (ses.entry, ses.ctx);
	  }
	ses.tran = tm_Tran_index;
      }

      // as driver_session_run after its request loop
      static void end_connection (session_of_model &ses)
      {
	if (ses.conn == nullptr)
	  {
	    return;
	  }
	if (ses.error == NO_ERROR || tm_Tran_index != NULL_TRAN_INDEX)
	  {
	    if (ses.conn->session_p != NULL)
	      {
		db_on_server++;
		session_destroy_attached_sessions (ses.entry, ses.conn->session_p, ses.conn->client_id);
		db_on_server--;
	      }
	    if (tm_Tran_index != NULL_TRAN_INDEX)
	      {
		(void) boot_unregister_client (tm_Tran_index);
		tm_Tran_index = NULL_TRAN_INDEX;
	      }
	  }
	ses.entry->conn_entry = NULL;
	css_prepare_shutdown_conn (ses.conn);
	css_free_conn (ses.conn);
	ses.conn = nullptr;
	ses.entry->tran_index = NULL_TRAN_INDEX;
	csc_deactivate ();
	ses.tran = NULL_TRAN_INDEX;
      }

      // one CDC request of the session, served as cas_csql.cpp's CAS_CSQL_SUB_CDC serves it
      std::function<void ()> request_of (session_of_model &ses, int request)
      {
	return [this, &ses, request]
	{
	  char reply[CDC_REPLY_SIZE_MAX];
	  const char *answer = NULL;
	  int answer_size = 0;
	  bool lost = false;
	  char *data = request == NET_SERVER_CDC_START_SESSION ? m_start : NULL;
	  const int size = request == NET_SERVER_CDC_START_SESSION ? m_start_size : 0;
	  ses.error = cdc_request (request, data, size, reply, &answer, &answer_size, &lost);
	  ses.lost = lost;
	};
      }

      // what the CDC API's START carries (cubrid_log.c send_configurations): no user or table filter
      void pack_start ()
      {
	char *ptr = PTR_ALIGN (m_start_area, MAX_ALIGNMENT);
	m_start = ptr;
	ptr = or_pack_string (ptr, "DBA");
	ptr = or_pack_int (ptr, 512);	// max_log_item
	ptr = or_pack_int (ptr, 1);	// extraction_timeout
	ptr = or_pack_int (ptr, 0);	// all_in_cond
	ptr = or_pack_int (ptr, 0);	// extraction users
	ptr = or_pack_int (ptr, 0);	// extraction tables
	m_start_size = (int) (ptr - m_start);
      }

      // posts a request to the session and lets it go to want (a site, or IDLE)
      bool run_to (session_of_model &ses, int request, const std::string &want, std::string &why)
      {
	if (m_start == nullptr)
	  {
	    pack_start ();
	  }
	ses.site = ses.actor->post (request_of (ses, request));
	return go_to (ses, want, why);
      }

      bool go_to (session_of_model &ses, const std::string &want, std::string &why)
      {
	while (ses.site != want && (ses.site == "cdc.served" || ses.site == "cdc.refused")
	       && want == model_path::scheduler::IDLE)
	  {
	    ses.site = model_path::scheduler::instance ().advance (ses.name);
	  }
	if (ses.site != want)
	  {
	    why = " " + ses.name + " is at " + (ses.site.empty () ? "no site" : ses.site) + ", not at " + want;
	    return false;
	  }
	if (want == model_path::scheduler::IDLE && (ses.lost || ses.closing))
	  {
	    // FN_CLOSE_CONN: the session ends without a reply
	    close (ses);
	  }
	return true;
      }

      void close (session_of_model &ses)
      {
	ses.site = ses.actor->post ([&ses] { end_connection (ses); });
	ses.st = "closed";
	ses.lost = false;
	ses.closing = false;
      }

      // a recorded run names its steps by its events
      static std::string action_of (const std::string &action)
      {
	static const std::map<std::string, std::string> event =
	{
	  { "Claim", "StartClaim" }, { "Admit", "OpAdmit" }, { "Reply", "OpReply" }, { "Gone", "ClientGone" }
	};
	auto it = event.find (action);
	return it != event.end () ? it->second : action;
      }

      bool take (std::size_t i, std::string &why)
      {
	static const char *IDLE = model_path::scheduler::IDLE;
	const model_path::step &step = m_path.steps[i];
	const std::string action = action_of (step.action);
	const std::string who = step.who ();
	if (who.empty () || action == "StartReply" || action == "Send" || action == "Done")
	  {
	    // no code: a stutter (the end of a session the server closed), a START's second check (taken with its
	    // claim), or the client sending
	    return true;
	  }
	if (m_session.count (who) == 0)
	  {
	    why = " no session " + who;
	    return false;
	  }
	session_of_model &ses = m_session[who];
	const std::string pc = step.state.count ("pc." + who) ? step.state.at ("pc." + who) : "idle";
	const std::string st = step.state.at ("st." + who);

	if (action == "Open")
	  {
	    ses.site = ses.actor->post ([&ses] { begin_connection (ses); });
	    ses.st = ses.error == NO_ERROR ? "open" : "failed";
	    if (ses.error != NO_ERROR)
	      {
		why = " the login of " + who + " failed: " + std::to_string (ses.error);
		return false;
	      }
	    return true;
	  }
	if (action == "ClientGone")
	  {
	    if (ses.st == "closed" && st == "closed")
	      {
		// a recorded run's end of a session the server had ended at its request: a stutter
		return true;
	      }
	    if (ses.st != "open")
	      {
		why = " " + who + " has no open connection to end";
		return false;
	      }
	    close (ses);
	    return true;
	  }
	if (action == "StartClaim")
	  {
	    // a recorded run's claim names the owner it replaced
	    const std::string prev = code_owner ();
	    if (step.state.count ("ev_prev") > 0 && step.state.at ("ev_prev") != (prev == "nos" ? "c-1" : prev))
	      {
		why = " the claim of " + who + " replaced " + prev + ", not " + step.state.at ("ev_prev");
		return false;
	      }
	    // mutants end_*: the START parks after its claim, before it ends the old owner
	    return run_to (ses, NET_SERVER_CDC_START_SESSION, pc == "startEnd" ? "cdc.claimed" : IDLE, why);
	  }
	if (action == "StartEndPrev")
	  {
	    if (ses.site != "cdc.claimed")
	      {
		why = " " + who + " is not in a START after its claim";
		return false;
	      }
	    ses.site = model_path::scheduler::instance ().advance (ses.name);
	    return go_to (ses, IDLE, why);
	  }
	if (action == "OpAdmit")
	  {
	    // admitted: parked before the second check; refused: parked at cdc.refused, then the request ends the session
	    if (!run_to (ses, NET_SERVER_CDC_GET_LOGINFO, st == "closed" ? "cdc.refused" : "cdc.served", why))
	      {
		return false;
	      }
	    if (st == "closed")
	      {
		ses.site = model_path::scheduler::instance ().advance (ses.name);
		return go_to (ses, IDLE, why);
	      }
	    return true;
	  }
	if (action == "OpReply")
	  {
	    if (ses.site != "cdc.served")
	      {
		why = " " + who + " has no request to answer";
		return false;
	      }
	    ses.site = model_path::scheduler::instance ().advance (ses.name);
	    return go_to (ses, IDLE, why);
	  }
	if (action == "EndReq")
	  {
	    return run_to (ses, NET_SERVER_CDC_END_SESSION, IDLE, why);
	  }
	why = " no driver step for action " + step.action;
	return false;
      }

      // the session that owns CDC in the code, by the model's name ("nos": none)
      std::string code_owner ()
      {
	pthread_mutex_lock (&cdc_Session_owner.lock);
	const int id = cdc_Session_owner.client_id;
	pthread_mutex_unlock (&cdc_Session_owner.lock);
	if (id == -1)
	  {
	    return "nos";
	  }
	for (auto &kv : m_session)
	  {
	    if (kv.second.client_id == id && kv.second.st != "none")
	      {
		return kv.first;
	      }
	  }
	return "client " + std::to_string (id);
      }

      bool compare (std::size_t i, std::string &why)
      {
	const std::map<std::string, std::string> &model = m_path.steps[i].state;
	// a connection another session's thread marked closed (mutants end_*) is closed for its client; its thread ends
	// the session at its next read, or after the request it is serving
	for (auto &kv : m_session)
	  {
	    session_of_model &ses = kv.second;
	    if (ses.st == "open" && ses.conn != nullptr && ses.conn->status != CONN_OPEN)
	      {
		if (ses.site == model_path::scheduler::IDLE)
		  {
		    close (ses);
		  }
		else
		  {
		    ses.st = "closed";
		    ses.closing = true;
		  }
	      }
	  }
	std::string code = code_owner ();
	if (code != model.at ("owner"))
	  {
	    why = " owner: model " + model.at ("owner") + ", code " + code;
	    return false;
	  }
	for (auto &kv : m_session)
	  {
	    session_of_model &ses = kv.second;
	    const std::string want = model.at ("st." + kv.first);
	    if (ses.st != want)
	      {
		why = " st." + kv.first + ": model " + want + ", code " + ses.st;
		return false;
	      }
	    const std::string slot = model.at ("slot." + kv.first);
	    if (ses.st == "open")
	      {
		// the model's slot and the code's transaction index name each other one to one
		auto by_model = m_slot.find (slot);
		auto by_code = m_tran.find (ses.tran);
		if (by_model == m_slot.end () && by_code == m_tran.end ())
		  {
		    m_slot[slot] = ses.tran;
		    m_tran[ses.tran] = slot;
		  }
		else if (by_model == m_slot.end () || by_model->second != ses.tran)
		  {
		    why = " slot." + kv.first + ": model " + slot + ", code transaction index " + std::to_string (ses.tran)
			  + (by_code != m_tran.end () ? " (the model's " + by_code->second + ")" : "");
		    return false;
		  }
	      }
	  }
	return invariants_hold (why);
      }

      const model_path::path &m_path;
      std::map<std::string, session_of_model> m_session;
      std::set<std::string> m_non_dba;
      std::map<std::string, int> m_slot;	// the model's slot -> the code's transaction index
      std::map<int, std::string> m_tran;
      char m_start_area[256 + MAX_ALIGNMENT];
      char *m_start = nullptr;
      int m_start_size = 0;
  };

  // the user of NonDba: a member of PUBLIC only
  void make_non_dba_user ()
  {
    model_path::actor setup ("setup");
    int error = NO_ERROR;
    (void) setup.post ([&error]
    {
      THREAD_ENTRY *e = cubthread::get_manager ()->claim_entry ();
      e->register_id ();
      e->type = TT_SERVER;
      e->tran_index = NULL_TRAN_INDEX;
      e->m_status = cubthread::entry::status::TS_RUN;
      e->get_error_context ().register_thread_local ();
      client_session_context *ctx = new client_session_context ();
      csc_activate (ctx);
      CSS_CONN_ENTRY *conn = css_make_conn (INVALID_SOCKET);
      conn->client_type = DB_CLIENT_TYPE_DEFAULT;
      (void) css_increment_num_conn (DB_CLIENT_TYPE_DEFAULT);
      css_insert_into_active_conn_list (conn);
      e->conn_entry = conn;
      db_on_server = 0;
      AU_DISABLE_PASSWORDS ();
      error = db_restart_ex ("cdc_paths", database (), "DBA", NULL, NULL, DB_CLIENT_TYPE_DEFAULT);
      if (error == NO_ERROR)
	{
	  error = session_adopt_client_context (e, ctx);
	}
      if (error == NO_ERROR)
	{
	  int exists = 0;
	  (void) db_add_user (NON_DBA_USER, &exists);
	  error = db_commit_transaction ();
	}
      if (conn->session_p != NULL)
	{
	  db_on_server++;
	  session_destroy_attached_sessions (e, conn->session_p, conn->client_id);
	  db_on_server--;
	}
      if (tm_Tran_index != NULL_TRAN_INDEX)
	{
	  (void) boot_unregister_client (tm_Tran_index);
	  tm_Tran_index = NULL_TRAN_INDEX;
	}
      e->conn_entry = NULL;
      css_prepare_shutdown_conn (conn);
      css_free_conn (conn);
      csc_deactivate ();
      e->tran_index = NULL_TRAN_INDEX;
      e->m_status = cubthread::entry::status::TS_DEAD;
    });
    ASSERT_EQ (error, NO_ERROR);
  }
}

TEST (CdcSessionPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  // the server reads CUBRID_<PARAMETER> at its parameter load
  setenv ("CUBRID_SUPPLEMENTAL_LOG", "1", 1);
  ASSERT_NO_FATAL_FAILURE (boot ());
  ASSERT_NO_FATAL_FAILURE (make_non_dba_user ());
  // only the CDC request's sites park
  model_path::scheduler::instance ().install ({ "cdc." });

  std::string why;
  std::size_t followed;
  bool holds;
  {
    cdc_session_driver d (p);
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
      // the defect's path, or a reject's, must be left before its last state, with the invariants kept
      EXPECT_LT (followed, p.steps.size ()) << p.cfg << ": the code followed the path to the end";
      EXPECT_TRUE (holds) << p.cfg << " at step " << followed << ":" << why;
      if (followed < p.steps.size ())
	{
	  std::cout << p.cfg << ": the code left the path at step " << p.steps[followed].n << " ("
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
      std::cerr << "usage: test_cdc_session_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
