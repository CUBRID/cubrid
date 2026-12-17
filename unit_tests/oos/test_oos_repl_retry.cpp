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
 * CBRD-28560: the OOS row state of applylogdb when an item of a row with OOS values fails, on an apply worker
 * (CBRD-27508). An item applied again (retry) must see the state it saw; a skipped item must take back the OOS objects
 * of its row and their recdes, and a skipped OOS item must take the rest of its row with it.
 * No database is connected: db_find_class () fails, and so does each item. The bridges skip the item themselves;
 * the choice la_apply_repl_log () makes between retry and skip is not run here.
 */

#include "gtest/gtest.h"

#include "class_object.h"
#include "client_session_context.hpp"
#include "dbtype.h"
#include "error_manager.h"
#include "language_support.h"
#include "locator_cl.h"
#include "object_domain.h"
#include "recovery.h"
#include "thread_manager.hpp"

#include <vector>

extern void *bridge_la_run_new (const char *log_path, const char *prefix_name, int log_pagesize);
extern void bridge_la_run_set (void *run);
extern void bridge_la_run_delete (void *run);
extern int bridge_la_init (int page_size, int num_recdes);
extern void bridge_la_final ();
extern void bridge_la_set_row_state (bool need_oos_rebuild, bool row_failed, int unpaired_count, bool pending_flush,
				     unsigned long insert_counter);
extern void bridge_la_get_row_state (bool *need_oos_rebuild, bool *row_failed, int *unpaired_count,
				     bool *pending_flush, unsigned long *insert_counter);
extern int bridge_la_fail_repl_item (int item_type, bool skip);
extern bool bridge_la_skip_rest_of_oos_row (int item_type);
extern RECDES *bridge_la_assign_recdes_from_pool ();
extern void bridge_la_get_recdes_pool (int *in_use, int *overflow_count);

namespace
{
  const int page_size = 16 * 1024;
  const int pool_size = 200;	/* LA_MAX_UNFLUSHED_REPL_ITEMS */

  struct row_state
  {
    bool need_oos_rebuild;
    bool row_failed;
    int unpaired_count;
    bool pending_flush;
    unsigned long insert_counter;
  };

  row_state get_row_state ()
  {
    row_state r;
    bridge_la_get_row_state (&r.need_oos_rebuild, &r.row_failed, &r.unpaired_count, &r.pending_flush,
			     &r.insert_counter);
    return r;
  }

  struct pool_state
  {
    int in_use;
    int overflow_count;
  };

  pool_state get_pool ()
  {
    pool_state p;
    bridge_la_get_recdes_pool (&p.in_use, &p.overflow_count);
    return p;
  }

  class oos_repl_retry : public ::testing::Test
  {
    protected:
      void SetUp () override
      {
	static bool thread_ready = false;
	if (!thread_ready)
	  {
	    /* the applier is a thread group of the server: its code runs on a thread entry and in a run of its own */
	    THREAD_ENTRY *thread_p = NULL;
	    cubthread::initialize (thread_p);
	    /* the repl objects of the client half are a session's: this thread's session, as a worker's */
	    csc_activate (new client_session_context ());
	    thread_ready = true;
	  }
	m_run = bridge_la_run_new ("", "", 4096);
	bridge_la_run_set (m_run);
	__gv_loc_repl.ws_clear_all_repl_objs ();
	ASSERT_EQ (bridge_la_init (page_size, pool_size), NO_ERROR);
	er_clear ();
      }

      void TearDown () override
      {
	__gv_loc_repl.ws_clear_all_repl_objs ();
	bridge_la_final ();
	bridge_la_run_set (NULL);
	bridge_la_run_delete (m_run);
      }

      void *m_run = NULL;

      /* a worker whose record pool holds num_recdes buffers */
      void reset_pool (int num_recdes)
      {
	bridge_la_final ();
	ASSERT_EQ (bridge_la_init (page_size, num_recdes), NO_ERROR);
      }

      /* an unflushed repl object, as la_repl_add_object () adds it */
      void add_repl_obj (int operation, RECDES *recdes = NULL)
      {
	OID class_oid = { 1, 1, 0 };
	char pkey[] = "pkey";
	char metadata[] = "";

	ASSERT_EQ (__gv_loc_repl.ws_add_to_repl_obj_list (&class_oid, pkey, sizeof (pkey), metadata, 0, recdes, operation,
		   false, NULL, 0, false), NO_ERROR);
      }

