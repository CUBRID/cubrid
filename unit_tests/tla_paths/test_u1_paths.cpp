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
 * test_u1_paths.cpp - the server's flashback session and the tde key file, driven along the paths of FoldOwner and
 *                     TdeKeys
 *
 * The specs (tooling repository docs/tla/CBRD-27430-U1, FoldOwner.tla and TdeKeys.tla) and their refinement map
 * (MAP.md) describe who owns the server's one flashback session when its owner can be a thin command tool's session,
 * and the key file that tde utilities in sessions and a backup share. The test boots the server in-process on a
 * database of its own; every connection or tde session of the model is an actor thread with a thread entry of the
 * server.
 *
 * FoldOwner: a socket client's connection entry is css_make_conn () of a socket put on one fd number per set
 * (SockA reuse one number, SockB another); a tool's session has an entry without a socket, as driver_session.cpp
 * makes it, and keeps what a flashback summary request keeps (bridge_util_sv_flashback_keep). Each request step is
 * the flashback.c call the request handlers make: SumClaim* flashback_initialize () (parked at flashback.claimed,
 * then SumClear lets it finish), SumRange the range and the floor, SumEnd / LogMore flashback_end_request (),
 * SumFail / LogFinish flashback_reset_if_owner (), LogBegin flashback_begin_request (); SessEndReset is
 * util_server_session_end (), SessEndFree the free of the entry; SockClose is css_shutdown_conn () called by the
 * test's thread. SumReceive is a mark (the request read off the socket). Compared after every step: the owner's
 * fd, client id and busy flag, whose range the session state holds, each entry's status.
 *
 * TdeKeys: a tde session is util_server_request ("tde", generate) on its actor, parked at tde.locked, tde.opened,
 * tde.picked and tde.written; the backup is fileio_mount () of the key file as logpb_backup mounts it, a read
 * through its descriptor and fileio_dismount (). Compared after every step: the slots of the key file that hold a
 * key, who holds the tde mutex, the backup's descriptor and whether a read through it failed.
 *
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the
 *     end. The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "boot_sr.h"
#include "connection_sr.h"
#include "critical_section.h"
#include "error_manager.h"
#include "file_io.h"
#include "flashback.h"
#include "log_volids.hpp"
#include "message_catalog.h"
#include "system_parameter.h"
#include "tde.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"
#include "utility.h"

#include "gtest/gtest.h"

#include <fcntl.h>
#include <fstream>
#include <memory>
#include <set>
#include <sys/socket.h>
#include <unistd.h>

