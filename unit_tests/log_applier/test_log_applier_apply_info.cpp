/*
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
 * test_log_applier_apply_info.cpp - when the apply info row is stored, and what a failed store leaves behind
 *
 * The store, its thread and the main loop's request are static in log_applier.c, so this file compiles it into itself,
 * as test_log_applier_marker.cpp does. The client calls that need a server are defined below in place of the client
 * library's: they count what the applier asks for and fail when a test tells them to. The thread runs for real; the
 * tests wait for a count to be reached, never for a time to pass.
 */

#define CATCH_CONFIG_PREFIX_ALL
#include "catch2/catch.hpp"

#include "config.h"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "../../src/transaction/log_applier.c"
#include "log_applier_stat_internal.hpp"

namespace
{
  struct fake_server
  {
    std::mutex mutex;
    std::condition_variable changed;
    int updates = 0;		/* statements run, the update of the apply info row in these tests */
    int commits = 0;		/* commits asked for, failed ones included */
    int commits_done = 0;
    int aborts = 0;
    int fail_updates = 0;	/* how many of the next updates fail */
    int fail_commits = 0;	/* how many of the next commits fail */
    int error = NO_ERROR;	/* what a failed call returns */
    INT64 updated_pageid = NULL_PAGEID;	/* committed_lsa_pageid of the last update */
    INT64 stored_pageid = NULL_PAGEID;	/* committed_lsa_pageid of the last commit that succeeded */
    INT64 stored_fail_counter = 0;	/* fail_counter of the last commit that succeeded */
    INT64 updated_fail_counter = 0;
    int ha_state = HA_SERVER_STATE_NA;	/* what the local server answers when asked */
    int applier_state = HA_LOG_APPLIER_STATE_NA;	/* the state last notified, or NA */
    INT64 updated_tasks = -1;	/* applied_task_count of a worker row written in the open transaction, or -1 */
    INT64 stored_tasks = -1;	/* the same of the last commit that succeeded with one */
  };

  fake_server server;

  LOG_HEADER log_header;

  template <typename Predicate>
  bool
  wait_until (Predicate predicate)
  {
    std::unique_lock<std::mutex> lock (server.mutex);
    /* the limit only ends a test that failed */
    return server.changed.wait_for (lock, std::chrono::seconds (10), predicate);
  }

  int
  calls_made ()
  {
    std::lock_guard<std::mutex> lock (server.mutex);
    return server.updates + server.commits + server.aborts;
  }

  void
  fail_next (int updates, int commits, int error)
  {
    std::lock_guard<std::mutex> lock (server.mutex);
    server.fail_updates = updates;
    server.fail_commits = commits;
    server.error = error;
  }

  /* a fresh applier with a store interval of interval_msecs */
  void
  reset (int interval_msecs)
  {
    /* the update binds the database name and the log path in the charset of the database */
    static const int lang_error = lang_init ();
    CATCH_REQUIRE (lang_error == NO_ERROR);
    CATCH_REQUIRE (lang_set_charset_lang ("en_US.iso88591") == NO_ERROR);

    {
      std::lock_guard<std::mutex> lock (server.mutex);
      server.updates = server.commits = server.commits_done = server.aborts = 0;
      server.fail_updates = server.fail_commits = 0;
      server.error = NO_ERROR;
      server.updated_pageid = server.stored_pageid = NULL_PAGEID;
      server.updated_fail_counter = server.stored_fail_counter = 0;
      server.updated_tasks = server.stored_tasks = -1;
      server.applier_state = HA_LOG_APPLIER_STATE_NA;
    }
    prm_set_integer_value (PRM_ID_HA_APPLYLOGDB_MAX_COMMIT_INTERVAL_IN_MSECS, interval_msecs);
    la_init ("/test", 0);
    la_Info.act_log.log_hdr = &log_header;
    la_Info.stream_id = 1;
  }

  void
  set_applied_up_to (LOG_PAGEID pageid)
  {
    la_Info.committed_lsa.pageid = pageid;
    la_Info.committed_lsa.offset = 0;
    la_Info.total_rows++;
  }

  /* what la_coordinator_retire_entry leaves for the store, then the callback that follows it */
  int
  retire_up_to (LOG_PAGEID pageid)
  {
    set_applied_up_to (pageid);
    return la_coordinator_store_progress (NULL);
  }

  /* wait for the thread to leave an error for the coordinator */
  int
  wait_thread_error ()
  {
    const auto limit = std::chrono::steady_clock::now () + std::chrono::seconds (10);

    while (la_apply_info_thread_get_error () == NO_ERROR && std::chrono::steady_clock::now () < limit)
      {
	std::this_thread::yield ();
      }
    return la_apply_info_thread_get_error ();
  }
}

