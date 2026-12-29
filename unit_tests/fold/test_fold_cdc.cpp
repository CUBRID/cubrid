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

// The CDC API (cubrid_log.h, libcubridcdc) on its fold session: the codes of its login, the log items it extracts,
// a START that takes the CDC session from a live consumer (that consumer's next call reads the lost connection, as
// develop's), and a consumer killed without END_SESSION. A consumer other than the test's own runs in a child process,
// since the API keeps one connection per process. With FOLD_CDC_SEATS the binary checks instead that a running
// consumer holds no seat of max_clients (develop's CDC channel held none).

#include "fold_test_env.hpp"

#include "cubrid_log.h"

#include <signal.h>
#include <sys/wait.h>

#include <chrono>
#include <thread>

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  int connect_as (const std::string &user, const std::string &password, const std::string &db = "")
  {
    std::string name = db.empty () ? R ().db : db;
    return cubrid_log_connect_server ((char *) "localhost", R ().port, &name[0], (char *) user.c_str (),
				      (char *) password.c_str ());
  }

  void sql (const std::string &statements)
  {
    const auto done = R ().csql ({"-c", statements}, "");
    ASSERT_EQ (done.status, 0) << done.output;
  }

  // A consumer in a child process: it reads one command letter at a time and answers the API's return code.
  //   c connect as dba, f find_lsa (now), x extract once, z finalize, q exit
  class consumer
  {
    public:
      consumer ()
      {
	int down[2], up[2];
	EXPECT_EQ (pipe (down), 0);
	EXPECT_EQ (pipe (up), 0);
	fflush (nullptr);
	m_pid = fork ();
	if (m_pid == 0)
	  {
	    close (down[1]);
	    close (up[0]);
	    serve (down[0], up[1]);
	    _exit (0);
	  }
	close (down[0]);
	close (up[1]);
	m_to = down[1];
	m_from = up[0];
      }

      ~consumer ()
      {
	close (m_to);
	close (m_from);
	if (m_pid > 0)
	  {
	    kill (m_pid, SIGKILL);
	    waitpid (m_pid, nullptr, 0);
	  }
      }

      int ask (char command)
      {
	char line[32] = "";
	size_t got = 0;
	EXPECT_EQ (write (m_to, &command, 1), 1);
	while (got < sizeof (line) - 1 && read (m_from, line + got, 1) == 1 && line[got] != '\n')
	  {
	    got++;
	  }
	line[got] = '\0';
	return got > 0 ? atoi (line) : 9999;
      }

      void kill9 ()
      {
	kill (m_pid, SIGKILL);
	waitpid (m_pid, nullptr, 0);
	m_pid = -1;
      }

    private:
      pid_t m_pid = -1;
      int m_to = -1, m_from = -1;

      static void serve (int in, int out)
      {
	uint64_t lsa = 0;
	char command;
	while (read (in, &command, 1) == 1)
	  {
	    int rc = 0;
	    switch (command)
	      {
	      case 'c':
		rc = connect_as ("dba", "");
		break;
	      case 'f':
	      {
		time_t now = time (nullptr);
		rc = cubrid_log_find_lsa (&now, &lsa);
	      }
	      break;
	      case 'x':
	      {
		CUBRID_LOG_ITEM *items = nullptr;
		int count = 0;
		rc = cubrid_log_extract (&lsa, &items, &count);
		if (rc >= 0 && items != nullptr)
		  {
		    cubrid_log_clear_log_item (items);
		  }
	      }
	      break;
	      case 'z':
		rc = cubrid_log_finalize ();
		break;
	      default:
		return;
	      }
	    const std::string line = std::to_string (rc) + "\n";
	    if (write (out, line.data (), line.size ()) != (ssize_t) line.size ())
	      {
		return;
	      }
	  }
      }
  };

