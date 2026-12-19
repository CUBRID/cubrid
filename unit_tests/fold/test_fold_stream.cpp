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

// The byte-stream requests of a driver session (upload: INIT, SEND_DATA, END, ABORT; download:
// READ_OPEN, READ, RELEASE) when the session runs inside the server. A debug build has two stream
// kinds that echo (5 counts the bytes it is sent, 6 makes bytes from a seed); a build without them
// must still answer the stream errors, never "not in standalone". The requests are made by hand.

#include "fold_test_wire.hpp"

#include <thread>

using namespace fold_test;

namespace
{
  const int ER_INTERRUPTED = -4;
  const int ER_DB_NO_MODIFICATIONS = -581;
  const int ER_NOT_IN_STANDALONE = -755;
  const int ER_STREAM_SESSION_ERROR = -1217;
  const int ER_STREAM_NOT_OPEN = -1218;
  const int ER_STREAM_NOT_SUPPORTED = -1219;
  const int ER_STREAM_INVALID_USE = -1220;

  const int KIND_ECHO_UP = 5;
  const int KIND_ECHO_DOWN = 6;
  const int FINAL = 0x01;		// upload: this chunk ends it
  const int RELEASE_AT_EOF = 0x01;	// download request flags
  const int AUTO_COMMIT = 0x02;
  const int AT_EOF = 0x01;		// download reply flags
  const int RELEASED = 0x02;

  root &R ()
  {
    return server_environment::instance ();
  }

  enum { RW = 0, AUTO = 1 };

  std::string brokers (const root &r)
  {
    return r.broker_section ("STREAM", RW, "MIN_NUM_APPL_SERVER=4\nMAX_NUM_APPL_SERVER=4\nSQL_LOG=ON\n")
	   + r.broker_section ("STREAMAUTO", AUTO, "MIN_NUM_APPL_SERVER=1\nMAX_NUM_APPL_SERVER=1\n"
			       "KEEP_CONNECTION=AUTO\n");
  }

  std::string be64 (long long v)
  {
    return wire::be32 ((uint32_t) ((unsigned long long) v >> 32)) + wire::be32 ((uint32_t) v);
  }

  long long get_be64 (const std::string &bytes, size_t at)
  {
    return (long long) (((unsigned long long) wire::get_be32 (bytes, at) << 32) | wire::get_be32 (bytes, at + 4));
  }

  std::string arg (const std::string &bytes)
  {
    return wire::be32 ((uint32_t) bytes.size ()) + bytes;
  }

  std::string upload_cfg (int version = 1, long long fail_after = -1)
  {
    return wire::be32 ((uint32_t) version) + be64 (fail_after) + wire::be32 (0);
  }

  std::string download_cfg (long long length, int seed, int version = 1)
  {
    return wire::be32 ((uint32_t) version) + be64 (length) + wire::be32 ((uint32_t) seed);
  }

  std::string echo_bytes (int seed, int length)
  {
    std::string bytes ((size_t) length, '\0');
    for (int i = 0; i < length; i++)
      {
	bytes[ (size_t) i] = (char) ((seed + i) & 0xFF);
      }
    return bytes;
  }

  // What a request answered.
  struct answer
  {
    int code = 0;		// 0, or the error
    bool in_tran = false;	// the session's state after the request
    bool upload_open = false;	// the "a stream is open" bit of the state
    long long count = -1;	// upload: the bytes the kind counted (END or a FINAL chunk)
    long long handle = -1;	// download: the handle (0 when it was released at once)
    int flags = 0;		// download: AT_EOF, RELEASED
    std::string data;		// download: the bytes
  };

  // A driver connection of protocol version 13 made by hand.
  class stream_client
  {
    public:
      std::string key;		// the session key of the connect reply
      uint32_t session_id = 0;
      bool in_tran = false;

