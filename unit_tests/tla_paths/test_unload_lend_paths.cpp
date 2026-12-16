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
 * test_unload_lend_paths.cpp - unloaddb's extractor and writer threads inside the server, driven along the paths
 *                              of UnloadLend
 *
 * The spec (tooling repository docs/tla/CBRD-27430-U2, UnloadLend.tla) and its refinement map (MAP.md) describe the
 * session thread of an unloaddb with --thread-count, which lends its run to the extractor and writer threads it
 * starts and joins for each class. The test boots the server in-process on a database of its own; the session
 * thread is an actor that boots the in-process client as a driver session does, makes a class of one area per page
 * (two rows or more a page, one page a fetch), and runs the unloaddb request of a thin tool of this host on it. The
 * extractor and writer threads are the server threads process_class () creates: each becomes an actor at its first
 * site (the extractors in the order the model creates them).
 * The path names the process of each step (SNext, ENext, WNext, or the action in a recorded run's path); which
 * action it is follows from how the step changes the process's pc. The step is driven by letting its thread go on
 * to the site of its next pc, with the branches the model takes there answered through the unload's choices: an
 * extractor or the writer that cannot be created, a fetch or a row that fails, a full list of fetched areas, a block
 * queued in the middle of an area or kept after its last row, a full write queue, a write that fails.
 * After every step the code's state is compared with the model's while the session thread is in process_class:
 * extractor_thread_proc_terminate (extTerm), writer_thread_proc_terminate (wrTerm), error_occurred (err), the
 * condition's flags (signaled, broadcasted), the blocks in the write queue (qb) and the areas on the list.
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the end.
 *     The same test fails on a build with the defect planted (the mutant's patch).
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
#include "message_catalog.h"
#include "session.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "transaction_cl.h"
#include "tz_support.h"
#include "utility.h"

#include "gtest/gtest.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <memory>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

// unload_object.c, unload_object_file.c, under CUBRID_UNIT_TEST_ENABLED
extern void bridge_unload_run (void **obj_vars, void **file_vars);
extern void bridge_unload_state (void *obj_vars, void *file_vars, bool *ext_term, bool *wr_term, bool *err,
				 bool *signaled, bool *broadcasted, int *used);
extern int bridge_unload_queued (void *file_vars);
// util_cs.c, under CUBRID_UNIT_TEST_ENABLED
extern long bridge_util_server_thread_console_size (void);
// memory_alloc.c: how deep the thread is in the server half
extern thread_local unsigned int db_on_server;

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;
  const char *const IDLE = model_path::scheduler::IDLE;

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

  // the areas whose rows are at a location ("list", "q", "sess", an extractor): loc is the tuple of the areas'
  // locations (loc=list:none:none)
  int at (const std::map<std::string, std::string> &state, const std::string &where)
  {
    int n = 0;
    std::istringstream in (value (state, "loc"));
    std::string one;
    while (std::getline (in, one, ':'))
      {
	n += one == where ? 1 : 0;
      }
    return n;
  }

  // where the rows of area a are (loc is a tuple over the areas 1..n)
  std::string area_at (const std::map<std::string, std::string> &state, int a)
  {
    std::istringstream in (value (state, "loc"));
    std::string one;
    for (int k = 1; std::getline (in, one, ':'); k++)
      {
	if (k == a)
	  {
	    return one;
	  }
      }
    return "";
  }

  std::vector<std::string> names (const std::string &set)
  {
    std::vector<std::string> out;
    std::string name;
    bool in = false;
    for (char c : set)
      {
	if (c == '"')
	  {
	    if (in)
	      {
		out.push_back (name);
		name.clear ();
	      }
	    in = !in;
	  }
	else if (in)
	  {
	    name += c;
	  }
      }
    return out;
  }

  // what a thread of the run does at its choices during one step: the answers in the order it meets them
  struct plan
  {
    std::map<std::string, std::deque<bool>> answers;
  };

  class unload_lend_driver;
  unload_lend_driver *g_driver = nullptr;

  class unload_lend_driver
  {
    public:
      explicit unload_lend_driver (const model_path::path &p)
	: m_path (p)
	, m_ext (names (p.constant ("Ext")))
	, m_areas ((int) names_of_ints (p.constant ("Areas")))
	, m_qmax (atoi (p.constant ("QMax").c_str ()))
	, m_s (new model_path::actor ("s"))
      {
	g_driver = this;
	m_rows = rows_per_area ();
	// a thread prints only one row failure: a binary row too large (process_object); the path of the console's
	// claim runs in binary format so that its failed row prints (MAP.md, Path tests)
	m_format = p.cfg.find ("thread-prints") != std::string::npos ? 1 : 0;
	for (std::size_t i = 1; i < p.steps.size (); i++)
	  {
	    const auto &from = p.steps[i - 1].state, &to = p.steps[i].state;
	    if (value (from, "spc") == "fetching" && at (from, "none") == 0 && value (from, "err") != "TRUE"
		&& value (to, "err") == "TRUE")
	      {
		m_extra = 1;	// the run's table had rows after its last area: the fetch that failed would have read them
	      }
	  }
	char dir[] = "unload_lend.XXXXXX";
	m_dir = mkdtemp (dir) != NULL ? std::string (getcwd (m_cwd, sizeof (m_cwd))) + "/" + dir : "";
	m_class = "u2c" + std::to_string (getpid ());
	model_path::scheduler::instance ().set_choice ([this] (const std::string &choice, const void *, bool computed)
	{
	  return answer (choice, computed);
	});
	// as driver_session_run: a context, a connection entry with no socket, the in-process client's boot; then
	// the class: m_rows rows a page, one page an area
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
	  m_boot_error = db_restart_ex ("u2_paths", database (), "dba", NULL, NULL, DB_CLIENT_TYPE_DEFAULT);
	  if (m_boot_error == NO_ERROR)
	    {
	      (void) session_adopt_client_context (m_s_entry, m_ctx);
	      m_boot_error = make_class ();
	    }
	});
      }

      ~unload_lend_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	(void) m_s->post ([this]
	{
	  if (m_boot_error == NO_ERROR)
	    {
	      (void) exec ("DROP TABLE IF EXISTS " + m_class);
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
	for (const char *f : { "/classes", "/u2_objects", "/u2_unloaddb.log" })
	  {
	    (void) unlink ((m_dir + f).c_str ());
	  }
	(void) rmdir (m_dir.c_str ());
      }

      // the step hook: a thread of the run that reaches a site of its kind is the extractor the model created
      // next, or the writer
      void on_step (const char *site)
      {
	model_path::scheduler &s = model_path::scheduler::instance ();
	if (model_path::scheduler::current ().empty ())
	  {
	    std::lock_guard<std::mutex> lock (m_bind_mutex);
	    if (strncmp (site, "unload.e.", 9) == 0 && !m_pending.empty ())
	      {
		s.bind (m_pending);
		m_pending.clear ();
	      }
	    else if (strncmp (site, "unload.w.", 9) == 0)
	      {
		s.bind ("w");
	      }
	  }
	if (!model_path::scheduler::current ().empty () && strncmp (site, "unload.", 7) == 0)
	  {
	    if (m_trace_sites)
	      {
		std::cerr << "    " << model_path::scheduler::current () << " parks at " << site << std::endl;
	      }
	    s.park (site);
	  }
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	if (m_boot_error != NO_ERROR || m_dir.empty ())
	  {
	    why = " the session's client did not boot or the class was not made (" + std::to_string (m_boot_error) + ")";
	    return 0;
	  }
	// Init: the session thread is in process_class with its frame, before it creates the extractors
	m_site["s"] = m_s->post ([this] { m_status = request (); });
	if (m_site["s"] == "unload.s.classes")
	  {
	    // the class loop's site (ToolFiles' interrupt read): this model starts after it
	    m_site["s"] = model_path::scheduler::instance ().advance ("s");
	  }
	if (m_site["s"] != "unload.s.create")
	  {
	    why = " the session did not reach the creation of the threads (at " + m_site["s"] + ")";
	    return 0;
	  }
	(void) model_path::scheduler::instance ().inject ("s", [this] { bridge_unload_run (&m_obj, &m_file); });
	m_frame = true;
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	std::size_t i;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (trace)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " " << m_path.steps[i].who ()
			  << std::endl;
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
	    why = compare (m_path.steps[i].state);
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

      // after a lasso (a liveness counterexample): a process the model never moves again (it waits for ever) is let go
      // with the answers the last state gives; the code leaves the lasso when it reaches another site (a retry at a
      // full queue is not a move)
      bool moves_a_stuck_process (std::string &why)
      {
	const auto &steps = m_path.steps;
	const auto &last = steps.back ().state;
	std::vector<std::string> procs = { "s", "w" };
	procs.insert (procs.end (), m_ext.begin (), m_ext.end ());
	for (const std::string &who : procs)
	  {
	    const std::string pc = who == "s" ? "spc" : who == "w" ? "wpc" : "epc." + who;
	    bool acts = false;
	    // the states of the cycle are loop_to (1-based) to the last: index loop_to - 1 on
	    for (std::size_t k = std::max (1, m_path.loop_to); k < steps.size (); k++)
	      {
		acts = acts || value (steps[k - 1].state, pc) != value (steps[k].state, pc);
	      }
	    const std::string from = m_site[who];
	    if (acts || from == IDLE || from == "gone" || from == "unload.t.end")
	      {
		continue;
	      }
	    if (from.empty ())
	      {
		// asleep in a condition wait: it leaves the lasso if something wakes it
		const std::string woke = model_path::scheduler::instance ().advance (who, std::chrono::seconds (2));
		if (woke.empty ())
		  {
		    continue;
		  }
		m_site[who] = woke;
		why = " after the lasso " + who + " woke at " + woke;
		return true;
	      }
	    plan pl = with ({ { "unload.list_full", { at (last, "list") >= atoi (m_path.constant ("Max").c_str ()) } },
			      { "unload.q_room", { num (last, "qb") < m_qmax } }, { "unload.flush", { false } } });
	    {
	      std::lock_guard<std::mutex> lock (m_plan_mutex);
	      m_plans[who] = pl;
	    }
	    std::string site = from;
	    for (int k = 0; k < 3 && (site == from || site == "unload.q.full"); k++)
	      {
		site = model_path::scheduler::instance ().advance (who, std::chrono::seconds (2));
		if (site.empty ())
		  {
		    break;
		  }
	      }
	    m_site[who] = site;
	    if (!site.empty () && site != from && site != "unload.q.full")
	      {
		why = " after the lasso " + who + " went on from " + from + " to " + site;
		return true;
	      }
	  }
	return false;
      }

      // the choice of the thread that meets it: the plan of its current step, else what the code computes (a
      // flush in the middle of an area keeps its rows unless the step queues them)
      bool answer (const std::string &choice, bool computed)
      {
	const std::string &who = model_path::scheduler::current ();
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
	if (choice == "unload.flush" && !who.empty ())
	  {
	    return false;
	  }
	return computed;
      }

    private:
      static double names_of_ints (const std::string &set)
      {
	// {1, 2, 3} -> 3
	int n = 0;
	for (char c : set)
	  {
	    n += c == ',' ? 1 : 0;
	  }
	return set.find_first_of ("0123456789") == std::string::npos ? 0 : n + 1;
      }

      // a row for each block an area may queue in its middle, one more whose rows may stay in the text when a later
      // row fails, and its last
      int rows_per_area () const
      {
	int most = 1, run = 0;
	for (std::size_t i = 1; i < m_path.steps.size (); i++)
	  {
	    const auto &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	    for (const std::string &e : m_ext)
	      {
		if (num (to, "mid." + e) > num (from, "mid." + e))
		  {
		    run = std::max (run, num (to, "mid." + e));
		  }
	      }
	    if (num (to, "smid") > num (from, "smid"))
	      {
		run = std::max (run, num (to, "smid"));
	      }
	  }
	return std::max (2, std::max (most, run + 2));
      }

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

      // m_areas pages of m_rows rows: a page of the heap is an area of a fetch of one page
      int make_class ()
      {
	const int bytes = (int) (14000 / m_rows) - 64;
	int error = exec ("CREATE TABLE " + m_class + " (a INT, pad VARCHAR(16000))");
	// a long string is compressed when it is stored: the rows are random hex, which does not compress
	unsigned int seed = 7707;
	for (int r = 0; error == NO_ERROR && r < (m_areas + m_extra) * m_rows; r++)
	  {
	    std::string pad (bytes, '0');
	    for (char &c : pad)
	      {
		c = "0123456789abcdef"[rand_r (&seed) & 15];
	      }
	    error = exec ("INSERT INTO " + m_class + " VALUES (" + std::to_string (r / m_rows + 1) + ", '" + pad + "')");
	  }
	if (error == NO_ERROR)
	  {
	    error = db_commit_transaction ();
	  }
	if (getenv ("U2_STATS") != NULL && error == NO_ERROR)
	  {
	    error = exec ("UPDATE STATISTICS ON " + m_class + " WITH FULLSCAN");
	    (void) db_commit_transaction ();
	  }
	std::ofstream (m_dir + "/classes") << m_class << "\n";
	return error;
      }

      // the unloaddb request of a thin tool of this host: the rows of the class, by |Ext| extractors
      int request ()
      {
	int iv[8] = { 0x0800 | 0x1000 | 0x0010 | 0x0002, 0, 100, 0x100, 1, -1, m_format | ((int) m_ext.size () << 8), 0 };
	std::string names = m_dir + "/classes\n" + m_dir + "\nu2\ndba\nunloaddb\n\n";
	std::string tool = "18\n" + m_dir;
	const char *sv[3] = { database (), names.c_str (), tool.c_str () };
	FILE *null = fopen ("/dev/null", "w");
	int status = util_server_request (UTIL_OPTION_UNLOADDB, iv, sv, null, null, null, null);
	fclose (null);
	return status;
      }

      // the step's thread goes on until it parks at one of the sites want (passing at most a few others), with
      // the answers of its choices in plan
      bool go (const std::string &who, const std::set<std::string> &want, plan pl, std::string &why,
	       const std::set<std::string> &pass = {})
      {
	{
	  std::lock_guard<std::mutex> lock (m_plan_mutex);
	  m_plans[who] = std::move (pl);
	}
	std::string &site = m_site[who];
	for (int k = 0; k < 12; k++)
	  {
	    site = model_path::scheduler::instance ().advance (who);
	    if (want.count (site) != 0)
	      {
		std::lock_guard<std::mutex> lock (m_plan_mutex);
		m_plans.erase (who);
		return true;
	      }
	    if (site.empty () || pass.count (site) == 0)
	      {
		break;
	      }
	  }
	why = " " + who + " went to " + (site.empty () ? std::string ("no site") : site) + ", not to";
	for (const std::string &w : want)
	  {
	    why += " " + w;
	  }
	std::lock_guard<std::mutex> lock (m_plan_mutex);
	m_plans.erase (who);
	return false;
      }

      // a thread of the run that ended (parked at its last site) leaves: the session's join of it returns
      void release (const std::string &who)
      {
	if (m_site[who] == "unload.t.end")
	  {
	    (void) model_path::scheduler::instance ().advance (who, std::chrono::milliseconds (50));
	    m_site[who] = "gone";
	  }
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

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &st = m_path.steps[i];
	const auto &from = m_path.steps[i - 1].state, &to = st.state;
	const std::string sf = value (from, "spc"), stt = value (to, "spc");
	std::string ext;
	for (const std::string &e : m_ext)
	  {
	    if (value (from, "epc." + e) != value (to, "epc." + e) || value (from, "hold." + e) != value (to, "hold." + e)
		|| value (from, "mid." + e) != value (to, "mid." + e)
		|| (st.actor == e || std::find (st.keys.begin (), st.keys.end (), e) != st.keys.end ()))
	      {
		ext = e;
	      }
	  }
	// the process of the step is its label's: SNext, ENext, WNext, or a recorded run's action (SFetch, EGet, WFlush)
	const bool by_writer = st.action[0] == 'W';
	const bool by_ext = !ext.empty () && (st.action == "ENext" || st.action[0] == 'E');
	if (st.action == "Terminated")
	  {
	    return true;
	  }
	if (by_ext)
	  {
	    return take_ext (ext, from, to, why);
	  }
	if (by_writer)
	  {
	    return take_writer (from, to, why);
	  }
	return take_session (ext, from, to, why);
      }

      bool take_session (const std::string &ext, const std::map<std::string, std::string> &from,
			 const std::map<std::string, std::string> &to, std::string &why)
      {
	const std::string sf = value (from, "spc"), stt = value (to, "spc");
	const int qb_from = num (from, "qb"), qb_to = num (to, "qb");
	const bool err_from = value (from, "err") == "TRUE", err_to = value (to, "err") == "TRUE";
	if (sf == "create" && stt == "create")
	  {
	    // SCreate: the next extractor of the code is the one the model creates
	    {
	      std::lock_guard<std::mutex> lock (m_bind_mutex);
	      m_pending = ext;
	    }
	    if (!go ("s", { "unload.s.created" }, with ({ { "unload.create", { true } } }), why))
	      {
		return false;
	      }
	    m_site[ext] = model_path::scheduler::instance ().site_of (ext);
	    if (m_site[ext] != "unload.e.loop")
	      {
		why = " the extractor " + ext + " did not start (at " + m_site[ext] + ")";
		return false;
	      }
	    return true;
	  }
	if (sf == "create")
	  {
	    // SCreated, or SCreateFail: the next creation fails
	    const bool fail = err_to && !err_from;
	    return go ("s", { stt == "leave" ? "unload.s.leave" : "unload.s.wcreate", IDLE },
		       with ({ { "unload.create", { !fail } } }), why);
	  }
	if (sf == "wcreate")
	  {
	    const bool made = value (to, "wpc") == "loop";
	    if (!go ("s", { "unload.s.fetch" }, with ({ { "unload.wcreate", { made } } }), why))
	      {
		return false;
	      }
	    if (made)
	      {
		m_site["w"] = model_path::scheduler::instance ().site_of ("w");
		if (m_site["w"] != "unload.w.loop")
		  {
		    why = " the writer did not start (at " + m_site["w"] + ")";
		    return false;
		  }
	      }
	    return true;
	  }
	if (sf == "fetch")
	  {
	    return go ("s", { stt == "fetching" ? "unload.s.fetching" : "unload.s.term" }, plan (), why);
	  }
	if (sf == "fetching")
	  {
	    const bool fail = err_to && !err_from;
	    std::set<std::string> want = { stt == "add" ? "unload.s.add" : stt == "leave" ? "unload.s.leave" : "unload.s.term" };
	    if (stt == "leave")
	      {
		want.insert (IDLE);
	      }
	    return go ("s", want, with ({ { "unload.fetch_error", { fail } } }), why, { "unload.s.sfail" });
	  }
	if (sf == "add")
	  {
	    const bool full = stt == "sprint";
	    if (stt == "term")
	      {
		// SAddFail: after error_occurred the add drops the area and the session's thread stops fetching
		return go ("s", { "unload.s.term" }, with ({ { "unload.list_full", { false } } }), why);
	      }
	    return go ("s", { full ? "unload.p.row" : "unload.s.signal" }, with ({ { "unload.list_full", { full } } }), why);
	  }
	if (sf == "signal")
	  {
	    return go ("s", { "unload.s.fetch" }, plan (), why);
	  }
	if (sf == "sprint")
	  {
	    return take_print ("s", stt == "sprint" ? "print" : stt == "senq" ? "enq" : "fail", qb_from, qb_to, from, to,
			       "sess", why);
	  }
	if (sf == "senq")
	  {
	    return take_enq ("s", stt == "fetch" ? "unload.s.fetch" : "unload.s.sfail", qb_from, qb_to, stt == "sfail", why);
	  }
	if (sf == "sfail")
	  {
	    return go ("s", { "unload.s.term" }, plan (), why);
	  }
	if (sf == "term")
	  {
	    return go ("s", { "unload.s.bcast" }, plan (), why);
	  }
	if (sf == "bcast")
	  {
	    return go ("s", { "unload.s.join", "unload.s.srest", "unload.s.wterm" }, plan (), why);
	  }
	if (sf == "join" && stt == "rest")
	  {
	    release (value (to, "cur"));	// the extractor joined: it ended, and leaves its last site
	    return go ("s", { "unload.s.rest" }, plan (), why);
	  }
	if (sf == "rest")
	  {
	    if (stt == "rest")
	      {
		// the rest of the joined extractor's text: queued, or given up on a full queue after an error
		return go ("s", { "unload.s.rested" }, with ({ { "unload.q_room", { qb_to > qb_from } } }), why,
			   { "unload.q.full" });
	      }
	    if (m_site["s"] == "unload.s.rest")
	      {
		// nothing to queue: the flush finds the text empty
		if (!go ("s", { "unload.s.rested" }, plan (), why))
		  {
		    return false;
		  }
	      }
	    return go ("s", { "unload.s.join", "unload.s.srest", "unload.s.wterm" }, plan (), why);
	  }
	if (sf == "join" && stt == "join")
	  {
	    // SSelfRest: the session thread's own text, queued or given up
	    if (m_site["s"] != "unload.s.srest" && !go ("s", { "unload.s.srest" }, plan (), why))
	      {
		return false;
	      }
	    return go ("s", { "unload.s.wterm" }, with ({ { "unload.q_room", { qb_to > qb_from } } }), why,
		       { "unload.q.full" });
	  }
	if (sf == "join" && stt == "wjoin")
	  {
	    return go ("s", { "unload.s.wjoin" }, plan (), why, { "unload.s.srest", "unload.s.wterm" });
	  }
	if (sf == "wjoin")
	  {
	    release ("w");
	    return go ("s", { "unload.s.leave" }, plan (), why);
	  }
	if (sf == "leave")
	  {
	    if (!go ("s", { IDLE }, plan (), why))
	      {
		return false;
	      }
	    m_frame = false;
	    return true;
	  }
	why = " no driver step for the session from " + sf + " to " + stt;
	return false;
      }

      // a print step of an extractor or of the session thread (where: its location in loc): the rows of the area
      // join its text, a block is queued in the middle of the area (or given up on a full queue), or a row fails
      bool take_print (const std::string &who, const std::string &kind, int qb_from, int qb_to,
		       const std::map<std::string, std::string> &from, const std::map<std::string, std::string> &to,
		       const std::string &where, std::string &why)
      {
	const std::string fail_site = who == "s" ? "unload.s.sfail" : "unload.e.drain";
	if (kind == "print")
	  {
	    // EFlushMid: the block is queued after the area's next row
	    return go (who, { "unload.p.row" }, with ({ { "unload.flush", { true } }, { "unload.q_room", { true } } }), why,
		       { "unload.p.flush_mid" });
	  }
	if (kind == "enq")
	  {
	    // EPrint: every row of the area joins the text; the flush after its last row is the next step
	    return go (who, { "unload.p.flush_last" }, with ({ { "unload.flush", { false } } }), why,
		       { "unload.p.flush_mid", "unload.p.row" });
	  }
	// to the drain or the session's failure: a block given up in the middle of the area (a full queue after an
	// error: every area the thread holds is lost), or a row that fails (at most the area it prints is lost)
	const int printing = num (from, who == "s" ? "shold" : "hold." + who);
	bool others_lost = false;
	for (int a = 1; a <= m_areas; a++)
	  {
	    others_lost = others_lost || (a != printing && area_at (from, a) == where && area_at (to, a) == "lost");
	  }
	if (others_lost)
	  {
	    return go (who, { fail_site }, with ({ { "unload.flush", { true } }, { "unload.q_room", { false } } }), why,
		       { "unload.p.flush_mid", "unload.q.full" });
	  }
	// a row fails: the area's rows the thread printed before it stay in its text, or it fails at its first row
	const int held = num (from, who == "s" ? "shold" : "hold." + who);
	const bool kept = held > 0 && area_at (to, held) == where;
	const char *fault = m_format == 0 ? "unload.print_error" : "unload.row_too_large";
	bool went;
	// a row the thread printed since its last block stays in its text: the row after it fails
	if (kept)
	  {
	    went = go (who, { fail_site }, with ({ { fault, { false, true } } }), why, { "unload.p.flush_mid", "unload.p.row" });
	  }
	else
	  {
	    went = go (who, { fail_site }, with ({ { fault, { true } } }), why);
	  }
	if (went && m_format != 0 && who != "s")
	  {
	    // what the failed row printed: into the thread's console, or elsewhere (C4)
	    long size = -1;
	    (void) model_path::scheduler::instance ().inject (who, [&size] { size = bridge_util_server_thread_console_size (); });
	    m_console[who] = size;
	  }
	return went;
      }

      // the flush after an area's last row: the block kept for the next rows, queued, or given up on a full queue
      bool take_enq (const std::string &who, const std::string &next, int qb_from, int qb_to, bool gives_up,
		     std::string &why)
      {
	if (gives_up)
	  {
	    return go (who, { next }, with ({ { "unload.flush", { true } }, { "unload.q_room", { false } } }), why,
		       { "unload.q.full" });
	  }
	const bool queue = qb_to > qb_from;
	return go (who, { next }, with ({ { "unload.flush", { queue } }, { "unload.q_room", { true } } }), why);
      }

      bool take_ext (const std::string &e, const std::map<std::string, std::string> &from,
		     const std::map<std::string, std::string> &to, std::string &why)
      {
	const std::string pf = value (from, "epc." + e), pt = value (to, "epc." + e);
	const int qb_from = num (from, "qb"), qb_to = num (to, "qb");
	static const std::map<std::string, std::string> site_of =
	{
	  { "loop", "unload.e.loop" }, { "get", "unload.e.get" }, { "drain", "unload.e.drain" },
	  { "recheck", "unload.e.recheck" }, { "wait", "unload.e.wait" }, { "print", "unload.p.row" },
	  { "dprint", "unload.p.row" }, { "enq", "unload.p.flush_last" }, { "denq", "unload.p.flush_last" },
	  { "exit", "unload.e.exit" }, { "done", "unload.t.end" }
	};
	if (pf == "print" || pf == "dprint")
	  {
	    const std::string kind = pt == pf ? "print" : (pt == "enq" || pt == "denq") ? "enq" : "fail";
	    return take_print (e, kind, qb_from, qb_to, from, to, e, why);
	  }
	if (pf == "enq" || pf == "denq")
	  {
	    // the queue was full after an error: the thread's rows are given up (its thr_ret becomes an error)
	    const bool gives_up = value (to, "eerr." + e) == "TRUE" && value (from, "eerr." + e) != "TRUE";
	    return take_enq (e, site_of.at (pt), qb_from, qb_to, gives_up, why);
	  }
	auto it = site_of.find (pt);
	if (it == site_of.end ())
	  {
	    why = " no driver step for " + e + " from " + pf + " to " + pt;
	    return false;
	  }
	return go (e, { it->second }, plan (), why);
      }

      bool take_writer (const std::map<std::string, std::string> &from, const std::map<std::string, std::string> &to,
			std::string &why)
      {
	const std::string pf = value (from, "wpc"), pt = value (to, "wpc");
	if (pf == "loop")
	  {
	    return go ("w", { "unload.w.flush" }, plan (), why);
	  }
	if (pf == "flush" || pf == "final")
	  {
	    const bool failed = value (to, "werr") == "TRUE" && value (from, "werr") != "TRUE";
	    const std::string next = pt == pf ? "unload.w.flush" : pt == "wait" ? "unload.w.wait" : "unload.w.exit";
	    if (!go ("w", { next }, with ({ { "unload.write_error", { failed } } }), why))
	      {
		return false;
	      }
	    if (pt == "wait" && value (to, "wrTerm") != "TRUE")
	      {
		// the model's wait is the writer asleep in wait_write_blk_queue: let it in (it parks nowhere) before a
		// step the session takes can set the flag, as the run the model checks has it
		m_site["w"] = model_path::scheduler::instance ().advance ("w", std::chrono::milliseconds (300));
		if (!m_site["w"].empty ())
		  {
		    why = " the writer did not sleep on the empty queue (at " + m_site["w"] + ")";
		    return false;
		  }
	      }
	    return true;
	  }
	if (pf == "wait")
	  {
	    // the condition wait returns when a block is queued or the session set writer_thread_proc_terminate
	    if (m_site["w"].empty ())
	      {
		// asleep: the step that woke it let it run on to its next site, where it parks
		m_site["w"] = model_path::scheduler::instance ().site_of ("w");
		if (m_site["w"] == "unload.w.loop")
		  {
		    return true;
		  }
		why = " the writer did not wake to unload.w.loop (at "
		      + (m_site["w"].empty () ? std::string ("no site") : m_site["w"]) + ")";
		return false;
	      }
	    return go ("w", { "unload.w.loop" }, plan (), why);
	  }
	if (pf == "exit")
	  {
	    return go ("w", { "unload.t.end" }, plan (), why);
	  }
	why = " no driver step for the writer from " + pf + " to " + pt;
	return false;
      }

      std::string compare (const std::map<std::string, std::string> &model)
      {
	if (!m_frame || value (model, "frame") != "TRUE")
	  {
	    return "";
	  }
	bool ext_term, wr_term, err, signaled, broadcasted;
	int used;
	bridge_unload_state (m_obj, m_file, &ext_term, &wr_term, &err, &signaled, &broadcasted, &used);
	std::map<std::string, std::string> code;
	code["extTerm"] = ext_term ? "TRUE" : "FALSE";
	code["wrTerm"] = wr_term ? "TRUE" : "FALSE";
	code["err"] = err ? "TRUE" : "FALSE";
	code["signaled"] = signaled ? "TRUE" : "FALSE";
	code["broadcasted"] = broadcasted ? "TRUE" : "FALSE";
	code["qb"] = std::to_string (bridge_unload_queued (m_file));
	code["list"] = std::to_string (used);
	if (m_format != 0)
	  {
	    bool bad = false;
	    for (const auto &kv : m_console)
	      {
		bad = bad || kv.second <= 0;
	      }
	    code["capBad"] = bad ? "TRUE" : "FALSE";
	  }
	std::map<std::string, std::string> want = model;
	want["list"] = std::to_string (at (model, "list"));
	std::string why;
	for (const auto &kv : code)
	  {
	    auto it = want.find (kv.first);
	    if (it != want.end () && it->second != kv.second)
	      {
		why += " " + kv.first + ": code " + kv.second + ", model " + it->second + ";";
	      }
	  }
	return why;
      }

      const model_path::path &m_path;
      std::vector<std::string> m_ext;
      int m_areas;
      int m_qmax;
      int m_rows = 2;
      int m_format = 0;	// the unload's data format: 0 text, 1 binary
      std::map<std::string, long> m_console;	// what an extractor whose row failed printed into its console
      int m_extra = 0;
      std::unique_ptr<model_path::actor> m_s;
      THREAD_ENTRY *m_s_entry = nullptr;
      client_session_context *m_ctx = nullptr;
      CSS_CONN_ENTRY *m_conn = NULL;
      int m_boot_error = ER_FAILED;
      int m_status = -1;
      char m_cwd[PATH_MAX] = { 0 };
      std::string m_dir, m_class;
      void *m_obj = nullptr, *m_file = nullptr;
      bool m_frame = false;
      std::map<std::string, std::string> m_site;
      std::mutex m_bind_mutex;
      std::string m_pending;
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

TEST (UnloadLendPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "unload." });
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed;
  {
    unload_lend_driver d (p);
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
      std::cerr << "usage: test_unload_lend_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
