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
 * parser.h - Parser module functions
 */

#ifndef _PARSER_H_
#define _PARSER_H_

#ident "$Id$"

#include <stdio.h>
#include <stdarg.h>
#include "system.h"
#include "dbtype_def.h"
#include "parse_tree.h"

#if defined (SERVER_MODE)
#error Does not belong to server module
#endif /* SERVER_MODE */

#ifdef __cplusplus
extern "C"
{
#endif

/* free_and_init routine */
#define mq_free_virtual_query_cache_and_init(virtual_query_cache) \
  do \
    { \
      mq_free_virtual_query_cache ((virtual_query_cache)); \
      (virtual_query_cache) = NULL; \
    } \
  while (0)

  typedef enum
  { CASE_INSENSITIVE, CASE_SENSITIVE } CASE_SENSITIVENESS;

  typedef enum view_handling
  {
    OID_NAME,
    VIEW_OID,
    CLASSOID_NAME,
    HIDDEN_CLASSOID_NAME
  } VIEW_HANDLING;

  /* position of a token or a symbol in the input of the SQL grammar */
  typedef struct parser_location PARSER_LOCATION;
  struct parser_location
  {
    int first_line;
    int first_column;
    int last_line;
    int last_column;
    int buffer_pos;		/* position in the buffer being parsed */
    int start_line;		/* line of the first token in the symbol, 0 if the symbol is empty */
    int buffer_pos_start;	/* position in the buffer being parsed where the first token starts, buffer_pos if empty */
  };

  /* what a running parser_main () changes and gives back at its end */
  typedef struct parser_main_save PARSER_MAIN_SAVE;
  struct parser_main_save
  {
    int yybuffer_pos;
    int yyline_start_pos;
    int yylineno_prev;
    int yylineno;
    int yytoken_start_line;
    int yytoken_start_column;
    PARSER_LOCATION yylloc;
    PARSER_CONTEXT *this_parser;
  };

  extern void csql_yyset_lineno (int line_number);
  extern int csql_yyget_lineno (void);
  extern void csql_yyreset (void);
  extern size_t json_table_column_count;

  extern PT_NODE **parser_main (PARSER_CONTEXT * p, PARSER_MAIN_SAVE * save);
  extern void parser_main_abort (PARSER_CONTEXT * parser, const PARSER_MAIN_SAVE * save);
  extern void parser_final (void);

  extern void parser_init_func_vectors (void);

  extern PARSER_CONTEXT *parser_create_parser (void);
  extern void parser_free_parser (PARSER_CONTEXT * parser);

  extern PT_NODE **parser_parse_string (PARSER_CONTEXT * parser, const char *buffer);
  extern PT_NODE **parser_parse_string_with_escapes (PARSER_CONTEXT * parser, const char *buffer,
						     const bool no_escapes_strings);
  extern PT_NODE **parser_parse_string_use_sys_charset (PARSER_CONTEXT * parser, const char *buffer);
  extern int parser_copy_memory_input (PARSER_CONTEXT * parser, char *buffer, int max_size);
#if defined(ENABLE_UNUSED_FUNCTION)
  extern PT_NODE **parser_parse_binary (PARSER_CONTEXT * parser, const char *buffer, size_t size);
#endif

  extern PT_NODE **parser_parse_file (PARSER_CONTEXT * parser, FILE * file);

  extern PT_NODE *parser_create_node (const PARSER_CONTEXT * parser);
  extern UINT64 parser_tree_change_count (const PARSER_CONTEXT * parser);
  extern void parser_note_tree_change (const PARSER_CONTEXT * parser);
  extern PT_NODE *parser_new_node (PARSER_CONTEXT * parser, PT_NODE_TYPE node);
  extern PT_NODE *parser_init_node (PT_NODE * node, PT_NODE_TYPE node_type);
  extern PT_NODE *parser_reinit_node (PT_NODE * node);
  extern void parser_free_node_resources (PT_NODE * node);
  extern void parser_free_node (const PARSER_CONTEXT * parser, PT_NODE * node);
  extern void parser_free_node_or_spec (const PARSER_CONTEXT * parser, PT_NODE * node);
  extern void parser_free_tree (PARSER_CONTEXT * parser, PT_NODE * tree);
  extern void parser_free_tree_with_specs (PARSER_CONTEXT * parser, PT_NODE * tree);
  extern void parser_free_subtrees (PARSER_CONTEXT * parser, PT_NODE * tree);
  extern void parser_clear_node (PARSER_CONTEXT * parser, PT_NODE * node);

  extern PT_NODE *pt_pop (PARSER_CONTEXT * parser);
  extern int pt_push (PARSER_CONTEXT * parser, PT_NODE * q);
  extern PT_NODE *pt_top (PARSER_CONTEXT * parser);

  extern PT_NODE *parser_copy_tree (PARSER_CONTEXT * parser, const PT_NODE * tree);
  extern PT_NODE *parser_copy_tree_list (PARSER_CONTEXT * parser, PT_NODE * tree);
  extern PT_NODE *parser_get_tree_list_diff (PARSER_CONTEXT * parser, PT_NODE * list1, PT_NODE * list2);
  extern PT_NODE *parser_append_node (PT_NODE * node, PT_NODE * list);
  extern PT_NODE *parser_append_previous_node (PT_NODE * node, PT_NODE * list);
  extern PT_NODE *parser_append_node_or (PT_NODE * node, PT_NODE * list);
  extern PT_NODE *pt_point (PARSER_CONTEXT * parser, const PT_NODE * tree);
  extern PT_NODE *pt_point_l (PARSER_CONTEXT * parser, const PT_NODE * tree);
  extern PT_NODE *pt_point_ref (PARSER_CONTEXT * parser, const PT_NODE * node);
  extern PT_NODE *pt_pointer_stack_push (PARSER_CONTEXT * parser, PT_NODE * stack, PT_NODE * node);
  extern PT_NODE *pt_pointer_stack_pop (PARSER_CONTEXT * parser, PT_NODE * stack, PT_NODE ** node);

  extern PT_NODE *parser_walk_leaves (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE_WALK_FUNCTION pre_function,
				      void *pre_argument, PT_NODE_WALK_FUNCTION post_function, void *post_argument);
  extern PT_NODE *parser_walk_tree (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE_WALK_FUNCTION pre_function,
				    void *pre_argument, PT_NODE_WALK_FUNCTION post_function, void *post_argument);
  extern PT_NODE *pt_continue_walk (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);

  extern char *parser_print_tree (PARSER_CONTEXT * parser, const PT_NODE * node);
  extern char *parser_print_tree_with_quotes (PARSER_CONTEXT * parser, const PT_NODE * node);
  extern char *parser_print_function_index_expr (PARSER_CONTEXT * parser, const PT_NODE * expr);
  extern char *parser_print_tree_list (PARSER_CONTEXT * parser, const PT_NODE * p);
  extern char *pt_print_alias (PARSER_CONTEXT * parser, const PT_NODE * node);
  extern char *pt_short_print (PARSER_CONTEXT * parser, const PT_NODE * p);
  extern char *pt_short_print_l (PARSER_CONTEXT * parser, const PT_NODE * p);

  extern void *parser_alloc (const PARSER_CONTEXT * parser, const int length);
  extern char *pt_append_string (const PARSER_CONTEXT * parser, const char *old_string, const char *new_tail);

  extern PARSER_VARCHAR *pt_append_bytes (const PARSER_CONTEXT * parser, PARSER_VARCHAR * old_bytes,
					  const char *new_tail, const int length);
  extern PARSER_VARCHAR *pt_append_varchar (const PARSER_CONTEXT * parser, PARSER_VARCHAR * old_bytes,
					    const PARSER_VARCHAR * new_tail);
  extern PARSER_VARCHAR *pt_append_nulstring (const PARSER_CONTEXT * parser, PARSER_VARCHAR * old_bytes,
					      const char *new_tail);
  extern PARSER_VARCHAR *pt_append_name (const PARSER_CONTEXT * parser, PARSER_VARCHAR * string, const char *name);
  extern const unsigned char *pt_get_varchar_bytes (const PARSER_VARCHAR * string);
  extern int pt_get_varchar_length (const PARSER_VARCHAR * string);

  extern const char *pt_print_quoted_value_text (PARSER_CONTEXT * parser, const char *str, int length);
  extern PARSER_VARCHAR *pt_print_bytes (PARSER_CONTEXT * parser, const PT_NODE * node);
  extern PARSER_VARCHAR *pt_print_bytes_l (PARSER_CONTEXT * parser, const PT_NODE * node);
  extern PARSER_VARCHAR *pt_print_bytes_spec_list (PARSER_CONTEXT * parser, const PT_NODE * node);
#if defined(ENABLE_UNUSED_FUNCTION)
  extern PARSER_VARCHAR *pt_print_class_name (PARSER_CONTEXT * parser, PT_NODE * p);
#endif
  extern PARSER_VARCHAR *pt_print_and_list (PARSER_CONTEXT * parser, const PT_NODE * node);
  extern PARSER_VARCHAR *pt_print_using_index_clause (PARSER_CONTEXT * parser, PARSER_VARCHAR * buf,
						      const PT_NODE * using_index);
  extern PARSER_VARCHAR *pt_print_bytes_alias (PARSER_CONTEXT * parser, const PT_NODE * node);
  extern PARSER_VARCHAR *pt_print_node_value (PARSER_CONTEXT * parser, const PT_NODE * val);
  extern PARSER_VARCHAR *pt_print_db_value (PARSER_CONTEXT * parser, const struct db_value *val);

  extern char *pt_print_query_spec_no_list (PARSER_CONTEXT * parser, const PT_NODE * node);

  extern PT_NODE *pt_compile (PARSER_CONTEXT * parser, PT_NODE * volatile statement);

  extern PT_NODE *pt_semantic_type (PARSER_CONTEXT * parser, PT_NODE * tree, SEMANTIC_CHK_INFO * sc_info);
  extern int pt_semantic_type_in_place (PARSER_CONTEXT * parser, PT_NODE ** tree, SEMANTIC_CHK_INFO * sc_info);
  extern int pt_semantic_type_term_in_place (PARSER_CONTEXT * parser, PT_NODE ** tree, SEMANTIC_CHK_INFO * sc_info);
  extern PT_NODE *pt_fold_const_node (PARSER_CONTEXT * parser, PT_NODE * node, SEMANTIC_CHK_INFO * sc_info);

  extern PT_VOLATILITY pt_get_expr_tree_volatility (PT_NODE * node, PT_NODE ** unclassified_node);
  extern PT_NODE *pt_find_default_not_allowed (PT_NODE * node);
  extern int pt_eval_prop_op_allow_default (int op);
  extern int pt_eval_prop_check_overload (const PT_EVAL_PROP * prop, PT_ALLOW_DEFAULT allow, const char *kind,
					  int code, const char *unit, int i);
  extern int pt_eval_prop_self_check_ops (void);
  extern int pt_eval_prop_func_allow_default (int fcode);
  extern int pt_eval_prop_self_check_funcs (void);
  extern bool pt_is_expr_wrapped_fcode (FUNC_CODE function_type);
  extern bool pt_op_reads_statement_clock (PT_OP_TYPE op, const PT_NODE * arg1);
  extern int pt_get_expr_tree_si_requirement (const PT_NODE * node);
  extern bool pt_op_reads_client_value (PT_OP_TYPE op);
  extern bool pt_expr_tree_reads_client_value (PARSER_CONTEXT * parser, PT_NODE * tree);

  extern void pt_report_to_ersys (const PARSER_CONTEXT * parser, const PT_ERROR_TYPE error_type);

  extern void pt_record_error (PARSER_CONTEXT * parser, int stmt_no, int line_no, int col_no, const char *msg,
			       const char *context);

  extern void pt_frob_warning (PARSER_CONTEXT * parser, const PT_NODE * statement, const char *fmt, ...);

  extern void pt_frob_error (PARSER_CONTEXT * parser, const PT_NODE * statement, const char *fmt, ...);

  extern void pt_end_query (PARSER_CONTEXT * parser, QUERY_ID query_id_self);

  extern void pt_set_host_variables (PARSER_CONTEXT * parser, int count, DB_VALUE * values);
  extern bool pt_value_has_domain_type (const DB_VALUE * val, const TP_DOMAIN * domain);
  extern bool pt_host_vars_match_signature (const PARSER_CONTEXT * parser, int count, const DB_VALUE * values);
  extern bool pt_host_var_bind_domains_differ (const PARSER_CONTEXT * parser);
  extern void pt_take_host_var_bind_domains (PARSER_CONTEXT * parser, const PARSER_CONTEXT * first);
  extern int pt_value_format_class (const DB_VALUE * val);
  extern DB_BIGINT pt_value_elt_index (const DB_VALUE * val);
  extern DB_BIGINT pt_elt_index_signature (int format_class, DB_BIGINT elt_index);
  extern int *pt_host_var_format_classes (PARSER_CONTEXT * parser);
  extern int pt_set_host_var_format_classes (PARSER_CONTEXT * parser, int count, const DB_VALUE * values);
  extern bool pt_has_session_variable (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern const char *pt_session_variable_name (PARSER_CONTEXT * parser, PT_NODE * expr);
  extern bool pt_is_result_reuse_safe (PARSER_CONTEXT * parser, PT_NODE * tree);
  extern int pt_type_session_variables (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern bool pt_host_var_is_context_typed (const TP_DOMAIN * expected);
  extern bool pt_host_var_is_leave_typed (const TP_DOMAIN * expected);
  extern bool pt_host_var_is_assignment (const PARSER_CONTEXT * parser, int index);
  extern bool pt_host_var_is_char_typed (const PARSER_CONTEXT * parser, int index);
  extern int pt_host_var_leave_collation (DB_TYPE type, int collation);
  extern DB_VALUE *pt_host_var_db_value (PARSER_CONTEXT * parser, PT_NODE * hv);
  extern PT_NODE *pt_bind_values_to_hostvars (PARSER_CONTEXT * parser, PT_NODE * node);
  extern int pt_resolve_default_value (PARSER_CONTEXT * parser, PT_NODE * name);

  extern DB_VALUE *pt_db_value_initialize (PARSER_CONTEXT * parser, PT_NODE * value, DB_VALUE * db_value,
					   int *more_type_info_needed);

  extern PT_NODE *pt_spec_to_oid_attr (PARSER_CONTEXT * parser, PT_NODE * spec, VIEW_HANDLING how);
  extern int pt_length_of_list (const PT_NODE * list);
  extern int pt_length_of_select_list (PT_NODE * list, int hidden_col);
  extern PT_NODE *pt_get_node_from_list (PT_NODE * list, int index);

  extern PT_NODE *pt_get_select_list (PARSER_CONTEXT * parser, PT_NODE * query);
  extern PT_HINT_ENUM pt_get_hint_from_query (PARSER_CONTEXT * parser, PT_NODE * query);

  extern PT_NODE *pt_make_expression_default_expr (PARSER_CONTEXT * parser, PT_NODE * node,
						   DB_DEFAULT_EXPR_TYPE expr_type);
  extern PT_NODE *pt_make_data_default_expr_node (PARSER_CONTEXT * parser, PT_NODE * expr);
  extern PT_OP_TYPE pt_op_type_from_default_expr_type (DB_DEFAULT_EXPR_TYPE expr_type);
  extern DB_DEFAULT_EXPR_TYPE pt_default_expr_type_from_op (PT_OP_TYPE op);

  extern int pt_associate_label_with_value_check_reference (const char *label, DB_VALUE * val);
  extern DB_VALUE *pt_find_value_of_label (const char *label);
#if defined(ENABLE_UNUSED_FUNCTION)
  extern int pt_find_labels (DB_NAMELIST ** list);
#endif				/* ENABLE_UNUSED_FUNCTION */
  extern void pt_free_label_table (void);

  extern bool pt_is_reserved_word (const char *s);
  extern bool pt_is_keyword (const char *s);
  extern bool pt_is_const_expr_node (PT_NODE * node);
  extern bool pt_is_ascii_string_value_node (const PT_NODE * const node);
  extern FUNCTION_MAP *pt_find_function_name (const char *name);

  extern PT_NODE *pt_add_row_oid (PARSER_CONTEXT * parser, PT_NODE * stmt);
  extern PT_NODE *pt_add_row_oid_name (PARSER_CONTEXT * parser, PT_NODE * stmt);
  extern PT_NODE *pt_add_column_oid (PARSER_CONTEXT * parser, PT_NODE * stmt);
  extern PT_NODE *pt_add_row_classoid_name (PARSER_CONTEXT * parser, PT_NODE * statement, int server_op);

  extern void pt_prelock_cached_classes (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern PT_NODE *pt_class_pre_fetch (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern bool pt_is_locked_class_name (const char *name);
  extern DB_CLASS_MODIFICATION_STATUS pt_has_modified_class (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern DB_CLASS_MODIFICATION_STATUS pt_has_modified_kept_class (PARSER_CONTEXT * parser, PT_NODE * statement);

  extern PT_NODE *pt_compile_trigger_stmt (PARSER_CONTEXT * parser, const char *trigger_stmt, DB_OBJECT * class_op,
					   const char *name1, const char *name2, char **new_trigger_stmt,
					   int with_evaluate, bool at_create);
  extern int pt_exec_trigger_stmt (PARSER_CONTEXT * parser, PT_NODE * trigger_stmt, DB_OBJECT * object1,
				   DB_OBJECT * object2, DB_VALUE * result);

  extern DB_TYPE pt_type_enum_to_db (const PT_TYPE_ENUM dt);
  extern PT_TYPE_ENUM pt_db_to_type_enum (const DB_TYPE t);
  extern const char *pt_type_enum_to_db_domain_name (const PT_TYPE_ENUM t);
  extern DB_DOMAIN *pt_type_enum_to_db_domain (const PT_TYPE_ENUM t);
  extern void pt_put_type_enum (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * data_type);
  extern bool pt_is_same_enum_data_type (PT_NODE * dt1, PT_NODE * dt2);
  extern const char *pt_data_type_to_db_domain_name (const PT_NODE * dt);
  extern DB_DOMAIN *pt_data_type_to_db_domain (PARSER_CONTEXT * parser, PT_NODE * dt, const char *class_name);
  extern DB_DOMAIN *pt_node_data_type_to_db_domain (PARSER_CONTEXT * parser, PT_NODE * dt, PT_TYPE_ENUM type);
  extern const char *pt_node_to_db_domain_name (PT_NODE * node);
  extern DB_DOMAIN *pt_node_to_db_domain (PARSER_CONTEXT * parser, PT_NODE * node, const char *class_name);
  extern DB_TYPE pt_node_to_db_type (PT_NODE * node);

  extern PT_NODE *pt_dbval_to_value (PARSER_CONTEXT * parser, const DB_VALUE * val);
  extern PT_NODE *pt_sm_attribute_default_value_to_node (PARSER_CONTEXT * parser, const SM_ATTRIBUTE * default_value);
  extern DB_VALUE *pt_seq_value_to_db (PARSER_CONTEXT * parser, PT_NODE * values, DB_VALUE * db_value,
				       PT_NODE ** el_types);
  extern DB_VALUE *pt_set_value_to_db (PARSER_CONTEXT * parser, PT_NODE ** values, DB_VALUE * db_value,
				       PT_NODE ** el_types);
  extern DB_AUTH pt_auth_to_db_auth (const PT_NODE * auth);
  extern DB_DOMAIN *pt_string_to_db_domain (const char *s, const char *class_name);

  extern DB_VALUE *pt_value_to_db (PARSER_CONTEXT * parser, PT_NODE * value);
  extern void pt_data_type_init_value (const PT_NODE * node, DB_VALUE * value_out);

  extern int pt_coerce_value (PARSER_CONTEXT * parser, PT_NODE * src, PT_NODE * dest, PT_TYPE_ENUM desired_type,
			      PT_NODE * elem_type_list);
  extern int pt_coerce_value_explicit (PARSER_CONTEXT * parser, PT_NODE * src, PT_NODE * dest,
				       PT_TYPE_ENUM desired_type, PT_NODE * elem_type_list);
  extern int pt_coerce_value_w_precision (PARSER_CONTEXT * parser, PT_NODE * src, PT_NODE * dest,
					  PT_TYPE_ENUM desired_type, PT_NODE * elem_type_list);
  extern int pt_coerce_value_for_default_value (PARSER_CONTEXT * parser, PT_NODE * src, PT_NODE * dest,
						PT_TYPE_ENUM desired_type, PT_NODE * elem_type_list,
						bool check_string_precision);
  extern PT_NODE *pt_wrap_with_cast_op (PARSER_CONTEXT * parser, PT_NODE * arg, PT_TYPE_ENUM new_type, int p, int s,
					PT_NODE * desired_dt);
  extern PT_NODE *pt_wrap_collection_with_cast_op (PARSER_CONTEXT * parser, PT_NODE * arg, PT_TYPE_ENUM set_type,
						   PT_NODE * set_data, bool for_collation, bool from_members);
  extern int pt_wrap_select_list_with_cast_op (PARSER_CONTEXT * parser, PT_NODE * query, PT_TYPE_ENUM new_type, int p,
					       int s, PT_NODE * data_type, bool force_wrap);

  extern PT_NODE *pt_bind_type_from_dbval (PARSER_CONTEXT *, PT_NODE *, DB_VALUE *);

  extern PT_NODE *pt_cnf (PARSER_CONTEXT * parser, PT_NODE * node);
  extern PT_NODE *pt_cnf_where (PARSER_CONTEXT * parser, PT_NODE * node);
  extern PT_NODE *pt_cnf_where_no_mix (PARSER_CONTEXT * parser, PT_NODE * node);
  extern bool pt_term_has_number_and_column (PARSER_CONTEXT * parser, PT_NODE * term, bool is_orderby_for);

  extern PT_NODE *pt_sort_in_desc_order (PT_NODE * vlist);

  extern void pt_add_type_to_set (PARSER_CONTEXT * parser, const PT_NODE * val, PT_NODE ** set);

  extern PT_OP_TYPE pt_converse_op (PT_OP_TYPE op);
  extern int pt_is_between_range_op (PT_OP_TYPE op);
  extern int pt_is_comp_op (PT_OP_TYPE op);
  extern PT_OP_TYPE pt_negate_op (PT_OP_TYPE op);
  extern int pt_comp_to_between_op (PT_OP_TYPE left, PT_OP_TYPE right, PT_COMP_TO_BETWEEN_OP_CODE_TYPE code,
				    PT_OP_TYPE * between);
  extern int pt_between_to_comp_op (PT_OP_TYPE between, PT_OP_TYPE * left, PT_OP_TYPE * right);

  extern PT_NODE *pt_eval_value_path (PARSER_CONTEXT * parser, PT_NODE * path);
  extern bool pt_eval_path_expr (PARSER_CONTEXT * parser, PT_NODE * tree, DB_VALUE * val);
  extern void pt_evaluate_tree (PARSER_CONTEXT * parser, PT_NODE * tree, DB_VALUE * db_values, int values_count);
  extern void pt_evaluate_tree_having_serial (PARSER_CONTEXT * parser, PT_NODE * tree, DB_VALUE * db_value,
					      int vals_cnt);
  extern bool pt_is_fixed_in_statement (PARSER_CONTEXT * parser, PT_NODE * expr);
  extern UINT64 pt_start_rand_execution (PARSER_CONTEXT * parser);
  extern void pt_end_rand_execution (PARSER_CONTEXT * parser, UINT64 outer);
  extern int pt_evaluate_db_value_expr (PARSER_CONTEXT * parser, PT_NODE * expr, PT_OP_TYPE op, DB_VALUE * arg1,
					DB_VALUE * arg2, DB_VALUE * arg3, DB_VALUE * result, TP_DOMAIN * domain,
					PT_NODE * o1, PT_NODE * o2, PT_NODE * o3, PT_MISC_TYPE qualifier);
  extern int pt_evaluate_function_w_args (PARSER_CONTEXT * parser, FUNC_CODE fcode, DB_VALUE * args[],
					  const int num_args, DB_VALUE * result);

  extern int pt_evaluate_function (PARSER_CONTEXT * parser, PT_NODE * func, DB_VALUE * dbval_res);

  extern bool pt_is_symmetric_op (PT_OP_TYPE op);
  extern bool pt_is_string_argument (const PT_OP_TYPE op, const int arg_index);

  extern void mq_free_virtual_query_cache (PARSER_CONTEXT * parser);
  extern PARSER_CONTEXT *mq_virtual_queries (DB_OBJECT * class_obj);

  extern CUBRID_STMT_TYPE pt_node_to_cmd_type (PT_NODE * node);

  extern int pt_check_if_query (PARSER_CONTEXT * parser, PT_NODE * stmt);

  extern PT_NODE *pt_count_input_markers (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_count_output_markers (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);

  extern PT_NODE *pt_has_using_index_clause (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);

  extern PT_NODE *meth_translate (PARSER_CONTEXT * parser, PT_NODE * volatile node);

  extern const char *pt_show_partition_type (PT_PARTITION_TYPE t);

  extern UINTPTR pt_find_id (PARSER_CONTEXT * parser, PT_NODE * node, UINTPTR id);

#if defined(ENABLE_UNUSED_FUNCTION)
  extern int pt_identifier_or_keyword (const char *text);
  extern KEYWORD_RECORD *pt_get_keyword_rec (int *rec_count);
#endif				/* ENABLE_UNUSED_FUNCTION */
  extern int pt_type_generic_func (PARSER_CONTEXT * parser, PT_NODE * node);
#if defined(ENABLE_UNUSED_FUNCTION)
  extern void pt_string_to_data_type (PARSER_CONTEXT * parser, const char *s, PT_NODE * node);
  extern const char *pt_show_alter (PT_ALTER_CODE c);
#endif				/* ENABLE_UNUSED_FUNCTION */

  extern const char *pt_show_binopcode (PT_OP_TYPE n);	/* printable opcode */
  extern const char *pt_show_type_enum (PT_TYPE_ENUM t);
  extern const char *pt_show_misc_type (PT_MISC_TYPE p);	/* return misc_type */
  extern const char *pt_show_node_type (PT_NODE * p);	/* return node_type */
  extern const char *pt_show_priv (PT_PRIV_TYPE t);

  extern PT_NODE *pt_lambda_with_arg (PARSER_CONTEXT * parser_ptr, PT_NODE * expression, PT_NODE * name,
				      PT_NODE * named_expression, bool loc_check, int type, bool dont_replace);
  extern bool pt_reduce_eq_keeps_cast (PARSER_CONTEXT * parser, PT_TYPE_ENUM tree_type, PT_NODE * name, PT_NODE * cast);
  extern PT_NODE *pt_lambda (PARSER_CONTEXT * parser_ptr, PT_NODE * expression, PT_NODE * name,
			     PT_NODE * named_expression);

  extern int pt_quick_resolve_names (PARSER_CONTEXT * parser, PT_NODE ** spec, PT_NODE ** node,
				     SEMANTIC_CHK_INFO * sc_info);

  extern PT_NODE *pt_resolve_names (PARSER_CONTEXT * parser, PT_NODE * statement, SEMANTIC_CHK_INFO * sc_info);
  extern void pt_mark_translated_default_clock (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern PT_NODE *pt_resolve_cte_specs (PARSER_CONTEXT * parser, PT_NODE * stmt, void *arg, int *continue_walk);

  extern PT_NODE *pt_resolve_using_index (PARSER_CONTEXT * parser, PT_NODE * index, PT_NODE * from, bool * is_ignore);

  extern int pt_get_correlation_level (PT_NODE * node);

  extern PT_NODE *pt_get_subquery_list (PT_NODE * node);
  extern int pt_get_expression_number (PT_NODE * node);
  extern void pt_select_list_to_one_col (PARSER_CONTEXT * parser, PT_NODE * node, bool do_one);
  extern PT_NODE *pt_rewrite_set_eq_set (PARSER_CONTEXT * parser, PT_NODE * exp);
  extern int pt_null_where (PARSER_CONTEXT * parser, PT_NODE * node);
  extern PT_TYPE_ENUM pt_common_type (PT_TYPE_ENUM arg1_type, PT_TYPE_ENUM arg2_type);

  extern int pt_get_one_tuple_from_list_id (PARSER_CONTEXT * parser, PT_NODE * tree, struct db_value *vals, int cnt);

  extern PT_NODE *pt_add_class_to_entity_list (PARSER_CONTEXT * r, struct db_object *db, PT_NODE * entity,
					       const PT_NODE * parent, UINTPTR id, PT_MISC_TYPE meta_class);

  extern int pt_check_same_datatype (const PARSER_CONTEXT * parser, const PT_NODE * p, const PT_NODE * q);

  extern int pt_check_unique_names (PARSER_CONTEXT * parser, const PT_NODE * p);

  extern PT_NODE *pt_gather_constraints (PARSER_CONTEXT * parser, PT_NODE * tree);
  extern PT_NODE *pt_split_alter_add_index (PARSER_CONTEXT * parser, PT_NODE * alter);
  extern int pt_check_set_count_set (PARSER_CONTEXT * parser, PT_NODE * arg1, PT_NODE * arg2);
  extern int pt_get_expression_count (PT_NODE * node);

  extern int pt_validate_query_spec (PARSER_CONTEXT * parser, PT_NODE * s, struct db_object *c, PT_NODE ** checked);
  extern PT_NODE *mq_regenerate_if_ambiguous (PARSER_CONTEXT * parser, PT_NODE * spec, PT_NODE * statement,
					      PT_NODE * from);
  extern PT_NODE *pt_do_cnf (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_find_entity (PARSER_CONTEXT * parser, const PT_NODE * scope, UINTPTR id);
  extern PT_NODE *pt_find_click_counter_spec (PARSER_CONTEXT * parser, PT_NODE * query, PT_NODE * arg);
  extern int pt_find_var (PT_NODE * p, PT_NODE ** result);
  extern PT_NODE *pt_dump (PT_NODE * node);
  extern MISC_OPERAND pt_misc_to_qp_misc_operand (PT_MISC_TYPE misc_specifier);
  extern void pt_report_to_ersys_with_statement (PARSER_CONTEXT * parser, const PT_ERROR_TYPE error_type,
						 PT_NODE * statement);
  extern PT_NODE **pt_init_one_statement_parser (PARSER_CONTEXT * parser, FILE * file);

  extern void pt_resolve_object (PARSER_CONTEXT * parser, PT_NODE * node);
  extern int pt_resolved (const PT_NODE * expr);
  extern bool pt_false_where (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern PT_NODE *pt_where_type (PARSER_CONTEXT * parser, PT_NODE * where);
  extern PT_NODE *pt_where_type_keep_true (PARSER_CONTEXT * parser, PT_NODE * where);
  extern bool pt_false_search_condition (PARSER_CONTEXT * parser, const PT_NODE * statement);
  extern bool pt_true_search_condition (PARSER_CONTEXT * parser, const PT_NODE * statement);
  extern const char *mq_generate_name (PARSER_CONTEXT * parser, const char *root, int *version);
  extern int mq_is_real_class_of_vclass (PARSER_CONTEXT * parser, const PT_NODE * s_class, const PT_NODE * d_class);
  extern void pt_no_double_insert_assignments (PARSER_CONTEXT * parser, PT_NODE * stmt);
  extern void pt_no_double_updates (PARSER_CONTEXT * parser, PT_NODE * stmt);
  extern void pt_no_attr_and_meta_attr_updates (PARSER_CONTEXT * parser, PT_NODE * stmt);
  extern void *pt_internal_error (PARSER_CONTEXT * parser, const char *file, int line, const char *what);
#if defined (ENABLE_UNUSED_FUNCTION)
  extern void pt_void_internal_error (PARSER_CONTEXT * parser, const char *file, int line, const char *what);
#endif
  extern DB_OBJECT *pt_check_user_owns_class (PARSER_CONTEXT * parser, PT_NODE * cls_ref);
  extern PT_NODE *pt_domain_to_data_type (PARSER_CONTEXT * parser, DB_DOMAIN * domain);
  extern PT_NODE *pt_flat_spec_pre (PARSER_CONTEXT * parser, PT_NODE * p, void *scope, int *continue_walk);
  extern PT_NODE *pt_mark_location (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_mark_anti_join_on (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_is_spec_referenced (PARSER_CONTEXT * parser, PT_NODE * node, void *void_arg, int *continue_walk);
  extern DB_QUERY_RESULT *pt_new_query_result_descriptor (PARSER_CONTEXT * parser, PT_NODE * query);
  extern DB_QUERY_RESULT *pt_make_cache_hit_result_descriptor (void);
  extern PT_NODE *pt_remove_from_list (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * list);
  extern int pt_check_path_eq (PARSER_CONTEXT * parser, const PT_NODE * p, const PT_NODE * q);
  extern int pt_check_class_eq (PARSER_CONTEXT * parser, PT_NODE * p, PT_NODE * q);
  extern PT_NODE *pt_check_pkg_sp_param_default (PARSER_CONTEXT * parser, PT_NODE * default_value_node,
						 PT_TYPE_ENUM type_enum);

  extern DB_QUERY_TYPE *pt_get_titles (PARSER_CONTEXT * parser, PT_NODE * query);
  extern DB_QUERY_TYPE *pt_fillin_type_size (PARSER_CONTEXT * parser, PT_NODE * query, DB_QUERY_TYPE * list,
					     const int include_oid, bool want_spec_entity_name,
					     bool fixup_columns_type);
  extern void pt_free_query_etc_area (PARSER_CONTEXT * parser, PT_NODE * query);
  DB_OBJECT *pt_find_users_class (PARSER_CONTEXT * parser, PT_NODE * name);
  DB_ATTRIBUTE *db_get_attribute_force (DB_OBJECT * obj, const char *name);
  DB_ATTRIBUTE *db_get_attributes_force (DB_OBJECT * obj);

  extern PT_NODE *pt_set_is_view_spec (PARSER_CONTEXT * parser, PT_NODE * node, void *dummy, int *continue_walk);

  extern PT_NODE *pt_resolve_star (PARSER_CONTEXT * parser, PT_NODE * from, PT_NODE * attr);

  extern PT_NODE *pt_bind_param_node (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern int pt_statement_have_methods (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern int pt_str_compare (const char *p, const char *q, CASE_SENSITIVENESS case_flag);
  extern int pt_str_compare_print (const char *p, const char *q);
  extern int pt_user_specified_name_compare (const char *p, const char *q);

  extern SORT_NULLS pt_to_null_ordering (PT_NODE * sort_spec);

  extern PT_NODE *pt_make_prim_data_type_fortonum (PARSER_CONTEXT * parser);
  extern PT_NODE *pt_make_prim_data_type (PARSER_CONTEXT * parser, PT_TYPE_ENUM e);

  extern int pt_find_attribute (PARSER_CONTEXT * parser, const PT_NODE * name, const PT_NODE * attributes);
  extern int pt_find_attribute_with_func_index_expr (PARSER_CONTEXT * parser, const PT_NODE * name,
						     const PT_NODE * attributes, bool check_func_index_exprs);

  extern PT_NODE *pt_make_string_value (PARSER_CONTEXT * parser, const char *value_string);

  extern PT_NODE *pt_make_integer_value (PARSER_CONTEXT * parser, const int value_int);
  extern int pt_get_row_count (void);

  extern PT_NODE *pt_and (PARSER_CONTEXT * parser_ptr, const PT_NODE * expression1, const PT_NODE * expression2);
  extern PT_NODE *pt_union (PARSER_CONTEXT * parser_ptr, PT_NODE * expression1, PT_NODE * expression2);
  extern PT_NODE *pt_name (PARSER_CONTEXT * parser_ptr, const char *name);
  extern PT_NODE *pt_table_option (PARSER_CONTEXT * parser, const PT_TABLE_OPTION_TYPE option, PT_NODE * val);
  extern PT_NODE *pt_expression (PARSER_CONTEXT * parser_ptr, PT_OP_TYPE op, PT_NODE * arg1, PT_NODE * arg2,
				 PT_NODE * arg3);
  extern PT_NODE *pt_expression_0 (PARSER_CONTEXT * parser_ptr, PT_OP_TYPE op);
  extern PT_NODE *pt_expression_1 (PARSER_CONTEXT * parser_ptr, PT_OP_TYPE op, PT_NODE * arg1);
  extern PT_NODE *pt_expression_2 (PARSER_CONTEXT * parser_ptr, PT_OP_TYPE op, PT_NODE * arg1, PT_NODE * arg2);
  extern PT_NODE *pt_expression_3 (PARSER_CONTEXT * parser_ptr, PT_OP_TYPE op, PT_NODE * arg1, PT_NODE * arg2,
				   PT_NODE * arg3);
  extern PT_NODE *pt_node_list (PARSER_CONTEXT * parser_ptr, PT_MISC_TYPE list_type, PT_NODE * list);
  extern PT_NODE *pt_entity (PARSER_CONTEXT * parser, const PT_NODE * entity_name, const PT_NODE * range_var,
			     const PT_NODE * flat_list);
  extern PT_NODE *pt_tuple_value (PARSER_CONTEXT * parser, PT_NODE * name, CURSOR_ID * cursor_p, int index);
  extern PT_NODE *pt_insert_value (PARSER_CONTEXT * parser, PT_NODE * node);
  extern bool pt_name_equal (PARSER_CONTEXT * parser, const PT_NODE * name1, const PT_NODE * name2);
  extern PT_NODE *pt_find_name (PARSER_CONTEXT * parser, const PT_NODE * name, const PT_NODE * list);
  extern bool pt_is_aggregate_function (PARSER_CONTEXT * parser, const PT_NODE * node);
  extern bool pt_is_analytic_function (PARSER_CONTEXT * parser, const PT_NODE * node);
  extern bool pt_is_expr_wrapped_function (PARSER_CONTEXT * parser, const PT_NODE * node);
  extern bool pt_is_json_function (PARSER_CONTEXT * parser, const PT_NODE * node);
  extern PT_NODE *pt_find_spec (PARSER_CONTEXT * parser, const PT_NODE * from, const PT_NODE * name);
  extern PT_NODE *pt_find_spec_in_statement (PARSER_CONTEXT * parser, const PT_NODE * stmt, const PT_NODE * name);
  extern PT_NODE *pt_find_aggregate_names (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
  extern PT_NODE *pt_find_aggregate_functions_pre (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg,
						   int *continue_walk);
  extern PT_NODE *pt_find_aggregate_functions_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg,
						    int *continue_walk);
  extern PT_NODE *pt_is_analytic_node (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
  extern PT_NODE *pt_is_order_sensitive_agg (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
  extern PT_NODE *pt_is_order_sensitive_agg_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg,
						  int *continue_walk);
  extern PT_NODE *pt_has_non_idx_sarg_coll_pre (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
  extern PT_NODE *pt_is_analytic_node_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
  extern PT_NODE *pt_is_inst_or_orderby_num_node (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg,
						  int *continue_walk);
  extern PT_NODE *pt_is_inst_num_node (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
  extern PT_NODE *pt_is_inst_or_inst_num_node (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
  extern PT_NODE *pt_is_inst_or_orderby_num_node_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg,
						       int *continue_walk);
  extern PT_NODE *pt_is_inst_num_node_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
  extern PT_NODE *pt_is_pseudocolumn_node (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
  extern PT_NODE *pt_add_table_name_to_from_list (PARSER_CONTEXT * parser, PT_NODE * select, const char *table_name,
						  const char *table_alias, const DB_AUTH auth_bypass);

  extern PT_NODE *pt_is_method_call_node (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);

  extern bool pt_is_ddl_node_type (PT_NODE_TYPE node_type);
  extern int pt_is_ddl_statement (const PT_NODE * node);
  extern int pt_is_method_call (PT_NODE * node);
  extern int pt_is_attr (PT_NODE * node);
  extern int pt_is_function_index_expression (PT_NODE * node);

  extern int pt_instnum_compatibility (PT_NODE * expr);
  extern int pt_groupbynum_compatibility (PT_NODE * expr);
  extern PT_NODE *pt_check_instnum_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_check_instnum_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_check_groupbynum_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_check_groupbynum_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_check_orderbynum_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_check_orderbynum_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_expr_disallow_op_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_expr_disallow_op_except_agg (PARSER_CONTEXT * parser, PT_NODE * node, void *arg,
						  int *continue_walk);
  extern void pt_check_level_expr (PARSER_CONTEXT * parser, PT_NODE * expr, bool * has_greater, bool * has_lesser);
  extern PT_NODE *pt_check_subquery_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_check_subquery_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);

#if defined (ENABLE_UNUSED_FUNCTION)
  extern PT_NODE *pt_assignments_part (const PT_NODE * update_statement);
  extern PT_NODE *pt_class_names_part (const PT_NODE * stmt);
#endif
  extern PT_NODE *pt_attrs_part (const PT_NODE * insert_statement);
  extern PT_NODE *pt_left_part (const PT_NODE * expr);
  extern PT_NODE *pt_from_list_part (const PT_NODE * node);
#if defined (ENABLE_UNUSED_FUNCTION)
  extern PT_NODE *pt_arg1_part (const PT_NODE * node);
  extern PT_NODE *pt_arg2_part (const PT_NODE * node);
  extern PT_NODE *pt_order_by_part (const PT_NODE * node);
  extern PT_NODE *pt_group_by_part (const PT_NODE * node);
  extern PT_NODE *pt_having_part (const PT_NODE * node);
#endif
  extern PT_NODE *pt_from_entity_part (const PT_NODE * node);
  extern PT_NODE *pt_class_part (const PT_NODE * statement);
#if defined (ENABLE_UNUSED_FUNCTION)
  extern void *pt_object_part (const PT_NODE * name_node);
  extern int pt_operator_part (const PT_NODE * expr);
  extern const char *pt_qualifier_part (const PT_NODE * tbl);
#endif
  extern PT_NODE *pt_right_part (const PT_NODE * expr);
  extern PT_NODE *pt_eq_right_part (const PT_NODE * expr);
  extern PT_NODE *pt_get_end_path_node (PT_NODE * node);
  extern PT_NODE *pt_get_first_arg_ignore_prior (PT_NODE * node);
  extern bool pt_where_rejects_column_null (PARSER_CONTEXT * parser, PT_NODE * where, PT_NODE * column,
					    bool skip_subquery_terms);
  extern const char *pt_string_part (const PT_NODE * tbl);
  extern PT_NODE *pt_values_part (const PT_NODE * insert_statement);
  extern PT_NODE *pt_get_subquery_of_insert_select (const PT_NODE * insert_statement);
#if defined (ENABLE_UNUSED_FUNCTION)
  extern PT_NODE *pt_select_list_part (const PT_NODE * stmt);
  extern PT_NODE *pt_where_part (const PT_NODE * stmt);
  extern void pt_set_node_etc (PT_NODE * node, const void *etc);
#endif
  extern void pt_split_join_preds (PARSER_CONTEXT * parser, PT_NODE * predicates, PT_NODE ** join_part,
				   PT_NODE ** after_cb_filter);

  extern void pt_null_etc (PT_NODE * node);
  extern void *pt_node_etc (const PT_NODE * col);
  extern PT_NODE *pt_node_next (const PT_NODE * node);


  extern void pt_record_warning (PARSER_CONTEXT * parser, int stmt_no, int line_no, int col_no, const char *msg);
  extern PT_NODE *pt_get_warnings (const PARSER_CONTEXT * parser);
  extern PT_NODE *pt_get_errors (PARSER_CONTEXT * parser);

  extern PT_NODE *pt_get_next_error (PT_NODE * errors, int *stmt_no, int *line_no, int *col_no, const char **msg);
  extern void pt_reset_error (PARSER_CONTEXT * parser);
#define pt_has_error(parser) ( (parser) && ((parser)->error_msgs || (parser)->flag.has_internal_error))

#if defined (ENABLE_UNUSED_FUNCTION)
  extern bool pt_column_updatable (PARSER_CONTEXT * parser, PT_NODE * query);
#endif
  extern int pt_statement_line_number (const PT_NODE * stmt);

  extern const char *pt_get_select_from_name (PARSER_CONTEXT * parser, const PT_NODE * spec);
  extern const char *pt_get_proxy_spec_name (PARSER_CONTEXT * parser, const char *qspec);
  extern const char *pt_get_spec_name (PARSER_CONTEXT * parser, const PT_NODE * selqry);
  extern const char *pt_get_name (PT_NODE * nam);
  extern PT_NODE *pt_get_cursor (const PT_HOST_VARS * hv);
  extern PT_NODE *pt_get_parameters (PARSER_CONTEXT * parser, PT_NODE * statement);

  extern bool pt_has_aggregate (PARSER_CONTEXT * parser, PT_NODE * node);
  extern bool pt_has_analytic (PARSER_CONTEXT * parser, PT_NODE * node);
  extern bool pt_has_order_sensitive_agg (PARSER_CONTEXT * parser, PT_NODE * node);
  extern bool pt_has_inst_or_orderby_num (PARSER_CONTEXT * parser, PT_NODE * node);
  extern bool pt_has_inst_num (PARSER_CONTEXT * parser, PT_NODE * node);
  extern bool pt_term_has_inst_num (PARSER_CONTEXT * parser, PT_NODE * term);
  extern bool pt_has_expr_of_inst_in_sel_list (PARSER_CONTEXT * parser, PT_NODE * select_list);
  extern bool pt_has_inst_in_where_and_select_list (PARSER_CONTEXT * parser, PT_NODE * node);
  extern bool pt_has_having_with_predicate (PARSER_CONTEXT * parser, PT_NODE * node);
  extern bool pt_is_orderby_for_upper_bound (PT_NODE * orderby_for);
  extern bool pt_has_orderby_for_with_predicate (PARSER_CONTEXT * parser, PT_NODE * node);
  extern void pt_collect_static_sql_edits (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern const char *pt_external_lob_function_name (const char *name, int length);
  extern char *pt_text_with_external_lob_names (PARSER_CONTEXT * parser, const char *text);
  extern char *pt_trigger_text_as_written (PARSER_CONTEXT * parser, PT_NODE * tree, const char *buffer,
					   int buffer_base, int start, int end, bool resolved);
  extern bool pt_trigger_text_is_update_object (const char *text);
  extern int pt_record_static_sql_host_var (PARSER_CONTEXT * parser, int index, int start, int end, const char *label);
  extern void pt_record_static_sql_star (PARSER_CONTEXT * parser, PT_STATIC_SQL_STAR_KIND kind, int start, int end,
					 int qualifier_start, int qualifier_end, PT_NODE * columns, bool qualify);
  extern void pt_record_static_sql_range (PARSER_CONTEXT * parser, PT_STATIC_SQL_RANGE_KIND kind, const PT_NODE * node,
					  int start, int end, int ref_end);
  extern const PT_STATIC_SQL_RANGE *pt_find_static_sql_range (const PARSER_CONTEXT * parser,
							      PT_STATIC_SQL_RANGE_KIND kind, const PT_NODE * node);
  extern int pt_static_sql_name_start (const PT_NODE * name);
  extern int pt_static_sql_name_ranges (PARSER_CONTEXT * parser, PT_NODE * tree, int **ranges);
  extern void pt_record_static_sql_order_by_names (PARSER_CONTEXT * parser, const int *ranges, int count,
						   PT_NODE * col);
  extern bool pt_has_inst_or_orderby_num_in_where (PARSER_CONTEXT * parser, PT_NODE * node);
  extern void pt_set_correlation_level (PARSER_CONTEXT * parser, PT_NODE * subquery, int level);
  extern void pt_set_pred_order (PARSER_CONTEXT * parser, PT_NODE * pre_pred, int pre_order);
  extern int pt_get_max_pred_order (PARSER_CONTEXT * parser, PT_NODE * pred);
  extern bool pt_has_nullable_term (PARSER_CONTEXT * parser, PT_NODE * node);
  extern bool pt_has_define_vars (PARSER_CONTEXT * parser, PT_NODE * stmt);
  extern PT_NODE *pt_is_define_vars (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern bool pt_has_path_expr (PARSER_CONTEXT * parser, PT_NODE * stmt);
  extern PT_NODE *pt_is_path_expr (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);

  extern void pt_preset_hostvar (PARSER_CONTEXT * parser, PT_NODE * hv_node);
  extern void pt_set_expected_domain (PT_NODE * node, TP_DOMAIN * domain);
  extern int pt_host_var_index (const PT_NODE * hv);
  extern PT_NODE *pt_get_input_host_vars (const PT_HOST_VARS * hv);
#if defined (ENABLE_UNUSED_FUNCTION)
  extern PT_NODE *pt_get_output_host_descr (PT_HOST_VARS * hv);
#endif
  extern PT_NODE *pt_get_output_host_vars (const PT_HOST_VARS * hv);
  extern PT_HOST_VARS *pt_host_info (PARSER_CONTEXT * parser, PT_NODE * stmt);
  extern void pt_free_host_info (PT_HOST_VARS * hv);

  extern void pt_set_update_object (PARSER_CONTEXT * parser, PT_NODE * node);

  extern char *pt_chop_trailing_dots (PARSER_CONTEXT * parser, const char *msg);

  extern void pt_register_orphan (PARSER_CONTEXT * parser, const PT_NODE * orphan);
  extern void pt_register_orphan_db_value (PARSER_CONTEXT * parser, const DB_VALUE * orphan);
  extern void pt_free_orphans (PARSER_CONTEXT * parser);
  extern PT_NODE *pt_register_false_query (PARSER_CONTEXT * parser, PT_NODE * query);

  extern void pt_free_escape_char (PARSER_CONTEXT * const parser, PT_NODE * const like, PT_NODE * const pattern,
				   PT_NODE * const escape);

  extern bool pt_sort_spec_cover (PT_NODE * cur_list, PT_NODE * new_list);
  extern bool pt_sort_spec_cover_for_min_max (PARSER_CONTEXT * parser, PT_NODE * tree, PT_NODE * cur_list,
					      PT_NODE * new_list);
  extern bool pt_sort_spec_cover_groupby (PARSER_CONTEXT * parser, PT_NODE * sort_list, PT_NODE * group_list,
					  PT_NODE * tree);

  extern int dbcs_get_next (PARSER_CONTEXT * parser);
  extern void dbcs_start_input (void);

  extern void parser_free_lcks_classes (PARSER_CONTEXT * parser);

  extern PT_NODE *pt_limit_to_numbering_expr (PARSER_CONTEXT * parser, PT_NODE * limit, PT_OP_TYPE num_op,
					      bool is_gby_num);
  extern void pt_rewrite_select_limit (PARSER_CONTEXT * parser, PT_NODE * node);
  extern void pt_cast_limit_string_operands (PARSER_CONTEXT * parser, PT_NODE * limit);
  extern bool pt_cast_limit_rewritten_sum (PARSER_CONTEXT * parser, PT_NODE * sum);
  extern PT_NODE *pt_rewrite_to_auto_param (PARSER_CONTEXT * parser, PT_NODE * value);
  extern PT_NODE *pt_assign_host_var_positions (PARSER_CONTEXT * parser, PT_NODE * statement,
						PT_NODE_WALK_FUNCTION post, void *post_arg);
  extern PT_NODE *pt_classify_host_var_positions (PARSER_CONTEXT * parser, PT_NODE * statement,
						  PT_NODE_WALK_FUNCTION pre, void *pre_arg);
  extern TP_DOMAIN *pt_host_var_value_domain (PARSER_CONTEXT * parser, int index);
  extern bool pt_type_host_var_by_value (PARSER_CONTEXT * parser, PT_NODE * hv);
  extern TP_DOMAIN *pt_host_var_sent_domain (PARSER_CONTEXT * parser, int index, TP_DOMAIN * expected);
  extern bool pt_is_derived_host_var (const PARSER_CONTEXT * parser, int index);
  extern bool pt_is_padded_host_var (const PARSER_CONTEXT * parser, int index);
  extern bool pt_padded_host_var_position_exists (const PARSER_CONTEXT * parser, int user, TP_DOMAIN * domain);
  extern TP_DOMAIN *pt_host_var_position_domain (PARSER_CONTEXT * parser, int index);
  extern bool pt_host_var_stand_in (PARSER_CONTEXT * parser, int index, const TP_DOMAIN * domain);
  extern int pt_host_var_occurrence_class (PARSER_CONTEXT * parser, PT_NODE * hv, PT_NODE * parent,
					   PT_NODE * grandparent);
  extern const char *pt_host_var_coerce_target (const PARSER_CONTEXT * parser, int index, DB_TYPE type,
						const char *target, char *buf, int size);
  extern void pt_host_var_coerce_error (PARSER_CONTEXT * parser, PT_NODE * node, TP_DOMAIN_STATUS status,
					DB_TYPE target_type, int index, DB_TYPE value_type, const char *target);
  extern bool pt_cast_bind_copy_value (const DB_VALUE * source, DB_VALUE * dest, const TP_DOMAIN * domain);
  extern int pt_set_derived_host_variable (PARSER_CONTEXT * parser, int index, const DB_VALUE * source);
  extern void pt_set_agnostic_host_variable (const DB_VALUE * val, DB_VALUE * hv);
  extern PT_NODE *pt_bind_comparison_mate (PT_NODE * hv, PT_NODE * parent, PT_NODE * grandparent, bool * bind_is_lhs);
  extern bool pt_bind_comparison_target (PARSER_CONTEXT * parser, const TP_DOMAIN * bind_domain, PT_NODE * mate,
					 bool bind_is_lhs, TP_DOMAIN ** target);
  extern TP_DOMAIN *pt_bind_operand_target (PARSER_CONTEXT * parser, const TP_DOMAIN * bind_domain, PT_NODE * hv,
					    PT_NODE * parent, PT_NODE * grandparent);
  extern bool pt_is_internal_lob_direct_source_expr (const PT_NODE * node);
  extern bool pt_is_internal_lob_file_source_expr (const PT_NODE * node);
  extern int pt_fold_internal_lob_direct_source_values (PARSER_CONTEXT * parser, PT_NODE ** values);
  extern int pt_fold_internal_lob_direct_source_assignments (PARSER_CONTEXT * parser, PT_NODE * assignments);
  extern void pt_copy_statement_flags (PT_NODE * source, PT_NODE * destination);
  extern void pt_set_fill_default_in_path_expression (PT_NODE * node);
  extern PT_NODE *pt_dup_key_update_stmt (PARSER_CONTEXT * parser, PT_NODE * spec, PT_NODE * assignment);
  extern int pt_get_dup_key_oid_var_index (PARSER_CONTEXT * parser, PT_NODE * update_statement);
  extern int pt_is_reference_to_reusable_oid (DB_VALUE * val);
  extern int pt_get_select_query_columns (PARSER_CONTEXT * parser, PT_NODE * create_select,
					  DB_QUERY_TYPE ** query_columns);
  void pt_fixup_column_type (PT_NODE * col);
  extern int pt_node_list_to_array (PARSER_CONTEXT * parser, PT_NODE * arg_list, PT_NODE * arg_array[],
				    const int array_size, int *num_args);
  extern int pt_check_order_by (PARSER_CONTEXT * parser, PT_NODE * query);
  extern int pt_check_group_by (PARSER_CONTEXT * parser, PT_NODE * node);
  extern void qo_auto_parameterize (PARSER_CONTEXT * parser, PT_NODE * where);

  extern PT_NODE *pt_make_query_show_table (PARSER_CONTEXT * parser, bool is_full_syntax, int like_where_syntax,
					    PT_NODE * like_or_where_expr);
  extern PT_NODE *pt_make_query_showstmt (PARSER_CONTEXT * parser, unsigned int type, PT_NODE * args,
					  int like_where_syntax, PT_NODE * where_cond);
  extern PT_NODE *pt_make_query_show_columns (PARSER_CONTEXT * parser, PT_NODE * original_cls_id, int like_where_syntax,
					      PT_NODE * like_or_where_expr, int is_show_full);
  extern PT_NODE *pt_make_query_show_create_table (PARSER_CONTEXT * parser, PT_NODE * table_name);
  extern PT_NODE *pt_make_query_show_create_view (PARSER_CONTEXT * parser, PT_NODE * view_identifier);
  extern PT_NODE *pt_make_query_show_grants_curr_usr (PARSER_CONTEXT * parser);
  extern PT_NODE *pt_make_query_show_grants (PARSER_CONTEXT * parser, const char *original_user_name);
  extern PT_NODE *pt_make_query_describe_w_identifier (PARSER_CONTEXT * parser, PT_NODE * original_cls_id,
						       PT_NODE * att_id);
  extern PT_NODE *pt_make_query_show_index (PARSER_CONTEXT * parser, PT_NODE * original_cls_id);
  extern PT_NODE *pt_make_query_show_exec_stats (PARSER_CONTEXT * parser);
  extern PT_NODE *pt_make_query_show_exec_stats_all (PARSER_CONTEXT * parser);
  extern PT_NODE *parser_make_expression (PARSER_CONTEXT * parser, PT_OP_TYPE OP, PT_NODE * arg1, PT_NODE * arg2,
					  PT_NODE * arg3);
  extern PT_NODE *parser_keyword_func (const char *name, PT_NODE * args);

  extern bool pt_check_not_null_constraint (PARSER_CONTEXT * parser, PT_NODE * from, PT_NODE * node);
  extern PT_NODE *pt_convert_to_logical_expr (PARSER_CONTEXT * parser, PT_NODE * node, bool use_parens_inside,
					      bool use_parens_outside);
  extern bool pt_is_operator_logical (PT_OP_TYPE op);
  extern bool pt_is_operator_arith (PT_OP_TYPE op);
  extern bool pt_list_has_logical_nodes (PT_NODE * list);
  extern bool pt_is_pseudo_const (PT_NODE * expr);
  extern bool pt_is_op_hv_late_bind (PT_OP_TYPE op);
  extern void pt_mark_spec_list_for_update (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern void pt_mark_spec_list_for_delete (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern void pt_init_assignments_helper (PARSER_CONTEXT * parser, PT_ASSIGNMENTS_HELPER * helper,
					  PT_NODE * assignment);
  extern PT_NODE *pt_get_next_assignment (PT_ASSIGNMENTS_HELPER * helper);
  extern int pt_count_assignments (PARSER_CONTEXT * parser, PT_NODE * assignments);
  extern void pt_restore_assignment_links (PT_NODE * assigns, PT_NODE ** links, int count);
  extern int pt_get_assignment_lists (PARSER_CONTEXT * parser, PT_NODE ** select_names, PT_NODE ** select_values,
				      PT_NODE ** const_names, PT_NODE ** const_values, int *no_vals, int *no_consts,
				      PT_NODE * assign, PT_NODE *** old_links);

  extern bool pt_is_function_index_expr (PARSER_CONTEXT * parser, PT_NODE * expr, bool report_error);
  extern bool pt_expr_keep_uniqueness (const PT_NODE * expr);
  extern bool pt_expr_keeps_distinct_values (const PT_NODE * expr);
  extern bool pt_keeps_distinct_values (const PT_NODE * from, const PT_NODE * to, bool check_precision);
  extern PT_NODE *pt_function_index_skip_expr (PT_NODE * node);
  extern PT_NODE *pt_expr_to_sort_spec (PARSER_CONTEXT * parser, PT_NODE * expr);
  extern bool pt_is_join_expr (PT_NODE * expr, UINTPTR * spec_id);
  extern PT_NODE *pt_sort_spec_list_to_name_node_list (PARSER_CONTEXT * parser, PT_NODE * sort_spec_list);

  extern DB_OBJECT *pt_resolve_serial (PARSER_CONTEXT * parser, PT_NODE * node);
  extern int pt_check_grammar_charset_collation (PARSER_CONTEXT * parser, PT_NODE * charset_node, PT_NODE * coll_node,
						 int *charset, int *coll_id);
  extern bool pt_get_collation_info (const PT_NODE * node, PT_COLL_INFER * coll_infer);
  extern int pt_common_collation (PT_COLL_INFER * arg1_coll_infer, PT_COLL_INFER * arg2_coll_infer,
				  PT_COLL_INFER * arg3_coll_infer, const int args_w_coll, bool op_has_3_args,
				  int *common_coll, INTL_CODESET * common_cs);
  extern PT_NODE *pt_coerce_node_collation (PARSER_CONTEXT * parser, PT_NODE * node, const int coll_id,
					    const INTL_CODESET codeset, bool force_mode, bool use_collate_modifier,
					    PT_TYPE_ENUM wrap_type_for_maybe, PT_TYPE_ENUM wrap_type_collection);
  extern PT_NODE *pt_make_query_show_collation (PARSER_CONTEXT * parser, int like_where_syntax,
						PT_NODE * like_or_where_expr);

  extern int pt_get_query_expr_value (PARSER_CONTEXT * parser, PT_NODE * expr, DB_VALUE * expr_val);
  extern PT_NODE *pt_check_removable_expr_pre (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
  extern PT_NODE *pt_check_removable_expr_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);

  extern PT_NODE *pt_find_node_type_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern PT_NODE *pt_find_op_type_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern int pt_get_query_limit_value (PARSER_CONTEXT * parser, PT_NODE * query, DB_VALUE * limit_val, bool add_offset);
  extern DB_BIGINT pt_get_query_limit_from_query (PARSER_CONTEXT * parser, PT_NODE * query);
  extern bool pt_check_ordby_num_for_multi_range_opt (PARSER_CONTEXT * parser, PT_NODE * query, bool * mro_candidate,
						      bool * cannot_eval);

  extern int pt_split_delete_stmt (PARSER_CONTEXT * parser, PT_NODE * delete_stmt);

  extern const char *pt_partition_name (PARSER_CONTEXT * parser, const char *class_name, const char *partition);
  extern void pt_free_statement_xasl_id (PT_NODE * statement);
  extern int pt_check_enum_data_type (PARSER_CONTEXT * parser, PT_NODE * dt);
  extern bool pt_recompile_for_limit_optimizations (PARSER_CONTEXT * parser, PT_NODE * statement, int xasl_flag);
  extern bool pt_is_limit_unseen (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern bool pt_recompile_for_like_optimizations (PARSER_CONTEXT * parser, PT_NODE * statement, int xasl_flag);
  extern PT_NODE *pt_make_query_show_trace (PARSER_CONTEXT * parser);

  extern void insert_rewrite_names_in_value_clauses (PARSER_CONTEXT * parser, PT_NODE * insert_statement);
  extern int pt_name_occurs_in_from_list (PARSER_CONTEXT * parser, const char *name, PT_NODE * from_list);
  extern int pt_is_server_insert_with_generated_keys (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern int pt_prepare_count_optim_classes (PARSER_CONTEXT * parser, PT_NODE * stmt);

  extern PT_NODE *pt_has_non_groupby_column_node (PARSER_CONTEXT * parser, PT_NODE * node, void *arg,
						  int *continue_walk);
  extern int pt_compact_default_tree_to_stream (PARSER_CONTEXT * parser, PT_NODE * expr, char **stream,
						int *stream_size);
  extern PT_NODE *pt_compact_default_tree_from_stream (PARSER_CONTEXT * parser, const char *stream, int stream_size);
  extern int pt_compact_default_tree_properties (const char *stream, int stream_size, PT_VOLATILITY * volatility,
						 int *si_requirement);
  extern PT_NODE *pt_cdt_registry_tree (PARSER_CONTEXT * parser, const SM_ATTRIBUTE * att, PT_VOLATILITY * volatility);
  extern PT_NODE *pt_cdt_registry_tree_copy (PARSER_CONTEXT * parser, const SM_ATTRIBUTE * att, PT_NODE * err_node,
					     PT_VOLATILITY * volatility);
  extern void pt_cdt_registry_free (PARSER_CONTEXT * parser);
  extern bool pt_omitted_defaults_read_client (PARSER_CONTEXT * parser, PT_NODE * statement);
  extern PT_NODE *pt_own_default_tree (PT_NODE * value);
  extern PT_NODE *pt_has_name_oid (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);

  extern int pt_check_dblink_password (PARSER_CONTEXT * parser, const char *passwd, char *cipher, int ciper_size);

  extern PT_NODE *pt_set_user_specified_name (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern const char *pt_get_qualifier_name (PARSER_CONTEXT * parser, PT_NODE * name);
  extern void pt_set_sp_owner_to_table_column_types (PT_NODE * sp_node);
  extern const char *pt_get_name_with_qualifier_removed (const char *name);
  extern const char *pt_get_name_without_current_user_name (const char *name);

  extern void pt_rewrite_for_dblink (PARSER_CONTEXT * parser, PT_NODE * stmt);
  extern void pt_check_dblink_dml_sink_of_trigger_action (PARSER_CONTEXT * parser, PT_NODE * scope);
  extern const char *pt_dblink_dml_stmt_name (const PT_NODE * node, bool lower);
  extern PT_NODE *pt_check_dblink_query (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
  extern void pt_gather_dblink_cols_in_dml (PARSER_CONTEXT * parser, PT_NODE * stmt);
  extern void pt_gather_dblink_cols_in_dml_target (PARSER_CONTEXT * parser, PT_NODE * stmt, PT_NODE * spec);

  extern int pt_resolve_server_names (PARSER_CONTEXT * parser, PT_NODE * spec);

  extern void pt_free_dblink_remote_cols (PARSER_CONTEXT * parser);
  extern int pt_check_dblink_column_alias (PARSER_CONTEXT * parser, PT_NODE * dblink);
  extern int pt_dblink_get_remote_col_charset (void *remote_col_list, const char *col_name);
  extern bool pt_dblink_is_remote_col_name (PT_NODE * dblink, const char *col_name);
  extern PT_DBLINK_VALUE_CLASS pt_dblink_dml_classify_value (PT_NODE * value, PT_NODE * target, PT_NODE * source);
  extern bool pt_dblink_type_is_unreadable (PT_TYPE_ENUM type);
  extern bool pt_dblink_dml_has_marked_literal (PT_NODE * value);

  /* Remote MERGE with a local source (parser_support.c). The walk over the source columns it
   * binds, the ON key type check and the shape gate. */
  typedef void (*PT_DBLINK_MERGE_BIND_FN) (PARSER_CONTEXT * parser, PT_NODE * value, bool is_key, void *arg);
  extern int pt_dblink_merge_walk_binds (PARSER_CONTEXT * parser, PT_NODE * merge, PT_DBLINK_MERGE_BIND_FN fn,
					 void *arg);
  extern int pt_dblink_merge_check_key_types (PARSER_CONTEXT * parser, PT_NODE * merge);
  extern bool pt_dblink_merge_is_inscope (PARSER_CONTEXT * parser, PT_NODE * merge);

  extern PT_NODE *pt_count_name_nodes (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
#ifdef __cplusplus
}
#endif

#if defined __cplusplus
extern void pt_move_node (REFPTR (PT_NODE, destp), REFPTR (PT_NODE, srcp));
#endif // c++

#endif /* _PARSER_H_ */
