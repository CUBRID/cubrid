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
 * test_oos_server.cpp - SERVER_MODE tests for core OOS operations
 *
 * Mirrors the SA_MODE test_oos.cpp tests under full SERVER_MODE infrastructure
 * (MVCC, threading, worker transactions).
 */

#include "language_support.h"
#include "object_representation.h"
#include "dbtype.h"
#include "connection_defs.h"
#include "disk_manager.h"
#include "heap_oos.hpp"
#include "locator_sr.h"
#include "replication.h"
#include "replication_key.h"
#include "object_representation_sr.h"
#include "log_comm.h"
#include "lock_manager.h"
#include "scope_exit.hpp"
#include "server_support.h"
#include "thread_entry_task.hpp"
#include "thread_manager.hpp"
#include "xserver_interface.h"
#include "test_oos_server_common.hpp"

#if defined(LINUX)
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <thread>
#include <vector>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* bridge functions defined in oos_file.cpp */
int bridge_oos_get_max_chunk_size_within_page ();
void bridge_oos_debug_counters_reset ();
oos_debug_counters bridge_oos_debug_counters_get ();
void bridge_heap_attrinfo_fail_after_oos_publication_reset_once ();
void bridge_heap_attrinfo_disarm_publication_reset_failure ();
SCAN_CODE bridge_heap_attrinfo_insert_to_oos (THREAD_ENTRY *thread_p, const OID *class_oid);
int bridge_locator_fixup_oos_oids_in_recdes (THREAD_ENTRY *thread_p, const OID *class_oid, RECDES *recdes,
    RECDES *old_recdes);
int bridge_heap_midxkey_get_oos_extra_size (RECDES *recdes, OR_ATTRIBUTE *att);

static std::string make_filled_payload (int size, char ch);
static void clear_oos_insert_publication_state_for_test ();
static void build_insert_requests (std::vector<std::string> &payloads, std::vector<OID> &oids,
				   std::vector<oos_insert_request> &requests);

static LOG_TDES *
get_current_tdes ()
{
  return LOG_FIND_TDES (LOG_FIND_THREAD_TRAN_INDEX (thread_p));
}

static OID
make_test_oid (VOLID volid, PAGEID pageid, PGSLOTID slotid)
{
  OID oid = OID_INITIALIZER;
  oid.volid = volid;
  oid.pageid = pageid;
  oid.slotid = slotid;
  return oid;
}

static void
seed_oos_insert_publication_state (const OID &oid, const LOG_LSA &lsa)
{
  LOG_TDES *tdes = get_current_tdes ();
  ASSERT_NE (tdes, nullptr);

  thread_p->oos_oids.clear ();
  tdes->oos_insert_lsa_queue.clear ();
  thread_p->oos_oids.push_back ({ oid, NULL_LSA });
  tdes->oos_insert_lsa_queue.push (lsa);
}

static void
assert_oos_insert_publication_state (const OID &oid, const LOG_LSA &lsa)
{
  LOG_TDES *tdes = get_current_tdes ();
  ASSERT_NE (tdes, nullptr);
  ASSERT_EQ (thread_p->oos_oids.size (), 1U);
  EXPECT_TRUE (OID_EQ (&thread_p->oos_oids[0].oid, &oid));
  ASSERT_EQ (tdes->oos_insert_lsa_queue.size (), 1U);
  EXPECT_TRUE (LSA_EQ (&tdes->oos_insert_lsa_queue.front (), &lsa));
}

static void
assert_oos_insert_publication_state_empty ()
{
  LOG_TDES *tdes = get_current_tdes ();
  ASSERT_NE (tdes, nullptr);
  EXPECT_TRUE (thread_p->oos_oids.empty ());
  EXPECT_TRUE (tdes->oos_insert_lsa_queue.is_empty ());
}

static OID
find_db_user_class_oid ()
{
  OID class_oid = OID_INITIALIZER;
  EXPECT_EQ (xlocator_find_class_oid (thread_p, "_db_user", &class_oid, NULL_LOCK), LC_CLASSNAME_EXIST);
  EXPECT_FALSE (OID_ISNULL (&class_oid));
  return class_oid;
}

/* _db_serial has a primary key, so a replicated row of it passes the RK check and reaches the layout check. */
static OID
find_db_serial_class_oid ()
{
  OID class_oid = OID_INITIALIZER;
  EXPECT_EQ (xlocator_find_class_oid (thread_p, "_db_serial", &class_oid, NULL_LOCK), LC_CLASSNAME_EXIST);
  EXPECT_FALSE (OID_ISNULL (&class_oid));
  return class_oid;
}

/* Identity stamp the master wrote into a replicated stub; the slave must not keep it. */
static const LOG_LSA MASTER_PLACEHOLDER_STAMP (765430, 7);

/* Builds a replicated heap record whose variable offset table uses OFFSET_SIZE (OR_SHORT_SIZE or OR_INT_SIZE)
 * byte entries and whose first columns hold one master stub per placeholder OID. */
static int
build_replicated_heap_recdes (const OID &class_oid, const std::vector<OID> &placeholder_oids, RECDES &recdes,
			      int offset_size = OR_SHORT_SIZE)
{
  HEAP_CACHE_ATTRINFO attr_info;
  int error = heap_attrinfo_start (thread_p, &class_oid, -1, NULL, &attr_info);
  if (error != NO_ERROR)
    {
      return error;
    }

  const int n_variables = attr_info.last_classrepr->n_variable;
  heap_attrinfo_end (thread_p, &attr_info);
  if (n_variables < (int) placeholder_oids.size () || (offset_size != OR_SHORT_SIZE && offset_size != OR_INT_SIZE))
    {
      return ER_FAILED;
    }

  const int header_size = OR_MVCC_REP_SIZE + OR_CHN_SIZE;
  /* Offsets reserve their low bits for flags, so the table includes alignment padding. */
  const int vot_bytes = OR_VAR_TABLE_SIZE_INTERNAL (n_variables, offset_size);
  const int total_size = header_size + vot_bytes + (int) placeholder_oids.size () * OR_OOS_INLINE_SIZE;
  error = recdes_allocate_data_area (&recdes, total_size);
  if (error != NO_ERROR)
    {
      return error;
    }

  recdes.type = REC_HOME;
  recdes.length = total_size;
  std::memset (recdes.data, 0, total_size);
  OR_PUT_INT (recdes.data + OR_REP_OFFSET,
	      (OR_RECORD_FLAG_HAS_OOS << OR_RECORD_FLAG_SHIFT_BITS)
	      | (offset_size == OR_INT_SIZE ? OR_OFFSET_SIZE_4BYTE : OR_OFFSET_SIZE_2BYTE));

  char *vot = recdes.data + header_size;
  for (int i = 0; i <= n_variables; i++)
    {
      const int value_count = i < (int) placeholder_oids.size () ? i : (int) placeholder_oids.size ();
      int offset = vot_bytes + value_count * OR_OOS_INLINE_SIZE;
      if (i < (int) placeholder_oids.size ())
	{
	  offset |= OR_VAR_BIT_OOS;
	}
      if (i == n_variables)
	{
	  offset |= OR_VAR_BIT_LAST_ELEMENT;
	}
      if (offset_size == OR_INT_SIZE)
	{
	  OR_PUT_INT (vot + i * OR_INT_SIZE, offset);
	}
      else
	{
	  OR_PUT_SHORT (vot + i * OR_SHORT_SIZE, offset);
	}
    }

  char *inline_data = vot + vot_bytes;
  for (std::size_t i = 0; i < placeholder_oids.size (); i++)
    {
      OR_PUT_OID (inline_data + i * OR_OOS_INLINE_SIZE, &placeholder_oids[i]);
      INT64 length = 1000 + (INT64) i;
      OR_PUT_BIGINT (inline_data + i * OR_OOS_INLINE_SIZE + OR_OID_SIZE, &length);
      /* the master's identity stamp, meaningless on the slave; the fixup must replace it */
      INT64 master_identity_stamp = oos_pack_identity_stamp (MASTER_PLACEHOLDER_STAMP);
      OR_PUT_BIGINT (inline_data + i * OR_OOS_INLINE_SIZE + OR_OID_SIZE + OR_BIGINT_SIZE, &master_identity_stamp);
    }
  return NO_ERROR;
}

/* An exact-size copy of the first LENGTH bytes of a record. On Linux the copy ends where a PROT_NONE page begins, so
 * a read past the record faults even without a sanitizer. */
class guarded_record_copy
{
  public:
    guarded_record_copy (const char *bytes, int length)
    {
      char *data = NULL;
#if defined(LINUX)
      m_page_size = (size_t) sysconf (_SC_PAGESIZE);
      m_mapping = mmap (nullptr, 2 * m_page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (m_mapping == MAP_FAILED)
	{
	  m_mapping = nullptr;
	  return;
	}
      if (length < 0 || (size_t) length > m_page_size
	  || mprotect ((char *) m_mapping + m_page_size, m_page_size, PROT_NONE) != 0)
	{
	  return;
	}
      data = (char *) m_mapping + m_page_size - length;
#else
      m_bytes.assign (bytes, bytes + length);
      data = m_bytes.data ();
#endif
      std::memcpy (data, bytes, length);
      m_recdes.type = REC_HOME;
      m_recdes.data = data;
      m_recdes.length = m_recdes.area_size = length;
    }

    ~guarded_record_copy ()
    {
#if defined(LINUX)
      if (m_mapping != nullptr)
	{
	  munmap (m_mapping, 2 * m_page_size);
	}
#endif
    }

    guarded_record_copy (const guarded_record_copy &) = delete;
    guarded_record_copy &operator= (const guarded_record_copy &) = delete;

    bool ok () const
    {
      return m_recdes.data != NULL;
    }

    RECDES &recdes ()
    {
      return m_recdes;
    }

    std::string bytes () const
    {
      return std::string (m_recdes.data, m_recdes.length);
    }

  private:
    RECDES m_recdes = RECDES_INITIALIZER;
#if defined(LINUX)
    void *m_mapping = nullptr;
    size_t m_page_size = 0;
#else
    std::vector<char> m_bytes;
#endif
};

static int
get_class_variable_count (const OID &class_oid)
{
  HEAP_CACHE_ATTRINFO attr_info;
  int error = heap_attrinfo_start (thread_p, &class_oid, -1, NULL, &attr_info);
  if (error != NO_ERROR)
    {
      return -1;
    }
  const int n_variables = attr_info.last_classrepr->n_variable;
  heap_attrinfo_end (thread_p, &attr_info);
  return n_variables;
}

static OID
read_replicated_heap_oos_oid (RECDES &recdes, int n_variables, int index, int offset_size = OR_SHORT_SIZE)
{
  const int header_size = OR_MVCC_REP_SIZE + OR_CHN_SIZE;
  const int vot_bytes = OR_VAR_TABLE_SIZE_INTERNAL (n_variables, offset_size);
  OID oid = OID_INITIALIZER;
  OR_GET_OID (recdes.data + header_size + vot_bytes + index * OR_OOS_INLINE_SIZE, &oid);
  return oid;
}

static LOG_LSA
read_replicated_heap_oos_identity_stamp (RECDES &recdes, int n_variables, int index, int offset_size = OR_SHORT_SIZE)
{
  const int header_size = OR_MVCC_REP_SIZE + OR_CHN_SIZE;
  const int vot_bytes = OR_VAR_TABLE_SIZE_INTERNAL (n_variables, offset_size);
  INT64 packed = 0;
  OR_GET_BIGINT (recdes.data + header_size + vot_bytes + index * OR_OOS_INLINE_SIZE + OR_OID_SIZE + OR_BIGINT_SIZE,
		 &packed);
  return oos_unpack_identity_stamp (packed);
}

static INT64
read_replicated_heap_oos_length (RECDES &recdes, int n_variables, int index, int offset_size = OR_SHORT_SIZE)
{
  const int header_size = OR_MVCC_REP_SIZE + OR_CHN_SIZE;
  const int vot_bytes = OR_VAR_TABLE_SIZE_INTERNAL (n_variables, offset_size);
  INT64 length = 0;
  OR_GET_BIGINT (recdes.data + header_size + vot_bytes + index * OR_OOS_INLINE_SIZE + OR_OID_SIZE, &length);
  return length;
}

static char *
replicated_heap_oos_stub (RECDES &recdes, int n_variables, int index)
{
  const int header_size = OR_MVCC_REP_SIZE + OR_CHN_SIZE;
  const int vot_bytes = OR_VAR_TABLE_SIZE_INTERNAL (n_variables, OR_SHORT_SIZE);
  return recdes.data + header_size + vot_bytes + index * OR_OOS_INLINE_SIZE;
}

/* A previous version of the row as this replica stores it: its own head OIDs and stamps, in the class's current
 * representation, which the fixup reads to find a reused column. */
static int
build_replica_previous_version (const OID &class_oid, const std::vector<OID> &replica_oids,
				const std::vector<LOG_LSA> &replica_stamps, RECDES &recdes)
{
  HEAP_CACHE_ATTRINFO attr_info;
  int error = heap_attrinfo_start (thread_p, &class_oid, -1, NULL, &attr_info);
  if (error != NO_ERROR)
    {
      return error;
    }
  const int repr_id = attr_info.last_classrepr->id;
  const int n_variables = attr_info.last_classrepr->n_variable;
  heap_attrinfo_end (thread_p, &attr_info);

  error = build_replicated_heap_recdes (class_oid, replica_oids, recdes);
  if (error != NO_ERROR)
    {
      return error;
    }
  for (std::size_t i = 0; i < replica_stamps.size (); i++)
    {
      INT64 packed = oos_pack_identity_stamp (replica_stamps[i]);
      OR_PUT_BIGINT (replicated_heap_oos_stub (recdes, n_variables, (int) i) + OR_OID_SIZE + OR_BIGINT_SIZE, &packed);
    }
  return or_set_rep_id (&recdes, repr_id);
}

/* The published pair must name a chunk that really carries that stamp (CBRD-26950). */
static void
expect_published_pair_matches_storage (std::size_t index, const OID &expected_oid)
{
  ASSERT_LT (index, thread_p->oos_oids.size ());
  EXPECT_TRUE (OID_EQ (&thread_p->oos_oids[index].oid, &expected_oid)) << "published entry " << index;
  LOG_LSA stored = NULL_LSA;
  ASSERT_EQ (oos_get_identity_stamp (thread_p, expected_oid, &stored), NO_ERROR) << "published entry " << index;
  EXPECT_TRUE (LSA_EQ (&thread_p->oos_oids[index].identity_stamp, &stored)) << "published entry " << index;
}

static int
build_oos_replication_recdes (const std::string &payload, RECDES &recdes)
{
  const int total_size = OOS_RECORD_HEADER_SIZE + (int) payload.size ();
  int error = recdes_allocate_data_area (&recdes, total_size);
  if (error != NO_ERROR)
    {
      return error;
    }

  recdes.type = REC_HOME;
  recdes.length = total_size;
  const OOS_RECORD_HEADER header { (int) payload.size (), 0, OID_INITIALIZER, NULL_LSA, NULL_LSA };
  std::memcpy (recdes.data, &header, OOS_RECORD_HEADER_SIZE);
  std::memcpy (recdes.data + OOS_RECORD_HEADER_SIZE, payload.data (), payload.size ());
  return NO_ERROR;
}

class replication_tracking_guard
{
  public:
    replication_tracking_guard ()
      : m_old_ha_mode (prm_get_integer_value (PRM_ID_HA_MODE))
      , m_old_ha_state (css_ha_server_state ())
      , m_error (NO_ERROR)
    {
      prm_set_integer_value (PRM_ID_HA_MODE, HA_MODE_FAIL_BACK);
      m_error = css_change_ha_server_state (thread_p, HA_SERVER_STATE_ACTIVE, true, 0, true);
      er_clear ();
    }