int
db_execute_with_values (const char *, DB_QUERY_RESULT **result, DB_QUERY_ERROR *, int arg_count, DB_VALUE *vals)
{
  std::lock_guard<std::mutex> lock (server.mutex);

  *result = NULL;
  server.updates++;
  server.changed.notify_all ();
  if (server.fail_updates > 0)
    {
      server.fail_updates--;
      return server.error;
    }
  if (arg_count == 20)
    {
      server.updated_tasks = db_get_bigint (&vals[2]);
    }
  if (arg_count == 22)
    {
      server.updated_pageid = db_get_bigint (&vals[0]);
      server.updated_fail_counter = db_get_bigint (&vals[19]);
    }
  return 1;
}

extern "C" int
db_query_end (DB_QUERY_RESULT *)
{
  return NO_ERROR;
}

extern "C" int
db_commit_transaction (void)
{
  std::lock_guard<std::mutex> lock (server.mutex);

  server.commits++;
  server.changed.notify_all ();
  if (server.fail_commits > 0)
    {
      server.fail_commits--;
      return server.error;
    }
  server.commits_done++;
  server.stored_pageid = server.updated_pageid;
  server.stored_fail_counter = server.updated_fail_counter;
  if (server.updated_tasks != -1)
    {
      server.stored_tasks = server.updated_tasks;
      server.updated_tasks = -1;
    }
  return NO_ERROR;
}

extern "C" int
db_abort_transaction (void)
{
  std::lock_guard<std::mutex> lock (server.mutex);

  server.aborts++;
  server.updated_tasks = -1;
  server.changed.notify_all ();
  return NO_ERROR;
}

extern "C" int
db_ping_server (int, int *)
{
  return NO_ERROR;
}

int
boot_notify_ha_log_applier_state (HA_LOG_APPLIER_STATE state)
{
  std::lock_guard<std::mutex> lock (server.mutex);

  server.applier_state = state;
  return NO_ERROR;
}

HA_SERVER_STATE
boot_change_ha_mode (HA_SERVER_STATE, bool, int)
{
  std::lock_guard<std::mutex> lock (server.mutex);

  return (HA_SERVER_STATE) server.ha_state;
}

int
tran_reset_wait_times (int wait_in_msecs)
{
  return wait_in_msecs;
}

int
db_savepoint_transaction_internal (const char *)
{
  return NO_ERROR;
}

int
db_abort_to_savepoint_internal (const char *)
{
  return NO_ERROR;
}

int
la_worker_start_session (LA_WORKER_SESSION *session, int)
{
  er_init_sub_client_context ();
  session->client_context_started = true;
  return NO_ERROR;
}

void
la_worker_end_session (LA_WORKER_SESSION *)
{
  er_final_sub_client_context ();
}

CATCH_TEST_CASE ("the thread stores again after a commit failed", "[log_applier_apply_info]")
{
  reset (10);
  /* the server rolled the transaction back and is still up */
  fail_next (0, 1, ER_LK_UNILATERALLY_ABORTED);

  /* published as the thread starts. Nothing is published after it, as when the master has gone idle */
  set_applied_up_to (100);
  la_apply_info_thread_start ();
  CATCH_REQUIRE (la_Apply_info_thread_running);
  CATCH_CHECK (wait_until ([] { return server.stored_pageid == 100 && server.stored_fail_counter == 1; }));
  /* the coordinator is not stopped by it */
  CATCH_CHECK (la_apply_info_thread_get_error () == NO_ERROR);
  CATCH_CHECK (retire_up_to (200) == NO_ERROR);
  CATCH_CHECK (wait_until ([] { return server.stored_pageid == 200; }));

  la_apply_info_thread_stop ();
  CATCH_CHECK (server.aborts == 1);
}

CATCH_TEST_CASE ("the thread stores again after an update failed", "[log_applier_apply_info]")
{
  reset (10);
  fail_next (1, 0, ER_LK_OBJECT_TIMEOUT_SIMPLE_MSG);

  set_applied_up_to (100);
  la_apply_info_thread_start ();
  CATCH_REQUIRE (la_Apply_info_thread_running);

  CATCH_CHECK (wait_until ([] { return server.stored_pageid == 100 && server.stored_fail_counter == 1; }));
  CATCH_CHECK (la_apply_info_thread_get_error () == NO_ERROR);

  la_apply_info_thread_stop ();
  CATCH_CHECK (server.aborts == 1);
}

