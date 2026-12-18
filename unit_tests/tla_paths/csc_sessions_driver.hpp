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
 * csc_sessions_driver.hpp - the driver of the paths of CscSessions (header only)
 *
 * The life of a session's client context, one model step at a time (see test_csc_sessions_paths.cpp). A model that
 * extends CscSessions with the work a session does inside its bracket (CscParams, MethodFold) derives its driver from
 * this one: take_work () takes the steps the model adds, compare_work () compares the state it adds.
 */

#ifndef _CSC_SESSIONS_DRIVER_HPP_
#define _CSC_SESSIONS_DRIVER_HPP_

#include "model_path.hpp"

#include "authenticate.h"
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
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "transaction_cl.h"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <memory>

// network_interface_cl.c, work_space.c, under CUBRID_UNIT_TEST_ENABLED
extern THREAD_ENTRY *bridge_enter_server (void);
extern void bridge_exit_server (THREAD_ENTRY *thread_p);
extern bool bridge_ws_area_is_live (void);
extern int bridge_ws_area_creations (void);
// network_interface_sr.cpp: how deep the thread is in the server half
extern thread_local unsigned int db_on_server;

namespace csc_paths
{
  // a thread of the model: an actor with a thread entry and, once it has one, a connection entry with no socket
  struct thread_of_model
  {
    std::unique_ptr<model_path::actor> actor;
    std::string name;
    std::string site = model_path::scheduler::IDLE;	// where it is parked after its last step
    THREAD_ENTRY *entry = nullptr;
    CSS_CONN_ENTRY *conn = nullptr;
    int error = NO_ERROR;	// of its last call
  };

  // what a session thread made: its context and the session its boot registered
  struct session_of_model
  {
    client_session_context *ctx = nullptr;
    struct session_state *state = nullptr;
    SESSION_ID id = DB_EMPTY_SESSION;
    char secret[SESSION_SECRET_SIZE];
  };

  class csc_sessions_driver
  {
    public:
      csc_sessions_driver (const model_path::path &p, const char *database)
	: m_path (p)
	, m_database (database)
	, m_n (std::stoi (p.constant ("N")))
	, m_live_base (bridge_csc_live_count ())
	, m_lazy (p.constant ("Mutant") == "\"lazy_init\"")
	, m_area_base (bridge_ws_area_creations ())
      {
	for (int t = 1; t <= m_n + 2; t++)
	  {
	    thread_of_model &th = m_thread[t];
	    th.name = t <= m_n ? std::to_string (t) : t == m_n + 1 ? "a" : "d";
	    th.actor.reset (new model_path::actor (th.name));
	    th.actor->post ([&th] { th.entry = claim (); });
	  }
      }

      virtual ~csc_sessions_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	// each thread runs what is left of its command, and a thread the path left inside a bracket leaves it as a
	// session thread does at its end: the server's shutdown retires an adopted context, and would wait for it
	for (int t = 1; t <= m_n + 1; t++)
	  {
	    thread_of_model &th = m_thread[t];
	    (void) th.actor->post ([&th]
	    {
	      if (bridge_csc_active () != NULL)
		{
		  if (th.conn != nullptr && tm_Tran_index != NULL_TRAN_INDEX)
		    {
		      (void) boot_unregister_client (tm_Tran_index);
		      tm_Tran_index = NULL_TRAN_INDEX;
		    }
		  disconnect (th);
		  csc_deactivate ();
		}
	      else
		{
		  disconnect (th);
		}
	    });
	    th.actor.reset ();
	  }
	m_thread[m_n + 2].actor.reset ();
	for (auto &kv : m_thread)
	  {
	    if (kv.second.entry != nullptr)
	      {
		kv.second.entry->conn_entry = NULL;
		kv.second.entry->tran_index = NULL_TRAN_INDEX;
		kv.second.entry->m_status = cubthread::entry::status::TS_DEAD;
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
	    if (!take (i, why) || !compare (m_path.steps[i].state, why))
	      {
		return i;
	      }
	  }
	return i;
      }

