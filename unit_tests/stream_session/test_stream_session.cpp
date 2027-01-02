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
 * test_stream_session.cpp - The registry, the handle table and the download operations of the byte-stream transport.
 *
 * The transport opens what it cannot name and hands the client numbers it will
 * send back, so these cases cover what stands between a wire value and a
 * consumer's object: a registered kind reaches its own factory in its own
 * direction, a handle resolves only where it was issued, and a release or a
 * purge never frees an object a call still holds.
 */

#define CATCH_CONFIG_MAIN
#define CATCH_CONFIG_NO_POSIX_SIGNALS
#include "catch2/catch.hpp"

#include "stream_client.h"
#include "stream_debug_echo.hpp"
#include "stream_handle.hpp"
#include "stream_session.hpp"

#include "error_code.h"
#include "error_manager.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

/* Outside the server the containers of the registry use the standard allocator, whatever the heap is. */
static const cubmem::heap_id TEST_HEAP_ID = shmem_heap_id_unlimited (SHMEM_ID_SESSION_TABLE);

/* The registry reports refusals through the engine's error stack, which a unit
 * test has no use for; record the last code so the cases can assert on it.
 * Atomic, as the cases with several workers refuse from more than one thread. */
static std::atomic<int> test_Last_error (NO_ERROR);

void
er_set (int severity, const char *file_name, const int line_no, int err_id, int num_args, ...)
{
  (void) severity;
  (void) file_name;
  (void) line_no;
  (void) num_args;

  test_Last_error = err_id;
}

namespace
{
  /* A config the core takes: its version, a big-endian int, then the kind's own bytes. */
  std::string
  versioned (const std::string &payload, int version = 1)
  {
    std::string config (4, '\0');

    for (int i = 0; i < 4; i++)
      {
	config[i] = (char) ((unsigned int) version >> (24 - 8 * i));
      }
    return config + payload;
  }

  const std::string EMPTY_CONFIG = versioned ("");

  /* A consumer stands in for COPY / internal-LOB: it records what the transport
   * handed it, which is all the seam promises to carry. */
  class fake_session : public stream_session
  {
    public:
      explicit fake_session (int tag)
	: m_tag (tag)
      {
      }

      int receive_chunk (THREAD_ENTRY *thread_p, const char *data, int data_len) override
      {
	(void) thread_p;
	m_received.append (data, (size_t) data_len);
	return NO_ERROR;
      }

      int finish (THREAD_ENTRY *thread_p, stream_result *result) override
      {
	(void) thread_p;
	result->count = (std::int64_t) m_received.size ();
	return NO_ERROR;
      }

      void abort (THREAD_ENTRY *thread_p) override
      {
	(void) thread_p;
	m_received.clear ();
      }

      int tag () const
      {
	return m_tag;
      }

    private:
      int m_tag;
      std::string m_received;
  };

  int test_Factory_calls = 0;
  std::atomic<int> test_Closed (0);

  /* Each factory stamps its own tag on what it builds, so a case can tell which
   * one the registry dispatched to. */
  template <int TAG>
  stream_session *
  make_fake (THREAD_ENTRY *thread_p, const char *config, int config_len, int *error_code)
  {
    (void) thread_p;

    test_Factory_calls++;

    /* the blob comes straight off the wire: decode it bounded by config_len */
    if (config_len < 0 || (config_len > 0 && config == NULL))
      {
	*error_code = ER_STREAM_SESSION_ERROR;
	return NULL;
      }

    *error_code = NO_ERROR;
    return new fake_session (TAG);
  }

  /* A factory that refuses, the way a consumer rejects a malformed config. */
  stream_session *
  refuse (THREAD_ENTRY *thread_p, const char *config, int config_len, int *error_code)
  {
    (void) thread_p;
    (void) config;
    (void) config_len;

    test_Factory_calls++;
    *error_code = ER_STREAM_SESSION_ERROR;
    return NULL;
  }

  /* A download of the config bytes themselves. Configs that start with a mark misbehave on purpose:
   * '!' refuses at open, '?' fails its first read, '~' returns nothing without eof. */
  class fake_source : public stream_source
  {
    public:
      explicit fake_source (const std::string &value)
	: m_value (value)
	, m_pos (0)
      {
      }

      int read (THREAD_ENTRY *thread_p, char *buf, int max, int *nread, bool *eof) override
      {
	(void) thread_p;

	if (!m_value.empty () && m_value[0] == '?')
	  {
	    return ER_STREAM_SESSION_ERROR;
	  }
	if (!m_value.empty () && m_value[0] == '~')
	  {
	    *nread = 0;
	    *eof = false;
	    return NO_ERROR;
	  }

	size_t n = std::min ((size_t) max, m_value.size () - m_pos);

	std::memcpy (buf, m_value.data () + m_pos, n);
	m_pos += n;
	*nread = (int) n;
	*eof = (m_pos == m_value.size ());
	return NO_ERROR;
      }

      void close (THREAD_ENTRY *thread_p) override
      {
	(void) thread_p;
	test_Closed++;
      }

    private:
      std::string m_value;
      size_t m_pos;
  };

  stream_source *
  make_source (THREAD_ENTRY *thread_p, const char *config, int config_len, int *error_code)
  {
    (void) thread_p;

    test_Factory_calls++;
    /* the core checked the version; the value is what follows it */
    config += 4;
    config_len -= 4;
    if (config_len > 0 && config[0] == '!')
      {
	*error_code = ER_STREAM_SESSION_ERROR;
	return NULL;
      }

    *error_code = NO_ERROR;
    return new fake_source (std::string (config, (size_t) config_len));
  }

  int test_Authorized = 0;

  int
  authorize_all (const char *config, int config_len)
  {
    (void) config;
    (void) config_len;

    test_Authorized++;
    return NO_ERROR;
  }