CATCH_TEST_CASE ("the thread stops on a commit that finds the server down", "[log_applier_apply_info]")
{
  reset (10);
  fail_next (0, 1, ER_NET_SERVER_CRASHED);

  la_apply_info_thread_start ();
  CATCH_REQUIRE (la_Apply_info_thread_running);

  CATCH_CHECK (wait_thread_error () == ER_NET_CANT_CONNECT_SERVER);
  /* the error with which the main loop ends the run for applylogdb to connect again */
  CATCH_CHECK (retire_up_to (100) == ER_NET_CANT_CONNECT_SERVER);

  la_apply_info_thread_stop ();
  CATCH_CHECK (server.commits == 1);
  CATCH_CHECK (server.commits_done == 0);
}

CATCH_TEST_CASE ("without the thread only the main loop's store does database work", "[log_applier_apply_info]")
{
  struct timeval last_check;

  reset (0);
  gettimeofday (&last_check, NULL);
  last_check.tv_sec -= 10;
  CATCH_REQUIRE (!la_Apply_info_thread_running);

  /* nothing to store yet */
  CATCH_CHECK (la_coordinator_store_requested_apply_info () == NO_ERROR);
  CATCH_CHECK (calls_made () == 0);

  /* a server state record, the periodic commit and a retire each ask for the store, and only ask */
  CATCH_CHECK (la_log_commit_in_background (true) == NO_ERROR);
  CATCH_CHECK (la_Apply_info_store_requested);
  la_Apply_info_store_requested = false;
  set_applied_up_to (100);
  CATCH_CHECK (la_check_time_commit (&last_check, 0) == NO_ERROR);
  CATCH_CHECK (la_Apply_info_store_requested);
  la_Apply_info_store_requested = false;
  CATCH_CHECK (retire_up_to (200) == NO_ERROR);
  CATCH_CHECK (la_Apply_info_store_requested);
  CATCH_CHECK (calls_made () == 0);

  /* the next pass of the main loop stores the last of them, and only once */
  CATCH_CHECK (la_coordinator_store_requested_apply_info () == NO_ERROR);
  CATCH_CHECK (server.stored_pageid == 200);
  const int calls = calls_made ();
  CATCH_CHECK (la_coordinator_store_requested_apply_info () == NO_ERROR);
  CATCH_CHECK (calls_made () == calls);
}

CATCH_TEST_CASE ("without the thread a store waits for the interval since the last try", "[log_applier_apply_info]")
{
  /* an interval no test run reaches */
  reset (3600 * 1000);
  CATCH_REQUIRE (!la_Apply_info_thread_running);

  /* a failed try counts as one too */
  fail_next (0, 1, ER_LK_UNILATERALLY_ABORTED);
  CATCH_CHECK (la_coordinator_commit_apply_info (false) == ER_LK_UNILATERALLY_ABORTED);
  const int calls = calls_made ();

  CATCH_CHECK (retire_up_to (100) == NO_ERROR);
  CATCH_CHECK (la_coordinator_store_requested_apply_info () == NO_ERROR);
  CATCH_CHECK (calls_made () == calls);
  CATCH_CHECK (la_Apply_info_store_requested);
}

CATCH_TEST_CASE ("without the thread a failed store is tried again", "[log_applier_apply_info]")
{
  const bool commit_fails = GENERATE (false, true);

  reset (0);
  CATCH_REQUIRE (!la_Apply_info_thread_running);

  fail_next (commit_fails ? 0 : 1, commit_fails ? 1 : 0, ER_LK_UNILATERALLY_ABORTED);
  CATCH_CHECK (retire_up_to (100) == NO_ERROR);
  CATCH_CHECK (la_coordinator_store_requested_apply_info () == NO_ERROR);
  CATCH_CHECK (server.commits_done == 0);
  CATCH_CHECK (server.aborts == 1);

  /* nothing retires in between */
  CATCH_CHECK (la_coordinator_store_requested_apply_info () == NO_ERROR);
  CATCH_CHECK (server.stored_pageid == 100);
  CATCH_CHECK (server.stored_fail_counter == 1);
}

CATCH_TEST_CASE ("without the thread a store that finds the server down stops the main loop",
		 "[log_applier_apply_info]")
{
  reset (0);
  CATCH_REQUIRE (!la_Apply_info_thread_running);

  fail_next (0, 1, ER_NET_SERVER_CRASHED);
  CATCH_CHECK (retire_up_to (100) == NO_ERROR);
  CATCH_CHECK (la_coordinator_store_requested_apply_info () == ER_NET_CANT_CONNECT_SERVER);
}