      // C1 and C5 on the code's own state: no bracket is held by a thread that is not inside it, and the contexts
      // that exist are the ones the test knows
      bool invariants_hold (std::string &why)
      {
	return true;
      }

    protected:
      // a step of a model that extends CscSessions (the work inside a session's bracket): none here
      virtual bool take_work (std::size_t i, int t, const std::string &action, std::string &why)
      {
	why = " no driver step for action " + action;
	return false;
      }

      // the step of thread t a recorded run did not log and that moved it nowhere: one with no code, here
      virtual std::string hidden_work (std::size_t i, int t) const
      {
	return "TDoneWork";
      }

      // the client boot of session t
      std::function<void ()> boot_work (int t, bool fail)
      {
	thread_of_model &th = m_thread[t];
	session_of_model &ses = m_session[t];
	const char *database = m_database;
	const char *user = user_of (t);
	return [&th, &ses, database, user]
	{
	  AU_DISABLE_PASSWORDS ();
	  th.error = db_restart_ex ("csc_paths", database, user, NULL, NULL, DB_CLIENT_TYPE_DEFAULT);
	  if (th.error == NO_ERROR)
	    {
	      ses.state = th.conn->session_p;
	      ses.id = db_get_session_id ();
	      memcpy (ses.secret, db_get_session_secret (), SESSION_SECRET_SIZE);
	    }
	};
      }

      // is thread t parked inside the work such a model gives it in its bracket?
      virtual bool in_work (int t)
      {
	return false;
      }

      // the user session t registers as
      virtual const char *user_of (int t)
      {
	return "DBA";
      }

      // the state such a model adds
      virtual bool compare_work (const std::map<std::string, std::string> &model, std::string &why)
      {
	return true;
      }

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

      static std::vector<std::string> by_index (const std::string &value)
      {
	return model_path::split (value, ':');
      }

      // the value of a variable for thread or session k (1-based)
      static std::string at (const std::map<std::string, std::string> &state, const char *name, int k)
      {
	return by_index (state.at (name))[k - 1];
      }

      // the thread a step is of: the one whose pc or work count it changed, else the session the step is about
      virtual int thread_of (std::size_t i) const
      {
	const int t = thread_of_life (i);
	if (t != 0)
	  {
	    return t;
	  }
	const std::string who = m_path.steps[i].who ();
	return !who.empty () && who.find_first_not_of ("0123456789") == std::string::npos ? std::stoi (who) : 0;
      }

      // the thread of CscSessions a step moves (0: none)
      int thread_of_life (std::size_t i) const
      {
	for (const char *name :
	     { "pc", "work"
	     })
	  {
	    const std::vector<std::string> from = by_index (m_path.steps[i - 1].state.at (name));
	    const std::vector<std::string> to = by_index (m_path.steps[i].state.at (name));
	    for (std::size_t k = 0; k < to.size (); k++)
	      {
		if (from[k] != to[k])
		  {
		    return (int) k + 1;
		  }
	      }
	  }
	const std::string &action = m_path.steps[i].action;
	if (action[0] == 'A' || action[0] == 'D')
	  {
	    return action[0] == 'A' ? m_n + 1 : m_n + 2;
	  }
	return 0;
      }