  int
  authorize_none (const char *config, int config_len)
  {
    (void) config;
    (void) config_len;

    test_Authorized++;
    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_SELECT_FAILURE, 0);
    return ER_AU_SELECT_FAILURE;
  }

  const int KIND_A = STREAM_KIND_MIN;		/* upload whose END finishes the statement */
  const int KIND_STAGING = STREAM_KIND_MIN + 1;	/* upload whose END finishes no statement */
  const int KIND_UNREGISTERED = STREAM_KIND_MIN + 2;
  /* its own tag, so the case below need not hand the slot back -- a registry
   * slot is never registered back to empty */
  const int KIND_REFUSING = STREAM_KIND_MIN + 3;
  const int KIND_DOWNLOAD = STREAM_KIND_MIN + 4;

  const int TRAN_1 = 7;
  const int TRAN_2 = 8;
  /* the transaction ids: TRAN_1's next transaction has a new id under the same index */
  const int TRID_1 = 7001;
  const int TRID_2 = 8001;
  const int TRID_1_NEXT = 7002;

  /* connections: a client_id is not reused while its connection lives, unlike a tran_index */
  const int CLIENT_1 = 101;
  const int CLIENT_2 = 102;

  stream_kind_desc
  upload_desc (stream_session_factory sink, bool ends_unit_of_work)
  {
    stream_kind_desc desc = { STREAM_UPLOAD, sink, NULL, ends_unit_of_work, 1 };

    return desc;
  }

  /* The registry is process-wide and registration is one-way, so the cases share
   * one arrangement rather than fighting over it. */
  struct registry_fixture
  {
    registry_fixture ()
    {
      static bool registered = false;

      if (!registered)
	{
	  stream_kind_desc download = { STREAM_DOWNLOAD, NULL, make_source, false, 1 };
	  stream_kind_client_desc download_client = { true, authorize_all };
	  stream_kind_client_desc staging_client = { false, authorize_none };

	  REQUIRE (stream_kind_register (KIND_A, upload_desc (make_fake<'A'>, true)) == NO_ERROR);
	  REQUIRE (stream_kind_register (KIND_STAGING, upload_desc (make_fake<'B'>, false)) == NO_ERROR);
	  REQUIRE (stream_kind_register (KIND_REFUSING, upload_desc (refuse, true)) == NO_ERROR);
	  REQUIRE (stream_kind_register (KIND_DOWNLOAD, download) == NO_ERROR);
	  REQUIRE (stream_kind_client_register (KIND_DOWNLOAD, download_client) == NO_ERROR);
	  REQUIRE (stream_kind_client_register (KIND_STAGING, staging_client) == NO_ERROR);
	  registered = true;
	}

      test_Last_error = NO_ERROR;
      test_Factory_calls = 0;
      test_Closed = 0;
      test_Authorized = 0;
    }
  };

  std::string
  read_all (stream_handle_table &table, std::int64_t handle, int max)
  {
    std::string out;
    std::vector<char> buf (stream_read_bound (max));
    int nread = 0;
    int reply_flags = 0;

    do
      {
	REQUIRE (stream_download_read (NULL, table, handle, TRAN_1, TRID_1, max, 0, buf.data (), &nread, &reply_flags)
		 == NO_ERROR);
	out.append (buf.data (), (size_t) nread);
      }
    while (! (reply_flags & STREAM_FLAG_EOF));

    return out;
  }
}

namespace
{
  /* stream_download_open () in TRAN_1 for CLIENT_1, with payload behind version 1 */
  int
  open_payload (stream_handle_table &table, int kind, const std::string &payload, int first_max, int flags, char *buf,
		int *nread, int *reply_flags, std::int64_t *handle)
  {
    std::string config = versioned (payload);

    return stream_download_open (NULL, table, kind, config.data (), (int) config.size (), TRAN_1, TRID_1, CLIENT_1,
				 first_max,
				 flags, buf, nread, reply_flags, handle);
  }
}

TEST_CASE_METHOD (registry_fixture, "a registered kind reaches its own factory", "[stream_session]")
{
  int error_code = ER_FAILED;

  stream_session *a = stream_session_create (NULL, KIND_A, EMPTY_CONFIG.data (), (int) EMPTY_CONFIG.size (), &error_code);
  REQUIRE (a != NULL);
  CHECK (error_code == NO_ERROR);
  CHECK (static_cast<fake_session *> (a)->tag () == 'A');
  delete a;

  error_code = ER_FAILED;
  stream_session *b = stream_session_create (NULL, KIND_STAGING, EMPTY_CONFIG.data (), (int) EMPTY_CONFIG.size (),
		      &error_code);
  REQUIRE (b != NULL);
  CHECK (error_code == NO_ERROR);
  CHECK (static_cast<fake_session *> (b)->tag () == 'B');
  delete b;
}

TEST_CASE_METHOD (registry_fixture, "a tag outside the bound is refused", "[stream_session]")
{
  const int out_of_range[] = { STREAM_KIND_MIN - 1, -1, STREAM_KIND_MAX, STREAM_KIND_MAX + 1, 1 << 30 };

  for (int kind : out_of_range)
    {
      int error_code = NO_ERROR;

      CHECK (stream_session_create (NULL, kind, NULL, 0, &error_code) == NULL);
      CHECK (error_code == ER_STREAM_NOT_SUPPORTED);
      CHECK (test_Last_error == ER_STREAM_NOT_SUPPORTED);

      error_code = NO_ERROR;
      CHECK (stream_source_create (NULL, kind, NULL, 0, &error_code) == NULL);
      CHECK (error_code == ER_STREAM_NOT_SUPPORTED);
      CHECK (stream_kind_find (kind) == NULL);
    }
}

