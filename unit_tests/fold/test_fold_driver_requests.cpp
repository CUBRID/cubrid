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

// Requests that a driver would not send, from a logged-in driver of protocol version 13 made by hand: positions,
// column numbers, sizes and handles outside the result, arguments that are cut. A CAS that read them ended alone; the
// server answers each with an error and goes on.

#include "fold_test_env.hpp"
#include "fold_test_wire.hpp"

using namespace fold_test;

namespace
{
  const int ER_ARGS = -10004;			// CAS_ER_ARGS
  const int ER_NO_MORE_RESULT_SET = -10022;	// CAS_ER_NO_MORE_RESULT_SET
  const int ER_INVALID_CURSOR_POS = -10102;	// CAS_ER_INVALID_CURSOR_POS
  const int ER_SET_INVALID_INDEX = -309;
  const int ER_TR_REJECTED = -517;
  const int BIG = 2147483647;

  enum
  {
    END_TRAN = 1, PREPARE = 2, EXECUTE = 3, FETCH = 8, SCHEMA_INFO = 9, OID_PUT = 11, OID_CMD = 17, COLLECTION = 18, EXECUTE_BATCH = 20, CURSOR_UPDATE = 22,
    GET_GENERATED_KEYS = 34, LOBFILE_NEW = 35, LOBFILE_WRITE = 36, LOBFILE_READ = 37, PREPARE_AND_EXECUTE = 41
  };

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("DREQ", 0, "");
  }

  std::string arg (const std::string &bytes)
  {
    return wire::be32 ((uint32_t) bytes.size ()) + bytes;
  }

  std::string arg_int (int v)
  {
    return arg (wire::be32 ((uint32_t) v));
  }

  std::string arg_byte (int v)
  {
    return arg (std::string (1, (char) v));
  }

  std::string arg_str (const std::string &text)
  {
    return arg (text + std::string (1, '\0'));
  }

  class driver
  {
    public:
      std::string reply;	// the last one

      driver (const std::string &user = "dba")
      {
	m_socket = wire::connection::to_port (R ().broker_port, 15);
	m_socket.send (std::string ("CUBRK") + std::string ("\x03\x4d\xc0\x00\x00", 5));
	if (wire::get_be32 (m_socket.read (4), 0) != 0)
	  {
	    throw std::runtime_error ("broker ack is not 0");
	  }
	m_socket.send (wire::db_info (R ().db, user));
	const std::string head = m_socket.read (8);
	if (m_socket.read (wire::get_be32 (head, 0)).size () != 36)
	  {
	    throw std::runtime_error ("connect refused");
	  }
      }

      // the first integer of the reply, or the error code
      int request (int function, const std::string &args = "")
      {
	const std::string body = std::string (1, (char) function) + args;
	m_socket.send (wire::be32 ((uint32_t) body.size ()) + std::string ("\x00\xff\xff\xff", 4) + body);
	const std::string head = m_socket.read (8);
	reply = m_socket.read (wire::get_be32 (head, 0));
	const int value = (int) wire::get_be32 (reply, 0);
	return value < 0 && reply.size () >= 8 ? (int) wire::get_be32 (reply, 4) : value;
      }

      int prepare (const std::string &sql, int flag = 0)
      {
	return request (PREPARE, arg_str (sql) + arg_byte (flag) + arg_byte (0));
      }

      int execute (int handle)
      {
	return request (EXECUTE, arg_int (handle) + arg_byte (0) + arg_int (0) + arg_int (0) + arg ("") + arg_byte (0)
			+ arg_byte (0) + arg_byte (0) + arg (std::string (8, '\0')) + arg_int (0));
      }

      int run (const std::string &sql, int *handle = nullptr, int flag = 0)
      {
	const int h = prepare (sql, flag);
	if (handle != nullptr)
	  {
	    *handle = h;
	  }
	return h > 0 ? execute (h) : h;
      }

      int commit ()
      {
	return request (END_TRAN, arg_byte (1));
      }

    private:
      wire::connection m_socket;
  };
}