    ~replication_tracking_guard ()
    {
      (void) css_change_ha_server_state (thread_p, m_old_ha_state, true, 0, true);
      prm_set_integer_value (PRM_ID_HA_SERVER_STATE, m_old_ha_state);
      prm_set_integer_value (PRM_ID_HA_MODE, m_old_ha_mode);
      er_clear ();
    }

    int error () const
    {
      return m_error;
    }

  private:
    int m_old_ha_mode;
    HA_SERVER_STATE m_old_ha_state;
    int m_error;
};

// ============================================================================
// TC: OOS owner descriptor and online file-tracker protection (CBRD-27038)
// ============================================================================
TEST (OosServerTest, OosOwnerDescriptorSupportsDiagnosticsAndProtectedIteration)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));

  HFID hfid;
  HFID_SET_NULL (&hfid);
  ASSERT_EQ (xheap_create (thread_p, &hfid, &class_oid, false), NO_ERROR);
  scope_exit destroy_heap ([&] () noexcept
  {
    if (!HFID_IS_NULL (&hfid))
      {
	(void) xheap_destroy (thread_p, &hfid, &class_oid);
	(void) xtran_server_commit (thread_p, false);
      }
  });

  VFID oos_vfid;
  VFID_SET_NULL (&oos_vfid);
  ASSERT_TRUE (heap_oos_find_vfid (thread_p, &hfid, &oos_vfid, true));
  ASSERT_FALSE (VFID_ISNULL (&oos_vfid));

  FILE_DESCRIPTORS descriptor;
  ASSERT_EQ (file_descriptor_get (thread_p, &oos_vfid, &descriptor), NO_ERROR);
  EXPECT_TRUE (HFID_EQ (&descriptor.heap_oos.hfid, &hfid));
  EXPECT_TRUE (OID_EQ (&descriptor.heap_oos.class_oid, &class_oid));

  FILE *dump_fp = tmpfile ();
  ASSERT_NE (dump_fp, nullptr);
  scope_exit close_dump ([&] () noexcept
  {
    fclose (dump_fp);
  });
  ASSERT_EQ (xfile_tracker_dump_file_list (thread_p, dump_fp, false), NO_ERROR);
  rewind (dump_fp);

  std::string dump_output;
  char line[1024];
  while (fgets (line, sizeof (line), dump_fp) != nullptr)
    {
      dump_output += line;
    }

  char expected_owner[256];
  snprintf (expected_owner, sizeof (expected_owner),
	    "CLASS_OID: %5d|%10d|%5d (_db_user), OOS for HFID: %10d|%5d|%10d", class_oid.volid,
	    class_oid.pageid, class_oid.slotid, hfid.hpgid, hfid.vfid.volid, hfid.vfid.fileid);
  EXPECT_NE (dump_output.find (expected_owner), std::string::npos);

  VFID iter_vfid;
  VFID_SET_NULL (&iter_vfid);
  OID locked_class_oid;
  OID_SET_NULL (&locked_class_oid);
  bool found_oos_vfid = false;
  bool schema_modification_was_blocked = false;
  const int checkdb_tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  int ddl_tran_index = NULL_TRAN_INDEX;
  scope_exit release_ddl_transaction ([&] () noexcept
  {
    if (ddl_tran_index != NULL_TRAN_INDEX)
      {
	LOG_SET_CURRENT_TRAN_INDEX (thread_p, ddl_tran_index);
	(void) log_abort (thread_p, ddl_tran_index);
	logtb_release_tran_index (thread_p, ddl_tran_index);
	LOG_SET_CURRENT_TRAN_INDEX (thread_p, checkdb_tran_index);
      }
  });

  while (true)
    {
      ASSERT_EQ (file_tracker_interruptable_iterate (thread_p, FILE_OOS, &iter_vfid, &locked_class_oid), NO_ERROR);
      if (VFID_ISNULL (&iter_vfid))
	{
	  break;
	}
      EXPECT_FALSE (OID_ISNULL (&locked_class_oid));
      if (VFID_EQ (&iter_vfid, &oos_vfid))
	{
	  EXPECT_TRUE (OID_EQ (&locked_class_oid, &class_oid));
	  found_oos_vfid = true;

	  TRAN_STATE ddl_tran_state;
	  ddl_tran_index = logtb_assign_tran_index (thread_p, NULL_TRANID, TRAN_ACTIVE, NULL, &ddl_tran_state,
			   TRAN_LOCK_INFINITE_WAIT, TRAN_READ_COMMITTED);
	  ASSERT_NE (ddl_tran_index, NULL_TRAN_INDEX);
	  ASSERT_NE (lock_object (thread_p, &class_oid, oid_Root_class_oid, SCH_M_LOCK, LK_COND_LOCK), LK_GRANTED);
	  schema_modification_was_blocked = true;
	  er_clear ();
	  LOG_SET_CURRENT_TRAN_INDEX (thread_p, checkdb_tran_index);
	}
    }
  EXPECT_TRUE (found_oos_vfid);
  EXPECT_TRUE (schema_modification_was_blocked);
  EXPECT_TRUE (VFID_ISNULL (&iter_vfid));
  EXPECT_TRUE (OID_ISNULL (&locked_class_oid));

  ASSERT_NE (ddl_tran_index, NULL_TRAN_INDEX);
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, ddl_tran_index);
  ASSERT_EQ (lock_object (thread_p, &class_oid, oid_Root_class_oid, SCH_M_LOCK, LK_COND_LOCK), LK_GRANTED);
  lock_unlock_object (thread_p, &class_oid, oid_Root_class_oid, SCH_M_LOCK, true);
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, checkdb_tran_index);

  EXPECT_EQ (file_tracker_check (thread_p), DISK_VALID);
}

// ============================================================================
// TC: OOS insert publication-state lifetime (CBRD-27006)
// ============================================================================
TEST (OosServerTest, OosPublicationBeginClearsOidAndLsaTogether)
{
  const OID stale_oid = make_test_oid (1, 987654, 23);
  const LOG_LSA stale_lsa { 876543, 123 };
  seed_oos_insert_publication_state (stale_oid, stale_lsa);

  ASSERT_EQ (heap_oos_begin_insert_publication (thread_p), S_SUCCESS);
  assert_oos_insert_publication_state_empty ();
}

TEST (OosServerTest, OosPublicationBeginMissingTdesLeavesBothSidesUntouched)
{
  const OID stale_oid = make_test_oid (1, 987655, 24);
  const LOG_LSA stale_lsa { 876544, 124 };
  seed_oos_insert_publication_state (stale_oid, stale_lsa);

  const int saved_tran_index = thread_p->tran_index;
  scope_exit restore_tran_index ([&] () noexcept
  {
    thread_p->tran_index = saved_tran_index;
  });

  thread_p->tran_index = NULL_TRAN_INDEX;
  er_clear ();
  const SCAN_CODE result = heap_oos_begin_insert_publication (thread_p);
  const int error = er_errid ();
  thread_p->tran_index = saved_tran_index;
  restore_tran_index.release ();

  EXPECT_EQ (result, S_ERROR);
  EXPECT_EQ (error, ER_LOG_UNKNOWN_TRANINDEX);
  assert_oos_insert_publication_state (stale_oid, stale_lsa);
  er_clear ();
}

TEST (OosServerTest, OosLogicalPreparationFailureSeesCleanPublicationState)
{
  const OID stale_oid = make_test_oid (1, 987656, 25);
  const LOG_LSA stale_lsa { 876545, 125 };
  seed_oos_insert_publication_state (stale_oid, stale_lsa);

  bridge_heap_attrinfo_fail_after_oos_publication_reset_once ();
  scope_exit disarm ([&] () noexcept
  {
    bridge_heap_attrinfo_disarm_publication_reset_failure ();
  });

  OID invalid_class_oid = make_test_oid (1, 999999, 1);
  EXPECT_EQ (bridge_heap_attrinfo_insert_to_oos (thread_p, &invalid_class_oid), S_ERROR);
  assert_oos_insert_publication_state_empty ();
  er_clear ();
}

TEST (OosServerTest, OosClassLookupFailureSeesCleanPublicationState)
{
  const OID stale_oid = make_test_oid (1, 987657, 26);
  const LOG_LSA stale_lsa { 876546, 126 };
  seed_oos_insert_publication_state (stale_oid, stale_lsa);

  OID invalid_class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&invalid_class_oid));
  invalid_class_oid.slotid = SHRT_MAX;
  EXPECT_EQ (bridge_heap_attrinfo_insert_to_oos (thread_p, &invalid_class_oid), S_ERROR);
  assert_oos_insert_publication_state_empty ();
  er_clear ();
}

TEST (OosServerTest, OosVfidLookupFailureSeesCleanPublicationState)
{
  const OID stale_oid = make_test_oid (1, 987658, 27);
  const LOG_LSA stale_lsa { 876547, 127 };
  seed_oos_insert_publication_state (stale_oid, stale_lsa);

  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));
  heap_oos_test_fail_before_vfid_lookup_once ();
  scope_exit disarm ([&] () noexcept
  {
    heap_oos_test_disarm_fail_before_vfid_lookup ();
  });

  EXPECT_EQ (bridge_heap_attrinfo_insert_to_oos (thread_p, &class_oid), S_ERROR);
  EXPECT_EQ (er_errid (), ER_GENERIC_ERROR);
  assert_oos_insert_publication_state_empty ();
  er_clear ();
}

TEST (OosServerTest, OosInsertManyPartialPublicationFailureClearsBothSides)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  LOG_LSA topop_lsa;
  ASSERT_EQ (xtran_server_start_topop (thread_p, &topop_lsa), NO_ERROR);
  scope_exit abort_topop ([&] () noexcept
  {
    (void) xtran_server_end_topop (thread_p, LOG_RESULT_TOPOP_ABORT, &topop_lsa);
  });

  const int max_chunk_size = bridge_oos_get_max_chunk_size_within_page ();
  std::vector<std::string> payloads =
  {
    make_filled_payload (1000, 'p'),
    make_filled_payload (max_chunk_size + 100, 'q')
  };
  std::vector<OID> oids;
  std::vector<oos_insert_request> requests;
  build_insert_requests (payloads, oids, requests);
  clear_oos_insert_publication_state_for_test ();

  oos_test_fail_insert_many_after_publications (1);
  scope_exit disarm ([&] () noexcept
  {
    oos_test_disarm_insert_publication_failures ();
  });

  EXPECT_EQ (oos_insert_many (thread_p, oos_vfid,
			      cubbase::span<oos_insert_request> (requests.data (), requests.size ())), ER_GENERIC_ERROR);
  assert_oos_insert_publication_state_empty ();
  er_clear ();
}

TEST (OosServerTest, OosInsertManyPublicationAllocationFailureIsConvertedAndCleared)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  LOG_LSA topop_lsa;
  ASSERT_EQ (xtran_server_start_topop (thread_p, &topop_lsa), NO_ERROR);
  scope_exit abort_topop ([&] () noexcept
  {
    (void) xtran_server_end_topop (thread_p, LOG_RESULT_TOPOP_ABORT, &topop_lsa);
  });

  std::vector<std::string> payloads = { make_filled_payload (1000, 'a') };
  std::vector<OID> oids;
  std::vector<oos_insert_request> requests;
  build_insert_requests (payloads, oids, requests);
  clear_oos_insert_publication_state_for_test ();

  oos_test_throw_bad_alloc_on_next_oid_publication ();
  scope_exit disarm ([&] () noexcept
  {
    oos_test_disarm_insert_publication_failures ();
  });

  EXPECT_EQ (oos_insert_many (thread_p, oos_vfid,
			      cubbase::span<oos_insert_request> (requests.data (), requests.size ())),
	     ER_OUT_OF_VIRTUAL_MEMORY);
  EXPECT_EQ (er_errid (), ER_OUT_OF_VIRTUAL_MEMORY);
  assert_oos_insert_publication_state_empty ();
  er_clear ();
}

TEST (OosServerTest, OosInsertManyValidationFailureDoesNotClaimPublicationStart)
{
  const OID stale_oid = make_test_oid (1, 987659, 28);
  const LOG_LSA stale_lsa { 876548, 128 };
  seed_oos_insert_publication_state (stale_oid, stale_lsa);

  OID output_oid = OID_INITIALIZER;
  VFID invalid_vfid = VFID_INITIALIZER;
  oos_insert_request invalid_request = { oos_buffer (nullptr, 0), &output_oid, nullptr };
  EXPECT_EQ (oos_insert_many (thread_p, invalid_vfid,
			      cubbase::span<oos_insert_request> (&invalid_request, 1)), ER_GENERIC_ERROR);
  assert_oos_insert_publication_state (stale_oid, stale_lsa);
  er_clear ();
}

TEST (OosServerTest, OosSuccessfulPublicationWithoutReplicationTrackingKeepsOidOnly)
{
  ASSERT_FALSE (log_does_allow_replication ());
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  std::vector<std::string> payloads =
  {
    make_filled_payload (900, 'x'),
    make_filled_payload (1000, 'y')
  };
  std::vector<OID> oids;
  std::vector<oos_insert_request> requests;
  build_insert_requests (payloads, oids, requests);
  clear_oos_insert_publication_state_for_test ();

  ASSERT_EQ (oos_insert_many (thread_p, oos_vfid,
			      cubbase::span<oos_insert_request> (requests.data (), requests.size ())), NO_ERROR);
  LOG_TDES *tdes = get_current_tdes ();
  ASSERT_NE (tdes, nullptr);
  ASSERT_EQ (thread_p->oos_oids.size (), 2U);
  expect_published_pair_matches_storage (0, oids[0]);
  expect_published_pair_matches_storage (1, oids[1]);
  EXPECT_TRUE (tdes->oos_insert_lsa_queue.is_empty ());
}

TEST (OosServerTest, OosTrackedSingleChunkBatchKeepsPairedPublication)
{
  replication_tracking_guard tracking;
  ASSERT_EQ (tracking.error (), NO_ERROR);
  ASSERT_TRUE (log_does_allow_replication ());

  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);
  std::vector<std::string> payloads =
  {
    make_filled_payload (900, 'i'),
    make_filled_payload (1000, 'j')
  };
  std::vector<OID> oids;
  std::vector<oos_insert_request> requests;
  build_insert_requests (payloads, oids, requests);
  clear_oos_insert_publication_state_for_test ();

  ASSERT_EQ (oos_insert_many (thread_p, oos_vfid,
			      cubbase::span<oos_insert_request> (requests.data (), requests.size ())), NO_ERROR);
  LOG_TDES *tdes = get_current_tdes ();
  ASSERT_NE (tdes, nullptr);
  ASSERT_EQ (thread_p->oos_oids.size (), 2U);
  expect_published_pair_matches_storage (0, oids[0]);
  expect_published_pair_matches_storage (1, oids[1]);
  EXPECT_EQ (tdes->oos_insert_lsa_queue.size (), 2U);
  EXPECT_FALSE (LSA_ISNULL (&tdes->oos_insert_lsa_queue.front ()));
}

