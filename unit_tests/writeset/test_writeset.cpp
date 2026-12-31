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
 * test_writeset.cpp - behavior tests for the writeset collection and global
 *                         commit history.
 *
 * Behavior cases pin down the dependency rules the parallel slave relies on:
 * who waits behind whom, what is published into the history, and how fallback
 * preserves commit order. The per-key micro-benchmarks live in
 * test_writeset_bench.cpp; the contention sweeps in
 * test_writeset_stress.cpp.
 */

#include "test_writeset_common.hpp"

#include "intl_support.h"
#include "language_support.h"
#include "numeric_opfunc.h"
#include "resource_tracker.hpp"
#include "thread_manager.hpp"

#include <atomic>
#include <cstring>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <string>
#include <vector>

using namespace wstest;

static void
require_write_ref_same_hash (TP_DOMAIN *parent_domain, TP_DOMAIN *child_domain, DB_VALUE *source)
{
  OID parent_class = oid_of (1, 200, 1);
  DB_VALUE parent_value;
  DB_VALUE child_value;
  log_tdes *parent = make_tdes (1);
  log_tdes *child = make_tdes (2);

  REQUIRE (parent_domain != NULL);
  REQUIRE (child_domain != NULL);

  db_make_null (&parent_value);
  db_make_null (&child_value);

  REQUIRE (tp_value_cast (source, &parent_value, parent_domain, false) == DOMAIN_COMPATIBLE);
  REQUIRE (tp_value_cast (source, &child_value, child_domain, false) == DOMAIN_COMPATIBLE);

  REQUIRE (wset_add_write_key (parent, &parent_class, &WS_DEFAULT_VFID, &parent_value) == NO_ERROR);
  REQUIRE (wset_add_ref_key (child, &parent_class, &WS_DEFAULT_VFID, &child_value,
			     parent_domain) == NO_ERROR);

  REQUIRE (parent->wset_entries.size () == 1);
  REQUIRE (child->wset_entries.size () == 1);
  REQUIRE (parent->wset_entries[0].kind == LOG_WSET_KIND_WRITE);
  REQUIRE (child->wset_entries[0].kind == LOG_WSET_KIND_REF);
  REQUIRE (parent->wset_entries[0].hash == child->wset_entries[0].hash);

  pr_clear_value (&parent_value);
  pr_clear_value (&child_value);
  delete parent;
  delete child;
}

TEST_CASE ("parent WRITE and child REF produce the same collision hash", "[writeset]")
{
  ws_history_guard history;
  TP_DOMAIN *char_default = tp_domain_resolve_default (DB_TYPE_CHAR);
  TP_DOMAIN *char10;
  TP_DOMAIN *char20;
  TP_DOMAIN *numeric_10_2;
  TP_DOMAIN *numeric_15_4;
  DB_VALUE source;
  int collation_id;

  REQUIRE (char_default != NULL);
  collation_id = char_default->collation_id;
  char10 = tp_domain_resolve (DB_TYPE_CHAR, NULL, 10, 0, NULL, collation_id);
  char20 = tp_domain_resolve (DB_TYPE_CHAR, NULL, 20, 0, NULL, collation_id);
  numeric_10_2 = tp_domain_resolve (DB_TYPE_NUMERIC, NULL, 10, 2, NULL, 0);
  numeric_15_4 = tp_domain_resolve (DB_TYPE_NUMERIC, NULL, 15, 4, NULL, 0);

  db_make_int (&source, 42);
  require_write_ref_same_hash (tp_domain_resolve_default (DB_TYPE_INTEGER),
			       tp_domain_resolve_default (DB_TYPE_INTEGER), &source);
  pr_clear_value (&source);

  db_make_bigint (&source, (DB_BIGINT) 1234567890123LL);
  require_write_ref_same_hash (tp_domain_resolve_default (DB_TYPE_BIGINT),
			       tp_domain_resolve_default (DB_TYPE_BIGINT), &source);
  pr_clear_value (&source);

  db_make_date (&source, 12, 25, 2024);
  require_write_ref_same_hash (tp_domain_resolve_default (DB_TYPE_DATE),
			       tp_domain_resolve_default (DB_TYPE_DATE), &source);
  pr_clear_value (&source);

  db_make_string (&source, "abc");
  require_write_ref_same_hash (char10, char10, &source);
  require_write_ref_same_hash (char10, char20, &source);
  pr_clear_value (&source);

  db_make_string (&source, "123.45");
  require_write_ref_same_hash (numeric_10_2, numeric_15_4, &source);
  pr_clear_value (&source);
}

TEST_CASE ("composite parent WRITE and child REF produce the same collision hash", "[writeset]")
{
  ws_history_guard history;
  OID parent_class = oid_of (1, 201, 1);
  log_tdes *parent = make_tdes (1);
  log_tdes *child = make_tdes (2);
  TP_DOMAIN *first_domain;
  TP_DOMAIN *second_domain;
  TP_DOMAIN *child_first_domain;
  TP_DOMAIN *child_second_domain;
  TP_DOMAIN *parent_domain;
  TP_DOMAIN *child_domain;
  DB_VALUE parent_elements[2];
  DB_VALUE child_elements[2];
  DB_MIDXKEY parent_midxkey;
  DB_MIDXKEY child_midxkey;
  DB_VALUE parent_key;
  DB_VALUE child_key;
  LOG_LSA parent_commit = lsa_of (10, 0);
  LOG_LSA child_commit = lsa_of (20, 0);

  first_domain = tp_domain_copy (tp_domain_resolve_default (DB_TYPE_INTEGER), false);
  second_domain = tp_domain_copy (tp_domain_resolve_default (DB_TYPE_BIGINT), false);
  REQUIRE (first_domain != NULL);
  REQUIRE (second_domain != NULL);
  first_domain->next = second_domain;
  parent_domain = tp_domain_construct (DB_TYPE_MIDXKEY, NULL, 2, 0, first_domain);
  REQUIRE (parent_domain != NULL);
  parent_domain = tp_domain_cache (parent_domain);
  REQUIRE (parent_domain != NULL);

  child_first_domain = tp_domain_copy (tp_domain_resolve_default (DB_TYPE_SHORT), false);
  child_second_domain = tp_domain_copy (tp_domain_resolve_default (DB_TYPE_INTEGER), false);
  REQUIRE (child_first_domain != NULL);
  REQUIRE (child_second_domain != NULL);
  child_first_domain->next = child_second_domain;
  child_domain = tp_domain_construct (DB_TYPE_MIDXKEY, NULL, 2, 0, child_first_domain);
  REQUIRE (child_domain != NULL);
  child_domain = tp_domain_cache (child_domain);
  REQUIRE (child_domain != NULL);

  db_make_int (&parent_elements[0], 7);
  db_make_bigint (&parent_elements[1], 11);
  db_make_short (&child_elements[0], 7);
  db_make_int (&child_elements[1], 11);
  db_make_null (&parent_key);
  db_make_null (&child_key);

  parent_midxkey.buf = NULL;
  parent_midxkey.domain = parent_domain;
  parent_midxkey.ncolumns = 0;
  parent_midxkey.size = 0;
  parent_midxkey.min_max_val.position = -1;
  db_make_midxkey (&parent_key, &parent_midxkey);
  parent_key.need_clear = true;
  REQUIRE (pr_midxkey_add_elements (&parent_key, parent_elements, 2, parent_domain->setdomain) == NO_ERROR);

  child_midxkey.buf = NULL;
  child_midxkey.domain = child_domain;
  child_midxkey.ncolumns = 0;
  child_midxkey.size = 0;
  child_midxkey.min_max_val.position = -1;
  db_make_midxkey (&child_key, &child_midxkey);
  child_key.need_clear = true;
  REQUIRE (pr_midxkey_add_elements (&child_key, child_elements, 2, child_domain->setdomain) == NO_ERROR);

  REQUIRE (wset_add_write_key (parent, &parent_class, &WS_DEFAULT_VFID, &parent_key) == NO_ERROR);
  REQUIRE (wset_add_ref_key (child, &parent_class, &WS_DEFAULT_VFID, &child_key, parent_domain) == NO_ERROR);
  REQUIRE (parent->wset_entries.size () == 1);
  REQUIRE (child->wset_entries.size () == 1);
  REQUIRE (parent->wset_entries[0].hash == child->wset_entries[0].hash);

  /* The equal hashes must also drive both dependency directions through the global history. */
  commit_tx (parent, &parent_commit);
  LOG_LSA child_dependency_lsa = probe (child);
  REQUIRE (LSA_EQ (&child_dependency_lsa, &parent_commit));

  commit_tx (child, &child_commit);
  log_tdes *later_parent = make_tdes (3);
  REQUIRE (wset_add_write_key (later_parent, &parent_class, &WS_DEFAULT_VFID, &parent_key) == NO_ERROR);
  LOG_LSA later_parent_dependency_lsa = probe (later_parent);
  REQUIRE (LSA_EQ (&later_parent_dependency_lsa, &child_commit));

  pr_clear_value (&parent_key);
  pr_clear_value (&child_key);
  delete parent;
  delete child;
  delete later_parent;
}

/* Build a (string, int) composite key in a MIDXKEY domain whose string element has the given collation; text_size
 * bytes of text (so it may hold a NUL), or its whole length when text_size is negative. */
static void
make_string_int_key (DB_VALUE *key, TP_DOMAIN **domain_out, int collation_id, int string_precision,
		     const char *text, int number, int text_size = -1)
{
  TP_DOMAIN *string_domain;
  TP_DOMAIN *int_domain;
  TP_DOMAIN *domain;
  DB_VALUE elements[2];
  DB_MIDXKEY midxkey;

  string_domain = tp_domain_copy (tp_domain_resolve (DB_TYPE_VARCHAR, NULL, string_precision, 0, NULL,
				  collation_id), false);
  int_domain = tp_domain_copy (tp_domain_resolve_default (DB_TYPE_INTEGER), false);
  REQUIRE (string_domain != NULL);
  REQUIRE (int_domain != NULL);
  string_domain->next = int_domain;
  domain = tp_domain_construct (DB_TYPE_MIDXKEY, NULL, 2, 0, string_domain);
  REQUIRE (domain != NULL);
  domain = tp_domain_cache (domain);
  REQUIRE (domain != NULL);

  if (text_size < 0)
    {
      text_size = (int) strlen (text);
    }
  REQUIRE (db_make_varchar (&elements[0], string_precision, text, text_size, INTL_CODESET_UTF8,
			    collation_id) == NO_ERROR);
  db_make_int (&elements[1], number);

  midxkey.buf = NULL;
  midxkey.domain = domain;
  midxkey.ncolumns = 0;
  midxkey.size = 0;
  midxkey.min_max_val.position = -1;
  db_make_null (key);
  db_make_midxkey (key, &midxkey);
  key->need_clear = true;
  REQUIRE (pr_midxkey_add_elements (key, elements, 2, domain->setdomain) == NO_ERROR);

  *domain_out = domain;
}

TEST_CASE ("composite key string elements hash by their collation", "[writeset]")
{
  ws_history_guard history;
  OID parent_class = oid_of (1, 202, 1);
  TP_DOMAIN *parent_domain;
  TP_DOMAIN *child_domain;
  DB_VALUE parent_key;
  DB_VALUE child_key;

  SECTION ("case-insensitive collation: differently spelled parent WRITE and child REF share one hash")
  {
    log_tdes *parent = make_tdes (1);
    log_tdes *child = make_tdes (2);
    log_tdes *other_writer = make_tdes (3);

    make_string_int_key (&parent_key, &parent_domain, LANG_COLL_UTF8_EN_CI, 10, "ABC", 1);
    make_string_int_key (&child_key, &child_domain, LANG_COLL_UTF8_EN_CI, 20, "abc", 1);

    REQUIRE (wset_add_write_key (parent, &parent_class, &WS_DEFAULT_VFID, &parent_key) == NO_ERROR);
    REQUIRE (wset_add_ref_key (child, &parent_class, &WS_DEFAULT_VFID, &child_key, parent_domain) == NO_ERROR);
    REQUIRE (wset_add_write_key (other_writer, &parent_class, &WS_DEFAULT_VFID, &child_key) == NO_ERROR);
    REQUIRE (parent->wset_entries.size () == 1);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (other_writer->wset_entries.size () == 1);
    REQUIRE (parent->wset_entries[0].hash == child->wset_entries[0].hash);
    REQUIRE (parent->wset_entries[0].hash == other_writer->wset_entries[0].hash);

    pr_clear_value (&parent_key);
    pr_clear_value (&child_key);
    delete parent;
    delete child;
    delete other_writer;
  }

  SECTION ("binary collation: the same spellings stay distinct keys")
  {
    log_tdes *parent = make_tdes (1);
    log_tdes *child = make_tdes (2);

    make_string_int_key (&parent_key, &parent_domain, LANG_COLL_UTF8_BINARY, 10, "ABC", 1);
    make_string_int_key (&child_key, &child_domain, LANG_COLL_UTF8_BINARY, 20, "abc", 1);

    REQUIRE (wset_add_write_key (parent, &parent_class, &WS_DEFAULT_VFID, &parent_key) == NO_ERROR);
    REQUIRE (wset_add_ref_key (child, &parent_class, &WS_DEFAULT_VFID, &child_key, parent_domain) == NO_ERROR);
    REQUIRE (parent->wset_entries.size () == 1);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (parent->wset_entries[0].hash != child->wset_entries[0].hash);

    pr_clear_value (&parent_key);
    pr_clear_value (&child_key);
    delete parent;
    delete child;
  }

  SECTION ("the integer element still separates keys under a case-insensitive collation")
  {
    log_tdes *parent = make_tdes (1);
    log_tdes *child = make_tdes (2);

    make_string_int_key (&parent_key, &parent_domain, LANG_COLL_UTF8_EN_CI, 10, "ABC", 1);
    make_string_int_key (&child_key, &child_domain, LANG_COLL_UTF8_EN_CI, 20, "abc", 2);

    REQUIRE (wset_add_write_key (parent, &parent_class, &WS_DEFAULT_VFID, &parent_key) == NO_ERROR);
    REQUIRE (wset_add_ref_key (child, &parent_class, &WS_DEFAULT_VFID, &child_key, parent_domain) == NO_ERROR);
    REQUIRE (parent->wset_entries[0].hash != child->wset_entries[0].hash);

    pr_clear_value (&parent_key);
    pr_clear_value (&child_key);
    delete parent;
    delete child;
  }
}