      /* the operations of the unflushed repl objects, which are freed */
      std::vector<int> take_repl_ops ()
      {
	std::vector<int> ops;
	WS_REPL_OBJ *obj;

	while ((obj = __gv_loc_repl.ws_get_repl_obj_from_list ()) != NULL)
	  {
	    ops.push_back (obj->operation);
	    __gv_loc_repl.ws_free_repl_obj (obj);
	  }
	return ops;
      }
  };
}

/* the multi-chunk mark stays, so the retry rebuilds the whole value instead of reading its tail chunk */
TEST_F (oos_repl_retry, FailedOosInsertKeepsTheMultiChunkMarkForTheRetry)
{
  add_repl_obj (LC_FLUSH_INSERT_OOS);
  bridge_la_set_row_state (true, false, 1, true, 1);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_OOS_INSERT, false), NO_ERROR);
  row_state r = get_row_state ();
  EXPECT_TRUE (r.need_oos_rebuild);
  EXPECT_TRUE (r.pending_flush);
  EXPECT_EQ (r.unpaired_count, 1);

  /* the retry fails the same way and still keeps it */
  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_OOS_INSERT, false), NO_ERROR);
  EXPECT_TRUE (get_row_state ().need_oos_rebuild);
}

/* the OOS objects of the row stay pending, so no flush sends them before the item applied again */
TEST_F (oos_repl_retry, FailedItemsOfARowKeepItsOosObjectsPending)
{
  const int failing_items[] = { RVREPL_OOS_INSERT, RVREPL_OOS_REUSE, RVREPL_DATA_INSERT };

  for (int item_type : failing_items)
    {
      __gv_loc_repl.ws_clear_all_repl_objs ();
      add_repl_obj (LC_FLUSH_INSERT_OOS);
      bridge_la_set_row_state (false, false, 1, true, 1);
      EXPECT_NE (bridge_la_fail_repl_item (item_type, false), NO_ERROR) << item_type;

      row_state r = get_row_state ();
      EXPECT_TRUE (r.pending_flush) << item_type;
      EXPECT_EQ (r.unpaired_count, 1) << item_type;
      EXPECT_FALSE (r.row_failed) << item_type;
      EXPECT_EQ (take_repl_ops (), (std::vector<int> { LC_FLUSH_INSERT_OOS })) << item_type;
    }
}

/* a misplaced OOS item fails with an error of its own, by which la_apply_repl_log () chooses retry or skip, and keeps
 * the mark, so that the item applied again fails the same way */
TEST_F (oos_repl_retry, MisplacedOosItemsSetTheirError)
{
  const int misplaced_after_mark[] = { RVREPL_OOS_REUSE, RVREPL_DUMMY_OOS_RECORD };

  for (int item_type : misplaced_after_mark)
    {
      bridge_la_set_row_state (true, false, 0, false, 0);
      er_clear ();

      EXPECT_EQ (bridge_la_fail_repl_item (item_type, false), ER_HA_GENERIC_ERROR) << item_type;
      EXPECT_EQ (er_errid (), ER_HA_GENERIC_ERROR) << item_type;
      EXPECT_TRUE (get_row_state ().need_oos_rebuild) << item_type;
    }
}

/* the OOS objects of a skipped heap record are not flushed with the objects of the next rows */
TEST_F (oos_repl_retry, SkippedHeapRecordTakesBackTheOosObjectsOfItsRow)
{
  add_repl_obj (LC_FLUSH_INSERT);	/* a previous row */
  add_repl_obj (LC_FLUSH_INSERT_OOS);
  add_repl_obj (LC_FLUSH_REUSE_OOS);
  add_repl_obj (LC_FLUSH_INSERT_OOS);
  bridge_la_set_row_state (false, false, 3, true, 3);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_DATA_INSERT, true), NO_ERROR);

  row_state r = get_row_state ();
  EXPECT_FALSE (r.pending_flush);
  EXPECT_EQ (r.unpaired_count, 0);
  EXPECT_EQ (r.insert_counter, 1UL);
  EXPECT_FALSE (r.row_failed);

  /* the next row goes after the previous one */
  add_repl_obj (LC_FLUSH_DELETE);
  EXPECT_EQ (take_repl_ops (), (std::vector<int> { LC_FLUSH_INSERT, LC_FLUSH_DELETE }));
}