class FoldDriverRequests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      const auto made = R ().csql ({"-c", "create table u (a int auto_increment primary key, b varchar (20), s sequence (int)) "
				    "dont_reuse_oid; insert into u (b, s) values ('one', {1, 2, 3}), ('two', {4}); "
				    "create table p (a int) partition by hash (a) partitions 2; create table tg (a int); create table ts (a int); insert into ts values (1), (2); create trigger ts_wait before update on ts if sleep (case when new.a = 1 then 0.2 else 25 end) = 0 execute print 'slept'; create trigger tg_no before insert on tg if new.a < 0 execute reject; "
				    "grant select, insert on tg to public;"}, "");
      ASSERT_EQ (made.status, 0) << made.output;
    }

    void SetUp () override
    {
      m_server = R ().server_pid ();
    }

    // the server that the test began with still answers a new driver
    void TearDown () override
    {
      EXPECT_EQ (R ().server_pid (), m_server);
      driver d;
      EXPECT_EQ (d.run ("select 1"), 1);
    }

  private:
    pid_t m_server = 0;
};

TEST_F (FoldDriverRequests, CursorUpdateStaysInTheResult)
{
  const int UPDATABLE = 0x02;
  driver d;
  int h;
  ASSERT_EQ (d.run ("select a, b from u", &h, UPDATABLE), 2);
  const auto update = [&d, h] (int position, int column)
  {
    return d.request (CURSOR_UPDATE, arg_int (h) + arg_int (position) + arg_int (column) + arg_byte (2) + arg_str ("new"));
  };
  EXPECT_EQ (update (1, 2), 0);
  for (int column :
       {
	       0, 3, -1, 100000, BIG, -BIG - 1
       })
    {
      EXPECT_EQ (update (1, column), ER_ARGS) << column;
    }
  for (int position :
       {
	       0, 3, -5, BIG
       })
    {
      EXPECT_EQ (update (position, 2), ER_INVALID_CURSOR_POS) << position;
    }
}

// A row that is read through a view is updated as by an UPDATE of the view.
TEST_F (FoldDriverRequests, RowOfAViewFollowsItsCheckOption)
{
  const int UPDATABLE = 0x02, ER_CHECK_OPTION = -495;
  const auto made = R ().csql ({"-c", "create table vr (a int primary key, b varchar (20)) dont_reuse_oid; "
				"insert into vr values (1, 'one'), (20, 'other'); "
				"create view vr_low as select a, b from vr where a < 10 with check option"}, "");
  ASSERT_EQ (made.status, 0) << made.output;
  driver d;
  int h;
  ASSERT_EQ (d.run ("select a, b from vr_low", &h, UPDATABLE), 1);
  const auto update = [&d, h] (const std::string &a)
  {
    return d.request (CURSOR_UPDATE, arg_int (h) + arg_int (1) + arg_int (1) + arg_byte (2) + arg_str (a)
		      + arg_int (2) + arg_byte (2) + arg_str ("new"));
  };
  EXPECT_EQ (update ("9"), 0) << "the last value inside the view";
  EXPECT_EQ (update ("10"), ER_CHECK_OPTION);
  ASSERT_EQ (d.commit (), 0);
  const auto rows = R ().csql ({"-l", "-c", "select group_concat (cast (a as varchar) || b order by 1) as r from vr"},
			       "");
  EXPECT_NE (rows.output.find ("'20other,9new'"), std::string::npos) << rows.output;
}

