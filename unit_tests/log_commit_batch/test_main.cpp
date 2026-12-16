/*
 *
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
 * test_main.cpp - unit tests of the commit batching window rules (log_commit_batch_policy.hpp)
 */

#include "log_commit_batch_policy.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace cbp = cublog::commit_batch_policy;

static int failures = 0;

#define CHECK(cond) \
  do { if (!(cond)) { std::printf ("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static const std::int64_t MAX_WAIT_NS = 1000000;

static cbp::estimates
estimates_of (double rho, double t90_us, double f_us, double capped = 0, double returners = cbp::RETURNERS_INIT)
{
  return cbp::estimates { rho, t90_us * 1000, f_us * 1000, capped, returners };
}

/* the guard_skips at which the rho and capped guards open a probe window */
static const std::uint64_t PROBE = cbp::PROBE_PERIOD - 1;

static cbp::skip_reason
skip_of (std::uint64_t released, std::uint64_t returned, const cbp::estimates &est, std::uint64_t guard_skips,
	 bool urgent_pending = false, bool flushed = false, std::int64_t since_broadcast_ns = 0,
	 std::int64_t *cap = NULL, std::int64_t max_wait_ns = MAX_WAIT_NS)
{
  std::int64_t unused;

  return cbp::skip_reason_of (released, returned, 0, est, guard_skips, urgent_pending, flushed, since_broadcast_ns,
			      max_wait_ns, cap != NULL ? cap : &unused);
}

static cbp::skip_reason
queued_of (std::uint64_t released, std::uint64_t returned, std::uint64_t pending, const cbp::estimates &est,
	   std::uint64_t guard_skips = 1, std::int64_t since_broadcast_ns = 0)
{
  std::int64_t unused;

  return cbp::skip_reason_of (released, returned, pending, est, guard_skips, false, false, since_broadcast_ns,
			      MAX_WAIT_NS, &unused);
}

/* one cycle of the daemon with R = 20 and nothing back at the decision: a window that opens closes for reason c
 * with this many back */
static bool
run_cycle (cbp::estimates &est, std::uint64_t &guard_skips, std::uint64_t returned,
	   cbp::close_reason c = cbp::close_reason::GAP)
{
  const std::uint64_t released = 20;
  cbp::skip_reason s = skip_of (released, 0, est, guard_skips);

  guard_skips = cbp::guard_skips_after (s, guard_skips);
  if (s != cbp::skip_reason::NONE)
    {
      est = cbp::learn_at_skip (est, s, released, 0);
      return false;
    }
  est = cbp::learn_at_close (est, c, released, returned);
  return true;
}

static void
test_skip_reason ()
{
  std::int64_t cap;
  cbp::estimates sata = estimates_of (1.0, 200, 3000);

  CHECK (skip_of (16, 0, sata, 1, true) == cbp::skip_reason::URGENT);
  CHECK (skip_of (1, 0, sata, 1, true) == cbp::skip_reason::URGENT);
  CHECK (skip_of (0, 0, sata, 1) == cbp::skip_reason::SMALL);
  /* one returning waiter is worth a window: two clients that ride alternate flushes join in it */
  CHECK (skip_of (1, 0, sata, 1) == cbp::skip_reason::NONE);
  CHECK (skip_of (1, 1, sata, 1) == cbp::skip_reason::READY);
  CHECK (skip_of (16, 3, sata, 1, false, false, 0, &cap) == cbp::skip_reason::NONE && cap == 320000);

  /* READY, every released waiter back: before the T90 guard and the cap */
  CHECK (skip_of (16, 16, sata, 1) == cbp::skip_reason::READY);
  CHECK (skip_of (16, 17, sata, 1) == cbp::skip_reason::READY);
  CHECK (skip_of (16, 16, estimates_of (1.0, 200, 300), 1, false, false, 10 * MAX_WAIT_NS)
	 == cbp::skip_reason::READY);

  /* returns slower than half a flush: a fast device, or remote clients */
  CHECK (skip_of (16, 0, estimates_of (1.0, 200, 300), 1) == cbp::skip_reason::SLOW_RETURN);

  /* released waiters rarely come back: one probe window in PROBE_PERIOD cycles, at most a quarter of a flush */
  const std::int64_t max_wait = 10 * MAX_WAIT_NS;
  cbp::estimates low = estimates_of (0.1, 2000, 6000);

  CHECK (skip_of (16, 0, low, 1, false, false, 0, &cap, max_wait) == cbp::skip_reason::LOW_RETURN);
  CHECK (skip_of (16, 0, low, PROBE - 1, false, false, 0, &cap, max_wait) == cbp::skip_reason::LOW_RETURN);
  CHECK (skip_of (16, 0, low, PROBE, false, false, 0, &cap, max_wait) == cbp::skip_reason::NONE
	 && cap == 1500000);
  CHECK (skip_of (16, 0, estimates_of (1.0, 2000, 6000), PROBE, false, false, 0, &cap, max_wait)
	 == cbp::skip_reason::NONE && cap == 3000000);
  /* the T90 guard comes before the probe */
  CHECK (skip_of (16, 0, estimates_of (0.1, 200, 300), PROBE) == cbp::skip_reason::SLOW_RETURN);

  /* LATE: the cap passed since the broadcast, the probe cap for a probe */
  CHECK (skip_of (16, 3, sata, 1, false, false, 319999) == cbp::skip_reason::NONE);
  CHECK (skip_of (16, 3, sata, 1, false, false, 320000) == cbp::skip_reason::LATE);
  CHECK (skip_of (16, 0, low, PROBE, false, false, 1499999, &cap, max_wait) == cbp::skip_reason::NONE);
  CHECK (skip_of (16, 0, low, PROBE, false, false, 1500000, &cap, max_wait) == cbp::skip_reason::LATE);

  /* READY, nothing appended waits for a flush: after LATE */
  CHECK (skip_of (16, 3, sata, 1, false, true, 0) == cbp::skip_reason::READY);
  CHECK (skip_of (16, 3, sata, 1, false, true, 320000) == cbp::skip_reason::LATE);
  CHECK (skip_of (16, 3, sata, 1, true, true, 0) == cbp::skip_reason::URGENT);
}

static void
test_close_reason ()
{
  const std::int64_t deadline = 1000;
  const std::int64_t gap_close = 2000;

  CHECK (!cbp::close_reason_of (16, 3, false, false, 0, deadline, gap_close).has_value ());
  CHECK (!cbp::close_reason_of (16, 3, false, false, 999, deadline, INT64_MAX).has_value ());

  /* each reason alone */
  CHECK (cbp::close_reason_of (16, 16, false, false, 0, deadline, gap_close) == cbp::close_reason::RETURNED);
  CHECK (cbp::close_reason_of (16, 17, false, false, 0, deadline, gap_close) == cbp::close_reason::RETURNED);
  CHECK (cbp::close_reason_of (16, 3, true, false, 0, deadline, gap_close) == cbp::close_reason::URGENT);
  CHECK (cbp::close_reason_of (16, 3, false, true, 0, deadline, gap_close) == cbp::close_reason::FLUSHED);
  CHECK (cbp::close_reason_of (16, 3, false, false, deadline, deadline, gap_close) == cbp::close_reason::CAP);
  CHECK (!cbp::close_reason_of (16, 3, false, false, 999, 3000, 1000).has_value ());
  CHECK (cbp::close_reason_of (16, 3, false, false, 1000, 3000, 1000) == cbp::close_reason::GAP);

  /* the priority RETURNED, URGENT, FLUSHED, CAP, GAP when two hold */
  CHECK (cbp::close_reason_of (16, 16, true, false, 0, deadline, gap_close) == cbp::close_reason::RETURNED);
  CHECK (cbp::close_reason_of (16, 3, true, true, 0, deadline, gap_close) == cbp::close_reason::URGENT);
  CHECK (cbp::close_reason_of (16, 3, false, true, deadline, deadline, gap_close) == cbp::close_reason::FLUSHED);
  CHECK (cbp::close_reason_of (16, 3, false, false, deadline, deadline, deadline) == cbp::close_reason::CAP);
  /* and when all hold */
  CHECK (cbp::close_reason_of (16, 16, true, true, deadline, deadline, deadline) == cbp::close_reason::RETURNED);
}

static void
test_cap ()
{
  /* estimates: 1.5 x 200 us + 20 us */
  CHECK (cbp::cap_ns (estimates_of (1, 200, 3000), MAX_WAIT_NS, false) == 320000);
  /* bounded by half a flush */
  CHECK (cbp::cap_ns (estimates_of (1, 200, 300), MAX_WAIT_NS, false) == 150000);
  /* bounded by the safety limit */
  CHECK (cbp::cap_ns (estimates_of (1, 5000, 30000), MAX_WAIT_NS, false) == MAX_WAIT_NS);
  CHECK (cbp::cap_ns (estimates_of (1, 200, 3000), 100000, false) == 100000);
  /* lower bound 50 us, while half a flush is longer */
  CHECK (cbp::cap_ns (estimates_of (1, 10, 3000), MAX_WAIT_NS, false) == cbp::CAP_MIN_NS);
  /* half a flush shorter than the lower bound still caps */
  CHECK (cbp::cap_ns (estimates_of (1, 10, 60), MAX_WAIT_NS, false) == 30000);
  /* a probe window is at most a quarter of a flush */
  CHECK (cbp::cap_ns (estimates_of (1, 2000, 3000), MAX_WAIT_NS, true) == 750000);
  CHECK (cbp::cap_ns (estimates_of (1, 200, 3000), MAX_WAIT_NS, true) == 320000);
}

static void
test_gap ()
{
  cbp::estimates est = estimates_of (1, 200, 3000);

  CHECK (cbp::gap_ns (est, 0, 16) == 187500);
  CHECK (cbp::gap_ns (est, 1000000, 32) == 125000);
  CHECK (cbp::gap_ns (est, 0, 1) == cbp::GAP_MAX_NS);
  CHECK (cbp::gap_ns (est, 0, 0) == cbp::GAP_MAX_NS);
  CHECK (cbp::gap_ns (est, 0, 1000) == cbp::GAP_MIN_NS);

  /* the gap rule waits for the first return, then counts from the last return */
  CHECK (cbp::gap_close_ns (est, 0, 5000, 0, 16) == INT64_MAX);
  CHECK (cbp::gap_close_ns (est, 1, 5000, 0, 16) == 5000 + 187500);
  CHECK (cbp::gap_close_ns (est, 3, 7000, 1000000, 32) == 7000 + 125000);
}

static void
test_learning ()
{
  cbp::estimates est = estimates_of (1, 200, 3000);
  cbp::estimates half = estimates_of (0.5, 200, 3000);
  cbp::estimates n;

  /* rho after a skipped cycle: only READY with every released waiter back moves it, towards 1 */
  CHECK (cbp::learn_at_skip (half, cbp::skip_reason::READY, 16, 16).rho == 0.5625);
  CHECK (cbp::learn_at_skip (half, cbp::skip_reason::READY, 16, 17).rho == 0.5625);
  CHECK (cbp::learn_at_skip (half, cbp::skip_reason::READY, 16, 3).rho == 0.5);
  for (int s = (int) cbp::skip_reason::NONE; s < (int) cbp::skip_reason::LAST; s++)
    {
      if (s != (int) cbp::skip_reason::READY)
	{
	  CHECK (cbp::learn_at_skip (half, (cbp::skip_reason) s, 16, 16).rho == 0.5);
	}
    }

  /* rho after a window: only windows closed by returns, a gap or the cap say how many came back */
  CHECK (cbp::learn_at_close (half, cbp::close_reason::RETURNED, 16, 16).rho == 0.5625);
  CHECK (cbp::learn_at_close (half, cbp::close_reason::RETURNED, 16, 20).rho == 0.5625);
  CHECK (cbp::learn_at_close (est, cbp::close_reason::GAP, 16, 8).rho == 0.9375);
  CHECK (cbp::learn_at_close (est, cbp::close_reason::CAP, 16, 0).rho == 0.875);
  CHECK (cbp::learn_at_close (half, cbp::close_reason::FLUSHED, 16, 16).rho == 0.5);
  CHECK (cbp::learn_at_close (half, cbp::close_reason::URGENT, 16, 16).rho == 0.5);
  n = cbp::learn_at_close (est, cbp::close_reason::CAP, 16, 0);
  CHECK (n.t90_ns == est.t90_ns && n.f_ns == est.f_ns);

  CHECK (cbp::return_share (5, 10) == 0.5);
  CHECK (cbp::return_share (12, 10) == 1.0);
  CHECK (cbp::return_share (0, 0) == 1.0);

  /* F: only a flush that synced */
  n = cbp::learn_at_broadcast (est, true, 3800000, 0, 1000);
  CHECK (n.f_ns == 3100000);
  n = cbp::learn_at_broadcast (est, false, 10000, 0, 1000);
  CHECK (n.f_ns == est.f_ns);

  /* T90: only a 90% return after the last broadcast */
  n = cbp::learn_at_broadcast (est, false, 0, 1000 + 280000, 1000);
  CHECK (n.t90_ns == 210000);
  n = cbp::learn_at_broadcast (est, false, 0, 0, 1000);
  CHECK (n.t90_ns == est.t90_ns);
  n = cbp::learn_at_broadcast (est, false, 0, 1000, 1000);
  CHECK (n.t90_ns == est.t90_ns);
  n = cbp::learn_at_broadcast (est, false, 0, 999, 1000);
  CHECK (n.t90_ns == est.t90_ns);
  CHECK (n.rho == est.rho);

  /* rho falls from 1 below the threshold in 10 windows of no return: (7/8)^9 = 0.30, (7/8)^10 = 0.26 */
  int windows = 0;

  for (n = cbp::initial (); n.rho >= cbp::RHO_MIN; windows++)
    {
      n = cbp::learn_at_close (n, cbp::close_reason::CAP, 16, 0);
    }
  CHECK (windows == 10);
}

static void
test_sample_bounds ()
{
  cbp::estimates est = estimates_of (1, 200, 3000);
  cbp::estimates n;

  /* an F sample counts as at most twice the F estimate */
  n = cbp::learn_at_broadcast (est, true, 6000000, 0, 1000);
  CHECK (n.f_ns == 3375000);
  n = cbp::learn_at_broadcast (est, true, 100000000, 0, 1000);
  CHECK (n.f_ns == 3375000);

  /* F still follows a slower device, cycle by cycle */
  n = est;
  for (int i = 0; i < 200; i++)
    {
      double f = n.f_ns;

      n = cbp::learn_at_broadcast (n, true, 100000000, 0, 1000);
      CHECK (n.f_ns > f);
    }
  CHECK (n.f_ns > 99000000 && n.f_ns <= 100000000);

  /* a T90 sample counts as at most the F estimate, the one before this broadcast: a long idle period */
  n = cbp::learn_at_broadcast (est, false, 0, 1000 + 3000000, 1000);
  CHECK (n.t90_ns == 550000);
  n = cbp::learn_at_broadcast (est, false, 0, 1000 + 4LL * 3600 * 1000000000, 1000);
  CHECK (n.t90_ns == 550000);
  n = cbp::learn_at_broadcast (est, true, 100000000, 1000 + 4LL * 3600 * 1000000000, 1000);
  CHECK (n.t90_ns == 550000 && n.f_ns == 3375000);
  n = cbp::learn_at_broadcast (est, false, 0, 1000 + 2999999, 1000);
  CHECK (n.t90_ns < 550000);
}

static void
test_thresholds ()
{
  double below = std::nextafter (cbp::RHO_MIN, 0.0);

  /* no hysteresis: each cycle decides on the moving averages alone */
  CHECK (skip_of (16, 0, estimates_of (cbp::RHO_MIN, 200, 3000), 1) == cbp::skip_reason::NONE);
  CHECK (skip_of (16, 0, estimates_of (below, 200, 3000), 1) == cbp::skip_reason::LOW_RETURN);
  CHECK (skip_of (16, 0, estimates_of (1, 1499.999, 3000), 1) == cbp::skip_reason::NONE);
  CHECK (skip_of (16, 0, estimates_of (1, 1500, 3000), 1) == cbp::skip_reason::SLOW_RETURN);

  /* a steady share below the threshold settles on one probe window in PROBE_PERIOD cycles */
  cbp::estimates est = cbp::initial ();
  std::uint64_t cycle = 1, skips = 0;
  int opened = 0;

  for (; cycle <= 50 * cbp::PROBE_PERIOD; cycle++)
    {
      (void) run_cycle (est, skips, 5);
    }
  CHECK (est.rho < cbp::RHO_MIN);
  for (std::uint64_t end = cycle + 10 * cbp::PROBE_PERIOD; cycle < end; cycle++)
    {
      opened += run_cycle (est, skips, 5) ? 1 : 0;
    }
  CHECK (opened == 10);

  /* a steady share just above it keeps a window in every cycle */
  est = cbp::initial ();
  skips = 0;
  opened = 0;
  for (cycle = 1; cycle <= 200; cycle++)
    {
      opened += run_cycle (est, skips, 7) ? 1 : 0;
    }
  CHECK (opened == 200 && est.rho >= cbp::RHO_MIN);

  /* near the threshold the window toggles: a probe that sees every waiter back reopens it from the next cycle,
   * two windows that see none close it again until the next probe */
  est = estimates_of (0.29, 200, 3000);
  skips = 0;
  CHECK (!run_cycle (est, skips, 20));
  skips = PROBE;
  CHECK (run_cycle (est, skips, 20));
  CHECK (est.rho >= cbp::RHO_MIN);
  CHECK (run_cycle (est, skips, 0));
  CHECK (run_cycle (est, skips, 0));
  CHECK (est.rho < cbp::RHO_MIN);
  CHECK (!run_cycle (est, skips, 20));
}

/* one cycle with R = 20 on a load whose waiters are all back load_all_back_ns after the broadcast: a window that opens
 * closes on its cap when the cap comes first, with 18 back, else with every waiter back. The estimates other than
 * rho and the capped share stay as given (no broadcast is learned), so the capped guard is tested alone. */
static bool
run_cycle_late (cbp::estimates &est, std::uint64_t &guard_skips, std::int64_t load_all_back_ns)
{
  const std::uint64_t released = 20;
  std::int64_t cap;
  cbp::skip_reason s = skip_of (released, 0, est, guard_skips, false, false, 0, &cap);

  guard_skips = cbp::guard_skips_after (s, guard_skips);
  if (s != cbp::skip_reason::NONE)
    {
      est = cbp::learn_at_skip (est, s, released, 0);
      return false;
    }
  bool late = cap < load_all_back_ns;

  est = cbp::learn_at_close (est, late ? cbp::close_reason::CAP : cbp::close_reason::RETURNED, released,
			     late ? 18 : released);
  return true;
}

static void
test_capped ()
{
  std::int64_t cap;
  const std::int64_t max_wait = 10 * MAX_WAIT_NS;
  double above = std::nextafter (cbp::CAPPED_MAX, 1.0);

  /* most windows closed on the cap: one probe window in PROBE_PERIOD cycles, with the usual cap, since a shorter one
   * would close the probe on the cap by itself */
  CHECK (skip_of (16, 0, estimates_of (1, 200, 3000, cbp::CAPPED_MAX), 1) == cbp::skip_reason::NONE);
  CHECK (skip_of (16, 0, estimates_of (1, 200, 3000, above), 1) == cbp::skip_reason::CAPPED);
  CHECK (skip_of (16, 0, estimates_of (1, 2000, 6000, 0.5), PROBE - 1, false, false, 0, &cap, max_wait)
	 == cbp::skip_reason::CAPPED);
  CHECK (skip_of (16, 0, estimates_of (1, 2000, 6000, 0.5), PROBE, false, false, 0, &cap, max_wait)
	 == cbp::skip_reason::NONE && cap == 3000000);
  /* NVMe, F 100 us and T90 45 us: the probe keeps the 50 us cap */
  CHECK (skip_of (16, 0, estimates_of (1, 45, 100, 0.5), PROBE, false, false, 0, &cap)
	 == cbp::skip_reason::NONE && cap == 50000);
  /* both guards: the rho probe's quarter-flush cap */
  CHECK (skip_of (16, 0, estimates_of (0.1, 2000, 6000, 0.5), PROBE, false, false, 0, &cap, max_wait)
	 == cbp::skip_reason::NONE && cap == 1500000);
  /* the T90 guard first, then the rho guard names the skip */
  CHECK (skip_of (16, 0, estimates_of (1, 200, 300, 0.9), 1) == cbp::skip_reason::SLOW_RETURN);
  CHECK (skip_of (16, 0, estimates_of (0.1, 200, 3000, 0.9), 1) == cbp::skip_reason::LOW_RETURN);
  CHECK (skip_of (16, 16, estimates_of (1, 200, 3000, 0.9), 1) == cbp::skip_reason::READY);

  /* learning: a window that ran its course says whether it reached the cap */
  cbp::estimates half = estimates_of (1, 200, 3000, 0.5);

  CHECK (cbp::learn_at_close (half, cbp::close_reason::CAP, 16, 3).capped == 0.53125);
  CHECK (cbp::learn_at_close (half, cbp::close_reason::RETURNED, 16, 16).capped == 0.46875);
  CHECK (cbp::learn_at_close (half, cbp::close_reason::GAP, 16, 8).capped == 0.46875);
  CHECK (cbp::learn_at_close (half, cbp::close_reason::FLUSHED, 16, 3).capped == 0.5);
  CHECK (cbp::learn_at_close (half, cbp::close_reason::URGENT, 16, 3).capped == 0.5);
  for (int s = (int) cbp::skip_reason::NONE; s < (int) cbp::skip_reason::LAST; s++)
    {
      CHECK (cbp::learn_at_skip (half, (cbp::skip_reason) s, 16, 16).capped == 0.5);
    }
  CHECK (cbp::learn_at_broadcast (half, true, 3000000, 1000 + 200000, 1000).capped == 0.5);
  /* while few waiters come back at all, the cap says nothing about late returns */
  CHECK (cbp::learn_at_close (estimates_of (0.1, 200, 3000, 0.2), cbp::close_reason::CAP, 16, 0).capped == 0.2);
  CHECK (cbp::learn_at_close (estimates_of (cbp::RHO_MIN, 200, 3000, 0.5), cbp::close_reason::CAP, 16, 0).capped
	 == 0.53125);

  /* eight windows on the cap in a row close it: 1 - (15/16)^7 = 0.36, 1 - (15/16)^8 = 0.40 */
  cbp::estimates est = cbp::initial ();
  std::uint64_t cycle, skips = 0;

  for (int i = 0; i < 8; i++)
    {
      CHECK (run_cycle (est, skips, 10, cbp::close_reason::CAP));
    }
  CHECK (!run_cycle (est, skips, 10, cbp::close_reason::CAP));

  /* one window in 8 on the cap keeps a window in every cycle; every other one settles on the probes */
  int opened = 0;

  est = cbp::initial ();
  skips = 0;
  for (cycle = 1; cycle <= 50 * cbp::PROBE_PERIOD; cycle++)
    {
      opened += run_cycle (est, skips, 20, cycle % 8 == 0 ? cbp::close_reason::CAP : cbp::close_reason::RETURNED);
    }
  CHECK (opened == (int) (50 * cbp::PROBE_PERIOD) && est.capped <= cbp::CAPPED_MAX);

  int windows = 0;

  est = cbp::initial ();
  skips = 0;
  opened = 0;
  for (cycle = 1; cycle <= 60 * cbp::PROBE_PERIOD; cycle++)
    {
      if (run_cycle (est, skips, 10, windows % 2 == 0 ? cbp::close_reason::CAP : cbp::close_reason::GAP))
	{
	  windows++;
	  opened += cycle > 50 * cbp::PROBE_PERIOD ? 1 : 0;
	}
    }
  CHECK (opened == 10 && est.capped > cbp::CAPPED_MAX);

  /* windows on the cap at random: 16% of them (4 clients on an NVMe, which gain) keep the window in nearly every cycle;
   * half of them (8 clients, which lose) leave little more than the probes */
  std::uint64_t x = 88172645463325252ULL;
  auto uniform = [&x] ()
  {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return (double) (x >> 11) / 9007199254740992.0;
  };
  const std::uint64_t span = 100 * cbp::PROBE_PERIOD;

  est = cbp::initial ();
  skips = 0;
  opened = 0;
  for (cycle = 1; cycle <= span; cycle++)
    {
      opened += run_cycle (est, skips, 20, uniform () < 0.16 ? cbp::close_reason::CAP : cbp::close_reason::RETURNED);
    }
  CHECK (opened > (int) (0.95 * span));
  est = cbp::initial ();
  skips = 0;
  opened = 0;
  for (cycle = 1; cycle <= span; cycle++)
    {
      opened += run_cycle (est, skips, 20, uniform () < 0.5 ? cbp::close_reason::CAP : cbp::close_reason::RETURNED);
    }
  CHECK (opened < (int) (0.1 * span));

  /* probes whose returns come back in time open it again: (15/16)^15 = 0.38 from 1 */
  est = estimates_of (1, 200, 3000, 1.0);
  skips = 0;
  opened = 0;
  while (est.capped > cbp::CAPPED_MAX)
    {
      opened += run_cycle (est, skips, 20, cbp::close_reason::RETURNED);
    }
  CHECK (opened == 15);
  CHECK (run_cycle (est, skips, 20, cbp::close_reason::RETURNED));

  /* NVMe, F 100 us, T90 45 us: waiters back within the 50 us cap reopen it after 15 probes; back at 60 us, it stays
   * on the probes */
  est = estimates_of (1, 45, 100, 1.0);
  skips = 0;
  opened = 0;
  for (cycle = 1; cycle <= 16 * cbp::PROBE_PERIOD && est.capped > cbp::CAPPED_MAX; cycle++)
    {
      opened += run_cycle_late (est, skips, 45000) ? 1 : 0;
    }
  CHECK (opened == 15 && est.capped <= cbp::CAPPED_MAX);
  CHECK (run_cycle_late (est, skips, 45000));
  est = estimates_of (1, 45, 100, 1.0);
  skips = 0;
  opened = 0;
  for (cycle = 1; cycle <= 10 * cbp::PROBE_PERIOD; cycle++)
    {
      opened += run_cycle_late (est, skips, 60000) ? 1 : 0;
    }
  CHECK (opened == 10 && est.capped > cbp::CAPPED_MAX);

  /* a period of no returns does not leave the capped share behind: once rho is back, the window opens */
  est = estimates_of (0.1, 200, 3000, 0.0);
  skips = 0;
  for (cycle = 1; cycle <= 20 * cbp::PROBE_PERIOD; cycle++)
    {
      (void) run_cycle (est, skips, 0, cbp::close_reason::CAP);
    }
  CHECK (est.capped == 0.0 && est.rho < cbp::RHO_MIN);
  est.rho = 1.0;
  CHECK (run_cycle (est, skips, 20, cbp::close_reason::RETURNED));
}

/* the first three: the estimates and counts at the decision, averaged over the windows of traced runs on a SATA SSD */
static void
test_queued ()
{
  /* 16 clients of 20-row transactions: 14 requests waiting for one return */
  CHECK (queued_of (1, 0, 14, estimates_of (1, 556, 4078)) == cbp::skip_reason::QUEUED);
  /* 2 one-row clients among 18 transaction clients, and 16 one-row clients, whose waiting requests are returns */
  CHECK (queued_of (2, 0, 9, estimates_of (1, 123, 4712)) == cbp::skip_reason::NONE);
  CHECK (queued_of (16, 2, 2, estimates_of (1, 156, 2731)) == cbp::skip_reason::NONE);
  /* nothing waiting costs nothing */
  CHECK (queued_of (1, 0, 0, estimates_of (1, 1499, 3000)) == cbp::skip_reason::NONE);

  /* the bound, 2 x 3000 us against 2 x pending x 100 us; returns already back save nothing more */
  cbp::estimates est = estimates_of (1, 100, 3000);

  CHECK (queued_of (2, 0, 30, est) == cbp::skip_reason::NONE);
  CHECK (queued_of (2, 0, 31, est) == cbp::skip_reason::QUEUED);
  CHECK (queued_of (3, 2, 15, est) == cbp::skip_reason::NONE);
  CHECK (queued_of (3, 2, 16, est) == cbp::skip_reason::QUEUED);

  /* after READY and the T90 guard; before the rho and capped guards, their probes and LATE */
  CHECK (queued_of (2, 2, 100, est) == cbp::skip_reason::READY);
  CHECK (queued_of (2, 0, 100, estimates_of (1, 1500, 3000)) == cbp::skip_reason::SLOW_RETURN);
  CHECK (queued_of (2, 0, 100, estimates_of (0.1, 100, 3000)) == cbp::skip_reason::QUEUED);
  CHECK (queued_of (2, 0, 100, estimates_of (1, 100, 3000, 0.9), PROBE) == cbp::skip_reason::QUEUED);
  CHECK (queued_of (2, 0, 100, est, 1, 10 * MAX_WAIT_NS) == cbp::skip_reason::QUEUED);

  /* 64 one-row clients on a SATA SSD after a run of faster flushes left capped at 0.41, traced: they ride alternate
   * flushes in groups of 9 and 55 (of which R counts the 50 back within the cap, with 8 of the 9 waiting), and
   * QUEUED skips the cycle that releases the 9; the probe comes in the other one, whichever comes first */
  for (std::uint64_t first = 0; first < 2; first++)
    {
      std::uint64_t skips = 0, cycle;
      cbp::skip_reason s = cbp::skip_reason::NONE;

      est = estimates_of (1, 300, 2800, 0.41);
      for (cycle = first; cycle < first + 2 * cbp::PROBE_PERIOD; cycle++)
	{
	  bool nine = cycle % 2 == 0;

	  s = queued_of (nine ? 9 : 50, 0, nine ? 55 : 8, est, skips);
	  skips = cbp::guard_skips_after (s, skips);
	  if (s == cbp::skip_reason::NONE)
	    {
	      break;
	    }
	  CHECK (s == (nine ? cbp::skip_reason::QUEUED : cbp::skip_reason::CAPPED));
	}
      CHECK (s == cbp::skip_reason::NONE && cycle % 2 == 1 && skips == 0);
    }

  /* other skips leave the guards' count as it was; a window resets it */
  CHECK (cbp::guard_skips_after (cbp::skip_reason::CAPPED, 5) == 6);
  CHECK (cbp::guard_skips_after (cbp::skip_reason::LOW_RETURN, 5) == 6);
  CHECK (cbp::guard_skips_after (cbp::skip_reason::QUEUED, 5) == 5);
  CHECK (cbp::guard_skips_after (cbp::skip_reason::LATE, PROBE) == PROBE);
  CHECK (cbp::guard_skips_after (cbp::skip_reason::NONE, PROBE) == 0);
}

static void
test_initial ()
{
  std::int64_t cap;
  cbp::estimates init = cbp::initial ();

  CHECK (init.rho == 1.0 && init.t90_ns == 200000 && init.f_ns == 3000000 && init.capped == 0.0);
  /* the first cycle after a reset has R = 0 and opens no window */
  CHECK (skip_of (0, 0, init, 0) == cbp::skip_reason::SMALL);
  /* the cycle after it may open, with the cap the initial values give */
  CHECK (skip_of (16, 0, init, 1, false, false, 0, &cap) == cbp::skip_reason::NONE && cap == 320000);
}

static void
test_t90_return_index ()
{
  CHECK (cbp::t90_return_index (2) == 2);
  CHECK (cbp::t90_return_index (3) == 3);
  CHECK (cbp::t90_return_index (9) == 9);
  CHECK (cbp::t90_return_index (10) == 9);
  CHECK (cbp::t90_return_index (11) == 10);
  CHECK (cbp::t90_return_index (16) == 15);
  CHECK (cbp::t90_return_index (20) == 18);
  CHECK (cbp::t90_return_index (32) == 29);
  CHECK (cbp::t90_return_index (64) == 58);

  /* ceil (0.9 R): the first return at or past 90% */
  for (std::uint64_t r = 2; r <= 10000; r++)
    {
      std::uint64_t q = cbp::t90_return_index (r);

      CHECK (q * 10 >= r * 9 && (q - 1) * 10 < r * 9 && q <= r);
    }

  /* the 90% of all the released back is a sample only where it leaves one out, while fewer than 30% are returns */
  cbp::estimates few = estimates_of (1, 200, 3000, 0, 0.29), many = estimates_of (1, 200, 3000, 0, 0.3);

  CHECK (!cbp::t90_back_sampled (few, 2) && !cbp::t90_back_sampled (few, 9) && cbp::t90_back_sampled (few, 10));
  CHECK (cbp::t90_back_sampled (few, 64) && !cbp::t90_back_sampled (many, 64));
  CHECK (!cbp::t90_back_sampled (cbp::initial (), 64));
  /* the share learns from 10 or more released alone */
  CHECK (cbp::learn_at_release (few, 2, 9).returners == few.returners);
  CHECK (cbp::learn_at_release (many, 64, 64).returners == cbp::ema (0.3, 1.0));
  CHECK (cbp::learn_at_release (many, 70, 64).returners == cbp::ema (0.3, 1.0));
  CHECK (cbp::learn_at_release (many, 0, 10).returners == cbp::ema (0.3, 0.0));
}

/* the daemon's cycles for waiters that come back back_us after each broadcast, as on_broadcast () learns T90 (backs =
 * false: from the returns within the cap alone); R and the windows opened in the last PROBE_PERIOD cycles go out */
static cbp::estimates
cycles_of (cbp::estimates est, std::vector<std::int64_t> back_us, bool backs, std::uint64_t *released, int *windows)
{
  const std::int64_t flush_ns = 2500000, broadcast_ns = 1000000000;
  const std::uint64_t cycles = 8 * cbp::PROBE_PERIOD;

  std::uint64_t skips = 0;

  std::sort (back_us.begin (), back_us.end ());
  *released = 0;
  *windows = 0;
  for (std::uint64_t cycle = 1; cycle <= cycles; cycle++)
    {
      std::int64_t deadline = cbp::cap_ns (est, MAX_WAIT_NS, false), cap;
      std::uint64_t r = 0, all = back_us.size ();
      std::int64_t return_ns = 0, back_ns = 0, last_back_ns = 0;

      for (std::int64_t b : back_us)
	{
	  r += b * 1000 <= deadline;
	}
      cbp::skip_reason s = skip_of (*released, 0, est, skips, false, false, 0, &cap);

      skips = cbp::guard_skips_after (s, skips);
      if (s == cbp::skip_reason::NONE)
	{
	  bool in_cap = r >= *released && back_us[*released - 1] * 1000 <= cap;

	  *windows += cycle > cycles - cbp::PROBE_PERIOD;
	  est = cbp::learn_at_close (est, in_cap ? cbp::close_reason::RETURNED : cbp::close_reason::CAP, *released,
				     in_cap ? *released : 0);
	}
      if (*released >= 2 && r >= cbp::t90_return_index (*released))
	{
	  return_ns = broadcast_ns + back_us[cbp::t90_return_index (*released) - 1] * 1000;
	}
      for (std::uint64_t i = 0; backs && i < all && back_us[i] * 1000 <= cbp::longest_cap_ns (est, MAX_WAIT_NS); i++)
	{
	  last_back_ns = broadcast_ns + back_us[i] * 1000;
	  back_ns = cbp::t90_back_sampled (est, all) && i + 1 == cbp::t90_return_index (all) ? last_back_ns : back_ns;
	}
      est = cbp::learn_at_broadcast (est, true, flush_ns,
				     cbp::t90_sample_ns (back_ns, last_back_ns, return_ns, *released, broadcast_ns),
				     broadcast_ns);
      *released = r;
      est = cbp::learn_at_release (est, r, all);
    }
  return est;
}

/* a cap too short for the waiters cannot keep itself: T90 learns from all of 10 or more while fewer than 30% of the
 * released are returns and 90% are back within the longest cap, from the last one back when none returned, and from
 * the returns within the cap otherwise */
static void
test_t90_sample ()
{
  cbp::estimates est = estimates_of (1, 30, 2500);
  std::uint64_t released;
  int windows;

  CHECK (cbp::t90_sample_ns (7, 9, 5, 3, 1) == 7 && cbp::t90_sample_ns (0, 9, 5, 3, 1) == 5);
  CHECK (cbp::t90_sample_ns (0, 9, 5, 0, 1) == 9);
  /* a time before the broadcast is of the last cycle */
  CHECK (cbp::t90_sample_ns (7, 9, 5, 0, 8) == 9 && cbp::t90_sample_ns (7, 6, 5, 0, 8) == 5);
  CHECK (cbp::longest_cap_ns (est, MAX_WAIT_NS) == MAX_WAIT_NS);
  CHECK (cbp::longest_cap_ns (est, 2 * MAX_WAIT_NS) == 1250000);

  /* 6 of 64 waiters come back in 100 us and hold the cap below the other 58, back in 500 us */
  std::vector<std::int64_t> split (6, 100);
  split.resize (64, 500);
  est = cycles_of (estimates_of (1, 140, 2500), split, true, &released, &windows);
  CHECK (released == 64 && windows == (int) cbp::PROBE_PERIOD);
  CHECK (cbp::cap_ns (est, MAX_WAIT_NS, false) >= 500000);
  est = cycles_of (estimates_of (1, 140, 2500), split, false, &released, &windows);
  CHECK (released == 6);	/* the returns within the cap alone keep it there */

  /* every waiter slowed down from 30 us to 100 us, or comes back in 500 us from the start */
  est = cycles_of (estimates_of (1, 30, 2500), std::vector<std::int64_t> (16, 100), true, &released, &windows);
  CHECK (released == 16 && windows == (int) cbp::PROBE_PERIOD);
  est = cycles_of (cbp::initial (), std::vector<std::int64_t> (16, 500), true, &released, &windows);
  CHECK (released == 16 && cbp::cap_ns (est, MAX_WAIT_NS, false) >= 500000);

  /* the same with 4 transaction clients back after the longest cap, or with one waiter released at a time */
  std::vector<std::int64_t> slowed (16, 100);
  slowed.resize (20, 3300);
  est = cycles_of (estimates_of (1, 30, 2500), slowed, true, &released, &windows);
  CHECK (released == 16 && windows == (int) cbp::PROBE_PERIOD);
  est = cycles_of (cbp::initial (), std::vector<std::int64_t> (1, 400), true, &released, &windows);
  CHECK (released == 1 && windows == (int) cbp::PROBE_PERIOD);

  /* transaction clients back after the longest cap give no sample and get no window */
  est = cycles_of (cbp::initial (), std::vector<std::int64_t> (16, 3300), true, &released, &windows);
  CHECK (released == 0 && windows == 0 && est.t90_ns == cbp::initial ().t90_ns);

  /* a mix: the cap follows the 1-row waiters while the others are back after the longest cap, and while the 1-row
   * waiters are 30% or more of those released when the others are back within it, as 5 of 12 */
  std::vector<std::int64_t> mix (5, 60);
  mix.resize (20, 3300);
  est = cycles_of (cbp::initial (), mix, true, &released, &windows);
  CHECK (released == 5 && cbp::cap_ns (est, MAX_WAIT_NS, false) < 200000);
  mix.resize (12);
  std::fill (mix.begin () + 5, mix.end (), 700);
  est = cycles_of (cbp::initial (), mix, true, &released, &windows);
  CHECK (released == 5 && cbp::cap_ns (est, MAX_WAIT_NS, false) < 200000);
  /* at the line: with all 20 released every cycle, 5 1-row waiters are a quarter, and the cap covers the others */
  mix.resize (20, 700);
  est = cycles_of (cbp::initial (), mix, true, &released, &windows);
  CHECK (released == 20 && cbp::cap_ns (est, MAX_WAIT_NS, false) >= 700000);
  std::vector<std::int64_t> mostly (15, 100);
  mostly.resize (20, 600);
  est = cycles_of (cbp::initial (), mostly, true, &released, &windows);
  CHECK (released == 15 && windows == (int) cbp::PROBE_PERIOD && cbp::cap_ns (est, MAX_WAIT_NS, false) < 300000);

  /* the share of returns cuts too: of 20, 4 returns with 16 back in 500 us give the sample and the cap covers them,
   * 7 returns with 13 give none */
  std::vector<std::int64_t> few (4, 100);
  few.resize (20, 500);
  est = cycles_of (estimates_of (1, 140, 2500), few, true, &released, &windows);
  CHECK (released == 20 && cbp::cap_ns (est, MAX_WAIT_NS, false) >= 500000);
  std::fill (few.begin () + 4, few.begin () + 7, 100);
  est = cycles_of (estimates_of (1, 140, 2500), few, true, &released, &windows);
  CHECK (released == 7 && cbp::cap_ns (est, MAX_WAIT_NS, false) < 500000);

  /* three groups, 6 in 100 us, 10 in 250-295 us and 48 in 600 us: the returns stay under 30% while the cap covers
   * the middle group, so the cap comes to cover all */
  std::vector<std::int64_t> three (6, 100);
  for (int i = 0; i < 10; i++)
    {
      three.push_back (250 + 5 * i);
    }
  three.resize (64, 600);
  est = cycles_of (estimates_of (1, 140, 2500), three, true, &released, &windows);
  CHECK (released == 64 && cbp::cap_ns (est, MAX_WAIT_NS, false) >= 600000);

  /* fewer than 10 released, as 2 1-row waiters with 2 transaction clients back within the longest cap: 90% is all
   * of them, so the cap follows the 1-row waiters */
  std::vector<std::int64_t> small (2, 100);
  small.resize (4, 600);
  est = cycles_of (cbp::initial (), small, true, &released, &windows);
  CHECK (released == 2 && windows == (int) cbp::PROBE_PERIOD && cbp::cap_ns (est, MAX_WAIT_NS, false) < 200000);

  /* the cut is by the number released, not by how many are slow: of 9 with 8 back in 500 us, the cap stays short of
   * them; of 10 with 9 back in 500 us, it covers them */
  std::vector<std::int64_t> cut (1, 100);
  cut.resize (9, 500);
  est = cycles_of (estimates_of (1, 140, 2500), cut, true, &released, &windows);
  CHECK (released == 1 && cbp::cap_ns (est, MAX_WAIT_NS, false) < 500000);
  cut.resize (10, 500);
  est = cycles_of (estimates_of (1, 140, 2500), cut, true, &released, &windows);
  CHECK (released == 10 && cbp::cap_ns (est, MAX_WAIT_NS, false) >= 500000);
}

int
main (void)
{
  test_skip_reason ();
  test_close_reason ();
  test_cap ();
  test_gap ();
  test_learning ();
  test_sample_bounds ();
  test_thresholds ();
  test_capped ();
  test_queued ();
  test_initial ();
  test_t90_return_index ();
  test_t90_sample ();
  if (failures != 0)
    {
      std::printf ("%d check(s) failed\n", failures);
      return 1;
    }
  std::printf ("log_commit_batch policy: all checks passed\n");
  return 0;
}
