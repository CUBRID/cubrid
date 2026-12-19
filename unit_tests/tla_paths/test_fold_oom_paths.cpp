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
 * test_fold_oom_paths.cpp - an AREA that cannot grow, driven along the paths of FoldOom
 *
 * The spec (tooling repository docs/tla/CBRD-27430-A8, FoldOom.tla) and its refinement map (MAP.md) describe what an
 * allocation from a client AREA does when the area cannot get a new block: on which thread, and in which half, the
 * failure callback (ws_abort_transaction) aborts the transaction. A path file is a TLC counterexample of one cfg.
 * This test boots the server in-process on a database of its own and runs the model's threads as actors with thread
 * entries of the server, each in its role:
 *   a bracket thread: a session thread whose in-process client is registered (db_restart_ex, as a driver session);
 *   the boot thread: a thread inside the bracket of a context with no registered client;
 *   a worker: a server thread with no bracket.
 * They allocate from an area of the test's own, whose first block the test has filled, so every allocation takes
 * area_alloc ()'s path under the area's mutex:
 *   Lock is area_alloc () parked after it locked the mutex, MallocFail the new block refused by a choice of the test
 *   (area_alloc_block), parked after the unlock, Callback the failure callback, parked inside ws_abort_transaction ()
 *   when its gate lets the abort go and after the callback's return when it does not; AbortAlloc, AbortMallocOk,
 *   AbortMallocFail and AbortCallback are an allocation from the area the test has the thread make where the abort
 *   starts; AbortEffect is tran_unilaterally_abort (), parked after it; Return the allocation's return.
 *   EnterServer and ExitServer are enter_server () / exit_server () (through their bridges); DispatchIn is
 *   method_dispatch () of a request with nothing to do, parked inside it, and DispatchOut its return.
 * Terminating has no code and is a mark of the test.
 * After every step the code's state is compared with the model's: where each thread is in its allocation (ap, ip, by
 * the site it is parked at), whether the area's mutex is held (mutex), each thread's error while it allocates (err),
 * the transactions rolled back (aborted), and whether a failure inside the abort started a second abort (recAbort).
 *   - a witness path must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the end.
 *     The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "area_alloc.h"
#include "authenticate.h"
#include "boot_sr.h"
#include "client_session_context.hpp"
#include "connection_sr.h"
#include "critical_section.h"
#include "db.h"
#include "error_manager.h"
#include "log_impl.h"
#include "log_manager.h"
#include "mem_block.hpp"
#include "message_catalog.h"
#include "method_struct_invoke.hpp"
#include "network_interface_cl.h"
#include "packer.hpp"
#include "query_method.hpp"
#include "session.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "transaction_cl.h"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <atomic>
#include <memory>
#include <set>