#if !defined (FOLD_CDC_SEATS)
  // What the extraction from t0 holds, one line per item that is not a timer, until two calls bring none.
  std::vector<std::string> extract_from (time_t t0)
  {
    std::vector<std::string> seen;
    uint64_t lsa = 0;
    int empty = 0;

    EXPECT_EQ (cubrid_log_set_extraction_timeout (3), CUBRID_LOG_SUCCESS);
    EXPECT_EQ (connect_as ("dba", ""), CUBRID_LOG_SUCCESS);
    EXPECT_GE (cubrid_log_find_lsa (&t0, &lsa), 0);
    for (int round = 0; round < 40 && empty < 2; round++)
      {
	CUBRID_LOG_ITEM *items = nullptr;
	int count = 0;
	const int rc = cubrid_log_extract (&lsa, &items, &count);
	if (rc == CUBRID_LOG_SUCCESS_WITH_NO_LOGITEM || rc == CUBRID_LOG_EXTRACTION_TIMEOUT)
	  {
	    empty++;
	    continue;
	  }
	EXPECT_EQ (rc, CUBRID_LOG_SUCCESS);
	if (rc != CUBRID_LOG_SUCCESS)
	  {
	    break;
	  }
	bool only_timers = true;
	for (CUBRID_LOG_ITEM *it = items; it != nullptr; it = it->next)
	  {
	    if (it->data_item_type == 0)
	      {
		seen.push_back (std::string ("DDL ") + std::string (it->data_item.ddl.statement,
				it->data_item.ddl.statement_length));
		only_timers = false;
	      }
	    else if (it->data_item_type == 1)
	      {
		seen.push_back ("DML " + std::to_string (it->data_item.dml.dml_type) + " " + it->user);
		only_timers = false;
	      }
	  }
	empty = only_timers ? empty + 1 : 0;
	cubrid_log_clear_log_item (items);
      }
    EXPECT_EQ (cubrid_log_finalize (), CUBRID_LOG_SUCCESS);
    return seen;
  }
#endif
}

#if !defined (FOLD_CDC_SEATS)
// The codes develop's API returned for its login, and a password-protected member of the DBA group, which develop's
// challenge refused (its client hashed the password without the salt CBRD-27432 stores) and the session's login takes.
TEST (FoldCdc, LoginOutcomes)
{
  sql ("create user cdcg password 'gpw' groups dba; create user cdcn password 'npw'; create user cdcz;");

  EXPECT_EQ (connect_as ("dba", ""), CUBRID_LOG_SUCCESS);
  EXPECT_EQ (cubrid_log_finalize (), CUBRID_LOG_SUCCESS);
  EXPECT_EQ (connect_as ("cdcg", "gpw"), CUBRID_LOG_SUCCESS);
  EXPECT_EQ (cubrid_log_finalize (), CUBRID_LOG_SUCCESS);

  EXPECT_EQ (connect_as ("cdcg", "wrong"), CUBRID_LOG_FAILED_LOGIN);
  EXPECT_EQ (connect_as ("dba", "wrong"), CUBRID_LOG_FAILED_LOGIN);
  EXPECT_EQ (connect_as ("cdcn", "npw"), CUBRID_LOG_FAILED_LOGIN);
  EXPECT_EQ (connect_as ("cdcz", ""), CUBRID_LOG_FAILED_LOGIN);
  EXPECT_EQ (connect_as ("nosuchuser", "x"), CUBRID_LOG_FAILED_LOGIN);
  EXPECT_EQ (connect_as ("dba", "", "nosuchdb"), CUBRID_LOG_FAILED_CONNECT);
  EXPECT_EQ (cubrid_log_finalize (), CUBRID_LOG_INVALID_FUNC_CALL_STAGE);
}

// The rows and the DDL after t0, in their order, with the user that made each.
TEST (FoldCdc, ExtractsChanges)
{
  sql ("create user cdcu; create table cdcm (x int);");
  std::this_thread::sleep_for (std::chrono::seconds (2));
  const time_t t0 = time (nullptr);
  std::this_thread::sleep_for (std::chrono::seconds (2));
  sql ("create table cdct (a int primary key, b varchar(10)); insert into cdct values (1, 'x');"
       "update cdct set b = 'y' where a = 1; delete from cdct where a = 1;");
  const auto as_u = R ().csql ({"-c", "create table cdcut (q int)"}, "", "cdcu");
  ASSERT_EQ (as_u.status, 0) << as_u.output;

  const auto seen = extract_from (t0);
  std::string all;
  for (const auto &line : seen)
    {
      all += line + "\n";
    }
  const std::vector<std::string> expected =
  {
    "DDL create table cdct (a int primary key, b varchar(10))", "DML 0 DBA", "DML 1 DBA", "DML 2 DBA",
    "DDL create table cdcut (q int)"
  };
  size_t at = 0;
  for (const auto &line : seen)
    {
      if (at < expected.size () && line == expected[at])
	{
	  at++;
	}
    }
  EXPECT_EQ (at, expected.size ()) << all;
}

