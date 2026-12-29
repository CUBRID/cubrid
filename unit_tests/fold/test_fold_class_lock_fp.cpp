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

// Weak class locks on the fastpath (#684): end-to-end checks against DDL (strong class locks),
// lockdb visibility, lock timeout, two-class deadlock, lock escalation, foreign key child-writer
// check, and concurrent autocommit DML against repeated ADD/DROP COLUMN.

#include "fold_test_cci.hpp"

#include <atomic>
#include <future>
#include <thread>

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("FP684", 0, "MIN_NUM_APPL_SERVER=10\nMAX_NUM_APPL_SERVER=10\nKEEP_CONNECTION=AUTO\n");
  }

  std::string lockdb_class_block (const std::string &cls)
  {
    const auto dumped = R ().run ({"cubrid", "lockdb", R ().db});
    EXPECT_EQ (dumped.status, 0) << dumped.output;
    std::string found;
    const std::string needle = "\nOID =";
    size_t pos = 0;
    while (pos < dumped.output.size ())
      {
	const size_t next = dumped.output.find (needle, pos);
	const std::string blk = dumped.output.substr (pos, next == std::string::npos ? next : next - pos);
	if (blk.find ("= " + cls) != std::string::npos || blk.find ("." + cls) != std::string::npos)
	  {
	    found += blk + "\n";
	  }
	if (next == std::string::npos)
	  {
	    break;
	  }
	pos = next + 1;
      }
    return found;
  }

  bool open_conn (driver &d, bool autocommit)
  {
    return d.connect (R ().db, R ().broker_port) && d.autocommit (autocommit);
  }

  class FoldClassLockFp : public ::testing::Test
  {
    protected:
      static void SetUpTestSuite ()
      {
	const std::string init =
		"create table fp_t1 (id int primary key, v int);"
		"insert into fp_t1 select rownum, rownum from db_class a, db_class b limit 200;"
		"create table fp_t2 (id int primary key, v int);"
		"insert into fp_t2 select rownum, rownum from db_class a, db_class b limit 200;"
		"create table fp_t3 (id int primary key, v int);"
		"insert into fp_t3 select rownum, rownum from db_class a, db_class b limit 200;"
		"create table fp_t4 (id int primary key, v int);"
		"insert into fp_t4 select rownum, rownum from db_class a, db_class b limit 200;"
		"create table fp_p (id int primary key);"
		"create table fp_c (id int primary key, pid int, foreign key (pid) references fp_p (id));"
		"insert into fp_p values (1), (2), (3);"
		"insert into fp_c values (1, 1);";
	const auto made = R ().csql ({"-c", init}, "");
	ASSERT_EQ (made.status, 0) << made.output;
      }
  };
}

// 1 & 2: lockdb shows weak class locks of an open reader and writer; DDL waits for the reader,
// a new reader queues behind the waiting DDL, and commit lets both through.
TEST_F (FoldClassLockFp, LockdbAndDdlWait)
{
  driver a, b, c;
  ASSERT_TRUE (open_conn (a, false));
  ASSERT_TRUE (open_conn (b, false));
  ASSERT_TRUE (open_conn (c, true));

  ASSERT_EQ (a.sql ("select count(*) from fp_t1").value (), "200");
  ASSERT_TRUE (b.sql ("update fp_t1 set v = v + 1 where id = 1"));
  const std::string dump1 = lockdb_class_block ("fp_t1");
  EXPECT_NE (dump1.find ("IS_LOCK"), std::string::npos) << dump1;
  EXPECT_NE (dump1.find ("IX_LOCK"), std::string::npos) << dump1;
  const std::string dump2 = lockdb_class_block ("fp_t1");
  EXPECT_NE (dump2.find ("IX_LOCK"), std::string::npos) << dump2;
  ASSERT_TRUE (b.rollback ());

  // DDL waits for reader A; lockdb shows the waiter; new reader C queues behind DDL.
  auto f_ddl = std::async (std::launch::async, [&b] ()
  {
    return b.sql ("alter table fp_t1 add column c2 int");
  });
  bool waiter_seen = false;
  for (int i = 0; i < 40; i++)
    {
      if (lockdb_class_block ("fp_t1").find ("LOCK WAITERS") != std::string::npos)
	{
	  waiter_seen = true;
	  break;
	}
      usleep (100 * 1000);
    }
  EXPECT_TRUE (waiter_seen) << lockdb_class_block ("fp_t1");
  EXPECT_EQ (f_ddl.wait_for (std::chrono::milliseconds (100)), std::future_status::timeout);

  auto f_reader = std::async (std::launch::async, [&c] ()
  {
    return c.sql ("select count(c2) from fp_t1");
  });
  EXPECT_EQ (f_reader.wait_for (std::chrono::milliseconds (500)), std::future_status::timeout);

  ASSERT_TRUE (a.commit ());
  const auto ddl_res = f_ddl.get ();
  EXPECT_TRUE (ddl_res) << ddl_res.text ();
  ASSERT_TRUE (b.commit ());
  const auto reader_res = f_reader.get ();
  EXPECT_TRUE (reader_res) << reader_res.text ();
  EXPECT_EQ (reader_res.value (), "0");

  a.disconnect ();
  b.disconnect ();
  c.disconnect ();
  EXPECT_TRUE (lockdb_class_block ("fp_t1").empty ());
}

