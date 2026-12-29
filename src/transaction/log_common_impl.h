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
 * log implementation common part to server/client modules.
 */

#ifndef _LOG_COMMON_IMPL_H_
#define _LOG_COMMON_IMPL_H_

#include "file_io.h"
#include "log_comm.h"
#include "log_lsa.hpp"
#include "log_record.hpp"
#include "recovery.h"
#include "release_string.h"
#include "storage_common.h"
#include "system.h"

/************************************************************************/
/* Section shared with client... TODO: remove any code accessing log    */
/* module on client. Most are used by log_writer.c and log_applier.c    */
/************************************************************************/

/* Uses 0xff to fills up the page, before writing in it. This helps recovery to detect the end of the log in
 * case of log page corruption, caused by partial page flush. Thus, at recovery analysis, we can easily
 * detect the last valid log record - the log record having NULL_LSA (0xff) in its forward address field.
 * If we do not use 0xff, a corrupted log record will be considered valid at recovery, thus affecting
 * the database consistency.
 */
#define LOG_PAGE_INIT_VALUE 0xff

#define NUM_NORMAL_TRANS (prm_get_integer_value (PRM_ID_CSS_MAX_CLIENTS))
#define NUM_SYSTEM_TRANS 1
#define NUM_NON_SYSTEM_TRANS (css_get_max_conn ())
/* Transactions that can work at once: the connections and the system transaction. Sizes what scales with the work
 * (page buffer LRU lists, list cache, object lock hash), not the tables indexed by transaction index. */
#define MAX_NTRANS \
  (NUM_NON_SYSTEM_TRANS + NUM_SYSTEM_TRANS)
/* Indices kept for 2PC branches that are prepared and wait for their decision. Such a branch keeps its index after its
 * client leaves, and the connection limit does not count it, so without these indices the branches could take every
 * index and leave none for the connection that delivers their decision. log_2pc_prepare_global_tran () refuses a
 * prepare beyond this. 0 in max_prepared_transactions takes 20 percent of max_clients. */
#define NUM_PREPARED_TRANS \
  (prm_get_integer_value (PRM_ID_MAX_PREPARED_TRANSACTIONS) > 0 \
   ? prm_get_integer_value (PRM_ID_MAX_PREPARED_TRANSACTIONS) \
   : MAX (1, (NUM_NORMAL_TRANS * 2 + 9) / 10))
/* Indices kept, on top of NUM_PREPARED_TRANS, for another branch of a global transaction that has a branch prepared
 * already (two connections of one coordinator to this database). Failing such a prepare would abort a transaction
 * that only needs more than one slot here, so it gets one of these, but only of these: the global transaction id
 * cannot tell for sure that two branches belong together, so the exception needs a limit of its own. Such a branch is
 * rare (a coordinator that reaches this database by two server names), so these are a tenth of NUM_PREPARED_TRANS. */
#define NUM_PREPARED_SAME_GLOBAL_TRANS (MAX (1, (NUM_PREPARED_TRANS + 9) / 10))
/* Transaction indices the transaction table holds, and with it every table indexed by transaction index. */
#define MAX_NTRAN_INDICES \
  (MAX_NTRANS + NUM_PREPARED_TRANS + NUM_PREPARED_SAME_GLOBAL_TRANS)

#define VACUUM_NULL_LOG_BLOCKID -1

enum LOG_HA_FILESTAT
{
  LOG_HA_FILESTAT_CLEAR = 0,
  LOG_HA_FILESTAT_ARCHIVED = 1,
  LOG_HA_FILESTAT_SYNCHRONIZED = 2
};

#if !defined (NDEBUG) && !defined (WINDOWS)
extern int logtb_collect_local_clients (int **local_client_pids);
#endif /* !defined (NDEBUG) && !defined (WINDOWS) */

extern void logpb_strip_cdc_arv_num_from_header_page (void *page_ptr);

/************************************************************************/
/* End of part shared with client.                                      */
/************************************************************************/

#endif // _LOG_COMMON_IMPL_H_