      explicit stream_client (int broker = RW, const std::string &resume_key = "", int seconds = 15)
	: m_port (R ().broker_port + broker)
      {
	m_socket = wire::connection::to_port (m_port, seconds);
	m_socket.send (std::string ("CUBRK") + std::string ("\x03\x4d\x00\x00\x00", 5));
	if (wire::get_be32 (m_socket.read (4), 0) != 0)
	  {
	    throw std::runtime_error ("broker ack is not 0");
	  }
	std::string info = wire::db_info (R ().db);
	if (!resume_key.empty ())
	  {
	    info.replace (608, 20, resume_key);
	  }
	m_socket.send (info);
	const std::string head = m_socket.read (8);
	const std::string body = m_socket.read (wire::get_be32 (head, 0));
	if (body.size () != 36)
	  {
	    throw std::runtime_error ("connect refused");
	  }
	m_token = wire::get_be32 (body, 0);
	key = body.substr (16, 20);
	session_id = wire::get_be32 (key, 8);
      }

      answer end_tran (bool commit = true)
      {
	return request (std::string (1, (char) 1) + arg (std::string (1, (char) (commit ? 1 : 2))));
      }

      answer get_db_version ()
      {
	return request (std::string (1, (char) 15) + arg (std::string (1, '\0')));
      }

      answer init (int kind, const std::string &cfg, int flags = 0, const std::string &data = "")
      {
	answer a = request (std::string (1, (char) 47) + arg (wire::be32 ((uint32_t) kind)) + arg (cfg)
			    + arg (std::string (1, (char) flags)) + arg (data));
	if (a.code == 0 && (flags & FINAL))
	  {
	    a.count = get_be64 (m_reply, 4);
	  }
	return a;
      }

      answer send_data (const std::string &data, int flags = 0)
      {
	answer a = request (std::string (1, (char) 45) + arg (data) + arg (std::string (1, (char) flags)));
	if (a.code == 0 && (flags & FINAL))
	  {
	    a.count = get_be64 (m_reply, 4);
	  }
	return a;
      }

      answer end ()
      {
	answer a = request (std::string (1, (char) 46));
	if (a.code == 0)
	  {
	    a.count = get_be64 (m_reply, 4);
	  }
	return a;
      }

      answer abort ()
      {
	return request (std::string (1, (char) 48));
      }

      answer read_open (int kind, const std::string &cfg, int first_max = 0, int flags = 0)
      {
	answer a = request (std::string (1, (char) 49) + arg (wire::be32 ((uint32_t) kind)) + arg (cfg)
			    + arg (wire::be32 ((uint32_t) first_max)) + arg (std::string (1, (char) flags)));
	if (a.code == 0)
	  {
	    a.handle = get_be64 (m_reply, 4);
	    a.flags = (int) wire::get_be32 (m_reply, 16);
	    a.data = m_reply.substr (20, wire::get_be32 (m_reply, 12));
	  }
	return a;
      }

      answer read (long long handle, int max_bytes, int flags = 0)
      {
	answer a = request (std::string (1, (char) 50) + arg (be64 (handle)) + arg (wire::be32 ((uint32_t) max_bytes))
			    + arg (std::string (1, (char) flags)));
	if (a.code == 0)
	  {
	    a.flags = (int) wire::get_be32 (m_reply, 8);
	    a.data = m_reply.substr (12, wire::get_be32 (m_reply, 4));
	  }
	return a;
      }

      answer release (long long handle, bool auto_commit = false)
      {
	return request (std::string (1, (char) 51) + arg (be64 (handle)) + arg (std::string (1, (char) auto_commit)));
      }

      // A driver's out-of-band cancel of this session.
      int cancel (uint32_t as_session = 0)
      {
	return wire::broker_cancel (m_port, m_token, m_socket.local_port (), as_session != 0 ? as_session : session_id);
      }

      // Whether the peer closes the connection inside `seconds` (a yield).
      bool closed_within (int seconds)
      {
	try
	  {
	    (void) seconds;
	    m_socket.read (1);
	    return false;
	  }
	catch (const std::exception &e)
	  {
	    return std::string (e.what ()).find ("end of stream") != std::string::npos;
	  }
      }

      void close ()
      {
	m_socket.close ();
      }

      // the next requests go out together, in one packet, at flush (), which returns their answers in order (#726)
      void hold ()
      {
	m_held.clear ();
	m_holding = true;
      }

      std::vector<answer> flush ()
      {
	std::vector<answer> out;
	const std::size_t n = m_held_count;
	m_holding = false;
	m_held_count = 0;
	m_socket.send (m_held);
	for (std::size_t i = 0; i < n; i++)
	  {
	    out.push_back (take ());
	  }
	return out;
      }

