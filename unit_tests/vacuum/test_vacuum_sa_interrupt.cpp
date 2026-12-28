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

#define CHECK(cond) \
  do \
    { \
      if (!(cond)) \
	{ \
	  fprintf (stderr, "%s:%d: FAIL: %s (er_errid = %d)\n", __FILE__, __LINE__, #cond, er_errid ()); \
	  exit (1); \
	} \
    } \
  while (0)

static VACUUM_LOG_BLOCKID
current_log_blockid ()
{
  return vacuum_get_log_blockid (log_Gl.prior_info.prior_lsa.pageid);
}

/* only a vacuum that ran to its end resets this header field */
static bool
is_vacuum_complete ()
{
  return LSA_ISNULL (&log_Gl.hdr.mvcc_op_log_lsa);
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

  CHECK (tdes != NULL);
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
  CHECK (db_commit_transaction () == NO_ERROR);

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

int
main (int argc, char **argv)
{
  CHECK (argc == 2);

  /* a client type that skips the boot vacuum is a normal client and would start the PL server */
  setenv ("CUBRID_STORED_PROCEDURE", "no", 1);
  er_init ("./test_vacuum_sa_interrupt_log", ER_NEVER_EXIT);
  db_set_client_type (DB_CLIENT_TYPE_SKIP_VACUUM_ADMIN_CSQL);
  CHECK (db_restart ("unit_test", TRUE, argv[1]) == NO_ERROR);

  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();

  leave_vacuum_work (thread_p, 3);
  CHECK (!is_vacuum_complete ());

  db_set_interrupt (1);
  CHECK (execute_vacuum () == ER_INTERRUPTED);
  CHECK (er_errid () == ER_INTERRUPTED);
  CHECK (!is_vacuum_complete ());
  /* vacuum turns the interrupt checks off while it runs; the rest of the session needs them back */
  CHECK (logtb_get_check_interrupt (thread_p));
  CHECK (db_abort_transaction () == NO_ERROR);

  /* the interrupt was consumed and the blocks were kept: the same session can finish the vacuum */
  er_clear ();
  CHECK (execute_vacuum () == NO_ERROR);
  CHECK (is_vacuum_complete ());
  CHECK (logtb_get_check_interrupt (thread_p));

  CHECK (db_shutdown () == NO_ERROR);
  printf ("test_vacuum_sa_interrupt passed\n");
  return 0;
}