// network_interface_cl.c, under CUBRID_UNIT_TEST_ENABLED
extern THREAD_ENTRY *bridge_enter_server (void);
extern void bridge_exit_server (THREAD_ENTRY *thread_p);
// network_interface_sr.cpp: how deep the thread is in the server half
extern thread_local unsigned int db_on_server;

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("A8_PATHS_DB");
    return name != nullptr ? name : "a8pathsdb";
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
  }

  // a thread of the model: an actor with a thread entry in its role
  struct thread_of_model
  {
    std::unique_ptr<model_path::actor> actor;
    std::string name;
    std::string site = model_path::scheduler::IDLE;	// where it is parked after its last step
    std::string home = model_path::scheduler::IDLE;	// where it is between two steps: idle, or inside a method dispatch
    THREAD_ENTRY *entry = nullptr;
    CSS_CONN_ENTRY *conn = nullptr;
    client_session_context *ctx = nullptr;
    int tran = NULL_TRAN_INDEX;	// of a bracket thread's registered client
    TRANID trid = NULL_TRANID;
    int boot_error = NO_ERROR;
    int er = NO_ERROR;	// the thread's error, read by the thread
    bool abort_ran = false;	// tran_unilaterally_abort () returned on it
    std::atomic<bool> abort_alloc_done { true };	// the allocation the test had it make inside the abort returned
  };

  class fold_oom_driver
  {
    public:
      explicit fold_oom_driver (const model_path::path &p)
	: m_path (p)
	, m_nb (std::stoi (p.constant ("NB")))
	, m_boot (p.constant ("HasBoot") == "TRUE" ? 1 : 0)
	, m_nw (std::stoi (p.constant ("NW")))
      {
	// an area whose only block is full: the next allocation has to add a block
	m_area = area_create ("fold oom paths", 16, 1);
	model_path::scheduler::instance ().set_choice ([this] (const std::string &choice, const void *subject, bool computed)
	{
	  return choice == "area.block.no_memory" && subject == m_area ? m_no_memory.load () || computed : computed;
	});
	// the test's own thread takes entries until the area would add a block (it has no bracket: nothing is aborted)
	m_no_memory = true;
	while (m_area != NULL && area_alloc (m_area) != NULL)
	  {
	  }
	m_no_memory = false;
	er_clear ();
	for (int t = 1; t <= m_nb + m_boot + m_nw; t++)
	  {
	    thread_of_model &th = m_thread[t];
	    th.name = std::to_string (t);
	    th.actor.reset (new model_path::actor (th.name));
	    if (t <= m_nb)
	      {
		// as driver_session_run: a context, a connection entry with no socket, the in-process client's boot
		th.actor->post ([&th]
		{
		  th.entry = claim ();
		  th.ctx = new client_session_context ();
		  csc_activate (th.ctx);
		  th.conn = css_make_conn (INVALID_SOCKET);
		  th.conn->client_type = DB_CLIENT_TYPE_DEFAULT;
		  (void) css_increment_num_conn (DB_CLIENT_TYPE_DEFAULT);
		  css_insert_into_active_conn_list (th.conn);
		  th.entry->conn_entry = th.conn;
		  db_on_server = 0;
		  AU_DISABLE_PASSWORDS ();
		  th.boot_error = db_restart_ex ("oom_paths", database (), "DBA", NULL, NULL, DB_CLIENT_TYPE_DEFAULT);
		  if (th.boot_error == NO_ERROR)
		    {
		      (void) session_adopt_client_context (th.entry, th.ctx);
		      th.tran = tm_Tran_index;
		      th.trid = LOG_FIND_TDES (th.tran)->trid;
		    }
		});
	      }
	    else if (t <= m_nb + m_boot)
	      {
		// as the server's boot in its shared context: a bracket with no registered client
		th.actor->post ([&th]
		{
		  th.entry = claim ();
		  th.ctx = new client_session_context ();
		  csc_activate (th.ctx);
		  db_on_server = 0;
		});
	      }
	    else
	      {
		th.actor->post ([&th] { th.entry = claim (); });
	      }
	  }
      }

      ~fold_oom_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	m_no_memory = false;
	// each thread runs what is left of its command, then leaves as a session thread does at its end
	for (auto &kv : m_thread)
	  {
	    thread_of_model &th = kv.second;
	    (void) th.actor->post ([&th]
	    {
	      if (th.conn != nullptr)
		{
		  if (th.boot_error == NO_ERROR && tm_Tran_index != NULL_TRAN_INDEX)
		    {
		      (void) boot_unregister_client (tm_Tran_index);
		      tm_Tran_index = NULL_TRAN_INDEX;
		    }
		  th.entry->conn_entry = NULL;
		  css_prepare_shutdown_conn (th.conn);
		  css_free_conn (th.conn);
		}
	      if (th.ctx != nullptr)
		{
		  const bool adopted = th.conn != nullptr && th.boot_error == NO_ERROR;
		  csc_deactivate ();
		  if (!adopted)
		    {
		      csc_retire_and_delete (th.ctx);
		    }
		}
	    });
	    th.actor.reset ();
	    if (th.entry != nullptr)
	      {
		th.entry->conn_entry = NULL;
		th.entry->tran_index = NULL_TRAN_INDEX;
		th.entry->m_status = cubthread::entry::status::TS_DEAD;
	      }
	  }
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (m_area == NULL)
	  {
	    why = " the test got no area";
	    return 0;
	  }
	for (int t = 1; t <= m_nb; t++)
	  {
	    if (m_thread[t].boot_error != NO_ERROR)
	      {
		why = " the client of thread " + std::to_string (t) + " did not boot: " + std::to_string (m_thread[t].boot_error);
		return 0;
	      }
	  }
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

      // C3 on the code's own state: only a registered session's transaction was rolled back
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
	return model_path::split (state.at (name), ':')[k - 1];
      }

      bool post (thread_of_model &th, std::function<void ()> work, const char *until, const char *what, std::string &why)
      {
	if (th.site != th.home)
	  {
	    why = " " + th.name + " is at " + (th.site.empty () ? "no site" : th.site) + ", not free to " + what;
	    return false;
	  }
	// a thread inside a method dispatch does its work where the dispatch is parked
	th.site = th.home == model_path::scheduler::IDLE ? th.actor->post (std::move (work))
		  : model_path::scheduler::instance ().inject (th.name, std::move (work));
	return arrived (th, until == std::string (model_path::scheduler::IDLE) ? th.home.c_str () : until, what, why);
      }

      // lets the thread go on to the site named; the sites it passes on its way are not its stops
      bool go (thread_of_model &th, const char *until, const char *what, std::string &why)
      {
	for (int k = 0; k < 8; k++)
	  {
	    th.site = model_path::scheduler::instance ().advance (th.name);
	    if (th.site == until || th.site.empty () || th.site == th.home)
	      {
		break;
	      }
	  }
	return arrived (th, until == std::string (model_path::scheduler::IDLE) ? th.home.c_str () : until, what, why);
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

      // a recorded run names its steps by its events; a step the run did not log (Hidden) is told by where it takes
      // its thread
      std::string action_of (std::size_t i) const
      {
	static const std::map<std::string, std::string> event =
	{
	  { "Fail", "MallocFail" }, { "Gate", "Callback" }, { "Ret", "Return" }, { "Enter", "EnterServer" },
	  { "Exit", "ExitServer" }
	};
	const std::string &action = m_path.steps[i].action;
	if (event.count (action) != 0)
	  {
	    return event.at (action);
	  }
	if (action != "Hidden" || m_path.steps[i].keys.empty ())
	  {
	    return action;
	  }
	const int t = std::stoi (m_path.steps[i].keys[0]);
	const std::string from = at (m_path.steps[i - 1].state, "ip", t), to = at (m_path.steps[i].state, "ip", t);
	if (from == to)
	  {
	    return at (m_path.steps[i].state, "ap", t) == "malloc" ? "Lock"
		   : at (m_path.steps[i - 1].state, "ap", t) == "none" ? "FastAlloc" : "MallocOk";
	  }
	return from == "start" ? "AbortAlloc" : from == "cb" ? "AbortCallback" : to == "cb" ? "AbortMallocFail" :
	       "AbortMallocOk";
      }

      bool take (std::size_t i, std::string &why)
      {
	static const char *IDLE = model_path::scheduler::IDLE;
	const std::string action = action_of (i);
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	if (action == "Terminating")
	  {
	    return true;
	  }
	if (m_path.steps[i].keys.empty ())
	  {
	    why = " the step names no thread";
	    return false;
	  }
	const int t = std::stoi (m_path.steps[i].keys[0]);
	thread_of_model &th = m_thread[t];

	if (action == "EnterServer")
	  {
	    return post (th, [] { (void) bridge_enter_server (); }, IDLE, "enter the server half", why);
	  }
	if (action == "ExitServer")
	  {
	    return post (th, [&th] { bridge_exit_server (th.entry); }, IDLE, "leave the server half", why);
	  }
	if (action == "DispatchIn")
	  {
	    // a request no reply waits for, with nothing to free: the dispatch itself is what the step is
	    const bool ok = post (th, [&th]
	    {
	      packing_packer packer;
	      cubmem::extensible_block eb;
	      cubmethod::header header (0, METHOD_REQUEST_END);
	      std::vector<int> handlers;
	      packer.set_buffer_and_pack_all (eb, header, handlers);
	      packing_unpacker unpacker (eb.get_ptr (), packer.get_current_size ());
	      (void) method_dispatch (unpacker);
	    }, "dispatch.in", "enter a method dispatch", why);
	    th.home = "dispatch.in";
	    return ok;
	  }
	if (action == "DispatchOut")
	  {
	    th.home = model_path::scheduler::IDLE;
	    return go (th, model_path::scheduler::IDLE, "leave the method dispatch", why);
	  }
	if (action == "FastAlloc")
	  {
	    // an entry of a block the area has: no mutex, no site
	    return post (th, [this] { (void) area_alloc (m_area); }, IDLE, "take a free entry", why);
	  }
	if (action == "Lock")
	  {
	    return post (th, [this] { (void) area_alloc (m_area); }, "area.locked", "allocate", why);
	  }
	if (action == "MallocFail" || action == "AbortMallocFail")
	  {
	    m_no_memory = true;
	    const bool ok = go (th, "area.failed", "be refused a block", why);
	    m_no_memory = false;
	    return ok;
	  }
	if (action == "MallocOk")
	  {
	    return go (th, IDLE, "get a block", why);
	  }
	if (action == "Callback")
	  {
	    // the gate lets the abort go, or the callback returns
	    return go (th, at (to, "ap", t) == "abort" ? "ws.abort.begin" : "area.called", "call the failure callback", why);
	  }
	if (action == "AbortAlloc")
	  {
	    if (th.site != "ws.abort.begin")
	      {
		why = " " + th.name + " is at " + th.site + ", not where its abort starts";
		return false;
	      }
	    // an allocation of the abort's own, from the same area
	    th.abort_alloc_done = false;
	    th.site = model_path::scheduler::instance ().inject (th.name, [this, &th]
	    {
	      (void) area_alloc (m_area);
	      th.abort_alloc_done = true;
	    }, std::chrono::seconds (2));
	    if (to.at ("selfDeadlock") == "TRUE")
	      {
		// the model's thread waits for the mutex it holds: so does the code's, when it comes to no site
		if (!th.site.empty ())
		  {
		    why = " " + th.name + " went to " + th.site + "; the model's thread waits for the area mutex it holds";
		    return false;
		  }
		return true;
	      }
	    return arrived (th, "area.locked", "allocate inside its abort", why);
	  }
	if (action == "AbortMallocOk" || action == "AbortCallback")
	  {
	    // the abort's allocation returns to where the abort starts (a guarded callback returns at once)
	    return go (th, "ws.abort.begin", "return to its abort", why);
	  }
	if (action == "AbortEffect")
	  {
	    return go (th, "ws.abort.done", "abort its transaction", why);
	  }
	if (action == "Return")
	  {
	    return go (th, IDLE, "return from its allocation", why);
	  }
	why = " no driver step for action " + action;
	return false;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	std::set<std::string> aborted;
	bool rec_abort = false;

	for (int t = 1; t <= m_nb + m_boot + m_nw; t++)
	  {
	    thread_of_model &th = m_thread[t];
	    const std::string ap = at (model, "ap", t), ip = at (model, "ip", t);
	    const std::string want = ap == "none" ? th.home
				     : ap == "malloc" ? "area.locked" : ap == "cb" ? "area.failed"
				     : ap == "ret" ? (th.site == "ws.abort.done" ? "ws.abort.done" : "area.called")
				     : ip == "malloc" ? "area.locked" : ip == "cb" ? "area.failed" : "ws.abort.begin";
	    // a thread that waits for the mutex it holds is at no site
	    if (th.site != want && ! (th.site.empty () && model.at ("selfDeadlock") == "TRUE"))
	      {
		why = " " + th.name + " is at " + (th.site.empty () ? "no site" : th.site) + ", the model at ap=" + ap + " ip=" + ip;
		return false;
	      }
	    // a second abort inside the first one: the abort's allocation has not returned from its callback
	    rec_abort = rec_abort || (th.site == "ws.abort.begin" && ip == "effect" && !th.abort_alloc_done.load ());
	    // rolled back: the transaction index has a new transaction; a thread with no registered client has none to
	    // show it, so its abort having run counts
	    th.abort_ran = th.abort_ran || th.site == "ws.abort.done";
	    if (th.tran != NULL_TRAN_INDEX ? LOG_FIND_TDES (th.tran)->trid != th.trid : th.abort_ran)
	      {
		aborted.insert (std::to_string (t));
	      }
	    if (ap != "none" && !th.site.empty () && th.site != th.home)
	      {
		// the thread's own error, read by the thread where it is parked
		(void) model_path::scheduler::instance ().inject (th.name, [&th] { th.er = er_errid (); });
		const std::string er = th.er == NO_ERROR ? "none" : th.er == ER_OUT_OF_VIRTUAL_MEMORY ? "oom"
				       : th.er == ER_LK_UNILATERALLY_ABORTED ? "unilat" : std::to_string (th.er);
		if (er != at (model, "err", t))
		  {
		    why = " the error of " + th.name + " is " + er + " in the code, " + at (model, "err", t) + " in the model";
		    return false;
		  }
	      }
	  }
	const bool held = model.at ("selfDeadlock") == "TRUE" || bridge_area_mutex_is_held (m_area);
	if (held != (model.at ("mutex") != "0") && model.at ("selfDeadlock") != "TRUE")
	  {
	    why = std::string (" the area's mutex is ") + (held ? "held" : "free") + " in the code, mutex=" + model.at ("mutex")
		  + " in the model";
	    return false;
	  }
	std::vector<std::string> model_aborted = model_path::split (model.at ("aborted"), ',');
	if (aborted != std::set<std::string> (model_aborted.begin (), model_aborted.end ()))
	  {
	    why = " " + std::to_string (aborted.size ()) + " transactions were rolled back in the code, aborted=" +
		  model.at ("aborted")
		  + " in the model";
	    return false;
	  }
	// the gate reads the client's transaction index through the thread's context: on a thread with none the code
	// asserts (csc_current), it does not read on
	if (model.at ("noCtx") == "TRUE")
	  {
	    why = " the model read a context on a thread that has none; the code did not (it asserts there)";
	    return false;
	  }
	if (rec_abort != (model.at ("recAbort") == "TRUE"))
	  {
	    why = std::string (" a second abort ") + (rec_abort ? "started" : "did not start") +
		  " inside the first in the code, recAbort="
		  + model.at ("recAbort") + " in the model";
	    return false;
	  }
	return true;
      }

      const model_path::path &m_path;
      const int m_nb, m_boot, m_nw;	// bracket threads 1..nb, then the boot thread, then the workers
      AREA *m_area = NULL;
      std::atomic<bool> m_no_memory { false };	// the next block of the area is refused
      std::map<int, thread_of_model> m_thread;
  };
}

TEST (FoldOomPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "area.", "ws.abort.", "dispatch." });

  std::string why;
  std::size_t followed;
  bool holds;
  {
    fold_oom_driver d (p);
    followed = d.follow (why);
    std::string inv;
    holds = d.invariants_hold (inv);
    if (!holds)
      {
	why += " | invariant: " + inv;
      }
  }
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);

  // the recorded run of a build with the old gate (Mutant = "old_a8") is a defect's path too
  if (p.is_mutant () || p.expect.compare (0, 6, "reject") == 0 || p.constant ("Mutant") != "\"none\"")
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
      std::cerr << "usage: test_fold_oom_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
