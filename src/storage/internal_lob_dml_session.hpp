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

#ifndef _INTERNAL_LOB_DML_SESSION_HPP_
#define _INTERNAL_LOB_DML_SESSION_HPP_

#include "internal_lob_file.hpp"
#include "internal_lob_dml_protocol.hpp"
#include "log_lsa.hpp"
#include "memory_private_allocator.hpp"
#include "thread_entry.hpp"
#include "stream_session.hpp"
#include "internal_lob_stream_kind.h"

#include <cstddef>
#include <cstdint>
#include <vector>

/* SEND_DATA frame: fixed slot id + absolute byte offset followed by opaque LOB bytes. */
#define INTERNAL_LOB_DML_FRAME_HEADER_SIZE (OR_INT_SIZE + OR_INT64_SIZE)

/*
 * Replication bookkeeping of an Internal LOB value written ahead of its row.  The row's heap insert resets
 * thread_p->oos_oids and the oos_insert_lsa_queue, so the value's entries are captured right after writing
 * (mark before, capture after) and restored while the row is inserted, or the slave never sees the chunks.
 */
struct internal_lob_repl_tracking
{
  cubmem::vector<cubthread::entry::oos_published_ref> oids { shmem_heap_id_unlimited (SHMEM_ID_SESSION_TABLE) };
  cubmem::vector<LOG_LSA> lsas { shmem_heap_id_unlimited (SHMEM_ID_SESSION_TABLE) };
  std::size_t oid_start = 0;
  std::size_t lsa_start = 0;
};

extern int internal_lob_repl_tracking_mark (THREAD_ENTRY *thread_p, internal_lob_repl_tracking &tracking);
extern int internal_lob_repl_tracking_capture (THREAD_ENTRY *thread_p, internal_lob_repl_tracking &tracking);
extern int internal_lob_repl_tracking_restore (THREAD_ENTRY *thread_p, internal_lob_repl_tracking &tracking);

class internal_lob_dml_context
{
  public:
    virtual ~internal_lob_dml_context () {}

    virtual int receive_lob_chunk (THREAD_ENTRY *thread_p, int slot, DB_BIGINT offset, const char *data,
				   int data_len) = 0;
    virtual int consume_lob_slot (THREAD_ENTRY *thread_p, int slot, const OID *class_oid, DB_TYPE expected_type,
				  INTERNAL_LOB_LOCATOR &locator) = 0;
    virtual int finish_dml (THREAD_ENTRY *thread_p, std::int64_t &affected_rows) = 0;
    virtual void abort_dml (THREAD_ENTRY *thread_p) = 0;
};

/*
 * Reusable payload owner for DML execution contexts.  Payloads stay private to the active stream session;
 * finish_dml () validates every slot and runs execute_dml () while the session is still installed, so heap
 * insertion resolves a DML-slot marker from this context directly.  A slot whose target class is not known up
 * front (multi-table UPDATE) is spooled to a temp file, keeping server memory bounded by one chunk.
 */
using internal_lob_dml_slot_config_vec = cubmem::vector<internal_lob_dml_slot_config>;

class internal_lob_dml_staging_context : public internal_lob_dml_context
{
  public:
    explicit internal_lob_dml_staging_context (const internal_lob_dml_slot_config_vec &slot_configs);
    ~internal_lob_dml_staging_context () override;

    int init (THREAD_ENTRY *thread_p);
    int receive_lob_chunk (THREAD_ENTRY *thread_p, int slot, DB_BIGINT offset, const char *data,
			   int data_len) override;
    int consume_lob_slot (THREAD_ENTRY *thread_p, int slot, const OID *class_oid, DB_TYPE expected_type,
			  INTERNAL_LOB_LOCATOR &locator) override;
    int finish_dml (THREAD_ENTRY *thread_p, std::int64_t &affected_rows) override;
    void abort_dml (THREAD_ENTRY *thread_p) override;

  protected:
    virtual int execute_dml (THREAD_ENTRY *thread_p, std::int64_t &affected_rows) = 0;

  private:
    struct slot_state
    {
      internal_lob_dml_slot_config config;
      DB_BIGINT spool_base = -1;	/* non-direct staging: where the payload starts in m_spool */
      DB_BIGINT received = 0;
      DB_BIGINT read_offset = 0;
      INTERNAL_LOB_REVERSE_WRITER direct_writer = {};
      internal_lob_repl_tracking direct_tracking;
      bool direct_enabled = false;
      bool direct_adopted = false;
      bool direct_class_locked = false;	/* initialize_direct_slot () IX-locked config.class_oid */
    };

    int validate_slot (const slot_state &slot) const;
    int initialize_direct_slot (THREAD_ENTRY *thread_p, slot_state &slot);
    int finalize_direct_slot (THREAD_ENTRY *thread_p, slot_state &slot);
    int delete_unadopted_direct_slots (THREAD_ENTRY *thread_p);
    void unlock_direct_classes (THREAD_ENTRY *thread_p);
    void clear ();

    cubmem::vector<slot_state> m_slots { shmem_heap_id_unlimited (SHMEM_ID_SESSION_TABLE) };
    internal_lob_temp_spool m_spool;	/* non-direct payloads, one slot after another */
    bool m_initialized;
    bool m_finished;
    bool m_has_direct_slots;
};

/*
 * Server-owned COPY-style execution session for Internal LOB DML.  The context owns the DML execution state
 * and all LOB writers; the stream wrapper validates chunk framing and makes END complete the DML.
 */
class internal_lob_dml_session : public stream_session
{
  public:
    internal_lob_dml_session ();
    ~internal_lob_dml_session () override;

    int init (internal_lob_dml_context *context, int slot_count);
    int receive_chunk (THREAD_ENTRY *thread_p, const char *data, int data_len) override;
    int consume_lob_slot (THREAD_ENTRY *thread_p, int slot, const OID *class_oid, DB_TYPE expected_type,
			  INTERNAL_LOB_LOCATOR &locator);
    int finish (THREAD_ENTRY *thread_p, stream_result *result) override;
    void abort (THREAD_ENTRY *thread_p) override;

  private:
    internal_lob_dml_context *m_context;
    int m_slot_count;
    bool m_active;
};

#endif /* _INTERNAL_LOB_DML_SESSION_HPP_ */