TEST_F (oos_repl_retry, SkippedDeleteTakesBackTheOosObjectsBeforeIt)
{
  add_repl_obj (LC_FLUSH_INSERT_OOS);
  add_repl_obj (LC_FLUSH_INSERT_OOS);
  bridge_la_set_row_state (false, false, 2, true, 2);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_DATA_DELETE, true), NO_ERROR);

  row_state r = get_row_state ();
  EXPECT_FALSE (r.pending_flush);
  EXPECT_EQ (r.unpaired_count, 0);
  EXPECT_EQ (r.insert_counter, 0UL);
  EXPECT_EQ (__gv_loc_repl.ws_get_repl_obj_from_list (), nullptr);

  /* the emptied list takes new objects */
  add_repl_obj (LC_FLUSH_INSERT);
  EXPECT_EQ (take_repl_ops (), (std::vector<int> { LC_FLUSH_INSERT }));
}

TEST_F (oos_repl_retry, SkippedHeapRecordOfARowWithoutOosValuesTakesNothing)
{
  add_repl_obj (LC_FLUSH_INSERT_OOS);
  add_repl_obj (LC_FLUSH_INSERT);
  add_repl_obj (LC_FLUSH_DELETE);
  bridge_la_set_row_state (false, false, 0, false, 2);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_DATA_INSERT, true), NO_ERROR);

  EXPECT_EQ (get_row_state ().insert_counter, 2UL);
  EXPECT_EQ (take_repl_ops (), (std::vector<int> { LC_FLUSH_INSERT_OOS, LC_FLUSH_INSERT, LC_FLUSH_DELETE }));
}

/* a skipped OOS item would leave its heap record without the value: the whole row is skipped */
TEST_F (oos_repl_retry, SkippedOosItemSkipsItsWholeRow)
{
  add_repl_obj (LC_FLUSH_INSERT);	/* a previous row */
  add_repl_obj (LC_FLUSH_INSERT_OOS);	/* the first OOS value of the row */
  bridge_la_set_row_state (true, false, 1, true, 2);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_OOS_INSERT, true), NO_ERROR);

  row_state r = get_row_state ();
  EXPECT_TRUE (r.row_failed);
  EXPECT_FALSE (r.pending_flush);
  EXPECT_EQ (r.unpaired_count, 0);
  EXPECT_EQ (r.insert_counter, 1UL);

  /* the other OOS items of the row and its heap record are skipped; the heap record ends the row */
  EXPECT_TRUE (bridge_la_skip_rest_of_oos_row (RVREPL_DUMMY_OOS_RECORD));
  EXPECT_TRUE (bridge_la_skip_rest_of_oos_row (RVREPL_OOS_INSERT));
  EXPECT_TRUE (bridge_la_skip_rest_of_oos_row (RVREPL_OOS_REUSE));
  EXPECT_TRUE (get_row_state ().row_failed);
  EXPECT_TRUE (bridge_la_skip_rest_of_oos_row (RVREPL_DATA_INSERT));
  r = get_row_state ();
  EXPECT_FALSE (r.row_failed);
  EXPECT_FALSE (r.need_oos_rebuild);

  /* the next row is applied */
  EXPECT_FALSE (bridge_la_skip_rest_of_oos_row (RVREPL_OOS_INSERT));
  EXPECT_FALSE (bridge_la_skip_rest_of_oos_row (RVREPL_DATA_INSERT));
  EXPECT_EQ (take_repl_ops (), (std::vector<int> { LC_FLUSH_INSERT }));
}

TEST_F (oos_repl_retry, EveryKindOfOosItemSkipsItsRow)
{
  const int oos_items[] = { RVREPL_DUMMY_OOS_RECORD, RVREPL_OOS_INSERT, RVREPL_OOS_REUSE };

  for (int item_type : oos_items)
    {
      /* the mark makes the dummy and the reuse item fail on their own */
      bridge_la_set_row_state (true, false, 0, false, 0);
      EXPECT_NE (bridge_la_fail_repl_item (item_type, true), NO_ERROR) << item_type;
      EXPECT_TRUE (get_row_state ().row_failed) << item_type;
    }
}

TEST_F (oos_repl_retry, SkippedRowEndsAtItsUpdatedHeapRecordOrWithoutOne)
{
  bridge_la_set_row_state (false, true, 0, false, 0);
  EXPECT_TRUE (bridge_la_skip_rest_of_oos_row (RVREPL_DATA_UPDATE));
  EXPECT_FALSE (get_row_state ().row_failed);

  /* a DELETE is no heap record of the row: it is applied */
  bridge_la_set_row_state (false, true, 0, false, 0);
  EXPECT_FALSE (bridge_la_skip_rest_of_oos_row (RVREPL_DATA_DELETE));
  EXPECT_FALSE (get_row_state ().row_failed);
}