/* Collect value as one WRITE key of a fresh transaction and return its hash. */
static UINT64
write_key_hash (const OID *class_oid, DB_VALUE *value)
{
  log_tdes *tdes = make_tdes (1);
  UINT64 hash;

  REQUIRE (wset_add_write_key (tdes, class_oid, &WS_DEFAULT_VFID, value) == NO_ERROR);
  REQUIRE (tdes->wset_entries.size () == 1);
  hash = tdes->wset_entries[0].hash;

  delete tdes;
  return hash;
}

/* Build a (first, int) composite key whose first element is value in the given domain. */
static void
make_value_int_key (DB_VALUE *key, TP_DOMAIN **domain_out, TP_DOMAIN *first_domain, DB_VALUE *value, int number)
{
  TP_DOMAIN *first;
  TP_DOMAIN *int_domain;
  TP_DOMAIN *domain;
  DB_VALUE elements[2];
  DB_MIDXKEY midxkey;

  first = tp_domain_copy (first_domain, false);
  int_domain = tp_domain_copy (tp_domain_resolve_default (DB_TYPE_INTEGER), false);
  REQUIRE (first != NULL);
  REQUIRE (int_domain != NULL);
  first->next = int_domain;
  domain = tp_domain_construct (DB_TYPE_MIDXKEY, NULL, 2, 0, first);
  REQUIRE (domain != NULL);
  domain = tp_domain_cache (domain);
  REQUIRE (domain != NULL);

  elements[0] = *value;
  db_make_int (&elements[1], number);

  midxkey.buf = NULL;
  midxkey.domain = domain;
  midxkey.ncolumns = 0;
  midxkey.size = 0;
  midxkey.min_max_val.position = -1;
  db_make_null (key);
  db_make_midxkey (key, &midxkey);
  key->need_clear = true;
  REQUIRE (pr_midxkey_add_elements (key, elements, 2, domain->setdomain) == NO_ERROR);

  *domain_out = domain;
}

TEST_CASE ("a zoned timestamp key hashes by its UTC time, not its zone", "[writeset]")
{
  /* The index compares TIMESTAMPTZ and DATETIMETZ keys by their UTC time alone, so one instant written in two
   * zones is one key and must have one hash; another instant must not. The zone ids only need to differ. */
  ws_history_guard history;
  OID class_oid = oid_of (1, 203, 1);
  const TZ_ID zone_a = 1;
  const TZ_ID zone_b = 2;

  SECTION ("TIMESTAMPTZ: WRITE in two zones and a REF share one hash")
  {
    TP_DOMAIN *domain = tp_domain_resolve_default (DB_TYPE_TIMESTAMPTZ);
    DB_TIMESTAMPTZ in_a = { 1793232000, zone_a };
    DB_TIMESTAMPTZ in_b = { 1793232000, zone_b };
    DB_TIMESTAMPTZ later = { 1793232001, zone_a };
    DB_VALUE value_a;
    DB_VALUE value_b;
    DB_VALUE value_later;
    log_tdes *child = make_tdes (2);

    REQUIRE (domain != NULL);
    db_make_timestamptz (&value_a, &in_a);
    db_make_timestamptz (&value_b, &in_b);
    db_make_timestamptz (&value_later, &later);

    REQUIRE (write_key_hash (&class_oid, &value_a) == write_key_hash (&class_oid, &value_b));
    REQUIRE (write_key_hash (&class_oid, &value_a) != write_key_hash (&class_oid, &value_later));

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &value_b, domain) == NO_ERROR);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (child->wset_entries[0].hash == write_key_hash (&class_oid, &value_a));

    delete child;
  }

  SECTION ("DATETIMETZ: WRITE in two zones and a REF share one hash")
  {
    TP_DOMAIN *domain = tp_domain_resolve_default (DB_TYPE_DATETIMETZ);
    DB_DATETIMETZ in_a;
    DB_DATETIMETZ in_b;
    DB_DATETIMETZ later;
    DB_VALUE value_a;
    DB_VALUE value_b;
    DB_VALUE value_later;
    log_tdes *child = make_tdes (2);

    REQUIRE (domain != NULL);
    in_a.datetime.date = 2461343;
    in_a.datetime.time = 32400000;
    in_a.tz_id = zone_a;
    in_b = in_a;
    in_b.tz_id = zone_b;
    later = in_a;
    later.datetime.time += 1;
    db_make_datetimetz (&value_a, &in_a);
    db_make_datetimetz (&value_b, &in_b);
    db_make_datetimetz (&value_later, &later);

    REQUIRE (write_key_hash (&class_oid, &value_a) == write_key_hash (&class_oid, &value_b));
    REQUIRE (write_key_hash (&class_oid, &value_a) != write_key_hash (&class_oid, &value_later));

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &value_b, domain) == NO_ERROR);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (child->wset_entries[0].hash == write_key_hash (&class_oid, &value_a));

    delete child;
  }

  SECTION ("composite key: a TIMESTAMPTZ element in two zones gives one hash")
  {
    TP_DOMAIN *element_domain = tp_domain_resolve_default (DB_TYPE_TIMESTAMPTZ);
    TP_DOMAIN *key_domain;
    DB_TIMESTAMPTZ in_a = { 1793232000, zone_a };
    DB_TIMESTAMPTZ in_b = { 1793232000, zone_b };
    DB_TIMESTAMPTZ later = { 1793232001, zone_a };
    DB_VALUE value;
    DB_VALUE key_a;
    DB_VALUE key_b;
    DB_VALUE key_later;
    log_tdes *child = make_tdes (2);

    REQUIRE (element_domain != NULL);
    db_make_timestamptz (&value, &in_a);
    make_value_int_key (&key_a, &key_domain, element_domain, &value, 1);
    db_make_timestamptz (&value, &in_b);
    make_value_int_key (&key_b, &key_domain, element_domain, &value, 1);
    db_make_timestamptz (&value, &later);
    make_value_int_key (&key_later, &key_domain, element_domain, &value, 1);

    REQUIRE (write_key_hash (&class_oid, &key_a) == write_key_hash (&class_oid, &key_b));
    REQUIRE (write_key_hash (&class_oid, &key_a) != write_key_hash (&class_oid, &key_later));

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &key_b, key_domain) == NO_ERROR);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (child->wset_entries[0].hash == write_key_hash (&class_oid, &key_a));

    pr_clear_value (&key_a);
    pr_clear_value (&key_b);
    pr_clear_value (&key_later);
    delete child;
  }
}

TEST_CASE ("a FLOAT or DOUBLE -0.0 key hashes as +0.0", "[writeset]")
{
  /* The index compares FLOAT and DOUBLE keys as numbers, so -0.0 and +0.0 are one key and must have one hash,
   * though -0.0 packs a sign bit; another number must not. */
  ws_history_guard history;
  OID class_oid = oid_of (1, 204, 1);

  SECTION ("DOUBLE: WRITE of -0.0 and +0.0 and a REF share one hash")
  {
    TP_DOMAIN *domain = tp_domain_resolve_default (DB_TYPE_DOUBLE);
    DB_VALUE plus_zero;
    DB_VALUE minus_zero;
    DB_VALUE one;
    log_tdes *child = make_tdes (2);

    REQUIRE (domain != NULL);
    db_make_double (&plus_zero, 0.0);
    db_make_double (&minus_zero, -0.0);
    db_make_double (&one, 1.0);
    REQUIRE (std::signbit (db_get_double (&minus_zero)));

    REQUIRE (write_key_hash (&class_oid, &plus_zero) == write_key_hash (&class_oid, &minus_zero));
    REQUIRE (write_key_hash (&class_oid, &plus_zero) != write_key_hash (&class_oid, &one));

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &minus_zero, domain) == NO_ERROR);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (child->wset_entries[0].hash == write_key_hash (&class_oid, &plus_zero));

    delete child;
  }

  SECTION ("FLOAT: WRITE of -0.0 and +0.0 and a REF share one hash")
  {
    TP_DOMAIN *domain = tp_domain_resolve_default (DB_TYPE_FLOAT);
    DB_VALUE plus_zero;
    DB_VALUE minus_zero;
    DB_VALUE one;
    log_tdes *child = make_tdes (2);

    REQUIRE (domain != NULL);
    db_make_float (&plus_zero, 0.0f);
    db_make_float (&minus_zero, -0.0f);
    db_make_float (&one, 1.0f);
    REQUIRE (std::signbit (db_get_float (&minus_zero)));

    REQUIRE (write_key_hash (&class_oid, &plus_zero) == write_key_hash (&class_oid, &minus_zero));
    REQUIRE (write_key_hash (&class_oid, &plus_zero) != write_key_hash (&class_oid, &one));

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &minus_zero, domain) == NO_ERROR);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (child->wset_entries[0].hash == write_key_hash (&class_oid, &plus_zero));

    delete child;
  }

  SECTION ("composite key: a DOUBLE -0.0 element and +0.0 give one hash")
  {
    TP_DOMAIN *element_domain = tp_domain_resolve_default (DB_TYPE_DOUBLE);
    TP_DOMAIN *key_domain;
    DB_VALUE value;
    DB_VALUE key_plus;
    DB_VALUE key_minus;
    DB_VALUE key_one;
    log_tdes *child = make_tdes (2);

    REQUIRE (element_domain != NULL);
    db_make_double (&value, 0.0);
    make_value_int_key (&key_plus, &key_domain, element_domain, &value, 1);
    db_make_double (&value, -0.0);
    make_value_int_key (&key_minus, &key_domain, element_domain, &value, 1);
    db_make_double (&value, 1.0);
    make_value_int_key (&key_one, &key_domain, element_domain, &value, 1);

    REQUIRE (write_key_hash (&class_oid, &key_plus) == write_key_hash (&class_oid, &key_minus));
    REQUIRE (write_key_hash (&class_oid, &key_plus) != write_key_hash (&class_oid, &key_one));

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &key_minus, key_domain) == NO_ERROR);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (child->wset_entries[0].hash == write_key_hash (&class_oid, &key_plus));

    pr_clear_value (&key_plus);
    pr_clear_value (&key_minus);
    pr_clear_value (&key_one);
    delete child;
  }
}