TEST (OosServerTest, OosTrackedMixedBatchPreservesDummyAndHeadPairing)
{
  replication_tracking_guard tracking;
  ASSERT_EQ (tracking.error (), NO_ERROR);
  ASSERT_TRUE (log_does_allow_replication ());

  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);
  const int max_chunk_size = bridge_oos_get_max_chunk_size_within_page ();
  std::vector<std::string> payloads =
  {
    make_filled_payload (900, 'k'),
    make_filled_payload (max_chunk_size + 100, 'l'),
    make_filled_payload (1000, 'm')
  };
  std::vector<OID> oids;
  std::vector<oos_insert_request> requests;
  build_insert_requests (payloads, oids, requests);
  clear_oos_insert_publication_state_for_test ();

  ASSERT_EQ (oos_insert_many (thread_p, oos_vfid,
			      cubbase::span<oos_insert_request> (requests.data (), requests.size ())), NO_ERROR);
  LOG_TDES *tdes = get_current_tdes ();
  ASSERT_NE (tdes, nullptr);
  ASSERT_EQ (thread_p->oos_oids.size (), 4U);
  expect_published_pair_matches_storage (0, oids[0]);
  /* the multi-page chain boundary marker is a NULL OID with a NULL stamp */
  EXPECT_TRUE (OID_ISNULL (&thread_p->oos_oids[1].oid));
  EXPECT_TRUE (LSA_ISNULL (&thread_p->oos_oids[1].identity_stamp));
  expect_published_pair_matches_storage (2, oids[1]);
  expect_published_pair_matches_storage (3, oids[2]);
  EXPECT_EQ (tdes->oos_insert_lsa_queue.size (), 4U);
  EXPECT_FALSE (LSA_ISNULL (&tdes->oos_insert_lsa_queue.front ()));
}

TEST (OosServerTest, ReplicaOosItemsAccumulateAndFixupConsumesInOrder)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));

  LOG_LSA topop_lsa;
  ASSERT_EQ (xtran_server_start_topop (thread_p, &topop_lsa), NO_ERROR);
  scope_exit abort_topop ([&] () noexcept
  {
    (void) xtran_server_end_topop (thread_p, LOG_RESULT_TOPOP_ABORT, &topop_lsa);
  });

  RECDES oos_recdes1 = RECDES_INITIALIZER;
  RECDES oos_recdes2 = RECDES_INITIALIZER;
  ASSERT_EQ (build_oos_replication_recdes (make_filled_payload (1000, 'r'), oos_recdes1), NO_ERROR);
  ASSERT_EQ (build_oos_replication_recdes (make_filled_payload (1100, 's'), oos_recdes2), NO_ERROR);
  scope_exit free_oos_recdes ([&] () noexcept
  {
    recdes_free_data_area (&oos_recdes1);
    recdes_free_data_area (&oos_recdes2);
  });

  clear_oos_insert_publication_state_for_test ();
  OID mutable_class_oid = class_oid;
  ASSERT_EQ (locator_oos_insert_force (thread_p, &mutable_class_oid, &oos_recdes1, LC_FLUSH_INSERT_OOS, NULL_ATTRID),
	     NO_ERROR);
  ASSERT_EQ (locator_oos_insert_force (thread_p, &mutable_class_oid, &oos_recdes2, LC_FLUSH_INSERT_OOS, NULL_ATTRID),
	     NO_ERROR);
  ASSERT_EQ (thread_p->oos_oids.size (), 2U);
  const OID slave_oid1 = thread_p->oos_oids[0].oid;
  const OID slave_oid2 = thread_p->oos_oids[1].oid;
  const LOG_LSA slave_stamp1 = thread_p->oos_oids[0].identity_stamp;
  const LOG_LSA slave_stamp2 = thread_p->oos_oids[1].identity_stamp;
  /* the published stamps are the ones the slave's own inserts stored (CBRD-26950) */
  expect_published_pair_matches_storage (0, slave_oid1);
  expect_published_pair_matches_storage (1, slave_oid2);

  const OID placeholder1 = make_test_oid (2, 765431, 31);
  const OID placeholder2 = make_test_oid (2, 765432, 32);
  RECDES heap_recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { placeholder1, placeholder2 }, heap_recdes), NO_ERROR);
  scope_exit free_heap_recdes ([&] () noexcept
  {
    recdes_free_data_area (&heap_recdes);
  });

  ASSERT_EQ (bridge_locator_fixup_oos_oids_in_recdes (thread_p, &class_oid, &heap_recdes, nullptr), NO_ERROR);
  const int n_variables = get_class_variable_count (class_oid);
  ASSERT_GE (n_variables, 2);
  const OID fixed_oid1 = read_replicated_heap_oos_oid (heap_recdes, n_variables, 0);
  const OID fixed_oid2 = read_replicated_heap_oos_oid (heap_recdes, n_variables, 1);
  EXPECT_TRUE (OID_EQ (&fixed_oid1, &slave_oid1));
  EXPECT_TRUE (OID_EQ (&fixed_oid2, &slave_oid2));

  /* the fixup rewrites the stub's identity stamp to the locally issued one, not the master's, and
   * does so from the published pairs alone */
  const LOG_LSA fixed_stamp1 = read_replicated_heap_oos_identity_stamp (heap_recdes, n_variables, 0);
  const LOG_LSA fixed_stamp2 = read_replicated_heap_oos_identity_stamp (heap_recdes, n_variables, 1);
  EXPECT_TRUE (LSA_EQ (&fixed_stamp1, &slave_stamp1));
  EXPECT_TRUE (LSA_EQ (&fixed_stamp2, &slave_stamp2));
  EXPECT_FALSE (LSA_EQ (&fixed_stamp1, &MASTER_PLACEHOLDER_STAMP));
  EXPECT_FALSE (LSA_EQ (&fixed_stamp2, &MASTER_PLACEHOLDER_STAMP));

  /* the 8-byte full length between the OID and the stamp stays as the master wrote it */
  EXPECT_EQ (read_replicated_heap_oos_length (heap_recdes, n_variables, 0), 1000);
  EXPECT_EQ (read_replicated_heap_oos_length (heap_recdes, n_variables, 1), 1001);

  /* the rewritten stubs now read back as live chain references through the extractor */
  OOS_REF_VECTOR refs;
  ASSERT_EQ (heap_recdes_get_oos_refs (&heap_recdes, refs), NO_ERROR);
  ASSERT_EQ (refs.size (), 2U);
  EXPECT_TRUE (OID_EQ (&refs[0].head_oid, &slave_oid1));
  EXPECT_TRUE (LSA_EQ (&refs[0].identity_stamp, &slave_stamp1));
  EXPECT_TRUE (OID_EQ (&refs[1].head_oid, &slave_oid2));
  EXPECT_TRUE (LSA_EQ (&refs[1].identity_stamp, &slave_stamp2));
}

TEST (OosServerTest, ReplicaFixupRejectsTruncatedStub)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));
  thread_p->oos_oids = { { make_test_oid (1, 765440, 40), NULL_LSA } };

  const OID placeholder = make_test_oid (2, 765441, 41);
  RECDES recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { placeholder }, recdes), NO_ERROR);
  scope_exit free_recdes ([&] () noexcept
  {
    recdes_free_data_area (&recdes);
  });

  /* cut the record short so the stub no longer fits; the fixup must reject rather than write past it */
  recdes.length -= OR_BIGINT_SIZE;
  EXPECT_EQ (bridge_locator_fixup_oos_oids_in_recdes (thread_p, &class_oid, &recdes, nullptr), ER_HA_GENERIC_ERROR);
  EXPECT_EQ (er_errid (), ER_HA_GENERIC_ERROR);
  er_clear ();
}

TEST (OosServerTest, ReplicaFixupRejectsShortFieldBeforeAnotherAttribute)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));
  const OID placeholder = make_test_oid (2, 765441, 41);
  RECDES recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { placeholder, placeholder }, recdes), NO_ERROR);
  scope_exit free_recdes ([&] () noexcept
  {
    recdes_free_data_area (&recdes);
  });

  /* The record has enough bytes, but the first field contains only the old 16-byte stub.
   * The following ordinary attribute must not be mistaken for the missing identity stamp. */
  const int n_variables = get_class_variable_count (class_oid);
  ASSERT_GE (n_variables, 2);
  const int vot_bytes = OR_VAR_TABLE_SIZE_INTERNAL (n_variables, OR_SHORT_SIZE);
  char *vot = recdes.data + OR_MVCC_REP_SIZE + OR_CHN_SIZE;
  OR_PUT_SHORT (vot + OR_SHORT_SIZE, vot_bytes + 16);
  char *next_attribute = vot + vot_bytes + 16;
  const std::string sentinel (next_attribute, 8);
  const std::string before (recdes.data, recdes.length);
  thread_p->oos_oids = { { make_test_oid (1, 765440, 40), LOG_LSA (12, 34) } };

  EXPECT_EQ (bridge_locator_fixup_oos_oids_in_recdes (thread_p, &class_oid, &recdes, nullptr), ER_HA_GENERIC_ERROR);
  EXPECT_EQ (std::string (next_attribute, 8), sentinel);
  /* nothing is written before the field is rejected */
  EXPECT_EQ (std::string (recdes.data, recdes.length), before);
  EXPECT_EQ (er_errid (), ER_HA_GENERIC_ERROR);
  er_clear ();
}

/* Applies the replica fixup to the first LENGTH bytes of BUILT, cut inside its variable offset table. The fixup must
 * reject the record before either entry bounding a column is read past it (CBRD-27874): the error names the table,
 * not the stub, and nothing is written. The copy ends at a guard page, so a read past the record faults. */
static void
expect_replica_fixup_rejects_truncated_vot (const OID &class_oid, const RECDES &built, int length)
{
  SCOPED_TRACE (::testing::Message () << "length " << length);
  guarded_record_copy copy (built.data, length);
  ASSERT_TRUE (copy.ok ());
  const std::string before = copy.bytes ();
  thread_p->oos_oids = { { make_test_oid (1, 765443, 43), LOG_LSA (12, 34) } };

  EXPECT_EQ (bridge_locator_fixup_oos_oids_in_recdes (thread_p, &class_oid, &copy.recdes (), nullptr),
	     ER_HA_GENERIC_ERROR);
  EXPECT_EQ (er_errid (), ER_HA_GENERIC_ERROR);
  EXPECT_NE (std::string (er_msg ()).find ("malformed variable offset table"), std::string::npos) << er_msg ();
  EXPECT_EQ (copy.bytes (), before);
  er_clear ();
  thread_p->oos_oids.clear ();
}

/* A replicated record cut inside its 2-byte variable offset table is rejected (CBRD-27874). */
TEST (OosServerTest, ReplicaFixupRejectsTruncatedVariableOffsetTable)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));
  const OID placeholder = make_test_oid (2, 765442, 42);
  RECDES built = RECDES_INITIALIZER;
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { placeholder }, built), NO_ERROR);
  scope_exit free_built ([&] () noexcept
  {
    recdes_free_data_area (&built);
  });

  const int header_size = OR_MVCC_REP_SIZE + OR_CHN_SIZE;
  /* only the first entry of the table is left (the entry ending the first column is past the record), no entry is
   * left, or only the representation word is */
  const std::vector<int> lengths = { header_size + OR_SHORT_SIZE, header_size, OR_MVCC_REP_SIZE };
  for (const int length : lengths)
    {
      expect_replica_fixup_rejects_truncated_vot (class_oid, built, length);
    }
}

/* The fixup reads a 4-byte variable offset table through the same checked accessor (CBRD-27874). Before, it rejected
 * such a record with assert_release and ER_FAILED. Now it rewrites each stub's OID and identity stamp and keeps the
 * full length, and it rejects a record cut inside the table. */
TEST (OosServerTest, ReplicaFixupHandlesFourByteVariableOffsetTable)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));
  const int n_variables = get_class_variable_count (class_oid);
  ASSERT_GE (n_variables, 2);
  RECDES recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { make_test_oid (2, 765445, 45), make_test_oid (2, 765446, 46) },
	     recdes, OR_INT_SIZE), NO_ERROR);
  scope_exit free_recdes ([&] () noexcept
  {
    recdes_free_data_area (&recdes);
  });
  ASSERT_EQ (OR_GET_OFFSET_SIZE (recdes.data), OR_INT_SIZE);

  const int header_size = OR_MVCC_REP_SIZE + OR_CHN_SIZE;
  /* the first entry and half of the second one are left; checked before the well-formed record is rewritten */
  const std::vector<int> lengths = { header_size + OR_INT_SIZE + OR_SHORT_SIZE, header_size + OR_INT_SIZE };
  for (const int length : lengths)
    {
      expect_replica_fixup_rejects_truncated_vot (class_oid, recdes, length);
    }

  /* the slave's OOS storage is never read, so the published pairs need not name live chains */
  const OID slave_oid1 = make_test_oid (1, 765447, 47);
  const OID slave_oid2 = make_test_oid (1, 765448, 48);
  const LOG_LSA slave_stamp1 (765449, 1);
  const LOG_LSA slave_stamp2 (765449, 2);
  thread_p->oos_oids = { { slave_oid1, slave_stamp1 }, { slave_oid2, slave_stamp2 } };
  scope_exit clear_oos_oids ([&] () noexcept
  {
    thread_p->oos_oids.clear ();
  });

  ASSERT_EQ (bridge_locator_fixup_oos_oids_in_recdes (thread_p, &class_oid, &recdes, nullptr), NO_ERROR);
  const OID fixed_oid1 = read_replicated_heap_oos_oid (recdes, n_variables, 0, OR_INT_SIZE);
  const OID fixed_oid2 = read_replicated_heap_oos_oid (recdes, n_variables, 1, OR_INT_SIZE);
  EXPECT_TRUE (OID_EQ (&fixed_oid1, &slave_oid1));
  EXPECT_TRUE (OID_EQ (&fixed_oid2, &slave_oid2));
  const LOG_LSA fixed_stamp1 = read_replicated_heap_oos_identity_stamp (recdes, n_variables, 0, OR_INT_SIZE);
  const LOG_LSA fixed_stamp2 = read_replicated_heap_oos_identity_stamp (recdes, n_variables, 1, OR_INT_SIZE);
  EXPECT_TRUE (LSA_EQ (&fixed_stamp1, &slave_stamp1));
  EXPECT_TRUE (LSA_EQ (&fixed_stamp2, &slave_stamp2));
  EXPECT_EQ (read_replicated_heap_oos_length (recdes, n_variables, 0, OR_INT_SIZE), 1000);
  EXPECT_EQ (read_replicated_heap_oos_length (recdes, n_variables, 1, OR_INT_SIZE), 1001);

  /* the rewritten stubs read back as chain references through the extractor */
  OOS_REF_VECTOR refs;
  ASSERT_EQ (heap_recdes_get_oos_refs (&recdes, refs), NO_ERROR);
  ASSERT_EQ (refs.size (), 2U);
  EXPECT_TRUE (OID_EQ (&refs[0].head_oid, &slave_oid1));
  EXPECT_TRUE (LSA_EQ (&refs[0].identity_stamp, &slave_stamp1));
  EXPECT_TRUE (OID_EQ (&refs[1].head_oid, &slave_oid2));
  EXPECT_TRUE (LSA_EQ (&refs[1].identity_stamp, &slave_stamp2));
}

/* The midxkey size estimate reads the variable offset table only within the record (CBRD-27874). A well-formed
 * record keeps its result: the OOS length for an OOS column and 0 for a NULL one. A record cut inside the table
 * adds nothing, like a malformed stub. The result alone was 0 before the fix too, so each cut record ends at a
 * guard page: a read of a table entry past the record faults and fails the test. */
