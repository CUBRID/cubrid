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
 * test_monitor_totals_paths.cpp - broker monitor cumulative totals driven along MonitorTotals paths
 */

#include "model_path.hpp"

#include "adoption.hpp"
#include "broker_shm.h"
#include "broker_direct.h"
#include "broker_filename.h"
#include "client_session_context.hpp"
#include "environment_variable.h"

#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace cubconn
{
  namespace adoption
  {
    extern void bridge_adoption_ut_bind_empty (bool enable);
    extern void bridge_driver_session_publish_retire_stats (std::uint32_t token, std::int64_t num_queries);
  }
}

extern void bridge_brd_accumulate_session_totals (T_SHM_APPL_SERVER *shm,
    const cubconn::adoption::session_end_totals &totals);
extern void bridge_monitor_set_direct_items (T_SHM_APPL_SERVER *shm_appl, int shm_id, UINT64 *out_qx);

namespace
{
  namespace adopt = cubconn::adoption;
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
	if (at_idx (from, "spc", s) != at_idx (to, "spc", s) || at_idx (from, "work", s) != at_idx (to, "work", s))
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

  class control_stub
  {
    public:
      control_stub (int shm_id, std::function<void ()> on_barrier,
		    std::function<std::vector<adopt::broker_status_row> ()> get_live)
	: m_on_barrier (std::move (on_barrier))
	, m_get_live (std::move (get_live))
      {
	char dir[PATH_MAX];
	char tail[32];
	get_cubrid_file (FID_SOCK_DIR, dir, sizeof (dir));
	mkdir (dir, 0755);
	snprintf (tail, sizeof (tail), "br_session_%x", shm_id);
	std::string full_path = std::string (dir) + tail;
	struct sockaddr_un addr = {};
	addr.sun_family = AF_UNIX;
	if (full_path.size () >= sizeof (addr.sun_path))
	  {
	    ADD_FAILURE () << "control_stub socket path too long: " << full_path;
	    return;
	  }
	std::memcpy (m_path, full_path.c_str (), full_path.size () + 1);
	unlink (m_path);
	m_fd = socket (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	std::memcpy (addr.sun_path, m_path, full_path.size () + 1);
	if (m_fd < 0 || bind (m_fd, (struct sockaddr *) &addr, sizeof (addr)) != 0 || listen (m_fd, 4) != 0)
	  {
	    ADD_FAILURE () << "control_stub bind/listen failed: " << m_path;
	    return;
	  }
	m_thread = std::thread ([this] { serve (); });
      }

      ~control_stub ()
      {
	m_stop.store (true);
	if (m_fd >= 0)
	  {
	    shutdown (m_fd, SHUT_RDWR);
	    close (m_fd);
	  }
	if (m_thread.joinable ())
	  {
	    m_thread.join ();
	  }
	unlink (m_path);
      }

    private:
      void
      serve ()
      {
	int cfd = accept (m_fd, NULL, NULL);
	if (cfd < 0 || m_stop.load ())
	  {
	    if (cfd >= 0)
	      {
		close (cfd);
	      }
	    return;
	  }
	unsigned int op = 0;
	(void) recv (cfd, &op, sizeof (op), MSG_WAITALL);
	m_on_barrier ();
	std::vector<adopt::broker_status_row> rows = m_get_live ();
	int count = (int) rows.size ();
	(void) send (cfd, &count, sizeof (count), MSG_NOSIGNAL);
	if (count > 0)
	  {
	    (void) send (cfd, rows.data (), rows.size () * sizeof (rows[0]), MSG_NOSIGNAL);
	  }
	close (cfd);
      }

      std::function<void ()> m_on_barrier;
      std::function<std::vector<adopt::broker_status_row> ()> m_get_live;
      char m_path[PATH_MAX] = {};
      int m_fd = -1;
      std::atomic<bool> m_stop { false };
      std::thread m_thread;
  };

