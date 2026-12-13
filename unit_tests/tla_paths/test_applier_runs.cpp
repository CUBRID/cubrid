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

// A server runs an applier for every HA peer, each in its own thread: what the applylogdb process kept in its
// functions' statics is the applier's run (#712). Two appliers' runs take turns here, through the functions of
// log_applier.c, and each sees only its own.

#include "model_path.hpp"

#include "file_io.h"
#include "log_storage.hpp"

#include "gtest/gtest.h"

#include <filesystem>
#include <fstream>
#include <vector>

namespace fs = std::filesystem;

// log_applier.c, under CUBRID_UNIT_TEST_ENABLED: an applier's run, and its functions called inside that run
extern void *bridge_la_run_new (const char *log_path, const char *prefix_name, int log_pagesize);
extern void bridge_la_run_delete (void *run);
extern int bridge_la_get_range_of_archive (void *run, int arv_log_num, LOG_PAGEID * fpageid, int *npages);
extern int bridge_la_num_delay_history (void);
extern void bridge_la_adaptive_time_commit_interval (void *run, time_t log_record_time, int *interval, int *delay_hist);

namespace
{
  const int ARCHIVE_PAGESIZE = 4096;

  // the first page of an archive of the copied log, its header naming the pages the archive holds
  std::string write_archive (const fs::path &dir, const std::string &prefix, LOG_PAGEID fpageid, int npages)
  {
    fs::create_directories (dir);
    char name[PATH_MAX];
    fileio_make_log_archive_name (name, dir.string ().c_str (), prefix.c_str (), 0);
    std::vector<char> page (ARCHIVE_PAGESIZE, 0);
    LOG_ARV_HEADER *header = (LOG_ARV_HEADER *) ((LOG_PAGE *) page.data ())->area;
    header->arv_num = 0;
    header->fpageid = fpageid;
    header->npages = npages;
    std::ofstream (name, std::ios::binary).write (page.data (), page.size ());
    return name;
  }
}

// Two appliers of one server look up their peers' archives at once: each reads its archive's header into a page and
// then takes the range from it. Applier a has read its header when applier b reads and takes its own; a then takes
// the range of its own archive (B-4: one process-wide page served both).
TEST (ApplierRuns, ArchiveHeaderOfEachApplier)
{
  const fs::path dir = fs::path (APPLIER_RUNS_DIR) / "archives";
  fs::remove_all (dir);
  write_archive (dir / "a", "peera", 100, 10);
  write_archive (dir / "b", "peerb", 200, 20);
  void *run_a = bridge_la_run_new ((dir / "a").string ().c_str (), "peera", ARCHIVE_PAGESIZE);
  void *run_b = bridge_la_run_new ((dir / "b").string ().c_str (), "peerb", ARCHIVE_PAGESIZE);
  LOG_PAGEID first_a = -1, first_b = -1;
  int pages_a = -1, pages_b = -1, error_a = -1, error_b = -1;
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    s.install ({"la.arv."});
    model_path::actor a ("a"), b ("b");
    ASSERT_EQ (a.post ([&] { error_a = bridge_la_get_range_of_archive (run_a, 0, &first_a, &pages_a); }),
	       "la.arv.range.read");
    ASSERT_EQ (b.post ([&] { error_b = bridge_la_get_range_of_archive (run_b, 0, &first_b, &pages_b); }),
	       "la.arv.range.read");
    ASSERT_EQ (s.advance ("b"), model_path::scheduler::IDLE);
    ASSERT_EQ (s.advance ("a"), model_path::scheduler::IDLE);
    s.uninstall ();
  }
  bridge_la_run_delete (run_a);
  bridge_la_run_delete (run_b);
  EXPECT_EQ (error_a, NO_ERROR);
  EXPECT_EQ (error_b, NO_ERROR);
  EXPECT_EQ (first_a, 100) << "applier a took the range of b's archive";
  EXPECT_EQ (pages_a, 10);
  EXPECT_EQ (first_b, 200);
  EXPECT_EQ (pages_b, 20);
  fs::remove_all (dir);
}

// Two appliers adjust their commit intervals in turn: each writes its delay history from its first entry on (B-5:
// one process-wide index moved through both histories).
TEST (ApplierRuns, DelayHistoryOfEachApplier)
{
  const int n = bridge_la_num_delay_history ();
  void *run_a = bridge_la_run_new (APPLIER_RUNS_DIR, "peera", ARCHIVE_PAGESIZE);
  void *run_b = bridge_la_run_new (APPLIER_RUNS_DIR, "peerb", ARCHIVE_PAGESIZE);
  std::vector<int> history_a (n, -1), history_b (n, -1);
  int interval_a = 1000, interval_b = 1000;
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    s.install ({"la.none."});
    model_path::actor a ("a"), b ("b");
    const auto adjust = [] (void *run, int *interval, std::vector<int> &history)
    {
      bridge_la_adaptive_time_commit_interval (run, time (NULL) - 3, interval, history.data ());
    };
    ASSERT_EQ (a.post ([&] { adjust (run_a, &interval_a, history_a); }), model_path::scheduler::IDLE);
    ASSERT_EQ (b.post ([&] { adjust (run_b, &interval_b, history_b); }), model_path::scheduler::IDLE);
    ASSERT_EQ (a.post ([&] { adjust (run_a, &interval_a, history_a); }), model_path::scheduler::IDLE);
    s.uninstall ();
  }
  bridge_la_run_delete (run_a);
  bridge_la_run_delete (run_b);
  EXPECT_GE (history_a[0], 0);
  EXPECT_GE (history_a[1], 0);
  EXPECT_EQ (history_a[2], -1);
  EXPECT_GE (history_b[0], 0) << "applier b wrote its history where a's index had moved";
  EXPECT_EQ (history_b[1], -1);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  return RUN_ALL_TESTS ();
}