CATCH_TEST_CASE ("a store the coordinator needs returns its commit error", "[log_applier_apply_info]")
{
  reset (0);
  LSA_COPY (&la_Info.stored_required_lsa, &la_Info.final_lsa);
  la_Info.required_lsa.pageid = 50;
  la_Info.required_lsa.offset = 0;

  /* la_change_state reports no new state after it */
  fail_next (0, 1, ER_LK_UNILATERALLY_ABORTED);
  CATCH_CHECK (la_coordinator_commit_apply_info (false) == ER_LK_UNILATERALLY_ABORTED);
  CATCH_CHECK (server.aborts == 1);
  /* the copied archives a restart from the stored position needs stay */
  CATCH_CHECK (LSA_ISNULL (&la_Info.stored_required_lsa));

  CATCH_CHECK (la_coordinator_commit_apply_info (false) == NO_ERROR);
  CATCH_CHECK (la_Info.stored_required_lsa.pageid == 50);
}

CATCH_TEST_CASE ("the statistics lost with a failed commit are stored again", "[log_applier_apply_info]")
{
  reset (0);
  la_Info.worker_count = 1;
  la_Apply_stat.enabled = true;
  la_Apply_stat.workers[0].applied_task_count = 5;

  /* a final store writes the statistics whatever their interval */
  fail_next (0, 1, ER_LK_UNILATERALLY_ABORTED);
  CATCH_CHECK (la_coordinator_commit_apply_info (true) == ER_LK_UNILATERALLY_ABORTED);
  CATCH_CHECK (server.stored_tasks == -1);

  /* the worker does nothing more, and the statistics interval has not passed */
  CATCH_CHECK (la_coordinator_commit_apply_info (false) == NO_ERROR);
  CATCH_CHECK (server.stored_tasks == 5);
}

/* la_delay_replica keeps the parameters of its first call, so only this case may call it */
CATCH_TEST_CASE ("without the thread a store is tried again while a time bound holds the replica",
		 "[log_applier_apply_info]")
{
  reset (0);
  CATCH_REQUIRE (la_coordinator_initialize_resources () == NO_ERROR);
  prm_set_integer_value (PRM_ID_HA_MODE, HA_MODE_REPLICA);
  prm_set_string_value (PRM_ID_HA_REPLICA_TIME_BOUND, strdup ("2000-01-01 00:00:00"));

  set_applied_up_to (100);
  fail_next (1, 0, ER_LK_OBJECT_TIMEOUT_SIMPLE_MSG);
  /* the hold ends only when the applier is told to stop: once the row is stored, or when it never is */
  std::thread stop ([]
  {
    (void) wait_until ([] { return server.commits_done > 0; });
    la_applier_need_shutdown = true;
  });
  CATCH_CHECK (la_delay_replica (time (NULL)) == ER_INTERRUPTED);
  stop.join ();
  CATCH_CHECK (server.aborts == 1);
  CATCH_CHECK (server.stored_pageid == 100);

  la_applier_need_shutdown = false;
  prm_set_integer_value (PRM_ID_HA_MODE, HA_MODE_OFF);
}

CATCH_TEST_CASE ("a cut file written late, after the skip ended, keeps the cut", "[log_applier_apply_info]")
{
  char dir[] = "/tmp/cut_file_XXXXXX";
  CATCH_REQUIRE (mkdtemp (dir) != NULL);
  const std::string missing_dir = std::string (dir) + "/missing";
  const std::string path = std::string (dir) + "/cut";

  reset (0);
  la_Info.act_log.log_hdr->db_creation = 1000;
  strcpy (la_Info.log_path, dir);
  la_Info.cut_lsa = LOG_LSA (100, 8);
  la_Info.final_lsa = LOG_LSA (200, 16);
  la_Info.cut_done_sent = true;
  la_Info.cut_active_seen = true;
  la_Info.is_skipping_tail = true;

  /* the file cannot be written when the skip ends */
  strcpy (la_Info.cut_path, (missing_dir + "/cut").c_str ());
  la_end_tail_skip ("test");
  CATCH_REQUIRE (la_Info.is_cut_file_dirty);
  CATCH_REQUIRE (LSA_ISNULL (&la_Info.cut_lsa));

  /* the retry of the main loop, once it can be written */
  strcpy (la_Info.cut_path, path.c_str ());
  CATCH_REQUIRE (la_save_cut_file () == NO_ERROR);
  CATCH_REQUIRE (!la_Info.is_cut_file_dirty);

  /* a restarted applier skips the same records again */
  la_read_cut_lsa ();
  CATCH_REQUIRE (la_Info.cut_lsa == LOG_LSA (100, 8));
  CATCH_REQUIRE (la_Info.cut_end_lsa == LOG_LSA (200, 16));
  CATCH_REQUIRE (la_Info.cut_active_seen);

  unlink (path.c_str ());
  rmdir (dir);
}

