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

#include "gtest/gtest.h"

#include "dbtype.h"
#include "error_manager.h"
#include "object_domain.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "language_support.h"
#include "thread_manager.hpp"
#include "internal_lob_unit.hpp"

#include <string>
#include <vector>

// Native cache/decoder seam; item retirement is driven explicitly, without WAL or a server.
extern int bridge_la_oos_cache_store (const OID *oid, const char *data, int length);
extern int bridge_la_oos_cache_resolve (const OID *oid, int length, TP_DOMAIN *domain, DB_VALUE *value);
extern int bridge_la_oos_cache_store_chunk (const OID *oid, const OID *next_chunk_oid, const char *data, int length);
extern int bridge_la_sql_log_lob_bytes (const OID *oid, DB_BIGINT packed_length, TP_DOMAIN *domain,
					std::vector<char> &bytes);
extern bool bridge_la_oos_cache_contains (const OID *oid);
extern void bridge_la_oos_cache_retire ();
extern void bridge_la_oos_cache_clear ();
extern size_t bridge_la_oos_cache_bytes ();
extern int bridge_la_oos_cache_count ();
// the cache belongs to an applier's run, a thread group of the server
extern void *bridge_la_run_new (const char *log_path, const char *prefix_name, int log_pagesize);
extern void bridge_la_run_set (void *run);
extern void bridge_la_run_delete (void *run);

namespace
{
  class oos_sql_log_cache : public ::testing::Test
  {
    protected:
      void SetUp () override
      {
	static bool thread_ready = false;
	if (!thread_ready)
	  {
	    /* the server's code runs on a thread entry: this thread's own, as cub_server's main thread has */
	    THREAD_ENTRY *thread_p = NULL;
	    cubthread::initialize (thread_p);
	    thread_ready = true;
	  }
	m_run = bridge_la_run_new ("", "", 4096);
	bridge_la_run_set (m_run);
	bridge_la_oos_cache_clear ();
      }

      void TearDown () override
      {
	bridge_la_oos_cache_clear ();
	bridge_la_run_set (NULL);
	bridge_la_run_delete (m_run);
      }

      void *m_run = NULL;

      std::vector<char> serialize (DB_VALUE *value)
      {
	const PR_TYPE *type = pr_type_from_id (DB_VALUE_TYPE (value));
	std::vector<char> data (type->get_disk_size_of_value (value));
	OR_BUF buf;
	or_init (&buf, data.data (), data.size ());
	EXPECT_EQ (type->data_writeval (&buf, value), NO_ERROR);
	return data;
      }

      void resolve_bits (const OID &oid, const std::vector<char> &data, const std::string &expected)
      {
	DB_VALUE value;
	db_make_null (&value);
	ASSERT_EQ (bridge_la_oos_cache_resolve (&oid, data.size (), tp_domain_resolve_default (DB_TYPE_VARBIT),
						&value), NO_ERROR);
	int bit_length;
	const char *bits = db_get_bit (&value, &bit_length);
	EXPECT_EQ (bit_length, static_cast<int> (expected.size () * 8));
	EXPECT_EQ (std::string (bits, bit_length / 8), expected);
	pr_clear_value (&value);
      }
  };
}

TEST_F (oos_sql_log_cache, CompletedRowsReleasePayloadsAcrossManyRowGroups)
{
  // Two assembled attributes per row, each larger than one OOS chunk. This seam begins after assembly.
  std::string bytes (32768, 'x');
  DB_VALUE original;
  ASSERT_EQ (db_make_varbit (&original, bytes.size () * 8, bytes.data (), bytes.size () * 8), NO_ERROR);
  const auto data = serialize (&original);
  pr_clear_value (&original);

  for (int row = 0; row < 300; ++row)
    {
      OID first = {row * 2, 1, 1};
      OID second = {row * 2 + 1, 1, 1};
      ASSERT_EQ (bridge_la_oos_cache_store (&first, data.data (), data.size ()), NO_ERROR);
      ASSERT_EQ (bridge_la_oos_cache_store (&second, data.data (), data.size ()), NO_ERROR);
      ASSERT_NO_FATAL_FAILURE (resolve_bits (first, data, bytes));
      // The row and any retry must still see both attributes until item retirement.
      ASSERT_NO_FATAL_FAILURE (resolve_bits (first, data, bytes));
      ASSERT_NO_FATAL_FAILURE (resolve_bits (second, data, bytes));
      bridge_la_oos_cache_retire ();
      ASSERT_EQ (bridge_la_oos_cache_bytes (), 0u) << "retired row " << row;
      ASSERT_EQ (bridge_la_oos_cache_count (), 0);
    }
}

