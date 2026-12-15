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
 * query_dump.h - Query processor printer
 */

#ifndef _QUERY_DUMP_H_
#define _QUERY_DUMP_H_

#include "dbtype_def.h"
#include "storage_common.h"

#include <cstdio>

// forward definitions
struct trace_json_t;
struct xasl_node;

extern bool qdump_print_xasl (xasl_node * xasl);
#if defined (SERVER_MODE)
extern void qdump_begin_stats (void);
extern void qdump_print_stats_json (xasl_node * xasl_p, trace_json_t * parent);
extern void qdump_print_stats_text (FILE * fp, xasl_node * xasl_p, int indent);
/* the server's part of the trace's plan section (;plan detail): each node's EXPR_COMPILE lines */
extern void qdump_print_plan_detail_text (FILE * fp, xasl_node * xasl_p, int indent);
/* the EXPR_COMPILE lines of one XASL node; tag (may be NULL) is appended to every summary
 * line, e.g. " [px worker]" when a parallel worker's clone is listed */
extern void qdump_print_expr_compile_text (FILE * fp, xasl_node * xasl_p, int indent, const char *tag);
#endif /* SERVER_MODE */
extern const char *qdump_operator_type_string (OPERATOR_TYPE optype);
extern const char *qdump_arith_operator_string (OPERATOR_TYPE opcode);
extern const char *qdump_arith_opcode_name (OPERATOR_TYPE opcode);
extern const char *qdump_default_expression_string (DB_DEFAULT_EXPR_TYPE default_expr_type);

#endif /* _QUERY_DUMP_H_ */