/* a long transaction keeps one row unflushed and skips many rows with OOS values: the recdes of their OOS objects go
 * back to the pool, or each would take a buffer allocated outside the ring up to the end of the task */
TEST_F (oos_repl_retry, SkippedRowsGiveTheRecdesOfTheirOosObjectsBack)
{
  add_repl_obj (LC_FLUSH_INSERT, bridge_la_assign_recdes_from_pool ());	/* a row that stays unflushed */

  for (int row = 0; row < pool_size + 100; row++)
    {
      /* the heap record is skipped */
      add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());
      add_repl_obj (LC_FLUSH_REUSE_OOS);
      bridge_la_set_row_state (false, false, 2, true, 2);
      ASSERT_NE (bridge_la_fail_repl_item (RVREPL_DATA_INSERT, true), NO_ERROR);

      /* an OOS item is skipped after another one of its row */
      add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());
      bridge_la_set_row_state (false, false, 1, true, 2);
      ASSERT_NE (bridge_la_fail_repl_item (RVREPL_OOS_INSERT, true), NO_ERROR);
    }

  EXPECT_EQ (get_row_state ().insert_counter, 1UL);
  pool_state p = get_pool ();
  EXPECT_EQ (p.in_use, 1);
  EXPECT_EQ (p.overflow_count, 0);
  EXPECT_EQ (take_repl_ops (), (std::vector<int> { LC_FLUSH_INSERT }));
}

/* the OOS objects of a skipped row give their recdes back the last one first: the ones outside the ring, then the
 * ring's */
TEST_F (oos_repl_retry, SkippedRowGivesItsRecdesBackTheLastOneFirst)
{
  reset_pool (4);
  add_repl_obj (LC_FLUSH_INSERT, bridge_la_assign_recdes_from_pool ());	/* a row that stays unflushed */
  RECDES *first_oos = bridge_la_assign_recdes_from_pool ();
  add_repl_obj (LC_FLUSH_INSERT_OOS, first_oos);
  add_repl_obj (LC_FLUSH_REUSE_OOS);
  add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());
  add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());	/* the last buffer of the ring */
  add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());	/* outside the ring */
  add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());
  pool_state p = get_pool ();
  ASSERT_EQ (p.in_use, 6);
  ASSERT_EQ (p.overflow_count, 2);
  bridge_la_set_row_state (false, false, 6, true, 6);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_DATA_INSERT, true), NO_ERROR);

  p = get_pool ();
  EXPECT_EQ (p.in_use, 1);
  EXPECT_EQ (p.overflow_count, 0);
  EXPECT_EQ (get_row_state ().insert_counter, 1UL);

  /* the next item takes the buffer right after the one of the unflushed row */
  EXPECT_EQ (bridge_la_assign_recdes_from_pool (), first_oos);
}

/* the rows kept unflushed keep their recdes, the ones outside the ring included */
TEST_F (oos_repl_retry, SkippedRowGivesBackOnlyItsOwnRecdes)
{
  reset_pool (2);
  add_repl_obj (LC_FLUSH_INSERT, bridge_la_assign_recdes_from_pool ());
  add_repl_obj (LC_FLUSH_INSERT, bridge_la_assign_recdes_from_pool ());
  add_repl_obj (LC_FLUSH_INSERT, bridge_la_assign_recdes_from_pool ());	/* outside the ring */
  add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());
  add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());
  bridge_la_set_row_state (false, false, 2, true, 5);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_DATA_INSERT, true), NO_ERROR);

  pool_state p = get_pool ();
  EXPECT_EQ (p.in_use, 3);
  EXPECT_EQ (p.overflow_count, 1);
  EXPECT_EQ (get_row_state ().insert_counter, 3UL);
  EXPECT_EQ (take_repl_ops (), (std::vector<int> { LC_FLUSH_INSERT, LC_FLUSH_INSERT, LC_FLUSH_INSERT }));
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  /* a failed item sets its error */
  if (er_init (NULL, ER_NEVER_EXIT) != NO_ERROR)
    {
      return 1;
    }
  lang_init ();
  tp_init ();
  lang_set_charset_lang ("en_US.utf8");
  return RUN_ALL_TESTS ();
}