      // a recorded run names its steps by its events; the thread tells which action of the model an event is, and a
      // step the run did not log (Hidden) is told by where it takes its thread
      std::string action_of (std::size_t i, int t) const
      {
	static const std::map<std::string, std::string> session_event =
	{
	  { "New", "TNew" }, { "BootLock", "TBootLock" }, { "AreaCheck", "TAreaCheck" }, { "AreaMake", "TAreaMake" },
	  { "Reg", "TReg" }, { "Adopt", "TAdopt" }, { "End1", "TEnd1" }, { "End2", "TEnd2" }, { "Unreg", "TUnreg" },
	  { "Deact", "TDeact" }, { "Unlock", "TUnlock" }, { "Del", "TDel" }
	};
	static const std::map<std::string, std::string> daemon_event =
	{
	  { "Scan", "DScan" }, { "Uninit", "DUninit" }, { "Tear", "DTear" }, { "Erase", "DErase" }
	};
	const std::string &action = m_path.steps[i].action;
	if (t == 0)
	  {
	    return action;
	  }
	const std::string from = at (m_path.steps[i - 1].state, "pc", t);
	const std::string to = at (m_path.steps[i].state, "pc", t);
	if (from != to && (action.compare (0, 5, "TStep") == 0 || action.compare (0, 5, "DStep") == 0 || action == "NextP"
			   || action == "Hidden"))
	  {
	    // a model that extends CscSessions names a step of a session's or the daemon's life by its own wrapper
	    // (TStep5, DStep7, NextP), and its recorded runs do not log it (Hidden): which step it is, is told by where
	    // it takes its thread
	    static const std::map<std::string, std::string> step_from =
	    {
	      { "new", "TNew" }, { "act", "TAct" }, { "bootlk", "TBootLock" }, { "area", "TAreaCheck" },
	      { "area2", "TAreaMake" }, { "adopt", "TAdopt" }, { "end2", "TEnd2" }, { "unreg", "TUnreg" },
	      { "deact", "TDeact" }, { "unlock", "TUnlock" }, { "reread", "TReread" }, { "del", "TDel" },
	      { "na", "TNotAdopted" }, { "r_act", "TRAct" }, { "r_tear", "TRTear" },
	      { "d_scan", "DScan" }, { "d_uninit", "DUninit" }, { "d_act", "DAct" }, { "d_tear", "DTear" },
	      { "d_del", "DDel" }, { "d_erase", "DErase" }
	    };
	    if (from == "reg")
	      {
		return to == "adopt" ? "TReg" : "TBootFail";
	      }
	    if (from == "work")
	      {
		return to == "end2" ? "TEnd1" : "TDoneWork";
	      }
	    auto it = step_from.find (from);
	    return it != step_from.end () ? it->second : action;
	  }
	if (action == "Acquire")
	  {
	    return t == m_n + 2 ? "DAct" : t == m_n + 1 ? "AAct" : from == "r_act" ? "TRAct" : "TAct";
	  }
	if (action == "Hidden")
	  {
	    return from == "na" ? "TNotAdopted" : hidden_work (i, t);
	  }
	if (t <= m_n && session_event.count (action) != 0)
	  {
	    return session_event.at (action);
	  }
	if (t == m_n + 2 && daemon_event.count (action) != 0)
	  {
	    return daemon_event.at (action);
	  }
	return action;
      }

      bool post (thread_of_model &th, std::function<void ()> work, const char *until, const char *what, std::string &why)
      {
	if (th.site != model_path::scheduler::IDLE)
	  {
	    why = " " + th.name + " is at " + (th.site.empty () ? "no site" : th.site) + ", not free to " + what;
	    return false;
	  }
	th.site = th.actor->post (std::move (work));
	return arrived (th, until, what, why);
      }

      // lets the thread go on to the site named; the sites of the functions it passes on its way are not its stops
      bool go (thread_of_model &th, const char *until, const char *what, std::string &why)
      {
	for (int k = 0; k < 8; k++)
	  {
	    th.site = model_path::scheduler::instance ().advance (th.name);
	    if (th.site == until || th.site.empty () || th.site == model_path::scheduler::IDLE)
	      {
		break;
	      }
	  }
	return arrived (th, until, what, why);
      }

      static bool arrived (thread_of_model &th, const char *until, const char *what, std::string &why)
      {
	if (th.site != until)
	  {
	    why = " " + th.name + " went to " + (th.site.empty () ? "no site" : th.site) + " to " + what + ", not to " + until;
	    return false;
	  }
	return true;
      }

      // as driver_session_run: a connection entry with no socket, on which the thread is the in-process client
      static void connect (thread_of_model &th)
      {
	th.conn = css_make_conn (INVALID_SOCKET);
	th.conn->client_type = DB_CLIENT_TYPE_DEFAULT;
	(void) css_increment_num_conn (DB_CLIENT_TYPE_DEFAULT);
	css_insert_into_active_conn_list (th.conn);
	th.entry->conn_entry = th.conn;
	db_on_server = 0;
      }

