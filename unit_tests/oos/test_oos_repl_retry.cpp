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
 * CBRD-28560: the OOS row state of applylogdb when an item of a row with OOS values fails.
 * An item applied again (retry) must see the state it saw; a skipped item must drop the state of its row, and a
 * skipped OOS item must take the rest of its row with it.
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
extern void bridge_la_set_apply (bool need_oos_rebuild, bool skip_oos_row);
extern void bridge_la_get_apply (bool *need_oos_rebuild, bool *skip_oos_row);
extern int bridge_la_fail_repl_item (int item_type, bool skip);
extern bool bridge_la_skip_rest_of_oos_row (int item_type);
extern void bridge_la_set_unflushed (int num_unflushed, bool pending_oos_flush, unsigned long insert_counter);
extern void bridge_la_get_unflushed (int *num_unflushed, bool *pending_oos_flush, unsigned long *insert_counter);
extern int bridge_la_init_recdes_pool (int page_size, int num_recdes);
extern void bridge_la_clear_recdes_pool ();
extern RECDES *bridge_la_assign_recdes_from_pool ();
extern void bridge_la_get_recdes_pool (int *num_assigned, int *num_extras);

namespace
{
  struct apply_state
  {
    bool need_oos_rebuild;
    bool skip_oos_row;
  };

  struct unflushed
  {
    int num_unflushed;
    bool pending_oos_flush;
    unsigned long insert_counter;
  };

  apply_state get_apply ()
  {
    apply_state a;
    bridge_la_get_apply (&a.need_oos_rebuild, &a.skip_oos_row);
    return a;
  }

  unflushed get_unflushed ()
  {
    unflushed u;
    bridge_la_get_unflushed (&u.num_unflushed, &u.pending_oos_flush, &u.insert_counter);
    return u;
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
	    /* the repl objects of the client half are a session's: this thread's session, as a driver session's */
	    csc_activate (new client_session_context ());
	    thread_ready = true;
	  }
	m_run = bridge_la_run_new ("", "", 4096);
	bridge_la_run_set (m_run);
	__gv_loc_repl.ws_clear_all_repl_objs ();
	bridge_la_set_apply (false, false);
	bridge_la_set_unflushed (0, false, 0);
	er_clear ();
      }

      void TearDown () override
      {
	__gv_loc_repl.ws_clear_all_repl_objs ();
	bridge_la_clear_recdes_pool ();
	bridge_la_set_apply (false, false);
	bridge_la_set_unflushed (0, false, 0);
	bridge_la_run_set (NULL);
	bridge_la_run_delete (m_run);
      }

      void *m_run = NULL;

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

/* F-01: the multi-chunk mark stays, so the retry rebuilds the whole value instead of reading its tail chunk */
TEST_F (oos_repl_retry, FailedOosInsertKeepsTheMultiChunkMarkForTheRetry)
{
  add_repl_obj (LC_FLUSH_INSERT_OOS);
  bridge_la_set_apply (true, false);
  bridge_la_set_unflushed (1, true, 1);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_OOS_INSERT, false), NO_ERROR);
  EXPECT_TRUE (get_apply ().need_oos_rebuild);
  EXPECT_TRUE (get_unflushed ().pending_oos_flush);

  /* the retry fails the same way and still keeps it */
  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_OOS_INSERT, false), NO_ERROR);
  EXPECT_TRUE (get_apply ().need_oos_rebuild);
}

/* F-02: the OOS items of the row stay pending, so the flush at the start of the retry does not send them alone */
TEST_F (oos_repl_retry, FailedItemsOfARowKeepItsOosItemsPending)
{
  const int failing_items[] = { RVREPL_OOS_INSERT, RVREPL_OOS_REUSE, RVREPL_DATA_INSERT };

  for (int item_type : failing_items)
    {
      bridge_la_set_apply (false, false);
      bridge_la_set_unflushed (1, true, 1);
      EXPECT_NE (bridge_la_fail_repl_item (item_type, false), NO_ERROR) << item_type;

      unflushed u = get_unflushed ();
      EXPECT_TRUE (u.pending_oos_flush) << item_type;
      EXPECT_EQ (u.num_unflushed, 1) << item_type;
      EXPECT_FALSE (get_apply ().skip_oos_row) << item_type;
    }
}

/* a misplaced OOS item fails with an error of its own, by which la_apply_repl_log () chooses retry or skip */
TEST_F (oos_repl_retry, MisplacedOosItemsSetTheirError)
{
  const int misplaced_after_mark[] = { RVREPL_OOS_REUSE, RVREPL_DUMMY_OOS_RECORD };

  for (int item_type : misplaced_after_mark)
    {
      bridge_la_set_apply (true, false);
      er_clear ();

      EXPECT_EQ (bridge_la_fail_repl_item (item_type, false), ER_HA_GENERIC_ERROR) << item_type;
      EXPECT_EQ (er_errid (), ER_HA_GENERIC_ERROR) << item_type;
      EXPECT_TRUE (get_apply ().need_oos_rebuild) << item_type;
    }
}