namespace
{
  /* a source lost while its log was being copied, with a cut kept at 100|8 in the promotion in progress */
  void
  set_lost_source_with_cut (const std::string &path)
  {
    reset (0);
    log_header.db_creation = 1000;
    log_header.ha_server_state = HA_SERVER_STATE_DEAD;
    log_header.ha_file_status = LOG_HA_FILESTAT_ARCHIVED;
    strcpy (la_Info.cut_path, path.c_str ());
    la_Info.cut_lsa = LOG_LSA (100, 8);
    la_Info.cut_epoch.start = 1;
    la_Info.cut_epoch.seq = 1;
    la_Info.verdict.flags = HB_VERDICT_VALID_PROMOTION;
    la_Info.verdict.epoch = la_Info.cut_epoch;
  }
}

CATCH_TEST_CASE ("a new cut that is not kept leaves the retry of the old one", "[log_applier_apply_info]")
{
  set_lost_source_with_cut ("/nonexistent/cut");
  strcpy (la_Info.log_path, "/nonexistent");
  const LOG_LSA new_cut_lsa (200, 16);

  la_Info.is_cut_file_dirty = true;
  CATCH_CHECK (la_write_cut_lsa (&new_cut_lsa) != NO_ERROR);
  CATCH_CHECK (la_Info.cut_lsa == LOG_LSA (100, 8));
  CATCH_CHECK (la_Info.is_cut_file_dirty);

  la_Info.is_cut_file_dirty = false;
  CATCH_CHECK (la_write_cut_lsa (&new_cut_lsa) != NO_ERROR);
  CATCH_CHECK (!la_Info.is_cut_file_dirty);
}

CATCH_TEST_CASE ("a done at a cut is kept until the local server is seen active", "[log_applier_apply_info]")
{
  set_lost_source_with_cut ("/nonexistent/cut");
  la_Info.apply_state = HA_LOG_APPLIER_STATE_DONE;
  la_Info.done_source_state = HA_SERVER_STATE_DEAD;
  la_Info.is_done_at_cut = true;
  la_Info.is_end_of_record = false;

  /* only the connection to the source comes back, before the promotion ends */
  la_Info.act_log.log_hdr->ha_server_state = HA_SERVER_STATE_ACTIVE;
  CATCH_CHECK (!la_needs_recovering (la_Info.act_log.log_hdr));
  CATCH_CHECK (la_change_state () == NO_ERROR);
  CATCH_CHECK (la_Info.apply_state == HA_LOG_APPLIER_STATE_DONE);

  /* its log is copied up to the eof, and the end the cut was made at is still kept */
  la_Info.act_log.log_hdr->ha_file_status = LOG_HA_FILESTAT_SYNCHRONIZED;
  la_Info.is_end_of_record = true;
  CATCH_CHECK (la_change_state () == NO_ERROR);
  CATCH_CHECK (la_Info.apply_state == HA_LOG_APPLIER_STATE_DONE);
  CATCH_CHECK (server.applier_state == HA_LOG_APPLIER_STATE_NA);

  /* once it is seen active, the done is stale */
  la_Info.cut_active_seen = true;
  CATCH_CHECK (la_needs_recovering (la_Info.act_log.log_hdr));
}

CATCH_TEST_CASE ("the received log is the end only in a promotion from a lost source", "[log_applier_apply_info]")
{
  set_lost_source_with_cut ("/nonexistent/cut");

  la_Info.is_failing_over = false;
  CATCH_CHECK (!la_is_received_log_end (la_Info.act_log.log_hdr));
  la_Info.is_failing_over = true;
  CATCH_CHECK (la_is_received_log_end (la_Info.act_log.log_hdr));
  la_Info.act_log.log_hdr->ha_file_status = LOG_HA_FILESTAT_SYNCHRONIZED;
  CATCH_CHECK (!la_is_received_log_end (la_Info.act_log.log_hdr));
  la_Info.act_log.log_hdr->ha_file_status = LOG_HA_FILESTAT_ARCHIVED;
  la_Info.act_log.log_hdr->ha_server_state = HA_SERVER_STATE_ACTIVE;
  CATCH_CHECK (!la_is_received_log_end (la_Info.act_log.log_hdr));
}