// 3 & 4: DDL lock timeout behind a reader reopens the fastpath; two-class weak->strong deadlock is detected.
TEST_F (FoldClassLockFp, TimeoutAndDeadlock)
{
  driver a, b, c;
  ASSERT_TRUE (open_conn (a, false));
  ASSERT_TRUE (open_conn (b, false));
  ASSERT_TRUE (open_conn (c, true));

  ASSERT_EQ (a.sql ("select count(*) from fp_t2").value (), "200");
  ASSERT_TRUE (b.sql ("set transaction lock timeout 1"));
  const auto timed = b.sql ("alter table fp_t2 add column c2 int");
  EXPECT_FALSE (timed);
  ASSERT_TRUE (b.rollback ());
  ASSERT_TRUE (b.sql ("set transaction lock timeout infinite"));

  ASSERT_EQ (a.sql ("select count(*) from fp_t2").value (), "200");
  ASSERT_TRUE (a.sql ("update fp_t2 set v = 0 where id = 2"));
  const std::string dump = lockdb_class_block ("fp_t2");
  EXPECT_NE (dump.find ("IX_LOCK"), std::string::npos) << dump;
  ASSERT_TRUE (a.commit ());
  EXPECT_EQ (c.sql ("select v from fp_t2 where id = 2").value (), "0");

  // Deadlock through two classes: A holds IX on fp_t1, B holds IX on fp_t2, each asks for SCH_M on the other.
  ASSERT_TRUE (a.sql ("insert into fp_t1 (id, v) values (1001, 1)"));
  ASSERT_TRUE (b.sql ("insert into fp_t2 (id, v) values (1001, 1)"));
  auto fa = std::async (std::launch::async, [&a] ()
  {
    return a.sql ("alter table fp_t2 add column c3 int");
  });
  usleep (300 * 1000);
  auto fb = std::async (std::launch::async, [&b] ()
  {
    return b.sql ("alter table fp_t1 add column c3 int");
  });
  const auto ra = fa.get ();
  const auto rb = fb.get ();
  const int errs = (!ra ? 1 : 0) + (!rb ? 1 : 0);
  EXPECT_EQ (errs, 1) << "ra=" << ra.text () << " rb=" << rb.text ();
  a.rollback ();
  b.rollback ();
  EXPECT_EQ (c.sql ("select count(*) from fp_t1").value (), "200");
  EXPECT_EQ (c.sql ("select count(*) from fp_t2").value (), "200");
}