/* F-04: the OOS items of a skipped heap record are not flushed with the items of the next rows */
TEST_F (oos_repl_retry, SkippedHeapRecordFreesTheOosItemsOfItsRow)
{
  add_repl_obj (LC_FLUSH_INSERT);	/* a previous row */
  add_repl_obj (LC_FLUSH_INSERT_OOS);
  add_repl_obj (LC_FLUSH_REUSE_OOS);
  add_repl_obj (LC_FLUSH_INSERT_OOS);
  bridge_la_set_unflushed (4, true, 3);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_DATA_INSERT, true), NO_ERROR);

  unflushed u = get_unflushed ();
  EXPECT_FALSE (u.pending_oos_flush);
  EXPECT_EQ (u.num_unflushed, 1);
  EXPECT_EQ (u.insert_counter, 1UL);
  EXPECT_FALSE (get_apply ().skip_oos_row);

  /* the next row goes after the previous one */
  add_repl_obj (LC_FLUSH_DELETE);
  EXPECT_EQ (take_repl_ops (), (std::vector<int> { LC_FLUSH_INSERT, LC_FLUSH_DELETE }));
}

TEST_F (oos_repl_retry, SkippedDeleteFreesEveryOosItemOfTheList)
{
  add_repl_obj (LC_FLUSH_INSERT_OOS);
  add_repl_obj (LC_FLUSH_INSERT_OOS);
  bridge_la_set_unflushed (2, true, 2);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_DATA_DELETE, true), NO_ERROR);

  unflushed u = get_unflushed ();
  EXPECT_FALSE (u.pending_oos_flush);
  EXPECT_EQ (u.num_unflushed, 0);
  EXPECT_EQ (u.insert_counter, 0UL);
  EXPECT_EQ (__gv_loc_repl.ws_get_repl_obj_from_list (), nullptr);

  /* the emptied list takes new objects */
  add_repl_obj (LC_FLUSH_INSERT);
  EXPECT_EQ (take_repl_ops (), (std::vector<int> { LC_FLUSH_INSERT }));
}

TEST_F (oos_repl_retry, SkippedHeapRecordOfARowWithoutOosValuesFreesNothing)
{
  add_repl_obj (LC_FLUSH_INSERT_OOS);
  add_repl_obj (LC_FLUSH_INSERT);
  add_repl_obj (LC_FLUSH_DELETE);
  bridge_la_set_unflushed (3, false, 2);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_DATA_INSERT, true), NO_ERROR);

  unflushed u = get_unflushed ();
  EXPECT_EQ (u.num_unflushed, 3);
  EXPECT_EQ (u.insert_counter, 2UL);
  EXPECT_EQ (take_repl_ops (), (std::vector<int> { LC_FLUSH_INSERT_OOS, LC_FLUSH_INSERT, LC_FLUSH_DELETE }));
}

/* a skipped OOS item would leave its heap record without the value: the whole row is skipped */
TEST_F (oos_repl_retry, SkippedOosItemSkipsItsWholeRow)
{
  add_repl_obj (LC_FLUSH_INSERT);	/* a previous row */
  add_repl_obj (LC_FLUSH_INSERT_OOS);	/* the first OOS value of the row */
  bridge_la_set_apply (true, false);
  bridge_la_set_unflushed (2, true, 2);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_OOS_INSERT, true), NO_ERROR);

  apply_state a = get_apply ();
  EXPECT_FALSE (a.need_oos_rebuild);
  EXPECT_TRUE (a.skip_oos_row);
  unflushed u = get_unflushed ();
  EXPECT_FALSE (u.pending_oos_flush);
  EXPECT_EQ (u.num_unflushed, 1);
  EXPECT_EQ (u.insert_counter, 1UL);

  /* the other OOS items of the row and its heap record are skipped; the heap record ends the row */
  EXPECT_TRUE (bridge_la_skip_rest_of_oos_row (RVREPL_DUMMY_OOS_RECORD));
  EXPECT_TRUE (bridge_la_skip_rest_of_oos_row (RVREPL_OOS_INSERT));
  EXPECT_TRUE (bridge_la_skip_rest_of_oos_row (RVREPL_OOS_REUSE));
  EXPECT_TRUE (get_apply ().skip_oos_row);
  EXPECT_TRUE (bridge_la_skip_rest_of_oos_row (RVREPL_DATA_INSERT));
  EXPECT_FALSE (get_apply ().skip_oos_row);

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
      bridge_la_set_apply (true, false);
      EXPECT_NE (bridge_la_fail_repl_item (item_type, true), NO_ERROR) << item_type;

      apply_state a = get_apply ();
      EXPECT_FALSE (a.need_oos_rebuild) << item_type;
      EXPECT_TRUE (a.skip_oos_row) << item_type;
    }
}

