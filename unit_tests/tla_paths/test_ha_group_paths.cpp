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
 * test_ha_group_paths.cpp - the server's side of the HA thread groups, driven along the paths of the U3 specs
 *
 * The specs (tooling repository docs/tla/CBRD-27430-U3) and their refinement maps (MAP.md) describe what the server
 * does for the log receivers and log appliers it runs as thread groups. A path file is a TLC counterexample of one
 * cfg; the module its cfg names picks the driver:
 *   CopyLogFd: a receiver's copy log is opened and closed on a thread of its own (the receiver's mount, format and
 *      dismount, with the thread's volumes kept out of the volume cache), and the server looks its own active log up
 *      by volume number (fileio_get_volume_descriptor, and the walk of the system volume list);
 *   ApplyOwner: the appliers of two peers take and clear the owner record of the database
 *      (fileio_lock_la_dbname, fileio_unlock_la_dbname), each on an actor parked at the step sites of the record's
 *      section.
 * The server is booted in-process on a database of the test's own. After every step the code's state is compared
 * with the model's; a witness path, or a recorded run's path, must be followed state by state, and a mutant path or a
 * reject path must be left by the code before its end (the same test fails on a build with the defect planted).
 */

#include "model_path.hpp"

#include "boot_sr.h"
#include "connection_defs.h"
#include "heartbeat.h"
#include "server_support.h"
#include "environment_variable.h"
#include "critical_section.h"
#include "error_manager.h"
#include "file_io.h"
#include "log_storage.hpp"
#include "log_volids.hpp"
#include "message_catalog.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <vector>