// A request that ends with an error leaves no change in the transaction, as a statement: not the columns before the one
// that failed, and not the row when an action after the change failed.
TEST_F (FoldDriverRequests, AnErrorLeavesNoChange)
{
  const int INCLUDE_OID = 0x01, UPDATABLE = 0x02, OID_DROP = 1, TYPE_CHAR = 2;
  const auto made = R ().csql ({"-c", "create table ev (a int primary key, b int) dont_reuse_oid; "
				"insert into ev values (1, 10), (2, 20); create table evk (k int primary key); insert into evk values (1); "
				"create trigger ev_u after update on ev if obj.b = 7 execute insert into evk values (1); "
				"create trigger ev_d after delete on ev execute insert into evk values (1)"}, "");
  ASSERT_EQ (made.status, 0) << made.output;
  driver d;
  int h;
  ASSERT_EQ (d.run ("select a, b from ev order by a", &h, INCLUDE_OID | UPDATABLE), 2);
  ASSERT_EQ (d.request (FETCH, arg_int (h) + arg_int (1) + arg_int (1) + arg_byte (0) + arg_int (0)), 0);
  ASSERT_GE (d.reply.size (), 20u);
  const std::string oid = arg (d.reply.substr (12, 8));
  const auto unchanged = [&d] (const std::string &what)
  {
    ASSERT_EQ (d.commit (), 0) << what;
    const auto rows = R ().csql ({"-l", "-c", "select group_concat (a || ':' || b order by 1) as r from ev"}, "");
    EXPECT_NE (rows.output.find ("'1:10,2:20'"), std::string::npos) << what << rows.output;
  };
  const auto column = [] (const std::string &name, const std::string &value)
  {
    return name + arg_byte (TYPE_CHAR) + arg_str (value);
  };
  EXPECT_LT (d.request (CURSOR_UPDATE, arg_int (h) + arg_int (1) + column (arg_int (2), "11") + column (arg_int (1),
			"2")), 0);
  unchanged ("the second column of the cursor has a key that exists");
  EXPECT_LT (d.request (CURSOR_UPDATE, arg_int (h) + arg_int (1) + column (arg_int (2), "7")), 0);
  unchanged ("the action after the update of the cursor failed");
  EXPECT_LT (d.request (OID_PUT, oid + column (arg_str ("b"), "7")), 0);
  unchanged ("the action after the update by OID failed");
  EXPECT_LT (d.request (OID_CMD, arg_byte (OID_DROP) + oid), 0);
  unchanged ("the action after the drop by OID failed");
}

TEST_F (FoldDriverRequests, OnlyAnInsertHasGeneratedKeys)
{
  driver d;
  int h;
  ASSERT_EQ (d.run ("insert into u (b) values ('k')", &h), 1);
  EXPECT_EQ (d.request (GET_GENERATED_KEYS, arg_int (h)), 0);
  for (const char *sql :
       {"select a, b from u", "select b from u", "select s from u", "select 1.5", "values (1)",
	"update u set b = 'z'", "show tables"
       })
    {
      ASSERT_GE (d.run (sql, &h), 0) << sql;
      EXPECT_EQ (d.request (GET_GENERATED_KEYS, arg_int (h)), ER_NO_MORE_RESULT_SET) << sql;
    }
  h = d.prepare ("insert into u (b) values ('k')");
  ASSERT_GT (h, 0);
  EXPECT_EQ (d.request (GET_GENERATED_KEYS, arg_int (h)), ER_NO_MORE_RESULT_SET) << "not executed";
}

TEST_F (FoldDriverRequests, SequenceIndexHasALimit)
{
  const int INCLUDE_OID = 0x01, SEQ_DROP = 5, SEQ_INSERT = 6, SEQ_PUT = 7, TYPE_INT = 8;
  driver d;
  int h;
  ASSERT_EQ (d.run ("select a from u where a = 1", &h, INCLUDE_OID), 1);
  ASSERT_EQ (d.request (FETCH, arg_int (h) + arg_int (1) + arg_int (1) + arg_byte (0) + arg_int (0)), 0);
  ASSERT_GE (d.reply.size (), 20u);
  const std::string oid = arg (d.reply.substr (12, 8));	// after the result code, the count and the row's position
  const auto put = [&d, &oid] (int command, int index)
  {
    return d.request (COLLECTION, arg_byte (command) + oid + arg_int (index) + arg_str ("s") + arg_byte (
			      TYPE_INT) + arg_int (9));
  };
  for (int command :
       {
	       SEQ_PUT, SEQ_INSERT
       })
    {
      EXPECT_EQ (put (command, 1), 0);
      EXPECT_EQ (put (command, 10), 0) << "the elements between are NULL";
      for (int index :
	   {
		   0, -1, 200000000, BIG, -BIG - 1
	   })
	{
	  EXPECT_EQ (put (command, index), ER_SET_INVALID_INDEX) << index;
	}
    }
  EXPECT_EQ (d.request (COLLECTION, arg_byte (SEQ_DROP) + oid + arg_int (1) + arg_str ("s")), 0);
  EXPECT_EQ (d.request (COLLECTION, arg_byte (SEQ_DROP) + oid + arg_int (BIG) + arg_str ("s")), ER_SET_INVALID_INDEX);
}