      // the count of the last answer of an upload's END or FINAL chunk
      long long last_count () const
      {
	return get_be64 (m_reply, 4);
      }

    private:
      int m_port;
      uint32_t m_token = 0;
      wire::connection m_socket;
      std::string m_reply;
      bool m_holding = false;
      std::string m_held;
      std::size_t m_held_count = 0;

      answer request (const std::string &body)
      {
	const std::string frame = wire::be32 ((uint32_t) body.size ()) + std::string ("\x00\xff\xff\xff", 4) + body;
	if (m_holding)
	  {
	    m_held += frame;
	    m_held_count++;
	    m_reply.assign (24, '\0');
	    return answer ();
	  }
	m_socket.send (frame);
	return take ();
      }

      answer take ()
      {
	const std::string head = m_socket.read (8);
	m_reply = m_socket.read (wire::get_be32 (head, 0));
	answer a;
	a.in_tran = in_tran = head[4] == 1;
	a.upload_open = (head[7] & 0x08) != 0;
	if ((int) wire::get_be32 (m_reply, 0) < 0)
	  {
	    a.code = (int) wire::get_be32 (m_reply, 4);
	  }
	return a;
      }
  };

  // What a second client of the one-slot broker does while the first holds the slot.
  struct second_client
  {
    std::atomic<bool> done {false};
    std::atomic<bool> ok {false};
    std::thread thread;

    second_client ()
    {
      thread = std::thread ([this]
      {
	try
	  {
	    stream_client c (AUTO, "", 10);
	    ok = c.get_db_version ().code == 0;
	  }
	catch (const std::exception &)
	  {
	  }
	done = true;
      });
    }

    ~second_client ()
    {
      thread.join ();
    }
  };
}

#define NO_THROW_BEGIN try {
#define NO_THROW_END } catch (const std::exception &e) { FAIL () << e.what (); }

// INIT, chunks (an empty one too), a chunk with FINAL; several chunks and END; INIT with FINAL.
// A request that is not a stream request is refused while the upload is open, and leaves it open.
TEST (FoldStreamUpload, Lifecycle)
{
  NO_THROW_BEGIN
  stream_client c;
  answer a = c.end_tran ();
  EXPECT_TRUE (a.code == 0 && !a.in_tran);
  a = c.init (KIND_ECHO_UP, upload_cfg (), 0, "hello");
  EXPECT_TRUE (a.code == 0 && a.upload_open && a.in_tran) << a.code;
  a = c.send_data (" world");
  EXPECT_TRUE (a.code == 0 && a.upload_open) << a.code;
  a = c.send_data ("");
  EXPECT_TRUE (a.code == 0 && a.upload_open) << a.code;
  a = c.get_db_version ();
  EXPECT_EQ (a.code, ER_STREAM_INVALID_USE);
  EXPECT_TRUE (a.upload_open);
  a = c.send_data ("!", FINAL);
  EXPECT_TRUE (a.code == 0 && a.count == 12 && !a.upload_open) << a.code << " " << a.count;

  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg ()).code, 0);
  for (int i = 0; i < 4; i++)
    {
      EXPECT_EQ (c.send_data (std::string (1024, 'x')).code, 0);
    }
  a = c.end ();
  EXPECT_TRUE (a.code == 0 && a.count == 4096 && !a.upload_open) << a.code << " " << a.count;

  a = c.init (KIND_ECHO_UP, upload_cfg (), FINAL, "one-shot");
  EXPECT_TRUE (a.code == 0 && a.count == 8 && !a.upload_open) << a.code << " " << a.count;
  a = c.end_tran ();
  EXPECT_TRUE (a.code == 0 && !a.in_tran);
  NO_THROW_END
}

