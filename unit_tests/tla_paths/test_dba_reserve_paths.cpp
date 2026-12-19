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
 * test_dba_reserve_paths.cpp - the seats of a fold server, the DBA reserve among them, driven along the paths of
 *                              DbaReserve
 *
 * The spec (tooling repository docs/tla/CBRD-27430-reserve, DbaReserve.tla) makes every action one section under
 * css_Conn_rule_lock, so the test's own thread takes the actions in the path's order and needs no actor:
 *   Admit       css_increment_num_conn_fold, as handle_handoff / handle_direct_connect take a session's seat (normal_only
 *               for a connection whose login went back to its broker)
 *   Login       css_settle_fold_seat, as driver_session_run does once the login knows whether the user is in the
 *               DBA group; for an SSL user outside it css_fold_seat_wait_begin and css_take_moved_fold_seat first
 *   WaitEnd     the SSL wait's end: css_fold_seat_wait_end, then css_settle_fold_seat (registry_settle_seat)
 *   LoginFail   css_decrement_num_conn_fold with the seat the admission took (an undone adoption, a failed login)
 *   End, Kill   css_decrement_num_conn_fold with the seat the login left, as css_free_conn gives it back
 * A user of Users and Dbas is a broker session (a normal client type), of Admins an admin csql. After every step the
 * code's counters (normal, admin reserve, DBA reserve, admitted into the reserve) and each connection's seat are
 * compared with the model's cnt and seat.
 *   - a witness path must be followed;
 *   - a mutant path must be left by the code, with the counters still conserved where it leaves. The same test
 *     fails on a build with the defect planted (mutants/<Mutant>.patch).
 */

#include "model_path.hpp"

#include "connection_defs.h"
#include "connection_sr.h"
#include "dbtype_def.h"
#include "error_code.h"

#include "gtest/gtest.h"

#include <algorithm>
#include <set>

// connection_sr.c, under CUBRID_UNIT_TEST_ENABLED
extern void bridge_css_seats_reset (int max_clients, int reserved_dba_clients);
extern void bridge_css_seats (int *normal, int *admin, int *reserve, int *admitted);

namespace
{
  std::string g_path_file;

  std::set<std::string> names (const std::string &set_text)
  {
    std::string body = set_text;
    body.erase (std::remove_if (body.begin (), body.end (), [] (char c)
    {
      return c == '{' || c == '}' || c == ' ';
    }), body.end ());
    std::vector<std::string> v = model_path::split (body, ',');
    return std::set<std::string> (v.begin (), v.end ());
  }

  class dba_reserve_driver
  {
    public:
      explicit dba_reserve_driver (const model_path::path &p)
	: m_path (p)
      {
	m_users = names (p.constant ("Users"));
	m_dbas = names (p.constant ("Dbas"));
	m_admins = names (p.constant ("Admins"));
	m_ssl = names (p.constant ("SSL"));
	for (const std::set<std::string> *s :
	     {
		     &m_users, &m_dbas, &m_admins
	     })
	  {
	    for (const std::string &x : *s)
	      {
		m_pc[x] = "idle";
		m_seat[x] = CSS_FOLD_SEAT_RULE;
	      }
	  }
	bridge_css_seats_reset (std::stoi (p.constant ("MaxN")), std::stoi (p.constant ("R")));
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	for (std::size_t i = 0; i < m_path.steps.size (); i++)
	  {
	    const model_path::step &s = m_path.steps[i];
	    if (i > 0 && !take (s, why))
	      {
		return i;
	      }
	    if (!same (s, why))
	      {
		return i;
	      }
	  }
	return m_path.steps.size ();
      }