  bool
  run_path (const model_path::path &p, std::string &why)
  {
    const int ns = std::atoi (p.constant ("NS").c_str ());
    const std::string mutant = p.constant ("Mutant");
    const bool non_atomic = (mutant == "\"non_atomic_add\"");
    const int shm_id = 0x4d540000 + (getpid () & 0x7fff);

    auto &sched = model_path::scheduler::instance ();
    sched.install (non_atomic ? std::vector<std::string> { "brd.totals.mid_add" }
		   : std::vector<std::string> { "__none__" });

    std::unique_ptr<T_SHM_APPL_SERVER> shm (new T_SHM_APPL_SERVER ());
    std::memset (shm.get (), 0, sizeof (*shm));

    std::mutex mu;
    std::vector<int> work (ns + 1, 0);
    std::vector<bool> live (ns + 1, true);
    std::vector<std::int64_t> pub_qx (ns + 1, 0);
    std::vector<std::int64_t> queued_qx (ns + 1, 0);
    std::vector<bool> is_queued (ns + 1, false);
    std::vector<bool> must_drain (ns + 1, false);
    std::vector<std::unique_ptr<model_path::actor>> actors (ns + 1);
    std::vector<client_session_context *> cscs (ns + 1, nullptr);
    std::vector<std::string> names (ns + 1);

    for (int s = 1; s <= ns; s++)
      {
	names[s] = "s" + std::to_string (s);
	actors[s].reset (new model_path::actor (names[s]));
	run_sync (*actors[s], [&]
	{
	  cscs[s] = new client_session_context ();
	  csc_activate (cscs[s]);
	  adopt::bridge_adoption_ut_bind_empty (true);
	});
      }

    bool monitor_started = false;
    bool has_snap_live = false;
    std::vector<adopt::broker_status_row> snap_live_rows;
    UINT64 monitor_qx = 0;

    auto cleanup = [&]
    {
      sched.uninstall ();
      for (int s = 1; s <= ns; s++)
	{
	  if (actors[s])
	    {
	      run_sync (*actors[s], [&]
	      {
		adopt::bridge_adoption_ut_bind_empty (false);
		if (cscs[s] != nullptr)
		  {
		    csc_deactivate ();
		    csc_retire_and_delete (cscs[s]);
		    cscs[s] = nullptr;
		  }
	      });
	    }
	}
      actors.clear ();
    };

    auto apply_queued = [&] (int s)
    {
      adopt::session_end_totals totals = {};
      totals.num_queries = queued_qx[s];
      is_queued[s] = false;
      bridge_brd_accumulate_session_totals (shm.get (), totals);
    };

    auto drain_must = [&]
    {
      std::lock_guard<std::mutex> guard (mu);
      for (int s = 1; s <= ns; s++)
	{
	  if (must_drain[s] && is_queued[s])
	    {
	      apply_queued (s);
	    }
	}
    };

    auto get_live_rows = [&] () -> std::vector<adopt::broker_status_row>
    {
      std::lock_guard<std::mutex> guard (mu);
      std::vector<adopt::broker_status_row> rows;
      for (int s = 1; s <= ns; s++)
	{
	  if (live[s])
	    {
	      adopt::broker_status_row r = {};
	      r.row.num_queries = work[s];
	      rows.push_back (r);
	    }
	}
      return rows;
    };

    for (std::size_t i = 1; i < p.steps.size (); i++)
      {
	const auto &from = p.steps[i - 1].state;
	const auto &to = p.steps[i].state;
	const std::string &a = p.steps[i].action;

	if (a == "DoWork")
	  {
	    const int s = find_session (from, to, ns);
	    std::lock_guard<std::mutex> guard (mu);
	    work[s] = std::atoi (at_idx (to, "work", s).c_str ());
	  }
	else if (a == "Publish")
	  {
	    const int s = find_session (from, to, ns);
	    adopt::session_stat_row row = {};
	    bool published = false;
	    run_sync (*actors[s], [&]
	    {
	      adopt::bridge_driver_session_publish_retire_stats ((std::uint32_t) s, work[s]);
	      published = adopt::bridge_adoption_current_row (&row);
	    });
	    pub_qx[s] = published ? row.num_queries : 0;
	    const std::int64_t exp_pub = std::atoi (at_idx (to, "pubVal", s).c_str ());
	    if (pub_qx[s] != exp_pub)
	      {
		cleanup ();
		why = "step " + std::to_string (i + 1) + ": pub_qx=" + std::to_string (pub_qx[s])
		      + " expected=" + std::to_string (exp_pub);
		return false;
	      }
	  }
	else if (a == "Finish")
	  {
	    const int s = find_session (from, to, ns);
	    std::lock_guard<std::mutex> guard (mu);
	    live[s] = false;
	    queued_qx[s] = pub_qx[s];
	    is_queued[s] = true;
	    must_drain[s] = !monitor_started;
	  }
	else if (a == "ApplyAtomic")
	  {
	    const int s = find_session (from, to, ns);
	    run_sync (*actors[s], [&]
	    {
	      std::lock_guard<std::mutex> guard (mu);
	      apply_queued (s);
	    });
	    const std::int64_t exp_shm = std::atoi (to.at ("shmTotal").c_str ());
	    if (shm->brd_num_qx != exp_shm)
	      {
		cleanup ();
		why = "step " + std::to_string (i + 1) + ": shm=" + std::to_string (shm->brd_num_qx)
		      + " expected=" + std::to_string (exp_shm);
		return false;
	      }
	  }
	else if (a == "ApplyRead")
	  {
	    const int s = find_session (from, to, ns);
	    const std::string site = actors[s]->post ([&]
	    {
	      adopt::session_end_totals totals = {};
	      {
		std::lock_guard<std::mutex> guard (mu);
		totals.num_queries = queued_qx[s];
		is_queued[s] = false;
	      }
	      bridge_brd_accumulate_session_totals (shm.get (), totals);
	    }, std::chrono::seconds (2));
	    if (site != "brd.totals.mid_add")
	      {
		cleanup ();
		why = "step " + std::to_string (i + 1) + ": ApplyRead did not pause at mid_add (site=" + site + ")";
		return false;
	      }
	  }
	else if (a == "ApplyWrite")
	  {
	    const int s = find_session (from, to, ns);
	    const std::string site = sched.advance (names[s], std::chrono::seconds (2));
	    if (site != IDLE)
	      {
		cleanup ();
		why = "step " + std::to_string (i + 1) + ": unexpected site " + site;
		return false;
	      }
	    const std::int64_t exp_shm = std::atoi (to.at ("shmTotal").c_str ());
	    if (shm->brd_num_qx != exp_shm)
	      {
		cleanup ();
		why = "step " + std::to_string (i + 1) + ": shm=" + std::to_string (shm->brd_num_qx)
		      + " expected=" + std::to_string (exp_shm);
		return false;
	      }
	  }
	else if (a == "MStart")
	  {
	    monitor_started = true;
	  }
	else if (a == "MBarrier")
	  {
	    drain_must ();
	    snap_live_rows = get_live_rows ();
	    has_snap_live = true;
	  }
	else if (a == "MRead")
	  {
	    control_stub stub (shm_id, drain_must, [&] { return has_snap_live ? snap_live_rows : get_live_rows (); });
	    bridge_monitor_set_direct_items (shm.get (), shm_id, &monitor_qx);
	    const std::uint64_t exp_total = (std::uint64_t) (std::atoi (to.at ("mLive").c_str ())
					    + std::atoi (to.at ("mShm").c_str ()));
	    if (monitor_qx != exp_total)
	      {
		cleanup ();
		why = "step " + std::to_string (i + 1) + ": monitor_qx=" + std::to_string (monitor_qx)
		      + " expected=" + std::to_string (exp_total);
		return false;
	      }
	  }
	else
	  {
	    cleanup ();
	    why = "step " + std::to_string (i + 1) + ": unknown action " + a;
	    return false;
	  }
      }

    cleanup ();
    return true;
  }

  TEST (MonitorTotalsPaths, FollowsPath)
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
  if (argc != 2)
    {
      fprintf (stderr, "usage: %s <path file>\n", argv[0]);
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