// flashback.c, util_cs.c, under CUBRID_UNIT_TEST_ENABLED
extern void bridge_flashback_owner_state (SOCKET *fd, int *client_id, bool *busy, LOG_LSA *range_start);
extern void bridge_util_sv_flashback_keep (const char *tables);
extern bool bridge_util_sv_tde_held (void);

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("U1_PATHS_DB");
    return name != nullptr ? name : "u1pathsdb";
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
    // a refused claim or trylock sets an error, whose call stack dump through addr2line outlasts the step's wait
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

  // the names of a set constant: {"a1", "a2"} -> a1, a2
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

  const std::string &value (const std::map<std::string, std::string> &state, const std::string &name)
  {
    static const std::string none;
    auto it = state.find (name);
    return it != state.end () ? it->second : none;
  }

  std::string compare (const std::map<std::string, std::string> &code, const std::map<std::string, std::string> &model)
  {
    std::string why;
    for (const auto &kv : code)
      {
	auto it = model.find (kv.first);
	if (it != model.end () && it->second != kv.second)
	  {
	    why += " " + kv.first + ": code " + kv.second + ", model " + it->second + ";";
	  }
      }
    return why;
  }

  // what every driver of this file answers
  class driver
  {
    public:
      virtual ~driver () = default;

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (const model_path::path &p, std::string &why)
      {
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	if (!ready (why))
	  {
	    return 0;
	  }
	std::size_t i;
	for (i = 1; i < p.steps.size (); i++)
	  {
	    if (trace)
	      {
		std::cerr << "step " << p.steps[i].n << " " << p.steps[i].action << " " << p.steps[i].who () << std::endl;
	      }
	    if (!take (p, i, why))
	      {
		return i;
	      }
	    why = compare (code_state (), p.steps[i].state);
	    if (!why.empty ())
	      {
		return i;
	      }
	  }
	return i;
      }

    protected:
      virtual bool ready (std::string &why) = 0;
      virtual bool take (const model_path::path &p, std::size_t i, std::string &why) = 0;
      virtual std::map<std::string, std::string> code_state () = 0;

      // the actor's next command, which must end at the site want
      static bool run (model_path::actor &a, std::string &site, std::function<void ()> work, const std::string &want,
		       std::string &why)
      {
	if (site != model_path::scheduler::IDLE)
	  {
	    why = " " + a.name () + " is at " + (site.empty () ? std::string ("no site") : site) + ", not free";
	    return false;
	  }
	site = a.post (std::move (work));
	return at (a, site, want, why);
      }

      // lets the parked actor go on to the site want
      static bool go (model_path::actor &a, std::string &site, const std::string &want, std::string &why)
      {
	if (site == model_path::scheduler::IDLE || site.empty ())
	  {
	    why = " " + a.name () + " is not parked in a step";
	    return false;
	  }
	site = model_path::scheduler::instance ().advance (a.name ());
	return at (a, site, want, why);
      }

      static bool at (model_path::actor &a, const std::string &site, const std::string &want, std::string &why)
      {
	if (site != want)
	  {
	    why = " " + a.name () + " went to " + (site.empty () ? std::string ("no site") : site) + ", not to " + want;
	    return false;
	  }
	return true;
      }
  };

  // ---- FoldOwner ----

  class fold_owner_driver : public driver
  {
    public:
      explicit fold_owner_driver (const model_path::path &p)
      {
	int k = 0;
	for (const char *set :
	     { "SockA", "SockB", "Sess"
	     })
	  {
	    for (const std::string &n : names (p.constant (set)))
	      {
		conn &c = m_conns[n];
		c.name = n;
		c.set = set;
		c.range_page = 100 + k++;
		c.actor.reset (new model_path::actor (n));
		c.actor->post ([&c] { c.entry = claim (); });
	      }
	  }
      }

      ~fold_owner_driver () override
      {
	model_path::scheduler::instance ().uninstall ();
	for (auto &kv : m_conns)
	  {
	    conn &c = kv.second;
	    c.actor.reset ();
	    if (c.made && !c.freed)
	      {
		css_prepare_shutdown_conn (c.entry_conn);
		css_free_conn (c.entry_conn);
	      }
	    if (c.entry != nullptr)
	      {
		c.entry->conn_entry = NULL;
		c.entry->m_status = cubthread::entry::status::TS_DEAD;
	      }
	  }
	for (int fd :
	     {
		     FD_A, FD_B
	     })
	  {
	    (void) close (fd);
	  }
	for (int fd : m_peers)
	  {
	    (void) close (fd);
	  }
      }

    private:
      // the fd numbers of the two socket sets: a later connection of a set is handed the number again
      static constexpr int FD_A = 700;
      static constexpr int FD_B = 701;

      struct conn
      {
	std::string name, set;
	std::unique_ptr<model_path::actor> actor;
	THREAD_ENTRY *entry = nullptr;
	CSS_CONN_ENTRY *entry_conn = nullptr;
	int client_id = -1;
	int range_page = 0;
	bool made = false;
	bool freed = false;
	std::string site = model_path::scheduler::IDLE;
	int error = NO_ERROR;
	bool begun = false;
      };

      bool ready (std::string &why) override
      {
	for (auto &kv : m_conns)
	  {
	    if (kv.second.entry == nullptr)
	      {
		why = " " + kv.first + " got no thread entry";
		return false;
	      }
	  }
	return true;
      }

      bool take (const model_path::path &p, std::size_t i, std::string &why) override
      {
	const model_path::step &s = p.steps[i];
	const std::string who = s.who ();
	auto it = m_conns.find (who);
	if (it == m_conns.end ())
	  {
	    // Terminated, or a step of no connection
	    return s.action == "Terminated";
	  }
	conn &c = it->second;
	const auto &from = p.steps[i - 1].state, &to = s.state;
	const std::string pc_from = value (from, "pc." + who), pc_to = value (to, "pc." + who);
	const std::string st_from = value (from, "st." + who), st_to = value (to, "st." + who);
	const std::string &a = s.action;
	const bool ends = a == "SumEnd" || a == "LogMore" || a == "End";

	if (st_from == "new" && st_to == "open")
	  {
	    return c.set == "Sess" ? sess_open (c, why) : sock_open (c);
	  }
	if (st_from == "open" && st_to == "closed")
	  {
	    if (c.set != "Sess")
	      {
		css_shutdown_conn (c.entry_conn);	// the client hangs up, whatever its request is doing
		return true;
	      }
	    c.freed = true;
	    return run (*c.actor, c.site, [&c]
	    {
	      c.entry->conn_entry = NULL;
	      css_prepare_shutdown_conn (c.entry_conn);
	      css_free_conn (c.entry_conn);
	    }, model_path::scheduler::IDLE, why);
	  }
	if (pc_from == "idle" && pc_to == "claiming")
	  {
	    return true;	// the request is read off the socket: a mark
	  }
	if (pc_from == "idle" && pc_to == "ending")
	  {
	    return run (*c.actor, c.site, [] { util_server_session_end (); }, model_path::scheduler::IDLE, why);
	  }
	if ((pc_from == "idle" || pc_from == "claiming") && (pc_to == "sum_clear" || pc_to == pc_from || pc_to == "idle"))
	  {
	    if (pc_to != "sum_clear" && a.find ("Claim") == std::string::npos)
	      {
		if (a == "LogBegin" || a == "Begin")
		  {
		    return begin (c, false, why);
		  }
		why = " no driver step for " + a + " of " + who;
		return false;
	      }
	    const bool granted = pc_to == "sum_clear";
	    if (!run (*c.actor, c.site, [&c] { c.error = flashback_initialize (c.entry); },
		      granted ? "flashback.claimed" : model_path::scheduler::IDLE, why))
	      {
		return false;
	      }
	    if (!granted && c.error != ER_FLASHBACK_DUPLICATED_REQUEST)
	      {
		why = " the claim was not refused as a duplicated request";
		return false;
	      }
	    return true;
	  }
	if (pc_from == "sum_clear" && pc_to == "sum_range")
	  {
	    return go (*c.actor, c.site, model_path::scheduler::IDLE, why) && c.error == NO_ERROR;
	  }
	if (pc_from == "sum_range" && pc_to == "sum_end")
	  {
	    return run (*c.actor, c.site, [&c]
	    {
	      LOG_LSA start = { c.range_page, 0 }, end = { c.range_page, 8 };
	      flashback_set_session_range (c.entry, &start, &end);
	      flashback_set_min_log_pageid_to_keep (c.entry, &start);
	    }, model_path::scheduler::IDLE, why);
	  }
	if ((pc_from == "sum_range" || pc_from == "sum_end" || pc_from == "log") && pc_to == "idle")
	  {
	    if (ends && pc_from != "sum_range")
	      {
		return run (*c.actor, c.site, [&c, pc_from]
		{
		  if (pc_from == "log")
		    {
		      LOG_LSA start = { c.range_page, 16 }, end = { c.range_page, 24 };
		      flashback_set_issued_lsa (c.entry, &start, &end);
		    }
		  flashback_end_request (c.entry);
		}, model_path::scheduler::IDLE, why);
	      }
	    return run (*c.actor, c.site, [&c] { flashback_reset_if_owner (c.entry); }, model_path::scheduler::IDLE, why);
	  }
	if (pc_from == "idle" && pc_to == "log")
	  {
	    return begin (c, true, why);
	  }
	why = " no driver step for " + a + " of " + who + " (pc " + pc_from + " -> " + pc_to + ", st " + st_from + " -> "
	      + st_to + ")";
	return false;
      }

      bool begin (conn &c, bool want, std::string &why)
      {
	if (!run (*c.actor, c.site, [&c] { c.begun = flashback_begin_request (c.entry); }, model_path::scheduler::IDLE,
		  why))
	  {
	    return false;
	  }
	if (c.begun != want)
	  {
	    why = std::string (" GET_LOGINFO was ") + (c.begun ? "begun" : "refused");
	    return false;
	  }
	return true;
      }

      // a client connects on its set's fd number
      bool sock_open (conn &c)
      {
	int sv[2];
	const int fd = c.set == "SockA" ? FD_A : FD_B;
	if (socketpair (AF_UNIX, SOCK_STREAM, 0, sv) != 0 || dup2 (sv[0], fd) != fd)
	  {
	    return false;
	  }
	(void) close (sv[0]);
	m_peers.push_back (sv[1]);
	c.entry_conn = css_make_conn (fd);
	if (c.entry_conn == NULL)
	  {
	    return false;
	  }
	css_insert_into_active_conn_list (c.entry_conn);
	c.entry->conn_entry = c.entry_conn;
	c.client_id = c.entry_conn->client_id;
	c.made = true;
	return true;
      }

      // a tool's session: an entry without a socket, and what its summary request keeps
      bool sess_open (conn &c, std::string &why)
      {
	if (!run (*c.actor, c.site, [&c]
	{
	  c.entry_conn = css_make_conn (INVALID_SOCKET);
	    if (c.entry_conn != NULL)
	      {
		css_insert_into_active_conn_list (c.entry_conn);
		c.entry->conn_entry = c.entry_conn;
		bridge_util_sv_flashback_keep ("t1");
	      }
	  }, model_path::scheduler::IDLE, why))
	{
	  return false;
	}
	if (c.entry_conn == NULL)
	  {
	    why = " no connection entry for " + c.name;
	    return false;
	  }
	c.client_id = c.entry_conn->client_id;
	c.made = true;
	return true;
      }

      std::map<std::string, std::string> code_state () override
      {
	std::map<std::string, std::string> code;
	SOCKET fd;
	int client_id;
	bool busy;
	LOG_LSA range;
	bridge_flashback_owner_state (&fd, &client_id, &busy, &range);
	code["ownerFd"] = fd == INVALID_SOCKET ? "none" : fd == FD_A ? "fdA" : fd == FD_B ? "fdB" : "fd" + std::to_string (fd);
	code["ownerId"] = client_id == -1 ? "none" : "client " + std::to_string (client_id);
	code["range"] = LSA_ISNULL (&range) ? "none" : "page " + std::to_string (range.pageid);
	for (const auto &kv : m_conns)
	  {
	    const conn &c = kv.second;
	    if (client_id != -1 && c.made && c.client_id == client_id)
	      {
		code["ownerId"] = c.name;
	      }
	    if (!LSA_ISNULL (&range) && range.pageid == c.range_page)
	      {
		code["range"] = c.name;
	      }
	    code["st." + c.name] = !c.made ? "new" : c.freed || c.entry_conn->status != CONN_OPEN ? "closed" : "open";
	  }
	code["busy"] = busy ? "TRUE" : "FALSE";
	return code;
      }

      std::map<std::string, conn> m_conns;
      std::vector<int> m_peers;
  };

  // ---- TdeKeys ----

  class tde_keys_driver : public driver
  {
    public:
      explicit tde_keys_driver (const model_path::path &p)
	: m_backup (new model_path::actor ("b"))
      {
	for (const std::string &n : names (p.constant ("Tde")))
	  {
	    session &t = m_tde[n];
	    t.name = n;
	    t.actor.reset (new model_path::actor (n));
	    t.actor->post ([&t] { t.entry = claim (); });
	  }
	m_backup->post ([this] { m_backup_entry = claim (); });
	tde_make_keys_file_fullname (m_path, boot_db_full_name (), false);
	std::ifstream in (m_path, std::ios::binary);
	m_saved.assign ((std::istreambuf_iterator<char> (in)), std::istreambuf_iterator<char> ());
	// the model's slots that hold a key at the start are the file's first items
	const std::string keys = value (p.steps[0].state, "keys");
	m_offset = keys.empty () ? 0 : 1;
      }

      ~tde_keys_driver () override
      {
	model_path::scheduler::instance ().uninstall ();
	m_backup.reset ();
	for (auto &kv : m_tde)
	  {
	    kv.second.actor.reset ();
	  }
	if (m_bvdes != NULL_VOLDES)
	  {
	    fileio_dismount (g_boot_thread, m_bvdes);
	  }
	// the next path starts from the key file of the database as it was made
	std::ofstream out (m_path, std::ios::binary | std::ios::trunc);
	out.write (m_saved.data (), (std::streamsize) m_saved.size ());
	for (THREAD_ENTRY *e : entries ())
	  {
	    e->m_status = cubthread::entry::status::TS_DEAD;
	  }
      }

    private:
      struct session
      {
	std::string name;
	std::unique_ptr<model_path::actor> actor;
	THREAD_ENTRY *entry = nullptr;
	std::string site = model_path::scheduler::IDLE;
	int status = EXIT_SUCCESS;
      };

      std::vector<THREAD_ENTRY *> entries ()
      {
	std::vector<THREAD_ENTRY *> out;
	for (auto &kv : m_tde)
	  {
	    if (kv.second.entry != nullptr)
	      {
		out.push_back (kv.second.entry);
	      }
	  }
	if (m_backup_entry != nullptr)
	  {
	    out.push_back (m_backup_entry);
	  }
	return out;
      }

      bool ready (std::string &why) override
      {
	if (entries ().size () != m_tde.size () + 1 || m_saved.empty ())
	  {
	    why = " the actors got no thread entry, or the key file could not be read";
	    return false;
	  }
	return true;
      }

      bool take (const model_path::path &p, std::size_t i, std::string &why) override
      {
	const model_path::step &s = p.steps[i];
	const std::string &a = s.action;
	if (a == "BackupMount" || a == "BackupRead" || a == "BackupDismount")
	  {
	    return run (*m_backup, m_backup_site, [this, a]
	    {
	      if (a == "BackupMount")
		{
		  // logpb_backup: the key file as a volume, for its whole run
		  m_bvdes = fileio_mount (m_backup_entry, boot_db_full_name (), m_path, LOG_DBTDE_KEYS_VOLID, 1, false);
		}
	      else if (a == "BackupRead")
		{
		  char buf[16];
		  m_bad_read = m_bad_read || pread (m_bvdes, buf, sizeof (buf), 0) < 0;
		}
	      else
		{
		  fileio_dismount (m_backup_entry, m_bvdes);
		  m_bvdes = NULL_VOLDES;
		  m_dismounted = true;
		}
	    }, model_path::scheduler::IDLE, why);
	  }
	if (a == "Terminated")
	  {
	    return true;
	  }
	auto it = m_tde.find (s.who ());
	if (it == m_tde.end ())
	  {
	    why = " no driver step for " + a;
	    return false;
	  }
	session &t = it->second;
	if (a == "TryLock")
	  {
	    const bool refused = value (s.state, "tpc." + t.name) == "refused";
	    if (!run (*t.actor, t.site, [&t]
	    {
	      // a request's arguments (CAS_CSQL_UTILITY_INT_ARGS, _STR_ARGS): TDE_REQ_GENERATE, no index, no printed key
	      int iv[16] = { 0 };
		const char *sv[16] = { "", "", "" };
		FILE *null = fopen ("/dev/null", "w");
		t.status = util_server_request (UTIL_OPTION_TDE, iv, sv, null, null, null, null);
		fclose (null);
	      }, refused ? model_path::scheduler::IDLE : "tde.locked", why))
	    {
	      return false;
	    }
	    if (refused && t.status != EXIT_FAILURE)
	      {
		why = " the tde utility of " + t.name + " was not refused";
		return false;
	      }
	    return true;
	  }
	static const std::map<std::string, std::string> next =
	{
	  { "Open", "tde.opened" }, { "Pick", "tde.picked" }, { "Write", "tde.written" }, { "Close", model_path::scheduler::IDLE }
	};
	auto n = next.find (a);
	if (n == next.end ())
	  {
	    why = " no driver step for " + a;
	    return false;
	  }
	if (!go (*t.actor, t.site, n->second, why))
	  {
	    return false;
	  }
	if (a == "Close" && t.status != EXIT_SUCCESS)
	  {
	    why = " the tde utility of " + t.name + " failed";
	    return false;
	  }
	return true;
      }

      std::map<std::string, std::string> code_state () override
      {
	std::map<std::string, std::string> code;
	// the slots of the key file that hold a key
	std::set<int> slots;
	const int fd = open (m_path, O_RDONLY);
	if (fd >= 0)
	  {
	    TDE_MK_FILE_ITEM item;
	    for (int k = 0;
		 pread (fd, &item, TDE_MK_FILE_ITEM_SIZE, TDE_MK_FILE_ITEM_OFFSET (k)) == (ssize_t) TDE_MK_FILE_ITEM_SIZE; k++)
	      {
		if (item.created_time != -1 && k + m_offset > 0)
		  {
		    slots.insert (k + m_offset);
		  }
	      }
	    (void) close (fd);
	  }
	std::string keys;
	for (int k : slots)
	  {
	    keys += (keys.empty () ? "" : ",") + std::to_string (k);
	  }
	code["keys"] = keys;
	// who holds the tde mutex: when it is held, the session between its lock and its close
	code["lock"] = "none";
	if (bridge_util_sv_tde_held ())
	  {
	    code["lock"] = "nobody's";
	    for (const auto &kv : m_tde)
	      {
		const std::string &site = kv.second.site;
		if (site == "tde.locked" || site == "tde.opened" || site == "tde.picked" || site == "tde.written")
		  {
		    code["lock"] = code["lock"] == "nobody's" ? kv.first : "two sessions";
		  }
	      }
	  }
	code["bfd"] = m_bvdes == NULL_VOLDES ? "none" : fcntl (m_bvdes, F_GETFD) < 0 ? "closed" : "open";
	code["badRead"] = m_bad_read ? "TRUE" : "FALSE";
	return code;
      }

      std::map<std::string, session> m_tde;
      std::unique_ptr<model_path::actor> m_backup;
      THREAD_ENTRY *m_backup_entry = nullptr;
      std::string m_backup_site = model_path::scheduler::IDLE;
      char m_path[PATH_MAX] = { 0 };
      std::string m_saved;
      int m_offset = 0;
      int m_bvdes = NULL_VOLDES;
      bool m_bad_read = false;
      bool m_dismounted = false;
  };
}

TEST (U1Path, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  const bool owner = p.cfg.compare (0, 9, "FoldOwner") == 0;
  model_path::scheduler::instance ().install ({ owner ? "flashback." : "tde." });

  std::string why;
  std::size_t followed;
  {
    std::unique_ptr<driver> d;
    if (owner)
      {
	d.reset (new fold_owner_driver (p));
      }
    else
      {
	d.reset (new tde_keys_driver (p));
      }
    followed = d->follow (p, why);
  }
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);

  if (p.is_mutant ())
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
      std::cerr << "usage: test_u1_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