TEST (OosServerTest, MidxkeyOosExtraSizeChecksVariableOffsetTableBounds)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));
  const int n_variables = get_class_variable_count (class_oid);
  ASSERT_GE (n_variables, 2);
  const OID placeholder = make_test_oid (2, 765444, 44);
  RECDES built = RECDES_INITIALIZER;
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { placeholder }, built), NO_ERROR);
  scope_exit free_built ([&] () noexcept
  {
    recdes_free_data_area (&built);
  });

  OR_ATTRIBUTE oos_att {};
  oos_att.is_fixed = 0;
  oos_att.location = 0;
  OR_ATTRIBUTE null_att {};
  null_att.is_fixed = 0;
  null_att.location = 1;

  EXPECT_EQ (bridge_heap_midxkey_get_oos_extra_size (&built, &oos_att), 1000);
  EXPECT_EQ (bridge_heap_midxkey_get_oos_extra_size (&built, &null_att), 0);

  const int header_size = OR_MVCC_REP_SIZE + OR_CHN_SIZE;
  const std::vector<int> lengths = { header_size + OR_SHORT_SIZE, header_size, OR_MVCC_REP_SIZE };
  for (const int length : lengths)
    {
      guarded_record_copy copy (built.data, length);
      ASSERT_TRUE (copy.ok ()) << "length " << length;
      EXPECT_EQ (bridge_heap_midxkey_get_oos_extra_size (&copy.recdes (), &oos_att), 0) << "length " << length;
    }
  er_clear ();
}

/* Packs one replicated object the way locator_cl.c lays it out in a force area: the key and metadata lengths, the
 * packed key, the metadata, and the record image. Returns the object length. */
static int
pack_replication_payload (char *start, const DB_VALUE &key, const std::string &metadata, const RECDES &recdes)
{
  char *ptr = PTR_ALIGN (start + 2 * OR_INT_SIZE, MAX_ALIGNMENT);
  char *key_end = or_pack_mem_value (ptr, const_cast<DB_VALUE *> (&key), nullptr);
  const int key_length = CAST_BUFLEN (key_end - ptr);
  (void) or_pack_int (start, key_length);
  (void) or_pack_int (start + OR_INT_SIZE, (int) metadata.size ());
  ptr = PTR_ALIGN (key_end, INT_ALIGNMENT);
  std::memcpy (ptr, metadata.data (), metadata.size ());
  ptr += metadata.size ();
  std::memcpy (ptr, recdes.data, recdes.length);
  return CAST_BUFLEN (ptr + recdes.length - start);
}

/* The metadata a master writes for a row image of CLASS_OID: its RK digest and its layout digest, both computed from
 * the local latest representation, as if the master had the same definition. */
static std::string
local_row_metadata (const OID &class_oid)
{
  int cache_index = -1;
  OR_CLASSREP *representation = heap_classrepr_get (thread_p, &class_oid, NULL, NULL_REPRID, &cache_index);
  EXPECT_NE (representation, nullptr);
  if (representation == nullptr)
    {
      return std::string ();
    }
  scope_exit free_representation ([&] () noexcept
  {
    heap_classrepr_free_and_init (representation, &cache_index);
  });

  char digest[REPL_ROW_METADATA_SIZE];
  for (int i = 0; i < representation->n_indexes; i++)
    {
      if (or_is_replication_candidate_key (&representation->indexes[i]))
	{
	  EXPECT_EQ (repl_get_key_digest (&representation->indexes[i], digest), NO_ERROR);
	  EXPECT_EQ (repl_get_layout_digest (representation, digest + REPL_KEY_DIGEST_SIZE), NO_ERROR);
	  return std::string (digest, REPL_ROW_METADATA_SIZE);
	}
    }
  ADD_FAILURE () << "the test class has no replication key";
  return std::string ();
}

/* Lays out an OOS item and the heap row that follows it in AREA. */
static void
fill_oos_group_area (LC_COPYAREA *area, const OID &class_oid, const RECDES &oos_recdes, const RECDES &heap_recdes,
		     const std::string &row_metadata)
{
  DB_VALUE key;
  db_make_int (&key, 1);
  LC_COPYAREA_MANYOBJS *many = LC_MANYOBJS_PTR_IN_COPYAREA (area);
  memset (many, 0, sizeof (*many));
  many->num_objs = 2;
  LC_COPYAREA_ONEOBJ *oos_obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (many);
  LC_COPYAREA_ONEOBJ *row_obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (oos_obj);
  memset (oos_obj, 0, sizeof (*oos_obj));
  memset (row_obj, 0, sizeof (*row_obj));

  /* an OOS item carries only the RK digest; it is not checked on its own */
  oos_obj->operation = LC_FLUSH_INSERT_OOS;
  oos_obj->class_oid = class_oid;
  oos_obj->offset = 0;
  oos_obj->length = pack_replication_payload (area->mem, key, row_metadata.substr (0, REPL_KEY_DIGEST_SIZE),
		    oos_recdes);

  row_obj->operation = LC_FLUSH_INSERT;
  row_obj->class_oid = class_oid;
  row_obj->offset = DB_ALIGN (oos_obj->length, MAX_ALIGNMENT);
  row_obj->length = pack_replication_payload (area->mem + row_obj->offset, key, row_metadata, heap_recdes);
}

/* The error message the force loop put in the reply for its first refused object. */
static std::string
first_reply_error (LC_COPYAREA *reply)
{
  LC_COPYAREA_MANYOBJS *many = LC_MANYOBJS_PTR_IN_COPYAREA (reply);
  if (many->num_objs < 1)
    {
      return std::string ();
    }
  LC_COPYAREA_ONEOBJ *obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (many);
  DB_VALUE key;
  char *ptr = or_unpack_mem_value (reply->mem + obj->offset, &key);
  if (ptr == NULL)
    {
      return std::string ();
    }
  pr_clear_value (&key);
  int error = NO_ERROR;
  ptr = or_unpack_int (ptr, &error);
  char *message = NULL;
  (void) or_unpack_string_nocopy (ptr, &message);
  return message != NULL ? std::string (message) : std::string ();
}

/* Apply a force area as a standby server does: the server of these tests is active, and an active server refuses
 * replicated rows before it reads them (CBRD-28302). */
static int
repl_force_on_standby (LC_COPYAREA *area, LC_COPYAREA **reply)
{
  (void) css_change_ha_server_state (thread_p, HA_SERVER_STATE_STANDBY, true, 0, true);
  const int error = xlocator_repl_force (thread_p, area, reply);
  (void) css_change_ha_server_state (thread_p, HA_SERVER_STATE_ACTIVE, true, 0, true);
  return error;
}

/* The force-area contract keeps OOS items with their following heap row. A truncated
 * group must fail atomically, including when an OOS publication itself fails. */
TEST (OosServerTest, ReplicaIncompleteOosGroupRollsBackAndUnwinds)
{
  const OID class_oid = find_db_serial_class_oid ();
  const std::string row_metadata = local_row_metadata (class_oid);
  ASSERT_EQ (row_metadata.size (), (size_t) REPL_ROW_METADATA_SIZE);
  OOS_STATS_INFO before;
  ASSERT_EQ (xoos_get_stats_by_class_oid (thread_p, &class_oid, &before), NO_ERROR);
  const int original_depth = get_current_tdes ()->topops.last;
  scope_exit cleanup ([&] () noexcept
  {
    oos_test_disarm_insert_publication_failures ();
    while (get_current_tdes ()->topops.last > original_depth)
      {
	log_sysop_abort (thread_p);
      }
    clear_oos_insert_publication_state_for_test ();
    er_clear ();
  });

  for (bool fail_publication :
       {
	       false, true
       })
    {
      SCOPED_TRACE (fail_publication);
      RECDES oos_recdes = RECDES_INITIALIZER;
      ASSERT_EQ (build_oos_replication_recdes (make_filled_payload (50000, 'r'), oos_recdes), NO_ERROR);
      scope_exit free_recdes ([&] () noexcept
      {
	recdes_free_data_area (&oos_recdes);
      });
      LC_COPYAREA *area = locator_allocate_copy_area_by_length (oos_recdes.length + 256
			  + sizeof (LC_COPYAREA_MANYOBJS));
      LC_COPYAREA *reply = locator_allocate_copy_area_by_length (DB_PAGESIZE);
      ASSERT_NE (area, nullptr);
      ASSERT_NE (reply, nullptr);
      scope_exit free_areas ([&] () noexcept
      {
	locator_free_copy_area (area);
	locator_free_copy_area (reply);
      });
      DB_VALUE key;
      db_make_int (&key, 1);
      LC_COPYAREA_MANYOBJS *many = LC_MANYOBJS_PTR_IN_COPYAREA (area);
      memset (many, 0, sizeof (*many));
      many->num_objs = 1;
      many->objs.operation = LC_FLUSH_INSERT_OOS;
      many->objs.class_oid = class_oid;
      many->objs.offset = 0;
      many->objs.length = pack_replication_payload (area->mem, key, row_metadata.substr (0, REPL_KEY_DIGEST_SIZE),
			  oos_recdes);
      memset (LC_MANYOBJS_PTR_IN_COPYAREA (reply), 0, sizeof (LC_COPYAREA_MANYOBJS));
      if (fail_publication)
	{
	  oos_test_throw_bad_alloc_on_next_oid_publication ();
	}
      const int error = repl_force_on_standby (area, &reply);
      EXPECT_NE (error, NO_ERROR);
      /* the payload must reach the OOS apply, not stop at its parsing */
      EXPECT_EQ (std::string (er_msg ()).find ("Invalid RK metadata"), std::string::npos) << er_msg ();
      EXPECT_EQ (get_current_tdes ()->topops.last, original_depth);
      EXPECT_TRUE (thread_p->oos_oids.empty ());
      er_clear ();
      OOS_STATS_INFO after;
      ASSERT_EQ (xoos_get_stats_by_class_oid (thread_p, &class_oid, &after), NO_ERROR);
      EXPECT_EQ (after.num_recs, before.num_recs);
    }
}

/* An OOS item and its heap row apply as one group. When the row fails after its OOS item
 * succeeded, the whole force area is rejected and the already written chain is rolled back. */
TEST (OosServerTest, ReplicaRowFailureRollsBackItsAppliedOosItem)
{
  const OID class_oid = find_db_serial_class_oid ();
  const std::string row_metadata = local_row_metadata (class_oid);
  ASSERT_EQ (row_metadata.size (), (size_t) REPL_ROW_METADATA_SIZE);
  OOS_STATS_INFO before;
  ASSERT_EQ (xoos_get_stats_by_class_oid (thread_p, &class_oid, &before), NO_ERROR);
  const int original_depth = get_current_tdes ()->topops.last;
  scope_exit cleanup ([&] () noexcept
  {
    while (get_current_tdes ()->topops.last > original_depth)
      {
	log_sysop_abort (thread_p);
      }
    clear_oos_insert_publication_state_for_test ();
    er_clear ();
  });

  RECDES oos_recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_oos_replication_recdes (make_filled_payload (50000, 'g'), oos_recdes), NO_ERROR);
  /* The row references two OOS values but the group carries one, so its fixup fails. */
  RECDES heap_recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { make_test_oid (2, 765441, 41), make_test_oid (2, 765442, 42) },
	     heap_recdes), NO_ERROR);
  scope_exit free_recdes ([&] () noexcept
  {
    recdes_free_data_area (&oos_recdes);
    recdes_free_data_area (&heap_recdes);
  });

  LC_COPYAREA *area = locator_allocate_copy_area_by_length (oos_recdes.length + heap_recdes.length + 512
		      + sizeof (LC_COPYAREA_MANYOBJS) + sizeof (LC_COPYAREA_ONEOBJ));
  LC_COPYAREA *reply = locator_allocate_copy_area_by_length (DB_PAGESIZE);
  ASSERT_NE (area, nullptr);
  ASSERT_NE (reply, nullptr);
  scope_exit free_areas ([&] () noexcept
  {
    locator_free_copy_area (area);
    locator_free_copy_area (reply);
  });
  fill_oos_group_area (area, class_oid, oos_recdes, heap_recdes, row_metadata);
  memset (LC_MANYOBJS_PTR_IN_COPYAREA (reply), 0, sizeof (LC_COPYAREA_MANYOBJS));

  const int error = repl_force_on_standby (area, &reply);
  EXPECT_NE (error, NO_ERROR);
  EXPECT_NE (error, ER_LC_PARTIALLY_FAILED_TO_FLUSH);
  EXPECT_NE (std::string (er_msg ()).find ("OOS OID count does not match"), std::string::npos) << er_msg ();
  EXPECT_EQ (get_current_tdes ()->topops.last, original_depth);
  EXPECT_TRUE (thread_p->oos_oids.empty ());
  er_clear ();
  OOS_STATS_INFO after;
  ASSERT_EQ (xoos_get_stats_by_class_oid (thread_p, &class_oid, &after), NO_ERROR);
  EXPECT_EQ (after.num_recs, before.num_recs);
}

/* An OOS group whose heap row carries metadata other than the slave's (one byte at flipped_byte changed) is refused
 * at the row (CBRD-28300): the group's OOS item, applied first, is rolled back with the row, the force area goes on
 * (partially failed), and the reply names the reason. The row would apply otherwise: it references the one OOS
 * value the group carries. */
static void
expect_oos_group_row_refused (size_t flipped_byte, const char *reason)
{
  const OID class_oid = find_db_serial_class_oid ();
  std::string row_metadata = local_row_metadata (class_oid);
  ASSERT_EQ (row_metadata.size (), (size_t) REPL_ROW_METADATA_SIZE);
  row_metadata[flipped_byte] ^= 0x5a;
  OOS_STATS_INFO before;
  ASSERT_EQ (xoos_get_stats_by_class_oid (thread_p, &class_oid, &before), NO_ERROR);
  const int original_depth = get_current_tdes ()->topops.last;
  scope_exit cleanup ([&] () noexcept
  {
    while (get_current_tdes ()->topops.last > original_depth)
      {
	log_sysop_abort (thread_p);
      }
    clear_oos_insert_publication_state_for_test ();
    er_clear ();
  });

  RECDES oos_recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_oos_replication_recdes (make_filled_payload (50000, 'l'), oos_recdes), NO_ERROR);
  RECDES heap_recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { make_test_oid (2, 765447, 47) }, heap_recdes), NO_ERROR);
  scope_exit free_recdes ([&] () noexcept
  {
    recdes_free_data_area (&oos_recdes);
    recdes_free_data_area (&heap_recdes);
  });

  LC_COPYAREA *area = locator_allocate_copy_area_by_length (oos_recdes.length + heap_recdes.length + 512
		      + sizeof (LC_COPYAREA_MANYOBJS) + sizeof (LC_COPYAREA_ONEOBJ));
  LC_COPYAREA *reply = locator_allocate_copy_area_by_length (DB_PAGESIZE);
  ASSERT_NE (area, nullptr);
  ASSERT_NE (reply, nullptr);
  scope_exit free_areas ([&] () noexcept
  {
    locator_free_copy_area (area);
    locator_free_copy_area (reply);
  });
  fill_oos_group_area (area, class_oid, oos_recdes, heap_recdes, row_metadata);
  memset (LC_MANYOBJS_PTR_IN_COPYAREA (reply), 0, sizeof (LC_COPYAREA_MANYOBJS));

  const int error = repl_force_on_standby (area, &reply);
  EXPECT_EQ (error, ER_LC_PARTIALLY_FAILED_TO_FLUSH);
  EXPECT_EQ (LC_MANYOBJS_PTR_IN_COPYAREA (reply)->num_objs, 1);
  EXPECT_NE (first_reply_error (reply).find (reason), std::string::npos)
      << first_reply_error (reply);
  EXPECT_EQ (get_current_tdes ()->topops.last, original_depth);
  EXPECT_TRUE (thread_p->oos_oids.empty ());
  er_clear ();
  OOS_STATS_INFO after;
  ASSERT_EQ (xoos_get_stats_by_class_oid (thread_p, &class_oid, &after), NO_ERROR);
  EXPECT_EQ (after.num_recs, before.num_recs);
}

