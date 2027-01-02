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
 * px_scan_pre_execution_info.hpp
 */

#ifndef _PX_SCAN_PRE_EXECUTION_INFO_HPP_
#define _PX_SCAN_PRE_EXECUTION_INFO_HPP_

#include "dbtype_def.h"
#include "memory_segment.h"
#include "storage_common.h"
#include "xasl.h"

#include <map>
#include <vector>

struct xasl_node;

namespace parallel_scan
{
  struct scan_info
  {
    OID oid;
    HFID hfid;
    BTID btid;
    QFILE_LIST_ID *list_id;
    TARGET_TYPE target_type;
    ACCESS_METHOD access_method;
    /* status / qualified_block: mutex-guarded. */
    SCAN_STATUS status;
    bool qualified_block;
  };

  /* renamed from XASL_ID to avoid colliding with the global XASL_ID (sha1 struct). */
  using XASL_NODE_ID = int;

  /* the CTEs a statement runs once before their readers: those in the aptr lists of its blocks, of the blocks those
   * hold and of the CTE bodies, never under a correlated subquery, which runs again per outer row */
  template <typename T>
  using px_sh_vec = cubmem::vector<T>;
  template <typename K, typename V>
  using px_sh_map = cubmem::map<K, V>;

  void collect_run_once_ctes (xasl_node *xasl, px_sh_vec<xasl_node *> &ctes);

  class pre_execution_info
  {
    public:
      explicit pre_execution_info (cubmem::heap_id heap_id = shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR));
      ~pre_execution_info();

      cubmem::heap_id heap_id () const noexcept
      {
	return m_heap_id;
      }

      int capture_pre_execution_info (xasl_node *head);
      scan_info get_scan_info (XASL_NODE_ID xasl_id)
      {
	return m_scan_infos[xasl_id];
      }
      void record_pre_execution_info (XASL_NODE_ID xasl_id, xasl_node *xptr);
      void apply_pre_execution_info (THREAD_ENTRY *thread_p, xasl_node *xptr);
      /* opens and starts one scan of a worker's clone below its driving scan, on the worker's thread */
      int open_inner_scan (THREAD_ENTRY *thread_p, xasl_node *clone_root, xasl_node *xptr, val_descr *vd,
			   QUERY_ID query_id);

      struct injected_precomp
      {
	xasl_node *subq;
	bool had_sq_cache;
	QFILE_LIST_ID saved_list_id;
      };

      /* precomputed scalar values, keyed by subquery xasl header.id; never operator[] (default-inserts NULL on miss) -- find/at/emplace only. */
      const DB_VALUE *find_precomp_val (XASL_NODE_ID subquery_id) const;
      int capture_precomp_vals (xasl_node *head);
      /* the leader's list of an uncorrelated table subquery it ran before the scan; workers only read it */
      QFILE_LIST_ID *find_precomp_list (XASL_NODE_ID subquery_id) const;
      /* inject captured precomputed scalar values and table subquery lists into a worker's cloned block (and any
       * enclosing parent blocks linked via precomp_parent) */
      int inject_precomp_into_clone (xasl_node *clone_block, px_sh_vec<injected_precomp> &out_injected) const;
      /* restore injected operands and reset subquery status before clone teardown / retirement */
      static void restore_precomp_in_clone (px_sh_vec<injected_precomp> &injected);

      /* the result lists of the CTEs the leader ran before the scan, keyed by the header.id of the CTE and of its
       * non-recursive part, the nodes their readers' list specs name; find only, as for the precomputed values */
      struct borrowed_cte
      {
	xasl_node *cte;
	XASL_STATUS cte_status;
	XASL_STATUS part_status;
	QFILE_LIST_ID *own_list_id;
	QFILE_LIST_ID *own_part_list_id;
      };
      QFILE_LIST_ID *find_cte_list (XASL_NODE_ID xasl_id) const;
      int capture_cte_lists (xasl_node *root);
      /* bind the leader's executed CTE lists into a worker's clone tree, and restore them before clone teardown */
      int bind_cte_lists (xasl_node *clone_root, px_sh_vec<borrowed_cte> &out_borrowed) const;
      static void restore_cte_lists (px_sh_vec<borrowed_cte> &borrowed);

    private:
      cubmem::heap_id m_heap_id;
      std::mutex m_mutex;
      px_sh_map <XASL_NODE_ID, scan_info> m_scan_infos;
      px_sh_map <XASL_NODE_ID, DB_VALUE> m_precomp_vals;
      px_sh_map <XASL_NODE_ID, QFILE_LIST_ID *> m_precomp_lists;
      px_sh_map <XASL_NODE_ID, QFILE_LIST_ID *> m_cte_lists;
  };
}

#endif /* _PX_SCAN_PRE_EXECUTION_INFO_HPP_ */
