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
 * scan_vector.hpp - Server-side S_VECTOR_SCAN (Iterative HNSW Scan + 2-Stage FP32 Re-ranking)
 */

#ifndef _SCAN_VECTOR_HPP_
#define _SCAN_VECTOR_HPP_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "scan_manager.h"

extern int scan_open_vector_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
				  bool mvcc_select_lock_needed, bool upddel_target_scan,
				  SCAN_OPERATION_TYPE scan_op_type, int fixed, int grouped,
				  QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval,
				  val_list_node * val_list, val_descr * vd,
				  const VECTOR_SCAN_SPEC * vector_spec,
				  OID * cls_oid, HFID * hfid,
				  regu_variable_list_node * regu_list_pred, PRED_EXPR * pr,
				  regu_variable_list_node * regu_list_rest,
				  int num_attrs_pred, ATTR_ID * attrids_pred, HEAP_CACHE_ATTRINFO * cache_pred,
				  int num_attrs_rest, ATTR_ID * attrids_rest, HEAP_CACHE_ATTRINFO * cache_rest);

extern int scan_start_vector_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
extern int scan_reset_vector_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
extern SCAN_CODE scan_next_vector_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
extern void scan_end_vector_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
extern void scan_close_vector_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
extern void scan_vector_clear_runtime (VECTOR_SCAN_ID * vsidp);

#endif /* _SCAN_VECTOR_HPP_ */