CATCH_TEST_CASE ("a restarted applier reports done again at the cut", "[log_applier_apply_info]")
{
  set_lost_source_with_cut ("/nonexistent/cut");
  la_Info.apply_state = HA_LOG_APPLIER_STATE_RECOVERING;

  la_Info.is_source_lost = true;
  la_Info.is_verdict_fresh = true;
  la_Info.local_server_state = HA_SERVER_STATE_TO_BE_ACTIVE;

  auto check_not_reported = []
  {
    CATCH_CHECK (la_report_cut_done_again () == NO_ERROR);
    CATCH_CHECK (server.applier_state == HA_LOG_APPLIER_STATE_NA);
    CATCH_CHECK (la_Info.apply_state == HA_LOG_APPLIER_STATE_RECOVERING);
  };

  /* the source is active in its copied log */
  la_Info.act_log.log_hdr->ha_server_state = HA_SERVER_STATE_ACTIVE;
  check_not_reported ();
  la_Info.act_log.log_hdr->ha_server_state = HA_SERVER_STATE_STANDBY;

  la_Info.is_verdict_fresh = false;
  check_not_reported ();
  la_Info.is_verdict_fresh = true;

  /* the local server left to-be-active since it was last asked */
  server.ha_state = HA_SERVER_STATE_STANDBY;
  check_not_reported ();

  server.ha_state = HA_SERVER_STATE_TO_BE_ACTIVE;
  la_Info.local_server_state = HA_SERVER_STATE_TO_BE_ACTIVE;
  CATCH_CHECK (la_report_cut_done_again () == NO_ERROR);
  CATCH_CHECK (server.applier_state == HA_LOG_APPLIER_STATE_DONE);
  CATCH_CHECK (la_Info.apply_state == HA_LOG_APPLIER_STATE_DONE);
  CATCH_CHECK (la_Info.is_done_at_cut);

  /* it is stale once the local server is active: log was copied past the cut */
  la_Info.act_log.log_hdr->eof_lsa.store (LOG_LSA (120, 8));
  CATCH_CHECK (!la_needs_recovering (la_Info.act_log.log_hdr));
  la_Info.cut_active_seen = true;
  CATCH_CHECK (la_needs_recovering (la_Info.act_log.log_hdr));
}

CATCH_TEST_CASE ("the skip past a cut goes on over a promotion of the source up to its restart",
		 "[log_applier_apply_info]")
{
  set_lost_source_with_cut ("/nonexistent/cut");
  strcpy (la_Info.log_path, "/nonexistent");
  la_Info.cut_active_seen = true;
  la_Info.is_skipping_tail = true;
  la_Info.final_lsa = LOG_LSA (100, 64);

  alignas (LOG_PAGE) char area[IO_MAX_PAGE_SIZE] = { 0 };
  LOG_PAGE *page = (LOG_PAGE *) area;
  page->hdr.logical_pageid = 100;
  LOG_RECORD_HEADER *lrec = LOG_GET_LOG_RECORD_HEADER (page, &la_Info.final_lsa);
  LOG_REC_HA_SERVER_STATE *state = (LOG_REC_HA_SERVER_STATE *) (lrec + 1);
  lrec->type = LOG_DUMMY_HA_SERVER_STATE;
  lrec->forw_lsa = LOG_LSA (100, 256);

  /* the source was promoted before it was lost, and the record of it was not received */
  const int server_states[] = { HA_SERVER_STATE_TO_BE_ACTIVE, HA_SERVER_STATE_ACTIVE, HA_SERVER_STATE_TO_BE_STANDBY };
  for (int server_state : server_states)
    {
      state->state = server_state;
      CATCH_CHECK (la_skip_tail_record (lrec, page) == LA_TAIL_SKIP);
      CATCH_CHECK (la_Info.is_skipping_tail);
    }

  lrec->type = LOG_DUMMY_CRASH_RECOVERY;
  CATCH_CHECK (la_skip_tail_record (lrec, page) == LA_TAIL_APPLY);
  CATCH_CHECK (!la_Info.is_skipping_tail);
}

CATCH_TEST_CASE ("a restart the source had told before the cut does not end the skip", "[log_applier_apply_info]")
{
  char dir[] = "/tmp/cut_file_XXXXXX";
  CATCH_REQUIRE (mkdtemp (dir) != NULL);
  const std::string path = std::string (dir) + "/cut";

  set_lost_source_with_cut (path);
  strcpy (la_Info.log_path, dir);
  la_Info.act_log.log_hdr->eof_lsa.store (LOG_LSA (100, 512));
  const LOG_LSA cut_lsa (100, 8);
  CATCH_REQUIRE (la_write_cut_lsa (&cut_lsa) == NO_ERROR);
  la_Info.cut_active_seen = true;
  CATCH_REQUIRE (la_save_cut_file () == NO_ERROR);

  /* the source comes back and its eof moves, then the applier restarts: the eof at the cut is still known */
  la_Info.act_log.log_hdr->eof_lsa.store (LOG_LSA (300, 8));
  la_read_cut_lsa ();
  CATCH_REQUIRE (la_Info.cut_lsa == cut_lsa);
  la_Info.is_skipping_tail = true;

  alignas (LOG_PAGE) char area[IO_MAX_PAGE_SIZE] = { 0 };
  LOG_PAGE *page = (LOG_PAGE *) area;
  page->hdr.logical_pageid = 100;

  const auto skip_record = [&] (int offset, LOG_RECTYPE type)
  {
    la_Info.final_lsa = LOG_LSA (100, offset);
    LOG_RECORD_HEADER *lrec = LOG_GET_LOG_RECORD_HEADER (page, &la_Info.final_lsa);
    lrec->type = type;
    lrec->forw_lsa = LOG_LSA (100, offset + 128);
    ((LOG_REC_HA_SERVER_STATE *) (lrec + 1))->state = HA_SERVER_STATE_STANDBY;
    return la_skip_tail_record (lrec, page);
  };

  CATCH_CHECK (skip_record (64, LOG_DUMMY_CRASH_RECOVERY) == LA_TAIL_SKIP);
  CATCH_CHECK (la_Info.is_skipping_tail);
  la_Info.is_skipping_tail = true;
  CATCH_CHECK (skip_record (256, LOG_DUMMY_HA_SERVER_STATE) == LA_TAIL_SKIP);
  CATCH_CHECK (la_Info.is_skipping_tail);

  /* the restart after it was lost, at the eof it had told */
  CATCH_CHECK (skip_record (512, LOG_DUMMY_CRASH_RECOVERY) == LA_TAIL_APPLY);
  CATCH_CHECK (!la_Info.is_skipping_tail);

  unlink (path.c_str ());
  rmdir (dir);
}