// An upload's requests in one packet: they wait in the session's read-ahead and run in order (#726).
TEST (FoldStreamUpload, RequestsInOnePacket)
{
  NO_THROW_BEGIN
  stream_client c;
  EXPECT_EQ (c.end_tran ().code, 0);
  c.hold ();
  (void) c.init (KIND_ECHO_UP, upload_cfg (), 0, "ab");
  (void) c.send_data ("cde");
  (void) c.send_data (std::string (20 * 1024, 'x'));
  (void) c.send_data ("f");
  (void) c.end ();
  const std::vector<answer> answers = c.flush ();
  ASSERT_EQ (answers.size (), 5u);
  for (std::size_t i = 0; i < 4; i++)
    {
      EXPECT_TRUE (answers[i].code == 0 && answers[i].upload_open) << i << " " << answers[i].code;
    }
  EXPECT_TRUE (answers[4].code == 0 && !answers[4].upload_open) << answers[4].code;
  EXPECT_EQ (c.last_count (), 2 + 3 + 20 * 1024 + 1);
  EXPECT_EQ (c.end_tran ().code, 0);
  NO_THROW_END
}

TEST (FoldStreamUpload, RefusedConfigurations)
{
  NO_THROW_BEGIN
  stream_client c;
  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg (-1)).code, ER_STREAM_SESSION_ERROR);
  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg (2)).code, ER_STREAM_NOT_SUPPORTED);
  NO_THROW_END
}

// A chunk the kind fails on drops the upload and the session is outside a transaction again, as
// it was before the INIT; so does ABORT.
TEST (FoldStreamUpload, FailedChunkAndAbortRestoreTransactionState)
{
  NO_THROW_BEGIN
  stream_client c;
  EXPECT_FALSE (c.end_tran ().in_tran);
  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg (1, 5)).code, 0);
  EXPECT_EQ (c.send_data ("1234").code, 0);
  answer a = c.send_data ("56");
  EXPECT_EQ (a.code, ER_STREAM_SESSION_ERROR);
  EXPECT_TRUE (!a.upload_open && !a.in_tran);
  a = c.send_data ("7");
  EXPECT_EQ (a.code, ER_STREAM_NOT_OPEN);
  EXPECT_FALSE (a.in_tran);

  a = c.init (KIND_ECHO_UP, upload_cfg (), 0, "abc");
  EXPECT_TRUE (a.code == 0 && a.in_tran);
  a = c.abort ();
  EXPECT_TRUE (a.code == 0 && !a.upload_open && !a.in_tran) << a.code;
  NO_THROW_END
}

// A COMMIT inside an open upload is refused and ends the upload; the next upload works.
TEST (FoldStreamUpload, CommitInsideUploadIsRefused)
{
  NO_THROW_BEGIN
  stream_client c;
  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg (), 0, "abc").code, 0);
  answer a = c.end_tran ();
  EXPECT_EQ (a.code, ER_STREAM_INVALID_USE);
  EXPECT_FALSE (a.upload_open);
  a = c.init (KIND_ECHO_UP, upload_cfg (), FINAL, "ok");
  EXPECT_TRUE (a.code == 0 && a.count == 2) << a.code;
  NO_THROW_END
}

// READ_OPEN, reads to the end with RELEASE_AT_EOF; the bytes are the kind's; the handle is gone
// afterwards and a second RELEASE is harmless.
TEST (FoldStreamDownload, Lifecycle)
{
  NO_THROW_BEGIN
  stream_client c;
  answer open = c.read_open (KIND_ECHO_DOWN, download_cfg (2000, 42));
  ASSERT_EQ (open.code, 0);
  EXPECT_TRUE (open.handle > 0 && open.data.empty () && open.flags == 0);
  std::string got;
  for (int i = 0; i < 100; i++)
    {
      answer a = c.read (open.handle, 333, RELEASE_AT_EOF);
      ASSERT_EQ (a.code, 0);
      got += a.data;
      if (a.flags & AT_EOF)
	{
	  EXPECT_TRUE (a.flags & RELEASED);
	  break;
	}
    }
  EXPECT_EQ (got, echo_bytes (42, 2000));
  EXPECT_EQ (c.read (open.handle, 16).code, ER_STREAM_NOT_OPEN);
  EXPECT_EQ (c.release (open.handle).code, 0);
  NO_THROW_END
}