// A START of another client takes the CDC session from a live consumer: the consumer's next call reads the lost
// connection (-10) and its finalize fails (-3), as with develop's server, which closed its channel.
TEST (FoldCdc, TakeoverEndsOldOwner)
{
  consumer old;
  ASSERT_EQ (old.ask ('c'), CUBRID_LOG_SUCCESS);
  ASSERT_GE (old.ask ('f'), 0);

  EXPECT_EQ (cubrid_log_set_extraction_timeout (2), CUBRID_LOG_SUCCESS);
  ASSERT_EQ (connect_as ("dba", ""), CUBRID_LOG_SUCCESS);
  uint64_t lsa = 0;
  time_t now = time (nullptr);
  EXPECT_GE (cubrid_log_find_lsa (&now, &lsa), 0);

  EXPECT_EQ (old.ask ('x'), CUBRID_LOG_FAILED_CONNECT);
  EXPECT_EQ (old.ask ('z'), CUBRID_LOG_FAILED_DISCONNECT);

  // the new owner goes on
  CUBRID_LOG_ITEM *items = nullptr;
  int count = 0;
  const int rc = cubrid_log_extract (&lsa, &items, &count);
  EXPECT_TRUE (rc >= 0 || rc == CUBRID_LOG_EXTRACTION_TIMEOUT) << rc;
  if (items != nullptr)
    {
      cubrid_log_clear_log_item (items);
    }
  EXPECT_EQ (cubrid_log_finalize (), CUBRID_LOG_SUCCESS);
}

// A consumer killed without END_SESSION leaves the CDC session to the next START, which extracts from t0.
TEST (FoldCdc, KilledConsumerReconnects)
{
  consumer killed;
  ASSERT_EQ (killed.ask ('c'), CUBRID_LOG_SUCCESS);
  ASSERT_GE (killed.ask ('f'), 0);
  const time_t t0 = time (nullptr) - 1;
  killed.kill9 ();

  sql ("create table cdck (k int); insert into cdck values (7);");
  const auto seen = extract_from (t0);
  std::string all;
  bool insert_seen = false;
  for (const auto &line : seen)
    {
      all += line + "\n";
      insert_seen = insert_seen || line == "DML 0 DBA";
    }
  EXPECT_TRUE (insert_seen) << all;
}

// A time outside the log's own gives the oldest or the latest position, and the API tells so (CBRD-29216).
TEST (FoldCdc, FindLsaTellsAnAdjustedPosition)
{
  sql ("create table cdca (a int); insert into cdca values (1);");
  std::this_thread::sleep_for (std::chrono::seconds (2));
  const time_t covered = time (nullptr);
  std::this_thread::sleep_for (std::chrono::seconds (2));
  sql ("insert into cdca values (2);");

  const auto find = [] (time_t t)
  {
    uint64_t lsa = 0;
    EXPECT_EQ (connect_as ("dba", ""), CUBRID_LOG_SUCCESS);
    const int rc = cubrid_log_find_lsa (&t, &lsa);
    EXPECT_NE (lsa, (uint64_t) 0);
    EXPECT_EQ (cubrid_log_finalize (), CUBRID_LOG_SUCCESS);
    return rc;
  };
  EXPECT_EQ (find (covered), CUBRID_LOG_SUCCESS);
  EXPECT_EQ (find (1), CUBRID_LOG_SUCCESS_WITH_ADJUSTED_LSA);
  EXPECT_EQ (find (time (nullptr) + 3600), CUBRID_LOG_SUCCESS_WITH_ADJUSTED_LSA);
}