TEST_CASE_METHOD (registry_fixture, "an in-range tag with no factory is refused", "[stream_session]")
{
  int error_code = NO_ERROR;

  REQUIRE (KIND_UNREGISTERED < STREAM_KIND_MAX);

  CHECK (stream_session_create (NULL, KIND_UNREGISTERED, NULL, 0, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_SUPPORTED);
  CHECK (test_Last_error == ER_STREAM_NOT_SUPPORTED);
  CHECK (stream_kind_find (KIND_UNREGISTERED) == NULL);
}

TEST_CASE_METHOD (registry_fixture, "the factory's own refusal is passed through", "[stream_session]")
{
  int error_code = NO_ERROR;

  CHECK (stream_session_create (NULL, KIND_REFUSING, EMPTY_CONFIG.data (), (int) EMPTY_CONFIG.size (), &error_code)
	 == NULL);
  CHECK (error_code == ER_STREAM_SESSION_ERROR);
}

TEST_CASE_METHOD (registry_fixture, "the config blob reaches the factory bounded by its length", "[stream_session]")
{
  std::string config = versioned ("kind-specific bytes");
  int error_code = ER_FAILED;

  stream_session *s = stream_session_create (NULL, KIND_A, config.data (), (int) config.size (), &error_code);
  REQUIRE (s != NULL);
  CHECK (error_code == NO_ERROR);
  delete s;

  /* a length that cannot hold the version is refused before any factory reads the blob */
  error_code = NO_ERROR;
  CHECK (stream_session_create (NULL, KIND_A, NULL, -1, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_INVALID_USE);
  CHECK (test_Factory_calls == 1);
}

TEST_CASE_METHOD (registry_fixture, "the core checks the config version before the factory runs", "[stream_session]")
{
  std::string zero = versioned ("x", 0), negative = versioned ("x", -1), newer = versioned ("x", 2);
  int error_code = NO_ERROR;

  CHECK (stream_session_create (NULL, KIND_A, "abc", 3, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_INVALID_USE);
  CHECK (stream_session_create (NULL, KIND_A, zero.data (), (int) zero.size (), &error_code) == NULL);
  CHECK (error_code == ER_STREAM_INVALID_USE);
  CHECK (stream_session_create (NULL, KIND_A, negative.data (), (int) negative.size (), &error_code) == NULL);
  CHECK (error_code == ER_STREAM_INVALID_USE);

  /* newer than the kind takes: the client is told, and may send an older one */
  CHECK (stream_session_create (NULL, KIND_A, newer.data (), (int) newer.size (), &error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_SUPPORTED);
  CHECK (test_Last_error == ER_STREAM_NOT_SUPPORTED);
  CHECK (stream_source_create (NULL, KIND_DOWNLOAD, newer.data (), (int) newer.size (), &error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_SUPPORTED);

  CHECK (test_Factory_calls == 0);
}

TEST_CASE_METHOD (registry_fixture, "the seam carries bytes through to the binding's count", "[stream_session]")
{
  int error_code = ER_FAILED;
  stream_result result = { -1 };

  stream_session *s = stream_session_create (NULL, KIND_A, EMPTY_CONFIG.data (), (int) EMPTY_CONFIG.size (), &error_code);
  REQUIRE (s != NULL);

  CHECK (s->receive_chunk (NULL, "abc", 3) == NO_ERROR);
  CHECK (s->receive_chunk (NULL, "de", 2) == NO_ERROR);
  CHECK (s->finish (NULL, &result) == NO_ERROR);
  CHECK (result.count == 5);

  /* abort () drops whatever had not been reported yet */
  CHECK (s->receive_chunk (NULL, "fgh", 3) == NO_ERROR);
  s->abort (NULL);
  CHECK (s->finish (NULL, &result) == NO_ERROR);
  CHECK (result.count == 0);

  delete s;
}

TEST_CASE_METHOD (registry_fixture, "each kind answers for its own unit of work", "[stream_session]")
{
  /* the transport reads this off the registry rather than off the wire, so a
   * client cannot claim a commit its consumer never promised */
  REQUIRE (stream_kind_find (KIND_A) != NULL);
  REQUIRE (stream_kind_find (KIND_STAGING) != NULL);
  CHECK (stream_kind_find (KIND_A)->ends_unit_of_work == true);
  CHECK (stream_kind_find (KIND_STAGING)->ends_unit_of_work == false);
  CHECK (stream_kind_find (KIND_DOWNLOAD)->direction == STREAM_DOWNLOAD);
}

TEST_CASE_METHOD (registry_fixture, "a record that does not hold together is refused", "[stream_session]")
{
  stream_kind_desc ends_download = { STREAM_DOWNLOAD, NULL, make_source, true, 1 };
  stream_kind_desc sinking_download = { STREAM_DOWNLOAD, make_fake<'X'>, make_source, false, 1 };
  stream_kind_desc sourceless_download = { STREAM_DOWNLOAD, NULL, NULL, false, 1 };
  stream_kind_desc sourced_upload = { STREAM_UPLOAD, make_fake<'X'>, make_source, true, 1 };
  stream_kind_desc sinkless_upload = { STREAM_UPLOAD, NULL, NULL, true, 1 };
  stream_kind_desc unversioned = upload_desc (make_fake<'X'>, true);

  unversioned.config_version_max = 0;

  /* a download ends no statement, and a factory only of the kind's own direction */
  CHECK (stream_kind_register (KIND_UNREGISTERED, ends_download) == ER_STREAM_SESSION_ERROR);
  CHECK (stream_kind_register (KIND_UNREGISTERED, sinking_download) == ER_STREAM_SESSION_ERROR);
  CHECK (stream_kind_register (KIND_UNREGISTERED, sourceless_download) == ER_STREAM_SESSION_ERROR);
  CHECK (stream_kind_register (KIND_UNREGISTERED, sourced_upload) == ER_STREAM_SESSION_ERROR);
  CHECK (stream_kind_register (KIND_UNREGISTERED, sinkless_upload) == ER_STREAM_SESSION_ERROR);
  CHECK (stream_kind_register (STREAM_KIND_MAX, upload_desc (make_fake<'X'>, true)) == ER_STREAM_SESSION_ERROR);
  /* every config starts with a version, so a kind names the highest it takes */
  CHECK (stream_kind_register (KIND_UNREGISTERED, unversioned) == ER_STREAM_SESSION_ERROR);

  CHECK (stream_kind_find (KIND_UNREGISTERED) == NULL);

  /* two consumers that picked the same number: the second is told, and the first keeps its kind */
  CHECK (stream_kind_register (KIND_A, upload_desc (make_fake<'X'>, false)) == ER_STREAM_SESSION_ERROR);
  CHECK (stream_kind_find (KIND_A)->ends_unit_of_work == true);
}

TEST_CASE_METHOD (registry_fixture, "a kind opened in the wrong direction is refused before its factory runs",
		  "[stream_session]")
{
  int error_code = NO_ERROR;

  CHECK (stream_source_create (NULL, KIND_A, NULL, 0, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_SUPPORTED);

  error_code = NO_ERROR;
  CHECK (stream_session_create (NULL, KIND_DOWNLOAD, NULL, 0, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_SUPPORTED);

  CHECK (test_Factory_calls == 0);
}

TEST_CASE_METHOD (registry_fixture, "the client half answers who may open a kind", "[stream_session]")
{
  stream_kind_client_desc unchecked = { true, NULL };

  stream_kind_client_desc closed = { false, NULL };

  /* a driver-openable kind has to say who may open it */
  CHECK (stream_kind_client_register (KIND_UNREGISTERED, unchecked) == ER_STREAM_SESSION_ERROR);
  CHECK (stream_kind_client_check_driver_open (KIND_UNREGISTERED) == ER_STREAM_NOT_SUPPORTED);

  /* a kind registered already keeps its first record */
  CHECK (stream_kind_client_register (KIND_DOWNLOAD, closed) == ER_STREAM_SESSION_ERROR);

  CHECK (stream_kind_client_check_driver_open (KIND_DOWNLOAD) == NO_ERROR);
  CHECK (stream_kind_client_check_driver_open (KIND_STAGING) == ER_STREAM_NOT_SUPPORTED);
  /* a kind that no client half names -- COPY's, opened by its statement -- is not a driver's to open */
  CHECK (stream_kind_client_check_driver_open (KIND_A) == ER_STREAM_NOT_SUPPORTED);
  CHECK (stream_kind_client_check_driver_open (STREAM_KIND_MAX) == ER_STREAM_NOT_SUPPORTED);

  CHECK (stream_kind_client_authorize (KIND_DOWNLOAD, "x", 1) == NO_ERROR);
  CHECK (stream_kind_client_authorize (KIND_STAGING, "x", 1) == ER_AU_SELECT_FAILURE);
  CHECK (test_Authorized == 2);

  /* the question was never answered, so it is not taken as yes */
  CHECK (stream_kind_client_authorize (KIND_A, "x", 1) == ER_STREAM_NOT_SUPPORTED);
  CHECK (test_Authorized == 2);
}

TEST_CASE_METHOD (registry_fixture, "a handle resolves only where it was issued", "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID), other_session (TEST_HEAP_ID);
  std::int64_t download = 0, refused = -1;
  int error_code = NO_ERROR;

  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &download) == NO_ERROR);
  CHECK (download > 0);

  /* only in the transaction that opened it, and only in its session */
  stream_source *source = table.get_source (NULL, download, TRAN_1, TRID_1, &error_code);
  CHECK (source != NULL);
  table.put (NULL, download);
  CHECK (table.get_source (NULL, download, TRAN_2, TRID_2, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_OPEN);
  error_code = NO_ERROR;
  CHECK (other_session.get_source (NULL, download, TRAN_1, TRID_1, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_OPEN);
  CHECK (test_Last_error == ER_STREAM_NOT_OPEN);

  /* and released only by that transaction: another one's release passes over it, without an error */
  table.release (NULL, download, TRAN_2);
  other_session.release (NULL, download, TRAN_1);
  CHECK (test_Closed == 0);
  CHECK (table.get_source (NULL, download, TRAN_1, TRID_1, &error_code) != NULL);
  table.put (NULL, download);

  /* only a download is issued a handle; what was refused is closed */
  CHECK (table.issue (NULL, KIND_STAGING, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"),
		      &refused) == ER_STREAM_NOT_SUPPORTED);
  CHECK (refused == 0);
  CHECK (test_Closed == 1);

  table.clear (NULL);
  CHECK (test_Closed == 2);
}

TEST_CASE_METHOD (registry_fixture, "handle numbers are positive and never repeat across sessions", "[stream_handle]")
{
  std::set<std::int64_t> seen;
  stream_handle_table tables[3] { stream_handle_table (TEST_HEAP_ID), stream_handle_table (TEST_HEAP_ID),
				  stream_handle_table (TEST_HEAP_ID)
				};

  for (int round = 0; round < 100; round++)
    {
      for (stream_handle_table &t : tables)
	{
	  std::int64_t h = 0;

	  REQUIRE (t.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &h) == NO_ERROR);
	  CHECK (h > 0);
	  CHECK (seen.insert (h).second);
	  t.release (NULL, h, TRAN_1);
	}
    }
}

TEST_CASE_METHOD (registry_fixture, "a pin is exclusive", "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::int64_t download = 0;
  int error_code = NO_ERROR;

  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &download) == NO_ERROR);

  REQUIRE (table.get_source (NULL, download, TRAN_1, TRID_1, &error_code) != NULL);
  /* a second READ sent before the first one's reply: refused, not serialized */
  CHECK (table.get_source (NULL, download, TRAN_1, TRID_1, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_INVALID_USE);
  table.put (NULL, download);
  CHECK (table.get_source (NULL, download, TRAN_1, TRID_1, &error_code) != NULL);
  table.put (NULL, download);

  table.clear (NULL);
}

TEST_CASE_METHOD (registry_fixture, "a release during a pin waits for the put and refuses new pins",
		  "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::int64_t download = 0;
  int error_code = NO_ERROR;

  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &download) == NO_ERROR);
  REQUIRE (table.get_source (NULL, download, TRAN_1, TRID_1, &error_code) != NULL);

  table.release (NULL, download, TRAN_1);
  CHECK (test_Closed == 0);
  CHECK (table.get_source (NULL, download, TRAN_1, TRID_1, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_OPEN);

  table.put (NULL, download);
  CHECK (test_Closed == 1);

  /* gone, and releasing it again is not an error */
  table.release (NULL, download, TRAN_1);
  table.release (NULL, 12345, TRAN_1);
  CHECK (test_Closed == 1);
}

TEST_CASE_METHOD (registry_fixture, "a transaction end releases only that transaction's handles", "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::int64_t d1 = 0, d2 = 0;
  int error_code = NO_ERROR;

  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("a"), &d1) == NO_ERROR);
  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_2, TRID_2, CLIENT_1, new fake_source ("b"), &d2) == NO_ERROR);

  table.end_tran (NULL, TRAN_1);
  CHECK (test_Closed == 1);
  CHECK (table.get_source (NULL, d1, TRAN_1, TRID_1, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_OPEN);
  CHECK (table.get_source (NULL, d2, TRAN_2, TRID_2, &error_code) != NULL);
  table.put (NULL, d2);

  /* an end that finds the handle pinned leaves it to the put */
  REQUIRE (table.get_source (NULL, d2, TRAN_2, TRID_2, &error_code) != NULL);
  table.end_tran (NULL, TRAN_2);
  CHECK (test_Closed == 1);
  table.put (NULL, d2);
  CHECK (test_Closed == 2);

  table.clear (NULL);
  CHECK (test_Closed == 2);
}

TEST_CASE_METHOD (registry_fixture, "a connection's close leaves the handles another connection issued",
		  "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::int64_t download = 0;
  int error_code = NO_ERROR;

  /* the old connection's close, processed after its client attached again on a new one */
  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_2, new fake_source ("v"), &download) == NO_ERROR);
  table.end_client (NULL, CLIENT_1);
  CHECK (test_Closed == 0);
  CHECK (table.get_source (NULL, download, TRAN_1, TRID_1, &error_code) != NULL);
  table.put (NULL, download);

  table.clear (NULL);
  CHECK (test_Closed == 1);
}