// One READ_OPEN that takes everything, releases at the end and commits; a refused configuration.
TEST (FoldStreamDownload, OneShotAndRefusedConfiguration)
{
  NO_THROW_BEGIN
  stream_client c;
  answer a = c.read_open (KIND_ECHO_DOWN, download_cfg (50, 7), 100, RELEASE_AT_EOF | AUTO_COMMIT);
  ASSERT_EQ (a.code, 0);
  EXPECT_TRUE (a.handle == 0 && (a.flags & AT_EOF) && (a.flags & RELEASED));
  EXPECT_EQ (a.data, echo_bytes (7, 50));
  EXPECT_FALSE (a.in_tran);
  EXPECT_EQ (c.read_open (KIND_ECHO_DOWN, download_cfg (10, 0, -1), 10).code, ER_STREAM_SESSION_ERROR);
  NO_THROW_END
}

// An upload aborted while a download is open leaves the transaction to the download; the
// download's RELEASE with auto commit ends it.
TEST (FoldStreamDownload, OpenDownloadKeepsTransactionOverUploadAbort)
{
  NO_THROW_BEGIN
  stream_client c;
  c.end_tran ();
  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg (), 0, "up").code, 0);
  answer open = c.read_open (KIND_ECHO_DOWN, download_cfg (100, 9), 10, AUTO_COMMIT);
  ASSERT_EQ (open.code, 0);
  EXPECT_TRUE (open.handle > 0);
  EXPECT_EQ (open.data, echo_bytes (9, 10));
  answer a = c.abort ();
  EXPECT_TRUE (a.code == 0 && !a.upload_open && a.in_tran) << a.code;
  a = c.release (open.handle, true);
  EXPECT_TRUE (a.code == 0 && !a.in_tran) << a.code;
  NO_THROW_END
}

TEST (FoldStreamDownload, RollbackClosesOpenHandles)
{
  NO_THROW_BEGIN
  stream_client c;
  answer one = c.read_open (KIND_ECHO_DOWN, download_cfg (50, 1));
  answer two = c.read_open (KIND_ECHO_DOWN, download_cfg (50, 2));
  ASSERT_TRUE (one.code == 0 && two.code == 0);
  answer a = c.end_tran (false);
  EXPECT_TRUE (a.code == 0 && !a.in_tran);
  EXPECT_EQ (c.read (one.handle, 10).code, ER_STREAM_NOT_OPEN);
  EXPECT_EQ (c.read (two.handle, 10).code, ER_STREAM_NOT_OPEN);
  NO_THROW_END
}

// Two sessions with an upload and a download each: one's abort does not touch the other's.
TEST (FoldStreamSessions, TwoSessionsDoNotMix)
{
  NO_THROW_BEGIN
  stream_client a, b;
  ASSERT_NE (a.session_id, b.session_id);
  EXPECT_EQ (a.init (KIND_ECHO_UP, upload_cfg (), 0, "AAA").code, 0);
  EXPECT_EQ (b.init (KIND_ECHO_UP, upload_cfg (), 0, "BBBBB").code, 0);
  answer da = a.read_open (KIND_ECHO_DOWN, download_cfg (120, 11), 20);
  answer db = b.read_open (KIND_ECHO_DOWN, download_cfg (120, 77), 20);
  ASSERT_TRUE (da.code == 0 && db.code == 0);
  EXPECT_EQ (a.abort ().code, 0);
  answer more = b.send_data ("12345");
  EXPECT_TRUE (more.code == 0 && more.upload_open);
  answer end = b.end ();
  EXPECT_TRUE (end.code == 0 && end.count == 10) << end.count;
  answer ra = a.read (da.handle, 100, RELEASE_AT_EOF);
  answer rb = b.read (db.handle, 100, RELEASE_AT_EOF);
  EXPECT_EQ (da.data + ra.data, echo_bytes (11, 120));
  EXPECT_EQ (db.data + rb.data, echo_bytes (77, 120));
  NO_THROW_END
}

// A cancel between the requests of an open upload ends the upload at its next chunk.
TEST (FoldStreamSessions, CancelEndsOpenUploadAtNextChunk)
{
  NO_THROW_BEGIN
  stream_client c;
  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg (), 0, "part1").code, 0);
  EXPECT_EQ (c.cancel (), 9000);
  usleep (100 * 1000);
  answer a = c.send_data ("part2");
  EXPECT_EQ (a.code, ER_INTERRUPTED);
  EXPECT_FALSE (a.upload_open);
  NO_THROW_END
}