TEST_F (oos_sql_log_cache, RetirementPreservesOtherPendingValuesAndReplacementKeys)
{
  const std::string bytes (16384, 'p');
  DB_VALUE original;
  ASSERT_EQ (db_make_varbit (&original, bytes.size () * 8, bytes.data (), bytes.size () * 8), NO_ERROR);
  const auto data = serialize (&original);
  pr_clear_value (&original);
  OID consumed = {7, 1, 1};
  OID pending = {8, 1, 1};
  ASSERT_EQ (bridge_la_oos_cache_store (&pending, data.data (), data.size ()), NO_ERROR);
  ASSERT_EQ (bridge_la_oos_cache_store (&consumed, data.data (), data.size ()), NO_ERROR);
  ASSERT_NO_FATAL_FAILURE (resolve_bits (consumed, data, bytes));
  // mht_put replaces both key and data. Releasing the consumed old owner must preserve the new mapping.
  ASSERT_EQ (bridge_la_oos_cache_store (&consumed, data.data (), data.size ()), NO_ERROR);
  bridge_la_oos_cache_retire ();
  ASSERT_EQ (bridge_la_oos_cache_count (), 2);
  ASSERT_EQ (bridge_la_oos_cache_bytes (), data.size () * 2);
  // the unresolved owner and the replacing entry both stay reachable
  EXPECT_TRUE (bridge_la_oos_cache_contains (&pending));
  EXPECT_TRUE (bridge_la_oos_cache_contains (&consumed));
  ASSERT_NO_FATAL_FAILURE (resolve_bits (consumed, data, bytes));
  bridge_la_oos_cache_retire ();
  ASSERT_EQ (bridge_la_oos_cache_count (), 1);
  // Appending after removal of the consumed tail must preserve the unresolved owner.
  ASSERT_EQ (bridge_la_oos_cache_store (&consumed, data.data (), data.size ()), NO_ERROR);
  ASSERT_NO_FATAL_FAILURE (resolve_bits (pending, data, bytes));
  ASSERT_NO_FATAL_FAILURE (resolve_bits (consumed, data, bytes));
  bridge_la_oos_cache_retire ();
  EXPECT_EQ (bridge_la_oos_cache_count (), 0);
  EXPECT_EQ (bridge_la_oos_cache_bytes (), 0u);
}

TEST_F (oos_sql_log_cache, PendingValuesSurviveEmptyRetirementAndFullCleanupIsRepeatable)
{
  const char payload[] = "pending";
  OID oid = {9, 1, 1};
  ASSERT_EQ (bridge_la_oos_cache_store (&oid, payload, sizeof (payload)), NO_ERROR);
  bridge_la_oos_cache_retire ();
  bridge_la_oos_cache_retire ();
  EXPECT_TRUE (bridge_la_oos_cache_contains (&oid));
  EXPECT_EQ (bridge_la_oos_cache_bytes (), sizeof (payload));
  bridge_la_oos_cache_clear ();
  bridge_la_oos_cache_clear ();
  EXPECT_EQ (bridge_la_oos_cache_count (), 0);
  EXPECT_EQ (bridge_la_oos_cache_bytes (), 0u);
  EXPECT_FALSE (bridge_la_oos_cache_contains (&oid));
}