TEST_CASE_METHOD (registry_fixture, "a connection's close releases its handles", "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::int64_t mine = 0, pinned = 0, reused = 0;
  int error_code = NO_ERROR;

  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("a"), &mine) == NO_ERROR);
  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("b"), &pinned) == NO_ERROR);
  /* the same tran_index, issued to the next connection that was given it */
  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_2, new fake_source ("c"), &reused) == NO_ERROR);

  REQUIRE (table.get_source (NULL, pinned, TRAN_1, TRID_1, &error_code) != NULL);
  table.end_client (NULL, CLIENT_1);
  CHECK (test_Closed == 1);
  CHECK (table.get_source (NULL, mine, TRAN_1, TRID_1, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_OPEN);

  /* one in use goes at its put, as with any release */
  table.put (NULL, pinned);
  CHECK (test_Closed == 2);
  CHECK (table.get_source (NULL, pinned, TRAN_1, TRID_1, &error_code) == NULL);

  CHECK (table.get_source (NULL, reused, TRAN_1, TRID_1, &error_code) != NULL);
  table.put (NULL, reused);

  table.clear (NULL);
  CHECK (test_Closed == 3);
}

TEST_CASE_METHOD (registry_fixture, "the limits refuse an issue and close what was refused", "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::vector<std::int64_t> handles;
  std::int64_t h = 0;
  int error_code = NO_ERROR;

  for (int i = 0; i < STREAM_HANDLE_MAX_PER_TRAN; i++)
    {
      REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &h) == NO_ERROR);
      handles.push_back (h);
    }

  CHECK (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &h) == ER_STREAM_INVALID_USE);
  CHECK (h == 0);
  CHECK (test_Closed == 1);

  /* an open at the limit is refused before its source is built */
  {
    std::vector<char> buf (stream_read_bound (8));
    int nread = 0, reply_flags = 0;

    CHECK (open_payload (table, KIND_DOWNLOAD, "v", 8, 0, buf.data (), &nread, &reply_flags, &h)
	   == ER_STREAM_INVALID_USE);
    CHECK (test_Factory_calls == 0);
  }

  /* per transaction: another one is not charged for it */
  CHECK (table.issue (NULL, KIND_DOWNLOAD, TRAN_2, TRID_2, CLIENT_1, new fake_source ("v"), &h) == NO_ERROR);

  /* a release requested during a pin frees the slot at once */
  REQUIRE (table.get_source (NULL, handles[0], TRAN_1, TRID_1, &error_code) != NULL);
  table.release (NULL, handles[0], TRAN_1);
  CHECK (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &h) == NO_ERROR);
  table.put (NULL, handles[0]);

  table.clear (NULL);
}