// A cancel that an ABORT answers, and a cancel that came when no upload was open, are not kept
// for the next upload.
TEST (FoldStreamSessions, CancelIsNotKeptForNextUpload)
{
  NO_THROW_BEGIN
  stream_client c;
  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg (), 0, "part1").code, 0);
  EXPECT_EQ (c.cancel (), 9000);
  usleep (100 * 1000);
  EXPECT_EQ (c.abort ().code, 0);
  answer a = c.init (KIND_ECHO_UP, upload_cfg (), FINAL, "clean");
  EXPECT_TRUE (a.code == 0 && a.count == 5) << a.code;
  ASSERT_TRUE (a.in_tran);
  EXPECT_EQ (c.cancel (), 9000);
  usleep (150 * 1000);
  a = c.init (KIND_ECHO_UP, upload_cfg (), FINAL, "after-late-cancel");
  EXPECT_TRUE (a.code == 0 && a.count == 17) << a.code;
  NO_THROW_END
}

// Cancel immediately after connect across rapid handoffs must never race with broker HANDOFF_ACK admission (#738).
TEST (FoldStreamSessions, CancelImmediatelyAfterConnectSucceeds)
{
  NO_THROW_BEGIN
  for (int i = 0; i < 30; i++)
    {
      stream_client c;
      EXPECT_EQ (c.cancel (), 9000) << "iter=" << i;
    }
  NO_THROW_END
}

// A cancel with an open upload: END is interrupted as a chunk is, and the session is outside a transaction.
TEST (FoldStreamCancel, EndOfCancelledUploadIsInterrupted)
{
  NO_THROW_BEGIN
  stream_client c;
  c.end_tran ();
  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg (), 0, "part1").code, 0);
  EXPECT_EQ (c.cancel (), 9000);
  usleep (200 * 1000);
  answer a = c.end ();
  EXPECT_EQ (a.code, ER_INTERRUPTED);
  EXPECT_TRUE (!a.in_tran && !a.upload_open);
  a = c.init (KIND_ECHO_UP, upload_cfg (), FINAL, "again");
  EXPECT_TRUE (a.code == 0 && a.count == 5 && a.in_tran) << a.code;
  NO_THROW_END
}

// A request refused because an upload is open does not take the cancel: the next chunk does.
TEST (FoldStreamCancel, RefusedRequestLeavesCancelToNextChunk)
{
  NO_THROW_BEGIN
  stream_client c;
  c.end_tran ();
  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg (), 0, "part1").code, 0);
  EXPECT_EQ (c.cancel (), 9000);
  usleep (200 * 1000);
  answer a = c.get_db_version ();
  EXPECT_EQ (a.code, ER_STREAM_INVALID_USE);
  EXPECT_TRUE (a.in_tran && a.upload_open);
  a = c.send_data ("part2");
  EXPECT_EQ (a.code, ER_INTERRUPTED);
  EXPECT_TRUE (!a.in_tran && !a.upload_open);
  NO_THROW_END
}

// A cancel between the reads of an open download does not end it.
TEST (FoldStreamCancel, OpenDownloadIsNotEndedByCancel)
{
  NO_THROW_BEGIN
  stream_client c;
  c.end_tran ();
  answer open = c.read_open (KIND_ECHO_DOWN, download_cfg (100, 3), 10);
  ASSERT_EQ (open.code, 0);
  EXPECT_EQ (c.cancel (), 9000);
  usleep (200 * 1000);
  answer a = c.read (open.handle, 10);
  EXPECT_TRUE (a.code == 0 && a.data.size () == 10 && a.in_tran) << a.code;
  a = c.release (open.handle);
  EXPECT_TRUE (a.code == 0 && a.in_tran);
  NO_THROW_END
}

// An idle session outside a transaction accepts a cancel, and its next upload runs.
TEST (FoldStreamCancel, IdleSessionOutsideTransactionAcceptsCancel)
{
  NO_THROW_BEGIN
  stream_client c;
  c.end_tran ();
  EXPECT_EQ (c.cancel (), 9000);
  usleep (200 * 1000);
  answer a = c.init (KIND_ECHO_UP, upload_cfg (), FINAL, "idle");
  EXPECT_TRUE (a.code == 0 && a.count == 4) << a.code;
  NO_THROW_END
}