// The values of LOB columns, which the server sends in pieces, come out whole: longer than a piece, short and empty
// ones, and a BLOB whose bits no hexadecimal literal holds (CBRD-27764).
TEST (FoldCdc, ExtractsLobValues)
{
  sql ("create table cdcl (a int primary key, c clob, b blob);");
  std::this_thread::sleep_for (std::chrono::seconds (2));
  const time_t t0 = time (nullptr);
  std::this_thread::sleep_for (std::chrono::seconds (2));
  sql ("insert into cdcl values (1, char_to_clob (repeat ('abcdefgh', 50000)), bit_to_blob (X'0123456789abcdef'));"
       "insert into cdcl values (2, char_to_clob (''), bit_to_blob (B'101'));");

  std::string big;
  for (int i = 0; i < 50000; i++)
    {
      big += "abcdefgh";
    }
  const std::vector<std::vector<std::string>> expected =
  {
    {big, "X'0123456789abcdef'"}, {"", "B'101'"}
  };

  uint64_t lsa = 0;
  time_t from = t0;
  size_t rows = 0;
  EXPECT_EQ (cubrid_log_set_extraction_timeout (3), CUBRID_LOG_SUCCESS);
  ASSERT_EQ (connect_as ("dba", ""), CUBRID_LOG_SUCCESS);
  ASSERT_GE (cubrid_log_find_lsa (&from, &lsa), 0);
  for (int round = 0; round < 40 && rows < expected.size (); round++)
    {
      CUBRID_LOG_ITEM *items = nullptr;
      int count = 0;
      const int rc = cubrid_log_extract (&lsa, &items, &count);
      if (rc == CUBRID_LOG_EXTRACTION_TIMEOUT)
	{
	  continue;
	}
      ASSERT_GE (rc, 0);
      for (CUBRID_LOG_ITEM *it = items; it != nullptr && rows < expected.size (); it = it->next)
	{
	  if (it->data_item_type != 1)
	    {
	      continue;
	    }
	  const DML &dml = it->data_item.dml;
	  ASSERT_EQ (dml.num_changed_column, 3);
	  for (int i = 1; i < 3; i++)
	    {
	      uint64_t length = 0;
	      ASSERT_EQ (cubrid_log_get_column_data_length (it, 0, i, &length), CUBRID_LOG_SUCCESS);
	      ASSERT_EQ ((uint64_t) dml.changed_column_data_len[i], length);
	      EXPECT_TRUE (std::string (dml.changed_column_data[i], length) == expected[rows][i - 1])
		  << "row " << rows << " column " << i << " length " << length;
	    }
	  rows++;
	}
      if (items != nullptr)
	{
	  EXPECT_EQ (cubrid_log_clear_log_item (items), CUBRID_LOG_SUCCESS);
	}
    }
  EXPECT_EQ (rows, expected.size ());
  EXPECT_EQ (cubrid_log_finalize (), CUBRID_LOG_SUCCESS);
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv,
			     new server_environment ("ftcdc", std::string (root::SESSION_PARAMETERS) +
				 "supplemental_log=1\n"));
}

#else /* FOLD_CDC_SEATS */

// A running consumer beside max_clients csql sessions: every csql gets in (develop's CDC channel held no seat), the
// next csql is refused, and a CDC login then is refused too (develop's login needed a seat: -10).
TEST (FoldCdcSeats, ConsumerHoldsNoSeat)
{
  consumer running;
  ASSERT_EQ (running.ask ('c'), CUBRID_LOG_SUCCESS);
  ASSERT_GE (running.ask ('f'), 0);

  std::vector<pid_t> sleepers;
  for (int i = 0; i < 10; i++)
    {
      fflush (nullptr);
      const pid_t pid = fork ();
      if (pid == 0)
	{
	  const auto slept = R ().csql ({"-c", "select sleep (12) from db_root"}, "");
	  _exit (slept.status == 0 ? 0 : 1);
	}
      sleepers.push_back (pid);
    }
  std::this_thread::sleep_for (std::chrono::seconds (6));

  const auto eleventh = R ().csql ({"-c", "select 1 from db_root"}, "");
  EXPECT_NE (eleventh.status, 0) << eleventh.output;
  EXPECT_EQ (connect_as ("dba", ""), CUBRID_LOG_FAILED_CONNECT);

  int in = 0;
  for (pid_t pid : sleepers)
    {
      int status = 0;
      waitpid (pid, &status, 0);
      in += (WIFEXITED (status) && WEXITSTATUS (status) == 0) ? 1 : 0;
    }
  EXPECT_EQ (in, 10);
  EXPECT_EQ (running.ask ('z'), CUBRID_LOG_SUCCESS);
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv,
			     new server_environment ("ftcdcs", std::string (root::SESSION_PARAMETERS) +
				 "supplemental_log=1\nmax_clients=10\nreserved_dba_clients=0\n"));
}

#endif /* FOLD_CDC_SEATS */
