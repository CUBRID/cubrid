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

//
// log_prior_inflight - the in-flight window over the prior list
//
//    A bounded, LSA-ordered ring of the MVCC undo nodes staged in the prior list but not copied into the
//    log page buffer yet. A reader chasing a previous version reads the undo image from the staged node
//    instead of forcing a drain first.
//
//    And the memory of the nodes: chunks that a thread cuts its nodes from, that whoever drains the prior list
//    gives back, and that are used again once no reader can hold a node of them.
//
//    The protocol and its memory ordering are in log_prior_inflight.cpp.
//

#ifndef _LOG_PRIOR_INFLIGHT_HPP_
#define _LOG_PRIOR_INFLIGHT_HPP_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Wrong module
#endif

#include "log_append.hpp"
#include "log_lsa.hpp"
#include "log_record.hpp"
#include "thread_compat.hpp"

namespace lockfree
{
  namespace tran
  {
    class descriptor;
  } // namespace tran
} // namespace lockfree

/* What a reader holds between pin_lookup () and unpin (). NULL = nothing pinned. */
using LOG_PRIOR_INFLIGHT_PIN = lockfree::tran::descriptor *;

/* Lifetime of the log page buffer pool. Called under LOG_CS write mode from logpb_initialize_pool () /
 * logpb_finalize_pool (), both idempotent. While down, registration is skipped and readers drain.
 * finalize () requires that no reader is between pin_lookup () and unpin (). */
void log_prior_inflight_initialize ();
void log_prior_inflight_finalize ();

/* Only what prev_version_lsa can point at is worth staging. An MVCC insert logs a registrable type but
 * carries no undo image - udata stays NULL - and no version chain reaches it, so the udata check has to
 * stay: staging one spends a slot on a node nothing reads, and reading one dereferences NULL in
 * log_get_undo_record_from_data (). An unregistered node is always safe; a reader that wants it drains. */
inline bool
log_prior_inflight_is_registrable (const LOG_PRIOR_NODE *node)
{
  if (node->udata == NULL)
    {
      return false;
    }

  return LOG_IS_MVCC_OP_UNDO_RECORD_TYPE (node->log_header.type);
}

/* Append path, under prior_lsa_mutex. Leaves the node out when it is not registrable, when the window is down
 * and when the ring is full: a reader that wants it drains. */
void log_prior_inflight_register (const LOG_LSA &start_lsa, LOG_PRIOR_NODE *node);

/* Drain, in the LSA order register () used, before the node is given back. Only for a node with is_inflight. */
void log_prior_inflight_unlink (THREAD_ENTRY *thread_p, LOG_PRIOR_NODE *node);

/* Reader. Returns the staged node at lsa, pinned, or NULL. A non-NULL result must be unpinned with the
 * pin this filled in. */
LOG_PRIOR_NODE *log_prior_inflight_pin_lookup (THREAD_ENTRY *thread_p, const LOG_LSA &lsa,
    LOG_PRIOR_INFLIGHT_PIN &pin);
void log_prior_inflight_unpin (LOG_PRIOR_INFLIGHT_PIN &pin);

/* Maps the chunks that let a thread go on when the system has no memory; before the first record. */
int log_prior_pool_initialize ();

/* A node with room for its data header, undo and redo, cut from the chunk the thread has open. Never refused by a memory
 * limit: a rollback makes log records too. NULL with an error set only when no_memory lets it fail. With
 * LOG_PRIOR_WAIT_OR_STOP the node is appended before the thread asks for another. */
LOG_PRIOR_NODE *log_prior_node_alloc (THREAD_ENTRY *thread_p, LOG_RECTYPE rec_type, int data_header_length, int ulength,
				      int rlength, log_prior_no_memory no_memory);

/* Gives nodes back; neighbours of one chunk cost one atomic operation. A node may not be touched after add (). */
class log_prior_node_batch
{
  public:
    log_prior_node_batch () = default;
    ~log_prior_node_batch ()
    {
      send ();
    }
    log_prior_node_batch (const log_prior_node_batch &) = delete;
    log_prior_node_batch &operator= (const log_prior_node_batch &) = delete;

    void add (const LOG_PRIOR_NODE *node)
    {
      if (node->chunk != m_chunk)
	{
	  send ();
	  m_chunk = node->chunk;
	}
      m_count++;
    }

  private:
    void send ();

    log_prior_chunk *m_chunk = NULL;
    int m_count = 0;
};

/* The chunks that a row of nodes takes at most, in the order of add (). */
class log_prior_need
{
  public:
    static constexpr int CLASSES = 17;

    void add (int data_header_length, int ulength, int rlength);

  private:
    friend bool log_prior_reserve (THREAD_ENTRY *thread_p, const log_prior_need &need);

    size_t m_room = 0;
    int m_chunks[CLASSES] = {};
};

/* Sets chunks aside for the records of a commit while the transaction can still roll back. This thread takes them when the
 * system has no memory for another chunk; log_prior_reserve_record () does it for one large record. false with an error
 * set, and nothing set aside, when it has none now. keep_one leaves a single chunk of the common size with the
 * thread, so that a short commit does not visit the pool. */
bool log_prior_reserve (THREAD_ENTRY *thread_p, const log_prior_need &need);
void log_prior_release_reserve (THREAD_ENTRY *thread_p, bool keep_one);

/* Memory of one owner in chunks of the same pool, given back as a whole. NULL with an error set without memory. */
char *log_prior_chunk_list_alloc (log_prior_chunk *&list, size_t size, bool bypass_limit = false);
void log_prior_chunk_list_free (log_prior_chunk *&list);

/* The thread cuts no more nodes from its open chunk, if it has one. */
void log_prior_chunk_close (log_prior_chunk *&chunk);

/* Unmaps the free chunks that no thread needed since the last call, all of them near the memory limit. */
void log_prior_pool_trim ();
void log_prior_pool_trim_trylock ();

/* Bytes of the chunks in use, and of the free ones. */
size_t log_prior_pool_get_bytes (size_t &free_bytes);
size_t log_prior_pool_get_mapped_bytes_relaxed ();

#endif // !_LOG_PRIOR_INFLIGHT_HPP_
