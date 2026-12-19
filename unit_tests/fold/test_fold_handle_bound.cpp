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

// The statement handles of a driver session around the end of a transaction (STATEMENT_POOLING=OFF): a commit
// keeps the holdable ones, a rollback frees every handle. The client is a driver of protocol version 13 made by
// hand, because a driver forgets its own handles at a rollback and would not show a handle the session kept.

#include "fold_test_env.hpp"
#include "fold_test_wire.hpp"

using namespace fold_test;

namespace
{
  enum { NO_POOLING = 0 };

  const int HOLDABLE = 0x08;		// CCI_PREPARE_HOLDABLE
  const int ER_SRV_HANDLE = -10006;	// CAS_ER_SRV_HANDLE: no such handle

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("HBOUND", NO_POOLING, "STATEMENT_POOLING=OFF\n");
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

  // What a request answered: the first integer of the reply (a handle, a count, or < 0), and the error code.
  struct answer
  {
    int value = 0;
    int code = 0;
  };

  class driver
  {
    public:
      driver ()
      {
	m_socket = wire::connection::to_port (R ().broker_port + NO_POOLING, 15);
	// client type JDBC, protocol version 13, renewed error codes and holdable results
	m_socket.send (std::string ("CUBRK") + std::string ("\x03\x4d\xc0\x00\x00", 5));
	if (wire::get_be32 (m_socket.read (4), 0) != 0)
	  {
	    throw std::runtime_error ("broker ack is not 0");
	  }
	m_socket.send (wire::db_info (R ().db));
	const std::string head = m_socket.read (8);
	if (m_socket.read (wire::get_be32 (head, 0)).size () != 36)
	  {
	    throw std::runtime_error ("connect refused");
	  }
      }

      answer end_tran (bool commit)
      {
	return request (std::string (1, (char) 1) + arg_byte (commit ? 1 : 2));
      }

      answer prepare (const std::string &sql, int flag)
      {
	return request (std::string (1, (char) 2) + arg (sql + std::string (1, '\0')) + arg_byte (flag) + arg_byte (0));
      }

      // flag 0, max_col_size 0, max_row 0, no bind modes, fetch_flag 1, autocommit 0, forward only 0, no cache
      // time, no query timeout
      answer execute (int handle)
      {
	return request (std::string (1, (char) 3) + arg_int (handle) + arg_byte (0) + arg_int (0) + arg_int (0) + arg ("")
			+ arg_byte (1) + arg_byte (0) + arg_byte (0) + arg (wire::be32 (0) + wire::be32 (0)) + arg_int (0));
      }

      answer fetch (int handle)
      {
	return request (std::string (1, (char) 8) + arg_int (handle) + arg_int (1) + arg_int (5) + arg_byte (0) + arg_int (0));
      }

    private:
      wire::connection m_socket;

      answer request (const std::string &body)
      {
	m_socket.send (wire::be32 ((uint32_t) body.size ()) + std::string ("\x00\xff\xff\xff", 4) + body);
	const std::string head = m_socket.read (8);
	const std::string reply = m_socket.read (wire::get_be32 (head, 0));
	answer a;
	a.value = (int) wire::get_be32 (reply, 0);
	if (a.value < 0)
	  {
	    a.code = (int) wire::get_be32 (reply, 4);
	  }
	return a;
      }
  };

  // Two holdable SELECTs, executed in one transaction: their handles.
  std::vector<int> two_holdable_results (driver &d)
  {
    std::vector<int> handles;
    for (int i = 0; i < 2; i++)
      {
	const answer p = d.prepare ("select * from db_class", HOLDABLE);
	EXPECT_GT (p.value, 0) << "prepare error " << p.code;
	EXPECT_EQ (d.execute (p.value).code, 0);
	handles.push_back (p.value);
      }
    return handles;
  }
}

// A commit keeps both holdable handles; the rollback after it frees both, the last one included. The next two
// prepares take the ids after the last one given, as a CAS does (CBRD-27951).
TEST (FoldHandleBound, RollbackAfterCommitFreesEveryHoldableHandle)
{
  driver d;
  const std::vector<int> handles = two_holdable_results (d);
  ASSERT_EQ (handles, (std::vector<int> {1, 2}));
  ASSERT_EQ (d.end_tran (true).code, 0);
  EXPECT_EQ (d.fetch (2).code, 0) << "a commit keeps a holdable result";
  ASSERT_EQ (d.end_tran (false).code, 0);
  EXPECT_EQ (d.fetch (1).code, ER_SRV_HANDLE);
  EXPECT_EQ (d.fetch (2).code, ER_SRV_HANDLE);
  EXPECT_EQ (d.prepare ("select 1", 0).value, 3);
  EXPECT_EQ (d.prepare ("select 2", 0).value, 4);
}

// The same without the commit: the rollback frees both.
TEST (FoldHandleBound, RollbackFreesEveryHoldableHandle)
{
  driver d;
  ASSERT_EQ (two_holdable_results (d), (std::vector<int> {1, 2}));
  ASSERT_EQ (d.end_tran (false).code, 0);
  EXPECT_EQ (d.fetch (1).code, ER_SRV_HANDLE);
  EXPECT_EQ (d.fetch (2).code, ER_SRV_HANDLE);
  EXPECT_EQ (d.prepare ("select 1", 0).value, 3);
  EXPECT_EQ (d.prepare ("select 2", 0).value, 4);
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fhbound", root::SESSION_PARAMETERS, brokers));
}