// A cancel that names another session id is refused (-1019) and the upload goes on.
TEST (FoldStreamCancel, CancelWithAnotherSessionIdIsRefused)
{
  NO_THROW_BEGIN
  stream_client c;
  c.end_tran ();
  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg (), 0, "part1").code, 0);
  EXPECT_EQ (c.cancel (c.session_id + 1), -1019);
  usleep (200 * 1000);
  answer a = c.send_data ("part2");
  EXPECT_TRUE (a.code == 0 && a.in_tran && a.upload_open) << a.code;
  NO_THROW_END
}

// A connection that goes away with an upload and a download open: the next connection is served.
TEST (FoldStreamSessions, DisconnectWithOpenStreams)
{
  NO_THROW_BEGIN
  {
    stream_client gone;
    EXPECT_EQ (gone.init (KIND_ECHO_UP, upload_cfg (), 0, "abrupt").code, 0);
    EXPECT_EQ (gone.read_open (KIND_ECHO_DOWN, download_cfg (100, 3), 10).code, 0);
  }
  usleep (300 * 1000);
  stream_client c;
  answer a = c.init (KIND_ECHO_UP, upload_cfg (), FINAL, "healthy");
  EXPECT_TRUE (a.code == 0 && a.count == 7) << a.code;
  a = c.read_open (KIND_ECHO_DOWN, download_cfg (16, 5), 16, RELEASE_AT_EOF | AUTO_COMMIT);
  EXPECT_EQ (a.data, echo_bytes (5, 16));
  NO_THROW_END
}

// One slot, KEEP_CONNECTION=AUTO: a session with an open upload or an open download does not
// yield its slot; after END or RELEASE and a COMMIT it does. Resumed, its streams work; expired
// (3 seconds for this binary's server), its key gets a new session.
TEST (FoldStreamKeptSession, OpenStreamHoldsTheSlotAndSessionResumes)
{
  NO_THROW_BEGIN
  ASSERT_EQ (env_or ("FOLD_TEST_MAX_CLIENTS", ""), "10") << "an item of the server with max_clients=10";
  std::vector<std::unique_ptr<stream_client>> hold;	// nine seats held by the KEEP_CONNECTION=ON broker: one left
  for (int i = 0; i < 9; i++)
    {
      hold.emplace_back (new stream_client (RW));
    }
  std::string key;
  uint32_t id;
  {
    stream_client c (AUTO);
    key = c.key;
    id = c.session_id;
    ASSERT_NE (key.substr (12, 8), std::string (8, '\0'));
    EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg (), 0, "hold").code, 0);
    second_client other;
    usleep (800 * 1000);
    EXPECT_FALSE (other.done) << "a second client took the slot of a session with an open upload";
    answer end = c.end ();
    EXPECT_TRUE (end.code == 0 && end.count == 4);
    EXPECT_EQ (c.end_tran ().code, 0);
    EXPECT_TRUE (c.closed_within (5));
    other.thread.join ();
    other.thread = std::thread ([] {});
    EXPECT_TRUE (other.ok);
  }
  {
    stream_client c (AUTO, key);
    ASSERT_EQ (c.session_id, id);
    answer open = c.read_open (KIND_ECHO_DOWN, download_cfg (64, 21), 16);
    ASSERT_TRUE (open.code == 0 && open.handle > 0);
    second_client other;
    usleep (800 * 1000);
    EXPECT_FALSE (other.done) << "a second client took the slot of a session with an open download";
    EXPECT_EQ (c.release (open.handle).code, 0);
    EXPECT_EQ (c.end_tran ().code, 0);
    EXPECT_TRUE (c.closed_within (5));
    other.thread.join ();
    other.thread = std::thread ([] {});
    EXPECT_TRUE (other.ok);
  }
  {
    stream_client c (AUTO, key);
    ASSERT_EQ (c.session_id, id);
    answer a = c.init (KIND_ECHO_UP, upload_cfg (), FINAL, "resumed");
    EXPECT_TRUE (a.code == 0 && a.count == 7);
    a = c.read_open (KIND_ECHO_DOWN, download_cfg (32, 33), 32, RELEASE_AT_EOF | AUTO_COMMIT);
    EXPECT_EQ (a.data, echo_bytes (33, 32));
    EXPECT_EQ (c.end_tran ().code, 0);
    second_client other;
    EXPECT_TRUE (c.closed_within (5));
  }
  usleep (8 * 1000 * 1000);	// past the session timeout and the control daemon's period of this server
  stream_client c (AUTO, key);
  EXPECT_NE (c.session_id, id);
  answer a = c.init (KIND_ECHO_UP, upload_cfg (), FINAL, "post-expire");
  EXPECT_TRUE (a.code == 0 && a.count == 11) << a.code;
  NO_THROW_END
}