TEST_F (oos_repl_retry, SkippedRowEndsAtItsUpdatedHeapRecordOrWithoutOne)
{
  bridge_la_set_apply (false, true);
  EXPECT_TRUE (bridge_la_skip_rest_of_oos_row (RVREPL_DATA_UPDATE));
  EXPECT_FALSE (get_apply ().skip_oos_row);

  /* a DELETE is no heap record of the row: it is applied */
  bridge_la_set_apply (false, true);
  EXPECT_FALSE (bridge_la_skip_rest_of_oos_row (RVREPL_DATA_DELETE));
  EXPECT_FALSE (get_apply ().skip_oos_row);
}

/* a long transaction keeps one row unflushed and skips many rows with OOS values: the recdes of their OOS items go
 * back to the pool, or they would stay assigned up to the flush at the end of the transaction */
TEST_F (oos_repl_retry, SkippedRowsGiveTheRecdesOfTheirOosItemsBack)
{
  const int num_recdes = 200;	/* LA_MAX_UNFLUSHED_REPL_ITEMS */
  int num_assigned, num_extras;

  ASSERT_EQ (bridge_la_init_recdes_pool (16 * 1024, num_recdes), NO_ERROR);
  add_repl_obj (LC_FLUSH_INSERT, bridge_la_assign_recdes_from_pool ());	/* a row that stays unflushed */

  for (int row = 0; row < num_recdes + 100; row++)
    {
      /* the heap record is skipped */
      add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());
      add_repl_obj (LC_FLUSH_REUSE_OOS);
      bridge_la_set_unflushed (3, true, 2);
      ASSERT_NE (bridge_la_fail_repl_item (RVREPL_DATA_INSERT, true), NO_ERROR);

      /* an OOS item is skipped after another one of its row */
      add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());
      bridge_la_set_unflushed (2, true, 2);
      bridge_la_set_apply (false, false);
      ASSERT_NE (bridge_la_fail_repl_item (RVREPL_OOS_INSERT, true), NO_ERROR);
    }

  unflushed u = get_unflushed ();
  EXPECT_EQ (u.num_unflushed, 1);
  EXPECT_EQ (u.insert_counter, 1UL);
  bridge_la_get_recdes_pool (&num_assigned, &num_extras);
  EXPECT_EQ (num_assigned, 1);
  EXPECT_EQ (num_extras, 0);
  EXPECT_EQ (take_repl_ops (), (std::vector<int> { LC_FLUSH_INSERT }));
}

/* the OOS items of a skipped row give their recdes back the last one first: the extras, then the slots of the pool */
TEST_F (oos_repl_retry, SkippedRowGivesItsRecdesBackTheLastOneFirst)
{
  int num_assigned, num_extras;

  ASSERT_EQ (bridge_la_init_recdes_pool (16 * 1024, 4), NO_ERROR);
  add_repl_obj (LC_FLUSH_INSERT, bridge_la_assign_recdes_from_pool ());	/* a row that stays unflushed */
  RECDES *first_oos = bridge_la_assign_recdes_from_pool ();
  add_repl_obj (LC_FLUSH_INSERT_OOS, first_oos);
  add_repl_obj (LC_FLUSH_REUSE_OOS);
  add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());
  add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());	/* the last slot of the pool */
  add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());	/* extras */
  add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());
  bridge_la_get_recdes_pool (&num_assigned, &num_extras);
  ASSERT_EQ (num_assigned, 4);
  ASSERT_EQ (num_extras, 2);
  bridge_la_set_unflushed (7, true, 6);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_DATA_INSERT, true), NO_ERROR);

  bridge_la_get_recdes_pool (&num_assigned, &num_extras);
  EXPECT_EQ (num_assigned, 1);
  EXPECT_EQ (num_extras, 0);
  unflushed u = get_unflushed ();
  EXPECT_EQ (u.num_unflushed, 1);
  EXPECT_EQ (u.insert_counter, 1UL);

  /* the next item takes the slot right after the one of the unflushed row */
  EXPECT_EQ (bridge_la_assign_recdes_from_pool (), first_oos);
}

/* the rows kept unflushed keep their recdes, extras included */
TEST_F (oos_repl_retry, SkippedRowGivesBackOnlyItsOwnRecdes)
{
  int num_assigned, num_extras;

  ASSERT_EQ (bridge_la_init_recdes_pool (16 * 1024, 2), NO_ERROR);
  add_repl_obj (LC_FLUSH_INSERT, bridge_la_assign_recdes_from_pool ());
  add_repl_obj (LC_FLUSH_INSERT, bridge_la_assign_recdes_from_pool ());
  add_repl_obj (LC_FLUSH_INSERT, bridge_la_assign_recdes_from_pool ());	/* an extra */
  add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());
  add_repl_obj (LC_FLUSH_INSERT_OOS, bridge_la_assign_recdes_from_pool ());
  bridge_la_set_unflushed (5, true, 5);

  EXPECT_NE (bridge_la_fail_repl_item (RVREPL_DATA_INSERT, true), NO_ERROR);

  bridge_la_get_recdes_pool (&num_assigned, &num_extras);
  EXPECT_EQ (num_assigned, 2);
  EXPECT_EQ (num_extras, 1);
  unflushed u = get_unflushed ();
  EXPECT_EQ (u.num_unflushed, 3);
  EXPECT_EQ (u.insert_counter, 3UL);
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