TEST_CASE ("a NUMERIC key hashes the number it stands for", "[writeset]")
{
  /* The index compares NUMERIC keys as numbers, so 1.00 as NUMERIC(10,2) and 1.000 as NUMERIC(12,3) are one key
   * and must have one hash, though each packs its own precision and scale; another number must not match. */
  ws_history_guard history;
  OID class_oid = oid_of (1, 206, 1);

  auto numeric_of = [] (DB_VALUE *v, const char *text)
  {
    REQUIRE (numeric_coerce_string_to_num (text, (int) strlen (text), INTL_CODESET_UTF8, v) == NO_ERROR);
  };

  /* digits x 10^-scale kept with that scale, as a column without a declared precision keeps it */
  auto scaled_numeric_of = [&numeric_of] (DB_VALUE *v, const char *digits, int scale)
  {
    DB_VALUE coefficient;
    bool is_negative = (digits[0] == '-');
    int precision = (int) strlen (digits) - (is_negative ? 1 : 0);
    bool is_float_numeric = false;

    numeric_of (&coefficient, digits);
    REQUIRE (db_make_numeric (v, db_get_numeric (&coefficient), precision, scale, DB_NUMERIC_BUF_SIZE, is_negative,
			      precision, true) == NO_ERROR);
    REQUIRE (db_get_numeric_scale (v, &is_float_numeric) == scale);
  };

  SECTION ("WRITE of one number in two scales and a REF share one hash")
  {
    TP_DOMAIN *domain = tp_domain_resolve_default (DB_TYPE_NUMERIC);
    DB_VALUE two_places;
    DB_VALUE three_places;
    DB_VALUE other;
    log_tdes *child = make_tdes (2);

    REQUIRE (domain != NULL);
    numeric_of (&two_places, "1.00");
    numeric_of (&three_places, "1.000");
    numeric_of (&other, "1.001");
    {
      bool is_float_numeric = false;

      REQUIRE (db_get_numeric_scale (&two_places, &is_float_numeric)
	       != db_get_numeric_scale (&three_places, &is_float_numeric));
    }

    REQUIRE (write_key_hash (&class_oid, &two_places) == write_key_hash (&class_oid, &three_places));
    REQUIRE (write_key_hash (&class_oid, &two_places) != write_key_hash (&class_oid, &other));

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &three_places, domain) == NO_ERROR);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (child->wset_entries[0].hash == write_key_hash (&class_oid, &two_places));

    delete child;
  }

  SECTION ("the fraction, the sign of zero and leading zeros do not split a key")
  {
    DB_VALUE a;
    DB_VALUE b;

    numeric_of (&a, "1.5");
    numeric_of (&b, "1.50000");
    REQUIRE (write_key_hash (&class_oid, &a) == write_key_hash (&class_oid, &b));

    numeric_of (&a, "0");
    numeric_of (&b, "-0.00");
    REQUIRE (write_key_hash (&class_oid, &a) == write_key_hash (&class_oid, &b));

    numeric_of (&a, "-12.5");
    numeric_of (&b, "-012.50");
    REQUIRE (write_key_hash (&class_oid, &a) == write_key_hash (&class_oid, &b));

    numeric_of (&a, "12.5");
    REQUIRE (write_key_hash (&class_oid, &a) != write_key_hash (&class_oid, &b));
  }

  SECTION ("a negative scale does not split a key, nor merge it with its coefficient")
  {
    DB_VALUE plain;
    DB_VALUE scaled;
    DB_VALUE coefficient;

    scaled_numeric_of (&plain, "1200", 0);
    scaled_numeric_of (&scaled, "12", -2);
    scaled_numeric_of (&coefficient, "12", 0);
    REQUIRE (write_key_hash (&class_oid, &plain) == write_key_hash (&class_oid, &scaled));
    REQUIRE (write_key_hash (&class_oid, &coefficient) != write_key_hash (&class_oid, &scaled));

    scaled_numeric_of (&plain, "-1200", 0);
    REQUIRE (write_key_hash (&class_oid, &plain) != write_key_hash (&class_oid, &scaled));
    scaled_numeric_of (&scaled, "-12", -2);
    REQUIRE (write_key_hash (&class_oid, &plain) == write_key_hash (&class_oid, &scaled));

    /* past the digits a coefficient can hold, both forms have a negative scale */
    scaled_numeric_of (&plain, "10", -49);
    scaled_numeric_of (&scaled, "1", -50);
    REQUIRE (write_key_hash (&class_oid, &plain) == write_key_hash (&class_oid, &scaled));
  }

  SECTION ("composite key: a NUMERIC element of a negative scale gives the hash of the plain number")
  {
    TP_DOMAIN *element_domain = tp_domain_resolve_default (DB_TYPE_NUMERIC);
    TP_DOMAIN *key_domain;
    DB_VALUE value;
    DB_VALUE key_plain;
    DB_VALUE key_scaled;
    DB_VALUE key_coefficient;

    REQUIRE (element_domain != NULL);
    scaled_numeric_of (&value, "1200", 0);
    make_value_int_key (&key_plain, &key_domain, element_domain, &value, 1);
    scaled_numeric_of (&value, "12", -2);
    make_value_int_key (&key_scaled, &key_domain, element_domain, &value, 1);
    scaled_numeric_of (&value, "12", 0);
    make_value_int_key (&key_coefficient, &key_domain, element_domain, &value, 1);

    REQUIRE (write_key_hash (&class_oid, &key_plain) == write_key_hash (&class_oid, &key_scaled));
    REQUIRE (write_key_hash (&class_oid, &key_plain) != write_key_hash (&class_oid, &key_coefficient));

    pr_clear_value (&key_plain);
    pr_clear_value (&key_scaled);
    pr_clear_value (&key_coefficient);
  }

  SECTION ("composite key: NUMERIC elements in two scales give one hash")
  {
    TP_DOMAIN *element_domain = tp_domain_resolve_default (DB_TYPE_NUMERIC);
    TP_DOMAIN *key_domain;
    DB_VALUE value;
    DB_VALUE key_two;
    DB_VALUE key_three;
    DB_VALUE key_other;

    REQUIRE (element_domain != NULL);
    numeric_of (&value, "1.00");
    make_value_int_key (&key_two, &key_domain, element_domain, &value, 1);
    numeric_of (&value, "1.000");
    make_value_int_key (&key_three, &key_domain, element_domain, &value, 1);
    numeric_of (&value, "1.001");
    make_value_int_key (&key_other, &key_domain, element_domain, &value, 1);

    REQUIRE (write_key_hash (&class_oid, &key_two) == write_key_hash (&class_oid, &key_three));
    REQUIRE (write_key_hash (&class_oid, &key_two) != write_key_hash (&class_oid, &key_other));

    pr_clear_value (&key_two);
    pr_clear_value (&key_three);
    pr_clear_value (&key_other);
  }

  SECTION ("hashing a number of 252 fraction digits leaves no private memory behind")
  {
    /* "-0." and 252 fraction digits are 255 bytes, which a string packing would compress into private memory. The
     * server asserts on private memory still held at the end of a request (debug build only), as is done here. */
    TP_DOMAIN *element_domain = tp_domain_resolve_default (DB_TYPE_NUMERIC);
    TP_DOMAIN *key_domain;
    const std::string text = "-0." + std::string (212, '0') + std::string (40, '9');
    DB_VALUE value;
    DB_VALUE key;

    auto leaks = [&class_oid] (DB_VALUE *v)
    {
      cubthread::entry &thread_ref = cubthread::get_entry ();

      cubbase::restrack_set_suppress_assert (true);
      (void) cubbase::restrack_pop_error ();
      thread_ref.push_resource_tracks ();
      (void) write_key_hash (&class_oid, v);
      thread_ref.pop_resource_tracks ();
      cubbase::restrack_set_suppress_assert (false);

      return cubbase::restrack_pop_error ();
    };

    REQUIRE (element_domain != NULL);
    REQUIRE (text.size () == 255);
    numeric_of (&value, text.c_str ());
    CHECK_FALSE (leaks (&value));

    make_value_int_key (&key, &key_domain, element_domain, &value, 1);
    CHECK_FALSE (leaks (&key));

    pr_clear_value (&key);
  }
}

TEST_CASE ("a MONETARY key hashes its amount without the currency", "[writeset]")
{
  /* The index compares MONETARY keys by amount only, so $100 and KRW 100 are one key and must have one hash,
   * though each packs its own currency; a -0.0 amount is the same key as 0.0; another amount must not match. */
  ws_history_guard history;
  OID class_oid = oid_of (1, 205, 1);

  SECTION ("WRITE of one amount in two currencies and a REF share one hash")
  {
    TP_DOMAIN *domain = tp_domain_resolve_default (DB_TYPE_MONETARY);
    DB_VALUE dollar;
    DB_VALUE won;
    DB_VALUE other;
    log_tdes *child = make_tdes (2);

    REQUIRE (domain != NULL);
    db_make_monetary (&dollar, DB_CURRENCY_DOLLAR, 100.0);
    db_make_monetary (&won, DB_CURRENCY_WON, 100.0);
    db_make_monetary (&other, DB_CURRENCY_DOLLAR, 101.0);

    REQUIRE (write_key_hash (&class_oid, &dollar) == write_key_hash (&class_oid, &won));
    REQUIRE (write_key_hash (&class_oid, &dollar) != write_key_hash (&class_oid, &other));

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &won, domain) == NO_ERROR);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (child->wset_entries[0].hash == write_key_hash (&class_oid, &dollar));

    delete child;
  }

  SECTION ("a -0.0 amount and 0.0 give one hash")
  {
    DB_VALUE plus_zero;
    DB_VALUE minus_zero;

    db_make_monetary (&plus_zero, DB_CURRENCY_DOLLAR, 0.0);
    db_make_monetary (&minus_zero, DB_CURRENCY_YEN, -0.0);
    REQUIRE (std::signbit (db_get_monetary (&minus_zero)->amount));

    REQUIRE (write_key_hash (&class_oid, &plus_zero) == write_key_hash (&class_oid, &minus_zero));
  }

  SECTION ("composite key: MONETARY elements in two currencies give one hash")
  {
    TP_DOMAIN *element_domain = tp_domain_resolve_default (DB_TYPE_MONETARY);
    TP_DOMAIN *key_domain;
    DB_VALUE value;
    DB_VALUE key_dollar;
    DB_VALUE key_won;
    DB_VALUE key_other;
    log_tdes *child = make_tdes (2);

    REQUIRE (element_domain != NULL);
    db_make_monetary (&value, DB_CURRENCY_DOLLAR, 100.0);
    make_value_int_key (&key_dollar, &key_domain, element_domain, &value, 1);
    db_make_monetary (&value, DB_CURRENCY_WON, 100.0);
    make_value_int_key (&key_won, &key_domain, element_domain, &value, 1);
    db_make_monetary (&value, DB_CURRENCY_DOLLAR, 101.0);
    make_value_int_key (&key_other, &key_domain, element_domain, &value, 1);

    REQUIRE (write_key_hash (&class_oid, &key_dollar) == write_key_hash (&class_oid, &key_won));
    REQUIRE (write_key_hash (&class_oid, &key_dollar) != write_key_hash (&class_oid, &key_other));

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &key_won, key_domain) == NO_ERROR);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (child->wset_entries[0].hash == write_key_hash (&class_oid, &key_dollar));

    pr_clear_value (&key_dollar);
    pr_clear_value (&key_won);
    pr_clear_value (&key_other);
    delete child;
  }
}

TEST_CASE ("a VARBIT key hashes its bytes without the bit length", "[writeset]")
{
  /* The index compares VARBIT keys by their bytes and byte count only, so B'1' and B'10' (both the byte 0x80) are
   * one key and must have one hash, though each packs its own bit length; another byte or byte count must not
   * match. */
  ws_history_guard history;
  OID class_oid = oid_of (1, 206, 1);
  static const char byte_80[] = { (char) 0x80 };
  static const char byte_c0[] = { (char) 0xC0 };
  static const char bytes_80_00[] = { (char) 0x80, 0x00 };

  SECTION ("WRITE of one byte in two bit lengths and a REF share one hash")
  {
    TP_DOMAIN *domain = tp_domain_resolve_default (DB_TYPE_VARBIT);
    DB_VALUE one_bit;
    DB_VALUE two_bits;
    DB_VALUE other_byte;
    DB_VALUE two_bytes;
    log_tdes *child = make_tdes (2);

    REQUIRE (domain != NULL);
    db_make_varbit (&one_bit, DB_MAX_VARBIT_PRECISION, byte_80, 1);
    db_make_varbit (&two_bits, DB_MAX_VARBIT_PRECISION, byte_80, 2);
    db_make_varbit (&other_byte, DB_MAX_VARBIT_PRECISION, byte_c0, 2);
    db_make_varbit (&two_bytes, DB_MAX_VARBIT_PRECISION, bytes_80_00, 9);

    REQUIRE (write_key_hash (&class_oid, &one_bit) == write_key_hash (&class_oid, &two_bits));
    REQUIRE (write_key_hash (&class_oid, &one_bit) != write_key_hash (&class_oid, &other_byte));
    REQUIRE (write_key_hash (&class_oid, &one_bit) != write_key_hash (&class_oid, &two_bytes));

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &two_bits, domain) == NO_ERROR);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (child->wset_entries[0].hash == write_key_hash (&class_oid, &one_bit));

    delete child;
  }

  SECTION ("composite key: VARBIT elements in two bit lengths give one hash")
  {
    TP_DOMAIN *element_domain = tp_domain_resolve_default (DB_TYPE_VARBIT);
    TP_DOMAIN *key_domain;
    DB_VALUE value;
    DB_VALUE key_one_bit;
    DB_VALUE key_two_bits;
    DB_VALUE key_other;
    log_tdes *child = make_tdes (2);

    REQUIRE (element_domain != NULL);
    db_make_varbit (&value, DB_MAX_VARBIT_PRECISION, byte_80, 1);
    make_value_int_key (&key_one_bit, &key_domain, element_domain, &value, 1);
    db_make_varbit (&value, DB_MAX_VARBIT_PRECISION, byte_80, 2);
    make_value_int_key (&key_two_bits, &key_domain, element_domain, &value, 1);
    db_make_varbit (&value, DB_MAX_VARBIT_PRECISION, byte_c0, 2);
    make_value_int_key (&key_other, &key_domain, element_domain, &value, 1);

    REQUIRE (write_key_hash (&class_oid, &key_one_bit) == write_key_hash (&class_oid, &key_two_bits));
    REQUIRE (write_key_hash (&class_oid, &key_one_bit) != write_key_hash (&class_oid, &key_other));

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &key_two_bits, key_domain) == NO_ERROR);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (child->wset_entries[0].hash == write_key_hash (&class_oid, &key_one_bit));

    pr_clear_value (&key_one_bit);
    pr_clear_value (&key_two_bits);
    pr_clear_value (&key_other);
    delete child;
  }
}