namespace
{
  /* workers of one connection; the table only compares them, so any distinct addresses do */
  THREAD_ENTRY *const WORKER_1 = reinterpret_cast<THREAD_ENTRY *> (static_cast<std::uintptr_t> (0x1000));
  THREAD_ENTRY *const WORKER_2 = reinterpret_cast<THREAD_ENTRY *> (static_cast<std::uintptr_t> (0x2000));
  THREAD_ENTRY *const WORKER_3 = reinterpret_cast<THREAD_ENTRY *> (static_cast<std::uintptr_t> (0x3000));
  THREAD_ENTRY *const WORKER_4 = reinterpret_cast<THREAD_ENTRY *> (static_cast<std::uintptr_t> (0x4000));

  /* long enough for a transaction end that does not wait to have returned */
  const std::chrono::milliseconds SETTLE (100);
}

TEST_CASE_METHOD (registry_fixture, "a transaction end waits for a read another worker is running", "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::int64_t download = 0;
  int error_code = NO_ERROR;
  std::atomic<bool> ended (false);

  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &download) == NO_ERROR);
  REQUIRE (table.get_source (WORKER_1, download, TRAN_1, TRID_1, &error_code) != NULL);

  /* a COMMIT sent behind the READ */
  std::thread commit ([&] ()
  {
    table.end_tran (WORKER_2, TRAN_1);
    ended = true;
  });

  std::this_thread::sleep_for (SETTLE);
  CHECK_FALSE (ended);
  CHECK (test_Closed == 0);

  /* the source is closed after the read, while the transaction is still there */
  table.put (WORKER_1, download);
  commit.join ();
  CHECK (ended);
  CHECK (test_Closed == 1);
  CHECK (table.get_source (NULL, download, TRAN_1, TRID_1, &error_code) == NULL);
}

TEST_CASE_METHOD (registry_fixture, "a transaction end waits for an open another worker is running",
		  "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::int64_t download = 0;
  int error_code = NO_ERROR;
  std::atomic<bool> ended (false);

  REQUIRE (table.begin_open (WORKER_1, TRAN_1, &error_code));

  std::thread commit ([&] ()
  {
    table.end_tran (WORKER_2, TRAN_1);
    ended = true;
  });

  std::this_thread::sleep_for (SETTLE);
  CHECK_FALSE (ended);

  /* the handle comes out in the transaction that built its source, and goes with it */
  REQUIRE (table.issue (WORKER_1, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &download) == NO_ERROR);
  table.end_open (WORKER_1);
  commit.join ();
  CHECK (ended);
  CHECK (test_Closed == 1);
  CHECK (table.get_source (NULL, download, TRAN_1, TRID_1, &error_code) == NULL);
}

TEST_CASE_METHOD (registry_fixture, "a transaction end waits neither for its own thread nor for another transaction",
		  "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::int64_t d1 = 0, d2 = 0;
  int error_code = NO_ERROR;

  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("a"), &d1) == NO_ERROR);
  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_2, TRID_2, CLIENT_2, new fake_source ("b"), &d2) == NO_ERROR);
  REQUIRE (table.get_source (WORKER_1, d1, TRAN_1, TRID_1, &error_code) != NULL);
  REQUIRE (table.get_source (WORKER_2, d2, TRAN_2, TRID_2, &error_code) != NULL);

  /* the worker that holds the pin ends its own transaction: the release waits for its put */
  table.end_tran (WORKER_1, TRAN_1);
  CHECK (test_Closed == 0);
  table.put (WORKER_1, d1);
  CHECK (test_Closed == 1);

  /* TRAN_2's read is not TRAN_1's; this returns at once */
  table.end_tran (WORKER_1, TRAN_1);
  table.put (WORKER_2, d2);
  table.clear (NULL);
  CHECK (test_Closed == 2);
}

TEST_CASE_METHOD (registry_fixture, "a session's end waits for the reads and opens of every transaction",
		  "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::int64_t download = 0;
  int error_code = NO_ERROR;
  std::atomic<bool> ended (false);

  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &download) == NO_ERROR);
  REQUIRE (table.get_source (WORKER_1, download, TRAN_1, TRID_1, &error_code) != NULL);
  REQUIRE (table.begin_open (WORKER_3, TRAN_2, &error_code));

  /* an END_SESSION sent behind a READ and a READ_OPEN */
  std::thread end_session ([&] ()
  {
    table.clear (WORKER_2);
    ended = true;
  });

  std::this_thread::sleep_for (SETTLE);
  CHECK_FALSE (ended);
  table.put (WORKER_1, download);
  std::this_thread::sleep_for (SETTLE);
  CHECK_FALSE (ended);
  table.end_open (WORKER_3);
  end_session.join ();
  CHECK (ended);
  CHECK (test_Closed == 1);

  /* a request that found the table before the session ended opens nothing */
  CHECK_FALSE (table.begin_open (WORKER_1, TRAN_1, &error_code));
  CHECK (error_code == ER_STREAM_NOT_OPEN);

  /* the entry's next session */
  table.reopen ();
  error_code = NO_ERROR;
  CHECK (table.begin_open (WORKER_1, TRAN_1, &error_code));
  table.end_open (WORKER_1);
}