TEST_F (oos_sql_log_cache, DecodedVarcharOwnsItsBytesAfterRetirement)
{
  const std::string text = "SQL log retains a copied value after the cache owner is released";
  DB_VALUE original;
  ASSERT_EQ (db_make_varchar (&original, text.size (), text.data (), text.size (), INTL_CODESET_UTF8,
			      LANG_COLL_UTF8_EN_CS), NO_ERROR);
  const auto data = serialize (&original);
  pr_clear_value (&original);
  OID oid = {12, 1, 1};
  ASSERT_EQ (bridge_la_oos_cache_store (&oid, data.data (), data.size ()), NO_ERROR);
  DB_VALUE decoded;
  db_make_null (&decoded);
  ASSERT_EQ (bridge_la_oos_cache_resolve (&oid, data.size (), tp_domain_resolve_default (DB_TYPE_VARCHAR),
					  &decoded), NO_ERROR);
  bridge_la_oos_cache_retire ();
  EXPECT_EQ (bridge_la_oos_cache_bytes (), 0u);
  EXPECT_EQ (std::string (db_get_string (&decoded), db_get_string_size (&decoded)), text);
  pr_clear_value (&decoded);
}

namespace
{
  struct unit_shapes
  {
    int compressed = 0;
    int stored_plain = 0;
    int shortened = 0;      // units that take fewer chunks than their plain bytes would
  };

  // Lays out plain as the server's writer does (internal_lob_unit.hpp): units cut from the end, each compressed when
  // that is shorter; returns the chain's chunks, head first.
  std::vector<std::string> internal_lob_chain (const std::string &plain, int chunk_payload, unit_shapes *shapes = NULL)
  {
    const int span = internal_lob_unit_span (chunk_payload);
    std::vector<std::string> units;   // tail first
    std::int64_t end = (std::int64_t) plain.size ();

    while (end > 0)
      {
	const std::int64_t start = end > span ? end - span : 0;
	const int plain_length = (int) (end - start);
	std::string unit (INTERNAL_LOB_UNIT_HEADER_SIZE + cubcompress::bound<cubcompress::LZ4> (plain_length), '\0');
	internal_lob_unit_header header;

	header.plain_length = plain_length;
	header.stored_length = cubcompress::compress<cubcompress::LZ4> (plain.data () + start, plain_length,
			       &unit[INTERNAL_LOB_UNIT_HEADER_SIZE], (int) unit.size () - INTERNAL_LOB_UNIT_HEADER_SIZE);
	header.compressed = header.stored_length > 0 && header.stored_length < plain_length;
	if (!header.compressed)
	  {
	    header.stored_length = plain_length;
	    unit.replace (INTERNAL_LOB_UNIT_HEADER_SIZE, plain_length, plain, start, plain_length);
	  }
	unit.resize (INTERNAL_LOB_UNIT_HEADER_SIZE + header.stored_length);
	internal_lob_unit_put_header (&unit[0], header);
	units.push_back (unit);
	if (shapes != NULL)
	  {
	    const int pieces = (int) ((unit.size () + chunk_payload - 1) / chunk_payload);
	    const int plain_pieces = (INTERNAL_LOB_UNIT_HEADER_SIZE + plain_length + chunk_payload - 1) / chunk_payload;

	    (header.compressed ? shapes->compressed : shapes->stored_plain)++;
	    shapes->shortened += pieces < plain_pieces;
	  }
	end = start;
      }

    std::vector<std::string> chunks;
    for (auto unit = units.rbegin (); unit != units.rend (); ++unit)
      {
	internal_lob_unit_header header;
	EXPECT_TRUE (internal_lob_unit_get_header (unit->data (), span, header));
	for (std::size_t at = 0; at < unit->size (); at += chunk_payload)
	  {
	    chunks.push_back (unit->substr (at, chunk_payload));
	  }
      }
    return chunks;
  }

  // Caches a chain as the applier does, chunk by chunk with each chunk naming the next one; returns the head OID.
  OID store_chain (int pageid, const std::vector<std::string> &chunks)
  {
    std::vector<OID> oids (chunks.size ());
    for (std::size_t i = 0; i < chunks.size (); ++i)
      {
	oids[i] = {pageid, (short) (i + 1), 1};
      }
    for (std::size_t i = chunks.size (); i > 0; --i)
      {
	const OID next = (i < chunks.size ()) ? oids[i] : oid_Null_oid;
	EXPECT_EQ (bridge_la_oos_cache_store_chunk (&oids[i - 1], &next, chunks[i - 1].data (),
		   (int) chunks[i - 1].size ()), NO_ERROR);
      }
    return oids[0];
  }

  DB_BIGINT packed_length (int kind, DB_BIGINT length)
  {
    return (DB_BIGINT) (((UINT64) kind << OR_OOS_KIND_SHIFT) | (UINT64) length);
  }