TEST_CASE ("a NaN key sends its transaction to commit order", "[writeset]")
{
  /* The index finds a NaN key equal to every key of its index, which no hash can stand for, so a NaN in a WRITE,
   * a composite element or a REF falls back to commit order instead of being hashed; other values still hash. */
  ws_history_guard history;
  OID class_oid = oid_of (1, 206, 1);

  SECTION ("WRITE of a DOUBLE or FLOAT NaN")
  {
    DB_VALUE nan_double;
    DB_VALUE nan_float;
    DB_VALUE one;
    log_tdes *tdes_double = make_tdes (1);
    log_tdes *tdes_float = make_tdes (2);
    log_tdes *tdes_one = make_tdes (3);

    db_make_double (&nan_double, std::nan (""));
    db_make_float (&nan_float, std::nanf (""));
    db_make_double (&one, 1.0);

    REQUIRE (wset_add_write_key (tdes_double, &class_oid, &WS_DEFAULT_VFID, &nan_double) == NO_ERROR);
    REQUIRE (tdes_double->wset_fallback);
    REQUIRE (tdes_double->wset_entries.empty ());

    REQUIRE (wset_add_write_key (tdes_float, &class_oid, &WS_DEFAULT_VFID, &nan_float) == NO_ERROR);
    REQUIRE (tdes_float->wset_fallback);

    REQUIRE (wset_add_write_key (tdes_one, &class_oid, &WS_DEFAULT_VFID, &one) == NO_ERROR);
    REQUIRE_FALSE (tdes_one->wset_fallback);
    REQUIRE (tdes_one->wset_entries.size () == 1);

    delete tdes_double;
    delete tdes_float;
    delete tdes_one;
  }

  SECTION ("composite key with a NaN element, and a REF to it")
  {
    TP_DOMAIN *element_domain = tp_domain_resolve_default (DB_TYPE_DOUBLE);
    TP_DOMAIN *key_domain;
    DB_VALUE value;
    DB_VALUE key_nan;
    log_tdes *writer = make_tdes (1);
    log_tdes *child = make_tdes (2);

    REQUIRE (element_domain != NULL);
    db_make_double (&value, std::nan (""));
    make_value_int_key (&key_nan, &key_domain, element_domain, &value, 1);

    REQUIRE (wset_add_write_key (writer, &class_oid, &WS_DEFAULT_VFID, &key_nan) == NO_ERROR);
    REQUIRE (writer->wset_fallback);

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &key_nan, key_domain) == NO_ERROR);
    REQUIRE (child->wset_fallback);

    pr_clear_value (&key_nan);
    delete writer;
    delete child;
  }

  SECTION ("REF of a single DOUBLE NaN")
  {
    TP_DOMAIN *domain = tp_domain_resolve_default (DB_TYPE_DOUBLE);
    DB_VALUE nan_double;
    log_tdes *child = make_tdes (2);

    REQUIRE (domain != NULL);
    db_make_double (&nan_double, std::nan (""));

    REQUIRE (wset_add_ref_key (child, &class_oid, &WS_DEFAULT_VFID, &nan_double, domain) == NO_ERROR);
    REQUIRE (child->wset_fallback);
    REQUIRE (child->wset_entries.empty ());

    delete child;
  }
}

TEST_CASE ("a child FK value that overflows the parent domain produces no REF and no error", "[writeset]")
{
  /* A value that does not fit the parent key domain cannot equal any parent key. Key collection must not fail
   * the DML with a cast error; it skips the REF so the foreign-key check reports the invalid reference. */
  ws_history_guard history;
  OID parent_class = oid_of (1, 207, 1);

  SECTION ("single VARCHAR longer than the parent precision")
  {
    TP_DOMAIN *parent_domain = tp_domain_resolve (DB_TYPE_VARCHAR, NULL, 10, 0, NULL, LANG_COLL_UTF8_BINARY);
    DB_VALUE child_value;
    log_tdes *child = make_tdes (2);

    REQUIRE (parent_domain != NULL);
    REQUIRE (db_make_varchar (&child_value, 20, "123456789012345", 15, INTL_CODESET_UTF8,
			      LANG_COLL_UTF8_BINARY) == NO_ERROR);

    REQUIRE (wset_add_ref_key (child, &parent_class, &WS_DEFAULT_VFID, &child_value, parent_domain) == NO_ERROR);
    REQUIRE (child->wset_entries.empty ());
    REQUIRE_FALSE (child->wset_fallback);

    pr_clear_value (&child_value);
    delete child;
  }

  SECTION ("single BIGINT beyond the INTEGER range")
  {
    DB_VALUE child_value;
    log_tdes *child = make_tdes (2);

    db_make_bigint (&child_value, (DB_BIGINT) 1 << 40);

    REQUIRE (wset_add_ref_key (child, &parent_class, &WS_DEFAULT_VFID, &child_value,
			       tp_domain_resolve_default (DB_TYPE_INTEGER)) == NO_ERROR);
    REQUIRE (child->wset_entries.empty ());
    REQUIRE_FALSE (child->wset_fallback);

    delete child;
  }

  SECTION ("composite key with one element longer than the parent precision")
  {
    TP_DOMAIN *parent_domain;
    TP_DOMAIN *child_domain;
    DB_VALUE parent_key;
    DB_VALUE child_key;
    log_tdes *child = make_tdes (2);

    make_string_int_key (&parent_key, &parent_domain, LANG_COLL_UTF8_BINARY, 10, "abc", 1);
    make_string_int_key (&child_key, &child_domain, LANG_COLL_UTF8_BINARY, 20, "123456789012345", 1);

    REQUIRE (wset_add_ref_key (child, &parent_class, &WS_DEFAULT_VFID, &child_key, parent_domain) == NO_ERROR);
    REQUIRE (child->wset_entries.empty ());
    REQUIRE_FALSE (child->wset_fallback);

    pr_clear_value (&parent_key);
    pr_clear_value (&child_key);
    delete child;
  }

  SECTION ("a value that fits once its trailing spaces are dropped still produces the REF")
  {
    TP_DOMAIN *parent_domain = tp_domain_resolve (DB_TYPE_VARCHAR, NULL, 10, 0, NULL, LANG_COLL_UTF8_BINARY);
    DB_VALUE parent_value;
    DB_VALUE child_value;
    log_tdes *parent = make_tdes (1);
    log_tdes *child = make_tdes (2);

    REQUIRE (parent_domain != NULL);
    REQUIRE (db_make_varchar (&parent_value, 10, "1234567890", 10, INTL_CODESET_UTF8,
			      LANG_COLL_UTF8_BINARY) == NO_ERROR);
    REQUIRE (db_make_varchar (&child_value, 20, "1234567890     ", 15, INTL_CODESET_UTF8,
			      LANG_COLL_UTF8_BINARY) == NO_ERROR);

    REQUIRE (wset_add_write_key (parent, &parent_class, &WS_DEFAULT_VFID, &parent_value) == NO_ERROR);
    REQUIRE (wset_add_ref_key (child, &parent_class, &WS_DEFAULT_VFID, &child_value, parent_domain) == NO_ERROR);
    REQUIRE (parent->wset_entries.size () == 1);
    REQUIRE (child->wset_entries.size () == 1);
    REQUIRE (child->wset_entries[0].kind == LOG_WSET_KIND_REF);
    /* the REF meets the parent's WRITE over the same key */
    REQUIRE (child->wset_entries[0].hash == parent->wset_entries[0].hash);

    pr_clear_value (&parent_value);
    pr_clear_value (&child_value);
    delete parent;
    delete child;
  }
}

/* Set ignore_trailing_space for one test and restore the previous value when the test ends. */
struct ws_trailing_space_guard
{
  bool saved;

  explicit ws_trailing_space_guard (bool value)
  {
    saved = prm_get_bool_value (PRM_ID_IGNORE_TRAILING_SPACE);
    prm_set_bool_value (PRM_ID_IGNORE_TRAILING_SPACE, value);
  }

  ~ws_trailing_space_guard ()
  {
    prm_set_bool_value (PRM_ID_IGNORE_TRAILING_SPACE, saved);
  }
};

/* Hash of a single-column string WRITE key of the given type, size bytes of text (so it may hold a NUL). */
static UINT64
string_key_hash (const OID *class_oid, DB_TYPE type, const char *text, int size = -1)
{
  DB_VALUE value;
  UINT64 hash;

  if (size < 0)
    {
      size = (int) strlen (text);
    }

  if (type == DB_TYPE_CHAR)
    {
      REQUIRE (db_make_char (&value, 10, text, size, INTL_CODESET_UTF8, LANG_COLL_UTF8_BINARY) == NO_ERROR);
    }
  else
    {
      REQUIRE (db_make_varchar (&value, 10, text, size, INTL_CODESET_UTF8, LANG_COLL_UTF8_BINARY) == NO_ERROR);
    }
  hash = write_key_hash (class_oid, &value);
  pr_clear_value (&value);

  return hash;
}

/* Hash of a (VARCHAR, int) composite WRITE key, text_size bytes of text as in make_string_int_key. */
static UINT64
string_int_key_hash (const OID *class_oid, const char *text, int text_size = -1)
{
  TP_DOMAIN *domain;
  DB_VALUE key;
  UINT64 hash;

  make_string_int_key (&key, &domain, LANG_COLL_UTF8_BINARY, 10, text, 1, text_size);
  hash = write_key_hash (class_oid, &key);
  pr_clear_value (&key);

  return hash;
}