TEST_F (FoldDriverRequests, LobFileReadIsBounded)
{
  const int TYPE_BFILE = 35;
  driver d;
  const int size = d.request (LOBFILE_NEW, arg_int (TYPE_BFILE));
  ASSERT_GT (size, 16);
  const std::string lob = d.reply.substr (4, (size_t) size), start = arg (std::string (8, '\0'));
  ASSERT_EQ (d.request (LOBFILE_WRITE, arg (lob) + start + arg ("0123456789")), 10);
  const auto read = [&d, &start] (const std::string &handle, int bytes)
  {
    return d.request (LOBFILE_READ, arg (handle) + start + arg_int (bytes));
  };
  EXPECT_EQ (read (lob, 0), 0);
  for (int bytes :
       {
	       10, 99, 1000000, BIG - 3, BIG
       })
    {
      EXPECT_EQ (read (lob, bytes), 10) << bytes;
      EXPECT_EQ (d.reply.size (), 14u) << bytes;
    }
  EXPECT_EQ (read (lob, -1), ER_ARGS);
  EXPECT_EQ (read ("", 10), ER_ARGS);
  EXPECT_EQ (read (lob.substr (0, lob.size () - 4), 10), ER_ARGS) << "a locator without its end";
  EXPECT_EQ (read (lob.substr (0, 12) + wire::be32 (100000) + lob.substr (16), 10),
	     ER_ARGS) << "a size past the argument";
  EXPECT_EQ (read (lob.substr (0, 12) + wire::be32 (0), 10), ER_ARGS) << "no locator";
}

TEST_F (FoldDriverRequests, CutArgumentsAreRefused)
{
  driver d;
  EXPECT_EQ (d.request (PREPARE, arg ("") + arg_byte (0) + arg_byte (0)), ER_ARGS);
  EXPECT_EQ (d.request (PREPARE_AND_EXECUTE), ER_ARGS);
  EXPECT_EQ (d.request (PREPARE_AND_EXECUTE, arg_int (BIG) + arg_str ("select 1")), ER_ARGS);
  EXPECT_EQ (d.request (EXECUTE_BATCH), ER_ARGS);
  EXPECT_EQ (d.request (SCHEMA_INFO, arg_int (1) + arg_str ("t") + arg_str ("") + arg_byte (0)),
	     ER_ARGS) << "no shard id";
  EXPECT_EQ (d.request (EXECUTE_BATCH, arg_byte (0) + arg_int (0) + arg ("")), 0) << "each statement has its own error";
  EXPECT_EQ (d.run ("select 1"), 1);
  // an argument with a negative size: no request, the connection ends
  EXPECT_THROW ({ d.request (FETCH, wire::be32 ((uint32_t) - 1) + "abcde"); d.run ("select 1"); }, std::runtime_error);
}

// csql --no-trigger-action is a flag of csql's request; a driver's session that sends it keeps its triggers.
TEST_F (FoldDriverRequests, DriverSessionKeepsItsTriggers)
{
  const int CSQL_REQUEST = 55, SUB_EXECUTE = 1;
  for (const char *user :
       {"dba", "public"
       })
    {
      driver d (user);
      d.request (CSQL_REQUEST, arg_int (SUB_EXECUTE) + arg_int (0) + arg_int (0) + arg_int (1) + arg_int (0) + arg_str ("")
		 + arg_str ("") + arg_str ("") + arg_str ("insert into dba.tg values (-2)"));
      EXPECT_EQ (d.run ("insert into dba.tg values (-1)"), ER_TR_REJECTED) << user;
      int h;
      EXPECT_EQ (d.run ("select a from dba.tg", &h), 0) << user;
      d.commit ();
    }
  const auto csql = R ().csql ({"--no-trigger-action", "-c", "insert into tg values (-3); delete from tg;"}, "");
  EXPECT_EQ (csql.status, 0) << "csql's own session: " << csql.output;
}

