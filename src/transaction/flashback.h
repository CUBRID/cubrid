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


/*
 * flashback.h
 *
 */

#ifndef _FLASHBACK_H_
#define _FLASHBACK_H_

#ident "$Id$"

#include <algorithm>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <queue>

#include "config.h"
#include "error_manager.h"
#include "file_io.h"
#include "log_lsa.hpp"
#include "memory_segment.h"
#include "thread_compat.hpp"
#include "oid.h"
#include "connection_defs.h"
#include "log_manager.h"

#define FLASHBACK_MAX_NUM_TRAN_TO_SUMMARY (prm_get_integer_value(PRM_ID_FLASHBACK_MAX_TRANSACTION))

/* Upper bound for the log-info batch size a single request may ask for. The
 * flashback utility asks for 5; this only has to be generous enough to never
 * constrain a legitimate client while bounding how far a crafted request can
 * drive log scanning past the range it asked for. */
#define FLASHBACK_MAX_NUM_LOGINFO_PER_REQUEST 1024

#define FLASHBACK_CHECK_AND_GET_SUMMARY(summary_list, trid, summary_entry) \
  do \
    { \
      auto iter = (summary_list).find (trid); \
      if (iter != (summary_list).end ()) \
        { \
          summary_entry = &(iter->second); \
        } \
      else \
        { \
          summary_entry = NULL; \
        } \
    } \
  while (0)

/* flashback summary information for each transaction generated in server side */
typedef struct flashback_summary_entry
{
  TRANID trid;
  char user[DB_MAX_USER_LENGTH + 1];
  time_t start_time;
  time_t end_time;
  int num_insert;
  int num_update;
  int num_delete;
  LOG_LSA start_lsa;
  LOG_LSA end_lsa;
  // *INDENT-OFF*
  cubmem::unordered_set<OID> classoid_set = cubmem::unordered_set<OID> (shmem_heap_id_unlimited (SHMEM_ID_CDC));
  // *INDENT-ON*
} FLASHBACK_SUMMARY_ENTRY;

#define OR_SUMMARY_ENTRY_SIZE_WITHOUT_CLASS   (OR_INT_SIZE \
                                              + DB_MAX_USER_LENGTH + MAX_ALIGNMENT \
                                              + OR_INT64_SIZE * 2 \
                                              + OR_INT_SIZE * 3 \
                                              + OR_LOG_LSA_ALIGNED_SIZE * 2 \
                                              + OR_INT_SIZE)

/* context for making summary information */
typedef struct flashback_summary_context
{
  LOG_LSA start_lsa;
  LOG_LSA end_lsa;
  char *user;
  int num_summary;
  int num_class;
  // *INDENT-OFF*
  cubmem::vector<OID> classoids = cubmem::vector<OID> (shmem_heap_id_unlimited (SHMEM_ID_CDC));
  cubmem::map<TRANID, FLASHBACK_SUMMARY_ENTRY> summary_list =
    cubmem::map<TRANID, FLASHBACK_SUMMARY_ENTRY> (shmem_heap_id_unlimited (SHMEM_ID_CDC));
  // *INDENT-ON*
} FLASHBACK_SUMMARY_CONTEXT;

typedef struct flashback_loginfo_context
{
  TRANID trid;
  char *user;
  LOG_LSA start_lsa;
  LOG_LSA end_lsa;
  int num_class;
  int forward;
  int num_loginfo;
  INT64 queue_size;		/* total length of the queued entries; can exceed INT_MAX for a huge transaction */
  OID invalid_class;
  // *INDENT-OFF*
  cubmem::unordered_set<OID> classoid_set = cubmem::unordered_set<OID> (shmem_heap_id_unlimited (SHMEM_ID_CDC));
  cubmem::queue<CDC_LOGINFO_ENTRY *> loginfo_queue = cubmem::queue<CDC_LOGINFO_ENTRY *> (shmem_heap_id_unlimited (SHMEM_ID_CDC));
  // *INDENT-ON*
} FLASHBACK_LOGINFO_CONTEXT;

extern int flashback_verify_time (THREAD_ENTRY * thread_p, time_t * start_time, time_t * end_time, LOG_LSA * start_lsa,
				  LOG_LSA * end_lsa);
extern char *flashback_pack_summary_entry (char *ptr, FLASHBACK_SUMMARY_CONTEXT context, int *num_summary);

extern int flashback_make_summary_list (THREAD_ENTRY * thread_p, FLASHBACK_SUMMARY_CONTEXT * context);

extern char *flashback_pack_loginfo (THREAD_ENTRY * thread_p, char *ptr, FLASHBACK_LOGINFO_CONTEXT context);
extern void flashback_free_loginfo_queue (THREAD_ENTRY * thread_p, FLASHBACK_LOGINFO_CONTEXT * context);
extern int flashback_initialize (THREAD_ENTRY * thread_p);

extern int flashback_make_loginfo (THREAD_ENTRY * thread_p, FLASHBACK_LOGINFO_CONTEXT * context);

extern LOG_PAGEID flashback_min_log_pageid_to_keep ();
extern bool flashback_is_needed_to_keep_archive ();
extern bool flashback_check_time_exceed_threshold (int *threshold);
extern bool flashback_is_loginfo_generation_finished (LOG_LSA * start_lsa, LOG_LSA * end_lsa);

extern void flashback_set_min_log_pageid_to_keep (THREAD_ENTRY * thread_p, LOG_LSA * lsa);
extern void flashback_set_request_done_time ();
extern void flashback_set_status_active ();
extern void flashback_set_status_inactive ();
extern bool flashback_begin_request (THREAD_ENTRY * thread_p);
extern void flashback_end_request (THREAD_ENTRY * thread_p);
extern void flashback_set_session_range (THREAD_ENTRY * thread_p, const LOG_LSA * start_lsa, const LOG_LSA * end_lsa);
extern void flashback_set_issued_lsa (THREAD_ENTRY * thread_p, const LOG_LSA * start_lsa, const LOG_LSA * end_lsa);
extern bool flashback_check_resume_lsa (THREAD_ENTRY * thread_p, const LOG_LSA * start_lsa, const LOG_LSA * end_lsa);
extern void flashback_reset_if_owner (THREAD_ENTRY * thread_p);

#endif /* _FLASHBACK_H_ */