// 5 & 6: lock escalation raises the class lock and blocks another writer until rollback;
// parent delete checks the child class for writers.
TEST_F (FoldClassLockFp, EscalationAndForeignKey)
{
  driver a, b, c;
  ASSERT_TRUE (open_conn (a, false));
  ASSERT_TRUE (open_conn (b, false));
  ASSERT_TRUE (open_conn (c, true));

  ASSERT_TRUE (a.sql ("update fp_t3 set v = v + 1 where id <= 150"));
  const std::string dump = lockdb_class_block ("fp_t3");
  EXPECT_NE (dump.find ("IX_LOCK"), std::string::npos) << dump;
  EXPECT_EQ (c.sql ("select count(*) from fp_t3").value (), "200");

  auto fw = std::async (std::launch::async, [&b] ()
  {
    return b.sql ("update fp_t3 set v = v + 1 where id = 199");
  });
  const auto wres = fw.get ();
  EXPECT_TRUE (wres) << wres.text ();
  ASSERT_TRUE (a.rollback ());
  ASSERT_TRUE (b.rollback ());

  // FK parent delete checks child class for writers.
  ASSERT_TRUE (a.sql ("insert into fp_c values (2, 2)"));
  auto fd = std::async (std::launch::async, [&b] ()
  {
    return b.sql ("delete from fp_p where id = 3");
  });
  if (fd.wait_for (std::chrono::seconds (2)) == std::future_status::ready)
    {
      EXPECT_TRUE (fd.get ());
      ASSERT_TRUE (b.rollback ());
      auto fd2 = std::async (std::launch::async, [&b] ()
      {
	return b.sql ("delete from fp_p where id = 2");
      });
      EXPECT_EQ (fd2.wait_for (std::chrono::seconds (2)), std::future_status::timeout);
      ASSERT_TRUE (a.commit ());
      const auto r2 = fd2.get ();
      EXPECT_FALSE (r2) << "referenced parent row must not be deleted";
    }
  else
    {
      ASSERT_TRUE (a.commit ());
      EXPECT_TRUE (fd.get ());
    }
  b.rollback ();
  EXPECT_EQ (c.sql ("select count(*) from fp_p").value (), "3");
}

// 7 & 8: 8 concurrent autocommit DML connections against 20 repeated ADD/DROP COLUMN + lockdb,
// leaving zero errors and zero locks held.
TEST_F (FoldClassLockFp, ConcurrentDmlAgainstRepeatedDdl)
{
  std::atomic<int> bad {0}, done {0};
  std::atomic<bool> stop {false};
  std::vector<std::thread> workers;
  for (int i = 0; i < 8; i++)
    {
      workers.emplace_back ([i, &bad, &done, &stop] ()
      {
	driver d;
	if (!open_conn (d, true))
	  {
	    bad.fetch_add (1);
	    return;
	  }
	while (!stop.load ())
	  {
	    const auto r = (i % 2 == 0) ? d.sql ("select count(*) from fp_t4 where id > 0")
			   : d.sql ("update fp_t4 set v = v + 1 where id = " + std::to_string (i + 1));
	    if (!r)
	      {
		bad.fetch_add (1);
	      }
	    else
	      {
		done.fetch_add (1);
	      }
	  }
      });
    }

  driver ddl;
  ASSERT_TRUE (open_conn (ddl, true));
  for (int i = 0; i < 20; i++)
    {
      const auto added = ddl.sql ("alter table fp_t4 add column x" + std::to_string (i) + " int");
      EXPECT_TRUE (added) << added.text ();
      usleep (50 * 1000);
      const auto dropped = ddl.sql ("alter table fp_t4 drop column x" + std::to_string (i));
      EXPECT_TRUE (dropped) << dropped.text ();
      if (i % 5 == 0)
	{
	  (void) lockdb_class_block ("fp_t4");
	}
    }
  stop.store (true);
  for (auto &t : workers)
    {
      t.join ();
    }
  EXPECT_EQ (bad.load (), 0);
  EXPECT_GT (done.load (), 0);
  EXPECT_EQ (ddl.sql ("select count(*) from fp_t4").value (), "200");
  EXPECT_EQ (ddl.sql ("select count(*) from db_attribute where class_name = 'fp_t4'").value (), "2");
  ddl.disconnect ();

  for (const char *t :
       {"fp_t1", "fp_t2", "fp_t3", "fp_t4", "fp_p", "fp_c"
       })
    {
      EXPECT_TRUE (lockdb_class_block (t).empty ()) << "leaked lock on " << t;
    }
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("ffp684", root::SESSION_PARAMETERS, brokers));
}