// A function that a statement calls writes the objects of a class with a trigger through the client half: what the
// thread remembers of the classes it may write is no reason to refuse the end of the session.
TEST_F (FoldDriverRequests, SessionEndsAfterAFunctionWroteObjects)
{
  const auto made = R ().csql ({"-c", "create table ow_a (a int); create table ow_b (a int); create table ow_c (a int); "
				"create trigger ow_tg before insert on ow_b execute insert into ow_c values (1); "
				"create or replace function ow_f (x int) return int as begin "
				"insert into ow_b values (x); return x; end"}, "");
  ASSERT_EQ (made.status, 0) << made.output;
  const auto written = R ().csql ({"-c", "insert into ow_a values (ow_f (1))"}, "");
  EXPECT_EQ (written.status, 0) << written.output;
  const auto rows = R ().csql ({"-c", "select a.a + b.a + c.a from ow_a a, ow_b b, ow_c c"}, "");
  EXPECT_NE (rows.output.find (" 3"), std::string::npos) << rows.output;
}

// The condition of a trigger is evaluated between two requests of the session: its SLEEP waits there, and a kill
// ends it.
TEST_F (FoldDriverRequests, KillEndsTheSleepOfATrigger)
{
  driver d;
  ASSERT_EQ (d.run ("update ts set a = 1 where a = 1"), 1) << "a short wait ends by itself";
  ASSERT_EQ (d.commit (), 0);
  int code = 0;
  const auto from = std::chrono::steady_clock::now ();
  std::thread waits ([&d, &code] ()
  {
    try
      {
	code = d.run ("update ts set a = 2 where a = 2");
      }
    catch (const std::exception &)
      {
	code = -1;		// the kill ended the connection
      }
  });
  usleep (1000 * 1000);
  const auto killed = R ().run ({"cubrid", "killtran", "-f", "--kill-program-name=dreq_cub_cas_1", R ().db});
  waits.join ();
  EXPECT_LT (code, 0) << killed.output;
  EXPECT_LT (std::chrono::steady_clock::now () - from, std::chrono::seconds (15));
}

// A name longer than an identifier names nothing, and a function that does not exist gives an error, not a node.
TEST_F (FoldDriverRequests, LongNamesAndUnknownFunctionsAreErrors)
{
  const int GET_CLASS_NUM_OBJS = 16, GET_ATTR_TYPE_STR = 23;
  driver d;
  for (const std::string &name :
       {
	       std::string (300, 'n'), std::string (5000, 'n'), "dba." + std::string (300, 'n'), std::string (100, 'o') + ".t"
       })
    {
      EXPECT_LT (d.request (GET_CLASS_NUM_OBJS, arg_str (name) + arg_byte (0)), 0) << name.size ();
      EXPECT_LT (d.request (GET_ATTR_TYPE_STR, arg_str (name) + arg_str (name)), 0) << name.size ();
    }
  for (const char *sql :
       {"select nofunc (1).a from u", "select nofunc (1).a", "update u set nofunc (1) = 3", "update u set nofunc (1).a = 3",
	"insert into u (a) values (nofunc (1).a)", "delete from u where nofunc (1).a = 1",
	"update u set (a, nofunc (1)) = (select 1, 2)", "update u x, u y set nofunc (1) = 3"
       })
    {
      EXPECT_LT (d.prepare (sql), 0) << sql;
    }
  EXPECT_LT (d.prepare ("select * from p partition (" + std::string (250, 'q') + ")"), 0) << "a partition's name";
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fdreq", root::SESSION_PARAMETERS, brokers));
}
