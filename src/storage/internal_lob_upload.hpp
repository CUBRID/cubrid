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

#ifndef _INTERNAL_LOB_UPLOAD_HPP_
#define _INTERNAL_LOB_UPLOAD_HPP_

#include "dbtype_def.h"
#include "internal_lob_file.hpp"
#include "internal_lob_unit.hpp"
#include "memory_segment.h"
#include "memory_private_allocator.hpp"
#include "storage_common.h"
#include "thread_compat.hpp"

#include <list>
#include <mutex>
#include <unordered_map>
#include <vector>

class internal_lob_upload_store
{
  public:
    explicit internal_lob_upload_store (cubmem::heap_id heap_id);
    ~internal_lob_upload_store ();

    cubmem::heap_id get_heap_id () const noexcept
    {
      return m_heap_id;
    }

    int begin (DB_TYPE type, DB_BIGINT data_length, DB_BIGINT logical_length, INT64 &token, INT64 owner = 0);
    int append (INT64 token, const char *data, int data_size);
    int end (INT64 token);
    int abort (INT64 token);
    int release (INT64 token);
    void abort_owner (INT64 owner);
    int consume (THREAD_ENTRY *thread_p, INT64 token, const OID *class_oid, DB_TYPE expected_type,
		 INTERNAL_LOB_LOCATOR &locator);

  private:
    /* Uploads under a sector share a spool, since a temp file reserves a whole sector; a new one starts once the
     * last reaches a sector, and one is dropped with the last range in it.  The values a query stages share one
     * spool of any size, as they would share its list file. */
    struct shared_spool
    {
      internal_lob_temp_spool spool;
      INT64 owner = 0;		/* the query whose values it holds, or 0 */
      int live = 0;		/* payloads with a range in spool */
    };
    using shared_list = cubmem::list<shared_spool>;

    /* A piece of a value a query stages, stored compressed when that is shorter.  Pieces of the values that workers
     * stage at the same time interleave in the spool, so each knows its place. */
    struct block
    {
      DB_BIGINT start;		/* in the shared spool */
      internal_lob_unit_header header;
    };

    struct payload
    {
      explicit payload (cubmem::heap_id heap_id) noexcept
	: blocks (heap_id)
      {
      }

      DB_TYPE type = DB_TYPE_NULL;
      DB_BIGINT data_length = 0;
      DB_BIGINT logical_length = 0;
      DB_BIGINT received = 0;
      bool complete = false;
      INT64 owner = 0;		/* the query a server function staged it for (no session limit), or 0 */
      int use_count = 0;	/* consume () calls currently reading this payload (a reused token may be
				 * consumed by more than one row at once), or the append () writing its blocks */
      bool pending_erase = false;	/* abort () or release () arrived while use_count > 0; the
					 * erase is deferred to the moment the last consume () finishes */
      internal_lob_temp_spool spool;	/* a payload of a sector or more alone, so erasing it returns its pages */
      bool in_shared = false;	/* the payload is [base, base + received) of shared->spool instead */
      shared_list::iterator shared;
      DB_BIGINT base = 0;
      cubmem::vector<block> blocks;	/* of a query's value, in place of that range */
    };
    using payload_map = cubmem::unordered_map<INT64, payload>;

    /* Drops one payload with its own spool or its shared range.  Caller holds m_mutex. */
    payload_map::iterator erase (payload_map::iterator it);
    void leave_shared (payload_map::iterator it);
    int move_to_own_spool (payload_map::iterator it);
    int append_to (internal_lob_temp_spool &spool, const char *data, int size);
    int append_blocks (payload &staged, const char *data, int size);

    struct block_reader;
    static int read_blocks (void *ctx, DB_BIGINT offset, char *buf, int size);

    std::mutex m_mutex;
    cubmem::heap_id m_heap_id;
    INT64 m_next_token;
    payload_map m_payloads;
    shared_list m_shared;	/* the spools of queries come first */
    INT64 m_shared_writer;	/* the payload still being written at the end of m_shared.back (), or 0 */
    DB_BIGINT m_staged_bytes;	/* bytes in the spools above, released ranges still in a shared one too; checked
				 * against the session limit */
};

#endif /* _INTERNAL_LOB_UPLOAD_HPP_ */
