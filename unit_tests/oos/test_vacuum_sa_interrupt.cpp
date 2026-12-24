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
 * test_vacuum_sa_interrupt.cpp - an interrupted stand-alone VACUUM statement must fail (CBRD-28428)
 *
 * xvacuum checks for an interrupt before every log block. It used to leave its loop there with NO_ERROR, so
 * csql -S --skip-vacuum reported success for a VACUUM that Ctrl-C had stopped. The interrupt flag is raised here
 * before the statement runs, so the check of the first block always takes it; no signal or timing is involved.
 *
 * The database is booted as csql -S --skip-vacuum boots it, because the vacuum of a normal stand-alone boot leaves
 * the statement nothing to do. Stand-alone DML is not MVCC and gives vacuum no work either, so the test appends the
 * LOB file notifications that a server would have logged. The files do not exist; vacuum ignores that.
 */

#include "gtest/gtest.h"

#include <cstdio>
#include <cstdlib>

#include "db.h"
#include "db_client_type.hpp"
#include "dbi.h"
#include "error_manager.h"
#include "log_impl.h"
#include "log_manager.h"
#include "object_representation.h"
#include "recovery.h"
#include "thread_manager.hpp"
#include "vacuum.h"

static const char *const TEST_DB_NAME = "vacintrdb";

class SkipVacuumEnv : public ::testing::Environment
{
  public:
    void SetUp () override
    {
      er_init ("./test_vacuum_sa_interrupt_log", ER_NEVER_EXIT);
      db_set_client_type (DB_CLIENT_TYPE_SKIP_VACUUM_ADMIN_CSQL);
      int err = db_restart ("unit_test", TRUE, TEST_DB_NAME);
      if (err != NO_ERROR)
	{
	  fprintf (stderr, "db_restart failed with error %d: %s\n", err, er_msg ());
	  abort ();
	}
    }

    void TearDown () override
    {
      EXPECT_EQ (NO_ERROR, db_shutdown ());
    }
};

static VACUUM_LOG_BLOCKID
current_log_blockid ()
{
  return vacuum_get_log_blockid (log_Gl.prior_info.prior_lsa.load ().pageid);
}

/* logs one vacuum notification in each of n_blocks log blocks and fills the log up to the next block */
static void
leave_vacuum_work (THREAD_ENTRY *thread_p, int n_blocks)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  char buffer[128];
  char *data = PTR_ALIGN (buffer, INT_ALIGNMENT);
  const char *uri = "file:/nonexistent/cbrd_28428";
  int length = or_packed_string_length (uri, NULL);
  LOG_DATA_ADDR addr;

  addr.vfid = NULL;
  addr.pgptr = NULL;
  addr.offset = -1;
  (void) or_pack_string (data, uri);

  ASSERT_NE (nullptr, tdes);
  tdes->mvccinfo.id = log_Gl.mvcc_table.get_new_mvccid ();
  for (int i = 0; i < n_blocks; i++)
    {
      VACUUM_LOG_BLOCKID blockid = current_log_blockid ();

      log_append_undo_data (thread_p, RVES_NOTIFY_VACUUM, &addr, length, data);
      while (current_log_blockid () == blockid)
	{
	  log_append_empty_record (thread_p, LOG_DUMMY_GENERIC, NULL);
	}
    }
  ASSERT_EQ (NO_ERROR, db_commit_transaction ());

  /* vacuum boot does this; repeat it, because the MVCCID was assigned after the boot */
  (void) log_Gl.mvcc_table.update_global_oldest_visible ();
}

static int
execute_vacuum ()
{
  DB_QUERY_RESULT *result = NULL;
  DB_QUERY_ERROR query_error;
  int rc = db_compile_and_execute_local ("VACUUM", &result, &query_error);

  if (result != NULL)
    {
      db_query_end (result);
    }
  return rc;
}

TEST (VacuumSaInterrupt, InterruptedStatementFailsAndNextOneCompletes)
{
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();

  ASSERT_NO_FATAL_FAILURE (leave_vacuum_work (thread_p, 3));
  ASSERT_FALSE (vacuum_sa_is_complete ());

  db_set_interrupt (1);
  EXPECT_EQ (ER_INTERRUPTED, execute_vacuum ());
  EXPECT_EQ (ER_INTERRUPTED, er_errid ());
  EXPECT_FALSE (vacuum_sa_is_complete ());
  /* vacuum turns the interrupt checks off while it runs; the rest of the session needs them back */
  EXPECT_TRUE (logtb_get_check_interrupt (thread_p));
  EXPECT_EQ (NO_ERROR, db_abort_transaction ());

  /* the interrupt was consumed and the blocks were kept: the same session can finish the vacuum */
  er_clear ();
  EXPECT_EQ (NO_ERROR, execute_vacuum ()) << er_msg ();
  EXPECT_TRUE (vacuum_sa_is_complete ());
  EXPECT_TRUE (logtb_get_check_interrupt (thread_p));
}

int
main (int argc, char **argv)
{
  /* a client type that skips the boot vacuum is a normal client and would start the PL server */
  setenv ("CUBRID_STORED_PROCEDURE", "no", 1);

  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new SkipVacuumEnv);
  return RUN_ALL_TESTS ();
}