/* A row image written in a column layout other than the slave's is refused before it is read. */
TEST (OosServerTest, ReplicaRowInOtherLayoutIsRefusedWithItsOosItem)
{
  expect_oos_group_row_refused (REPL_KEY_DIGEST_SIZE, "Column layout mismatch");
}

/* An RK digest other than the slave's is checked at the heap row, not at the OOS item before it: the item is rolled
 * back with the row instead of failing the whole force area. */
TEST (OosServerTest, ReplicaRowWithOtherKeyIsRefusedWithItsOosItem)
{
  expect_oos_group_row_refused (0, "Replication key mismatch");
}

/* The internal LOB chunks before a refused row are attached to the outer top operation, so aborting the row leaves
 * them: the refusal forgets their chain and reclaims it when the transaction commits (CBRD-28300). */
TEST (OosServerTest, ReplicaRowInOtherLayoutDiscardsItsLobChain)
{
  const OID class_oid = find_db_serial_class_oid ();
  std::string row_metadata = local_row_metadata (class_oid);
  ASSERT_EQ (row_metadata.size (), (size_t) REPL_ROW_METADATA_SIZE);
  row_metadata[REPL_KEY_DIGEST_SIZE] ^= 0x5a;
  LOG_TDES *tdes = get_current_tdes ();
  const int original_depth = tdes->topops.last;
  scope_exit cleanup ([&] () noexcept
  {
    while (tdes->topops.last > original_depth)
      {
	log_sysop_abort (thread_p);
      }
    tdes->oos_repl_lob_chains.clear ();
    clear_oos_insert_publication_state_for_test ();
    er_clear ();
  });

  RECDES lob_recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_oos_replication_recdes (make_filled_payload (3000, 'b'), lob_recdes), NO_ERROR);
  RECDES heap_recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { make_test_oid (2, 765448, 48) }, heap_recdes), NO_ERROR);
  scope_exit free_recdes ([&] () noexcept
  {
    recdes_free_data_area (&lob_recdes);
    recdes_free_data_area (&heap_recdes);
  });

  LC_COPYAREA *area = locator_allocate_copy_area_by_length (lob_recdes.length + heap_recdes.length + 512
		      + sizeof (LC_COPYAREA_MANYOBJS) + sizeof (LC_COPYAREA_ONEOBJ));
  LC_COPYAREA *reply = locator_allocate_copy_area_by_length (DB_PAGESIZE);
  ASSERT_NE (area, nullptr);
  ASSERT_NE (reply, nullptr);
  scope_exit free_areas ([&] () noexcept
  {
    locator_free_copy_area (area);
    locator_free_copy_area (reply);
  });
  fill_oos_group_area (area, class_oid, lob_recdes, heap_recdes, row_metadata);
  LC_COPYAREA_MANYOBJS *many = LC_MANYOBJS_PTR_IN_COPYAREA (area);
  LC_COPYAREA_ONEOBJ *lob_obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (many);
  lob_obj->operation = LC_FLUSH_INSERT_INTERNAL_LOB;
  lob_obj->oid.pageid = 1;	/* the target attribute id */

  /* As when a long value spans calls: the chunk comes alone in the first call, its row in the second. */
  log_sysop_start (thread_p);
  many->num_objs = 1;
  memset (LC_MANYOBJS_PTR_IN_COPYAREA (reply), 0, sizeof (LC_COPYAREA_MANYOBJS));
  ASSERT_EQ (repl_force_on_standby (area, &reply), NO_ERROR) << er_msg ();
  ASSERT_EQ (tdes->oos_repl_lob_chains.size (), 1u);
  ASSERT_EQ (tdes->oos_repl_lob_chains[0].last_chunk_index, 0);
  const OID chunk_oid = tdes->oos_repl_lob_chains[0].last_chunk_oid;

  *lob_obj = *LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (lob_obj);
  memset (LC_MANYOBJS_PTR_IN_COPYAREA (reply), 0, sizeof (LC_COPYAREA_MANYOBJS));
  EXPECT_EQ (repl_force_on_standby (area, &reply), ER_LC_PARTIALLY_FAILED_TO_FLUSH);
  EXPECT_NE (first_reply_error (reply).find ("Column layout mismatch"), std::string::npos)
      << first_reply_error (reply);
  EXPECT_TRUE (tdes->oos_repl_lob_chains.empty ());
  er_clear ();

  bool exists = false;
  ASSERT_EQ (oos_chunk_exists (thread_p, chunk_oid, &exists), NO_ERROR);
  EXPECT_TRUE (exists);		/* only the commit reclaims it */
  log_sysop_commit (thread_p);
  ASSERT_EQ (oos_chunk_exists (thread_p, chunk_oid, &exists), NO_ERROR);
  EXPECT_FALSE (exists);
}

/* Packs one variable column of the given domain as a column layout and returns its bytes. */
static std::string
pack_one_column_layout (TP_DOMAIN *domain)
{
  REPL_LAYOUT_COLUMN column = { "c", domain, 0, 0 };
  char *data = NULL;
  int length = 0;
  EXPECT_EQ (repl_layout_pack (0, 1, 1, &column, &data, &length), NO_ERROR);
  std::string bytes = data != NULL ? std::string (data, length) : std::string ();
  free_and_init (data);
  return bytes;
}

/* A LIST(STRING) column is described the same whether the domain cache holds its element domain as the built-in
 * STRING domain or as another domain of the same definition. */
TEST (OosServerTest, LayoutDigestIgnoresBuiltInElementDomain)
{
  TP_DOMAIN *built_in = tp_domain_resolve_default (DB_TYPE_STRING);
  ASSERT_NE (built_in, nullptr);
  ASSERT_NE (built_in->built_in_index, 0);
  TP_DOMAIN *plain = tp_domain_copy (built_in, false);
  ASSERT_NE (plain, nullptr);
  ASSERT_EQ (plain->built_in_index, 0);

  TP_DOMAIN list_of_built_in = *tp_domain_resolve_default (DB_TYPE_SEQUENCE);
  list_of_built_in.built_in_index = 0;
  list_of_built_in.setdomain = built_in;
  TP_DOMAIN list_of_plain = list_of_built_in;
  list_of_plain.setdomain = plain;

  const std::string a = pack_one_column_layout (&list_of_built_in);
  const std::string b = pack_one_column_layout (&list_of_plain);
  tp_domain_free (plain);
  ASSERT_FALSE (a.empty ());
  EXPECT_EQ (a, b);

  TP_DOMAIN list_of_int = list_of_built_in;
  list_of_int.setdomain = tp_domain_resolve_default (DB_TYPE_INTEGER);
  EXPECT_NE (pack_one_column_layout (&list_of_int), a);
}

/* A column is described the same whatever value the domain cache gave to a field it does not compare: the codeset of
 * BIT, VARBIT and BLOB, the is_desc of JSON and ENUM, the collation_flag of ENUM, and the codeset of a string
 * element. */
TEST (OosServerTest, LayoutDigestIgnoresFieldsDomainCacheDoesNotCompare)
{
  for (DB_TYPE type :
       {
	       DB_TYPE_BIT, DB_TYPE_VARBIT, DB_TYPE_BLOB
       })
    {
      TP_DOMAIN raw = *tp_domain_resolve_default (type);
      raw.built_in_index = 0;
      raw.precision = 48;
      raw.codeset = INTL_CODESET_RAW_BITS;
      TP_DOMAIN cached_by_query = raw;
      cached_by_query.codeset = INTL_CODESET_UTF8;

      const std::string bytes = pack_one_column_layout (&raw);
      ASSERT_FALSE (bytes.empty ());
      EXPECT_EQ (pack_one_column_layout (&cached_by_query), bytes) << pr_type_name (type);

      TP_DOMAIN longer = raw;
      longer.precision = 56;
      EXPECT_NE (pack_one_column_layout (&longer), bytes) << pr_type_name (type);
    }

  for (DB_TYPE type :
       {
	       DB_TYPE_JSON, DB_TYPE_ENUMERATION
       })
    {
      TP_DOMAIN column = *tp_domain_resolve_default (type);
      column.built_in_index = 0;
      column.is_desc = false;
      TP_DOMAIN cached_by_query = column;
      cached_by_query.is_desc = true;
      EXPECT_EQ (pack_one_column_layout (&cached_by_query), pack_one_column_layout (&column)) << pr_type_name (type);
    }

  TP_DOMAIN enum_column = *tp_domain_resolve_default (DB_TYPE_ENUMERATION);
  enum_column.built_in_index = 0;
  enum_column.collation_id = LANG_COLL_UTF8_BINARY;
  enum_column.collation_flag = TP_DOMAIN_COLL_NORMAL;
  TP_DOMAIN enforced = enum_column;
  enforced.collation_flag = TP_DOMAIN_COLL_ENFORCE;
  EXPECT_EQ (pack_one_column_layout (&enforced), pack_one_column_layout (&enum_column));

  TP_DOMAIN element = *tp_domain_resolve_default (DB_TYPE_VARCHAR);
  element.built_in_index = 0;
  element.codeset = INTL_CODESET_UTF8;
  element.collation_id = LANG_COLL_UTF8_BINARY;
  TP_DOMAIN element_by_query = element;
  element_by_query.codeset = INTL_CODESET_ISO88591;
  TP_DOMAIN element_in_other_collation = element;
  element_in_other_collation.collation_id = LANG_COLL_ISO_BINARY;
  auto pack_list_of = [] (TP_DOMAIN * setdomain)
  {
    TP_DOMAIN list = *tp_domain_resolve_default (DB_TYPE_SEQUENCE);
    list.built_in_index = 0;
    list.setdomain = setdomain;
    return pack_one_column_layout (&list);
  };
  EXPECT_EQ (pack_list_of (&element_by_query), pack_list_of (&element));
  EXPECT_NE (pack_list_of (&element_in_other_collation), pack_list_of (&element));

  /* the codeset of a string column does change how its value is read */
  TP_DOMAIN utf8 = *tp_domain_resolve_default (DB_TYPE_VARCHAR);
  utf8.built_in_index = 0;
  utf8.codeset = INTL_CODESET_UTF8;
  TP_DOMAIN euckr = utf8;
  euckr.codeset = INTL_CODESET_KSC5601_EUC;
  EXPECT_NE (pack_one_column_layout (&euckr), pack_one_column_layout (&utf8));
}

/* The cache returns a domain it already holds in place of one that differs only in fields it does not compare, so the
 * two must be described the same. Unlike the test above, this one takes those fields from tp_domain_cache () itself,
 * and fails when the cache stops comparing a field the description still holds. */
TEST (OosServerTest, LayoutDigestIsSameForDomainServedByCache)
{
  struct field_change
  {
    const char *name;
    void (*apply) (TP_DOMAIN &domain);
  };
  const field_change changes[] =
  {
    {
      "codeset", [] (TP_DOMAIN & d)
      {
	d.codeset = INTL_CODESET_ISO88591;
      }
    },
    {
      "collation_id", [] (TP_DOMAIN & d)
      {
	d.collation_id = LANG_COLL_ISO_BINARY;
	if (d.type->id == DB_TYPE_ENUMERATION)
	  {
	    DOM_GET_ENUMERATION (&d).collation_id = LANG_COLL_ISO_BINARY;	/* the two are always set together */
	  }
      }
    },
    {
      "collation_flag", [] (TP_DOMAIN & d)
      {
	d.collation_flag = TP_DOMAIN_COLL_ENFORCE;
      }
    },
    {
      "is_desc", [] (TP_DOMAIN & d)
      {
	d.is_desc = true;
      }
    },
    {
      "precision", [] (TP_DOMAIN & d)
      {
	d.precision++;
      }
    },
    {
      "scale", [] (TP_DOMAIN & d)
      {
	d.scale++;
      }
    },
  };
  const DB_TYPE types[] =
  {
    DB_TYPE_INTEGER, DB_TYPE_NUMERIC, DB_TYPE_BIT, DB_TYPE_VARBIT, DB_TYPE_BLOB, DB_TYPE_CHAR, DB_TYPE_VARCHAR,
    DB_TYPE_CLOB, DB_TYPE_JSON, DB_TYPE_ENUMERATION
  };

  /* an ENUM column always has a label; without one it would match the built-in ENUM domain of the cache, whose
   * enumeration.collation_id is not its collation_id */
  char label[] = "a";
  DB_ENUM_ELEMENT element;
  memset (&element, 0, sizeof (element));
  DB_SET_ENUM_ELEM_SHORT (&element, 1);
  DB_SET_ENUM_ELEM_STRING (&element, label);
  DB_SET_ENUM_ELEM_STRING_SIZE (&element, 1);

  /* the cache owns or frees what it is given, so it is given a copy; tp_domain_copy () leaves out collation_flag */
  auto new_domain = [] (const TP_DOMAIN & column, bool as_element) -> TP_DOMAIN *
  {
    TP_DOMAIN *domain = tp_domain_copy (&column, false);
    if (domain == NULL)
      {
	return NULL;
      }
    domain->collation_flag = column.collation_flag;
    return as_element ? tp_domain_construct (DB_TYPE_SEQUENCE, NULL, 0, 0, domain) : domain;
  };

  int n_served = 0;
  for (bool as_element :
       {
	       false, true
       })
    {
      for (DB_TYPE type : types)
	{
	  TP_DOMAIN column = *tp_domain_resolve_default (type);
	  if (type != DB_TYPE_INTEGER && type != DB_TYPE_JSON && type != DB_TYPE_ENUMERATION)
	    {
	      column.precision = 24;
	    }
	  if (TP_TYPE_HAS_COLLATION (type))
	    {
	      column.codeset = INTL_CODESET_UTF8;
	      column.collation_id = LANG_COLL_UTF8_BINARY;
	    }
	  if (type == DB_TYPE_ENUMERATION)
	    {
	      DOM_SET_ENUM (&column, &element, 1);
	      DOM_GET_ENUMERATION (&column).collation_id = LANG_COLL_UTF8_BINARY;
	    }

	  TP_DOMAIN *held = new_domain (column, as_element);
	  ASSERT_NE (held, nullptr);
	  held = tp_domain_cache (held);
	  ASSERT_NE (held, nullptr);

	  for (const field_change &change : changes)
	    {
	      if (as_element && TP_TYPE_HAS_COLLATION (type) && strcmp (change.name, "codeset") == 0)
		{
		  /* the codeset follows from the collation, and the comparison of element domains asserts it; the test
		   * above covers this field without the cache */
		  continue;
		}

	      SCOPED_TRACE (std::string (pr_type_name (type)) + (as_element ? " element, " : " column, ") + change.name);
	      TP_DOMAIN changed = column;
	      change.apply (changed);

	      TP_DOMAIN *asked = new_domain (changed, as_element);
	      ASSERT_NE (asked, nullptr);
	      const std::string asked_bytes = pack_one_column_layout (asked);
	      ASSERT_FALSE (asked_bytes.empty ());

	      TP_DOMAIN *served = tp_domain_cache (asked);	/* frees asked when it returns another domain */
	      ASSERT_NE (served, nullptr);
	      EXPECT_EQ (pack_one_column_layout (served), asked_bytes);
	      n_served += served == held;
	    }
	}
    }
  EXPECT_GT (n_served, 0);	/* else nothing above was compared */
}

