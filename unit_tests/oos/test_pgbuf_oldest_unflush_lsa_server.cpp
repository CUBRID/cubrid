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
 * test_pgbuf_oldest_unflush_lsa_server.cpp - SERVER_MODE tests of a page change during a flush of the page
 * (CBRD-28528)
 *
 * oldest_unflush_lsa of a BCB is the LSA of the oldest change of the page that is not on disk; a checkpoint starts redo
 * no later than it. A flush takes the LSA (L1) out of the BCB, writes the page without the BCB mutex, and gives L1 back
 * if the write fails. Meanwhile another thread may latch the page and change it at L2 > L1. Whatever the order of the
 * two, a failed write must leave L1: with L2 there, a checkpoint may start redo after L1, and a crash loses the change
 * at L1.
 *
 * The test decides the order with locks that the two paths take, not with sleeps:
 *   - the flush stops after it took L1 out, at LOG_CS, which it needs because the log is not flushed up to L1 yet;
 *   - the change stops after it saw no LSA in the BCB, at chkpt_lsa_lock, which it takes to report an LSA older than the
 *     redo LSA of the last checkpoint. The test raises that redo LSA for the time of the stop.
 * The write fails because the descriptor of the volume is made read-only. The double write buffer must be off
 * (CMakeLists.txt), or the flush would not write the volume itself.
 */

#include "test_oos_server_common.hpp"
#include "test_server_other_thread.hpp"

#include <chrono>
#include <fstream>
#include <functional>
#include <future>
#include <string>
#include <thread>

#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "double_write_buffer.hpp"
#include "file_io.h"
#include "log_append.hpp"
#include "scope_exit.hpp"

/* bridge functions to access page_buffer.c */
int bridge_pgbuf_flush_unlatched_page (THREAD_ENTRY *thread_p, PAGE_PTR pgptr);
LOG_LSA bridge_pgbuf_get_oldest_unflush_lsa (PAGE_PTR pgptr);

namespace
{
  bool
  wait_until (const std::function<bool ()> &condition)
  {
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (20);
    while (!condition ())
      {
	if (std::chrono::steady_clock::now () > deadline)
	  {
	    return false;
	  }
	std::this_thread::sleep_for (std::chrono::milliseconds (1));
      }
    return true;
  }

  /* true if the thread sleeps in a futex call on the mutex, that is, it waits for the mutex */
  bool
  is_waiting_for_mutex (pid_t tid, const pthread_mutex_t *mutex)
  {
    std::ifstream file ("/proc/self/task/" + std::to_string (tid) + "/syscall");
    long number = -1;
    unsigned long futex_address = 0;

    /* "<number> <arg0> ..."; "running" for a thread outside a system call */
    file >> std::dec >> number >> std::hex >> futex_address;
    return !file.fail () && number == SYS_futex && futex_address == reinterpret_cast<unsigned long> (mutex);
  }

  /* makes the writes to a volume fail while it lives; reads still work */
  class read_only_volume
  {
    public:
      explicit read_only_volume (VOLID volid)
	: m_fd (fileio_get_volume_descriptor (volid))
      {
	const char *label = fileio_get_volume_label (volid, PEEK);
	if (m_fd < 0 || label == NULL)
	  {
	    return;
	  }

	const int read_only_fd = open (label, O_RDONLY);
	if (read_only_fd < 0)
	  {
	    return;
	  }
	m_saved_fd = dup (m_fd);
	m_is_ready = m_saved_fd >= 0 && dup2 (read_only_fd, m_fd) == m_fd;
	close (read_only_fd);
      }

      ~read_only_volume ()
      {
	if (m_is_ready)
	  {
	    (void) dup2 (m_saved_fd, m_fd);
	  }
	if (m_saved_fd >= 0)
	  {
	    close (m_saved_fd);
	  }
      }

      read_only_volume (const read_only_volume &) = delete;
      read_only_volume &operator= (const read_only_volume &) = delete;

      bool is_ready () const
      {
	return m_is_ready;
      }

    private:
      int m_fd;
      int m_saved_fd = -1;
      bool m_is_ready = false;
  };

  /* appends a log record that changes nothing and returns its LSA */
  LOG_LSA
  append_log_record ()
  {
    LOG_DATA_ADDR addr = LOG_DATA_ADDR_INITIALIZER;
    log_append_empty_record (thread_p, LOG_DUMMY_GENERIC, &addr);
    return LOG_FIND_CURRENT_TDES (thread_p)->tail_lsa;
  }

