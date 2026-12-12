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
 * test_acl_table_paths.cpp - the access control table of the driver sessions, driven along the paths of AclTable
 *
 * The spec (tooling repository docs/tla/CBRD-27430-B2, AclTable.tla) and its refinement map (MAP.md) describe the
 * table cas_server_acl_check reads and cas_server_acl_reload puts in place. A path file is a TLC counterexample of one
 * cfg. The code runs in this process with no server (the table is a global of libcubrid):
 *   l<k>, a loading thread: cas_server_acl_reload, parked after it took cas_Acl_load_mutex (LStart), after it parsed
 *      the file (LParse) and after it put its table in place and released both mutexes (LSwap);
 *   c<k>, a checking session thread: cas_server_acl_check of a client that is not the local host (CCheck);
 *   the administrator: the test rewrites the access control file (FEdit). Edit v of the file has the rule
 *      acldb:user<v>:<its ip file>; an unreadable edit has a line without its parts.
 * After every step the code's state is compared with the model's: the table in place (tver: the edit its rule's user
 * names, 0 when cleared), the mark (failed) and whether a load finished (loaded), which loader holds the load mutex
 * (loadLock), and what each check read (sver, sfail).
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path must be left by the code before the end. The same test fails on a build with the defect planted.
 */

#include "model_path.hpp"

#include "error_manager.h"
#include "system_parameter.h"

#include "gtest/gtest.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

extern void cas_server_acl_reload (void);
extern int cas_server_acl_check (const char *broker, const char *dbname, const char *dbuser,
				 const unsigned char *address);
extern void bridge_acl_last_check (char *user, std::size_t size, bool *failed);
extern void bridge_acl_in_place (const char *broker, char *user, std::size_t size, bool *failed, bool *loaded);

namespace
{
  std::string g_path_file;
  std::string g_dir;	// the test's access control file and ip files

  const char *BROKER = "aclbrk";

  class acl_table_driver
  {
    public:
      explicit acl_table_driver (const model_path::path &p)
	: m_path (p)
	, m_nl (std::atoi (p.constant ("NL").c_str ()))
	, m_nc (std::atoi (p.constant ("NC").c_str ()))
      {
	for (int k = 1; k <= m_nl; k++)
	  {
	    m_actor["l" + std::to_string (k)].reset (new model_path::actor ("l" + std::to_string (k)));
	  }
	for (int k = 1; k <= m_nc; k++)
	  {
	    m_actor["c" + std::to_string (k)].reset (new model_path::actor ("c" + std::to_string (k)));
	  }
	m_sver.assign (m_nc + 1, 0);
	m_sfail.assign (m_nc + 1, false);
	write_file (1, false);
      }