      static void disconnect (thread_of_model &th)
      {
	if (th.conn != nullptr)
	  {
	    th.entry->conn_entry = NULL;
	    css_prepare_shutdown_conn (th.conn);
	    css_free_conn (th.conn);
	    th.conn = nullptr;
	  }
      }

      bool take (std::size_t i, std::string &why)
      {
	static const char *IDLE = model_path::scheduler::IDLE;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	const int t = thread_of (i);
	const std::string action = action_of (i, t);
	if (t == 0)
	  {
	    return action == "Finished" || take_work (i, t, action, why);
	  }
	thread_of_model &th = m_thread[t];
	const std::string pc = at (to, "pc", t);
	// the context the thread's step is about: its own, or the one of the session it was sent to
	const int c = t <= m_n ? t : std::stoi (at (to, "tgt", t));
	session_of_model &ses = m_session[c];

	if (m_lazy && (action == "TBootLock" || action == "TAreaCheck" || action == "TAreaMake"))
	  {
	    // the path of a session boot that creates the shared areas itself (A5 mutant lazy_init): the boot starts
	    // here and stops where it checks for the areas and where it creates them, which only that code has
	    if (action == "TBootLock")
	      {
		th.site = th.actor->post (boot_work (t, false));
		return true;
	      }
	    const char *want = action == "TAreaCheck" ? "csc.area" : "csc.area2";
	    if (th.site != want)
	      {
		why = " the boot of " + th.name + " is at " + (th.site.empty () ? "no site" : th.site) + ", not at " + want;
		return false;
	      }
	    th.site = model_path::scheduler::instance ().advance (th.name);
	    return true;
	  }
	if (action == "TBootLock" || action == "TAreaCheck" || action == "TAreaMake" || action == "TDoneWork"
	    || action == "ARead")
	  {
	    return true;	// no code of their own (ARead: the test reads the session's context when it activates it)
	  }
	if (action == "TNew")
	  {
	    return post (th, [&ses] { ses.ctx = new client_session_context (); }, IDLE, "make its context", why);
	  }
	if (action == "TAct")
	  {
	    return post (th, [&th, &ses] { csc_activate (ses.ctx); connect (th); }, IDLE, "enter its bracket", why);
	  }
	if (action == "TReg" || action == "TBootFail")
	  {
	    const bool fail = action == "TBootFail";
	    // a boot that fails after the shared areas are there: the workspace cannot get its table (ws_init's error path)
	    model_path::scheduler::instance ().set_choice ([fail] (const std::string &choice, const void *, bool computed)
	    {
	      return choice == "ws.init.no_memory" ? fail || computed : computed;
	    });
	    if (m_lazy)
	      {
		// the boot started at the boot lock and ran to its end
		if (th.site != IDLE)
		  {
		    why = " the boot of " + th.name + " is at " + th.site + ", not done";
		    return false;
		  }
	      }
	    else if (!post (th, boot_work (t, fail), IDLE, "boot its client", why))
	      {
		return false;
	      }
	    if ((th.error != NO_ERROR) != fail)
	      {
		why = " the client's boot returned " + std::to_string (th.error);
		return false;
	      }
	    return true;
	  }
	if (action == "TAdopt")
	  {
	    return post (th, [&th, &ses] { th.error = session_adopt_client_context (th.entry, ses.ctx); }, IDLE, "adopt", why);
	  }
	if (action == "TStmt")
	  {
	    return post (th, [] { db_invalidate_mvcc_snapshot_before_statement (); }, IDLE, "start a statement", why);
	  }
	if (action == "TEnter1" || action == "TEnter2")
	  {
	    return post (th, [&th] { (void) bridge_enter_server (); bridge_exit_server (th.entry); }, IDLE, "call the server",
			 why);
	  }
	if (action == "TRR")
	  {
	    // pt_class_pre_fetch asks for the RR lock unless the mirror says it is held
	    return post (th, []
	    {
	      if (tm_Tran_rep_read_lock == NULL_LOCK)
		{
		  (void) tran_lock_rep_read (S_LOCK);
		}
	    }, IDLE, "take the RR lock", why);
	  }
	if (action == "TFetch" || action == "AWork")
	  {
	    return post (th, [] { db_private_free (NULL, db_private_alloc (NULL, 64)); }, IDLE, "allocate", why);
	  }
	if (action == "TRollback")
	  {
	    return post (th, [] { (void) db_abort_transaction (); }, IDLE, "roll back", why);
	  }
	if (action == "TEnd1")
	  {
	    return post (th, [&th] { db_set_keep_session (false); th.error = db_end_session (); }, "session.destroy.locked",
			 "end its session", why);
	  }
	if (action == "TEnd2" || action == "AEnd2")
	  {
	    return go (th, IDLE, "end its session", why);
	  }
	if (action == "TUnreg")
	  {
	    return post (th, [&th]
	    {
	      (void) boot_unregister_client (tm_Tran_index);
	      tm_Tran_index = NULL_TRAN_INDEX;
	      disconnect (th);
	    }, IDLE, "unregister", why);
	  }
	if (action == "TDeact" || action == "ADeact")
	  {
	    return post (th, [] { csc_deactivate (); }, "csc.deact", "leave its bracket", why);
	  }
	if (action == "TUnlock" || action == "AUnlock")
	  {
	    return go (th, pc == "reread" || pc == "a_reread" ? "csc.reread" : "csc.unlocked", "unlock", why);
	  }
	if (action == "TReread" || action == "AReread")
	  {
	    // only a build with the old csc_deactivate has this step: it reads the orphan mark again after its unlock
	    return go (th, "csc.unlocked", "read the orphan mark again", why);
	  }
	if (action == "TDel" || action == "ADel")
	  {
	    return go (th, IDLE, "return from its bracket", why);
	  }
	if (action == "TNotAdopted")
	  {
	    // a context no session adopted is retired by its creator
	    return pc != "r_act" || post (th, [&ses] { csc_retire_and_delete (ses.ctx); }, "csc.retire", "retire", why);
	  }
	if (action == "TRAct" || action == "DAct")
	  {
	    return go (th, "csc.retire.active", "enter the bracket to retire", why);
	  }
	if (action == "TRTear")
	  {
	    return go (th, IDLE, "tear down and delete", why);
	  }
	if (action == "ARef")
	  {
	    if (pc == "done")
	      {
		return true;	// no session left to come to
	      }
	    return post (th, [&th, &ses]
	    {
	      connect (th);
	      db_on_server = 1;	// a request's thread, until it is inside the context
	      th.error = session_check_session (th.entry, ses.id, ses.secret);
	    }, IDLE, "take a reference", why) &&th.error == NO_ERROR;
	  }
	if (action == "AAct")
	  {
	    return post (th, [&ses] { csc_activate (ses.ctx); db_on_server = 0; }, IDLE, "enter the bracket", why);
	  }
	if (action == "AUnref")
	  {
	    return post (th, [&th] { disconnect (th); }, IDLE, "drop its reference", why);
	  }
	if (action == "DScan")
	  {
	    if (pc != "d_uninit")
	      {
		// nothing expired: the round ends, or there is none to make
		return th.site == IDLE || go (th, IDLE, "end its round", why);
	      }
	    if (th.site == "session.expire.erased")
	      {
		// the round goes on with the sessions it found expired; when the model's next one is not among them
		// (the test kept it alive, below) the round ends and the next one finds it
		th.site = model_path::scheduler::instance ().advance (th.name);
		if (th.site == "session.expire.locked")
		  {
		    return true;
		  }
		if (th.site != IDLE)
		  {
		    return arrived (th, "session.expire.locked", "find the next expired session", why);
		  }
	      }
	    // session_state_timeout (the test's environment gives it in seconds) passes
	    usleep (1200 * 1000);
	    // the daemon takes the expired sessions in the order of its table; the model's next one is the only one
	    // expired when the others were just used: a connection comes to each and goes (ARef and AUnref)
	    std::vector<session_of_model *> others;
	    for (int o = 1; o <= m_n; o++)
	      {
		if (o != c && at (to, "sst", o) == "live" && at (to, "ref", o) == "0" && m_session[o].state != nullptr)
		  {
		    others.push_back (&m_session[o]);
		  }
	      }
	    return post (th, [&th, others]
	    {
	      for (session_of_model *other : others)
		{
		  const unsigned int save_on_server = db_on_server;
		  connect (th);
		  db_on_server = 1;
		  (void) session_check_session (th.entry, other->id, other->secret);
		  disconnect (th);
		  db_on_server = save_on_server;
		}
	      th.error = bridge_session_remove_expired_sessions (th.entry);
	    }, "session.expire.locked", "find an expired session", why);
	  }
	if (action == "DUninit")
	  {
	    return go (th, pc == "d_act" ? "csc.retire" : "session.uninit.csc_done", "uninit the session", why);
	  }
	if (action == "DTear")
	  {
	    return go (th, "csc.retire.torn", "tear down", why);
	  }
	if (action == "DDel")
	  {
	    return go (th, "session.uninit.csc_done", "delete", why);
	  }
	if (action == "DErase")
	  {
	    return go (th, "session.expire.erased", "erase", why);
	  }
	return take_work (i, t, action, why);
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	static const std::map<std::string, std::string> site_of =
	{
	  { "end2", "session.destroy.locked" }, { "a_end2", "session.destroy.locked" },
	  { "unlock", "csc.deact" }, { "a_unlock", "csc.deact" }, { "del", "csc.unlocked" }, { "a_del", "csc.unlocked" },
	  { "reread", "csc.reread" }, { "a_reread", "csc.reread" },
	  { "r_act", "csc.retire" }, { "r_tear", "csc.retire.active" },
	  { "d_uninit", "session.expire.locked" }, { "d_act", "csc.retire" }, { "d_tear", "csc.retire.active" },
	  { "d_del", "csc.retire.torn" }, { "d_erase", "session.uninit.csc_done" }
	};
	int live = 0;

	for (int t = 1; t <= m_n + 2; t++)
	  {
	    const std::string pc = at (model, "pc", t);
	    auto it = site_of.find (pc);
	    std::string want = it != site_of.end () ? it->second : std::string (model_path::scheduler::IDLE);
	    if (m_lazy && (pc == "area" || pc == "area2"))
	      {
		want = "csc." + pc;	// the boot stopped where only a lazy_init build has a site
	      }
	    const std::string &site = m_thread[t].site;
	    // between two rounds the daemon is where its last erase left it
	    if (site != want && ! (t == m_n + 2 && site == "session.expire.erased" && want == model_path::scheduler::IDLE)
		&& ! (pc == "work" && in_work (t)))
	      {
		why = " " + m_thread[t].name + " is at " + (site.empty () ? "no site" : site) + ", the model at pc=" + pc;
		return false;
	      }
	  }
	for (int c = 1; c <= m_n; c++)
	  {
	    live += at (model, "cst", c) == "live" ? 1 : 0;
	  }
	// first: a context the code has deleted is not read below
	if (bridge_csc_live_count () - m_live_base != live)
	  {
	    why = " " + std::to_string (bridge_csc_live_count () - m_live_base) + " contexts exist in the code, "
		  + std::to_string (live) + " in the model";
	    return false;
	  }
	for (int c = 1; c <= m_n; c++)
	  {
	    const session_of_model &ses = m_session[c];
	    if (at (model, "cst", c) == "live")
	      {
		const bool held = bridge_csc_bracket_is_held (ses.ctx);
		if (held != (at (model, "owner", c) != "0"))
		  {
		    why = " the bracket of context " + std::to_string (c) + " is " + (held ? "held" : "free") + " in the code, owner="
			  + at (model, "owner", c) + " in the model";
		    return false;
		  }
		const bool orphaned = bridge_csc_is_orphaned (ses.ctx);
		if (orphaned != (at (model, "orphan", c) == "TRUE"))
		  {
		    why = " context " + std::to_string (c) + " is " + (orphaned ? "" : "not ") + "orphaned in the code, orphan="
			  + at (model, "orphan", c) + " in the model";
		    return false;
		  }
	      }
	    if (at (model, "sst", c) == "live" && ses.state != nullptr)
	      {
		int ref;
		client_session_context *adopted;
		bool kept;
		const bool unlocked = bridge_session_peek (ses.state, &ref, &adopted, &kept);
		// the session's pointer to a context the daemon retired goes with the retire; the model clears it with the erase
		const bool retired = m_thread[m_n + 2].site == "session.uninit.csc_done"
				     && at (model, "tgt", m_n + 2) == std::to_string (c);
		if (std::to_string (ref) != at (model, "ref", c)
		    || (!retired && (adopted != nullptr) != (at (model, "cscp", c) != "0"))
		    || unlocked != (at (model, "smx", c) == "0"))
		  {
		    why = " session " + std::to_string (c) + " has ref " + std::to_string (ref) + ", " + (adopted != nullptr ? "a" : "no")
			  + " context and its mutex " + (unlocked ? "free" : "held") + " in the code; ref=" + at (model, "ref", c) + " cscp="
			  + at (model, "cscp", c) + " smx=" + at (model, "smx", c) + " in the model";
		    return false;
		  }
	      }
	  }
	// the shared areas the sessions' boots created (the server's boot creates them before the test, so none)
	if (m_lazy && std::to_string (bridge_ws_area_creations () - m_area_base) != model.at ("areaCnt"))
	  {
	    why = " the sessions created the shared areas " + std::to_string (bridge_ws_area_creations () - m_area_base)
		  + " times in the code, areaCnt=" + model.at ("areaCnt") + " in the model";
	    return false;
	  }
	// since the server's boot creates them, the shared areas exist before the model's first session makes them
	if (model.at ("areaCnt") != "0" && bridge_ws_area_is_live () != (model.at ("areaLive") == "TRUE"))
	  {
	    why = std::string (" the shared areas ") + (bridge_ws_area_is_live () ? "exist" : "are gone") +
		  " in the code, areaLive="
		  + model.at ("areaLive") + " in the model";
	    return false;
	  }
	// a free into a heap its chunk did not come from aborts the process (mspace_free): the code did none
	if (model.at ("badFree") == "TRUE")
	  {
	    why = " the model freed a chunk into a foreign heap; the code did not (it aborts on one)";
	    return false;
	  }
	// the client transaction flags of a session whose thread is in its bracket between two steps
	const bool shared = m_path.constant ("Mutant") == "\"shared_tm\"";
	for (int s = 1; s <= m_n; s++)
	  {
	    thread_of_model &th = m_thread[s];
	    if (th.site != model_path::scheduler::IDLE || at (model, "active", s) == "0" || at (model, "connRef", s) != "TRUE")
	      {
		continue;
	      }
	    bool inv = false, mirror = false;
	    (void) th.actor->post ([&inv, &mirror]
	    {
	      inv = tm_Tran_invalidate_snapshot != 0;
	      mirror = tm_Tran_rep_read_lock != NULL_LOCK;
	    });
	    const std::string want_inv = shared ? model.at ("sharedInv") : at (model, "inv", s);
	    const std::string want_mirror = shared ? model.at ("sharedMir") : at (model, "rrMir", s);
	    if ((inv ? "TRUE" : "FALSE") != want_inv || (mirror ? "TRUE" : "FALSE") != want_mirror)
	      {
		why = " session " + std::to_string (s) + " has its snapshot flag " + (inv ? "set" : "clear") + " and its RR mirror "
		      + (mirror ? "set" : "clear") + " in the code; the model has " + want_inv + " and " + want_mirror;
		return false;
	      }
	  }
	return compare_work (model, why);
      }

      const model_path::path &m_path;
      const char *m_database;
      const int m_n;	// the sessions; thread n + 1 is the attacher, n + 2 the daemon
      const int m_live_base;	// the contexts that exist before the path: the server's shared one
      const bool m_lazy;	// the path makes the session boots create the shared areas (A5 mutant lazy_init)
      const int m_area_base;
      std::map<int, thread_of_model> m_thread;
      std::map<int, session_of_model> m_session;
  };
}

#endif /* _CSC_SESSIONS_DRIVER_HPP_ */