  // Four full units and a short head: text compresses, a unit of random bytes is stored as it is, and the 'x' run
  // at the tail takes fewer chunks than its plain bytes.
  std::string mixed_value (int chunk_payload)
  {
    std::string plain;
    for (int i = 0; (int) plain.size () < internal_lob_unit_span (chunk_payload); ++i)
      {
	plain += "row " + std::to_string (i) + ": the applier decodes a compressed chain for the SQL log\n";
      }
    plain.resize (internal_lob_unit_span (chunk_payload));
    unsigned int seed = 12345;
    for (int i = 0; i < 2 * internal_lob_unit_span (chunk_payload); ++i)
      {
	seed = seed * 1103515245 + 12345;
	plain += (char) (seed >> 16);
      }
    plain += std::string (internal_lob_unit_span (chunk_payload) + 777, 'x');
    return plain;
  }
}

TEST_F (oos_sql_log_cache, InternalClobChainIsReadAsItsPlainBytes)
{
  const int chunk_payload = 1000;
  const std::string plain = mixed_value (chunk_payload);
  unit_shapes shapes;
  const OID head = store_chain (30, internal_lob_chain (plain, chunk_payload, &shapes));
  ASSERT_GT (shapes.compressed, 0);
  ASSERT_GT (shapes.stored_plain, 0);
  ASSERT_GT (shapes.shortened, 0);

  std::vector<char> bytes;
  ASSERT_EQ (bridge_la_sql_log_lob_bytes (&head, packed_length (OR_OOS_KIND_CLOB, plain.size ()),
					  tp_domain_resolve_default (DB_TYPE_CLOB), bytes), NO_ERROR);
  EXPECT_EQ (std::string (bytes.begin (), bytes.end ()), plain);
}

TEST_F (oos_sql_log_cache, InternalBlobChainIsReadAsItsPlainBytes)
{
  const int chunk_payload = 1000;
  const std::string plain = mixed_value (chunk_payload);
  const OID head = store_chain (31, internal_lob_chain (plain, chunk_payload));
  const DB_BIGINT bits = (DB_BIGINT) plain.size () * 8 - 3;

  std::vector<char> bytes;
  ASSERT_EQ (bridge_la_sql_log_lob_bytes (&head, packed_length (OR_OOS_KIND_BLOB, bits),
					  tp_domain_resolve_default (DB_TYPE_BLOB), bytes), NO_ERROR);
  EXPECT_EQ (std::string (bytes.begin (), bytes.end ()), plain);
}

TEST_F (oos_sql_log_cache, DamagedInternalLobChainIsRefused)
{
  const int chunk_payload = 1000;
  const std::string plain = mixed_value (chunk_payload);
  const DB_BIGINT length = packed_length (OR_OOS_KIND_CLOB, plain.size ());
  std::vector<char> bytes;

  auto chunks = internal_lob_chain (plain, chunk_payload);
  chunks.pop_back ();   // the tail chunk never arrived
  const OID cut = store_chain (32, chunks);
  EXPECT_NE (bridge_la_sql_log_lob_bytes (&cut, length, tp_domain_resolve_default (DB_TYPE_CLOB), bytes), NO_ERROR);

  chunks = internal_lob_chain (plain, chunk_payload);
  chunks[0][INTERNAL_LOB_UNIT_HEADER_SIZE] ^= 0x5a;   // the first byte of the head unit's LZ4 block
  const OID damaged = store_chain (33, chunks);
  EXPECT_NE (bridge_la_sql_log_lob_bytes (&damaged, length, tp_domain_resolve_default (DB_TYPE_CLOB), bytes),
	     NO_ERROR);

  const OID plain_only = store_chain (34, { plain });   // not units at all
  EXPECT_NE (bridge_la_sql_log_lob_bytes (&plain_only, length, tp_domain_resolve_default (DB_TYPE_CLOB), bytes),
	     NO_ERROR);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  // the SQL log decoder reports through the error manager (a CLOB value also draws a charset warning)
  er_init (NULL, ER_NEVER_EXIT);
  lang_init ();
  tp_init ();
  lang_set_charset_lang ("en_US.utf8");
  return RUN_ALL_TESTS ();
}