/* An enum label is described by its text, not by the bytes enable_string_compression would store for it. */
TEST (OosServerTest, LayoutDigestDescribesEnumLabelByItsText)
{
  const std::string label (300, 'e');
  DB_ENUM_ELEMENT element;
  memset (&element, 0, sizeof (element));
  DB_SET_ENUM_ELEM_SHORT (&element, 1);
  DB_SET_ENUM_ELEM_STRING (&element, const_cast<char *> (label.c_str ()));
  DB_SET_ENUM_ELEM_STRING_SIZE (&element, (int) label.size ());

  TP_DOMAIN enum_domain = *tp_domain_resolve_default (DB_TYPE_ENUMERATION);
  enum_domain.built_in_index = 0;
  DOM_SET_ENUM (&enum_domain, &element, 1);

  const std::string bytes = pack_one_column_layout (&enum_domain);
  EXPECT_NE (bytes.find (label), std::string::npos);

  std::string other (label);
  other[150] = 'f';
  DB_SET_ENUM_ELEM_STRING (&element, const_cast<char *> (other.c_str ()));
  EXPECT_NE (pack_one_column_layout (&enum_domain), bytes);
}

/* An RK descriptor packed with an enum column passes the check the slave runs before it compares digests. */
TEST (OosServerTest, ReplicationKeyWithEnumColumnMatchesItsDigest)
{
  const std::string label (300, 'k');
  DB_ENUM_ELEMENT element;
  memset (&element, 0, sizeof (element));
  DB_SET_ENUM_ELEM_SHORT (&element, 1);
  DB_SET_ENUM_ELEM_STRING (&element, const_cast<char *> (label.c_str ()));
  DB_SET_ENUM_ELEM_STRING_SIZE (&element, (int) label.size ());

  TP_DOMAIN enum_domain = *tp_domain_resolve_default (DB_TYPE_ENUMERATION);
  enum_domain.built_in_index = 0;
  DOM_SET_ENUM (&enum_domain, &element, 1);

  REPL_KEY_COLUMN columns[] =
  {
    { 0, "k", &enum_domain, 0, 1 },
    { 1, "i", tp_domain_resolve_default (DB_TYPE_INTEGER), 0, 1 }
  };
  char *data = NULL;
  int length = 0;
  ASSERT_EQ (repl_key_pack ("pk_t", BTREE_PRIMARY_KEY, 2, columns, &data, &length), NO_ERROR);
  char digest[REPL_KEY_DIGEST_SIZE];
  repl_key_digest (data, length, digest);
  EXPECT_TRUE (repl_key_matches_digest (digest, REPL_KEY_DIGEST_SIZE, data, length));
  free_and_init (data);
}

TEST (OosServerTest, ReplicaFixupRejectsInsufficientOids)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));
  const OID accumulated_oid = make_test_oid (1, 765433, 33);
  thread_p->oos_oids = { { accumulated_oid, NULL_LSA } };

  const OID placeholder1 = make_test_oid (2, 765434, 34);
  const OID placeholder2 = make_test_oid (2, 765435, 35);
  RECDES recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { placeholder1, placeholder2 }, recdes), NO_ERROR);
  scope_exit free_recdes ([&] () noexcept
  {
    recdes_free_data_area (&recdes);
  });

  EXPECT_EQ (bridge_locator_fixup_oos_oids_in_recdes (thread_p, &class_oid, &recdes, nullptr), ER_HA_GENERIC_ERROR);
  EXPECT_EQ (er_errid (), ER_HA_GENERIC_ERROR);
  er_clear ();
}

TEST (OosServerTest, ReplicaFixupRejectsExtraOids)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));
  const OID accumulated_oid1 = make_test_oid (1, 765436, 36);
  const OID accumulated_oid2 = make_test_oid (1, 765437, 37);
  thread_p->oos_oids = { { accumulated_oid1, NULL_LSA }, { accumulated_oid2, NULL_LSA } };

  const OID placeholder = make_test_oid (2, 765438, 38);
  RECDES recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { placeholder }, recdes), NO_ERROR);
  scope_exit free_recdes ([&] () noexcept
  {
    recdes_free_data_area (&recdes);
  });

  EXPECT_EQ (bridge_locator_fixup_oos_oids_in_recdes (thread_p, &class_oid, &recdes, nullptr), ER_HA_GENERIC_ERROR);
  EXPECT_EQ (er_errid (), ER_HA_GENERIC_ERROR);
  er_clear ();
}

/* An UPDATE that reused an OOS column replicates a marker in the column's place (CBRD-27230). The replica writes
 * the stub of its own previous version there, not the master's, and a fresh chain's pair everywhere else. */
TEST (OosServerTest, ReplicaFixupTakesReusedStubFromPreviousVersion)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));
  const int n_variables = get_class_variable_count (class_oid);
  ASSERT_GE (n_variables, 2);

  const std::vector<OID> replica_oids = { make_test_oid (1, 765450, 50), make_test_oid (1, 765451, 51) };
  const std::vector<LOG_LSA> replica_stamps = { LOG_LSA (765450, 10), LOG_LSA (765451, 11) };
  RECDES old_recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_replica_previous_version (class_oid, replica_oids, replica_stamps, old_recdes), NO_ERROR);
  RECDES recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { make_test_oid (2, 765452, 52), make_test_oid (2, 765453, 53) },
	     recdes), NO_ERROR);
  scope_exit free_recdes ([&] () noexcept
  {
    recdes_free_data_area (&old_recdes);
    recdes_free_data_area (&recdes);
    thread_p->oos_oids.clear ();
  });

  const OID new_chain_oid = make_test_oid (1, 765454, 54);
  const LOG_LSA new_chain_stamp (765454, 12);
  thread_p->oos_oids = { { new_chain_oid, new_chain_stamp }, { oid_Null_oid, NULL_LSA, true } };

  ASSERT_EQ (bridge_locator_fixup_oos_oids_in_recdes (thread_p, &class_oid, &recdes, &old_recdes), NO_ERROR);

  const OID fixed_oid = read_replicated_heap_oos_oid (recdes, n_variables, 0);
  const LOG_LSA fixed_stamp = read_replicated_heap_oos_identity_stamp (recdes, n_variables, 0);
  EXPECT_TRUE (OID_EQ (&fixed_oid, &new_chain_oid));
  EXPECT_TRUE (LSA_EQ (&fixed_stamp, &new_chain_stamp));
  EXPECT_EQ (std::string (replicated_heap_oos_stub (recdes, n_variables, 1), OR_OOS_INLINE_SIZE),
	     std::string (replicated_heap_oos_stub (old_recdes, n_variables, 1), OR_OOS_INLINE_SIZE))
      << "the reused column must carry every byte of the replica's own stub";
}

/* A replica that cannot name the reused chain itself has diverged from the master: the apply stops and the master's
 * stub, which names no chain here, is never written. */
TEST (OosServerTest, ReplicaFixupRejectsReusedColumnTheReplicaCannotName)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));
  const int n_variables = get_class_variable_count (class_oid);
  ASSERT_GE (n_variables, 1);

  RECDES same_length = RECDES_INITIALIZER;
  RECDES other_length = RECDES_INITIALIZER;
  RECDES no_stub = RECDES_INITIALIZER;
  RECDES recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_replica_previous_version (class_oid, { make_test_oid (1, 765460, 60) }, { LOG_LSA (765460, 20) },
	     same_length), NO_ERROR);
  ASSERT_EQ (build_replica_previous_version (class_oid, { make_test_oid (1, 765461, 61) }, { LOG_LSA (765461, 21) },
	     other_length), NO_ERROR);
  ASSERT_EQ (build_replica_previous_version (class_oid, {}, {}, no_stub), NO_ERROR);
  ASSERT_EQ (build_replicated_heap_recdes (class_oid, { make_test_oid (2, 765462, 62) }, recdes), NO_ERROR);
  scope_exit free_recdes ([&] () noexcept
  {
    recdes_free_data_area (&same_length);
    recdes_free_data_area (&other_length);
    recdes_free_data_area (&no_stub);
    recdes_free_data_area (&recdes);
    thread_p->oos_oids.clear ();
  });
  const INT64 shorter = read_replicated_heap_oos_length (other_length, n_variables, 0) - 1;
  OR_PUT_BIGINT (replicated_heap_oos_stub (other_length, n_variables, 0) + OR_OID_SIZE, &shorter);

  const std::string master_record (recdes.data, recdes.length);
  RECDES *previous_versions[] = { nullptr, &other_length, &no_stub };
  for (RECDES *previous : previous_versions)
    {
      thread_p->oos_oids = { { oid_Null_oid, NULL_LSA, true } };
      EXPECT_EQ (bridge_locator_fixup_oos_oids_in_recdes (thread_p, &class_oid, &recdes, previous),
		 ER_HA_GENERIC_ERROR);
      EXPECT_EQ (er_errid (), ER_HA_GENERIC_ERROR);
      EXPECT_EQ (std::string (recdes.data, recdes.length), master_record);
      er_clear ();
    }

  /* the same record is accepted from a previous version that names a chain of the master's length */
  thread_p->oos_oids = { { oid_Null_oid, NULL_LSA, true } };
  EXPECT_EQ (bridge_locator_fixup_oos_oids_in_recdes (thread_p, &class_oid, &recdes, &same_length), NO_ERROR);
}

/* The force-area contract keeps a reused-chain marker with its heap row, as it does an OOS insert. */
TEST (OosServerTest, ReplicaReusedOosMarkerWithoutItsRowFailsTheForce)
{
  const OID class_oid = find_db_user_class_oid ();
  const int original_depth = get_current_tdes ()->topops.last;
  scope_exit cleanup ([&] () noexcept
  {
    while (get_current_tdes ()->topops.last > original_depth)
      {
	log_sysop_abort (thread_p);
      }
    clear_oos_insert_publication_state_for_test ();
    er_clear ();
  });

  LC_COPYAREA *area = locator_allocate_copy_area_by_length (512 + sizeof (LC_COPYAREA_MANYOBJS)
		      + sizeof (LC_COPYAREA_ONEOBJ));
  LC_COPYAREA *reply = locator_allocate_copy_area_by_length (DB_PAGESIZE);
  ASSERT_NE (area, nullptr);
  ASSERT_NE (reply, nullptr);
  scope_exit free_areas ([&] () noexcept
  {
    locator_free_copy_area (area);
    locator_free_copy_area (reply);
  });

  DB_VALUE key;
  db_make_int (&key, 1);
  LC_COPYAREA_MANYOBJS *many = LC_MANYOBJS_PTR_IN_COPYAREA (area);
  memset (many, 0, sizeof (*many));
  many->num_objs = 1;
  LC_COPYAREA_ONEOBJ *marker = LC_START_ONEOBJ_PTR_IN_COPYAREA (many);
  memset (marker, 0, sizeof (*marker));
  char *end = or_pack_mem_value (area->mem, &key, nullptr);
  marker->operation = LC_FLUSH_REUSE_OOS;
  marker->class_oid = class_oid;
  marker->offset = 0;
  marker->length = end - area->mem;
  memset (LC_MANYOBJS_PTR_IN_COPYAREA (reply), 0, sizeof (LC_COPYAREA_MANYOBJS));

  const int error = repl_force_on_standby (area, &reply);
  EXPECT_NE (error, NO_ERROR);
  EXPECT_NE (error, ER_LC_PARTIALLY_FAILED_TO_FLUSH);
  EXPECT_EQ (get_current_tdes ()->topops.last, original_depth);
  EXPECT_TRUE (thread_p->oos_oids.empty ());
}

TEST (OosServerTest, ReplicaScalarPublicationAllocationFailureInvalidatesAccumulator)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));

  LOG_LSA topop_lsa;
  ASSERT_EQ (xtran_server_start_topop (thread_p, &topop_lsa), NO_ERROR);
  scope_exit abort_topop ([&] () noexcept
  {
    (void) xtran_server_end_topop (thread_p, LOG_RESULT_TOPOP_ABORT, &topop_lsa);
  });

  RECDES recdes = RECDES_INITIALIZER;
  ASSERT_EQ (build_oos_replication_recdes (make_filled_payload (1000, 't'), recdes), NO_ERROR);
  scope_exit free_recdes ([&] () noexcept
  {
    recdes_free_data_area (&recdes);
  });

  thread_p->oos_oids = { { make_test_oid (1, 765439, 39), NULL_LSA } };
  LOG_TDES *tdes = get_current_tdes ();
  ASSERT_NE (tdes, nullptr);
  tdes->oos_insert_lsa_queue.clear ();
  oos_test_throw_bad_alloc_on_next_oid_publication ();
  scope_exit disarm ([&] () noexcept
  {
    oos_test_disarm_insert_publication_failures ();
  });

  OID mutable_class_oid = class_oid;
  EXPECT_EQ (locator_oos_insert_force (thread_p, &mutable_class_oid, &recdes, LC_FLUSH_INSERT_OOS, NULL_ATTRID),
	     ER_OUT_OF_VIRTUAL_MEMORY);
  EXPECT_EQ (er_errid (), ER_OUT_OF_VIRTUAL_MEMORY);
  assert_oos_insert_publication_state_empty ();
  er_clear ();
}

static std::string
make_filled_payload (int size, char ch)
{
  return std::string ((std::size_t) size, ch);
}

static void
clear_oos_insert_publication_state_for_test ()
{
  thread_p->oos_oids.clear ();

  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  LOG_TDES *tdes = LOG_FIND_TDES (tran_index);
  if (tdes != NULL)
    {
      tdes->oos_insert_lsa_queue.clear ();
    }
}

static void
build_insert_requests (std::vector<std::string> &payloads, std::vector<OID> &oids,
		       std::vector<oos_insert_request> &requests)
{
  oids.resize (payloads.size ());
  requests.clear ();
  requests.reserve (payloads.size ());

  for (std::size_t i = 0; i < payloads.size (); i++)
    {
      OID_SET_NULL (&oids[i]);
      oos_insert_request request = { oos_buffer (payloads[i].data (), payloads[i].size ()), &oids[i], nullptr };
      requests.push_back (request);
    }
}

static void
assert_read_many_payloads (const std::vector<std::string> &payloads, const std::vector<OID> &oids)
{
  std::vector<std::string> outputs;
  std::vector<oos_read_request> requests;

  outputs.resize (payloads.size ());
  requests.reserve (payloads.size ());
  for (std::size_t i = 0; i < payloads.size (); i++)
    {
      outputs[i].resize (payloads[i].size ());
      oos_chain_ref ref;
      ASSERT_EQ (test_oos_utils::oos_current_chain_ref (thread_p, oids[i], ref), NO_ERROR);
      oos_read_request request = { ref, oos_buffer (outputs[i].data (), outputs[i].size ()) };
      requests.push_back (request);
    }

  ASSERT_EQ (oos_read_many (thread_p, cubbase::span<oos_read_request> (requests.data (), requests.size ())),
	     NO_ERROR);
  for (std::size_t i = 0; i < payloads.size (); i++)
    {
      ASSERT_EQ (outputs[i], payloads[i]);
    }
}

// ============================================================================
// TC: Create and Destroy
// ============================================================================
TEST (OosServerTest, OosCreateAndDestroy)
{
  int err;

  VFID oos_vfid;
  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  ASSERT_NE (oos_vfid.fileid, NULL_FILEID);
  ASSERT_NE (oos_vfid.volid, NULL_VOLID);

  err = oos_remove_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);
}

TEST (OosServerTest, OosCreateAndCreateAgain)
{
  int err;

  VFID oos_vfid;
  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  VFID oos_vfid2;
  err = oos_create_file (thread_p, oos_vfid2);
  ASSERT_EQ (err, NO_ERROR);

  /* either volid is different or fileid is different */
  ASSERT_TRUE ((oos_vfid.fileid != oos_vfid2.fileid) || (oos_vfid.volid != oos_vfid2.volid));
}