CATCH_TEST_CASE ("the skip ends at the end of the log of a source that is standby", "[log_applier_apply_info]")
{
  set_lost_source_with_cut ("/nonexistent/cut");
  strcpy (la_Info.log_path, "/nonexistent");
  la_Info.cut_active_seen = true;
  la_Info.is_skipping_tail = true;
  la_Info.is_verdict_fresh = true;
  la_Info.final_lsa = LOG_LSA (100, 64);
  la_Info.act_log.log_hdr->eof_lsa.store (LOG_LSA (100, 64));
  la_Info.act_log.log_hdr->ha_server_state = HA_SERVER_STATE_STANDBY;

  alignas (LOG_PAGE) char area[IO_MAX_PAGE_SIZE] = { 0 };
  LOG_PAGE *page = (LOG_PAGE *) area;
  page->hdr.logical_pageid = 100;
  LOG_RECORD_HEADER *lrec = LOG_GET_LOG_RECORD_HEADER (page, &la_Info.final_lsa);
  lrec->type = LOG_END_OF_LOG;

  /* more of its log is still to come */
  CATCH_CHECK (la_skip_tail_record (lrec, page) == LA_TAIL_APPLY);
  CATCH_CHECK (la_Info.is_skipping_tail);

  /* a split-brain does not end as a skip */
  la_Info.act_log.log_hdr->ha_file_status = LOG_HA_FILESTAT_SYNCHRONIZED;
  la_Info.verdict.flags = HB_VERDICT_VALID_PROMOTION | HB_VERDICT_OTHER_MASTER_HEARD;
  CATCH_CHECK (la_skip_tail_record (lrec, page) == LA_TAIL_APPLY);
  CATCH_CHECK (la_Info.is_skipping_tail);

  la_Info.verdict.flags = HB_VERDICT_VALID_PROMOTION;
  CATCH_CHECK (la_skip_tail_record (lrec, page) == LA_TAIL_APPLY);
  CATCH_CHECK (!la_Info.is_skipping_tail);
  CATCH_CHECK (la_Info.cut_end_lsa == LOG_LSA (100, 64));
}

