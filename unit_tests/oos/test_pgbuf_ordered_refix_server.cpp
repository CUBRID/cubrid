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
 * test_pgbuf_ordered_refix_server.cpp - SERVER_MODE tests of the dealloc protection of the pages that
 * pgbuf_ordered_fix () and pgbuf_ordered_callback () let go for a while (CBRD-28573)
 *
 * Both functions register a dealloc protection on the BCB of each page they let go, and release it when they fix the
 * page back or give up. Meanwhile the BCB can be victimized, which drops the protection, and the page can come back in
 * another BCB, where another request registers a protection of its own. The release must touch only what the function
 * registered. The cases let a held page go, act on it from other threads, and check the protection left on the page:
 *
 *  - moved: the page comes back in another BCB, and another request protects it there. That protection must stay.
 *  - evicted: the page is in no BCB when an interrupt makes the function give up. It must return the interrupt.
 *  - untouched: the function must release its own protection, or vacuum could never remove the page.
 *
 * No step depends on timing. pgbuf_invalidate () stands for the victimization. The other request is a
 * pgbuf_ordered_callback () call that stays in its callback, where its protection is registered. A thread knows that
 * pgbuf_ordered_fix () has let the page go when its own WRITE fix of the page is granted.
 *
 * Not covered: a page that comes back in the very BCB it was let go in, with a protection of another request. The
 * page buffer does not tell this case apart (see pgbuf_bcb_release_kept_avoid_dealloc ()).
 */

#include "test_oos_server_common.hpp"

#include <functional>
#include <future>

#include "test_server_other_thread.hpp"

namespace
{
  using page_action = std::function<void (THREAD_ENTRY &)>;

  int
  call_page_action (THREAD_ENTRY *, void *args)
  {
    (*static_cast<std::function<void ()> *> (args)) ();
    return NO_ERROR;
  }

  /* Another request that let the page go and has its protection registered, from start () until finish (). */
  class protecting_request
  {
    public:
      void start (const VPID &vpid, const HFID &hfid)
      {
	std::promise<void> let_go;
	std::future<void> let_go_future = let_go.get_future ();

	m_finish = std::promise<void> ();
	m_done = m_thread.start ([this, vpid, hfid, &let_go] (THREAD_ENTRY &entry)
	{
	  bool is_let_go = false;
	  std::function<void ()> stay = [this, &let_go, &is_let_go] ()
	  {
	    std::future<void> finish_future = m_finish.get_future ();
	    is_let_go = true;
	    let_go.set_value ();
	    finish_future.wait ();
	  };
	  PGBUF_WATCHER watcher;

	  PGBUF_INIT_WATCHER (&watcher, PGBUF_ORDERED_HEAP_NORMAL, &hfid);
	  if (pgbuf_ordered_fix (&entry, &vpid, OLD_PAGE, PGBUF_LATCH_READ, &watcher) != NO_ERROR)
	    {
	      ADD_FAILURE () << "the protecting request could not fix the page";
	      let_go.set_value ();
	      return;
	    }
	  EXPECT_EQ (pgbuf_ordered_callback (&entry, call_page_action, &stay), NO_ERROR);
	  if (!is_let_go)
	    {
	      /* it failed before the callback; do not leave start () waiting */
	      ADD_FAILURE () << "the protecting request did not let the page go";
	      let_go.set_value ();
	    }
	  if (watcher.pgptr != NULL)
	    {
	      pgbuf_ordered_unfix (&entry, &watcher);
	    }
	});
	let_go_future.wait ();
      }

      void finish ()
      {
	if (m_done.valid ())
	  {
	    m_finish.set_value ();
	    m_done.wait ();
	    m_done = std::future<void> ();
	  }
      }

      ~protecting_request ()
      {
	finish ();
      }

    private:
      other_thread m_thread { "pgbuf-test-prot" };
      std::promise<void> m_finish;
      std::future<void> m_done;
  };
}

class PgbufOrderedRefix : public ::testing::Test
{
  protected:
    void SetUp () override
    {
      VFID vfid;

      ASSERT_TRUE (m_other.is_ready ());
      ASSERT_EQ (oos_create_file (thread_p, vfid), NO_ERROR);
      ASSERT_NO_FATAL_FAILURE (alloc_heap_page (vfid, m_header_vpid));
      ASSERT_NO_FATAL_FAILURE (alloc_heap_page (vfid, m_vpid));
      ASSERT_NO_FATAL_FAILURE (alloc_heap_page (vfid, m_filler_vpid));

      /* the header page sorts before the held page, so a request for it lets the held page go */
      m_hfid.vfid = vfid;
      m_hfid.hpgid = m_header_vpid.pageid;

      PGBUF_INIT_WATCHER (&m_watcher, PGBUF_ORDERED_HEAP_NORMAL, &m_hfid);
      ASSERT_EQ (pgbuf_ordered_fix (thread_p, &m_vpid, OLD_PAGE, PGBUF_LATCH_READ, &m_watcher), NO_ERROR);
      m_first_page = m_watcher.pgptr;
      ASSERT_FALSE (is_page_protected ());
    }

