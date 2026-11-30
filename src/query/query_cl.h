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
 * Query processor main interface
 */

#ifndef _QUERY_CL_H_
#define _QUERY_CL_H_

#include "parse_tree.h"

#if defined (SERVER_MODE)
#error Does not belong to server module
#endif /* defined (SERVER_MODE) */

// forward definition
struct compile_context;
struct xasl_stream;

extern int prepare_query (compile_context * context, xasl_stream * stream);
extern int execute_query (const XASL_ID * xasl_id, QUERY_ID * query_idp, int var_cnt, const DB_VALUE * varptr,
			  QFILE_LIST_ID ** list_idp, QUERY_FLAG flag, CACHE_TIME * clt_cache_time,
			  CACHE_TIME * srv_cache_time);
extern int execute_query_with_internal_lob_dml (const XASL_ID * xasl_id, QUERY_ID * query_idp, int var_cnt,
						const DB_VALUE * varptr, QFILE_LIST_ID ** list_idp, QUERY_FLAG flag,
						CACHE_TIME * clt_cache_time, CACHE_TIME * srv_cache_time,
						const OID * direct_class_oid, const bool * used_vars,
						const bool * direct_vars);
extern int check_client_internal_lob_dml_params (int var_cnt, const DB_VALUE * varptr, const bool * used_vars);

/* The LOB parameters a client-owned DML statement (trigger, view) runs with as uploads, since its records carry no
 * file source or slot: the host variables they stand in for, restored when the statement ends. */
typedef struct query_client_lob_uploads QUERY_CLIENT_LOB_UPLOADS;
struct query_client_lob_uploads
{
  int count;
  int *indexes;			/* host variables replaced by an upload */
  DB_VALUE *saved;		/* their own values */
  INT64 *tokens;
};
extern int query_upload_client_internal_lob_dml_params (int var_cnt, DB_VALUE * varptr, const bool * used_vars,
							QUERY_CLIENT_LOB_UPLOADS * uploads);
extern int query_end_client_internal_lob_dml_params (DB_VALUE * varptr, QUERY_CLIENT_LOB_UPLOADS * uploads, int error);
extern int query_set_one_shot_plan_key (compile_context * context);
extern void query_drop_one_shot_plan (const compile_context * context);
#if defined(CS_MODE)
extern bool query_is_internal_lob_file_source (const DB_VALUE * value);
extern int query_copy_without_unused_file_sources (int var_cnt, const DB_VALUE * varptr, const bool * used_vars,
						   DB_VALUE ** copy_out);
extern bool query_needs_internal_lob_dml_stream (int var_cnt, const DB_VALUE * varptr, const bool * used_vars,
						 const bool * direct_vars);
extern int prepare_and_execute_query_with_internal_lob_dml (char *stream, int stream_size, QUERY_ID * query_idp,
							    int var_cnt, const DB_VALUE * varptr,
							    QFILE_LIST_ID ** list_idp, QUERY_FLAG flag,
							    const OID * direct_class_oid, const bool * used_vars,
							    const bool * direct_vars);
#endif /* CS_MODE */
extern int prepare_and_execute_query (char *stream, int stream_size, QUERY_ID * query_id, int var_cnt,
				      DB_VALUE * varptr, QFILE_LIST_ID ** result, QUERY_FLAG flag);

#endif /* _QUERY_CL_H_ */
