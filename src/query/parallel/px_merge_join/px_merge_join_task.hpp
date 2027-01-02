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
 * px_merge_join_task.hpp - per-range worker task of the parallel merge join
 */

#ifndef _PX_MERGE_JOIN_TASK_HPP_
#define _PX_MERGE_JOIN_TASK_HPP_

#if !defined (SERVER_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) */

#include "px_merge_join_partition.hpp"
#include "px_task_manager.hpp"
#include "query_list.h"
#include "memory_segment.h"
#include "thread_entry_task.hpp"

#include <vector>

namespace parallel_query
{
  namespace merge_join
  {
    using parallel_query::task_manager;
    using parallel_query::task_execution_guard;

    /* shared, read-only state of one parallel merge run (owned by the coordinator) */
    struct merge_manager
    {
      explicit merge_manager (cubmem::heap_id heap_id = shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR))
	: m_outputs (heap_id)
      {
      }
      QFILE_LIST_ID *m_outer_list_id;
      QFILE_LIST_ID *m_inner_list_id;
      QFILE_LIST_MERGE_INFO *m_merge_info;
      /* the leader's: the merge comparisons only read them, and the leader waits while the workers run */
      const DOMAIN_COMPARE *m_compares;
      const VAL_DESCR *m_vd;
      const merge_partitions *m_parts;
      cubmem::vector<QFILE_LIST_ID *> m_outputs;	/* one private output list per range, opened on the main thread */
      UINT64 *m_px_worker_stats;	/* one perf stat slice per range when stats are read, else NULL */

      UINT64 *get_worker_stats (int range_index) const;
    };

    /* merges one key range of the two sorted inputs into its private output list */
    class merge_task: public cubthread::entry_task
    {
      public:
	merge_task (task_manager &task_manager, merge_manager *manager, int range_index);
	void execute (cubthread::entry &thread_ref) override;
	void retire () override;

      private:
	task_manager &m_task_manager;
	merge_manager *m_manager;
	const int m_range_index;
    };
  } /* namespace merge_join */
} /* namespace parallel_query */

#endif /* _PX_MERGE_JOIN_TASK_HPP_ */