// A build without the echo kinds: the stream requests answer the stream errors (not open, not
// supported), never "not in standalone", and the connection goes on.
TEST (FoldStreamWithoutKinds, RequestsAnswerStreamErrors)
{
  NO_THROW_BEGIN
  stream_client c;
  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg ()).code, ER_STREAM_NOT_SUPPORTED);
  EXPECT_EQ (c.send_data ("abc").code, ER_STREAM_NOT_OPEN);
  EXPECT_EQ (c.end ().code, ER_STREAM_NOT_OPEN);
  EXPECT_EQ (c.abort ().code, ER_STREAM_NOT_OPEN);
  EXPECT_EQ (c.read_open (KIND_ECHO_DOWN, download_cfg (10, 0)).code, ER_STREAM_NOT_SUPPORTED);
  EXPECT_EQ (c.read (1, 16).code, ER_STREAM_NOT_OPEN);
  EXPECT_EQ (c.release (1).code, 0);
  EXPECT_EQ (c.get_db_version ().code, 0);
  EXPECT_EQ (c.end_tran ().code, 0);
  EXPECT_NE (ER_STREAM_NOT_OPEN, ER_NOT_IN_STANDALONE);
  NO_THROW_END
}

class FoldStreamReadOnlyServer : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      R ().stop_broker ();
      R ().stop_server ();
      ASSERT_NO_FATAL_FAILURE (R ().append_conf ("read_only=yes\n"));
      ASSERT_NO_FATAL_FAILURE (R ().start_server ());
      ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
    }
};

// On a read_only=yes server an upload is refused by the write check and a download is served.
TEST_F (FoldStreamReadOnlyServer, UploadIsRefusedDownloadIsServed)
{
  NO_THROW_BEGIN
  stream_client c;
  EXPECT_EQ (c.init (KIND_ECHO_UP, upload_cfg (), 0, "ro-write").code, ER_DB_NO_MODIFICATIONS);
  answer a = c.read_open (KIND_ECHO_DOWN, download_cfg (32, 99), 32, RELEASE_AT_EOF | AUTO_COMMIT);
  EXPECT_EQ (a.code, 0);
  EXPECT_EQ (a.data, echo_bytes (99, 32));
  NO_THROW_END
}

// The same on a build without the echo kinds: the chunk reaches the write check, the read does not.
TEST_F (FoldStreamReadOnlyServer, WithoutKindsChunkIsRefusedByWriteCheck)
{
  NO_THROW_BEGIN
  stream_client c;
  EXPECT_EQ (c.send_data ("ro-write").code, ER_DB_NO_MODIFICATIONS);
  EXPECT_EQ (c.read (1, 16).code, ER_STREAM_NOT_OPEN);
  NO_THROW_END
}

int
main (int argc, char **argv)
{
  server_environment::instance ().server_extra = {{"CUBRID_UNIT_TEST_SESSION_STATE_TIMEOUT", "3"},
    {"CUBRID_UNIT_TEST_SESSION_CONTROL_PERIOD", "1"}
  };
  const std::string seats = env_or ("FOLD_TEST_MAX_CLIENTS", "");
  return fold_test::run_all (argc, argv, new server_environment ("fstream", std::string (root::SESSION_PARAMETERS)
			     + (seats.empty () ? "" : "max_clients=" + seats
				+ "\nreserved_dba_clients=0\n"), brokers));
}
