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
 * jsp_cl.h - Java Stored Procedure Client Module Header
 *
 * Note:
 */

#ifndef _JSP_CL_H_
#define _JSP_CL_H_

#ident "$Id$"

#if defined (SERVER_MODE)
#error Does not belong to server module.
#endif /* SERVER_MODE */

#ifdef  __cplusplus
#include <vector>
#include <string>
#endif

#include "parse_tree.h"
#include "sp_constants.hpp"
#include "pl_signature.hpp"

int jsp_create_package (PARSER_CONTEXT * parser, PT_NODE * statement);
int jsp_alter_package (PARSER_CONTEXT * parser, PT_NODE * statement);
int jsp_drop_package (PARSER_CONTEXT * parser, PT_NODE * statement);

/*
 * Lines before a PL/CSQL block in the procedure of a block trigger.
 * The compiler subtracts it, so a line of an error is a line of the block.
 */
#define JSP_TRIGGER_BLOCK_LINE_OFFSET 2

namespace cubpl
{
  struct plcsql_correlation_use;
}

extern int jsp_create_stored_procedure (PARSER_CONTEXT * parser, PT_NODE * statement);
extern int jsp_create_system_generated_procedure (const char *create_sql, bool strings_have_no_escapes);
extern int jsp_check_trigger_block (const char *check_sql, MOP owner, const char *owner_name, const char **names,
				    int n_names, std::vector < cubpl::plcsql_correlation_use > &uses);
extern int jsp_drop_system_generated_procedure (const char *name);
extern int jsp_alter_stored_procedure (PARSER_CONTEXT * parser, PT_NODE * statement);
extern int alter_stored_procedure_code (PARSER_CONTEXT * parser, MOP sp_mop, const char *name, const char *owner_str,
					int sp_recompile);
extern int jsp_drop_stored_procedure (PARSER_CONTEXT * parser, PT_NODE * statement);
extern unsigned int jsp_sp_ddl_version (void);
extern void jsp_bump_sp_ddl_version (void);
extern int jsp_call_stored_procedure (PARSER_CONTEXT * parser, PT_NODE * statement);

extern int jsp_check_return_type_supported (DB_TYPE type);
extern int jsp_check_out_args_of_call (PARSER_CONTEXT * parser, PT_NODE * node);

extern int jsp_make_pl_signature (PARSER_CONTEXT * parser, PT_NODE * statement, PT_NODE * subquery_as_attr_list,
				  cubpl::pl_signature & signature);
extern int jsp_make_pl_args (PARSER_CONTEXT * parser, PT_NODE * node, int num_params, DB_SET * param_set,
			     cubpl::pl_signature & signature);

extern int jsp_is_existing_stored_procedure (const char *name);
extern int jsp_is_existing_package (const char *name);
extern bool jsp_is_lookup_failure (int error);
extern bool jsp_is_param_type_supported (DB_TYPE type);

extern char *jsp_get_owner_name (const char *name, char *buf, int buf_size);
extern int jsp_get_return_type (const char *name);
extern int jsp_get_sp_type (const char *name);
extern MOP jsp_find_stored_procedure (const char *name);
extern int jsp_check_execute_authorization (const MOP sp_obj);
extern int jsp_get_package_of_member (const MOP sp_obj, MOP * pkg_mop_p);
extern int jsp_is_system_generated_pkg (MOP pkg_mop, bool * is_system);
extern int jsp_is_system_generated_sp (MOP sp_mop, bool * is_system);
extern int jsp_resolve_routine (const char *name, MOP * sp_mop_p);
extern int jsp_find_standalone_routine (const char *name, const char *op_name, MOP * sp_mop_p);
extern MOP jsp_find_package (const char *name);
extern bool jsp_is_sp_parallel_eligible (const char *name);
extern bool jsp_is_sp_deterministic (PARSER_CONTEXT * parser, PT_NODE * node);
struct sp_arg_info;
extern bool jsp_get_call_params (PARSER_CONTEXT * parser, PT_NODE * node, DB_TYPE & return_type,
				 std::vector < sp_arg_info > &params);
extern MOP jsp_find_stored_procedure_code (const char *name);
extern int jsp_find_sp_of_another_owner (const char *name, MOP * return_mop);

extern MOP jsp_get_owner (MOP mop_p);
extern char *jsp_get_unique_name (MOP mop_p, char *buf, int buf_size);

extern void jsp_set_prepare_call (void);
extern void jsp_unset_prepare_call (void);
extern bool jsp_is_prepare_call (void);

extern PT_NODE *jsp_get_default_expr_node_list (PARSER_CONTEXT * parser, cubpl::pl_signature & sig,
						bool * reads_statement_clock);
#endif /* _JSP_CL_H_ */