      // the counters keep every seat a connection holds (Seats of the spec, on the code's state)
      bool conserved (std::string &why)
      {
	int n, a, rc, k;
	bridge_css_seats (&n, &a, &rc, &k);
	int seated = 0, res = 0;
	for (const auto &kv : m_pc)
	  {
	    if (kv.second != "idle")
	      {
		seated++;
		res += m_seat[kv.first] == CSS_FOLD_SEAT_DBA_RESERVE;
	      }
	  }
	if (n < 0 || a < 0 || rc < 0 || rc > k || k != res || n + a + rc != seated)
	  {
	    why += " (counters n=" + std::to_string (n) + " a=" + std::to_string (a) + " rc=" + std::to_string (rc)
		   + " k=" + std::to_string (k) + " against " + std::to_string (seated) + " seated, "
		   + std::to_string (res) + " admitted into the reserve)";
	    return false;
	  }
	return true;
      }

    private:
      BOOT_CLIENT_TYPE type_of (const std::string &x) const
      {
	return m_admins.count (x) != 0 ? DB_CLIENT_TYPE_ADMIN_CSQL : DB_CLIENT_TYPE_BROKER;
      }

      // the connection a step is about: its actor, else the first key that names a connection (a record such as
      // cnt puts its field names among the keys of a trace path's step)
      std::string conn_of (const model_path::step &s) const
      {
	if (m_pc.count (s.actor) != 0)
	  {
	    return s.actor;
	  }
	for (const std::string &k : s.keys)
	  {
	    if (m_pc.count (k) != 0)
	      {
		return k;
	      }
	  }
	return s.who ();
      }

      bool take (const model_path::step &s, std::string &why)
      {
	const std::string x = conn_of (s);
	if (s.action == "Done")
	  {
	    return true;
	  }
	if (m_pc.count (x) == 0)
	  {
	    why = " step " + s.action + " is about no connection of the path (" + x + ")";
	    return false;
	  }
	if (s.action == "Admit")
	  {
	    CSS_FOLD_SEAT seat;
	    if (css_increment_num_conn_fold (type_of (x), m_known.count (x) != 0, &seat) == NO_ERROR)
	      {
		m_seat[x] = seat;
		m_pc[x] = "adm";
	      }
	    return true;
	  }
	if (s.action == "Login")
	  {
	    const bool reserve = m_seat[x] == CSS_FOLD_SEAT_DBA_RESERVE;
	    const bool dba = m_dbas.count (x) != 0;
	    std::string out = "kept";
	    if (reserve && !dba && m_ssl.count (x) != 0 && css_fold_seat_wait_begin ())
	      {
		if (!css_take_moved_fold_seat (&m_seat[x]))
		  {
		    m_pc[x] = "wait";
		    return true;
		  }
		css_fold_seat_wait_end ();
		m_pc[x] = "in";
		m_known.erase (x);
		return true;
	      }
	    if (css_settle_fold_seat (&m_seat[x], dba) == NO_ERROR)
	      {
		m_pc[x] = "in";
		out = reserve && m_seat[x] == CSS_FOLD_SEAT_RULE ? "moved" : "kept";
	      }
	    else
	      {
		m_pc[x] = "idle";
		m_seat[x] = CSS_FOLD_SEAT_RULE;	// the seat was given back; css_free_conn of a later end has none
		out = "cut";
		if (m_ssl.count (x) == 0)
		  {
		    m_known.insert (x);	// a cleartext connection goes back to its broker
		  }
	      }
	    if (out != "cut")
	      {
		m_known.erase (x);
	      }
	    // a reject path's step carries the recorded event's fields the model's state does not show
	    auto ev_dba = s.state.find ("ev_dba");
	    auto ev_out = s.state.find ("ev_out");
	    if ((ev_dba != s.state.end () && (ev_dba->second == "1") != dba)
		|| (ev_out != s.state.end () && ev_out->second != out))
	      {
		why = " the login of " + x + " is " + out + (dba ? " by a DBA" : " by a non-DBA") + ", the run's event is "
		      + (ev_out != s.state.end () ? ev_out->second : out) + " with dba="
		      + (ev_dba != s.state.end () ? ev_dba->second : "?");
		return false;
	      }
	    return true;
	  }
	if (s.action == "WaitEnd")
	  {
	    css_fold_seat_wait_end ();
	    if (css_settle_fold_seat (&m_seat[x], false) == NO_ERROR)
	      {
		m_pc[x] = "in";
	      }
	    else
	      {
		m_pc[x] = "idle";
		m_seat[x] = CSS_FOLD_SEAT_RULE;
	      }
	    return true;
	  }
	if (s.action == "LoginFail" || s.action == "End" || s.action == "Kill" || s.action == "Rel")
	  {
	    css_decrement_num_conn_fold (type_of (x), m_seat[x]);
	    m_pc[x] = "idle";
	    m_seat[x] = CSS_FOLD_SEAT_RULE;
	    if (s.action != "LoginFail")
	      {
		m_known.erase (x);
	      }
	    return true;
	  }
	why = " no code for action " + s.action;
	return false;
      }

