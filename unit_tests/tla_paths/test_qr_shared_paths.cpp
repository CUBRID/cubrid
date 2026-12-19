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
 * test_qr_shared_paths.cpp - process-global qr_shared_head driven along QrShared paths
 */

#include "model_path.hpp"

#include "gtest/gtest.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

extern int bridge_qr_shared_acquire (int shm_key, int shm_id, long shm_ctime, int cap, int admin_seq,
				     int rule_disabled);
extern void bridge_qr_shared_release (void);
extern void bridge_qr_shared_set_admin (int admin_seq, int rule_disabled);
extern int bridge_qr_shared_record_strike (int rule_idx);
extern void bridge_qr_shared_set_disabled (int rule_idx);
extern int bridge_qr_shared_is_disabled (int rule_idx);
extern int bridge_qr_shared_held_state (int *out_gen, int *out_refcnt, int *out_stale, int *out_dis, int *out_streak,
					int *out_seq, int *out_freed);
extern void bridge_qr_shared_list_counts (int shm_key, int *out_live, int *out_non_stale, int *out_leaked_stale,
    int *out_newest_stale, int *out_max_gen);
extern void bridge_qr_shared_reset (void);

namespace
{
  constexpr int TEST_SHM_KEY = 0x51525348;
  constexpr const char *IDLE = model_path::scheduler::IDLE;

  std::string g_path_file;

  std::string
  at_idx (const std::map<std::string, std::string> &st, const std::string &var, int idx)
  {
    auto it = st.find (var);
    if (it == st.end ())
      {
	return "";
      }
    std::vector<std::string> parts = model_path::split (it->second, ':');
    if (idx < 1 || (std::size_t) idx > parts.size ())
      {
	return "";
      }
    return parts[idx - 1];
  }

  int
  find_session (const std::map<std::string, std::string> &from, const std::map<std::string, std::string> &to, int ns)
  {
    for (int s = 1; s <= ns; s++)
      {
	if (at_idx (from, "spc", s) != at_idx (to, "spc", s)
	    || at_idx (from, "struck", s) != at_idx (to, "struck", s)
	    || at_idx (from, "seenDisabled", s) != at_idx (to, "seenDisabled", s)
	    || at_idx (from, "seenReenabled", s) != at_idx (to, "seenReenabled", s))
	  {
	    return s;
	  }
      }
    return 1;
  }

  void
  run_sync (model_path::actor &act, std::function<void ()> fn)
  {
    const std::string site = act.post (std::move (fn));
    EXPECT_EQ (site, IDLE);
  }