// ============================================================================
// TC: Insert and Read
// ============================================================================
TEST (OosServerTest, OosInsertAndRead)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  RECDES rec {};
  const std::string random_data = "This is a test OOS data.";
  test_oos_utils::from_string_into_recdes (random_data, rec);

  OID oid = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec, oid);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_NE (oid.pageid, NULL_PAGEID);
  ASSERT_NE (oid.volid, NULL_VOLID);
  ASSERT_NE (oid.slotid, NULL_SLOTID);

  RECDES rec_out {};
  err = test_oos_utils::oos_read_with_alloc (thread_p, oid, rec_out);
  ASSERT_EQ (err, NO_ERROR);

  ASSERT_EQ (rec_out.length, rec.length);
  ASSERT_STREQ (rec_out.data, rec.data);
  ASSERT_STREQ (rec_out.data, random_data.c_str ());

  recdes_free_data_area (&rec);
  recdes_free_data_area (&rec_out);
}

TEST (OosServerTest, OosInsertManyKeepsSinglePageLocalityAndReadManyGroupsHeadPage)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  std::vector<std::string> payloads =
  {
    make_filled_payload (900, 'a'),
    make_filled_payload (1000, 'b'),
    make_filled_payload (1100, 'c')
  };
  std::vector<OID> oids;
  std::vector<oos_insert_request> requests;
  build_insert_requests (payloads, oids, requests);

  clear_oos_insert_publication_state_for_test ();
  bridge_oos_debug_counters_reset ();

  ASSERT_EQ (oos_insert_many (thread_p, oos_vfid,
			      cubbase::span<oos_insert_request> (requests.data (), requests.size ())), NO_ERROR);

  ASSERT_EQ (oids[0].volid, oids[1].volid);
  ASSERT_EQ (oids[0].pageid, oids[1].pageid);
  ASSERT_EQ (oids[1].volid, oids[2].volid);
  ASSERT_EQ (oids[1].pageid, oids[2].pageid);

  oos_debug_counters counters = bridge_oos_debug_counters_get ();
  EXPECT_EQ (counters.insert_many_calls, 1ULL);
  EXPECT_EQ (counters.insert_many_requests, 3ULL);
  EXPECT_EQ (counters.single_page_batch_count, 1ULL);
  EXPECT_EQ (counters.insert_fresh_pages, 1ULL);
  EXPECT_EQ (counters.insert_values_per_fixed_page, 3ULL);

  bridge_oos_debug_counters_reset ();
  assert_read_many_payloads (payloads, oids);

  counters = bridge_oos_debug_counters_get ();
  EXPECT_EQ (counters.read_many_calls, 1ULL);
  EXPECT_EQ (counters.read_many_requests, 3ULL);
  EXPECT_EQ (counters.read_many_grouped_head_pages, 1ULL);
  EXPECT_EQ (counters.read_values_per_fixed_page, 3ULL);
}

TEST (OosServerTest, OosInsertManyReusesOnlyPageThatFitsWholeBatch)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  std::string seed = make_filled_payload (1000, 's');
  OID seed_oid = OID_INITIALIZER;
  ASSERT_EQ (oos_insert (thread_p, oos_vfid, oos_buffer (seed.data (), seed.size ()), seed_oid), NO_ERROR);

  std::vector<std::string> payloads =
  {
    make_filled_payload (1000, 'x'),
    make_filled_payload (1000, 'y')
  };
  std::vector<OID> oids;
  std::vector<oos_insert_request> requests;
  build_insert_requests (payloads, oids, requests);

  clear_oos_insert_publication_state_for_test ();
  bridge_oos_debug_counters_reset ();

  ASSERT_EQ (oos_insert_many (thread_p, oos_vfid,
			      cubbase::span<oos_insert_request> (requests.data (), requests.size ())), NO_ERROR);

  EXPECT_EQ (oids[0].volid, seed_oid.volid);
  EXPECT_EQ (oids[0].pageid, seed_oid.pageid);
  EXPECT_EQ (oids[1].volid, seed_oid.volid);
  EXPECT_EQ (oids[1].pageid, seed_oid.pageid);

  oos_debug_counters counters = bridge_oos_debug_counters_get ();
  EXPECT_EQ (counters.single_page_batch_count, 1ULL);
  EXPECT_EQ (counters.insert_reused_pages, 1ULL);

  assert_read_many_payloads (payloads, oids);
}

TEST (OosServerTest, OosInsertManyAllocatesFreshPageInsteadOfScatteringBatch)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  const int max_chunk_size = bridge_oos_get_max_chunk_size_within_page ();
  const int value_size = max_chunk_size / 5;
  const int seed_size = max_chunk_size - value_size - 512;
  ASSERT_GT (seed_size, value_size);

  std::string seed1 = make_filled_payload (seed_size, 'p');
  std::string seed2 = make_filled_payload (seed_size, 'q');
  OID seed_oid1 = OID_INITIALIZER;
  OID seed_oid2 = OID_INITIALIZER;
  ASSERT_EQ (oos_insert (thread_p, oos_vfid, oos_buffer (seed1.data (), seed1.size ()), seed_oid1), NO_ERROR);
  ASSERT_EQ (oos_insert (thread_p, oos_vfid, oos_buffer (seed2.data (), seed2.size ()), seed_oid2), NO_ERROR);
  ASSERT_NE (seed_oid1.pageid, seed_oid2.pageid);

  std::vector<std::string> payloads =
  {
    make_filled_payload (value_size, 'm'),
    make_filled_payload (value_size, 'n')
  };
  std::vector<OID> oids;
  std::vector<oos_insert_request> requests;
  build_insert_requests (payloads, oids, requests);

  clear_oos_insert_publication_state_for_test ();
  bridge_oos_debug_counters_reset ();

  ASSERT_EQ (oos_insert_many (thread_p, oos_vfid,
			      cubbase::span<oos_insert_request> (requests.data (), requests.size ())), NO_ERROR);

  EXPECT_EQ (oids[0].volid, oids[1].volid);
  EXPECT_EQ (oids[0].pageid, oids[1].pageid);
  EXPECT_NE (oids[0].pageid, seed_oid1.pageid);
  EXPECT_NE (oids[0].pageid, seed_oid2.pageid);

  oos_debug_counters counters = bridge_oos_debug_counters_get ();
  EXPECT_EQ (counters.single_page_batch_count, 1ULL);
  EXPECT_EQ (counters.insert_fresh_pages, 1ULL);

  assert_read_many_payloads (payloads, oids);
}

TEST (OosServerTest, OosInsertManySplitsOversizedSingleChunkRun)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  const int max_chunk_size = bridge_oos_get_max_chunk_size_within_page ();
  const int payload_size = max_chunk_size / 2;
  std::vector<std::string> payloads =
  {
    make_filled_payload (payload_size, 'u'),
    make_filled_payload (payload_size, 'v'),
    make_filled_payload (payload_size, 'w')
  };
  std::vector<OID> oids;
  std::vector<oos_insert_request> requests;
  build_insert_requests (payloads, oids, requests);

  clear_oos_insert_publication_state_for_test ();
  bridge_oos_debug_counters_reset ();

  ASSERT_EQ (oos_insert_many (thread_p, oos_vfid,
			      cubbase::span<oos_insert_request> (requests.data (), requests.size ())), NO_ERROR);

  EXPECT_NE (oids[0].pageid, oids[1].pageid);
  EXPECT_NE (oids[1].pageid, oids[2].pageid);

  oos_debug_counters counters = bridge_oos_debug_counters_get ();
  EXPECT_EQ (counters.insert_many_requests, 3ULL);
  EXPECT_EQ (counters.single_page_batch_count, 3ULL);
  EXPECT_EQ (counters.insert_values_per_fixed_page, 3ULL);

  assert_read_many_payloads (payloads, oids);
}

TEST (OosServerTest, OosInsertManyPreservesMixedSingleAndMultiChunkPublicationOrder)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  const int max_chunk_size = bridge_oos_get_max_chunk_size_within_page ();
  std::vector<std::string> payloads =
  {
    make_filled_payload (1000, 'a'),
    make_filled_payload (max_chunk_size + 123, 'b'),
    make_filled_payload (1200, 'c')
  };
  std::vector<OID> oids;
  std::vector<oos_insert_request> requests;
  build_insert_requests (payloads, oids, requests);

  clear_oos_insert_publication_state_for_test ();
  bridge_oos_debug_counters_reset ();

  ASSERT_EQ (oos_insert_many (thread_p, oos_vfid,
			      cubbase::span<oos_insert_request> (requests.data (), requests.size ())), NO_ERROR);

  ASSERT_FALSE (thread_p->oos_oids.empty ());
  std::size_t pos = 0;
  ASSERT_LT (pos, thread_p->oos_oids.size ());
  EXPECT_TRUE (OID_EQ (&thread_p->oos_oids[pos].oid, &oids[0]));
  pos++;

  ASSERT_LT (pos, thread_p->oos_oids.size ());
  if (OID_ISNULL (&thread_p->oos_oids[pos].oid))
    {
      pos++;
      ASSERT_LT (pos, thread_p->oos_oids.size ());
    }
  EXPECT_TRUE (OID_EQ (&thread_p->oos_oids[pos].oid, &oids[1]));
  pos++;

  ASSERT_LT (pos, thread_p->oos_oids.size ());
  EXPECT_TRUE (OID_EQ (&thread_p->oos_oids[pos].oid, &oids[2]));
  pos++;
  EXPECT_EQ (pos, thread_p->oos_oids.size ());

  oos_debug_counters counters = bridge_oos_debug_counters_get ();
  EXPECT_EQ (counters.insert_many_requests, 3ULL);
  EXPECT_EQ (counters.single_page_batch_count, 2ULL);

  assert_read_many_payloads (payloads, oids);
}

TEST (OosServerTest, OosInsertLargerThanPageSize)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  const int large_size = DB_PAGESIZE + 5;
  auto large_data = test_oos_utils::make_repeated_pattern_string (large_size);

  RECDES rec_in {};
  err = test_oos_utils::from_string_into_recdes (large_data, rec_in);
  ASSERT_EQ (err, NO_ERROR);

  OID oid = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid);
  ASSERT_EQ (err, NO_ERROR);

  RECDES rec_out {};
  err = test_oos_utils::oos_read_with_alloc (thread_p, oid, rec_out);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_STREQ (rec_out.data, rec_in.data);
  ASSERT_EQ (strlen (rec_out.data), strlen (large_data.c_str ()));

  recdes_free_data_area (&rec_in);
  recdes_free_data_area (&rec_out);
}

TEST (OosServerTest, OosInsertLarge160KBString)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  const int large_size = 160 * 1024;
  auto large_data = test_oos_utils::make_repeated_pattern_string (large_size);

  RECDES rec_in {};
  err = test_oos_utils::from_string_into_recdes (large_data, rec_in);
  ASSERT_EQ (err, NO_ERROR);

  OID oid = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid);
  ASSERT_EQ (err, NO_ERROR);

  RECDES rec_out {};
  err = test_oos_utils::oos_read_with_alloc (thread_p, oid, rec_out);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_STREQ (rec_out.data, rec_in.data);
  ASSERT_EQ (strlen (rec_out.data), strlen (large_data.c_str ()));

  recdes_free_data_area (&rec_in);
  recdes_free_data_area (&rec_out);
}

TEST (OosServerTest, OosInsertAndRead100LargeStringsAroundMaxOosChunkSize)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  const int max_chunk_size = bridge_oos_get_max_chunk_size_within_page ();

  for (int large_size = max_chunk_size - 50; large_size <= max_chunk_size + 50; large_size++)
    {
      auto large_data = test_oos_utils::make_repeated_pattern_string (large_size);

      RECDES rec_in {};
      err = test_oos_utils::from_string_into_recdes (large_data, rec_in);
      ASSERT_EQ (err, NO_ERROR);

      OID oid = OID_INITIALIZER;
      err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid);
      ASSERT_EQ (err, NO_ERROR);

      RECDES rec_out {};
      err = test_oos_utils::oos_read_with_alloc (thread_p, oid, rec_out);
      ASSERT_EQ (err, NO_ERROR);
      ASSERT_EQ (strlen (rec_out.data), strlen (large_data.c_str ()));
      ASSERT_STREQ (rec_out.data, rec_in.data);

      recdes_free_data_area (&rec_in);
      recdes_free_data_area (&rec_out);
    }
}

// ============================================================================
// TC: Same-page insertion
// ============================================================================
TEST (OosServerTest, ShouldInsertIntoSamePage)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  RECDES rec_in1 {};
  RECDES rec_in2 {};
  RECDES rec_out1 {};
  RECDES rec_out2 {};
  {
    test_oos_utils::auto_freed_recdes_ptr defer_free_rec_in1 (&rec_in1, recdes_free_data_area);
    test_oos_utils::auto_freed_recdes_ptr defer_free_rec_in2 (&rec_in2, recdes_free_data_area);
    test_oos_utils::auto_freed_recdes_ptr defer_free_rec_out1 (&rec_out1, recdes_free_data_area);
    test_oos_utils::auto_freed_recdes_ptr defer_free_rec_out2 (&rec_out2, recdes_free_data_area);

    err = test_oos_utils::from_string_into_recdes ("first string", rec_in1);
    ASSERT_EQ (err, NO_ERROR);

    err = test_oos_utils::from_string_into_recdes ("second string again", rec_in2);
    ASSERT_EQ (err, NO_ERROR);

    OID oid1 = OID_INITIALIZER;
    err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in1, oid1);
    ASSERT_EQ (err, NO_ERROR);

    OID oid2 = OID_INITIALIZER;
    err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in2, oid2);
    ASSERT_EQ (err, NO_ERROR);

    err = test_oos_utils::oos_read_with_alloc (thread_p, oid1, rec_out1);
    ASSERT_EQ (err, NO_ERROR);
    ASSERT_STREQ (rec_out1.data, rec_in1.data);

    err = test_oos_utils::oos_read_with_alloc (thread_p, oid2, rec_out2);
    ASSERT_EQ (err, NO_ERROR);
    ASSERT_STREQ (rec_out2.data, rec_in2.data);

    /* small records should land on the same page */
    ASSERT_EQ (oid1.pageid, oid2.pageid);
    ASSERT_EQ (oid1.volid, oid2.volid);
  }
}

// ============================================================================
// TC: oos_get_length
// ============================================================================
TEST (OosServerTest, OosGetLengthWithinPage)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  const std::string data = "Hello, this is test data for oos_get_length!";
  RECDES rec_in {};
  err = test_oos_utils::from_string_into_recdes (data, rec_in);
  ASSERT_EQ (err, NO_ERROR);

  OID oid = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid);
  ASSERT_EQ (err, NO_ERROR);

  INT64 length = oos_get_length (thread_p, oid);
  ASSERT_EQ (length, rec_in.length);

  recdes_free_data_area (&rec_in);
}

TEST (OosServerTest, OosGetLengthAcrossPages)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  const int large_size = 160 * 1024;
  auto large_data = test_oos_utils::make_repeated_pattern_string (large_size);

  RECDES rec_in {};
  err = test_oos_utils::from_string_into_recdes (large_data, rec_in);
  ASSERT_EQ (err, NO_ERROR);

  OID oid = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid);
  ASSERT_EQ (err, NO_ERROR);

  INT64 length = oos_get_length (thread_p, oid);
  ASSERT_EQ (length, rec_in.length);

  recdes_free_data_area (&rec_in);
}

TEST (OosServerTest, OosGetLengthAroundMaxChunkSize)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  const int max_chunk_size = bridge_oos_get_max_chunk_size_within_page ();

  for (int size = max_chunk_size - 5; size <= max_chunk_size + 5; size++)
    {
      auto data = test_oos_utils::make_repeated_pattern_string (size);

      RECDES rec_in {};
      err = test_oos_utils::from_string_into_recdes (data, rec_in);
      ASSERT_EQ (err, NO_ERROR);

      OID oid = OID_INITIALIZER;
      err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid);
      ASSERT_EQ (err, NO_ERROR);

      INT64 length = oos_get_length (thread_p, oid);
      ASSERT_EQ (length, rec_in.length);

      recdes_free_data_area (&rec_in);
    }
}