TEST_CASE_METHOD (registry_fixture, "a session's end does not wait for a stuck worker", "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::int64_t download = 0;
  int error_code = NO_ERROR;

  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &download) == NO_ERROR);
  REQUIRE (table.get_source (WORKER_1, download, TRAN_1, TRID_1, &error_code) != NULL);

  /* returns at once; the pinned source closes at its put */
  table.clear (WORKER_2, [] (THREAD_ENTRY *holder, int tran_index)
  {
    (void) tran_index;
    return holder == WORKER_1;
  });
  CHECK (test_Closed == 0);
  table.put (WORKER_1, download);
  CHECK (test_Closed == 1);
}

namespace
{
  /* WORKER_1 turns into a deadlock victim, which waits for the other workers in turn */
  std::atomic<bool> test_Victim (false);

  bool
  worker_1_is_victim (THREAD_ENTRY *holder, int tran_index)
  {
    (void) tran_index;
    return test_Victim && holder == WORKER_1;
  }
}

TEST_CASE_METHOD (registry_fixture, "a transaction end does not wait for a deadlock victim", "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::int64_t download = 0, other = 0;
  int error_code = NO_ERROR;
  std::atomic<bool> ended (false);

  test_Victim = false;
  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &download) == NO_ERROR);
  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("w"), &other) == NO_ERROR);
  REQUIRE (table.get_source (WORKER_1, download, TRAN_1, TRID_1, &error_code) != NULL);
  REQUIRE (table.get_source (WORKER_3, other, TRAN_1, TRID_1, &error_code) != NULL);

  std::thread commit ([&] ()
  {
    table.end_tran (WORKER_2, TRAN_1, worker_1_is_victim);
    ended = true;
  });

  std::this_thread::sleep_for (SETTLE);
  CHECK_FALSE (ended);

  /* the read on WORKER_3 is still waited for */
  test_Victim = true;
  std::this_thread::sleep_for (SETTLE);
  CHECK_FALSE (ended);

  table.put (WORKER_3, other);
  commit.join ();
  CHECK (ended);
  CHECK (test_Closed == 1);
  /* the victim's read gives its handle up at the put */
  table.put (WORKER_1, download);
  CHECK (test_Closed == 2);
}

TEST_CASE_METHOD (registry_fixture, "a handle does not resolve in the next transaction of its index",
		  "[stream_handle]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::int64_t download = 0;
  int error_code = NO_ERROR;

  /* an open that a client sent behind its commit, issued while the commit was ending the transaction */
  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("v"), &download) == NO_ERROR);
  CHECK (table.get_source (NULL, download, TRAN_1, TRID_1_NEXT, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_OPEN);

  /* the next end of the index releases it */
  table.end_tran (NULL, TRAN_1);
  CHECK (test_Closed == 1);
}

TEST_CASE_METHOD (registry_fixture, "reads, releases and a transaction end on several workers close each source once",
		  "[stream_handle]")
{
  const int ROUNDS = 50;
  const int HANDLES = 8;
  const int READS = 200;

  for (int round = 0; round < ROUNDS; round++)
    {
      stream_handle_table table (TEST_HEAP_ID);
      std::vector<std::int64_t> handles (HANDLES);
      int closed_before = test_Closed;

      for (std::int64_t &h : handles)
	{
	  REQUIRE (table.issue (NULL, KIND_DOWNLOAD, TRAN_1, TRID_1, CLIENT_1, new fake_source ("value"), &h) == NO_ERROR);
	}

      auto reader = [&] (THREAD_ENTRY *worker, int offset)
      {
	char buf[8];
	int nread = 0;
	bool eof = false;
	int error_code = NO_ERROR;

	for (int i = 0; i < READS; i++)
	  {
	    int k = (i + offset) % HANDLES;
	    std::int64_t h = handles[k];
	    stream_source *source = table.get_source (worker, h, TRAN_1, TRID_1, &error_code);

	    if (source != NULL)
	      {
		(void) source->read (worker, buf, (int) sizeof (buf), &nread, &eof);
		table.put (worker, h);
	      }
	  }
      };
      std::thread r1 (reader, WORKER_1, 0);
      std::thread r2 (reader, WORKER_2, HANDLES / 2);
      std::thread releaser ([&] ()
      {
	for (int i = 0; i < HANDLES; i += 2)
	  {
	    table.release (WORKER_3, handles[i], TRAN_1);
	  }
      });
      std::thread commit ([&] ()
      {
	table.end_tran (WORKER_4, TRAN_1);
      });

      r1.join ();
      r2.join ();
      releaser.join ();
      commit.join ();

      /* everything went with the transaction, each source closed by whoever let it go last */
      CHECK (test_Closed - closed_before == HANDLES);
      for (std::int64_t h : handles)
	{
	  int error_code = NO_ERROR;
	  CHECK (table.get_source (NULL, h, TRAN_1, TRID_1, &error_code) == NULL);
	}
      table.clear (NULL);
      CHECK (test_Closed - closed_before == HANDLES);
    }
}

TEST_CASE_METHOD (registry_fixture, "a value within one read comes back with the open and leaves no handle",
		  "[stream_download]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::vector<char> buf (stream_read_bound (64));
  int nread = 0, reply_flags = 0;
  std::int64_t handle = -1;

  REQUIRE (open_payload (table, KIND_DOWNLOAD, "hello", 64,
			 STREAM_FLAG_RELEASE_AT_EOF, buf.data (), &nread, &reply_flags, &handle) == NO_ERROR);
  CHECK (handle == 0);
  CHECK (std::string (buf.data (), (size_t) nread) == "hello");
  CHECK (reply_flags == (STREAM_FLAG_EOF | STREAM_FLAG_RELEASED));
  CHECK (test_Closed == 1);

  /* without RELEASE_AT_EOF the client keeps the handle and releases it itself */
  REQUIRE (open_payload (table, KIND_DOWNLOAD, "hello", 64, 0, buf.data (), &nread,
			 &reply_flags, &handle) == NO_ERROR);
  CHECK (handle > 0);
  CHECK (reply_flags == STREAM_FLAG_EOF);

  /* a read after eof is not an error */
  REQUIRE (stream_download_read (NULL, table, handle, TRAN_1, TRID_1, 64, 0, buf.data (), &nread,
				 &reply_flags) == NO_ERROR);
  CHECK (nread == 0);
  CHECK (reply_flags == STREAM_FLAG_EOF);

  table.release (NULL, handle, TRAN_1);
  CHECK (test_Closed == 2);
}