  bool
  run_path (const model_path::path &p, std::string &why)
  {
    const int ns = std::atoi (p.constant ("NS").c_str ());
    const int ne = std::atoi (p.constant ("NE").c_str ());
    const std::string mutant = p.constant ("Mutant");
    const bool no_lock = (mutant == "\"no_lock\"");

    auto &sched = model_path::scheduler::instance ();
    sched.install (no_lock ? std::vector<std::string> { "qr.shared.rec_mid" } : std::vector<std::string> { "__none__" });

    bridge_qr_shared_reset ();
    int cur_gen = 1;
    int admin_seq = 0;
    std::vector<int> obs_gen (ns + 1, 0);
    std::vector<bool> held (ns + 1, false);
    std::vector<bool> in_rwrite (ns + 1, false);
    std::vector<std::unique_ptr<model_path::actor>> actors (ns + 1);
    std::vector<std::string> names (ns + 1);

    for (int s = 1; s <= ns; s++)
      {
	names[s] = "s" + std::to_string (s);
	actors[s].reset (new model_path::actor (names[s]));
      }

    auto cleanup = [&]
    {
      sched.uninstall ();
      actors.clear ();
      bridge_qr_shared_reset ();
    };

    auto check_state = [&] (std::size_t step_idx, const std::map<std::string, std::string> &to) -> bool
    {
      int exp_live = 0, exp_non_stale = 0, exp_leaked = 0;
      for (int e = 1; e <= ne; e++)
	{
	  if (at_idx (to, "est", e) == "live")
	    {
	      exp_live++;
	      if (at_idx (to, "stale", e) == "FALSE")
		{
		  exp_non_stale++;
		}
	      else if (std::atoi (at_idx (to, "refcnt", e).c_str ()) == 0)
		{
		  exp_leaked++;
		}
	    }
	}
      const int exp_evicted = (to.at ("evictedNewer") == "TRUE") ? 1 : 0;

      int live = 0, non_stale = 0, leaked_stale = 0, newest_stale = 0, max_gen = -1;
      bridge_qr_shared_list_counts (TEST_SHM_KEY, &live, &non_stale, &leaked_stale, &newest_stale, &max_gen);

      if (live != exp_live || non_stale != exp_non_stale || leaked_stale != exp_leaked
	  || newest_stale != exp_evicted)
	{
	  why = "step " + std::to_string (step_idx + 1) + ": list live=" + std::to_string (live) + "/"
		+ std::to_string (exp_live) + " non_stale=" + std::to_string (non_stale) + "/"
		+ std::to_string (exp_non_stale) + " leaked=" + std::to_string (leaked_stale) + "/"
		+ std::to_string (exp_leaked) + " newest_stale=" + std::to_string (newest_stale) + "/"
		+ std::to_string (exp_evicted);
	  return false;
	}

      for (int s = 1; s <= ns; s++)
	{
	  if (!held[s] || in_rwrite[s])
	    {
	      continue;
	    }
	  int g = 0, ref = 0, stale = 0, dis = 0, streak = 0, seq = 0, freed = 0;
	  int rc = 0;
	  run_sync (*actors[s], [&] { rc = bridge_qr_shared_held_state (&g, &ref, &stale, &dis, &streak, &seq, &freed); });
	  const int slot = std::atoi (at_idx (to, "held", s).c_str ());
	  const int exp_freed = (slot >= 1 && slot <= ne && at_idx (to, "est", slot) == "freed") ? 1 : 0;
	  if (rc != 1 || freed != exp_freed)
	    {
	      why = "step " + std::to_string (step_idx + 1) + ": session " + names[s] + " freed="
		    + std::to_string (freed) + "/" + std::to_string (exp_freed);
	      return false;
	    }
	  if (freed)
	    {
	      continue;
	    }
	  const int exp_ref = std::atoi (at_idx (to, "refcnt", slot).c_str ());
	  const int exp_stale = (at_idx (to, "stale", slot) == "TRUE") ? 1 : 0;
	  const int exp_streak = std::atoi (at_idx (to, "streak", slot).c_str ());
	  const int exp_dis = (at_idx (to, "dis", slot) == "TRUE") ? 1 : 0;
	  if (ref != exp_ref || stale != exp_stale || streak != exp_streak || dis != exp_dis)
	    {
	      why = "step " + std::to_string (step_idx + 1) + ": session " + names[s] + " ref="
		    + std::to_string (ref) + "/" + std::to_string (exp_ref) + " stale=" + std::to_string (stale)
		    + "/" + std::to_string (exp_stale) + " streak=" + std::to_string (streak) + "/"
		    + std::to_string (exp_streak) + " dis=" + std::to_string (dis) + "/" + std::to_string (exp_dis);
	      return false;
	    }
	}
      return true;
    };

    for (std::size_t i = 1; i < p.steps.size (); i++)
      {
	const auto &from = p.steps[i - 1].state;
	const auto &to = p.steps[i].state;
	const std::string &a = p.steps[i].action;

	if (a == "BrokerRestart")
	  {
	    cur_gen = std::atoi (to.at ("gen").c_str ());
	  }
	else if (a == "AdminReenable")
	  {
	    admin_seq = std::atoi (to.at ("adminSeq").c_str ());
	    bridge_qr_shared_set_admin (admin_seq, 0);
	  }
	else if (a == "Observe")
	  {
	    const int s = find_session (from, to, ns);
	    obs_gen[s] = cur_gen;
	  }
	else if (a == "Acquire")
	  {
	    const int s = find_session (from, to, ns);
	    int rc = -1;
	    run_sync (*actors[s],
		      [&] { rc = bridge_qr_shared_acquire (TEST_SHM_KEY, obs_gen[s], obs_gen[s], 1, admin_seq, 0); });
	    if (rc != 0)
	      {
		why = "step " + std::to_string (i + 1) + ": acquire failed";
		cleanup ();
		return false;
	      }
	    held[s] = true;
	  }
	else if (a == "AcquireOOM")
	  {
	    /* OOM mark */
	  }
	else if (a == "RecordStrikeAtomic")
	  {
	    const int s = find_session (from, to, ns);
	    run_sync (*actors[s], [&]
	    {
	      int demote = bridge_qr_shared_record_strike (0);
	      if (demote)
		{
		  bridge_qr_shared_set_disabled (0);
		}
	    });
	  }
	else if (a == "RecordStrikeRead")
	  {
	    const int s = find_session (from, to, ns);
	    in_rwrite[s] = true;
	    const std::string site = actors[s]->post ([&]
	    {
	      int demote = bridge_qr_shared_record_strike (0);
	      if (demote)
		{
		  bridge_qr_shared_set_disabled (0);
		}
	    }, std::chrono::seconds (2));
	    if (site != "qr.shared.rec_mid")
	      {
		why = "step " + std::to_string (i + 1) + ": RecordStrikeRead did not pause at rec_mid (site=" + site
		      + ")";
		cleanup ();
		return false;
	      }
	  }
	else if (a == "RecordStrikeWrite")
	  {
	    const int s = find_session (from, to, ns);
	    const std::string site = sched.advance (names[s], std::chrono::seconds (2));
	    in_rwrite[s] = false;
	    if (site != IDLE)
	      {
		why = "step " + std::to_string (i + 1) + ": unexpected site " + site;
		cleanup ();
		return false;
	      }
	  }
	else if (a == "SetDisabled")
	  {
	    const int s = find_session (from, to, ns);
	    run_sync (*actors[s], [&] { bridge_qr_shared_set_disabled (0); });
	  }
	else if (a == "IsDisabled")
	  {
	    const int s = find_session (from, to, ns);
	    int disabled = 0;
	    run_sync (*actors[s], [&] { disabled = bridge_qr_shared_is_disabled (0); });
	    const bool exp_dis = (at_idx (to, "seenDisabled", s) == "TRUE")
				 && (at_idx (from, "seenDisabled", s) != "TRUE");
	    if (exp_dis && !disabled)
	      {
		why = "step " + std::to_string (i + 1) + ": IsDisabled returned 0 when expected 1";
		cleanup ();
		return false;
	      }
	  }
	else if (a == "Release")
	  {
	    const int s = find_session (from, to, ns);
	    run_sync (*actors[s], [&] { bridge_qr_shared_release (); });
	    held[s] = false;
	  }
	else
	  {
	    why = "step " + std::to_string (i + 1) + ": unknown action " + a;
	    cleanup ();
	    return false;
	  }

	if (!check_state (i, to))
	  {
	    cleanup ();
	    return false;
	  }
      }

    cleanup ();
    return true;
  }