CATCH_TEST_CASE ("a skip that ends while the source is active asks to rebuild this node", "[log_applier_apply_info]")
{
  alignas (LOG_PAGE) char area[IO_MAX_PAGE_SIZE] = { 0 };
  LOG_PAGE *page = (LOG_PAGE *) area;
  page->hdr.logical_pageid = 100;

  static int num_errors;	/* logged as errors, not as notifications */

  /* how many errors the skip that ends at the given record of the source logs */
  const auto count_errors = [&] (LOG_RECTYPE type, int server_state, bool is_skipped_again)
  {
    /* the cut file can be written, so that a failure to write it is not the error counted */
    char path[] = "/tmp/cut_file_XXXXXX";
    int fd = mkstemp (path);
    CATCH_REQUIRE (fd >= 0);
    close (fd);
    set_lost_source_with_cut (path);
    la_Info.cut_active_seen = true;
    la_Info.is_skipping_tail = true;
    la_Info.final_lsa = LOG_LSA (100, 64);
    if (is_skipped_again)
      {
	la_Info.cut_end_lsa = la_Info.final_lsa;
      }
    strcpy (la_Info.log_path, "/tmp");
    la_Info.act_log.log_hdr->ha_server_state = server_state;

    LOG_RECORD_HEADER *lrec = LOG_GET_LOG_RECORD_HEADER (page, &la_Info.final_lsa);
    lrec->type = type;
    lrec->forw_lsa = LOG_LSA (100, 256);
    ((LOG_REC_HA_SERVER_STATE *) (lrec + 1))->state = HA_SERVER_STATE_STANDBY;
    num_errors = 0;
    er_log_handler_t old_handler = er_register_log_handler ([] (unsigned int)
    {
      num_errors += er_get_severity () == ER_ERROR_SEVERITY && er_errid () == ER_HA_GENERIC_ERROR ? 1 : 0;
    });
    CATCH_CHECK (la_skip_tail_record (lrec, page) == LA_TAIL_APPLY);
    (void) er_register_log_handler (old_handler);
    CATCH_CHECK (!la_Info.is_skipping_tail);
    unlink (path);
    return num_errors;
  };

  const LOG_RECTYPE end_types[] = { LOG_DUMMY_CRASH_RECOVERY, LOG_DUMMY_HA_SERVER_STATE };
  for (LOG_RECTYPE type : end_types)
    {
      CATCH_CHECK (count_errors (type, HA_SERVER_STATE_ACTIVE, false) == 1);
      CATCH_CHECK (count_errors (type, HA_SERVER_STATE_TO_BE_ACTIVE, false) == 1);
      CATCH_CHECK (count_errors (type, HA_SERVER_STATE_TO_BE_STANDBY, false) == 1);
      CATCH_CHECK (count_errors (type, HA_SERVER_STATE_STANDBY, false) == 0);
      CATCH_CHECK (count_errors (type, HA_SERVER_STATE_DEAD, false) == 0);
      CATCH_CHECK (count_errors (type, HA_SERVER_STATE_ACTIVE, true) == 0);
    }
}

CATCH_TEST_CASE ("a lost source that is heard again is not cut anew", "[log_applier_apply_info]")
{
  set_lost_source_with_cut ("/nonexistent/cut");
  const LOG_LSA kept_cut_lsa = la_Info.cut_lsa;
  LSA_SET_NULL (&la_Info.cut_lsa);
  server.ha_state = HA_SERVER_STATE_TO_BE_ACTIVE;

  const auto is_failing_over = [] (bool is_heard)
  {
    HB_HA_VERDICT_NODE node;
    memset (&node, 0, sizeof (node));
    node.flags = HB_VERDICT_NODE_SOURCE_LOST | (is_heard ? 0 : HB_VERDICT_NODE_GONE);
    node.wait_reason = HB_WAIT_NONE;
    la_Info.is_verdict_fresh = true;
    la_read_verdict_node (&node);
    la_Info.local_server_state = HA_SERVER_STATE_TO_BE_ACTIVE;
    la_check_lost_source (la_Info.act_log.log_hdr);
    return la_Info.is_failing_over;
  };

  CATCH_CHECK (is_failing_over (false));
  /* the node came back and its server is still recovering */
  CATCH_CHECK (!is_failing_over (true));
  CATCH_CHECK (la_Info.last_wait_reason == HB_WAIT_NOT_ELAPSED);
  /* and it is lost again */
  CATCH_CHECK (is_failing_over (false));

  /* what arrives past a cut that has not ended is not applied: it does not wait, before the local server is seen
   * active, after that, and in a later promotion */
  la_Info.cut_lsa = kept_cut_lsa;
  CATCH_CHECK (is_failing_over (true));
  la_Info.cut_active_seen = true;
  CATCH_CHECK (is_failing_over (true));
  la_Info.verdict.epoch.seq++;
  CATCH_CHECK (is_failing_over (true));

  /* the skip ended: the log that arrives is applied */
  la_Info.cut_end_lsa = LOG_LSA (200, 16);
  CATCH_CHECK (!is_failing_over (true));
}

CATCH_TEST_CASE ("the notice of a forced promotion tells what becomes of the log not received",
		 "[log_applier_apply_info]")
{
  const auto tells = [] (const char *words)
  {
    return strstr (la_forced_active_tail_notice (), words) != NULL;
  };

  /* a restarted applier: the local server was not seen active since the cut */
  set_lost_source_with_cut ("/nonexistent/cut");
  CATCH_CHECK (tells ("is not applied if the source comes back"));

  la_Info.is_tail_halted = true;
  CATCH_CHECK (tells ("neither applied nor skipped"));
  la_Info.is_tail_halted = false;

  /* a skip that ended, and no cut */
  la_Info.cut_end_lsa = LOG_LSA (200, 16);
  CATCH_CHECK (tells ("is applied if the source comes back"));
  LSA_SET_NULL (&la_Info.cut_lsa);
  LSA_SET_NULL (&la_Info.cut_end_lsa);
  CATCH_CHECK (tells ("is applied if the source comes back"));
}