// file_io.c, under CUBRID_UNIT_TEST_ENABLED
extern bool bridge_fileio_la_dbname_mutex_held (void);
extern int bridge_fileio_system_volume_descriptors (VOLID vol_id, int *vdes, int max);
// server_support.c and master_connector.cpp, under CUBRID_UNIT_TEST_ENABLED
extern int bridge_css_ha_group_stop_flag (const char *args);
extern const char *bridge_css_ha_group_current_args (void);
extern bool bridge_css_ha_groups_stopping (void);
extern bool bridge_css_ha_groups_new_process (void);
extern int bridge_css_ha_applier_reset (int num_hosts);
extern int bridge_css_ha_applier_table (int *client_ids, int *states, int max);
namespace cubconn::master
{
  int bridge_ha_group_notices (int *kinds, char (*args)[HB_MAX_SZ_PROC_ARGS], int max);
  bool bridge_take_ha_group_notice (int *kind, char *args);
  void bridge_clear_ha_group_notices ();
}

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("HA_PATHS_DB");
    return name != nullptr ? name : "hapathsdb";
  }

  std::string scratch_dir ()
  {
    const char *databases = getenv ("CUBRID_DATABASES");
    return std::string (databases != nullptr ? databases : ".") + "/" + database () + "_paths";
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
    // an error of a driven thread dumps its call stack through addr2line, which takes seconds on a loaded host
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
  }

  // an actor that runs engine code: its thread has a thread entry of the server, as a worker's has
  std::unique_ptr<model_path::actor> server_actor (const std::string &name)
  {
    std::unique_ptr<model_path::actor> a (new model_path::actor (name));
    a->post ([]
    {
      THREAD_ENTRY *e = cubthread::get_manager ()->claim_entry ();
      e->register_id ();
      e->type = TT_SERVER;
      e->tran_index = NULL_TRAN_INDEX;
      e->m_status = cubthread::entry::status::TS_RUN;
      e->shutdown = false;
      e->get_error_context ().register_thread_local ();
    });
    return a;
  }

  // the module of a cfg: "ApplyOwnerTrace.witness-trace-basic-n1" -> "ApplyOwner"
  std::string module_of (const std::string &cfg)
  {
    std::string m = cfg.substr (0, cfg.find ('.'));
    if (m.size () > 5 && m.compare (m.size () - 5, 5, "Trace") == 0)
      {
	m.resize (m.size () - 5);
      }
    return m;
  }

  bool is_reject (const model_path::path &p)
  {
    return p.expect.compare (0, 6, "reject") == 0;
  }

  // a field of each record of a sequence the path flattens ("{'t': 'start', 'n': 1}:{...}"): a string field
  std::vector<std::string> fields (const std::string &seq, const char *field)
  {
    std::vector<std::string> out;
    const std::string key = std::string ("'") + field + "': '";
    for (std::size_t at = seq.find (key); at != std::string::npos; at = seq.find (key, at + 1))
      {
	const std::size_t b = at + key.size ();
	out.push_back (seq.substr (b, seq.find ('\'', b) - b));
      }
    return out;
  }

  // ... and a number field ("'i': 1")
  std::vector<std::string> int_fields (const std::string &seq, const char *field)
  {
    std::vector<std::string> out;
    const std::string key = std::string ("'") + field + "': ";
    for (std::size_t at = seq.find (key); at != std::string::npos; at = seq.find (key, at + 1))
      {
	const std::size_t b = at + key.size ();
	out.push_back (seq.substr (b, seq.find_first_of (",}", b) - b));
      }
    return out;
  }

  // what every driver does: take the path's steps one by one and compare the states
  class driver
  {
    public:
      explicit driver (const model_path::path &p) : m_path (p) {}
      virtual ~driver () = default;

      // returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	// a reject path keeps the states of the run it dropped an event from: only whether the code can take the
	// remaining steps counts
	const bool states = !is_reject (m_path);
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	std::size_t i;
	if (!ready (why))
	  {
	    return 0;
	  }
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (trace)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " " << m_path.steps[i].who ()
			  << std::endl;
	      }
	    // a reject whose event's outcome was changed ends at that event: its state is the outcome the code must not reach
	    const bool flipped = !states && i + 1 == m_path.steps.size ()
				 && m_path.expect.find (" changed to ") != std::string::npos;
	    if (!take (i, why) || ((states || flipped) && !compare (m_path.steps[i].state, why)))
	      {
		return i;
	      }
	  }
	return i;
      }

      virtual bool invariants_hold (std::string &why)
      {
	return true;
      }

    protected:
      virtual bool ready (std::string &why)
      {
	return true;
      }
      virtual bool take (std::size_t i, std::string &why) = 0;
      virtual std::map<std::string, std::string> code_state () = 0;
      // the model's state under the names and in the form code_state () gives (the default: as the path has it)
      virtual std::map<std::string, std::string> model_view (const std::map<std::string, std::string> &model)
      {
	return model;
      }

      bool compare (const std::map<std::string, std::string> &state, std::string &why)
      {
	const std::map<std::string, std::string> model = model_view (state);
	for (const auto &kv : code_state ())
	  {
	    auto it = model.find (kv.first);
	    if (it != model.end () && it->second != kv.second)
	      {
		why = " " + kv.first + " is " + kv.second + " in the code, " + it->second + " in the model";
		return false;
	      }
	  }
	return true;
      }

      // the names of a set-valued constant: {"p1", "p2"} -> p1, p2
      std::vector<std::string> names (const std::string &constant) const
      {
	std::vector<std::string> out;
	std::string v = m_path.constant (constant);
	for (const std::string &item : model_path::split (v.substr (1, v.size () - 2), ','))
	  {
	    std::string s = item;
	    s.erase (0, s.find_first_not_of (" \""));
	    s.erase (s.find_last_not_of (" \"") + 1);
	    out.push_back (s);
	  }
	return out;
      }

      static std::string joined (const std::set<std::string> &s)
      {
	std::string out;
	for (const std::string &e : s)
	  {
	    out += (out.empty () ? "" : ",") + e;
	  }
	return out;
      }

      const model_path::path &m_path;
  };

  // CopyLogFd: the copy logs of receivers against the server's lookup of its own active log
  class copy_log_fd_driver : public driver
  {
    public:
      explicit copy_log_fd_driver (const model_path::path &p) : driver (p)
      {
	(void) mkdir (scratch_dir ().c_str (), 0755);
	m_own = fileio_get_volume_descriptor (LOG_DBLOG_ACTIVE_VOLID);
      }

      ~copy_log_fd_driver ()
      {
	for (auto &kv : m_vdes)
	  {
	    if (kv.second != NULL_VOLDES)
	      {
		const int vdes = kv.second;
		m_actors[kv.first]->post ([vdes] { fileio_dismount (NULL, vdes); });
	      }
	  }
	m_actors.clear ();
	for (const auto &kv : m_vdes)
	  {
	    (void) unlink (label (kv.first).c_str ());
	  }
      }

    protected:
      bool ready (std::string &why) override
      {
	if (m_own == NULL_VOLDES)
	  {
	    why = " the server has no active log in its volume cache";
	    return false;
	  }
	return true;
      }

      std::string label (const std::string &peer) const
      {
	return scratch_dir () + "/" + peer + "_lgat";
      }

      bool take (std::size_t i, std::string &why) override
      {
	const model_path::step &s = m_path.steps[i];
	// the peer whose receiver opened or closed: the one that entered or left `open` (a trace's step that changes
	// nothing names it in its keys)
	std::string peer = s.who ();
	const std::vector<std::string> before = model_path::split (m_path.steps[i - 1].state.at ("open"), ','),
				       after = model_path::split (s.state.at ("open"), ',');
	for (const std::string &e : before.size () < after.size () ? after : before)
	  {
	    const std::vector<std::string> &other = before.size () < after.size () ? before : after;
	    if (std::find (other.begin (), other.end (), e) == other.end ())
	      {
		peer = e;
	      }
	  }
	if (s.action == "ReceiverOpen")
	  {
	    if (m_vdes.count (peer) != 0 && m_vdes[peer] != NULL_VOLDES)
	      {
		return true;	// a number opened again that the trace did not close: the model's no-op
	      }
	    if (m_actors.count (peer) == 0)
	      {
		m_actors[peer] = server_actor ("recv." + peer);
		m_actors[peer]->post ([] { fileio_set_thread_keeps_own_volumes (true); });
	      }
	    const std::string name = label (peer);
	    int *vdes = &m_vdes[peer];
	    // logwr_initialize: a copy log that is there is mounted, one that is not is formatted
	    m_actors[peer]->post ([name, vdes]
	    {
	      *vdes = fileio_is_volume_exist (name.c_str ())
	      ? fileio_mount (NULL, database (), name.c_str (), LOG_DBLOG_ACTIVE_VOLID, true, false)
	      : fileio_format (NULL, database (), name.c_str (), LOG_DBLOG_ACTIVE_VOLID, 2, false, true, false,
			       LOG_PAGESIZE, 0, false);
	    });
	    if (m_vdes[peer] == NULL_VOLDES)
	      {
		why = " the receiver " + peer + " could not open its copy log";
		return false;
	      }
	    return true;
	  }
	if (s.action == "ReceiverClose")
	  {
	    if (m_vdes.count (peer) == 0 || m_vdes[peer] == NULL_VOLDES)
	      {
		return true;
	      }
	    const int vdes = m_vdes[peer];
	    m_actors[peer]->post ([vdes] { fileio_dismount (NULL, vdes); });
	    m_vdes[peer] = NULL_VOLDES;
	    return true;
	  }
	if (s.action == "ServerLookup")
	  {
	    // the lookup by number, and the walk of the list that fileio_synchronize_all and the label lookups do
	    int found[16];
	    const int n = bridge_fileio_system_volume_descriptors (LOG_DBLOG_ACTIVE_VOLID, found, 16);
	    m_wrong = m_wrong || fileio_get_volume_descriptor (LOG_DBLOG_ACTIVE_VOLID) != m_own;
	    for (int k = 0; k < n && k < 16; k++)
	      {
		m_wrong = m_wrong || found[k] != m_own;
	      }
	    return true;
	  }
	why = " no driver step for action " + s.action;
	return false;
      }

      std::map<std::string, std::string> code_state () override
      {
	std::set<std::string> open, cached = { "own" };
	for (const auto &kv : m_vdes)
	  {
	    if (kv.second != NULL_VOLDES)
	      {
		open.insert (kv.first);
		if (fileio_get_volume_label_by_fd (kv.second, PEEK) != NULL)
		  {
		    cached.insert (kv.first);
		  }
	      }
	  }
	return { { "open", joined (open) }, { "cached", joined (cached) }, { "wrong", m_wrong ? "TRUE" : "FALSE" } };
      }

    public:
      bool invariants_hold (std::string &why) override
      {
	if (m_wrong)
	  {
	    why = "the server's lookup of its active log met a copy log (OwnLogOnly)";
	    return false;
	  }
	return true;
      }

    private:
      int m_own = NULL_VOLDES;
      bool m_wrong = false;
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actors;
      std::map<std::string, int> m_vdes;
  };

  // ApplyOwner: the owner record of the database and the appliers of the peers
  class apply_owner_driver : public driver
  {
    public:
      explicit apply_owner_driver (const model_path::path &p) : driver (p)
      {
	char dir[PATH_MAX];
	envvar_vardir_file (dir, sizeof (dir), "APPLYLOGDB");
	(void) mkdir (dir, 0777);
	m_record = std::string (dir) + "/" + m_db;
	(void) unlink (m_record.c_str ());
      }

      ~apply_owner_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	for (auto &kv : m_actors)
	  {
	    int *vdes = &m_vdes[kv.first];
	    char *db = m_db;
	    kv.second->post ([vdes, db]
	    {
	      if (*vdes != NULL_VOLDES)
		{
		  (void) fileio_unlock_la_dbname (vdes, db, false);
		}
	    });
	  }
	m_actors.clear ();
	(void) unlink (m_record.c_str ());
      }

    protected:
      static constexpr const char *ENTERED = "laowner.lock.entered";
      static constexpr const char *CHECKED = "laowner.lock.checked";
      static constexpr const char *UNLOCK_ENTERED = "laowner.unlock.entered";
      static constexpr const char *CLEARED = "laowner.unlock.cleared";

      // a peer's copy-log path: what its record names
      std::string log_path (const std::string &peer) const
      {
	return scratch_dir () + "/" + peer;
      }

      model_path::actor &applier (const std::string &peer)
      {
	if (m_actors.count (peer) == 0)
	  {
	    m_actors[peer] = server_actor ("app." + peer);
	    m_vdes[peer] = NULL_VOLDES;
	  }
	return *m_actors[peer];
      }

      bool at (const std::string &peer, const char *site, const char *what, std::string &why)
      {
	if (m_site[peer] != site)
	  {
	    why = " the applier of " + peer + " is at " + (m_site[peer].empty () ? "no site" : m_site[peer]) + ", not at "
		  + site + " to " + what;
	    return false;
	  }
	return true;
      }

      void advance (const std::string &peer)
      {
	m_site[peer] = model_path::scheduler::instance ().advance ("app." + peer);
      }

      bool take (std::size_t i, std::string &why) override
      {
	const model_path::step &s = m_path.steps[i];
	// the applier whose pc the step changed; a recorded unlock names no peer ("owner"): it is the one that holds
	std::string peer = !s.keys.empty () ? s.keys[0] : s.actor;
	if (peer == "owner" || peer == "-")
	  {
	    for (const auto &kv : m_vdes)
	      {
		peer = kv.second != NULL_VOLDES ? kv.first : peer;
	      }
	  }
	if (s.keys.empty () && (s.action == "UnlockEnter" || s.action == "UnlockRelease"))
	  {
	    // a recorded unlock that keeps the record: the applier lets the database go at its end (la_shutdown),
	    // which the model takes as the AppEnd that follows
	    if (s.action == "UnlockEnter")
	      {
		int *vdes = &m_vdes[peer];
		char *db = m_db;
		m_site[peer] = applier (peer).post ([vdes, db] { (void) fileio_unlock_la_dbname (vdes, db, false); });
		m_ending.insert (peer);
		return at (peer, UNLOCK_ENTERED, "let the database go at its end", why);
	      }
	    if (!at (peer, UNLOCK_ENTERED, "release the database at its end", why))
	      {
		return false;
	      }
	    advance (peer);
	    return at (peer, model_path::scheduler::IDLE, "have let the database go", why);
	  }
	if (s.action == "Start" || s.action == "AppStart")
	  {
	    (void) applier (peer);
	    m_on.insert (peer);
	    m_site[peer] = model_path::scheduler::IDLE;
	    return true;
	  }
	if (s.action == "LockEnter")
	  {
	    int *vdes = &m_vdes[peer];
	    char *db = m_db;
	    const std::string path = log_path (peer);
	    m_site[peer] = applier (peer).post ([vdes, db, path]
	    {
	      (void) fileio_lock_la_dbname (vdes, db, (char *) path.c_str ());
	    });
	    return at (peer, ENTERED, "have entered the record's section", why);
	  }
	if (s.action == "LockCheck")
	  {
	    if (!at (peer, ENTERED, "read the record", why))
	      {
		return false;
	      }
	    advance (peer);	// refused: the call returned, the applier sleeps and tries again
	    return m_site[peer] == CHECKED || m_site[peer] == model_path::scheduler::IDLE;
	  }
	if (s.action == "LockWrite")
	  {
	    if (!at (peer, CHECKED, "write the record", why))
	      {
		return false;
	      }
	    advance (peer);
	    return at (peer, model_path::scheduler::IDLE, "have written the record", why);
	  }
	if (s.action == "UnlockEnter")
	  {
	    int *vdes = &m_vdes[peer];
	    char *db = m_db;
	    m_site[peer] = applier (peer).post ([vdes, db] { (void) fileio_unlock_la_dbname (vdes, db, true); });
	    return at (peer, UNLOCK_ENTERED, "have entered the record's section to clear it", why);
	  }
	if (s.action == "UnlockClear")
	  {
	    if (!at (peer, UNLOCK_ENTERED, "clear the record", why))
	      {
		return false;
	      }
	    advance (peer);
	    return at (peer, CLEARED, "have cleared the record", why);
	  }
	if (s.action == "UnlockRelease")
	  {
	    if (!at (peer, CLEARED, "release the database", why))
	      {
		return false;
	      }
	    advance (peer);
	    return at (peer, model_path::scheduler::IDLE, "have released the database", why);
	  }
	if (s.action == "GroupEnd" || s.action == "AppEnd")
	  {
	    // the applier's end (la_shutdown): a holder lets the database go and leaves the record
	    if (m_vdes[peer] != NULL_VOLDES)
	      {
		int *vdes = &m_vdes[peer];
		char *db = m_db;
		m_site[peer] = applier (peer).post ([vdes, db] { (void) fileio_unlock_la_dbname (vdes, db, false); });
		if (!at (peer, UNLOCK_ENTERED, "let the database go at its end", why))
		  {
		    return false;
		  }
		advance (peer);
		if (!at (peer, model_path::scheduler::IDLE, "have ended", why))
		  {
		    return false;
		  }
	      }
	    m_on.erase (peer);
	    m_ending.erase (peer);
	    return true;
	  }
	if (s.action == "EnvRecord" || s.action == "EnvClear")
	  {
	    // the record another node's applier left in the file, and its removal by the run's script
	    std::ofstream out (m_record, std::ios::trunc);
	    if (s.action == "EnvRecord")
	      {
		out << "1 " << m_db << " " << log_path (s.state.count ("rec") ? s.state.at ("rec") : "") ;
	      }
	    return true;
	  }
	if (s.action == "Hidden" || s.action == "ServerCrash")
	  {
	    // the server dies: its appliers are gone, the record is what the file holds
	    for (auto &kv : m_vdes)
	      {
		if (kv.second != NULL_VOLDES && m_site[kv.first] == model_path::scheduler::IDLE)
		  {
		    fileio_close (kv.second);
		    kv.second = NULL_VOLDES;
		  }
		else if (kv.second != NULL_VOLDES || m_site[kv.first] != model_path::scheduler::IDLE)
		  {
		    why = " the applier of " + kv.first + " is inside the record's section when the server dies";
		    return false;
		  }
	      }
	    m_on.clear ();
	    return true;
	  }
	why = " no driver step for action " + s.action;
	return false;
      }

      // the record in the file: the peer whose copy-log path it names, or none
      std::string record () const
      {
	std::ifstream in (m_record);
	int pid;
	std::string db, path;
	if (! (in >> pid >> db >> path))
	  {
	    return "none";
	  }
	const std::string prefix = scratch_dir () + "/";
	return path.compare (0, prefix.size (), prefix) == 0 ? path.substr (prefix.size ()) : "other";
      }

      std::map<std::string, std::string> code_state () override
      {
	std::map<std::string, std::string> code;
	std::string mtx = "free";
	code["rec"] = record ();
	for (const auto &kv : m_site)
	  {
	    const std::string &site = kv.second, &peer = kv.first;
	    std::string pc = m_ending.count (peer) ? "hold" : site == ENTERED ? "check" : site == CHECKED ? "write" : site ==
			     UNLOCK_ENTERED ? "clear"
			     : site == CLEARED ? "release" : m_vdes[peer] != NULL_VOLDES || m_ending.count (peer) ? "hold"
			     : m_on.count (peer) ? "idle" : "off";
	    code["pc." + peer] = pc;
	    if (pc == "check" || pc == "write" || pc == "clear" || pc == "release")
	      {
		mtx = bridge_fileio_la_dbname_mutex_held () ? peer : "free";
	      }
	  }
	code["mtx"] = mtx;
	return code;
      }

    public:
      bool invariants_hold (std::string &why) override
      {
	int holders = 0;
	for (const auto &kv : m_vdes)
	  {
	    holders += kv.second != NULL_VOLDES ? 1 : 0;
	  }
	if (holders > 1)
	  {
	    why = "two appliers hold the database (OneHolder)";
	    return false;
	  }
	return true;
      }

    private:
      char m_db[DB_MAX_IDENTIFIER_LENGTH] = "hapaths_owner";
      std::string m_record;
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actors;
      std::map<std::string, int> m_vdes;
      std::map<std::string, std::string> m_site;
      std::set<std::string> m_on;
      std::set<std::string> m_ending;	// let the database go at its end, before the AppEnd of the run
  };

  // an address of this host that is not the loopback (a connection to the loopback goes to cub_master's unix socket)
  std::string host_address ()
  {
    struct ifaddrs *all = NULL;
    std::string found;
    if (getifaddrs (&all) != 0)
      {
	return found;
      }
    for (struct ifaddrs *a = all; a != NULL && found.empty (); a = a->ifa_next)
      {
	if (a->ifa_addr != NULL && a->ifa_addr->sa_family == AF_INET)
	  {
	    const struct sockaddr_in *in = (const struct sockaddr_in *) a->ifa_addr;
	    if (ntohl (in->sin_addr.s_addr) >> 24 != 127)
	      {
		char text[INET_ADDRSTRLEN];
		found = inet_ntop (AF_INET, &in->sin_addr, text, sizeof (text));
	      }
	  }
      }
    freeifaddrs (all);
    return found;
  }

  // HaGroupImpl, the server's side: the group table, the stop flags, the queue of notices for cub_master and the
  // server's stop of its groups. cub_master and the connection are the test: a request cub_master sends reaches the
  // server as the call the connector makes for it (css_ha_group_start, css_ha_group_stop), a queued notice leaves as
  // the connector's thread takes it; cub_master's own steps are marks here (test_ha_master_paths drives them).
  // A group's thread runs a log receiver whose peer cannot be reached, so it waits in its retry loop until it is
  // told to stop; it ends with an error when the test answers its retry choice no (GroupFails), and for good when
  // the test also has it call css_ha_group_no_restart () there, as a receiver does on a page its peer cannot give
  // (GroupQuits). A server process that ends is emulated: the server stops its groups, they end silently, and its
  // queue is gone (ServerCrash, ServerExit, MasterEscalate's kill).
  class ha_group_driver;
  ha_group_driver *g_ha_group = nullptr;

  class ha_group_driver : public driver
  {
    public:
      explicit ha_group_driver (const model_path::path &p) : driver (p)
      {
	g_ha_group = this;
	(void) mkdir (scratch_dir ().c_str (), 0755);
	const bool twin = p.consts.find ("KeyTwin") != std::string::npos;
	// a port of this host nobody listens on: the receivers' peer is never there
	int fd = socket (AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in addr;
	socklen_t len = sizeof (addr);
	memset (&addr, 0, sizeof (addr));
	addr.sin_family = AF_INET;
	(void) bind (fd, (struct sockaddr *) &addr, sizeof (addr));
	(void) getsockname (fd, (struct sockaddr *) &addr, &len);
	close (fd);
	(void) prm_set_integer_value (PRM_ID_TCP_PORT_ID, ntohs (addr.sin_port));
	int k = 0;
	for (const std::string &g : names ("Groups"))
	  {
	    // KeyTwin: every entry names one kind and copy log, with other args (a hand-run tool beside cub_master's)
	    const std::string dir = scratch_dir () + "/" + (twin ? std::string ("k") : g);
	    (void) mkdir (dir.c_str (), 0755);
	    m_args[g] = std::string ("cub_admin copylogdb -L ") + dir + " -m " + (twin && k++ > 0 ? "async" : "sync") + " "
			+ database () + "@" + host_address ();
	    m_group_of[m_args[g]] = g;
	  }
	model_path::scheduler::instance ().set_choice ([this] (const std::string &choice, const void *, bool computed)
	{
	  return retry_choice (choice, computed);
	});
      }

      ~ha_group_driver ()
      {
	// every group ends: the server stops them as a server that stops does
	model_path::scheduler::instance ().uninstall ();
	css_ha_group_stop_all ();
	m_srv.reset ();
	cubconn::master::bridge_clear_ha_group_notices ();
	(void) bridge_css_ha_groups_new_process ();
	g_ha_group = nullptr;
      }

      // a group's thread at its first site: the actor of the start the test sent for its args
      std::string actor_of (const char *args)
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	auto it = m_group_of.find (args);
	return it == m_group_of.end () ? std::string () : it->second + "#" + std::to_string (m_gen[it->second]);
      }

    protected:
      static constexpr const char *RUN = "hagroup.run";
      static constexpr const char *ENDED = "hagroup.ended";
      static constexpr const char *STOP_ALL = "hagroup.stopall.requested";

      bool retry_choice (const std::string &choice, bool computed)
      {
	if (choice != "hagroup.retry")
	  {
	    return computed;
	  }
	std::lock_guard<std::mutex> lock (m_mutex);
	const std::string &me = model_path::scheduler::current ();
	if (m_failing.count (me) == 0)
	  {
	    return computed;
	  }
	if (m_failing[me])
	  {
	    css_ha_group_no_restart ();	// what a receiver does on a page its peer cannot give
	  }
	m_failing.erase (me);
	return false;
      }

      std::string actor (const std::string &g)
      {
	return g + "#" + std::to_string (m_gen[g]);
      }

      // a group's thread ends: it reaches the end of its run, and its last section takes it out of the table
      bool end_group (const std::string &g, std::string &why)
      {
	const std::string a = actor (g);
	const std::string site = model_path::scheduler::instance ().site_of (a, std::chrono::seconds (10));
	if (site != ENDED)
	  {
	    why = " the group " + g + " did not come to its end (" + (site.empty () ? "no site" : site) + ")";
	    return false;
	  }
	(void) model_path::scheduler::instance ().advance (a, std::chrono::milliseconds (1));
	for (int k = 0; k < 500 && bridge_css_ha_group_stop_flag (m_args[g].c_str ()) != -1; k++)
	  {
	    usleep (10 * 1000);
	  }
	m_running.erase (g);
	return bridge_css_ha_group_stop_flag (m_args[g].c_str ()) == -1;
      }

      // the server process ends: its groups end without a word and its queue is gone
      bool process_ends (std::string &why)
      {
	if (m_srv_site != STOP_ALL)
	  {
	    if (!m_srv)
	      {
		m_srv = server_actor ("srv");
	      }
	    m_srv_site = m_srv->post ([] { css_ha_group_stop_all (); });
	    if (m_srv_site != STOP_ALL)
	      {
		why = " the server's stop of its groups did not come to its wait";
		return false;
	      }
	  }
	for (const std::string &g : std::set<std::string> (m_running))
	  {
	    if (!end_group (g, why))
	      {
		return false;
	      }
	  }
	m_srv_site = model_path::scheduler::instance ().advance ("srv");
	cubconn::master::bridge_clear_ha_group_notices ();
	if (m_srv_site != model_path::scheduler::IDLE || !bridge_css_ha_groups_new_process ())
	  {
	    why = " the server's groups are not all gone with its process";
	    return false;
	  }
	m_srv_site.clear ();
	return true;
      }

      bool take (std::size_t i, std::string &why) override
      {
	const model_path::step &s = m_path.steps[i];
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = s.state;
	std::string action = s.action;
	// the group of the step: its actor in a model's path, its key in a recorded run's (whose actor is the process)
	const std::string g = m_args.count (s.actor) ? s.actor : s.keys.empty () ? std::string () : s.keys[0];

	if (action == "ServerRegister" || action == "UserStart" || action == "Restart" || action == "UserStop"
	    || action == "StopJob" || action == "MasterRecv" || action == "MasterSeesServerGone" || action == "MasterCrash"
	    || action == "MasterStart" || action == "ServerSeesMasterGone" || action == "ServerStart")
	  {
	    return true;	// cub_master, its connection, the start of a process: marks
	  }
	if (action == "ServerRecv")
	  {
	    const std::vector<std::string> msgs = fields (from.at ("toSrv." + g), "t");
	    if (msgs.empty ())
	      {
		why = " no request of cub_master for " + g + " is on the connection";
		return false;
	      }
	    if (msgs[0] == "stop")
	      {
		css_ha_group_stop (m_args[g].c_str ());
		return true;
	      }
	    {
	      std::lock_guard<std::mutex> lock (m_mutex);
	      m_gen[g]++;
	    }
	    css_ha_group_start (m_args[g].c_str ());
	    if (bridge_css_ha_group_stop_flag (m_args[g].c_str ()) != -1 && m_running.count (g) == 0)
	      {
		// the group's thread: let it run its receiver, which waits for its peer until it is told to stop
		const std::string site = model_path::scheduler::instance ().site_of (actor (g), std::chrono::seconds (10));
		if (site != RUN)
		  {
		    why = " the group " + g + " started no thread";
		    return false;
		  }
		m_running.insert (g);
		(void) model_path::scheduler::instance ().advance (actor (g), std::chrono::milliseconds (1));
	      }
	    return true;
	  }
	if (action == "QSend")
	  {
	    int kind;
	    char args[HB_MAX_SZ_PROC_ARGS];
	    if (!cubconn::master::bridge_take_ha_group_notice (&kind, args))
	      {
		why = " no notice is queued for the connector to send";
		return false;
	      }
	    return true;
	  }
	if (action == "ServerShutdown")
	  {
	    if (!m_srv)
	      {
		m_srv = server_actor ("srv");
	      }
	    m_srv_site = m_srv->post ([] { css_ha_group_stop_all (); });
	    if (m_srv_site != STOP_ALL)
	      {
		why = " the server's stop of its groups did not come to its wait";
		return false;
	      }
	    return true;
	  }
	if (action == "ServerExit" || action == "ServerCrash" || action == "MasterEscalate" || action == "Hidden")
	  {
	    if (action == "Hidden" && to.at ("srvUp") != "FALSE")
	      {
		return true;	// a hidden step of a recorded run that is not the end of the server's process
	      }
	    return process_ends (why);
	  }
	if (action == "Next" || action == "GroupEnd" || action.compare (0, 5, "Group") == 0)
	  {
	    // which group ended, and how: by what its end queued
	    std::string ended;
	    for (const auto &kv : m_args)
	      {
		if (!from.at ("alive." + kv.first).empty () && from.at ("alive." + kv.first) != to.at ("alive." + kv.first))
		  {
		    ended = kv.first;
		  }
	      }
	    if (ended.empty ())
	      {
		why = " no group ends in the model's step";
		return false;
	      }
	    const std::vector<std::string> qb = fields (from.at ("q"), "t"), qa = fields (to.at ("q"), "t");
	    const std::string posted = qa.size () > qb.size () ? qa.back () : "";
	    const bool told = !from.at ("stopReq." + ended).empty () || from.at ("stopping") == "TRUE";
	    if (!told)
	      {
		std::lock_guard<std::mutex> lock (m_mutex);
		m_failing[actor (ended)] = posted == "quit";
	      }
	    else if (posted == "quit")
	      {
		why = " a group told to stop is to end for good";
		return false;
	      }
	    return end_group (ended, why);
	  }
	why = " no driver step for action " + action;
	return false;
      }

      std::map<std::string, std::string> code_state () override
      {
	std::map<std::string, std::string> code;
	const bool stopping = bridge_css_ha_groups_stopping ();
	code["stopping"] = stopping ? "TRUE" : "FALSE";
	for (const auto &kv : m_args)
	  {
	    const int flag = bridge_css_ha_group_stop_flag (kv.second.c_str ());
	    code["alive." + kv.first] = flag == -1 ? "none" : "some";
	    if (!stopping)
	      {
		code["stopReq." + kv.first] = flag == 1 ? "some" : "none";
	      }
	  }
	std::string q;
	int kinds[16];
	char args[16][HB_MAX_SZ_PROC_ARGS];
	const int n = cubconn::master::bridge_ha_group_notices (kinds, args, 16);
	for (int k = 0; k < n && k < 16; k++)
	  {
	    auto it = m_group_of.find (args[k]);
	    q += (q.empty () ? "" : ",") + (it == m_group_of.end () ? std::string (args[k]) : it->second) + "/"
		 + (kinds[k] == HB_GROUP_STARTED ? "started" : kinds[k] == HB_GROUP_ENDED ? "ended" : "quit");
	  }
	code["q"] = q;
	return code;
      }

      std::map<std::string, std::string> model_view (const std::map<std::string, std::string> &m) override
      {
	std::map<std::string, std::string> v;
	v["stopping"] = m.at ("stopping");
	for (const auto &kv : m_args)
	  {
	    v["alive." + kv.first] = m.at ("alive." + kv.first).empty () ? "none" : "some";
	    v["stopReq." + kv.first] = m.at ("stopReq." + kv.first).empty () ? "none" : "some";
	  }
	const std::vector<std::string> gs = fields (m.at ("q"), "g"), ts = fields (m.at ("q"), "t");
	std::string q;
	for (std::size_t k = 0; k < gs.size () && k < ts.size (); k++)
	  {
	    q += (q.empty () ? "" : ",") + gs[k] + "/" + ts[k];
	  }
	v["q"] = q;
	return v;
      }

    public:
      bool invariants_hold (std::string &why) override
      {
	// C1 on the server's table: one group per kind and copy log
	std::map<std::string, int> per_key;
	for (const auto &kv : m_args)
	  {
	    if (bridge_css_ha_group_stop_flag (kv.second.c_str ()) != -1)
	      {
		const std::size_t l = kv.second.find ("-L ");
		const std::string key = kv.second.substr (l, kv.second.find (' ', l + 3) - l);
		if (++per_key[key] > 1)
		  {
		    why = "two groups of one kind and copy log run (OneGroup)";
		    return false;
		  }
	      }
	  }
	return true;
      }

    private:
      std::mutex m_mutex;			// m_gen, m_group_of, m_failing: read by the groups' threads
      std::map<std::string, std::string> m_args;	// a model group -> its args
      std::map<std::string, std::string> m_group_of;	// args -> the model group
      std::map<std::string, int> m_gen;		// the starts the test sent per group
      std::map<std::string, bool> m_failing;	// the group thread to end with an error (true: for good)
      std::set<std::string> m_running;		// the groups whose thread runs its receiver
      std::unique_ptr<model_path::actor> m_srv;	// the server's own thread that stops its groups
      std::string m_srv_site;
  };

  // ApplySlots: the server's table of applier states and the promotion it gates. A peer's applier is an HA thread
  // group of the server (css_ha_group_start with the applier's args): its thread is the session's. The test plays
  // the session on that thread, at the group's sites: when the group begins (hagroup.run) the thread takes a
  // connection of its own (the session's client id) and tells its states with the call la_change_state makes
  // (css_notify_ha_log_applier_state, through boot_notify_ha_log_applier_state); AppEnd lets the group's work end
  // (an applier whose copy log is not there ends at once) and it stops at the group's end (hagroup.ended), where it
  // tells "unregistered" as xboot_unregister_client does (AppUnreg), and its last section takes the group out of the
  // table. cub_master's change-mode request is css_change_ha_server_state on the test's thread. A session's notice of
  // "unregistered" when it registers is the model's no-step (ApplySlotsTrace): a mark here.
  class apply_slots_driver;
  apply_slots_driver *g_apply_slots = nullptr;

  class apply_slots_driver : public driver
  {
    public:
      explicit apply_slots_driver (const model_path::path &p) : driver (p)
      {
	g_apply_slots = this;
	m_n = std::stoi (p.constant ("N"));
	m_ok = bridge_css_ha_applier_reset (m_n) == NO_ERROR;
	for (const std::string &peer : names ("Peers"))
	  {
	    m_args[peer] = std::string ("cub_admin applylogdb -L ") + scratch_dir () + "/" + peer + "_none "
			   + database () + "@localhost";
	    m_peer_of[m_args[peer]] = peer;
	  }
      }

      ~apply_slots_driver ()
      {
	model_path::scheduler::instance ().uninstall ();
	for (const auto &kv : m_args)
	  {
	    for (int k = 0; k < 500 && bridge_css_ha_group_stop_flag (kv.second.c_str ()) != -1; k++)
	      {
		usleep (10 * 1000);
	      }
	  }
	cubconn::master::bridge_clear_ha_group_notices ();
	(void) bridge_css_ha_applier_reset (0);
	g_apply_slots = nullptr;
      }

      // a group's thread at its first site: the session of the peer's newest start
      std::string actor_of (const char *args)
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	auto it = m_peer_of.find (args);
	return it == m_peer_of.end () ? std::string () : "as." + it->second + "#" + std::to_string (m_inc[it->second]);
      }

    protected:
      static constexpr const char *RUN = "hagroup.run";
      static constexpr const char *ENDED = "hagroup.ended";

      bool ready (std::string &why) override
      {
	if (!m_ok)
	  {
	    why = " the applier table could not be set for " + std::to_string (m_n) + " peers";
	  }
	return m_ok;
      }

      static int state_of (const std::string &s)
      {
	return s == "working" ? HA_LOG_APPLIER_STATE_WORKING : s == "done" ? HA_LOG_APPLIER_STATE_DONE
	       : s == "recovering" ? HA_LOG_APPLIER_STATE_RECOVERING : HA_LOG_APPLIER_STATE_UNREGISTERED;
      }

      std::string actor (const std::string &p)
      {
	std::lock_guard<std::mutex> lock (m_mutex);
	return "as." + p + "#" + std::to_string (m_inc[p]);
      }

      // the session's notice, on the group's thread where it is parked
      bool notify (const std::string &p, int state, std::string &why)
      {
	const std::string a = actor (p), at = m_site[p];
	if (at != RUN && at != ENDED)
	  {
	    why = " the applier of " + p + " is not where its session runs";
	    return false;
	  }
	m_site[p] = model_path::scheduler::instance ().inject (a, [state]
	{
	  (void) css_notify_ha_log_applier_state (thread_get_thread_entry_info (), (HA_LOG_APPLIER_STATE) state);
	});
	return m_site[p] == at;
      }

      bool take (std::size_t i, std::string &why) override
      {
	const model_path::step &s = m_path.steps[i];
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = s.state;
	std::string p = s.actor;
	for (const std::string &k : s.keys)
	  {
	    p = from.count ("app." + k) ? k : p;
	  }
	if (s.action == "AppStart")
	  {
	    int id;
	    {
	      std::lock_guard<std::mutex> lock (m_mutex);
	      m_inc[p]++;
	      id = ++m_client;
	      m_client_of[id] = p + ":" + std::to_string (m_inc[p]);
	    }
	    css_ha_group_start (m_args[p].c_str ());
	    m_site[p] = model_path::scheduler::instance ().site_of (actor (p), std::chrono::seconds (10));
	    if (m_site[p] != RUN)
	      {
		why = " the applier group of " + p + " did not begin";
		return false;
	      }
	    // the session's connection: its client id
	    m_site[p] = model_path::scheduler::instance ().inject (actor (p), [id]
	    {
	      CSS_CONN_ENTRY *conn = new CSS_CONN_ENTRY ();
	      conn->client_id = id;
	      thread_get_thread_entry_info ()->conn_entry = conn;
	    });
	    return m_site[p] == RUN;
	  }
	if (s.action == "AppEnd")
	  {
	    // the applier's work ends (its copy log is not there): the group's thread comes to the group's end
	    m_site[p] = model_path::scheduler::instance ().advance (actor (p), std::chrono::seconds (10));
	    if (m_site[p] != ENDED)
	      {
		why = " the applier group of " + p + " did not come to its end";
		return false;
	      }
	    return true;
	  }
	if (s.action == "AppUnreg" || (s.action == "Notify" && from.at ("app." + p) == "ending" && to.at ("app." + p) == "off"))
	  {
	    if (!notify (p, HA_LOG_APPLIER_STATE_UNREGISTERED, why))
	      {
		return false;
	      }
	    (void) model_path::scheduler::instance ().inject (actor (p), []
	    {
	      THREAD_ENTRY *e = thread_get_thread_entry_info ();
	      delete e->conn_entry;
	      e->conn_entry = NULL;
	    });
	    // the group's last section: it leaves the table
	    (void) model_path::scheduler::instance ().advance (actor (p), std::chrono::milliseconds (1));
	    for (int k = 0; k < 500 && bridge_css_ha_group_stop_flag (m_args[p].c_str ()) != -1; k++)
	      {
		usleep (10 * 1000);
	      }
	    m_site[p].clear ();
	    return true;
	  }
	if (s.action == "AppNotify" || s.action == "Notify")
	  {
	    if (from.at ("last." + p) == to.at ("last." + p))
	      {
		return true;	// a session's notice of "unregistered" when it registers: no step of the model
	      }
	    return notify (p, state_of (to.at ("last." + p)), why);
	  }
	if (s.action == "NotifySame")
	  {
	    // told again: the table keeps it. "unregistered" told again is the registration's notice, a mark as it is
	    return m_site[p].empty () || from.at ("last." + p) == "unreg" || notify (p, state_of (from.at ("last." + p)), why);
	  }
	if (s.action == "ToBeActive" || s.action == "ChangeState")
	  {
	    if (from.at ("srv") != "standby" || to.at ("srv") == "standby")
	      {
		return true;	// another change of mode: the table and the promotion are not in it
	      }
	    (void) css_change_ha_server_state (g_boot_thread, HA_SERVER_STATE_ACTIVE, false, HA_CHANGE_MODE_IMMEDIATELY,
					       true);
	    return true;
	  }
	why = " no driver step for action " + s.action;
	return false;
      }

      // the table as entries "state" (a free one) or "state:peer:incarnation", the entries past num free; app by
      // where the group's thread is
      std::map<std::string, std::string> code_state () override
      {
	int ids[16], states[16];
	const int num = bridge_css_ha_applier_table (ids, states, 16);
	std::string slots;
	for (int k = 0; k < m_n; k++)
	  {
	    const int st = k < num ? states[k] : HA_LOG_APPLIER_STATE_UNREGISTERED;
	    const std::string name = st == HA_LOG_APPLIER_STATE_WORKING ? "working" : st == HA_LOG_APPLIER_STATE_DONE ? "done"
				     : st == HA_LOG_APPLIER_STATE_RECOVERING ? "recovering" : "unreg";
	    slots += (k ? "," : "") + name + (k < num && name != "unreg" ? ":" + m_client_of[ids[k]] : std::string ());
	  }
	const HA_SERVER_STATE srv = css_ha_server_state ();
	std::map<std::string, std::string> code = { { "num", std::to_string (num) }, { "slots", slots },
	  { "srv", srv == HA_SERVER_STATE_ACTIVE ? "active" : srv == HA_SERVER_STATE_TO_BE_ACTIVE ? "to_be_active" : "standby" }
	};
	for (const auto &kv : m_args)
	  {
	    code["app." + kv.first] = bridge_css_ha_group_stop_flag (kv.second.c_str ()) == -1 ? "off"
				      : m_site[kv.first] == ENDED ? "ending" : "run";
	  }
	return code;
      }

      std::map<std::string, std::string> model_view (const std::map<std::string, std::string> &m) override
      {
	const std::vector<std::string> ps = fields (m.at ("slot"), "p"), sts = fields (m.at ("slot"), "st");
	const std::vector<std::string> is = int_fields (m.at ("slot"), "i");
	std::string slots;
	for (std::size_t k = 0; k < ps.size (); k++)
	  {
	    slots += (k ? "," : "") + sts[k] + (sts[k] == "unreg" ? std::string () : ":" + ps[k] + ":" + is[k]);
	  }
	std::map<std::string, std::string> v = { { "num", m.at ("num") }, { "slots", slots }, { "srv", m.at ("srv") } };
	for (const auto &kv : m_args)
	  {
	    v["app." + kv.first] = m.at ("app." + kv.first);
	  }
	return v;
      }

    private:
      std::mutex m_mutex;		// m_inc, m_peer_of, m_client_of: read by the groups' threads
      int m_n = 0;
      bool m_ok = false;
      int m_client = 1000;
      std::map<std::string, int> m_inc;
      std::map<int, std::string> m_client_of;
      std::map<std::string, std::string> m_args, m_peer_of;
      std::map<std::string, std::string> m_site;	// where a peer's group thread is parked, "" when it is gone
  };

  // a thread of the engine that reaches a group's first site is that group's actor; only the sites of the drivers park
  void on_step (const char *site)
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    if (model_path::scheduler::current ().empty () && strncmp (site, "hagroup.", 8) == 0
	&& (g_ha_group != nullptr || g_apply_slots != nullptr) && bridge_css_ha_group_current_args () != NULL)
      {
	const std::string name = g_ha_group != nullptr ? g_ha_group->actor_of (bridge_css_ha_group_current_args ())
				 : g_apply_slots->actor_of (bridge_css_ha_group_current_args ());
	if (!name.empty ())
	  {
	    s.bind (name);
	  }
      }
    if (!model_path::scheduler::current ().empty () && (strncmp (site, "hagroup.", 8) == 0
	|| strncmp (site, "laowner.", 8) == 0))
      {
	s.park (site);
      }
  }

  std::unique_ptr<driver> make_driver (const model_path::path &p)
  {
    const std::string m = module_of (p.cfg);
    if (m == "CopyLogFd")
      {
	return std::unique_ptr<driver> (new copy_log_fd_driver (p));
      }
    if (m == "ApplyOwner")
      {
	return std::unique_ptr<driver> (new apply_owner_driver (p));
      }
    if (m == "ApplySlots")
      {
	return std::unique_ptr<driver> (new apply_slots_driver (p));
      }
    if (m == "HaGroupImpl")
      {
	return std::unique_ptr<driver> (new ha_group_driver (p));
      }
    return nullptr;
  }
}

TEST (HaGroupPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "laowner.", "hagroup." });
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed = 0;
  bool holds = true;
  {
    std::unique_ptr<driver> d = make_driver (p);
    ASSERT_NE (d, nullptr) << "no driver for " << p.cfg;
    followed = d->follow (why);
    std::string inv;
    holds = d->invariants_hold (inv);
    if (!holds)
      {
	why += " | invariant: " + inv;
      }
  }
  model_path::scheduler::instance ().uninstall ();
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);

  if (p.is_mutant () || is_reject (p))
    {
      // the defect's path must be left before its last state, with the invariants kept where the code left it
      EXPECT_LT (followed, p.steps.size ()) << p.cfg << ": the code followed the mutant path to the end";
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
      std::cerr << "usage: test_ha_group_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
