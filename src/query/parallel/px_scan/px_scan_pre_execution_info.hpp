/*
 *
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

  class pre_execution_info
  {
    public:
      pre_execution_info();
      ~pre_execution_info();

      void capture_pre_execution_info (xasl_node *head);
      scan_info get_scan_info (XASL_NODE_ID xasl_id)
      {
	return m_scan_infos[xasl_id];
      }
      void record_pre_execution_info (XASL_NODE_ID xasl_id, xasl_node *xptr);
      void apply_pre_execution_info (xasl_node *xptr);
      /* opens and starts one scan of a worker's clone below its driving scan, on the worker's thread */
      int open_inner_scan (THREAD_ENTRY *thread_p, xasl_node *clone_root, xasl_node *xptr, val_descr *vd,
			   QUERY_ID query_id);

      struct injected_precomp
      {
	xasl_node *subq;
	bool had_sq_cache;
      };

      /* precomputed scalar values, keyed by subquery xasl header.id; never operator[] (default-inserts NULL on miss) -- find/at/emplace only. */
      const DB_VALUE *find_precomp_val (XASL_NODE_ID subquery_id) const;
      void capture_precomp_vals (xasl_node *head);
      /* the leader's list of an uncorrelated table subquery it ran before the scan; workers only read it */
      QFILE_LIST_ID *find_precomp_list (XASL_NODE_ID subquery_id) const;
      /* inject captured precomputed scalar values and table subquery lists into a worker's cloned block (and any
       * enclosing parent blocks linked via precomp_parent) */
      int inject_precomp_into_clone (xasl_node *clone_block, std::vector<injected_precomp> &out_injected) const;
      /* restore injected operands and reset subquery status before clone teardown / retirement */
      static void restore_precomp_in_clone (std::vector<injected_precomp> &injected);

    private:
      std::mutex m_mutex;
      std::map <XASL_NODE_ID, scan_info> m_scan_infos;
      std::map <XASL_NODE_ID, DB_VALUE> m_precomp_vals;
      std::map <XASL_NODE_ID, QFILE_LIST_ID *> m_precomp_lists;
  };
}

#endif /* _PX_SCAN_PRE_EXECUTION_INFO_HPP_ */
