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
 * px_merge_join_partition.hpp - range partitioning of the two sorted inputs of a merge join
 */

#ifndef _PX_MERGE_JOIN_PARTITION_HPP_
#define _PX_MERGE_JOIN_PARTITION_HPP_

#include "dbtype_def.h"
#include "memory_private_allocator.hpp"
#include "query_list.h"
#include "thread_compat.hpp"

#include <vector>

struct DOMAIN_COMPARE;
typedef struct val_descr VAL_DESCR;

namespace parallel_query
{
  namespace merge_join
  {
    /* one range boundary: join-key column values copied from a real input tuple */
    class partition_key
    {
      public:
	explicit partition_key (cubmem::heap_id heap_id = shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR))
	  : m_vals (heap_id)
	{
	}
	partition_key (const partition_key &) = delete;
	partition_key &operator= (const partition_key &) = delete;
	partition_key (partition_key &&other) noexcept;
	partition_key &operator= (partition_key &&other) noexcept;
	~partition_key ();

	void clear ();

	cubmem::vector<DB_VALUE> m_vals;
    };

    /* where a partition begins on one input list. jump-scan to m_pos re-reads that first tuple. */
    struct partition_start
    {
      QFILE_TUPLE_POSITION m_pos;
      bool m_exhausted;		/* no tuple with key > boundary: this and all later ranges are empty on this side */
    };

    /* B boundary keys split each list into B + 1 aligned ranges (-inf incl. NULL, k0], (k0, k1], ... Keys, not
     * positions: a duplicate group never straddles ranges; range i + 1 starts at starts[i] */
    struct merge_partitions
    {
      explicit merge_partitions (cubmem::heap_id heap_id = shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR))
	: m_boundaries (heap_id)
	, m_outer_starts (heap_id)
	, m_inner_starts (heap_id)
      {
      }
      cubmem::vector<partition_key> m_boundaries;
      cubmem::vector<partition_start> m_outer_starts;
      cubmem::vector<partition_start> m_inner_starts;
    };

    /* join-key layout of one input list: column positions (borrowed from the merge info) + domains */
    struct key_spec
    {
      const int *columns;
      cubmem::vector<TP_DOMAIN *> domains =
	      cubmem::vector<TP_DOMAIN *> (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
      int cnt;
      const QFILE_TUPLE_VALUE_TYPE_LIST *type_list;
    };

    int make_key_spec (const QFILE_LIST_ID *list_id, const int *columns, int cnt, key_spec &spec);

    /* reads the join-key columns of the slot rec (bound to spec.type_list) into vals; copy must be true when vals
     * outlive the page */
    int read_key (QFILE_TUPLE_RECORD *rec, const key_spec &spec, bool copy, DB_VALUE *vals);
    void clear_key (DB_VALUE *vals, int cnt);

    /* NULL == NULL here, unlike qexec_cmp_tpl_vals_merge: partitioning only needs "first key > boundary" and the
     * NULL prefix stays whole in range 0. DB_UNK = incomparable pair, callers fall back to the serial merge */
    DB_VALUE_COMPARE_RESULT cmp_keys (const DB_VALUE *left, const DB_VALUE *right, int cnt);

    bool is_applicable (const QFILE_LIST_MERGE_INFO &merge_info, const DOMAIN_COMPARE *compares,
			const QFILE_LIST_ID *outer_list_id, const QFILE_LIST_ID *inner_list_id);

    /* can_partition == false with NO_ERROR: no useful split (degree <= 1, collapsed boundaries, DB_UNK); use the
     * serial merge */
    int compute_partitions (THREAD_ENTRY *thread_p, QFILE_LIST_ID *outer_list_id, QFILE_LIST_ID *inner_list_id,
			    const QFILE_LIST_MERGE_INFO &merge_info, int degree, merge_partitions &result,
			    bool &can_partition);
  } /* namespace merge_join */
} /* namespace parallel_query */

#endif /* _PX_MERGE_JOIN_PARTITION_HPP_ */