TEST_CASE_METHOD (registry_fixture, "a larger value reads to eof and releases at eof when asked",
		  "[stream_download]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::string value (10000, 'x');
  std::vector<char> buf (stream_read_bound (4096));
  int nread = 0, reply_flags = 0;
  std::int64_t handle = 0;

  for (size_t i = 0; i < value.size (); i++)
    {
      value[i] = (char) ('a' + i % 26);
    }

  REQUIRE (open_payload (table, KIND_DOWNLOAD, value,
			 4096, STREAM_FLAG_RELEASE_AT_EOF, buf.data (), &nread, &reply_flags, &handle)
	   == NO_ERROR);
  REQUIRE (handle > 0);
  CHECK (nread == 4096);
  CHECK (reply_flags == 0);

  std::string got (buf.data (), (size_t) nread);

  REQUIRE (stream_download_read (NULL, table, handle, TRAN_1, TRID_1, 4096, 0, buf.data (), &nread,
				 &reply_flags) == NO_ERROR);
  got.append (buf.data (), (size_t) nread);
  REQUIRE (stream_download_read (NULL, table, handle, TRAN_1, TRID_1, 4096, STREAM_FLAG_RELEASE_AT_EOF, buf.data (),
				 &nread,
				 &reply_flags) == NO_ERROR);
  got.append (buf.data (), (size_t) nread);
  CHECK (reply_flags == (STREAM_FLAG_EOF | STREAM_FLAG_RELEASED));
  CHECK (got == value);
  CHECK (test_Closed == 1);

  /* released: the next READ does not resolve */
  CHECK (stream_download_read (NULL, table, handle, TRAN_1, TRID_1, 4096, 0, buf.data (), &nread, &reply_flags)
	 == ER_STREAM_NOT_OPEN);
}

TEST_CASE_METHOD (registry_fixture, "an unbundled open issues a handle and reads nothing", "[stream_download]")
{
  stream_handle_table table (TEST_HEAP_ID);
  int nread = -1, reply_flags = -1;
  std::int64_t handle = 0;

  REQUIRE (open_payload (table, KIND_DOWNLOAD, "abc", 0, 0, NULL, &nread,
			 &reply_flags, &handle) == NO_ERROR);
  CHECK (handle > 0);
  CHECK (nread == 0);
  CHECK (reply_flags == 0);
  CHECK (read_all (table, handle, 2) == "abc");

  table.clear (NULL);
}