  int
  record_trace (const char *out_path)
  {
    struct ev
    {
      const char *a;
      int s, gen, seq, ref, stale, streak, dis, freed;
    };
    std::vector<ev> events;
    bridge_qr_shared_reset ();
    {
      model_path::actor s1 ("s1");
      model_path::actor s2 ("s2");
      int g = 0, ref = 0, stale = 0, dis = 0, streak = 0, seq = 0, freed = 0;

      events.push_back ({ "Observe", 1, 1, 0, 0, 0, 0, 0, 0 });
      int rc = -1;
      run_sync (s1, [&]
      {
	rc = bridge_qr_shared_acquire (TEST_SHM_KEY, 1, 1, 1, 0, 0);
	bridge_qr_shared_held_state (&g, &ref, &stale, &dis, &streak, &seq, &freed);
      });
      if (rc != 0)
	{
	  bridge_qr_shared_reset ();
	  return 1;
	}
      events.push_back ({ "Acquire", 1, 1, 0, ref, stale, 0, 0, 0 });

      events.push_back ({ "Observe", 2, 1, 0, 0, 0, 0, 0, 0 });
      rc = -1;
      run_sync (s2, [&]
      {
	rc = bridge_qr_shared_acquire (TEST_SHM_KEY, 1, 1, 1, 0, 0);
	bridge_qr_shared_held_state (&g, &ref, &stale, &dis, &streak, &seq, &freed);
      });
      if (rc != 0)
	{
	  bridge_qr_shared_reset ();
	  return 1;
	}
      events.push_back ({ "Acquire", 2, 1, 0, ref, stale, 0, 0, 0 });

      run_sync (s1, [&]
      {
	if (bridge_qr_shared_record_strike (0))
	  {
	    bridge_qr_shared_set_disabled (0);
	  }
	bridge_qr_shared_held_state (&g, &ref, &stale, &dis, &streak, &seq, &freed);
      });
      events.push_back ({ "RecordStrikeAtomic", 1, 0, 0, 0, 0, streak, dis, 0 });

      run_sync (s2, [&]
      {
	if (bridge_qr_shared_record_strike (0))
	  {
	    bridge_qr_shared_set_disabled (0);
	  }
	bridge_qr_shared_held_state (&g, &ref, &stale, &dis, &streak, &seq, &freed);
      });
      events.push_back ({ "RecordStrikeAtomic", 2, 0, 0, 0, 0, streak, dis, 0 });

      int seen_dis = 0;
      run_sync (s1, [&] { seen_dis = bridge_qr_shared_is_disabled (0); });
      events.push_back ({ "IsDisabled", 1, 0, 0, 0, 0, 0, seen_dis, 0 });

      run_sync (s1, [&] { bridge_qr_shared_release (); });
      run_sync (s2, [&] { bridge_qr_shared_held_state (&g, &ref, &stale, &dis, &streak, &seq, &freed); });
      events.push_back ({ "Release", 1, 0, 0, ref, 0, 0, 0, freed });

      int pre_ref = ref;
      int live_before = 0, non_stale = 0, leaked = 0, newest_stale = 0, max_gen = -1;
      bridge_qr_shared_list_counts (TEST_SHM_KEY, &live_before, &non_stale, &leaked, &newest_stale, &max_gen);
      run_sync (s2, [&] { bridge_qr_shared_release (); });
      int live_after = 0;
      bridge_qr_shared_list_counts (TEST_SHM_KEY, &live_after, &non_stale, &leaked, &newest_stale, &max_gen);
      events.push_back ({ "Release", 2, 0, 0, pre_ref - 1, 0, 0, 0, live_after < live_before ? 1 : 0 });
    }
    bridge_qr_shared_reset ();

    FILE *fp = fopen (out_path, "w");
    if (fp == NULL)
      {
	fprintf (stderr, "failed to open %s\n", out_path);
	return 1;
      }
    auto emit_seq = [&] (const char *name, bool drop_release_1)
    {
      fprintf (fp, "%s == <<\n", name);
      std::vector<ev> filtered;
      for (const auto &e : events)
	{
	  if (drop_release_1 && strcmp (e.a, "Release") == 0 && e.s == 1)
	    {
	      continue;
	    }
	  filtered.push_back (e);
	}
      for (std::size_t idx = 0; idx < filtered.size (); idx++)
	{
	  const auto &e = filtered[idx];
	  fprintf (fp,
		   "  [a |-> \"%s\", s |-> %d, gen |-> %d, seq |-> %d, ref |-> %d, stale |-> %d, streak |-> %d, dis |-> %d, freed |-> %d]%s\n",
		   e.a, e.s, e.gen, e.seq, e.ref, e.stale, e.streak, e.dis, e.freed,
		   idx + 1 < filtered.size () ? "," : "");
	}
      fprintf (fp, ">>\n\n");
    };
    fprintf (fp, "---- MODULE QrSharedTraceData ----\n");
    fprintf (fp, "\\* Recorded from query_replace.c via test_qr_shared_paths --record\n\n");
    emit_seq ("SharedStrike", false);
    emit_seq ("SharedStrikeBadRef", true);
    fprintf (fp, "====\n");
    fclose (fp);
    return 0;
  }

  TEST (QrSharedPaths, FollowsPath)
  {
    const model_path::path p = model_path::load (g_path_file);
    std::string why;
    const bool followed = run_path (p, why);
    if (p.is_mutant ())
      {
	EXPECT_FALSE (followed) << p.cfg << ": code followed mutant path to the end";
      }
    else
      {
	EXPECT_TRUE (followed) << p.cfg << ": " << why;
      }
  }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc == 3 && strcmp (argv[1], "--record") == 0)
    {
      return record_trace (argv[2]);
    }
  if (argc != 2)
    {
      fprintf (stderr, "usage: %s <path file>\n", argv[0]);
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