  /* what a logged change does to the page buffer */
  void
  change_page (THREAD_ENTRY &entry, const VPID &vpid, const LOG_LSA &lsa)
  {
    PAGE_PTR page = pgbuf_fix (&entry, &vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
    ASSERT_NE (page, nullptr);
    EXPECT_NE (pgbuf_set_lsa (&entry, page, &lsa), nullptr);
    pgbuf_set_dirty (&entry, page, DONT_FREE);
    pgbuf_unfix_and_init (&entry, page);
  }
}

class PgbufOldestUnflushLsa : public ::testing::Test
{
  protected:
    void SetUp () override
    {
      ASSERT_FALSE (dwb_is_created ()) << "run with CUBRID_DOUBLE_WRITE_BUFFER_SIZE=0";
      ASSERT_TRUE (m_flusher.is_ready ());
      ASSERT_TRUE (m_writer.is_ready ());

      VFID vfid;
      PAGE_TYPE ptype = PAGE_OOS;
      PAGE_PTR page = nullptr;
      ASSERT_EQ (oos_create_file (thread_p, vfid), NO_ERROR);
      ASSERT_EQ (file_alloc (thread_p, &vfid, file_init_page_type, &ptype, &m_vpid, &page), NO_ERROR);
      m_page = page;
      pgbuf_unfix_and_init (thread_p, page);

      /* start from a page without an unflushed change */
      ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, m_page), NO_ERROR);
      ASSERT_TRUE (LSA_ISNULL (&unflushed_lsa ()));
    }

    /* the BCB's LSA as a reference that the LSA macros can take */
    const LOG_LSA &unflushed_lsa ()
    {
      m_unflushed_lsa = bridge_pgbuf_get_oldest_unflush_lsa (m_page);
      return m_unflushed_lsa;
    }

    /* Changes the page at L1 and starts a flush of it, which stops after it took L1 out of the BCB. The caller holds
     * LOG_CS and lets the flush go on by leaving it. */
    void start_flush_of_first_change (std::future<void> &flush_done)
    {
      m_first_lsa = append_log_record ();
      m_second_lsa = append_log_record ();
      ASSERT_TRUE (LSA_LT (&m_first_lsa, &m_second_lsa));

      ASSERT_NO_FATAL_FAILURE (change_page (*thread_p, m_vpid, m_first_lsa));
      ASSERT_TRUE (LSA_EQ (&unflushed_lsa (), &m_first_lsa));

      flush_done = m_flusher.start ([this] (THREAD_ENTRY &entry)
      {
	m_flush_error = bridge_pgbuf_flush_unlatched_page (&entry, m_page);
      });
      ASSERT_TRUE (wait_until ([this] ()
      {
	return LSA_ISNULL (&unflushed_lsa ());
      }));
    }

    VPID m_vpid;
    PAGE_PTR m_page = nullptr;	/* not fixed: the pool is idle and the page stays in the buffer */
    LOG_LSA m_first_lsa;
    LOG_LSA m_second_lsa;
    LOG_LSA m_unflushed_lsa;
    int m_flush_error = NO_ERROR;
    other_thread m_flusher { "pgbuf-flusher" };
    other_thread m_writer { "pgbuf-writer" };
};

/* The write fails after the change at L2 saw no LSA in the BCB and before it stores L2. Before the fix L2 replaced the
 * L1 that the failed flush had just given back. */