    void TearDown () override
    {
      m_protector.finish ();
      (void) logtb_set_tran_index_interrupt (NULL, LOG_FIND_THREAD_TRAN_INDEX (thread_p), false);
      if (m_watcher.pgptr != NULL)
	{
	  pgbuf_ordered_unfix (thread_p, &m_watcher);
	}
      er_clear ();
    }

    /* lets the held page go through pgbuf_ordered_callback (), acts on it, and has it fixed back */
    int let_go_by_callback (const page_action &action)
    {
      std::function<void ()> run_action = [this, &action] ()
      {
	m_other.run (action);
      };
      return pgbuf_ordered_callback (thread_p, call_page_action, &run_action);
    }

    /* the same through pgbuf_ordered_fix (), which waits for the header page */
    int let_go_by_ordered_fix (const page_action &action)
    {
      std::promise<void> header_held;
      std::future<void> done = m_other.start ([this, &action, &header_held] (THREAD_ENTRY &entry)
      {
	PAGE_PTR header = pgbuf_fix (&entry, &m_header_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
	header_held.set_value ();
	ASSERT_NE (header, nullptr);

	/* granted when the ordered fix has let the page go */
	PAGE_PTR page = pgbuf_fix (&entry, &m_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
	EXPECT_NE (page, nullptr);
	if (page != nullptr)
	  {
	    pgbuf_unfix_and_init (&entry, page);
	    action (entry);
	  }
	pgbuf_unfix_and_init (&entry, header);
      });
      header_held.get_future ().wait ();

      PGBUF_WATCHER header_watcher;
      PGBUF_INIT_WATCHER (&header_watcher, PGBUF_ORDERED_HEAP_HDR, &m_hfid);
      const int error = pgbuf_ordered_fix (thread_p, &m_header_vpid, OLD_PAGE, PGBUF_LATCH_READ, &header_watcher);
      if (header_watcher.pgptr != NULL)
	{
	  pgbuf_ordered_unfix (thread_p, &header_watcher);
	}
      if (error != NO_ERROR && m_watcher.pgptr != NULL)
	{
	  /* it failed before it let the page go; do not leave the other thread waiting for the page */
	  pgbuf_ordered_unfix (thread_p, &m_watcher);
	}
      done.wait ();
      return error;
    }

    /* the page let go leaves the buffer, and its BCB loses the protection */
    void evict (THREAD_ENTRY &entry)
    {
      PAGE_PTR page = pgbuf_fix (&entry, &m_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
      ASSERT_NE (page, nullptr);
      /* not ASSERT: the latch must be released, or the thread under test would wait for it forever */
      EXPECT_EQ (page, m_first_page);
      EXPECT_TRUE (pgbuf_has_prevent_dealloc (page));
      ASSERT_EQ (pgbuf_invalidate (&entry, page), NO_ERROR);

      page = pgbuf_fix (&entry, &m_vpid, OLD_PAGE_IF_IN_BUFFER, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
      EXPECT_EQ (page, nullptr) << "the page is still in the buffer";
      if (page != nullptr)
	{
	  pgbuf_unfix_and_init (&entry, page);
	}
    }

    /* the page let go comes back in another BCB, and another request protects it there */
    void move_and_protect (THREAD_ENTRY &entry)
    {
      /* the filler page must take the BCB the page leaves, so it must not be in the buffer yet */
      PAGE_PTR filler = pgbuf_fix (&entry, &m_filler_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
      ASSERT_NE (filler, nullptr);
      ASSERT_EQ (pgbuf_invalidate (&entry, filler), NO_ERROR);

      ASSERT_NO_FATAL_FAILURE (evict (entry));
      filler = pgbuf_fix (&entry, &m_filler_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
      ASSERT_NE (filler, nullptr);
      PAGE_PTR page = pgbuf_fix (&entry, &m_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
      pgbuf_unfix_and_init (&entry, filler);
      ASSERT_NE (page, nullptr);
      const bool is_moved = page != m_first_page;
      pgbuf_unfix_and_init (&entry, page);
      ASSERT_TRUE (is_moved);

      m_protector.start (m_vpid, m_hfid);
    }

    /* makes the next page fix of the thread under test fail with ER_INTERRUPTED */
    void interrupt ()
    {
      ASSERT_TRUE (logtb_set_tran_index_interrupt (NULL, LOG_FIND_THREAD_TRAN_INDEX (thread_p), true));
    }

    bool is_page_protected ()
    {
      bool is_protected = false;
      m_other.run ([this, &is_protected] (THREAD_ENTRY &entry)
      {
	PAGE_PTR page = pgbuf_fix (&entry, &m_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
	ASSERT_NE (page, nullptr);
	is_protected = pgbuf_has_prevent_dealloc (page);
	pgbuf_unfix_and_init (&entry, page);
      });
      return is_protected;
    }

    /* the protection of the other request is still there, and goes away with that request */
    void check_other_protection_kept ()
    {
      EXPECT_TRUE (is_page_protected ()) << "the protection of the other request was released";
      m_protector.finish ();
      EXPECT_FALSE (is_page_protected ());
    }

    HFID m_hfid;
    VPID m_header_vpid;
    VPID m_vpid;		/* the page the thread under test holds and lets go */
    VPID m_filler_vpid;
    PGBUF_WATCHER m_watcher = { };	/* TearDown () reads it even if SetUp () stops early */
    PAGE_PTR m_first_page = NULL;	/* where m_vpid was before it was let go */
    other_thread m_other { "pgbuf-test-other" };
    protecting_request m_protector;

  private:
    static void alloc_heap_page (const VFID &vfid, VPID &vpid)
    {
      PAGE_TYPE ptype = PAGE_HEAP;	/* ordered fix takes heap pages only */
      PAGE_PTR page = NULL;

      ASSERT_EQ (file_alloc (thread_p, &vfid, file_init_page_type, &ptype, &vpid, &page), NO_ERROR);
      pgbuf_unfix_and_init (thread_p, page);
    }
};

TEST_F (PgbufOrderedRefix, CallbackKeepsProtectionOfOtherRequest)
{
  EXPECT_EQ (let_go_by_callback ([this] (THREAD_ENTRY &entry)
  {
    move_and_protect (entry);
  }), NO_ERROR);
  ASSERT_NE (m_watcher.pgptr, nullptr);
  ASSERT_NE (m_watcher.pgptr, m_first_page);
  check_other_protection_kept ();
}

TEST_F (PgbufOrderedRefix, OrderedFixKeepsProtectionOfOtherRequest)
{
  EXPECT_EQ (let_go_by_ordered_fix ([this] (THREAD_ENTRY &entry)
  {
    move_and_protect (entry);
  }), NO_ERROR);
  ASSERT_NE (m_watcher.pgptr, nullptr);
  ASSERT_NE (m_watcher.pgptr, m_first_page);
  check_other_protection_kept ();
}

TEST_F (PgbufOrderedRefix, InterruptedCallbackKeepsProtectionOfOtherRequest)
{
  EXPECT_EQ (let_go_by_callback ([this] (THREAD_ENTRY &entry)
  {
    move_and_protect (entry);
    interrupt ();
  }), ER_INTERRUPTED);
  EXPECT_EQ (m_watcher.pgptr, nullptr);
  check_other_protection_kept ();
}

TEST_F (PgbufOrderedRefix, InterruptedOrderedFixKeepsProtectionOfOtherRequest)
{
  EXPECT_EQ (let_go_by_ordered_fix ([this] (THREAD_ENTRY &entry)
  {
    move_and_protect (entry);
    interrupt ();
  }), ER_INTERRUPTED);
  EXPECT_EQ (m_watcher.pgptr, nullptr);
  check_other_protection_kept ();
}

/* Before the fix a debug build aborted here, because the page was in no BCB. */
TEST_F (PgbufOrderedRefix, InterruptedCallbackAcceptsEvictedPage)
{
  EXPECT_EQ (let_go_by_callback ([this] (THREAD_ENTRY &entry)
  {
    evict (entry);
    interrupt ();
  }), ER_INTERRUPTED);
  EXPECT_EQ (m_watcher.pgptr, nullptr);
  EXPECT_FALSE (is_page_protected ());
}

TEST_F (PgbufOrderedRefix, InterruptedOrderedFixAcceptsEvictedPage)
{
  EXPECT_EQ (let_go_by_ordered_fix ([this] (THREAD_ENTRY &entry)
  {
    evict (entry);
    interrupt ();
  }), ER_INTERRUPTED);
  EXPECT_EQ (m_watcher.pgptr, nullptr);
  EXPECT_FALSE (is_page_protected ());
}

TEST_F (PgbufOrderedRefix, OwnProtectionIsReleasedOnRefix)
{
  const page_action no_action = [] (THREAD_ENTRY &) {};

  EXPECT_EQ (let_go_by_callback (no_action), NO_ERROR);
  EXPECT_EQ (m_watcher.pgptr, m_first_page);
  EXPECT_FALSE (is_page_protected ());

  EXPECT_EQ (let_go_by_ordered_fix (no_action), NO_ERROR);
  EXPECT_EQ (m_watcher.pgptr, m_first_page);
  EXPECT_FALSE (is_page_protected ());
}

TEST_F (PgbufOrderedRefix, OwnProtectionIsReleasedByInterruptedCallback)
{
  EXPECT_EQ (let_go_by_callback ([this] (THREAD_ENTRY &)
  {
    interrupt ();
  }), ER_INTERRUPTED);
  EXPECT_EQ (m_watcher.pgptr, nullptr);
  EXPECT_FALSE (is_page_protected ());
}

TEST_F (PgbufOrderedRefix, OwnProtectionIsReleasedByInterruptedOrderedFix)
{
  EXPECT_EQ (let_go_by_ordered_fix ([this] (THREAD_ENTRY &)
  {
    interrupt ();
  }), ER_INTERRUPTED);
  EXPECT_EQ (m_watcher.pgptr, nullptr);
  EXPECT_FALSE (is_page_protected ());
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new ServerModeEnv ());
  return RUN_ALL_TESTS ();
}