      ~acl_table_driver ()
      {
	sched ().uninstall ();
	for (auto &a : m_actor)
	  {
	    a.second.reset ();
	  }
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (getenv ("MODEL_PATH_TRACE") != NULL)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << std::endl;
	      }
	    if (!take (i, why) || !compare (m_path.steps[i].state, why))
	      {
		break;
	      }
	  }
	return i;
      }

    private:
      static model_path::scheduler &sched ()
      {
	return model_path::scheduler::instance ();
      }

      static std::string at (const std::map<std::string, std::string> &state, const std::string &var, int k)
      {
	std::vector<std::string> e (1);
	for (char ch : state.at (var))
	  {
	    if (ch == ':')
	      {
		e.emplace_back ();
	      }
	    else
	      {
		e.back () += ch;
	      }
	  }
	return k >= 1 && k <= (int) e.size () ? e[k - 1] : "";
      }

      // the actor whose place changed: a loader (lpc) or a checker (cpc)
      std::string actor_of (std::size_t i) const
      {
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	for (int k = 1; k <= m_nl; k++)
	  {
	    if (at (from, "lpc", k) != at (to, "lpc", k))
	      {
		return "l" + std::to_string (k);
	      }
	  }
	for (int k = 1; k <= m_nc; k++)
	  {
	    if (at (from, "cpc", k) != at (to, "cpc", k))
	      {
		return "c" + std::to_string (k);
	      }
	  }
	return "";
      }

      bool at_site (const std::string &name, const char *site, const std::string &got, std::string &why)
      {
	if (got == site)
	  {
	    return true;
	  }
	why = " " + name + " is at '" + got + "', not at " + site;
	return false;
      }

      // edit v of the access control file, readable in full or not
      void write_file (int v, bool bad)
      {
	const std::string ip = g_dir + "/ip_" + std::to_string (v) + ".txt";
	std::ofstream (ip) << "10.0.0.*\n";
	std::ofstream out (g_dir + "/acl.conf");
	out << "[%" << BROKER << "]\n";
	out << (bad ? "acldb_without_its_parts\n" : "acldb:user" + std::to_string (v) + ":" + ip + "\n");
      }

      static int version_of (const char *user)
      {
	return strncmp (user, "user", 4) == 0 ? std::atoi (user + 4) : 0;
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &st = m_path.steps[i];
	const std::string &a = st.action;
	const std::string who = actor_of (i);

	if (a == "FEdit")
	  {
	    write_file (std::atoi (st.state.at ("fver").c_str ()), st.state.at ("fbad") == "TRUE");
	    return true;
	  }
	if (a == "LStart")
	  {
	    return at_site (who, "acl.load.locked", m_actor[who]->post ([] { cas_server_acl_reload (); }), why);
	  }
	if (a == "LParse")
	  {
	    return at_site (who, "acl.load.parsed", sched ().advance (who), why);
	  }
	if (a == "LSwap")
	  {
	    return at_site (who, "acl.load.swapped", sched ().advance (who), why)
		   && at_site (who, model_path::scheduler::IDLE, sched ().advance (who), why);
	  }
	if (a == "CCheck" || a == "CCheckTable")
	  {
	    const int c = std::atoi (who.c_str () + 1);
	    const bool half = st.state.at ("cpc").find ("half") != std::string::npos && a == "CCheck";
	    std::string got = a == "CCheck" ? m_actor[who]->post ([] ()
	    {
	      const unsigned char address[4] = { 10, 0, 0, 7 };
	      (void) cas_server_acl_check (BROKER, "acldb", "user1", address);
	    }) : sched ().advance (who);
	    if (half)
	      {
		// the mutant read the mark into a local: the code shows it with the table it reads at its second step
		m_sfail[c] = st.state.at ("sfail").find ("TRUE") != std::string::npos;
		return at_site (who, "acl.check.half", got, why);
	      }
	    if (!at_site (who, model_path::scheduler::IDLE, got, why))
	      {
		return false;
	      }
	    char user[64] = "";
	    bool failed = false;
	    (void) sched ().inject (who, [&user, &failed] { bridge_acl_last_check (user, sizeof (user), &failed); });
	    m_sver[c] = version_of (user);
	    m_sfail[c] = failed;
	    return true;
	  }
	if (a == "CAgain")
	  {
	    return true;
	  }
	why = " no driver for action " + a;
	return false;
      }

      bool expect (const std::map<std::string, std::string> &want, const std::string &var, const std::string &got,
		   std::string &why)
      {
	if (want.at (var) == got)
	  {
	    return true;
	  }
	why = " " + var + ": the model has " + want.at (var) + ", the code " + got;
	return false;
      }

      bool compare (const std::map<std::string, std::string> &want, std::string &why)
      {
	char user[64] = "";
	bool failed, loaded;
	bridge_acl_in_place (BROKER, user, sizeof (user), &failed, &loaded);
	int lock = 0;
	for (int k = 1; k <= m_nl; k++)
	  {
	    const std::string site = sched ().site_of ("l" + std::to_string (k), std::chrono::milliseconds (20));
	    if (site == "acl.load.locked" || site == "acl.load.parsed")
	      {
		lock = k;
	      }
	  }
	// a load that failed leaves no table (cas_Acl_table.clear ()): the edit it read (tver, a check's sver) is the
	// model's only
	std::string sver, sfail;
	for (int c = 1; c <= m_nc; c++)
	  {
	    sver += (c > 1 ? ":" : "") + (m_sfail[c] ? at (want, "sver", c) : std::to_string (m_sver[c]));
	    sfail += (c > 1 ? ":" : "") + std::string (m_sfail[c] ? "TRUE" : "FALSE");
	  }
	return expect (want, "failed", failed ? "TRUE" : "FALSE", why)
	       && (failed || expect (want, "tver", std::to_string (version_of (user)), why))
	       && expect (want, "loaded", loaded ? "TRUE" : "FALSE", why)
	       && (want.at ("loadLock") == "0" || lock == 0 || expect (want, "loadLock", std::to_string (lock), why))
	       && expect (want, "sver", sver, why) && expect (want, "sfail", sfail, why);
      }

      const model_path::path &m_path;
      const int m_nl, m_nc;
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
      std::vector<int> m_sver;
      std::vector<bool> m_sfail;
  };
}

TEST (AclTablePath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_EQ (er_init (NULL, ER_NEVER_EXIT), NO_ERROR);
  // the checks read the test's file: ACCESS_CONTROL on, its file the test's (CUBRID_<PARAMETER> at the load)
  setenv ("CUBRID_CAS_ACCESS_CONTROL", "yes", 1);
  setenv ("CUBRID_CAS_ACCESS_CONTROL_FILE", (g_dir + "/acl.conf").c_str (), 1);
  ASSERT_EQ (sysprm_load_and_init (NULL, NULL, SYSPRM_LOAD_ALL), NO_ERROR);
  ASSERT_TRUE (prm_get_bool_value (PRM_ID_CAS_ACCESS_CONTROL));
  model_path::scheduler::instance ().install ({ "acl." });

  std::string why;
  std::size_t followed;
  {
    acl_table_driver d (p);
    followed = d.follow (why);
    if (followed < p.steps.size () && getenv ("MODEL_PATH_TRACE") != NULL)
      {
	std::cerr << p.cfg << ": left at step " << p.steps[followed].n << " (" << p.steps[followed].action << "):" << why
		  << std::endl;
      }
  }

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
      std::cerr << "usage: test_acl_table_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // the files of this run, in the test's working directory (the build tree)
  char cwd[4096];
  g_dir = std::string (getcwd (cwd, sizeof (cwd)) != NULL ? cwd : ".") + "/acl_" + std::to_string (getpid ());
  (void) mkdir (g_dir.c_str (), 0700);
  const int rc = RUN_ALL_TESTS ();
  for (const char *f : { "/acl.conf" })
    {
      (void) unlink ((g_dir + f).c_str ());
    }
  for (int v = 1; v <= 8; v++)
    {
      (void) unlink ((g_dir + "/ip_" + std::to_string (v) + ".txt").c_str ());
    }
  (void) rmdir (g_dir.c_str ());
  return rc;
}