TEST_CASE ("trailing spaces split a string key only where the index compares them", "[writeset]")
{
  /* The index ignores trailing spaces when it compares CHAR values, and VARCHAR values too when
   * ignore_trailing_space is set; leading spaces always count. */
  ws_history_guard history;
  OID class_oid = oid_of (1, 205, 1);

  SECTION ("VARCHAR with ignore_trailing_space off: 'a' and 'a ' are two keys that may share a hash")
  {
    ws_trailing_space_guard trailing_space (false);

    /* the collation hash (mht2str) leaves out trailing spaces whatever ignore_trailing_space says, so that values
     * the compare finds equal always hash alike; two keys that differ only there collide, which applies them in
     * order and is safe */
    REQUIRE (string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a") == string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a "));
    REQUIRE (string_int_key_hash (&class_oid, "a") == string_int_key_hash (&class_oid, "a "));
  }

  SECTION ("VARCHAR with ignore_trailing_space on: 'a' and 'a  ' are one key, ' a' is another")
  {
    ws_trailing_space_guard trailing_space (true);

    REQUIRE (string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a")
	     == string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a  "));
    REQUIRE (string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a") != string_key_hash (&class_oid, DB_TYPE_VARCHAR, " a"));
    REQUIRE (string_int_key_hash (&class_oid, "a") == string_int_key_hash (&class_oid, "a  "));
    REQUIRE (string_int_key_hash (&class_oid, "a") != string_int_key_hash (&class_oid, " a"));
  }

  SECTION ("CHAR with ignore_trailing_space off: 'a' and 'a ' are one key, ' a' is another")
  {
    ws_trailing_space_guard trailing_space (false);

    REQUIRE (string_key_hash (&class_oid, DB_TYPE_CHAR, "a") == string_key_hash (&class_oid, DB_TYPE_CHAR, "a "));
    REQUIRE (string_key_hash (&class_oid, DB_TYPE_CHAR, "a") != string_key_hash (&class_oid, DB_TYPE_CHAR, " a"));
    /* a CHAR read back from storage is padded to its precision, a cast literal is not */
    REQUIRE (string_key_hash (&class_oid, DB_TYPE_CHAR, "a")
	     == string_key_hash (&class_oid, DB_TYPE_CHAR, "a         "));
  }

  SECTION ("a NUL is hashed as a space at any position, as the compares treat it")
  {
    ws_trailing_space_guard trailing_space (false);

    /* VARCHAR: 'a ' and 'a' NUL are one key; 'a' and 'a' NUL are two keys that share a hash, as the collation hash
     * leaves out trailing NULs and spaces */
    REQUIRE (string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a ")
	     == string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a", 2));
    REQUIRE (string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a")
	     == string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a", 2));
    REQUIRE (string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a  ")
	     == string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a\0 ", 3));
    REQUIRE (string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a b")
	     == string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a\0b", 3));
    REQUIRE (string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a b")
	     != string_key_hash (&class_oid, DB_TYPE_VARCHAR, "a\0c", 3));
    REQUIRE (string_int_key_hash (&class_oid, "a b") == string_int_key_hash (&class_oid, "a\0b", 3));

    /* CHAR ignores both at the end */
    REQUIRE (string_key_hash (&class_oid, DB_TYPE_CHAR, "a") == string_key_hash (&class_oid, DB_TYPE_CHAR, "a", 2));
  }

  SECTION ("binary collation: only trailing NULs are ignored, a NUL is not a space")
  {
    ws_trailing_space_guard trailing_space (false);
    DB_VALUE plain;
    DB_VALUE nul;
    DB_VALUE space;
    DB_VALUE mid_space;
    DB_VALUE mid_nul;

    REQUIRE (db_make_varchar (&plain, 10, "ab", 2, INTL_CODESET_BINARY, LANG_COLL_BINARY) == NO_ERROR);
    REQUIRE (db_make_varchar (&nul, 10, "ab", 3, INTL_CODESET_BINARY, LANG_COLL_BINARY) == NO_ERROR);
    REQUIRE (db_make_varchar (&space, 10, "ab ", 3, INTL_CODESET_BINARY, LANG_COLL_BINARY) == NO_ERROR);
    REQUIRE (db_make_varchar (&mid_space, 10, "a b", 3, INTL_CODESET_BINARY, LANG_COLL_BINARY) == NO_ERROR);
    REQUIRE (db_make_varchar (&mid_nul, 10, "a\0b", 3, INTL_CODESET_BINARY, LANG_COLL_BINARY) == NO_ERROR);

    /* 'ab' and 'ab' NUL are one key; 'ab ' and 'ab' NUL are two, and so are 'a b' and 'a' NUL 'b' */
    REQUIRE (write_key_hash (&class_oid, &plain) == write_key_hash (&class_oid, &nul));
    REQUIRE (write_key_hash (&class_oid, &space) != write_key_hash (&class_oid, &nul));
    REQUIRE (write_key_hash (&class_oid, &mid_space) != write_key_hash (&class_oid, &mid_nul));
  }

  SECTION ("EUC-KR: trailing NUL, space and 0xA1A1 are ignored together")
  {
    ws_trailing_space_guard trailing_space (false);
    static const char nul_euc_space[] = { 'a', '\0', (char) 0xA1, (char) 0xA1 };
    DB_VALUE plain;
    DB_VALUE padded;
    DB_VALUE other;

    REQUIRE (db_make_varchar (&plain, 10, "a", 1, INTL_CODESET_KSC5601_EUC, LANG_COLL_EUCKR_BINARY) == NO_ERROR);
    REQUIRE (db_make_varchar (&padded, 10, nul_euc_space, 4, INTL_CODESET_KSC5601_EUC, LANG_COLL_EUCKR_BINARY)
	     == NO_ERROR);
    REQUIRE (db_make_varchar (&other, 10, "b", 1, INTL_CODESET_KSC5601_EUC, LANG_COLL_EUCKR_BINARY) == NO_ERROR);

    REQUIRE (write_key_hash (&class_oid, &plain) == write_key_hash (&class_oid, &padded));
    REQUIRE (write_key_hash (&class_oid, &plain) != write_key_hash (&class_oid, &other));
  }
}

TEST_CASE ("a string key under an expansion collation hashes like its compare", "[writeset]")
{
  /* utf8_de_exp_ai_ci compares by its full UCA weights, level by level, skipping zero weights, so 'ae' and 'æ'
   * (one expansion) are one key and must have one hash, while its pseudo key would split them. The collation comes
   * from the de_DE locale library of the installation CUBRID points to; without it the case only warns. */
  ws_history_guard history;
  OID class_oid = oid_of (1, 207, 1);
  LANG_COLLATION *coll = lang_get_collation_by_name ("utf8_de_exp_ai_ci");
  LANG_COLLATION *plain = lang_get_collation_by_name ("utf8_en_ci");

  if (coll == NULL)
    {
      WARN ("utf8_de_exp_ai_ci is not loaded (no de_DE locale library under CUBRID): expansion collation not checked");
      return;
    }
  REQUIRE (plain != NULL);

  auto hash_of = [&] (const char *text)
  {
    DB_VALUE value;
    UINT64 hash;

    REQUIRE (db_make_varchar (&value, 20, text, (int) strlen (text), INTL_CODESET_UTF8, coll->coll.coll_id) == NO_ERROR);
    hash = write_key_hash (&class_oid, &value);
    pr_clear_value (&value);

    return hash;
  };
  auto compare = [&] (const char *a, const char *b, bool ignore_trailing_space = false)
  {
    return lang_strmatch_utf8_uca_w_coll_data (&coll->coll, false, (const unsigned char *) a, (int) strlen (a),
	   (const unsigned char *) b, (int) strlen (b), NULL, false, NULL, ignore_trailing_space);
  };
  auto weight_key = [] (LANG_COLLATION * lc, const char *text, unsigned char **key, int *size,
			bool ignore_trailing_space = false)
  {
    REQUIRE (lang_uca_weight_key (lc, (const unsigned char *) text, (int) strlen (text), ignore_trailing_space, key,
				  size) == NO_ERROR);
  };

  SECTION ("an expansion and a case difference are one key; an accent this collation weights is not")
  {
    REQUIRE (compare ("ae", "æ") == 0);
    REQUIRE (hash_of ("ae") == hash_of ("æ"));
    REQUIRE (compare ("AE", "ae") == 0);
    REQUIRE (hash_of ("AE") == hash_of ("ae"));
    REQUIRE (compare ("cafe", "café") != 0);
    REQUIRE (hash_of ("cafe") != hash_of ("café"));
    REQUIRE (compare ("cafex", "caféx") == 0);
    REQUIRE (hash_of ("cafex") == hash_of ("caféx"));
    REQUIRE (hash_of ("ae") != hash_of ("ab"));
  }

  SECTION ("the weight key is equal exactly when the compare says equal")
  {
    /* an accent is a zero weight here: inside a string the compare skips it, at the end it counts unless
     * trailing spaces are ignored */
    const char *texts[] = { "ae", "æ", "AE", "Æ", "cafe", "café", "CAFE", "cafex", "caféx", "strasse", "straße",
			    "a", "aa", "ab", "a b", "ab ", ""
			  };
    const int count = (int) (sizeof texts / sizeof texts[0]);

    for (int ignore = 0; ignore < 2; ignore++)
      {
	for (int i = 0; i < count; i++)
	  {
	    for (int j = 0; j < count; j++)
	      {
		unsigned char *key_i = NULL;
		unsigned char *key_j = NULL;
		int size_i = 0;
		int size_j = 0;
		bool same_key;
		bool same_compare;

		weight_key (coll, texts[i], &key_i, &size_i, ignore == 1);
		weight_key (coll, texts[j], &key_j, &size_j, ignore == 1);
		same_key = (size_i == size_j && memcmp (key_i, key_j, (size_t) size_i) == 0);
		same_compare = (compare (texts[i], texts[j], ignore == 1) == 0);
		INFO ("'" << texts[i] << "' vs '" << texts[j] << "' ignore_trailing_space=" << ignore);
		REQUIRE (same_key == same_compare);
		free_and_init (key_i);
		free_and_init (key_j);
	      }
	  }
      }
  }

  SECTION ("a NUL inside the string: the compare skips it, the hash must follow")
  {
    const char with_nul[] = { 'a', '\0', 'b' };
    DB_VALUE value;
    UINT64 hash_nul;
    int cmp;

    cmp = lang_strmatch_utf8_uca_w_coll_data (&coll->coll, false, (const unsigned char *) with_nul, 3,
	  (const unsigned char *) "ab", 2, NULL, false, NULL, false);
    INFO ("compare('a\\0b', 'ab') = " << cmp);
    REQUIRE (db_make_varchar (&value, 20, with_nul, 3, INTL_CODESET_UTF8, coll->coll.coll_id) == NO_ERROR);
    hash_nul = write_key_hash (&class_oid, &value);
    pr_clear_value (&value);
    REQUIRE ((hash_nul == hash_of ("ab")) == (cmp == 0));
  }

  SECTION ("a collation without expansions gives no weight key")
  {
    unsigned char *key = NULL;
    int size = -1;

    weight_key (plain, "ae", &key, &size);
    REQUIRE (key == NULL);
    REQUIRE (size == 0);

    unsigned int hash = 12345;
    REQUIRE_FALSE (lang_uca_weight_key_fnv1a (plain, (const unsigned char *) "ae", 2, false, &hash));
    REQUIRE (hash == 12345);
  }

  SECTION ("the hash taken as the weights are read is the FNV-1a of the weight key")
  {
    /* the writeset hashes the weights as it reads them (lang_uca_weight_key_fnv1a) instead of building the weight
     * key and hashing it; the hash must stay the one of the weight key for every string. Spaces and zero weights
     * (accents, NUL) at the start, inside and at the end, with and without ignore_trailing_space, are where the
     * two differ in how they get there: the weight key writes a space's zero weight and may take it back. */
    const char *collations[] = { "utf8_de_exp_ai_ci", "utf8_de_exp", "utf8_fr_exp_ab", "utf8_ja_exp", "utf8_ja_exp_cbm",
				 "utf8_km_exp"
			       };
    const char *pieces[] = { "a", "e", "\xcc\x81", " ", "\0", "\xc3\xa6", "\xc3\x9f", "Z", "\xc3\xa9",
			     "\xe3\x81\x8b", "\xe3\x82\x99", "\xe1\x9e\x80", "\xe1\x9f\x92", "-"
			   };
    const int piece_count = (int) (sizeof pieces / sizeof pieces[0]);
    int checked = 0;

    for (const char *name : collations)
      {
	LANG_COLLATION *lc = lang_get_collation_by_name (name);

	if (lc == NULL)
	  {
	    WARN (name << " is not loaded: its streamed hash not checked");
	    continue;
	  }
	if (lc->fastcmp != coll->fastcmp)
	  {
	    continue;
	  }

	/* every string of up to 4 pieces, and some longer ones from a fixed generator */
	std::vector<std::string> texts;
	texts.emplace_back ("");
	for (int len = 1; len <= 4; len++)
	  {
	    int total = 1;
	    for (int k = 0; k < len; k++)
	      {
		total *= piece_count;
	      }
	    for (int n = 0; n < total; n++)
	      {
		std::string text;
		int m = n;
		for (int k = 0; k < len; k++)
		  {
		    const char *piece = pieces[m % piece_count];
		    text.append (piece, piece[0] == '\0' ? 1 : strlen (piece));
		    m /= piece_count;
		  }
		texts.push_back (text);
	      }
	  }
	unsigned int seed = 12345;
	for (int n = 0; n < 2000; n++)
	  {
	    std::string text;
	    seed = seed * 1103515245u + 12345u;
	    int len = 5 + (int) ((seed >> 16) % 40);
	    for (int k = 0; k < len; k++)
	      {
		seed = seed * 1103515245u + 12345u;
		const char *piece = pieces[ (seed >> 16) % piece_count];
		text.append (piece, piece[0] == '\0' ? 1 : strlen (piece));
	      }
	    texts.push_back (text);
	  }

	for (const std::string &text : texts)
	  {
	    for (int ignore = 0; ignore < 2; ignore++)
	      {
		unsigned char *key = NULL;
		int size = 0;
		unsigned int expected = 2166136261u;
		unsigned int streamed = 0;

		bool built = (lang_uca_weight_key (lc, (const unsigned char *) text.data (), (int) text.size (),
						   ignore == 1, &key, &size) == NO_ERROR && key != NULL);
		bool streamed_ok;

		for (int b = 0; built && b < size; b++)
		  {
		    expected = (expected ^ key[b]) * 16777619u;
		  }
		if (key != NULL)
		  {
		    free_and_init (key);
		  }
		streamed_ok = lang_uca_weight_key_fnv1a (lc, (const unsigned char *) text.data (), (int) text.size (),
			      ignore == 1, &streamed);
		/* one REQUIRE per string would be most of the run time: check, and report only a failure */
		if (!built || !streamed_ok || streamed != expected)
		  {
		    INFO (name << " text size " << text.size () << " ignore_trailing_space=" << ignore);
		    REQUIRE (built);
		    REQUIRE (streamed_ok);
		    REQUIRE (streamed == expected);
		  }
		checked++;
	      }
	  }
      }
    INFO ("strings checked: " << checked);
    REQUIRE (checked > 0);
  }

  SECTION ("composite key: an expansion element gives one hash")
  {
    TP_DOMAIN *domain;
    DB_VALUE key_ae;
    DB_VALUE key_ligature;
    DB_VALUE key_other;

    make_string_int_key (&key_ae, &domain, coll->coll.coll_id, 20, "ae", 1);
    make_string_int_key (&key_ligature, &domain, coll->coll.coll_id, 20, "æ", 1);
    make_string_int_key (&key_other, &domain, coll->coll.coll_id, 20, "ab", 1);

    REQUIRE (write_key_hash (&class_oid, &key_ae) == write_key_hash (&class_oid, &key_ligature));
    REQUIRE (write_key_hash (&class_oid, &key_ae) != write_key_hash (&class_oid, &key_other));

    pr_clear_value (&key_ae);
    pr_clear_value (&key_ligature);
    pr_clear_value (&key_other);
  }
}

TEST_CASE ("a string key under a loaded single-level collation hashes like its compare", "[writeset]")
{
  /* a loaded collation without expansions compares one weight per code point, so a space, a NUL and any code
   * point whose weight is 0 are the same key at one position: the hash must agree with the compare in both
   * directions (needs the de_DE locale loaded by CUBRID; otherwise the collations are not loaded and we only warn) */
  ws_history_guard history;
  OID class_oid = oid_of (1, 208, 1);
  const char *names[] = { "utf8_gen_ai_ci", "utf8_gen_ci", "utf8_gen", "utf8_de_exp" };

  for (const char *name : names)
    {
      LANG_COLLATION *coll = lang_get_collation_by_name (name);

      if (coll == NULL)
	{
	  WARN (name << " not loaded");
	  continue;
	}
      INFO (name << " exp_num=" << coll->coll.uca_exp_num << " contr=" << coll->coll.count_contr
	    << " w[space]=" << (coll->coll.weights ? coll->coll.weights[0x20] : 0)
	    << " w[NUL]=" << (coll->coll.weights ? coll->coll.weights[0] : 0)
	    << " w[U+0301]=" << (coll->coll.weights && coll->coll.w_count > 0x301 ? coll->coll.weights[0x301] : 999));

      auto hash_of = [&] (const char *text, int size)
      {
	DB_VALUE value;
	UINT64 hash;

	REQUIRE (db_make_varchar (&value, 20, text, size, INTL_CODESET_UTF8, coll->coll.coll_id) == NO_ERROR);
	hash = write_key_hash (&class_oid, &value);
	pr_clear_value (&value);
	return hash;
      };
      auto cmp = [&] (const char *a, int sa, const char *b, int sb)
      {
	return coll->fastcmp (coll, (const unsigned char *) a, sa, (const unsigned char *) b, sb, false);
      };
      const char space[] = "a b";
      const char nul[] = { 'a', '\0', 'b' };
      const char accent[] = "a\xcc\x81" "b";	/* a + U+0301 combining acute + b */

      {
	int c1 = cmp (space, 3, nul, 3), c2 = cmp (space, 3, accent, 4), c3 = cmp (nul, 3, accent, 4);
	bool h1 = hash_of (space, 3) == hash_of (nul, 3);
	bool h2 = hash_of (space, 3) == hash_of (accent, 4);
	bool h3 = hash_of (nul, 3) == hash_of (accent, 4);
	INFO ("compare space/nul=" << c1 << " space/accent=" << c2 << " nul/accent=" << c3
	      << " | same hash space/nul=" << h1 << " space/accent=" << h2 << " nul/accent=" << h3);
	CHECK ((c1 == 0) == h1);
	CHECK ((c2 == 0) == h2);
	CHECK ((c3 == 0) == h3);
      }
    }
}

TEST_CASE ("trailing zero weights follow string comparison and preserve writeset dependencies", "[writeset]")
{
  ws_history_guard history;
  OID class_oid = oid_of (1, 209, 1);
  const char *names[] = { "utf8_bin", "utf8_en_cs", "utf8_gen", "utf8_gen_ci", "utf8_gen_ai_ci", "utf8_es_cs" };
  const char *texts[] = { "k1", "k1\x01", "k1\x01 \x01", "k1\xcc\x81", "", "\x01", "k\x01" "1", "n\xcc\x83",
			  "n\xcc\x83\x01", "\xc3\xb1"
			};

  for (const char *name : names)
    {
      LANG_COLLATION *coll = lang_get_collation_by_name (name);
      if (coll == NULL)
	{
	  WARN (name << " not loaded");
	  continue;
	}
      INFO (name);

      for (DB_TYPE type :
	   {
		   DB_TYPE_CHAR, DB_TYPE_VARCHAR
	   })
	{
	  for (bool ignore_trailing_space :
	       {
		       false, true
	       })
	    {
	      ws_trailing_space_guard guard (ignore_trailing_space);
	      bool ignore = type == DB_TYPE_CHAR || ignore_trailing_space;
	      INFO ("type=" << type << " ignore_trailing_space=" << ignore_trailing_space);

	      auto hash_of = [&] (const char *text)
	      {
		DB_VALUE value;
		int size = (int) strlen (text);

		if (type == DB_TYPE_CHAR)
		  {
		    REQUIRE (db_make_char (&value, 20, text, size, INTL_CODESET_UTF8,
					   coll->coll.coll_id) == NO_ERROR);
		  }
		else
		  {
		    REQUIRE (db_make_varchar (&value, 20, text, size, INTL_CODESET_UTF8,
					      coll->coll.coll_id) == NO_ERROR);
		  }
		UINT64 hash = write_key_hash (&class_oid, &value);
		pr_clear_value (&value);
		return hash;
	      };

	      for (const char *left : texts)
		{
		  for (const char *right : texts)
		    {
		      int cmp = coll->fastcmp (coll, (const unsigned char *) left, (int) strlen (left),
					       (const unsigned char *) right, (int) strlen (right), ignore);
		      if (cmp == 0)
			{
			  CHECK (hash_of (left) == hash_of (right));
			}
		    }
		}

	      /* CHR(1) is significant in utf8_en_cs and when VARCHAR retains trailing characters. */
	      if (!ignore || strcmp (name, "utf8_en_cs") == 0)
		{
		  CHECK (hash_of ("k1") != hash_of ("k1\x01"));
		}
	    }
	}

      if (coll->fastcmp (coll, (const unsigned char *) "k1", 2,
			 (const unsigned char *) "k1\x01", 3, true) == 0)
	{
	  DB_VALUE before, after;
	  LOG_LSA commit_lsa = lsa_of (10, 0);
	  log_tdes *deleter = make_tdes (1);
	  log_tdes *inserter = make_tdes (2);

	  REQUIRE (db_make_char (&before, 20, "k1", 2, INTL_CODESET_UTF8, coll->coll.coll_id) == NO_ERROR);
	  REQUIRE (db_make_char (&after, 20, "k1\x01", 3, INTL_CODESET_UTF8, coll->coll.coll_id) == NO_ERROR);
	  REQUIRE (wset_add_write_key (deleter, &class_oid, &WS_DEFAULT_VFID, &before) == NO_ERROR);
	  commit_tx (deleter, &commit_lsa);
	  REQUIRE (wset_add_write_key (inserter, &class_oid, &WS_DEFAULT_VFID, &after) == NO_ERROR);
	  LOG_LSA dependency_lsa = probe (inserter);
	  CHECK (LSA_EQ (&dependency_lsa, &commit_lsa));

	  pr_clear_value (&before);
	  pr_clear_value (&after);
	  delete deleter;
	  delete inserter;
	}
    }
}

TEST_CASE ("independent transaction gets a NULL dependency", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  log_tdes *t1 = make_tdes (1);

  add_write_int (t1, &cls, 1);

  LOG_LSA dependency_lsa = probe (t1);
  REQUIRE (LSA_ISNULL (&dependency_lsa));

  delete t1;
}

TEST_CASE ("same key waits behind its previous writer", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA l1 = lsa_of (10, 0);

  log_tdes *t1 = make_tdes (1);
  add_write_int (t1, &cls, 1);
  commit_tx (t1, &l1);

  log_tdes *t2 = make_tdes (2);
  add_write_int (t2, &cls, 1);

  LOG_LSA dependency_lsa = probe (t2);
  REQUIRE (LSA_EQ (&dependency_lsa, &l1));

  delete t1;
  delete t2;
}

TEST_CASE ("a different key is not serialized behind an unrelated commit", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA l1 = lsa_of (10, 0);

  log_tdes *t1 = make_tdes (1);
  add_write_int (t1, &cls, 1);
  commit_tx (t1, &l1);

  log_tdes *t2 = make_tdes (2);
  add_write_int (t2, &cls, 2);

  LOG_LSA dependency_lsa = probe (t2);
  REQUIRE (LSA_ISNULL (&dependency_lsa));

  delete t1;
  delete t2;
}

TEST_CASE ("dependency is the newest commit among all touched keys", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA l1 = lsa_of (10, 0);
  LOG_LSA l2 = lsa_of (20, 0);

  log_tdes *t1 = make_tdes (1);
  add_write_int (t1, &cls, 1);
  commit_tx (t1, &l1);

  log_tdes *t2 = make_tdes (2);
  add_write_int (t2, &cls, 2);
  commit_tx (t2, &l2);

  log_tdes *t3 = make_tdes (3);
  add_write_int (t3, &cls, 1);
  add_write_int (t3, &cls, 2);

  LOG_LSA dependency_lsa = probe (t3);
  REQUIRE (LSA_EQ (&dependency_lsa, &l2));

  delete t1;
  delete t2;
  delete t3;
}

TEST_CASE ("foreign-key reference waits behind the parent's writer", "[writeset]")
{
  ws_history_guard history;
  OID parent_cls = oid_of (1, 200, 1);
  LOG_LSA l1 = lsa_of (10, 0);

  /* parent INSERT publishes its primary key */
  log_tdes *parent = make_tdes (1);
  add_write_int (parent, &parent_cls, 7);
  commit_tx (parent, &l1);

  /* child references the same value through its foreign key: the REF hash must
   * collide with the parent's WRITE hash (byte-identical packing invariant) */
  log_tdes *child = make_tdes (2);
  add_ref_int (child, &parent_cls, 7);

  LOG_LSA dependency_lsa = probe (child);
  REQUIRE (LSA_EQ (&dependency_lsa, &l1));

  delete parent;
  delete child;
}

TEST_CASE ("references stamp the REF slot: siblings stay parallel, a later parent write waits", "[writeset]")
{
  ws_history_guard history;
  OID parent_cls = oid_of (1, 200, 1);
  LOG_LSA l1 = lsa_of (10, 0);
  LOG_LSA l2 = lsa_of (20, 0);

  log_tdes *parent = make_tdes (1);
  add_write_int (parent, &parent_cls, 7);
  commit_tx (parent, &l1);

  /* first child references the parent and commits: its own dependency is the
   * parent's writer (write slot), and it stamps the REF slot at flush */
  log_tdes *child1 = make_tdes (2);
  add_ref_int (child1, &parent_cls, 7);
  LOG_LSA dependency_lsa_1 = probe (child1);
  REQUIRE (LSA_EQ (&dependency_lsa_1, &l1));
  commit_tx (child1, &l2);

  /* a sibling referencing the same parent still depends on the parent only:
   * references consult the write slot, never the REF slot, so child1's stamp
   * does not chain the siblings */
  log_tdes *child2 = make_tdes (3);
  add_ref_int (child2, &parent_cls, 7);
  LOG_LSA dependency_lsa_2 = probe (child2);
  REQUIRE (LSA_EQ (&dependency_lsa_2, &l1));

  /* a later write to the parent row now sees the newest referencer (l2), not
   * just the previous writer (l1): the reverse-order blind spot of doc 5 is
   * closed. */
  log_tdes *parent_delete = make_tdes (4);
  add_write_int (parent_delete, &parent_cls, 7);
  LOG_LSA dependency_lsa_3 = probe (parent_delete);
  REQUIRE (LSA_EQ (&dependency_lsa_3, &l2));

  delete parent;
  delete child1;
  delete child2;
  delete parent_delete;
}

TEST_CASE ("REF slot on a never-written key: parallel siblings, monotonic stamp, flagged writer", "[writeset]")
{
  ws_history_guard history;
  OID parent_cls = oid_of (1, 200, 1);
  LOG_LSA l5 = lsa_of (50, 0);
  LOG_LSA l3 = lsa_of (30, 0);

  /* the referenced key has no write history (e.g. the parent row predates the
   * current history window): the reference creates the entry with only the
   * REF slot filled */
  log_tdes *child1 = make_tdes (1);
  add_ref_int (child1, &parent_cls, 9);
  LOG_LSA dependency_lsa_1 = probe (child1);
  REQUIRE (LSA_ISNULL (&dependency_lsa_1));
  commit_tx (child1, &l5);

  /* a sibling still sees an empty write slot: independent */
  log_tdes *child2 = make_tdes (2);
  add_ref_int (child2, &parent_cls, 9);
  LOG_LSA dependency_lsa_2 = probe (child2);
  REQUIRE (LSA_ISNULL (&dependency_lsa_2));

  /* an out-of-order (older) reference flush must not move the REF slot backwards */
  log_tdes *child3 = make_tdes (3);
  add_ref_int (child3, &parent_cls, 9);
  commit_tx (child3, &l3);

  /* the parent's writer waits for the newest referencer (l5, not l3) */
  log_tdes *parent_delete = make_tdes (4);
  add_write_int (parent_delete, &parent_cls, 9);
  LOG_LSA dependency_lsa_3 = probe (parent_delete);
  REQUIRE (LSA_EQ (&dependency_lsa_3, &l5));

  delete child1;
  delete child2;
  delete child3;
  delete parent_delete;
}

TEST_CASE ("write slot keeps the newest commit when publishes arrive out of order", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA newer_lsa = lsa_of (50, 0);
  LOG_LSA older_lsa = lsa_of (30, 0);

  log_tdes *newer = make_tdes (1);
  add_write_int (newer, &cls, 7);
  log_tdes *delayed_older = make_tdes (2);
  add_write_int (delayed_older, &cls, 7);

  /* logged in LSA order, published in the opposite order */
  wset_order_record_commit (delayed_older, &older_lsa);
  wset_order_record_commit (newer, &newer_lsa);
  wset_order_publish_commit_keys (newer, &newer_lsa);
  wset_order_publish_commit_keys (delayed_older, &older_lsa);

  log_tdes *successor = make_tdes (3);
  add_write_int (successor, &cls, 7);
  LOG_LSA dependency_lsa = probe (successor);
  REQUIRE (LSA_EQ (&dependency_lsa, &newer_lsa));

  delete newer;
  delete delayed_older;
  delete successor;
}

TEST_CASE ("fallback uses commit order and raises the history floor", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA l1 = lsa_of (10, 0);
  LOG_LSA l3 = lsa_of (30, 0);

  log_tdes *t1 = make_tdes (1);
  add_write_int (t1, &cls, 1);
  commit_tx (t1, &l1);

  /* a transaction in fallback waits for everything before it (= prev commit) */
  log_tdes *fallback = make_tdes (2);
  fallback->wset_fallback = true;
  LOG_LSA dependency_lsa = probe (fallback);
  REQUIRE (LSA_EQ (&dependency_lsa, &l1));

  /* and its flush clears the history and raises the floor, so everything
   * after waits for the fallback commit */
  commit_tx (fallback, &l3);

  log_tdes *t3 = make_tdes (3);
  add_write_int (t3, &cls, 99);
  LOG_LSA dependency_lsa_3 = probe (t3);
  REQUIRE (LSA_EQ (&dependency_lsa_3, &l3));

  delete t1;
  delete fallback;
  delete t3;
}

TEST_CASE ("delayed fallback clear preserves a newer published commit as the history floor", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA older_lsa = lsa_of (100, 0);
  LOG_LSA newer_lsa = lsa_of (110, 0);

  log_tdes *newer = make_tdes (2);
  add_write_int (newer, &cls, 7);
  log_tdes *delayed_fallback = make_tdes (1);
  delayed_fallback->wset_fallback = true;

  /* logged in LSA order, published in the opposite order */
  wset_order_record_commit (delayed_fallback, &older_lsa);
  wset_order_record_commit (newer, &newer_lsa);
  wset_order_publish_commit_keys (newer, &newer_lsa);
  wset_order_publish_commit_keys (delayed_fallback, &older_lsa);

  REQUIRE (LSA_EQ (&wset_History.history_start, &newer_lsa));
  REQUIRE (wset_History.map.size () == 0);

  log_tdes *successor = make_tdes (3);
  add_write_int (successor, &cls, 7);
  LOG_LSA dependency_lsa = probe (successor);
  REQUIRE (LSA_EQ (&dependency_lsa, &newer_lsa));

  delete newer;
  delete delayed_fallback;
  delete successor;
}

TEST_CASE ("a barrier after key probing raises the resolved dependency", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA writer_lsa = lsa_of (10, 0);
  LOG_LSA barrier_lsa = lsa_of (20, 0);
  log_tdes *writer = make_tdes (1);
  log_tdes *successor = make_tdes (2);
  wset_dependency_candidate candidate;
  LOG_LSA dependency_lsa;

  add_write_int (writer, &cls, 7);
  commit_tx (writer, &writer_lsa);
  add_write_int (successor, &cls, 7);
  wset_order_probe_keys (successor, 0, &candidate);
  REQUIRE (LSA_EQ (&candidate.lsa, &writer_lsa));

  /* This is the interval between the O(N) probe and taking prior_lsa_mutex. */
  wset_order_advance_barrier (&barrier_lsa, "TEST");
  wset_order_resolve_dependency (successor, &candidate, &dependency_lsa);
  REQUIRE (LSA_EQ (&dependency_lsa, &barrier_lsa));

  delete writer;
  delete successor;
}

TEST_CASE ("a clear after key probing covers a detached history entry", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA writer_lsa = lsa_of (10, 0);
  LOG_LSA clear_lsa = lsa_of (20, 0);
  log_tdes *writer = make_tdes (1);
  log_tdes *successor = make_tdes (2);
  log_tdes *fallback = make_tdes (3);
  wset_dependency_candidate candidate;
  LOG_LSA dependency_lsa;

  add_write_int (writer, &cls, 7);
  commit_tx (writer, &writer_lsa);
  add_write_int (successor, &cls, 7);
  wset_order_probe_keys (successor, 0, &candidate);
  fallback->wset_fallback = true;
  commit_tx (fallback, &clear_lsa);

  REQUIRE (wset_History.map.size () == 0);
  wset_order_resolve_dependency (successor, &candidate, &dependency_lsa);
  REQUIRE (LSA_EQ (&dependency_lsa, &clear_lsa));

  delete writer;
  delete successor;
  delete fallback;
}

TEST_CASE ("a nonconflicting publish after probing does not force commit order", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA writer_lsa = lsa_of (10, 0);
  LOG_LSA other_lsa = lsa_of (20, 0);
  log_tdes *writer = make_tdes (1);
  log_tdes *successor = make_tdes (2);
  log_tdes *other = make_tdes (3);
  wset_dependency_candidate candidate;
  LOG_LSA dependency_lsa;

  add_write_int (writer, &cls, 7);
  commit_tx (writer, &writer_lsa);
  add_write_int (successor, &cls, 7);
  wset_order_probe_keys (successor, 0, &candidate);
  add_write_int (other, &cls, 8);
  commit_tx (other, &other_lsa);

  wset_order_resolve_dependency (successor, &candidate, &dependency_lsa);
  REQUIRE (LSA_EQ (&dependency_lsa, &writer_lsa));

  delete writer;
  delete successor;
  delete other;
}

TEST_CASE ("probe never lowers a dependency below the observed history floor", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA old_baseline = lsa_of (100, 0);
  LOG_LSA new_floor = lsa_of (200, 0);
  log_tdes *tx = make_tdes (1);

  /* Even an inconsistent test-injected upper bound must not lower the final label below the floor. */
  pthread_rwlock_wrlock (&wset_History.history_lock);
  pthread_mutex_lock (&wset_History.seq_lock);
  LSA_COPY (&wset_History.prev_commit_lsa, &old_baseline);
  LSA_COPY (&wset_History.history_start, &new_floor);
  pthread_mutex_unlock (&wset_History.seq_lock);
  pthread_rwlock_unlock (&wset_History.history_lock);

  add_write_int (tx, &cls, 7);
  LOG_LSA dependency_lsa = probe (tx);

  REQUIRE (LSA_EQ (&dependency_lsa, &new_floor));

  delete tx;
}

TEST_CASE ("per-transaction key limit triggers transaction-wide fallback", "[writeset]")
{
  /* The per-transaction key limit is the runtime ha_writeset_max_keys (its
   * production default is ten million). Inject a small cap so the overflow path
   * is reached deterministically after a handful of keys instead of collecting
   * millions. Adding keys until the flip lands on the key whose arrival makes
   * the collected count reach the cap. */
  const int cap = 8;
  ws_history_guard history (cap);
  OID cls = oid_of (1, 100, 1);
  log_tdes *t1 = make_tdes (1);

  int added = 0;
  while (!t1->wset_fallback)
    {
      add_write_int (t1, &cls, added++);
    }
  REQUIRE (added == cap + 1);	/* the (cap+1)-th key triggers fallback */
  REQUIRE (t1->wset_fallback);
  REQUIRE (t1->wset_entries.empty ());	/* the collected writeset is dropped */

  delete t1;
}

TEST_CASE ("an inherited key hashes alike whichever class of the hierarchy wrote it", "[writeset]")
{
  /* A subclass shares its superclass's B-tree for an inherited PRIMARY KEY, so a key written through either
   * class is one key. Writes, references and dependencies must not depend on the class OID. */
  ws_history_guard history;
  OID sup = oid_of (1, 300, 1);
  OID sub = oid_of (1, 301, 1);
  VFID shared_pk = vfid_of (0, 2000);
  VFID other_pk = vfid_of (0, 2001);
  LOG_LSA l1 = lsa_of (10, 0);

  log_tdes *by_sup = make_tdes (1);
  log_tdes *by_sub = make_tdes (2);
  log_tdes *ref_sup = make_tdes (3);
  log_tdes *other_index = make_tdes (4);

  add_write_int (by_sup, &sup, 1, &shared_pk);
  add_write_int (by_sub, &sub, 1, &shared_pk);
  add_ref_int (ref_sup, &sup, 1, &shared_pk);
  add_write_int (other_index, &sub, 1, &other_pk);
  REQUIRE (by_sup->wset_entries[0].hash == by_sub->wset_entries[0].hash);
  REQUIRE (by_sup->wset_entries[0].hash == ref_sup->wset_entries[0].hash);
  REQUIRE (by_sup->wset_entries[0].hash != other_index->wset_entries[0].hash);

  /* T1 deletes key 1 through sup; T2 inserting key 1 through sub must wait for T1 */
  commit_tx (by_sup, &l1);
  LOG_LSA dependency_lsa = probe (by_sub);
  REQUIRE (LSA_EQ (&dependency_lsa, &l1));

  delete by_sup;
  delete by_sub;
  delete ref_sup;
  delete other_index;
}

TEST_CASE ("the same key under two different index vfids stays independent (PK vs UNIQUE of one table)",
	   "[writeset]")
{
  /* A primary key and a unique key on the same table can hold the same value and pack to the same
   * bytes; the index VFID folded into the hash keeps them in separate history slots. This pins that
   * a write under one index does not create a dependency for a write of the same value under the
   * other index, and that each index keeps its own writer. */
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  VFID pk_vfid = vfid_of (0, 1000);	/* the table's primary-key index */
  VFID uk_vfid = vfid_of (0, 1001);	/* a unique index on the same table */
  LOG_LSA lpk = lsa_of (10, 0);
  LOG_LSA luk = lsa_of (20, 0);

  /* publish a WRITE of value 5 under the primary-key index only */
  log_tdes *t1 = make_tdes (1);
  add_write_int (t1, &cls, 5, &pk_vfid);
  commit_tx (t1, &lpk);

  /* a WRITE of the same value 5 under the unique index must not inherit the primary-key write's
   * dependency: a different index vfid means a different history slot */
  log_tdes *t2 = make_tdes (2);
  add_write_int (t2, &cls, 5, &uk_vfid);
  LOG_LSA dependency_lsa_2 = probe (t2);
  REQUIRE (LSA_ISNULL (&dependency_lsa_2));
  commit_tx (t2, &luk);

  /* and the reverse: a later write of value 5 under the primary-key index waits behind lpk (the
   * primary-key slot), not luk (the unique slot) - the two indexes are tracked separately */
  log_tdes *t3 = make_tdes (3);
  add_write_int (t3, &cls, 5, &pk_vfid);
  LOG_LSA dependency_lsa_3 = probe (t3);
  REQUIRE (LSA_EQ (&dependency_lsa_3, &lpk));

  delete t1;
  delete t2;
  delete t3;
}

/* ------------------------------------------------------------------------- *
 * Concurrency correctness: concurrent commits must produce the same slots as
 * if they ran one at a time. The global history map is a concurrent hash map
 * with a shared/exclusive history lock, so these cases confirm that per-key
 * publishing and probing race safely (no lost update on a disjoint key, and the
 * REF slot keeps the newest referencer under concurrent stamps). Workers call
 * only probe/flush; the writeset is collected up front on the main thread, so
 * no worker touches the cast path (db_private_alloc / TLS THREAD_ENTRY). See
 * test_wset_concurrency.cpp for the throughput/latency comparison.
 * ------------------------------------------------------------------------- */

TEST_CASE ("concurrent flushes on disjoint keys all publish (no lost update)", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  const int nthreads = 8;
  const int per_thread = 500;

  /* each thread flushes its own disjoint key range with a distinct commit LSA */
  std::vector<log_tdes *> tx (nthreads);
  for (int t = 0; t < nthreads; t++)
    {
      tx[t] = make_tdes (t + 1);
      for (int i = 0; i < per_thread; i++)
	{
	  add_write_int (tx[t], &cls, t * per_thread + i);
	}
    }

  std::vector<std::thread> workers;
  for (int t = 0; t < nthreads; t++)
    {
      LOG_LSA commit = lsa_of (10 + t, 0);
      workers.emplace_back ([tx, t, commit] ()
      {
	commit_tx (tx[t], &commit);
      });
    }
  for (auto &w : workers)
    {
      w.join ();
    }

  /* every disjoint key from every thread must be present: nthreads * per_thread
   * entries, none lost to a race on the map */
  REQUIRE (wset_History.map.size () == (size_t) (nthreads * per_thread));

  for (int t = 0; t < nthreads; t++)
    {
      delete tx[t];
    }
}

TEST_CASE ("concurrent siblings referencing one parent stay parallel", "[writeset]")
{
  ws_history_guard history;
  OID parent_cls = oid_of (1, 200, 1);
  LOG_LSA lp = lsa_of (10, 0);
  const int nsiblings = 16;

  /* parent published, then many children reference the same parent key */
  log_tdes *parent = make_tdes (1);
  add_write_int (parent, &parent_cls, 7);
  commit_tx (parent, &lp);

  std::vector<log_tdes *> child (nsiblings);
  for (int i = 0; i < nsiblings; i++)
    {
      child[i] = make_tdes (100 + i);
      add_ref_int (child[i], &parent_cls, 7);
    }

  /* all siblings probe concurrently; each must depend only on the parent's
   * writer (references consult the write slot only), never on one another */
  std::vector<LOG_LSA> dependency_lsa (nsiblings);
  std::vector<std::thread> workers;
  for (int i = 0; i < nsiblings; i++)
    {
      workers.emplace_back ([&child, &dependency_lsa, i] ()
      {
	LOG_LSA referencer_dependency_lsa;
	wset_order_find_dependency (child[i], &referencer_dependency_lsa);
	dependency_lsa[i] = referencer_dependency_lsa;
      });
    }
  for (auto &w : workers)
    {
      w.join ();
    }

  for (int i = 0; i < nsiblings; i++)
    {
      REQUIRE (LSA_EQ (&dependency_lsa[i], &lp));
      delete child[i];
    }
  delete parent;
}

/* ------------------------------------------------------------------------- *
 * Keys collected inside a system operation. Keyed SYSOPs publish before discarding
 * their keys; commit-order SYSOPs discard them unpublished. Both remove the keys
 * from the outer writeset. This case drives wset_discard_sysop_keys directly.
 * ------------------------------------------------------------------------- */

TEST_CASE ("dropping a system operation's keys leaves the outer writeset intact", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA commit_lsa = lsa_of (30, 0);

  log_tdes *tx = make_tdes (1);
  add_write_int (tx, &cls, 2);	/* outer key kept across the discard */
  size_t sysop_begin = tx->wset_entries.size ();
  LOG_WSET_HASH outer_hash = tx->wset_entries[0].hash;
  add_write_int (tx, &cls, 10);	/* two keys collected inside the system operation */
  add_write_int (tx, &cls, 11);

  wset_discard_sysop_keys (tx, sysop_begin);

  /* only the operation's tail is gone; the outer key is untouched */
  REQUIRE (tx->wset_entries.size () == sysop_begin);
  REQUIRE (tx->wset_entries.size () == 1);
  REQUIRE (tx->wset_entries[0].hash == outer_hash);

  /* the surviving outer writeset still publishes normally */
  commit_tx (tx, &commit_lsa);

  log_tdes *reader = make_tdes (2);
  add_write_int (reader, &cls, 2);
  LOG_LSA dependency_lsa = probe (reader);
  REQUIRE (LSA_EQ (&dependency_lsa, &commit_lsa));

  /* and a dropped key was never published, so a later writer of it has no dependency */
  log_tdes *sysop_reader = make_tdes (3);
  add_write_int (sysop_reader, &cls, 10);
  LOG_LSA sysop_dependency_lsa = probe (sysop_reader);
  REQUIRE (LSA_ISNULL (&sysop_dependency_lsa));

  delete tx;
  delete reader;
  delete sysop_reader;
}

TEST_CASE ("concurrent references then a parent write waits behind the newest referencer", "[writeset]")
{
  ws_history_guard history;
  OID parent_cls = oid_of (1, 200, 1);
  const int nsiblings = 16;
  LOG_LSA lp = lsa_of (10, 0);

  log_tdes *parent = make_tdes (1);
  add_write_int (parent, &parent_cls, 7);
  commit_tx (parent, &lp);

  /* children flush references to the same parent concurrently, each with a
   * distinct commit LSA; the newest among them is lseq(nsiblings) */
  std::vector<log_tdes *> child (nsiblings);
  LOG_LSA newest = lsa_of (0, 0);
  for (int i = 0; i < nsiblings; i++)
    {
      child[i] = make_tdes (100 + i);
      add_ref_int (child[i], &parent_cls, 7);
      LOG_LSA c = lsa_of (20 + i, 0);
      if (LSA_GT (&c, &newest))
	{
	  newest = c;
	}
    }

  std::vector<std::thread> workers;
  for (int i = 0; i < nsiblings; i++)
    {
      LOG_LSA commit = lsa_of (20 + i, 0);
      workers.emplace_back ([&child, i, commit] ()
      {
	commit_tx (child[i], &commit);
      });
    }
  for (auto &w : workers)
    {
      w.join ();
    }

  /* a later write to the parent row must wait for the newest referencer (REF slot
   * holds the max under concurrent stamps: no lost update, monotonic) */
  log_tdes *parent_delete = make_tdes (900);
  add_write_int (parent_delete, &parent_cls, 7);
  LOG_LSA dependency_lsa = probe (parent_delete);
  REQUIRE (LSA_EQ (&dependency_lsa, &newest));

  for (int i = 0; i < nsiblings; i++)
    {
      delete child[i];
    }
  delete parent;
  delete parent_delete;
}

TEST_CASE ("sysop commit-order label is the latest published coordinate", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA l1 = lsa_of (10, 0);
  log_tdes *t1 = make_tdes (1);
  log_tdes *t2 = make_tdes (2);
  LOG_LSA dependency_lsa;

  /* nothing published yet: no coordinate to wait for */
  wset_order_find_sysop_dependency (t2, &dependency_lsa);
  REQUIRE (LSA_ISNULL (&dependency_lsa));

  add_write_int (t1, &cls, 1);
  commit_tx (t1, &l1);

  /* after a commit the label is that commit, whatever keys t2 touched */
  wset_order_find_sysop_dependency (t2, &dependency_lsa);
  REQUIRE (LSA_EQ (&dependency_lsa, &l1));

  delete t1;
  delete t2;
}

TEST_CASE ("raising history_start makes later transactions wait for the sysop", "[writeset]")
{
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA l1 = lsa_of (10, 0);
  LOG_LSA sysop = lsa_of (12, 0);
  log_tdes *t1 = make_tdes (1);
  log_tdes *t2 = make_tdes (2);
  log_tdes *t3 = make_tdes (3);
  LOG_LSA dependency_lsa;

  add_write_int (t1, &cls, 1);
  commit_tx (t1, &l1);

  /* a system operation at 12|0 is labeled for commit order and raises the floor */
  wset_order_advance_barrier (&sysop, "SYSOP_COMMIT_ORDER");

  /* an unrelated key still waits for the sysop: the floor, not the history, decides */
  add_write_int (t2, &cls, 7);
  dependency_lsa = probe (t2);
  REQUIRE (LSA_EQ (&dependency_lsa, &sysop));

  /* a key written before the sysop waits for the sysop too, not for its older writer */
  add_write_int (t3, &cls, 1);
  dependency_lsa = probe (t3);
  REQUIRE (LSA_EQ (&dependency_lsa, &sysop));

  /* the next commit-order label is the sysop coordinate itself */
  wset_order_find_sysop_dependency (t3, &dependency_lsa);
  REQUIRE (LSA_EQ (&dependency_lsa, &sysop));

  delete t1;
  delete t2;
  delete t3;
}

TEST_CASE ("a transaction in fallback after a restart waits for the restart floor", "[writeset]")
{
  /* After a restart prev_commit_lsa is NULL and the floor is the end of the recovered log. A statement replicated
   * then, a DDL for instance, takes the commit-order fallback; without the floor its label is NULL, and the slave
   * runs it beside the transactions written before the restart. */
  ws_history_guard history;
  LOG_LSA restart = lsa_of (105, 0);
  log_tdes *fallback = make_tdes (1);
  LOG_LSA dependency_lsa;

  wset_order_advance_barrier (&restart, "RESTART");

  fallback->wset_fallback = true;
  dependency_lsa = probe (fallback);
  REQUIRE (LSA_EQ (&dependency_lsa, &restart));

  delete fallback;
}

TEST_CASE ("a transaction in fallback after a sysop waits for the sysop", "[writeset]")
{
  /* a system operation applied in commit order raises the floor above the last commit; the commit-order fallback
   * has to wait for it like every other transaction after it */
  ws_history_guard history;
  OID cls = oid_of (1, 100, 1);
  LOG_LSA l1 = lsa_of (10, 0);
  LOG_LSA sysop = lsa_of (12, 0);
  log_tdes *t1 = make_tdes (1);
  log_tdes *fallback = make_tdes (2);
  LOG_LSA dependency_lsa;

  add_write_int (t1, &cls, 1);
  commit_tx (t1, &l1);
  wset_order_advance_barrier (&sysop, "SYSOP_COMMIT_ORDER");

  fallback->wset_fallback = true;
  dependency_lsa = probe (fallback);
  REQUIRE (LSA_EQ (&dependency_lsa, &sysop));

  delete t1;
  delete fallback;
}

TEST_CASE ("an UPDATE's unchanged key appends again the entries its old image collected", "[writeset]")
{
  /* locator_collect_wset_update_keys: when the new key is the old one byte for byte, the entries the old image
   * appended are appended again (wset_repeat_keys) instead of hashing the same key again; the writeset must be
   * the one collecting the new image gives */
  OID parent_class = oid_of (1, 300, 1);
  OID child_class = oid_of (1, 301, 1);
  log_tdes *repeated = make_tdes (1);
  log_tdes *collected = make_tdes (2);
  size_t begin;

  /* entries before the UPDATE's own are not repeated */
  add_write_int (repeated, &parent_class, 1);
  add_write_int (collected, &parent_class, 1);

  begin = repeated->wset_entries.size ();
  add_write_int (repeated, &child_class, 7, &WS_CHILD_VFID);
  add_ref_int (repeated, &parent_class, 7);
  REQUIRE (wset_repeat_keys (repeated, begin) == NO_ERROR);

  add_write_int (collected, &child_class, 7, &WS_CHILD_VFID);
  add_ref_int (collected, &parent_class, 7);
  add_write_int (collected, &child_class, 7, &WS_CHILD_VFID);
  add_ref_int (collected, &parent_class, 7);

  REQUIRE (repeated->wset_entries.size () == collected->wset_entries.size ());
  for (size_t k = 0; k < repeated->wset_entries.size (); k++)
    {
      REQUIRE (repeated->wset_entries[k].hash == collected->wset_entries[k].hash);
      REQUIRE (repeated->wset_entries[k].kind == collected->wset_entries[k].kind);
    }

  /* nothing collected (a NULL key, or a transaction in commit order) repeats nothing */
  begin = repeated->wset_entries.size ();
  REQUIRE (wset_repeat_keys (repeated, begin) == NO_ERROR);
  REQUIRE (repeated->wset_entries.size () == begin);
  wset_switch_to_commit_order (repeated, WSET_FALLBACK_KEY_UNAVAILABLE);
  REQUIRE (wset_repeat_keys (repeated, 0) == NO_ERROR);
  REQUIRE (repeated->wset_entries.empty ());

  delete repeated;
  delete collected;
}