      std::string seat_name (const std::string &x)
      {
	if (m_pc[x] == "idle")
	  {
	    return "none";
	  }
	if (m_seat[x] == CSS_FOLD_SEAT_DBA_RESERVE)
	  {
	    return "res";
	  }
	return m_admins.count (x) != 0 ? "admin" : "normal";
      }

      bool same (const model_path::step &s, std::string &why)
      {
	int n, a, rc, k;
	bridge_css_seats (&n, &a, &rc, &k);
	const std::map<std::string, int> code = { { "cnt.n", n }, { "cnt.a", a }, { "cnt.rc", rc }, { "cnt.k", k } };
	for (const auto &kv : code)
	  {
	    auto m = s.state.find (kv.first);
	    if (m == s.state.end ())
	      {
		why = " the path's state has no " + kv.first;
		return false;
	      }
	    if (m->second != std::to_string (kv.second))
	      {
		why = " after " + s.action + " " + conn_of (s) + ": code " + kv.first + "=" + std::to_string (kv.second)
		      + ", model " + m->second;
		return false;
	      }
	  }
	for (const auto &kv : m_pc)
	  {
	    const std::string &x = kv.first;
	    auto mpc = s.state.find ("pc." + x);
	    auto mseat = s.state.find ("seat." + x);
	    if (mpc == s.state.end () || mseat == s.state.end ())
	      {
		why = " the path's state has no pc or seat of " + x;
		return false;
	      }
	    if (mpc->second != kv.second || mseat->second != seat_name (x))
	      {
		why = " after " + s.action + " " + conn_of (s) + ": " + x + " is " + kv.second + "/" + seat_name (x)
		      + " in the code, " + mpc->second + "/" + mseat->second + " in the model";
		return false;
	      }
	  }
	return true;
      }

      const model_path::path &m_path;
      std::set<std::string> m_users, m_dbas, m_admins, m_ssl;
      std::set<std::string> m_known;	// connections whose login went back to their broker
      std::map<std::string, std::string> m_pc;	// idle, adm, in: what the code's results made of each connection
      std::map<std::string, CSS_FOLD_SEAT> m_seat;	// the conn flag the code keeps for each connection
  };
}

TEST (DbaReservePath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;

  dba_reserve_driver d (p);
  std::string why;
  const std::size_t followed = d.follow (why);

  if (p.is_mutant () || p.cfg.find (".reject-") != std::string::npos)
    {
      EXPECT_LT (followed, p.steps.size ()) << p.cfg << ": the code followed the mutant path to the end";
      // a mutant path is left with the counters still conserved; a reject path may hand the code a step it cannot
      // take (a login before its admission), after which the driver's own record of the connections is not the code's
      std::string cwhy;
      EXPECT_TRUE (!p.is_mutant () || d.conserved (cwhy)) << p.cfg << ": where the code left the path" << cwhy;
      if (followed < p.steps.size ())
	{
	  std::cout << p.cfg << ": the code left the mutant path at step " << p.steps[followed].n << " ("
		    << p.steps[followed].action << "):" << why << std::endl;
	}
    }
  else
    {
      EXPECT_EQ (followed, p.steps.size ()) << p.cfg << ": diverged at step "
					    << (followed < p.steps.size () ? p.steps[followed].n : 0) << ":" << why;
      std::string cwhy;
      EXPECT_TRUE (d.conserved (cwhy)) << p.cfg << cwhy;
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc != 2)
    {
      std::cerr << "usage: test_dba_reserve_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