TEST_CASE_METHOD (registry_fixture, "a failed read releases its handle", "[stream_download]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::vector<char> buf (16);
  int nread = 0, reply_flags = 0;
  std::int64_t handle = 0;

  REQUIRE (open_payload (table, KIND_DOWNLOAD, "?fail", 0, 0, NULL, &nread,
			 &reply_flags, &handle) == NO_ERROR);
  CHECK (stream_download_read (NULL, table, handle, TRAN_1, TRID_1, 16, 0, buf.data (), &nread, &reply_flags)
	 == ER_STREAM_SESSION_ERROR);
  CHECK (test_Closed == 1);
  int error_code = NO_ERROR;
  CHECK (table.get_source (NULL, handle, TRAN_1, TRID_1, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_OPEN);

  /* a failed first read in a bundled open leaves no handle either */
  REQUIRE (open_payload (table, KIND_DOWNLOAD, "?fail", 16, 0, buf.data (), &nread,
			 &reply_flags, &handle) == ER_STREAM_SESSION_ERROR);
  CHECK (handle == 0);
  CHECK (test_Closed == 2);
}

TEST_CASE_METHOD (registry_fixture, "the core holds a source to its read contract and its own bound",
		  "[stream_download]")
{
  stream_handle_table table (TEST_HEAP_ID);
  std::vector<char> buf (16);
  int nread = 0, reply_flags = 0;
  std::int64_t handle = 0;

  /* nothing and no eof would keep a client reading forever */
  CHECK (open_payload (table, KIND_DOWNLOAD, "~", 16, 0, buf.data (), &nread,
		       &reply_flags, &handle) == ER_STREAM_SESSION_ERROR);
  CHECK (handle == 0);
  CHECK (test_Closed == 1);

  CHECK (stream_read_bound (STREAM_READ_MAX_CHUNK + 1) == STREAM_READ_MAX_CHUNK);
  CHECK (stream_read_bound (1 << 30) == STREAM_READ_MAX_CHUNK);
  CHECK (stream_read_bound (100) == 100);

  REQUIRE (open_payload (table, KIND_DOWNLOAD, "abc", 0, 0, NULL, &nread,
			 &reply_flags, &handle) == NO_ERROR);
  CHECK (stream_download_read (NULL, table, handle, TRAN_1, TRID_1, 0, 0, buf.data (), &nread, &reply_flags)
	 == ER_STREAM_INVALID_USE);
  CHECK (open_payload (table, KIND_DOWNLOAD, "abc", -1, 0, NULL, &nread,
		       &reply_flags, &handle) == ER_STREAM_INVALID_USE);
  table.clear (NULL);
}

TEST_CASE_METHOD (registry_fixture, "an open refused by its factory or its kind issues nothing", "[stream_download]")
{
  stream_handle_table table (TEST_HEAP_ID);
  int nread = 0, reply_flags = 0;
  std::int64_t handle = -1;

  CHECK (open_payload (table, KIND_DOWNLOAD, "!no", 0, 0, NULL, &nread,
		       &reply_flags, &handle) == ER_STREAM_SESSION_ERROR);
  CHECK (handle == 0);
  CHECK (open_payload (table, KIND_A, "abc", 0, 0, NULL, &nread, &reply_flags,
		       &handle) == ER_STREAM_NOT_SUPPORTED);
  CHECK (handle == 0);
  CHECK (test_Closed == 0);
}

#if !defined (NDEBUG)
/* The echo kinds a debug build registers (stream_debug_echo.cpp), driven through the registry, the seam and the
 * download table as the server and the CAS drive them. */
namespace
{
  std::string
  echo_config (int version, long long a, int b)
  {
    char c[16];
    unsigned long long v = (unsigned long long) a;

    for (int i = 3; i >= 0; i--)
      {
	c[i] = (char) ((unsigned) version >> (8 * (3 - i)));
      }
    for (int i = 11; i >= 4; i--, v >>= 8)
      {
	c[i] = (char) (v & 0xff);
      }
    for (int i = 15; i >= 12; i--)
      {
	c[i] = (char) ((unsigned) b >> (8 * (15 - i)));
      }
    return std::string (c, sizeof (c));
  }

  struct echo_fixture : registry_fixture
  {
    echo_fixture ()
    {
      static bool registered = false;

      if (!registered)
	{
	  REQUIRE (stream_debug_echo_register_server () == NO_ERROR);
	  REQUIRE (stream_debug_echo_register_client () == NO_ERROR);
	  registered = true;
	}
    }
  };
}

TEST_CASE_METHOD (echo_fixture, "the echo kinds are registered as a driver opens them", "[stream_echo]")
{
  REQUIRE (stream_kind_find (STREAM_KIND_DEBUG_ECHO_UPLOAD) != NULL);
  REQUIRE (stream_kind_find (STREAM_KIND_DEBUG_ECHO_DOWNLOAD) != NULL);
  CHECK (stream_kind_find (STREAM_KIND_DEBUG_ECHO_UPLOAD)->direction == STREAM_UPLOAD);
  CHECK (stream_kind_find (STREAM_KIND_DEBUG_ECHO_UPLOAD)->ends_unit_of_work == false);
  CHECK (stream_kind_find (STREAM_KIND_DEBUG_ECHO_DOWNLOAD)->direction == STREAM_DOWNLOAD);
  CHECK (stream_kind_client_check_driver_open (STREAM_KIND_DEBUG_ECHO_UPLOAD) == NO_ERROR);
  CHECK (stream_kind_client_check_driver_open (STREAM_KIND_DEBUG_ECHO_DOWNLOAD) == NO_ERROR);

  /* a negative version stands for a privilege the user lacks */
  std::string allowed = echo_config (1, -1, 0), refused = echo_config (-1, -1, 0);
  CHECK (stream_kind_client_authorize (STREAM_KIND_DEBUG_ECHO_UPLOAD, allowed.data (), (int) allowed.size ())
	 == NO_ERROR);
  CHECK (stream_kind_client_authorize (STREAM_KIND_DEBUG_ECHO_DOWNLOAD, refused.data (), (int) refused.size ())
	 == ER_STREAM_SESSION_ERROR);
}

TEST_CASE_METHOD (echo_fixture, "the echo upload counts the bytes and refuses past its limit", "[stream_echo]")
{
  int error_code = ER_FAILED;
  stream_result result = { -1 };
  std::string unlimited = echo_config (1, -1, 0), limited = echo_config (1, 10, 0);
  std::string newer = echo_config (2, -1, 0);

  stream_session *s = stream_session_create (NULL, STREAM_KIND_DEBUG_ECHO_UPLOAD, unlimited.data (),
		      (int) unlimited.size (), &error_code);
  REQUIRE (s != NULL);
  CHECK (s->receive_chunk (NULL, "abcdef", 6) == NO_ERROR);
  CHECK (s->receive_chunk (NULL, "gh", 2) == NO_ERROR);
  CHECK (s->finish (NULL, &result) == NO_ERROR);
  CHECK (result.count == 8);
  delete s;

  s = stream_session_create (NULL, STREAM_KIND_DEBUG_ECHO_UPLOAD, limited.data (), (int) limited.size (),
			     &error_code);
  REQUIRE (s != NULL);
  CHECK (s->receive_chunk (NULL, "0123456789", 10) == NO_ERROR);
  CHECK (s->receive_chunk (NULL, "x", 1) == ER_STREAM_SESSION_ERROR);
  s->abort (NULL);
  delete s;

  /* the factory takes every version up to its own, and a config of the fields that version has */
  CHECK (stream_session_create (NULL, STREAM_KIND_DEBUG_ECHO_UPLOAD, newer.data (), (int) newer.size (),
				&error_code) == NULL);
  CHECK (error_code == ER_STREAM_NOT_SUPPORTED);
  CHECK (stream_session_create (NULL, STREAM_KIND_DEBUG_ECHO_UPLOAD, unlimited.data (), 4, &error_code) == NULL);
  CHECK (error_code == ER_STREAM_SESSION_ERROR);

  /* a chunk's sleep holds a server worker, so the delay is bounded */
  std::string slow = echo_config (1, -1, 10001), backwards = echo_config (1, -1, -1);
  CHECK (stream_session_create (NULL, STREAM_KIND_DEBUG_ECHO_UPLOAD, slow.data (), (int) slow.size (), &error_code)
	 == NULL);
  CHECK (error_code == ER_STREAM_SESSION_ERROR);
  CHECK (stream_session_create (NULL, STREAM_KIND_DEBUG_ECHO_UPLOAD, backwards.data (), (int) backwards.size (),
				&error_code) == NULL);
  CHECK (error_code == ER_STREAM_SESSION_ERROR);
}

TEST_CASE_METHOD (echo_fixture, "the echo download comes through the table byte for byte", "[stream_echo]")
{
  const long long length = 3 * 1024 * 1024 + 123;
  const int seed = 7;
  stream_handle_table table (TEST_HEAP_ID);
  std::vector<char> buf (stream_read_bound (STREAM_READ_MAX_CHUNK));
  int nread = 0, reply_flags = 0;
  std::int64_t handle = 0;
  std::string config = echo_config (1, length, seed);

  /* unbundled: open, read to eof, release */
  REQUIRE (stream_download_open (NULL, table, STREAM_KIND_DEBUG_ECHO_DOWNLOAD, config.data (), (int) config.size (),
				 TRAN_1, TRID_1, CLIENT_1, 0, 0, NULL, &nread, &reply_flags, &handle) == NO_ERROR);
  REQUIRE (handle > 0);
  std::string got = read_all (table, handle, STREAM_READ_MAX_CHUNK);
  REQUIRE ((long long) got.size () == length);
  bool same = true;
  for (size_t i = 0; i < got.size (); i++)
    {
      same = same && (unsigned char) got[i] == (unsigned char) (seed + i);
    }
  CHECK (same);
  table.release (NULL, handle, TRAN_1);

  /* bundled, within one read: the open is the whole value and leaves no handle */
  config = echo_config (1, 1000, 200);
  REQUIRE (stream_download_open (NULL, table, STREAM_KIND_DEBUG_ECHO_DOWNLOAD, config.data (), (int) config.size (),
				 TRAN_1, TRID_1, CLIENT_1, 4096, STREAM_FLAG_RELEASE_AT_EOF, buf.data (), &nread,
				 &reply_flags, &handle) == NO_ERROR);
  CHECK (handle == 0);
  CHECK (nread == 1000);
  CHECK ((unsigned char) buf[999] == (unsigned char) (200 + 999));
  CHECK (reply_flags == (STREAM_FLAG_EOF | STREAM_FLAG_RELEASED));

  /* empty: eof with the open */
  config = echo_config (1, 0, 0);
  REQUIRE (stream_download_open (NULL, table, STREAM_KIND_DEBUG_ECHO_DOWNLOAD, config.data (), (int) config.size (),
				 TRAN_1, TRID_1, CLIENT_1, 64, STREAM_FLAG_RELEASE_AT_EOF, buf.data (), &nread, &reply_flags,
				 &handle) == NO_ERROR);
  CHECK (nread == 0);
  CHECK ((reply_flags & STREAM_FLAG_EOF) != 0);

  /* a negative length is the factory's to refuse */
  config = echo_config (1, -5, 0);
  CHECK (stream_download_open (NULL, table, STREAM_KIND_DEBUG_ECHO_DOWNLOAD, config.data (), (int) config.size (),
			       TRAN_1, TRID_1, CLIENT_1, 0, 0, NULL, &nread, &reply_flags, &handle) == ER_STREAM_SESSION_ERROR);

  table.clear (NULL);
}
#endif /* !NDEBUG */
