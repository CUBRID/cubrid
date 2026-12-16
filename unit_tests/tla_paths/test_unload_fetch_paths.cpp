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
 * test_unload_fetch_paths.cpp - the fetcher pool of unloaddb --thread-count inside the server, driven along the
 *                               paths of UnloadFetch
 *
 * The spec (tooling repository docs/tla/CBRD-27430-U2, UnloadFetch.tla) and its refinement map (MAP.md) describe the
 * session thread of an unloaddb with --thread-count, which starts a pool of fetcher threads once for the unload, hands
 * each class to them (or reads a class itself) and joins them before the run they borrow is deleted. The test boots
 * the server in-process on a database of its own; the session thread is an actor that boots the in-process client as
 * a driver session does, makes K classes of one area per page, and runs the unloaddb request of a thin tool of this
 * host on them in binary format with the threads of N fetchers. Each class is small: a choice (fetch.f.small) gives
 * it the N fetchers of -t anyway and one extractor thread. The fetchers are actors f0 .. f<N-1> from their first site
 * (in the order the session creates them); the extractor of class k is the actor x<k>, the model's extractors; the
 * writer runs free.
 * Each step is driven by letting its thread go on to the site of its next pc, with the branches the model takes
 * answered through the choices: the export, a fetcher that cannot be created or assigned a transaction, an import
 * that fails, the plan of a class (the session alone, or one fetcher less), a fetch that fails or ends its part, a
 * print of an extractor that fails, the fatal end of a class (extract_objects_give_up). The list's room is the
 * model's Room.
 * After every step the pool's state (job, nbusy, nactive, quit, nstarted, the kept fetch error), error_occurred and
 * the areas on the list are compared with the model's.
 *   - a witness path must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the end.
 *     The same test fails on a build with the defect planted (the mutant's patch under CBRD-27430-U2/mutants).
 */

#include "model_path.hpp"

#include "authenticate.h"
#include "boot_sr.h"
#include "client_session_context.hpp"
#include "connection_sr.h"
#include "critical_section.h"
#include "db.h"
#include "dbi.h"
#include "error_manager.h"
#include "log_impl.h"
#include "message_catalog.h"
#include "session.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "transaction_cl.h"
#include "tz_support.h"
#include "utility.h"

#include "gtest/gtest.h"

#include <cstring>
#include <fstream>
#include <memory>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

// unload_object.c, under CUBRID_UNIT_TEST_ENABLED
extern void bridge_unload_run (void **obj_vars, void **file_vars);
extern void bridge_unload_fetchers (void *obj_vars, void *file_vars, int set_room, bool read_list, int *job,
				    int *nbusy, int *nactive, bool *quit, int *nstarted, int *fetch_error, bool *err, int *used);
// memory_alloc.c: how deep the thread is in the server half
extern thread_local unsigned int db_on_server;

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;
  const char *const IDLE = model_path::scheduler::IDLE;
  const char *const ASLEEP = "asleep";	// a fetcher in pthread_cond_wait of add (): it parks nowhere
  const char *const GONE = "gone";

  const char *database ()
  {
    const char *name = getenv ("U2_PATHS_DB");
    return name != nullptr ? name : "u2pathsdb";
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
    ASSERT_EQ (boot_restart_server (g_boot_thread, false, database (), false, &check_args, NULL, true), NO_ERROR);
    // an error a fault sets dumps its call stack through addr2line, which outlasts the step's wait
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
  }

  THREAD_ENTRY *claim ()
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

  const std::string &value (const std::map<std::string, std::string> &state, const std::string &name)
  {
    static const std::string none;
    auto it = state.find (name);
    return it != state.end () ? it->second : none;
  }

  int num (const std::map<std::string, std::string> &state, const std::string &name)
  {
    const std::string &v = value (state, name);
    return v.empty () ? 0 : atoi (v.c_str ());
  }

  bool yes (const std::map<std::string, std::string> &state, const std::string &name)
  {
    return value (state, name) == "TRUE";
  }

  // what a thread does at its choices during one step: the answers in the order it meets them (the last repeats)
  struct plan
  {
    std::map<std::string, std::deque<bool>> answers;
  };

  class unload_fetch_driver;
  unload_fetch_driver *g_driver = nullptr;

  class unload_fetch_driver
  {
    public:
      explicit unload_fetch_driver (const model_path::path &p)
	: m_path (p)
	, m_n (atoi (p.constant ("N").c_str ()))
	, m_k (atoi (p.constant ("K").c_str ()))
	, m_room (atoi (p.constant ("Room").c_str ()))
	, m_part_areas (atoi (p.constant ("PartAreas").c_str ()))
	, m_s (new model_path::actor ("s"))
      {
	g_driver = this;
	char dir[] = "unload_fetch.XXXXXX";
	m_dir = mkdtemp (dir) != NULL ? std::string (getcwd (m_cwd, sizeof (m_cwd))) + "/" + dir : "";
	for (int k = 1; k <= m_k; k++)
	  {
	    m_classes.push_back ("u2f" + std::to_string (getpid ()) + "_" + std::to_string (k));
	  }
	model_path::scheduler::instance ().set_choice ([this] (const std::string &choice, const void *, bool computed)
	{
	  return answer (choice, computed);
	});
	// as driver_session_run: a context, a connection entry with no socket, the in-process client's boot; then
	// the classes
	(void) m_s->post ([this]
	{
	  m_s_entry = claim ();
	  m_ctx = new client_session_context ();
	  csc_activate (m_ctx);
	  m_conn = css_make_conn (INVALID_SOCKET);
	  m_conn->client_type = DB_CLIENT_TYPE_DEFAULT;
	  (void) css_increment_num_conn (DB_CLIENT_TYPE_DEFAULT);
	  css_insert_into_active_conn_list (m_conn);
	  m_s_entry->conn_entry = m_conn;
	  db_on_server = 0;
	  AU_DISABLE_PASSWORDS ();
	  m_boot_error = db_restart_ex ("u2f_paths", database (), "dba", NULL, NULL, DB_CLIENT_TYPE_DEFAULT);
	  if (m_boot_error == NO_ERROR)
	    {
	      (void) session_adopt_client_context (m_s_entry, m_ctx);
	      m_boot_error = make_classes ();
	    }
	});
      }

      ~unload_fetch_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	(void) m_s->post ([this]
	{
	  if (m_boot_error == NO_ERROR)
	    {
	      for (const std::string &c : m_classes)
		{
		  (void) exec ("DROP TABLE IF EXISTS " + c);
		}
	      (void) db_commit_transaction ();
	      (void) db_shutdown ();
	    }
	  if (m_conn != NULL)
	    {
	      m_s_entry->conn_entry = NULL;
	      css_prepare_shutdown_conn (m_conn);
	      css_free_conn (m_conn);
	    }
	});
	m_s.reset ();
	if (m_s_entry != nullptr)
	  {
	    m_s_entry->tran_index = NULL_TRAN_INDEX;
	    m_s_entry->m_status = cubthread::entry::status::TS_DEAD;
	  }
	g_driver = nullptr;
	for (const char *f :
	     { "/classes", "/u2f_objects", "/u2f_unloaddb.log"
	     })
	  {
	    (void) unlink ((m_dir + f).c_str ());
	  }
	(void) rmdir (m_dir.c_str ());
      }

      // the step hook: a fetcher binds at its first site (the slot the model created last), the class's extractor at
      // its first site; every other thread of the run (the writer) runs free
      void on_step (const char *site)
      {
	model_path::scheduler &s = model_path::scheduler::instance ();
	if (model_path::scheduler::current ().empty ())
	  {
	    std::lock_guard<std::mutex> lock (m_bind_mutex);
	    if (strcmp (site, "fetch.f.assign") == 0 && !m_pending_f.empty ())
	      {
		s.bind (m_pending_f);
		m_pending_f.clear ();
	      }
	    else if (strncmp (site, "unload.e.", 9) == 0 && !m_pending_x.empty ())
	      {
		s.bind (m_pending_x);
		m_pending_x.clear ();
	      }
	    else
	      {
		return;
	      }
	  }
	if (strncmp (site, "unload.", 7) != 0 && strncmp (site, "fetch.", 6) != 0)
	  {
	    return;	// the sites of the fetch's own layers (request slots, page reads)
	  }
	if (m_trace_sites)
	  {
	    std::cerr << "    " << model_path::scheduler::current () << " parks at " << site << std::endl;
	  }
	s.park (site);
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	if (m_boot_error != NO_ERROR || m_dir.empty ())
	  {
	    why = " the session's client did not boot or the classes were not made (" + std::to_string (m_boot_error) + ")";
	    return 0;
	  }
	// Init: the session thread is in unload_fetchers_start, before the export of its snapshot
	m_site["s"] = m_s->post ([this] { m_status = request (); });
	std::string w;
	if (m_site["s"] != "fetch.p.export" && !go ("s", { "fetch.p.export" }, plan (), w))
	  {
	    why = " the session did not reach the start of the fetchers (at " + m_site["s"] + ")";
	    return 0;
	  }
	(void) model_path::scheduler::instance ().inject ("s", [this] { bridge_unload_run (&m_obj, &m_file); });
	m_trans = logtb_get_number_assigned_tran_indices ();
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	std::size_t i;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    const model_path::step &st = m_path.steps[i];
	    if (trace)
	      {
		std::cerr << "step " << st.n << " " << st.action << " " << st.who () << std::endl;
	      }
	    if (!take (i, why))
	      {
		return i;
	      }
	    if (trace)
	      {
		for (const auto &kv : m_site)
		  {
		    std::cerr << "  " << kv.first << " at " << kv.second << std::endl;
		  }
	      }
	    why = compare (m_path.steps[i - 1].state, st.state);
	    if (!why.empty ())
	      {
		return i;
	      }
	  }
	if (m_path.loop_to > 0 && moves_a_stuck_process (why))
	  {
	    return i - 1;	// the code leaves the run the lasso repeats for ever
	  }
	return i;
      }

    private:
      int exec (const std::string &sql)
      {
	DB_QUERY_RESULT *result = NULL;
	DB_QUERY_ERROR error;
	int n = db_execute (sql.c_str (), &result, &error);
	if (result != NULL)
	  {
	    db_query_end (result);
	  }
	return n < 0 ? n : NO_ERROR;
      }

      // each class: rows of 1920 bytes of hex (which does not compress), kept in the heap record (no out-of-row
      // value), so a class has many heap pages; the file-order scan gives part k the heap's sectors whose id modulo N
      // is k, so a class of four sectors for each fetcher has sectors of every part wherever the volume put them, more
      // areas in every part than PartAreas, and a part ends where the path's fetch ends it (fetch.f.part_last)
      int make_classes ()
      {
	const int rows = 4 * m_n * 64 * 8;	/* DISK_SECTOR_NPAGES pages of 8 rows */
	std::string pad;
	for (int k = 0; k < 60; k++)
	  {
	    pad += (k == 0 ? "" : ", ") + std::string ("MD5 (CONCAT (ROWNUM, '#") + std::to_string (k) + "'))";
	  }
	int error = NO_ERROR;
	std::ofstream names (m_dir + "/classes");
	for (const std::string &c : m_classes)
	  {
	    error = error != NO_ERROR ? error : exec ("CREATE TABLE " + c + " (a INT, pad VARCHAR(2000))");
	    error = error != NO_ERROR ? error : exec ("INSERT INTO " + c + " SELECT ROWNUM, CONCAT (" + pad
		    + ") FROM db_class a, db_class b, db_class c LIMIT "
		    + std::to_string (rows));
	    names << c << "\n";
	  }
	if (error == NO_ERROR)
	  {
	    error = db_commit_transaction ();
	  }
	return error;
      }

      // the unloaddb request of a thin tool of this host: the classes, binary, with the threads of N fetchers
      int request ()
      {
	const int nthreads = 8 * m_n;	// UNLOAD_THREADS_PER_FETCHER_BINARY each
	int iv[8] = { 0x0800 | 0x1000 | 0x0010 | 0x0002, 0, 100, 0x100, 1, -1, 1 | (nthreads << 8), 0 };
	std::string names = m_dir + "/classes\n" + m_dir + "\nu2f\ndba\nunloaddb\n\n";
	std::string tool = "18\n" + m_dir;
	const char *sv[3] = { database (), names.c_str (), tool.c_str () };
	FILE *null = fopen ("/dev/null", "w");
	int status = util_server_request (UTIL_OPTION_UNLOADDB, iv, sv, null, null, null, null);
	fclose (null);
	return status;
      }

      // the choice of the thread that meets it: the plan of its current step, else the default of the test
      bool answer (const std::string &choice, bool computed)
      {
	const std::string &who = model_path::scheduler::current ();
	if (choice == "fetch.f.small")
	  {
	    return true;
	  }
	std::lock_guard<std::mutex> lock (m_plan_mutex);
	auto p = m_plans.find (who);
	if (p != m_plans.end ())
	  {
	    auto a = p->second.answers.find (choice);
	    if (a != p->second.answers.end () && !a->second.empty ())
	      {
		bool v = a->second.front ();
		if (a->second.size () > 1)
		  {
		    a->second.pop_front ();
		  }
		return v;
	      }
	  }
	if (choice == "unload.list_full" && who == "s")
	  {
	    return true;	// the session's thread prints a class it reads alone itself: the list stays the pool's
	  }
	if (choice == "fetch.f.create")
	  {
	    return true;
	  }
	if (choice.compare (0, 6, "fetch.") == 0 || choice == "unload.fetch_error" || choice == "unload.print_error")
	  {
	    return false;
	  }
	return computed;
      }

      // the thread goes on until it parks at one of the sites want (passing any other), with the answers of its
      // choices in plan; IDLE: the session's request returned
      bool go (const std::string &who, const std::set<std::string> &want, plan pl, std::string &why, int most = 400)
      {
	{
	  std::lock_guard<std::mutex> lock (m_plan_mutex);
	  m_plans[who] = std::move (pl);
	}
	std::string &site = m_site[who];
	for (int k = 0; k < most; k++)
	  {
	    site = model_path::scheduler::instance ().advance (who);
	    if (want.count (site) != 0 || site.empty () || site == IDLE)
	      {
		break;
	      }
	  }
	{
	  std::lock_guard<std::mutex> lock (m_plan_mutex);
	  m_plans.erase (who);
	}
	if (want.count (site) != 0)
	  {
	    return true;
	  }
	why = " " + who + " went to " + (site.empty () ? std::string ("no site") : site) + ", not to";
	for (const std::string &w : want)
	  {
	    why += " " + w;
	  }
	return false;
      }

      static plan with (std::initializer_list<std::pair<const char *, std::initializer_list<bool>>> answers)
      {
	plan p;
	for (const auto &a : answers)
	  {
	    p.answers[a.first] = std::deque<bool> (a.second);
	  }
	return p;
      }

      static std::string fetcher (int f)
      {
	return "f" + std::to_string (f);
      }

      std::string extractor () const
      {
	return "x" + std::to_string (m_cls);
      }

      // a thread that ended (parked at its last site) leaves
      void release (const std::string &who, const char *last)
      {
	if (m_site[who] == last)
	  {
	    (void) model_path::scheduler::instance ().advance (who, std::chrono::milliseconds (50));
	    m_site[who] = GONE;
	  }
      }

      // a step the trace spec takes between two events (UnloadFetchTrace.tla Hidden): the extractor's and the
      // session's end, told apart by what they change
      static std::string hidden_action (const std::map<std::string, std::string> &from,
					const std::map<std::string, std::string> &to)
      {
	auto at = [] (const std::map<std::string, std::string> &m, const char *k)
	{
	  auto it = m.find (k);
	  return it == m.end () ? std::string () : it->second;
	};
	if (at (from, "spc") != at (to, "spc"))
	  {
	    return at (from, "spc") == "end" ? "SEnd" : "SLeave";
	  }
	const std::string e = at (from, "epc"), e2 = at (to, "epc");
	if (e == "run")
	  {
	    return e2 == "drain" ? "EFail" : "EDrain";
	  }
	if (e == "drain")
	  {
	    return e2 == "exiting" ? "EFDrained" : "EFDrain";
	  }
	return "EFExit";
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &st = m_path.steps[i];
	const auto &from = m_path.steps[i - 1].state, &to = st.state;
	const std::string a = st.action == "Hidden" ? hidden_action (from, to) : st.action;
	if (a == "Done" || a == "Terminated")
	  {
	    return true;
	  }
	if (a[0] == 'S')
	  {
	    return take_session (a, from, to, why);
	  }
	if (a[0] == 'F')
	  {
	    int f = -1;
	    for (int k = 0; k < m_n && f < 0; k++)
	      {
		const std::string key = std::to_string (k);
		for (const char *v :
		     { "fpc.", "tran.", "serr.", "ierr.", "fjob.", "left.", "ferr.", "woken."
		     })
		  {
		    if (value (from, v + key) != value (to, v + key))
		      {
			f = k;
			break;
		      }
		  }
	      }
	    if (f < 0 && !st.keys.empty ())
	      {
		f = atoi (st.keys[0].c_str ());
	      }
	    return take_fetcher (a, f, from, to, why);
	  }
	if (a[0] == 'E')
	  {
	    return take_extractor (a, from, to, why);
	  }
	why = " no driver step for " + a;
	return false;
      }

      bool take_session (const std::string &a, const std::map<std::string, std::string> &from,
			 const std::map<std::string, std::string> &to, std::string &why)
      {
	const std::string stt = value (to, "spc");
	if (a == "SExport")
	  {
	    const bool fails = stt == "leave";
	    return go ("s", { fails ? IDLE : "fetch.p.create" }, with ({ { "fetch.f.export_fails", { fails } } }), why);
	  }
	if (a == "SCreate")
	  {
	    const int created = num (from, "created");
	    const bool made = num (to, "created") > created;
	    {
	      std::lock_guard<std::mutex> lock (m_bind_mutex);
	      m_pending_f = made ? fetcher (created) : "";
	    }
	    const char *next = made && stt == "create" ? "fetch.p.create" : "fetch.p.startwait";
	    if (!go ("s", { next }, with ({ { "fetch.f.create", { made } } }), why))
	    {
	      return false;
	    }
	    if (made)
	      {
		std::string &fs = m_site[fetcher (created)];
		fs = model_path::scheduler::instance ().site_of (fetcher (created));
		if (fs != "fetch.f.assign")
		  {
		    why = " the fetcher " + fetcher (created) + " did not start (at " + fs + ")";
		    return false;
		  }
	      }
	    return true;
	  }
	if (a == "SStartWait")
	  {
	    return go ("s", { stt == "stop" ? "fetch.p.stop" : "fetch.p.plan" }, plan (), why);
	  }
	if (a == "SPlan")
	  {
	    const bool self = stt == "self";
	    const int n = num (to, "nactive");
	    m_cls = num (from, "cls");
	    {
	      std::lock_guard<std::mutex> lock (m_bind_mutex);
	      m_pending_x = extractor ();
	    }
	    plan pl = with ({ { "fetch.f.self", { self } }, { "fetch.f.fewer", { !self &&n < m_n } } });
	    if (!go ("s", { self ? "unload.s.fetch" : "fetch.p.run" }, pl, why))
	      {
		return false;
	      }
	    std::string &xs = m_site[extractor ()];
	    xs = model_path::scheduler::instance ().site_of (extractor ());
	    if (xs != "unload.e.loop" || !go (extractor (), { "unload.e.get" }, plan (), why))
	      {
		why = " the extractor " + extractor () + " did not start (at " + xs + ")" + why;
		return false;
	      }
	    if (self)
	      {
		return true;
	      }
	    // the list of the class has the model's room before a fetcher adds
	    (void) model_path::scheduler::instance ().inject ("s", [this]
	    {
	      int j, b, na, ns, fe, u;
	      bool q, e;
	      bridge_unload_fetchers (m_obj, m_file, m_room, true, &j, &b, &na, &q, &ns, &fe, &e, &u);
	    });
	    return go ("s", { "fetch.p.busywait" }, plan (), why);
	  }
	if (a == "SSelf")
	  {
	    const bool fail = yes (to, "err") && !yes (from, "err");
	    // the session's thread reads the whole class alone: a site for every fetch and every row it prints
	    return go ("s", { "unload.s.term" }, with ({ { "unload.fetch_error", { fail } } }), why, 1 << 20);
	  }
	if (a == "SBusyWait")
	  {
	    return go ("s", { "fetch.p.ran" }, plan (), why);
	  }
	if (a == "SClassEnd")
	  {
	    // the extractor ends (its join) before the session's thread goes on
	    if (!go ("s", { "unload.s.join" }, plan (), why))
	      {
		return false;
	      }
	    const std::string x = extractor ();
	    if (m_site[x] != "unload.t.end" && !go (x, { "unload.t.end" }, plan (), why, 1 << 20))
	      {
		return false;
	      }
	    release (x, "unload.t.end");
	    // the fatal end (UNLD_FATAL_EXIT): the branch of SClassEnd that leaves (snext starts as "leave", so its
	    // change does not tell)
	    const bool give_up = stt == "leave" || (stt == "stop" && value (to, "snext") == "leave");
	    if (stt == "leave" && value (to, "pool") == "TRUE")
	      {
		// the model leaves with the pool running (giveup_no_stop). extract_objects_give_up () of the code stops the
		// fetchers (fetch.p.stop) and joins them (fetch.p.join): they run to their end before the request returns
		if (!go ("s", { "fetch.p.join", IDLE }, with ({ { "fetch.p.fatal", { true } } }), why, 1 << 20))
		{
		  return false;
		}
		if (m_site["s"] == IDLE)
		  {
		    return true;
		  }
		for (int f = 0; f < m_n; f++)
		  {
		    if (!go (fetcher (f), { "fetch.f.end" }, plan (), why))
		      {
			return false;
		      }
		    release (fetcher (f), "fetch.f.end");
		  }
		return go ("s", { IDLE }, plan (), why, 1 << 20);
	      }
	    const char *next = stt == "plan" ? "fetch.p.plan" : stt == "stop" ? "fetch.p.stop" : IDLE;
	    return go ("s", { next }, with ({ { "fetch.p.fatal", { give_up } } }), why, 1 << 20);
	  }
	if (a == "SStop")
	  {
	    return go ("s", { "fetch.p.join" }, plan (), why);
	  }
	if (a == "SJoin")
	  {
	    for (int f = 0; f < m_n; f++)
	      {
		release (fetcher (f), "fetch.f.end");
	      }
	    return go ("s", { stt == "plan" ? "fetch.p.plan" : IDLE }, plan (), why);
	  }
	if (a == "SEnd" || a == "SLeave")
	  {
	    if (m_site["s"] != IDLE)
	      {
		why = " the session's request did not return (at " + m_site["s"] + ")";
		return false;
	      }
	    // NoTranLeft: the fetchers' transactions left when the session leaves, against the model's
	    int left = 0;
	    for (int f = 0; f < m_n; f++)
	      {
		const std::string &t = value (to, "tran." + std::to_string (f));
		left += (t == "own" || t == "imported") ? 1 : 0;
	      }
	    const int trans = logtb_get_number_assigned_tran_indices () - m_trans;
	    if (a == "SLeave" && trans != left)
	      {
		why = " transactions of the fetchers left: code " + std::to_string (trans) + ", model " + std::to_string (left);
		return false;
	      }
	    return true;
	  }
	why = " no driver step for " + a;
	return false;
      }

      bool take_fetcher (const std::string &a, int f, const std::map<std::string, std::string> &from,
			 const std::map<std::string, std::string> &to, std::string &why)
      {
	const std::string who = fetcher (f), key = std::to_string (f);
	const std::string pf = value (from, "fpc." + key), pt = value (to, "fpc." + key);
	if (a == "FAssign")
	  {
	    const bool fails = pt == "started";
	    return go (who, { fails ? "fetch.f.started" : "fetch.f.import" }, with ({ { "fetch.f.assign", { fails } } }),
	    why);
	  }
	if (a == "FImport")
	  {
	    const bool fails = yes (to, "ierr." + key);
	    return go (who, { "fetch.f.started" }, with ({ { "fetch.f.import_fails", { fails } } }), why);
	  }
	if (a == "FStarted")
	  {
	    return go (who, { pt == "exit" ? "fetch.f.exit" : "fetch.f.wait" }, plan (), why);
	  }
	if (a == "FWait")
	  {
	    return go (who, { pt == "exit" ? "fetch.f.exit" : pt == "fetch" ? "unload.s.fetch" : "fetch.f.wait" }, plan (),
		       why);
	  }
	if (a == "FTest")
	  {
	    return go (who, { pt == "fetching" ? "unload.s.fetching" : "fetch.f.report" }, plan (), why);
	  }
	if (a == "FFetch")
	  {
	    const bool fail = yes (to, "ferr." + key) && !yes (from, "ferr." + key);
	    const bool last = !fail && num (to, "left." + key) == 1;
	    return go (who, { pt == "add" ? "fetch.l.add" : "fetch.f.report" },
	    with ({ { "unload.fetch_error", { fail } }, { "fetch.f.part_last", { last } } }), why);
	  }
	if (a == "FAdd" || (a == "FAddCheck" && m_site[who] != ASLEEP))
	  {
	    if (pt == "addsleep")
	      {
		// it sleeps on m_not_full: no site until a broadcast wakes it
		m_site[who] = model_path::scheduler::instance ().advance (who, std::chrono::milliseconds (300));
		if (!m_site[who].empty ())
		  {
		    why = " " + who + " did not sleep in add (at " + m_site[who] + ")";
		    return false;
		  }
		m_site[who] = ASLEEP;
		return true;
	      }
	    return go (who, { pt == "addwait" ? "fetch.l.wait" : pt == "report" ? "fetch.f.report" : "unload.s.fetch" },
		       plan (), why);
	  }
	if (a == "FAddWake")
	  {
	    return true;	// the broadcast came: it runs to its next site, which FAddCheck waits for
	  }
	if (a == "FAddCheck")
	  {
	    // woken: it reads the predicate again and parks after the link (unload.s.signal) or at the end of its part
	    std::string &site = m_site[who];
	    site = model_path::scheduler::instance ().site_of (who);
	    if (site == "unload.s.signal")
	      {
		return go (who, { pt == "fetch" ? "unload.s.fetch" : "-" }, plan (), why);
	      }
	    if (site == (pt == "report" ? "fetch.f.report" : "-"))
	      {
		return true;
	      }
	    why = " " + who + " woke at " + (site.empty () ? std::string ("no site") : site) + " for " + pt;
	    return false;
	  }
	if (a == "FReport")
	  {
	    return go (who, { "fetch.f.wait" }, plan (), why);
	  }
	if (a == "FExit")
	  {
	    return go (who, { "fetch.f.end" }, plan (), why);
	  }
	why = " no driver step for " + a + " of " + who + " from " + pf + " to " + pt;
	return false;
      }

      bool take_extractor (const std::string &a, const std::map<std::string, std::string> &from,
			   const std::map<std::string, std::string> &to, std::string &why)
      {
	const std::string x = extractor ();
	if (a == "EDrain")
	  {
	    // its get and the print of the area, then the loop's next get
	    return go (x, { "unload.e.get" }, with ({ { "unload.print_error", { false } } }), why);
	  }
	if (a == "EFail")
	  {
	    return go (x, { "unload.e.drain" }, with ({ { "unload.print_error", { true } } }), why);
	  }
	if (a == "EFDrain")
	  {
	    return go (x, { "unload.e.drain" }, plan (), why);
	  }
	if (a == "EFDrained")
	  {
	    return go (x, { "unload.e.exit" }, plan (), why);
	  }
	if (a == "EFExit")
	  {
	    return go (x, { "unload.t.end" }, plan (), why);
	  }
	why = " no driver step for " + a;
	return false;
      }

      // after a lasso (a liveness counterexample): a thread the model never moves again is let go; the code leaves
      // the lasso when it reaches another site
      bool moves_a_stuck_process (std::string &why)
      {
	const auto &steps = m_path.steps;
	std::vector<std::string> procs = { "s" };
	for (int f = 0; f < m_n; f++)
	  {
	    procs.push_back (fetcher (f));
	  }
	procs.push_back (extractor ());
	for (const std::string &who : procs)
	  {
	    const std::string pc = who == "s" ? "spc" : who[0] == 'x' ? "epc" : "fpc." + who.substr (1);
	    bool acts = false;
	    for (std::size_t k = std::max (1, m_path.loop_to); k < steps.size (); k++)
	      {
		acts = acts || value (steps[k - 1].state, pc) != value (steps[k].state, pc);
	      }
	    const std::string from = m_site[who];
	    if (acts || from.empty () || from == IDLE || from == GONE)
	      {
		continue;
	      }
	    std::string site = from == ASLEEP ? model_path::scheduler::instance ().site_of (who, std::chrono::seconds (2))
			       : model_path::scheduler::instance ().advance (who, std::chrono::seconds (2));
	    if (!site.empty () && site != from)
	      {
		m_site[who] = site;
		why = " after the lasso " + who + " went on from " + from + " to " + site;
		return true;
	      }
	  }
	return false;
      }

      // the code's state against the model's: the pool's while it has its slots, error_occurred, the list while the
      // pool reads a class (not while a woken fetcher runs to its next site)
      std::string compare (const std::map<std::string, std::string> &before, const std::map<std::string, std::string> &model)
      {
	const std::string spc = value (model, "spc");
	if (m_obj == nullptr || spc == "left" || spc == "leave" || spc == "end" || m_site["s"] == IDLE)
	  {
	    return "";
	  }
	bool woken_running = false;
	for (int f = 0; f < m_n; f++)
	  {
	    const std::string key = std::to_string (f);
	    woken_running = woken_running || (m_site[fetcher (f)] == ASLEEP && yes (model, "woken." + key));
	  }
	int job, nbusy, nactive, nstarted, fetch_error, used;
	bool quit, err;
	bridge_unload_fetchers (m_obj, m_file, 0, spc == "busywait", &job, &nbusy, &nactive, &quit, &nstarted, &fetch_error,
				&err,
				&used);
	std::map<std::string, std::string> code;
	const bool pool_alive = spc == "create" || spc == "startwait" || spc == "stop"
				|| (yes (model, "pool") && (spc == "plan" || spc == "self" || spc == "busywait" || spc == "classend"));
	if (pool_alive)
	  {
	    code["job"] = std::to_string (job);
	    code["nbusy"] = std::to_string (nbusy);
	    code["nactive"] = std::to_string (nactive);
	    code["quit"] = quit ? "TRUE" : "FALSE";
	    code["nstarted"] = std::to_string (nstarted);
	    code["ferrOf"] = fetch_error != 0 ? "kept" : "none";
	  }
	code["err"] = err ? "TRUE" : "FALSE";
	if (spc == "busywait" && !woken_running)
	  {
	    code["used"] = std::to_string (used);
	  }
	std::map<std::string, std::string> want = model;
	want["ferrOf"] = num (model, "ferrOf") != m_n ? "kept" : "none";
	std::string why;
	for (const auto &kv : code)
	  {
	    auto it = want.find (kv.first);
	    if (it != want.end () && it->second != kv.second)
	      {
		why += " " + kv.first + ": code " + kv.second + ", model " + it->second + ";";
	      }
	  }
	(void) before;
	return why;
      }

      const model_path::path &m_path;
      int m_n, m_k, m_room, m_part_areas;
      int m_cls = 1;
      int m_trans = 0;	// the transactions assigned when the session started the pool
      std::vector<std::string> m_classes;
      std::unique_ptr<model_path::actor> m_s;
      THREAD_ENTRY *m_s_entry = nullptr;
      client_session_context *m_ctx = nullptr;
      CSS_CONN_ENTRY *m_conn = NULL;
      int m_boot_error = ER_FAILED;
      int m_status = -1;
      char m_cwd[PATH_MAX] = { 0 };
      std::string m_dir;
      void *m_obj = nullptr, *m_file = nullptr;
      std::map<std::string, std::string> m_site;
      std::mutex m_bind_mutex;
      std::string m_pending_f, m_pending_x;
      std::mutex m_plan_mutex;
      std::map<std::string, plan> m_plans;
      const bool m_trace_sites = getenv ("MODEL_PATH_TRACE") != NULL && strcmp (getenv ("MODEL_PATH_TRACE"), "2") == 0;
  };

  void on_step (const char *site)
  {
    if (g_driver != nullptr)
      {
	g_driver->on_step (site);
      }
  }
}

TEST (UnloadFetchPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "unload.", "fetch." });
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed;
  {
    unload_fetch_driver d (p);
    followed = d.follow (why);
    if (followed < p.steps.size () && !p.is_mutant ())
      {
	std::cerr << model_path::scheduler::instance ().describe ();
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
      std::cerr << "usage: test_unload_fetch_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