// ============================================================================
// TC: OOS inline format [OID(8B) + length(8B) + identity stamp(8B)]
// ============================================================================
TEST (OosServerTest, OosInlineFormatWriteAndReadBack)
{
  /* [OOS OID (8B) | full length (8B) | identity stamp (8B, a LOG_LSA packed into one bigint)] */
  ASSERT_EQ (OR_OOS_INLINE_SIZE, OR_OID_SIZE + OR_BIGINT_SIZE + OR_OOS_IDENTITY_STAMP_SIZE);
  ASSERT_EQ (OR_OOS_INLINE_SIZE, 24);

  char buf_data[OR_OOS_INLINE_SIZE];
  OR_BUF write_buf;
  or_init (&write_buf, buf_data, OR_OOS_INLINE_SIZE);

  OID test_oid;
  test_oid.pageid = 42;
  test_oid.slotid = 7;
  test_oid.volid = 3;
  DB_BIGINT test_length = 160 * 1024;
  const LOG_LSA test_identity_stamp (0xC0FFEE, 42);

  or_put_oid (&write_buf, &test_oid);
  or_put_bigint (&write_buf, test_length);
  or_put_bigint (&write_buf, oos_pack_identity_stamp (test_identity_stamp));

  ASSERT_EQ (write_buf.ptr - buf_data, OR_OOS_INLINE_SIZE);

  OR_BUF read_buf;
  or_init (&read_buf, buf_data, OR_OOS_INLINE_SIZE);

  OID read_oid;
  or_get_oid (&read_buf, &read_oid);
  ASSERT_EQ (read_oid.pageid, test_oid.pageid);
  ASSERT_EQ (read_oid.slotid, test_oid.slotid);
  ASSERT_EQ (read_oid.volid, test_oid.volid);

  int rc = NO_ERROR;
  DB_BIGINT read_length = or_get_bigint (&read_buf, &rc);
  ASSERT_EQ (rc, NO_ERROR);
  ASSERT_EQ (read_length, test_length);

  const LOG_LSA read_identity_stamp = oos_unpack_identity_stamp (or_get_bigint (&read_buf, &rc));
  ASSERT_EQ (rc, NO_ERROR);
  ASSERT_TRUE (LSA_EQ (&read_identity_stamp, &test_identity_stamp));
  ASSERT_EQ (read_buf.ptr - buf_data, OR_OOS_INLINE_SIZE);
}

TEST (OosServerTest, OosInlineFormatWithRealOosInsert)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  const int data_size = 2048;
  auto data = test_oos_utils::make_repeated_pattern_string (data_size);

  RECDES rec_in {};
  err = test_oos_utils::from_string_into_recdes (data, rec_in);
  ASSERT_EQ (err, NO_ERROR);

  OID oos_oid = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oos_oid);
  ASSERT_EQ (err, NO_ERROR);

  /* Build the OOS inline stub: [OOS OID (8B) + length (8B) + identity stamp (8B)] */
  LOG_LSA oos_identity_stamp = NULL_LSA;
  ASSERT_EQ (oos_get_identity_stamp (thread_p, oos_oid, &oos_identity_stamp), NO_ERROR);

  char inline_buf[OR_OOS_INLINE_SIZE];
  OR_BUF write_buf;
  or_init (&write_buf, inline_buf, OR_OOS_INLINE_SIZE);
  or_put_oid (&write_buf, &oos_oid);
  or_put_bigint (&write_buf, (DB_BIGINT) rec_in.length);
  or_put_bigint (&write_buf, oos_pack_identity_stamp (oos_identity_stamp));

  /* Read back OID and length from inline data */
  OR_BUF read_buf;
  or_init (&read_buf, inline_buf, OR_OOS_INLINE_SIZE);

  OID read_oid;
  or_get_oid (&read_buf, &read_oid);
  ASSERT_EQ (read_oid.pageid, oos_oid.pageid);
  ASSERT_EQ (read_oid.slotid, oos_oid.slotid);
  ASSERT_EQ (read_oid.volid, oos_oid.volid);

  int rc = NO_ERROR;
  DB_BIGINT read_length = or_get_bigint (&read_buf, &rc);
  ASSERT_EQ (rc, NO_ERROR);
  ASSERT_EQ (read_length, (DB_BIGINT) rec_in.length);

  INT64 oos_length = oos_get_length (thread_p, oos_oid);
  ASSERT_EQ (read_length, (DB_BIGINT) oos_length);

  RECDES rec_out {};
  err = test_oos_utils::oos_read_with_alloc (thread_p, oos_oid, rec_out);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_EQ (read_length, (DB_BIGINT) rec_out.length);

  recdes_free_data_area (&rec_in);
  recdes_free_data_area (&rec_out);
}

TEST (OosServerTest, OosInlineLengthMatchesAcrossPages)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  const int max_chunk_size = bridge_oos_get_max_chunk_size_within_page ();

  int test_sizes[] = { 512, max_chunk_size - 1, max_chunk_size, max_chunk_size + 1, 160 * 1024 };

  for (int data_size : test_sizes)
    {
      auto data = test_oos_utils::make_repeated_pattern_string (data_size);

      RECDES rec_in {};
      err = test_oos_utils::from_string_into_recdes (data, rec_in);
      ASSERT_EQ (err, NO_ERROR);

      OID oos_oid = OID_INITIALIZER;
      err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oos_oid);
      ASSERT_EQ (err, NO_ERROR);

      LOG_LSA oos_identity_stamp = NULL_LSA;
      ASSERT_EQ (oos_get_identity_stamp (thread_p, oos_oid, &oos_identity_stamp), NO_ERROR);

      char inline_buf[OR_OOS_INLINE_SIZE];
      OR_BUF write_buf;
      or_init (&write_buf, inline_buf, OR_OOS_INLINE_SIZE);
      or_put_oid (&write_buf, &oos_oid);
      or_put_bigint (&write_buf, (DB_BIGINT) rec_in.length);
      or_put_bigint (&write_buf, oos_pack_identity_stamp (oos_identity_stamp));

      OR_BUF read_buf;
      or_init (&read_buf, inline_buf, OR_OOS_INLINE_SIZE);
      OID read_oid;
      or_get_oid (&read_buf, &read_oid);

      int rc = NO_ERROR;
      DB_BIGINT inline_length = or_get_bigint (&read_buf, &rc);
      ASSERT_EQ (rc, NO_ERROR);
      ASSERT_EQ (inline_length, (DB_BIGINT) rec_in.length) << "Failed for data_size=" << data_size;

      INT64 io_length = oos_get_length (thread_p, oos_oid);
      ASSERT_EQ (inline_length, (DB_BIGINT) io_length) << "Failed for data_size=" << data_size;

      RECDES rec_out {};
      err = test_oos_utils::oos_read_with_alloc (thread_p, oos_oid, rec_out);
      ASSERT_EQ (err, NO_ERROR);
      ASSERT_EQ (inline_length, (DB_BIGINT) rec_out.length) << "Failed for data_size=" << data_size;

      recdes_free_data_area (&rec_in);
      recdes_free_data_area (&rec_out);
    }
}

TEST (OosServerTest, FindVfidWithCreateDoesNotBlockOnReadLatchedHeaderWhenOosExists)
{
  const OID class_oid = find_db_user_class_oid ();
  ASSERT_FALSE (OID_ISNULL (&class_oid));

  HFID hfid;
  HFID_SET_NULL (&hfid);
  ASSERT_EQ (xheap_create (thread_p, &hfid, &class_oid, false), NO_ERROR);
  scope_exit destroy_heap ([&] () noexcept
  {
    if (!HFID_IS_NULL (&hfid))
      {
	(void) xheap_destroy (thread_p, &hfid, &class_oid);
	(void) xtran_server_commit (thread_p, false);
      }
  });

  VFID oos_vfid = VFID_INITIALIZER;
  ASSERT_TRUE (heap_oos_find_vfid (thread_p, &hfid, &oos_vfid, true));
  ASSERT_FALSE (VFID_ISNULL (&oos_vfid));

  struct lookup_result
  {
    std::atomic<bool> done { false };
    bool ok = false;
    VFID found = VFID_INITIALIZER;
  } result;

  /* Hold a READ latch on the heap header page on this thread while a worker calls heap_oos_find_vfid(..., true).
   * If docreate=true took a WRITE latch unconditionally, the worker would block until timeout/deadlock. */
  auto *pool = thread_create_worker_pool<cubthread::stats_t::on> (1, 1, "oos-find-vfid-reader",
	       thread_get_entry_manager (), true);
  ASSERT_NE (pool, nullptr);
  scope_exit destroy_pool ([&] () noexcept
  {
    thread_get_manager ()->destroy_worker_pool (pool);
  });

  VPID hdr_vpid = { hfid.hpgid, hfid.vfid.volid };
  PAGE_PTR hdr_page = pgbuf_fix (thread_p, &hdr_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  ASSERT_NE (hdr_page, nullptr);
  scope_exit unfix_hdr ([&] () noexcept
  {
    if (hdr_page != nullptr)
      {
	pgbuf_unfix_and_init (thread_p, hdr_page);
      }
  });

  auto *task = new cubthread::entry_callable_task ([hfid, &result] (cubthread::entry &e)
  {
    result.ok = heap_oos_find_vfid (&e, &hfid, &result.found, true);
    result.done.store (true, std::memory_order_release);
  });
  thread_get_manager ()->push_task (pool, task);

  for (int i = 0; i < 500 && !result.done.load (std::memory_order_acquire); ++i)
    {
      std::this_thread::sleep_for (std::chrono::milliseconds (10));
    }

  EXPECT_TRUE (result.done.load (std::memory_order_acquire))
      << "heap_oos_find_vfid(docreate=true) blocked behind a READ latch even though OOS file exists";
  EXPECT_TRUE (result.ok);
  EXPECT_TRUE (VFID_EQ (&result.found, &oos_vfid));
}

TEST (OosServerTest, ConcurrentSectorReserveUnreserveAndOosReadsStayConsistent)
{
  ASSERT_TRUE (bridge_disk_stab_cache_is_ready (0));

  VFID live_vfid = VFID_INITIALIZER;
  ASSERT_EQ (oos_create_file (thread_p, live_vfid), NO_ERROR);
  const std::string live_payload = make_filled_payload (4096, 'L');
  RECDES live_rec {};
  scope_exit free_live_rec ([&] ()
  {
    recdes_free_data_area (&live_rec);
  });
  ASSERT_EQ (test_oos_utils::from_string_into_recdes (live_payload, live_rec), NO_ERROR);
  OID live_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, live_vfid, live_rec, live_oid), NO_ERROR);
  recdes_free_data_area (&live_rec);
  oos_chain_ref live_ref {};
  ASSERT_EQ (test_oos_utils::oos_current_chain_ref (thread_p, live_oid, live_ref), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  worker_pool_type<> *pool = thread_create_worker_pool (2, 2, "oos_sect_readers", thread_get_entry_manager ());
  ASSERT_NE (pool, nullptr);

  std::atomic<bool> stop { false };
  std::atomic<int> reader_errors { 0 };
  std::atomic<int> reader_reads[2] = { { 0 }, { 0 } };
  std::promise<void> started[2];
  std::future<void> started_futures[2] = { started[0].get_future (), started[1].get_future () };
  std::promise<void> done[2];
  std::future<void> futures[2] = { done[0].get_future (), done[1].get_future () };
  int launched = 0;

  scope_exit pool_cleanup ([&] ()
  {
    stop.store (true, std::memory_order_release);
    for (int j = 0; j < launched; j++)
      {
	futures[j].wait ();
      }
    if (pool != nullptr)
      {
	thread_get_manager ()->destroy_worker_pool (pool);
	pool = nullptr;
      }
  });

  for (int w = 0; w < 2; w++)
    {
      auto reader_fn = [ &, w] (cubthread::entry &ctx)
      {
	const int saved_tran = ctx.tran_index;
	ctx.tran_index = LOG_SYSTEM_TRAN_INDEX;
	bool signaled_start = false;
	scope_exit cleanup ([&] ()
	{
	  if (!signaled_start)
	    {
	      started[w].set_value ();
	    }
	  er_clear ();
	  ctx.tran_index = saved_tran;
	  done[w].set_value ();
	});

	std::string buf (live_payload.size () + 1, '?');
	signaled_start = true;
	started[w].set_value ();
	while (!stop.load (std::memory_order_acquire))
	  {
	    if (disk_is_page_sector_reserved (&ctx, live_oid.volid, live_oid.pageid) != DISK_VALID)
	      {
		reader_errors.fetch_add (1, std::memory_order_relaxed);
		break;
	      }
	    if (oos_read (&ctx, live_ref, oos_buffer (buf.data (), buf.size ())) != NO_ERROR)
	      {
		reader_errors.fetch_add (1, std::memory_order_relaxed);
		break;
	      }
	    (void) disk_is_page_sector_reserved (&ctx, live_oid.volid, live_oid.pageid + 128);
	    reader_reads[w].fetch_add (1, std::memory_order_relaxed);
	  }
      };
      thread_get_manager ()->push_task (pool, new cubthread::entry_callable_task (std::move (reader_fn)));
      launched++;
    }

  for (int w = 0; w < 2; w++)
    {
      started_futures[w].wait ();
    }
  const int reads_before[2] =
  {
    reader_reads[0].load (std::memory_order_acquire),
    reader_reads[1].load (std::memory_order_acquire),
  };

  for (int iter = 0; iter < 60; iter++)
    {
      VFID churn_vfid = VFID_INITIALIZER;
      ASSERT_EQ (oos_create_file (thread_p, churn_vfid), NO_ERROR);
      RECDES rec {};
      scope_exit free_rec ([&] ()
      {
	recdes_free_data_area (&rec);
      });
      ASSERT_EQ (test_oos_utils::from_string_into_recdes (make_filled_payload (2048, 'C'), rec), NO_ERROR);
      OID oid = OID_INITIALIZER;
      ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, churn_vfid, rec, oid), NO_ERROR);
      recdes_free_data_area (&rec);
      ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
      EXPECT_EQ (disk_is_page_sector_reserved (thread_p, oid.volid, oid.pageid), DISK_VALID);

      ASSERT_EQ (oos_remove_file (thread_p, churn_vfid), NO_ERROR);
      ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
      EXPECT_EQ (disk_is_page_sector_reserved (thread_p, oid.volid, oid.pageid), DISK_INVALID);

      if (iter >= 14
	  && (reader_errors.load (std::memory_order_acquire) != 0
	      || (reader_reads[0].load (std::memory_order_acquire) > reads_before[0]
		  && reader_reads[1].load (std::memory_order_acquire) > reads_before[1])))
	{
	  break;
	}
    }

  const int reads_after[2] =
  {
    reader_reads[0].load (std::memory_order_acquire),
    reader_reads[1].load (std::memory_order_acquire),
  };
  stop.store (true, std::memory_order_release);
  for (int w = 0; w < launched; w++)
    {
      futures[w].wait ();
    }
  launched = 0;
  thread_get_manager ()->destroy_worker_pool (pool);
  pool = nullptr;

  EXPECT_EQ (reader_errors.load (std::memory_order_relaxed), 0);
  EXPECT_GT (reads_after[0], reads_before[0]);
  EXPECT_GT (reads_after[1], reads_before[1]);
  EXPECT_EQ (disk_check (thread_p, false), DISK_VALID);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new ServerModeEnv ());
  ::testing::GTEST_FLAG (break_on_failure) = true;
  return RUN_ALL_TESTS ();
}