TEST_F (PgbufOldestUnflushLsa, FailedFlushBetweenCheckAndStoreOfNewLsa)
{
  read_only_volume read_only (m_vpid.volid);
  ASSERT_TRUE (read_only.is_ready ());

  /* joined after the guards below let the threads go, and before the volume is writable again */
  std::future<void> flush_done;
  std::future<void> change_done;
  scope_exit join ([&] ()
  {
    for (std::future<void> *done :
	 {
		 &flush_done, &change_done
	 })
      {
	if (done->valid ())
	  {
	    done->wait ();
	  }
      }
  });

  LOG_CS_ENTER (thread_p);
  scope_exit leave_log_cs ([] ()
  {
    LOG_CS_EXIT (thread_p);
  });
  ASSERT_NO_FATAL_FAILURE (start_flush_of_first_change (flush_done));

  pthread_mutex_lock (&log_Gl.chkpt_lsa_lock);
  const LOG_LSA save_chkpt_redo_lsa = log_Gl.chkpt_redo_lsa.load ();
  log_Gl.chkpt_redo_lsa.store (MAX_LSA);
  scope_exit release_change ([save_chkpt_redo_lsa] ()
  {
    log_Gl.chkpt_redo_lsa.store (save_chkpt_redo_lsa);
    pthread_mutex_unlock (&log_Gl.chkpt_lsa_lock);
  });

  std::promise<pid_t> writer_tid;
  change_done = m_writer.start ([&] (THREAD_ENTRY &entry)
  {
    writer_tid.set_value (static_cast<pid_t> (syscall (SYS_gettid)));
    change_page (entry, m_vpid, m_second_lsa);
  });
  const pid_t tid = writer_tid.get_future ().get ();
  ASSERT_TRUE (wait_until ([tid] ()
  {
    return is_waiting_for_mutex (tid, &log_Gl.chkpt_lsa_lock);
  }));
  ASSERT_TRUE (LSA_ISNULL (&unflushed_lsa ()));

  leave_log_cs.release ();
  LOG_CS_EXIT (thread_p);
  flush_done.wait ();
  ASSERT_NE (m_flush_error, NO_ERROR);
  ASSERT_TRUE (LSA_EQ (&unflushed_lsa (), &m_first_lsa));

  release_change.release ();
  log_Gl.chkpt_redo_lsa.store (save_chkpt_redo_lsa);
  pthread_mutex_unlock (&log_Gl.chkpt_lsa_lock);
  change_done.wait ();

  EXPECT_TRUE (LSA_EQ (&unflushed_lsa (), &m_first_lsa))
      << "unflushed " << m_unflushed_lsa.pageid << "|" << m_unflushed_lsa.offset
      << ", first change " << m_first_lsa.pageid << "|" << m_first_lsa.offset
      << ", second change " << m_second_lsa.pageid << "|" << m_second_lsa.offset;
}

/* The change at L2 is complete before the write fails. */
TEST_F (PgbufOldestUnflushLsa, FailedFlushAfterStoreOfNewLsa)
{
  read_only_volume read_only (m_vpid.volid);
  ASSERT_TRUE (read_only.is_ready ());

  std::future<void> flush_done;
  scope_exit join ([&flush_done] ()
  {
    if (flush_done.valid ())
      {
	flush_done.wait ();
      }
  });

  LOG_CS_ENTER (thread_p);
  scope_exit leave_log_cs ([] ()
  {
    LOG_CS_EXIT (thread_p);
  });
  ASSERT_NO_FATAL_FAILURE (start_flush_of_first_change (flush_done));

  ASSERT_NO_FATAL_FAILURE (change_page (*thread_p, m_vpid, m_second_lsa));
  ASSERT_TRUE (LSA_EQ (&unflushed_lsa (), &m_second_lsa));

  leave_log_cs.release ();
  LOG_CS_EXIT (thread_p);
  flush_done.wait ();
  ASSERT_NE (m_flush_error, NO_ERROR);
  EXPECT_TRUE (LSA_EQ (&unflushed_lsa (), &m_first_lsa));
}

/* The write succeeds: only the change at L2 is not on disk, and the next flush writes it too. */
TEST_F (PgbufOldestUnflushLsa, SuccessfulFlushLeavesNewLsa)
{
  std::future<void> flush_done;
  scope_exit join ([&flush_done] ()
  {
    if (flush_done.valid ())
      {
	flush_done.wait ();
      }
  });

  LOG_CS_ENTER (thread_p);
  scope_exit leave_log_cs ([] ()
  {
    LOG_CS_EXIT (thread_p);
  });
  ASSERT_NO_FATAL_FAILURE (start_flush_of_first_change (flush_done));

  ASSERT_NO_FATAL_FAILURE (change_page (*thread_p, m_vpid, m_second_lsa));

  leave_log_cs.release ();
  LOG_CS_EXIT (thread_p);
  flush_done.wait ();
  ASSERT_EQ (m_flush_error, NO_ERROR);
  EXPECT_TRUE (LSA_EQ (&unflushed_lsa (), &m_second_lsa));

  ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, m_page), NO_ERROR);
  EXPECT_TRUE (LSA_ISNULL (&unflushed_lsa ()));
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new ServerModeEnv ());
  return RUN_ALL_TESTS ();
}
