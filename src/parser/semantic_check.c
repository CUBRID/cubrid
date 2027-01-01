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
 * semantic_check.c - semantic checking functions
 */

#include "parse_tree.h"
#ident "$Id$"

#include "config.h"

#include <assert.h>

#include "authenticate.h"
#include "error_manager.h"
#include "parser.h"
#include "parser_message.h"
#include "semantic_check.h"
#include "memory_alloc.h"
#include "jsp_cl.h"
#include "execute_schema.h"
#include "execute_statement.h"
#include "set_object.h"
#include "schema_manager.h"
#include "release_string.h"
#include "dbi.h"
#include "db.h"
#include "xasl_generation.h"
#include "view_transform.h"
#include "show_meta.h"
#include "partition.h"
#include "db_json.hpp"
#include "object_primitive.h"
#include "db_client_type.hpp"
#include "msgcat_glossary.hpp"
#include "network_interface_cl.h"

#include "dbtype.h"
#define PT_CHAIN_LENGTH 10

typedef enum
{ PT_CAST_VALID, PT_CAST_INVALID, PT_CAST_UNSUPPORTED } PT_CAST_VAL;

typedef enum
{ PT_UNION_COMP = 1, PT_UNION_INCOMP = 0,
  PT_UNION_INCOMP_CANNOT_FIX = -1, PT_UNION_ERROR = -2
} PT_UNION_COMPATIBLE;

typedef struct seman_compatible_info
{
  int idx;
  PT_TYPE_ENUM type_enum;
  int prec;
  int scale;
  bool force_cast;
  PT_COLL_INFER coll_infer;
  const PT_NODE *ref_att;	/* column node having current compat info */
} SEMAN_COMPATIBLE_INFO;

typedef enum
{
  RANGE_MIN = 0,
  RANGE_MAX = 1
} RANGE_MIN_MAX_ENUM;

typedef struct PT_VALUE_LINKS
{
  PT_NODE *vallink;
  struct PT_VALUE_LINKS *next;
} PT_VALUE_LINKS;

typedef struct db_value_plist
{
  struct db_value_plist *next;
  DB_VALUE *val;
} DB_VALUE_PLIST;

typedef struct
{
  PT_NODE *chain[PT_CHAIN_LENGTH];
  PT_NODE **chain_ptr;
  int chain_size;
  int chain_length;
  UINTPTR spec_id;
} PT_CHAIN_INFO;

/* what pt_find_number_and_column () finds in a condition */
typedef struct
{
  bool is_orderby_for;		/* look for ORDERBY_NUM (), not for ROWNUM and INST_NUM () */
  bool has_number;
  bool has_column;
} PT_NUMBER_TERM_INFO;

static PT_NODE *pt_derive_attribute (PARSER_CONTEXT * parser, PT_NODE * c);
static PT_NODE *pt_get_attributes (PARSER_CONTEXT * parser, const DB_OBJECT * c);
static PT_MISC_TYPE pt_get_class_type (PARSER_CONTEXT * parser, const DB_OBJECT * cls);
static int pt_number_of_attributes (PARSER_CONTEXT * parser, PT_NODE * stmt, PT_NODE ** attrs);
static int pt_is_real_class_of_vclass (PARSER_CONTEXT * parser, const PT_NODE * s_class, const PT_NODE * d_class);
static int pt_objects_assignable (PARSER_CONTEXT * parser, const PT_NODE * d_class_dt, const PT_NODE * s_class);
static int pt_class_compatible (PARSER_CONTEXT * parser, const PT_NODE * class1, const PT_NODE * class2,
				bool view_definition_context);
static bool pt_vclass_compatible (PARSER_CONTEXT * parser, const PT_NODE * att, const PT_NODE * qcol);
static int pt_type_assignable (PARSER_CONTEXT * parser, const PT_NODE * d_type, const PT_NODE * s_type);
static int pt_collection_compatible (PARSER_CONTEXT * parser, const PT_NODE * col1, const PT_NODE * col2,
				     bool view_definition_context);
static PT_UNION_COMPATIBLE pt_union_compatible (PARSER_CONTEXT * parser, PT_NODE * item1, PT_NODE * item2,
						bool view_definition_context, bool * is_object_type);
static bool pt_is_compatible_without_cast (PARSER_CONTEXT * parser, SEMAN_COMPATIBLE_INFO * dest_sci, PT_NODE * src,
					   bool * is_cast_allowed);
static PT_NODE *pt_to_compatible_cast (PARSER_CONTEXT * parser, PT_NODE * node, SEMAN_COMPATIBLE_INFO * cinfo,
				       int num_cinfo);
static void pt_get_compatible_info_from_node (const PT_NODE * att, SEMAN_COMPATIBLE_INFO * cinfo);
static PT_NODE *pt_get_common_type_for_union (PARSER_CONTEXT * parser, PT_NODE * att1, PT_NODE * att2,
					      SEMAN_COMPATIBLE_INFO * cinfo, int idx, bool * need_cast);
static PT_NODE *pt_append_statements_on_add_attribute (PARSER_CONTEXT * parser, PT_NODE * statement_list,
						       PT_NODE * stmt_node, const char *class_name,
						       const char *attr_name, PT_NODE * attr);
#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
static PT_NODE *pt_append_statements_on_change_default (PARSER_CONTEXT * parser, PT_NODE * statement_list,
							PT_NODE * stmt_node, const char *class_name,
							const char *attr_name, PT_NODE * value);
static PT_NODE *pt_append_statements_on_drop_attributes (PARSER_CONTEXT * parser, PT_NODE * statement_list,
							 const char *class_name_list);
#endif
static PT_NODE *pt_values_query_to_compatible_cast (PARSER_CONTEXT * parser, PT_NODE * node,
						    SEMAN_COMPATIBLE_INFO * cinfo, int num_cinfo);
static PT_NODE *pt_make_cast_with_compatible_info (PARSER_CONTEXT * parser, PT_NODE * att, PT_NODE * next_att,
						   SEMAN_COMPATIBLE_INFO * cinfo, bool * new_cast_added);
static SEMAN_COMPATIBLE_INFO *pt_get_values_query_compatible_info (PARSER_CONTEXT * parser, PT_NODE * node,
								   bool * need_cast);
static void pt_keep_typed_null_column (PT_NODE * att);
static SEMAN_COMPATIBLE_INFO *pt_get_compatible_info (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * select_list1,
						      PT_NODE * select_list2, bool * need_cast);
static bool pt_null_takes_info_of (const SEMAN_COMPATIBLE_INFO * cinfo);
static bool pt_combine_compatible_info (PARSER_CONTEXT * parser, SEMAN_COMPATIBLE_INFO * cinfo1,
					SEMAN_COMPATIBLE_INFO * cinfo2, PT_NODE * att1, PT_NODE * att2, int index);
static bool pt_update_compatible_info (PARSER_CONTEXT * parser, SEMAN_COMPATIBLE_INFO * cinfo, PT_TYPE_ENUM common_type,
				       SEMAN_COMPATIBLE_INFO * att1_info, SEMAN_COMPATIBLE_INFO * att2_info);
static bool pt_fold_union_needs_derived (PARSER_CONTEXT * parser, PT_NODE * union_node, PT_NODE * active);
static bool pt_folds_without_distinct (PT_NODE * query);
static PT_NODE *pt_set_operation_select_list (PARSER_CONTEXT * parser, PT_NODE * union_node, PT_NODE * first);
static bool pt_orderby_matches_select_list (PARSER_CONTEXT * parser, PT_NODE * order_by, PT_NODE * select_list,
					    bool to_positions);
static bool pt_fold_union_collation (PARSER_CONTEXT * parser, PT_NODE * active, PT_NODE * empty_list,
				     bool explicit_only, SEMAN_COMPATIBLE_INFO ** cinfo, int *cinfo_cnt);
static void pt_fold_union_keep_collate (PT_NODE * active, SEMAN_COMPATIBLE_INFO * cinfo, int cinfo_cnt);
static bool pt_fold_union_is_kept_collate (PT_NODE * col);
static const char *pt_set_operation_column_name (PARSER_CONTEXT * parser, PT_NODE * col, bool * printed);
static void pt_fold_union_name_columns (PARSER_CONTEXT * parser, PT_NODE * active, PT_NODE * select_list);
static PT_NODE *pt_fold_union_as_derived (PARSER_CONTEXT * parser, PT_NODE * active, PT_NODE * select_list,
					  bool distinct);

#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
static PT_NODE *pt_make_parameter (PARSER_CONTEXT * parser, const char *name, int is_out_parameter);
static PT_NODE *pt_append_statements_on_insert (PARSER_CONTEXT * parser, PT_NODE * stmt_node, const char *class_name,
						const char *attr_name, PT_NODE * value, PT_NODE * parameter);
static PT_NODE *pt_append_statements_on_update (PARSER_CONTEXT * parser, PT_NODE * stmt_node, const char *class_name,
						const char *attr_name, const char *alias_name, PT_NODE * value,
						PT_NODE ** where_ptr);
static PT_NODE *pt_append_statements_on_delete (PARSER_CONTEXT * parser, PT_NODE * stmt_node, const char *class_name,
						const char *attr_name, const char *alias_name, PT_NODE ** where_ptr);
static void pt_resolve_insert_external (PARSER_CONTEXT * parser, PT_NODE * insert);
static void pt_resolve_update_external (PARSER_CONTEXT * parser, PT_NODE * update);
static void pt_resolve_delete_external (PARSER_CONTEXT * parser, PT_NODE * delete);
static PT_NODE *pt_make_default_value (PARSER_CONTEXT * parser, const char *class_name, const char *attr_name);
#endif /* ENABLE_UNUSED_FUNCTION */
static void pt_resolve_default_external (PARSER_CONTEXT * parser, PT_NODE * alter);
/* what a DEFAULT clause is written for, which decides the rules pt_check_data_default applies */
typedef enum
{
  PT_DEFAULT_OF_COLUMN,
  PT_DEFAULT_OF_CLASS_ATTRIBUTE,	/* sets the one value of the attribute at DDL time, like a SHARED value */
  PT_DEFAULT_OF_SP_PARAM	/* a column DEFAULT, but shown as written: a legacy function without its parentheses */
} PT_DEFAULT_OWNER;

/* the owner of the DEFAULT of an attribute definition (a) */
#define PT_ATTR_DEFAULT_OWNER(a) \
  ((a)->info.attr_def.attr_type == PT_META_ATTR ? PT_DEFAULT_OF_CLASS_ATTRIBUTE : PT_DEFAULT_OF_COLUMN)

static PT_NODE *pt_check_data_default (PARSER_CONTEXT * parser, PT_NODE * data_default_list, PT_DEFAULT_OWNER owner);
static PT_NODE *pt_find_query (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *pt_find_aggregate_function (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *pt_find_aggregate_analytic_pre (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *pt_find_aggregate_analytic_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg,
						 int *continue_walk);
static PT_NODE *pt_find_aggregate_analytic_in_where (PARSER_CONTEXT * parser, PT_NODE * node);
static PT_NODE *pt_find_method_call (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *pt_find_invalid_uuid_version (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static PT_NODE *pt_find_hierarchical_op (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk);
static void pt_check_attribute_domain (PARSER_CONTEXT * parser, PT_NODE * attr_defs, PT_MISC_TYPE class_type,
				       const char *self, const bool reuse_oid, PT_NODE * stmt);
static void pt_check_mutable_attributes (PARSER_CONTEXT * parser, DB_OBJECT * cls, PT_NODE * attr_defs);
static bool pt_ddl_has_host_var (PARSER_CONTEXT * parser, PT_NODE * stmt);
static void pt_check_alter (PARSER_CONTEXT * parser, PT_NODE * alter, bool has_host_var);
static const char *attribute_name (PARSER_CONTEXT * parser, PT_NODE * att);
static int is_shared_attribute (PARSER_CONTEXT * parser, PT_NODE * att);
static int pt_find_partition_column_count_func (PT_NODE * func, PT_NODE ** name_node);
static int pt_find_partition_column_count (PT_NODE * expr, PT_NODE ** name_node);
static int pt_value_links_add (PARSER_CONTEXT * parser, PT_NODE * val, PT_NODE * parts, PT_VALUE_LINKS * ptl);

static int pt_check_partition_values (PARSER_CONTEXT * parser, PT_TYPE_ENUM desired_type, PT_NODE * data_type,
				      PT_VALUE_LINKS * ptl, PT_NODE * parts);
static void pt_check_partitions (PARSER_CONTEXT * parser, PT_NODE * stmt, MOP dbobj, bool has_host_var);
static int partition_range_min_max (DB_VALUE ** dest, DB_VALUE * inval, int min_max);
static int db_value_list_add (DB_VALUE_PLIST ** ptail, DB_VALUE * val);
static int db_value_list_find (const DB_VALUE_PLIST * phead, const DB_VALUE * val);
static int db_value_list_finddel (DB_VALUE_PLIST ** phead, DB_VALUE * val);
static void pt_check_alter_partition (PARSER_CONTEXT * parser, PT_NODE * stmt, MOP dbobj, bool has_host_var);
static bool pt_attr_refers_to_self (PARSER_CONTEXT * parser, PT_NODE * attr, const char *self);
static bool pt_is_compatible_type (const PT_TYPE_ENUM arg1_type, const PT_TYPE_ENUM arg2_type);
static PT_UNION_COMPATIBLE pt_check_vclass_attr_qspec_compatible (PARSER_CONTEXT * parser, PT_NODE * attr,
								  PT_NODE * col);
static PT_NODE *pt_check_vclass_query_spec (PARSER_CONTEXT * parser, PT_NODE * qry, PT_NODE * attrs, const char *self,
					    const bool do_semantic_check, PT_NODE ** reached);
static PT_NODE *pt_type_cast_vclass_query_spec (PARSER_CONTEXT * parser, PT_NODE * qry, PT_NODE * attrs);
static void pt_check_create_view (PARSER_CONTEXT * parser, PT_NODE * stmt);
static void pt_check_create_entity (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_create_user (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_create_index (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_alter_synonym (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_create_synonym (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_drop_synonym (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_rename_synonym (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_sensitivity_label (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_create_package (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_create_stored_procedure (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_drop (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_report_no_memory (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_grant_revoke (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_method (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_truncate (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_kill (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_alter_serial (PARSER_CONTEXT * parser, PT_NODE * node);
static bool pt_check_one_server_owner (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * owner_name,
				       const char *statement);
static void pt_check_server_owners (PARSER_CONTEXT * parser, PT_NODE * node);
static void pt_check_update_stats (PARSER_CONTEXT * parser, PT_NODE * node);
static PT_NODE *pt_check_single_valued_node (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_check_single_valued_node_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg,
						  int *continue_walk);
static void pt_check_into_clause (PARSER_CONTEXT * parser, PT_NODE * qry);
static PT_NODE *pt_check_into_clause_in_set_operand (PARSER_CONTEXT * parser, PT_NODE * node, void *arg,
						     int *continue_walk);
static void pt_check_semi_anti_join (PARSER_CONTEXT * parser, PT_NODE * stmt);
static void pt_mark_click_counter_targets (PARSER_CONTEXT * parser, PT_NODE * select);
static int pt_normalize_path (PARSER_CONTEXT * parser, REFPTR (char, c));
static int pt_json_str_codeset_normalization (PARSER_CONTEXT * parser, REFPTR (char, c));
static int pt_check_json_table_node (PARSER_CONTEXT * parser, PT_NODE * node);
static PT_NODE *pt_semantic_check_local (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_gen_isnull_preds (PARSER_CONTEXT * parser, PT_NODE * pred, PT_CHAIN_INFO * chain);
static PT_NODE *pt_path_chain (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_expand_isnull_preds_helper (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_expand_isnull_preds (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_check_and_replace_hostvar (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_check_with_clause (PARSER_CONTEXT * parser, PT_NODE * node);
static PT_NODE *pt_check_with_info (PARSER_CONTEXT * parser, PT_NODE * node, SEMANTIC_CHK_INFO * info);
static DB_OBJECT *pt_find_class (PARSER_CONTEXT * parser, PT_NODE * p, bool for_update);
static void pt_check_unique_attr (PARSER_CONTEXT * parser, const char *entity_name, PT_NODE * att,
				  PT_NODE_TYPE att_type);
static void pt_check_function_index_expr (PARSER_CONTEXT * parser, PT_NODE * node);
static PT_NODE *pt_check_function_index_expr_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg,
						  int *continue_walk);
static void pt_check_assignments (PARSER_CONTEXT * parser, PT_NODE * stmt);
static PT_NODE *pt_replace_names_in_update_values (PARSER_CONTEXT * parser, PT_NODE * update);
static PT_NODE *pt_replace_referenced_attributes (PARSER_CONTEXT * parser, PT_NODE * node, void *arg,
						  int *continue_walk);
static PT_NODE *pt_coerce_insert_values (PARSER_CONTEXT * parser, PT_NODE * stmt);
static void pt_check_xaction_list (PARSER_CONTEXT * parser, PT_NODE * node);
static PT_NODE *pt_count_iso_nodes (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_count_time_nodes (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_check_isolation_lvl (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_check_constraint (PARSER_CONTEXT * parser, const PT_NODE * create, const PT_NODE * constraint);
static PT_NODE *pt_check_constraints (PARSER_CONTEXT * parser, const PT_NODE * create);
static int pt_check_auto_increment_table_option (PARSER_CONTEXT * parser, PT_NODE * create);
static DB_OBJECT *pt_check_user_exists (PARSER_CONTEXT * parser, PT_NODE * cls_ref);
static int pt_collection_assignable (PARSER_CONTEXT * parser, const PT_NODE * d_col, const PT_NODE * s_col);
static int pt_assignment_class_compatible (PARSER_CONTEXT * parser, PT_NODE * lhs, PT_NODE * rhs);
static PT_NODE *pt_assignment_compatible (PARSER_CONTEXT * parser, PT_NODE * lhs, PT_NODE * rhs);
static PT_CAST_VAL pt_get_cast_validity (PT_TYPE_ENUM arg_type, PT_TYPE_ENUM cast_type);
static int pt_check_defaultf (PARSER_CONTEXT * parser, PT_NODE * node);
static PT_NODE *pt_check_vclass_union_spec (PARSER_CONTEXT * parser, PT_NODE * qry, PT_NODE * attrds);
static int pt_check_group_concat_order_by (PARSER_CONTEXT * parser, PT_NODE * func);
static bool pt_has_parameters (PARSER_CONTEXT * parser, PT_NODE * stmt);
static PT_NODE *pt_is_parameter_node (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_resolve_sort_spec_expr (PARSER_CONTEXT * parser, PT_NODE * sort_spec, PT_NODE * select_list);
static PT_NODE *pt_find_matching_sort_spec (PARSER_CONTEXT * parser, PT_NODE * spec, PT_NODE * spec_list,
					    PT_NODE * select_list);
static PT_NODE *pt_remove_unusable_sort_specs (PARSER_CONTEXT * parser, PT_NODE * list, PT_NODE * select_list);
static PT_NODE *pt_check_analytic_function (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_check_filter_index_expr_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_check_filter_index_expr_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg,
						 int *continue_walk);
static void pt_check_filter_index_expr (PARSER_CONTEXT * parser, PT_NODE * atts, PT_NODE * node, MOP db_obj);
static PT_NODE *pt_check_sub_insert (PARSER_CONTEXT * parser, PT_NODE * node, void *void_arg, int *continue_walk);
static PT_NODE *pt_get_assignments (PT_NODE * node, bool * dblinked);
static int pt_check_cume_dist_percent_rank_order_by (PARSER_CONTEXT * parser, PT_NODE * func);
static PT_UNION_COMPATIBLE pt_get_select_list_coll_compat (PARSER_CONTEXT * parser, PT_NODE * query,
							   SEMAN_COMPATIBLE_INFO * cinfo, int num_cinfo);
static PT_UNION_COMPATIBLE pt_apply_attr_list_collation (PARSER_CONTEXT * parser, PT_NODE * query, PT_NODE ** attrs,
							 bool set_query_type, SEMAN_COMPATIBLE_INFO * cinfo,
							 int num_cinfo);
static PT_UNION_COMPATIBLE pt_apply_union_select_list_collation (PARSER_CONTEXT * parser, PT_NODE * query,
								 SEMAN_COMPATIBLE_INFO * cinfo, int num_cinfo);
static PT_NODE *pt_mark_union_leaf_nodes (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);

static void pt_check_vacuum (PARSER_CONTEXT * parser, PT_NODE * node);

static PT_NODE *pt_find_number_and_column (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static void pt_check_number_terms (PARSER_CONTEXT * parser, PT_NODE * cond, bool is_orderby_for);
static PT_NODE *pt_permit_number_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_check_number_with_column (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static PT_NODE *pt_check_where (PARSER_CONTEXT * parser, PT_NODE * node);

static int pt_check_range_partition_strict_increasing (PARSER_CONTEXT * parser, PT_NODE * stmt, PT_NODE * part,
						       PT_NODE * part_next, PT_NODE * column_dt);
static int pt_coerce_partition_value_with_data_type (PARSER_CONTEXT * parser, PT_NODE * value, PT_NODE * data_type);
static int pt_check_default_value_param_for_stored_procedure (PARSER_CONTEXT * parser, PT_NODE * param);
static bool pt_is_direct_internal_lob_dml_source (PARSER_CONTEXT * parser, PT_TYPE_ENUM target_type,
						  const PT_NODE * source);

/*
 * pt_is_internal_lob_literal_source () - Is arg a literal, optionally under CAST?
 *
 * Note:
 *   pt_fold_internal_lob_direct_source_values () evaluates a direct source once at prepare time. Anything but a
 *   literal (host variable, NEXT_VALUE, SYS_DATETIME, ...) can change per execution and must take the ordinary path.
 */
static bool
pt_is_internal_lob_literal_source (const PT_NODE * arg)
{
  while (arg != NULL && arg->node_type == PT_EXPR && arg->info.expr.op == PT_CAST)
    {
      arg = arg->info.expr.arg1;
    }

  return arg != NULL && arg->node_type == PT_VALUE;
}

static bool
pt_is_direct_internal_lob_dml_source (PARSER_CONTEXT * parser, PT_TYPE_ENUM target_type, const PT_NODE * source)
{
  PT_NODE *arg1;

  if (source == NULL || source->node_type != PT_EXPR)
    {
      return false;
    }

  arg1 = (PT_NODE *) source->info.expr.arg1;

  if (target_type == PT_TYPE_CLOB)
    {
      if (source->info.expr.op == PT_CLOB_FROM_FILE)
	{
	  return pt_is_internal_lob_literal_source (arg1);
	}
      if (source->info.expr.op == PT_CFILE_TO_CLOB)
	{
	  /* a *_FROM_FILE argument with a literal path can be folded at prepare time */
	  return pt_is_internal_lob_literal_source (arg1)
	    || (pt_is_internal_lob_file_source_expr (arg1) && pt_is_internal_lob_literal_source (arg1->info.expr.arg1));
	}
      return source->info.expr.op == PT_CHAR_TO_CLOB && pt_is_internal_lob_literal_source (arg1);
    }

  if (target_type == PT_TYPE_BLOB)
    {
      if (source->info.expr.op == PT_BLOB_FROM_FILE)
	{
	  return pt_is_internal_lob_literal_source (arg1);
	}
      if (source->info.expr.op == PT_BFILE_TO_BLOB)
	{
	  return pt_is_internal_lob_literal_source (arg1)
	    || (pt_is_internal_lob_file_source_expr (arg1) && pt_is_internal_lob_literal_source (arg1->info.expr.arg1));
	}
      return (source->info.expr.op == PT_BIT_TO_BLOB || source->info.expr.op == PT_CHAR_TO_BLOB)
	&& pt_is_internal_lob_literal_source (arg1);
    }

  return false;
}

/*
 * pt_mark_direct_internal_lob_source () - Flag source when it is the direct streaming value of a target_type column.
 */
static void
pt_mark_direct_internal_lob_source (PARSER_CONTEXT * parser, PT_TYPE_ENUM target_type, PT_NODE * source)
{
  if (PT_IS_LOB_TYPE (target_type) && pt_is_direct_internal_lob_dml_source (parser, target_type, source))
    {
      source->info.expr.is_lob_direct_target = true;
    }
}

/*
 * pt_mark_direct_internal_lob_values () - pt_mark_direct_internal_lob_source () for each column of a VALUES list.
 */
static void
pt_mark_direct_internal_lob_values (PARSER_CONTEXT * parser, PT_NODE * attr_list, PT_NODE * values)
{
  for (; attr_list != NULL && values != NULL; attr_list = attr_list->next, values = values->next)
    {
      pt_mark_direct_internal_lob_source (parser, attr_list->type_enum, values);
    }
}

typedef struct internal_lob_prepare_check INTERNAL_LOB_PREPARE_CHECK;
struct internal_lob_prepare_check
{
  int direct_source_depth;
  bool saw_file_source;
  bool saw_uncovered_file_source;
};

static PT_NODE *
pt_check_internal_lob_prepare_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  INTERNAL_LOB_PREPARE_CHECK *check = (INTERNAL_LOB_PREPARE_CHECK *) arg;

  *continue_walk = PT_CONTINUE_WALK;
  if (pt_is_internal_lob_direct_source_expr (node))
    {
      check->direct_source_depth++;
    }

  if (pt_is_internal_lob_file_source_expr (node))
    {
      check->saw_file_source = true;
      if (check->direct_source_depth == 0)
	{
	  check->saw_uncovered_file_source = true;
	}
    }
  return node;
}

static PT_NODE *
pt_check_internal_lob_prepare_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  INTERNAL_LOB_PREPARE_CHECK *check = (INTERNAL_LOB_PREPARE_CHECK *) arg;

  if (pt_is_internal_lob_direct_source_expr (node))
    {
      check->direct_source_depth--;
    }
  return node;
}

static void
pt_allow_direct_internal_lob_file_dml_prepare (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  INTERNAL_LOB_PREPARE_CHECK check = { 0, false, false };

  if (statement == NULL || !statement->flag.cannot_prepare_only_internal_lob_file)
    {
      return;
    }

  (void) parser_walk_tree (parser, statement, pt_check_internal_lob_prepare_pre, &check,
			   pt_check_internal_lob_prepare_post, &check);
  if (check.saw_file_source && !check.saw_uncovered_file_source)
    {
      statement->flag.cannot_prepare = 0;
      statement->flag.cannot_prepare_only_internal_lob_file = 0;
    }
}

/*
 * pt_null_takes_info_of () - can an untyped NULL in a set operation or VALUES column take this domain as it is
 *   return: true if the NULL side is cast to the domain, false if the column is left as it is
 *   cinfo(in): compatible info of the non-NULL side
 *
 * Note: a string or numeric info without precision is no domain.
 * shortcut: host variables, objects, collections and ENUM leave the NULL side uncast because the compatible info
 *   cannot carry their class or element domain, and bit strings because the compatible info keeps no bit length and
 *   a bit string NULL cast kept for execution breaks the list file; extend when such a column must keep its type.
 */
static bool
pt_null_takes_info_of (const SEMAN_COMPATIBLE_INFO * cinfo)
{
  PT_TYPE_ENUM type = cinfo->type_enum;

  if (PT_IS_BIT_STRING_TYPE (type))
    {
      return false;
    }
  if (PT_IS_STRING_TYPE (type) || type == PT_TYPE_NUMERIC)
    {
      return cinfo->prec != 0;
    }

  return ((PT_IS_NUMERIC_TYPE (type) && type != PT_TYPE_LOGICAL) || PT_IS_DATE_TIME_TYPE (type)
	  || type == PT_TYPE_JSON || PT_IS_LOBFILE_TYPE (type));
}

/* pt_combine_compatible_info () - combine two cinfo into cinfo1
 *   return: true if compatible, else false
 *   cinfo1(in);
 *   cinfo2(in):
 *   att1(in):
 *   att2(in):
 *   index(in): for update the idx of cinfo1
 */
static bool
pt_combine_compatible_info (PARSER_CONTEXT * parser, SEMAN_COMPATIBLE_INFO * cinfo1, SEMAN_COMPATIBLE_INFO * cinfo2,
			    PT_NODE * att1, PT_NODE * att2, int index)
{
  PT_TYPE_ENUM common_type;
  bool is_compatible = false;

  assert (parser != NULL && cinfo1 != NULL && cinfo2 != NULL);
  assert (att1 != NULL && att2 != NULL);

  /* init cinfo before combine */
  if (cinfo1->idx == -1 && cinfo2->idx == -1)
    {
      return true;
    }

  if (cinfo1->idx == -1)
    {
      cinfo1->idx = index;
      pt_get_compatible_info_from_node (att1, cinfo1);
    }

  if (cinfo2->idx == -1)
    {
      cinfo2->idx = index;
      pt_get_compatible_info_from_node (att2, cinfo2);
    }

  /* an untyped NULL does not type the column: the other side keeps its domain */
  if (cinfo2->type_enum == PT_TYPE_NULL && pt_null_takes_info_of (cinfo1))
    {
      return true;
    }
  if (cinfo1->type_enum == PT_TYPE_NULL && pt_null_takes_info_of (cinfo2))
    {
      *cinfo1 = *cinfo2;
      return true;
    }

  common_type = pt_common_type (cinfo1->type_enum, cinfo2->type_enum);
  is_compatible = pt_update_compatible_info (parser, cinfo1, common_type, cinfo1, cinfo2);

  return is_compatible;
}

/* pt_update_compatible_info () - update cinfo after get common type for cast
 *   return: true if compatible, else false
 *   cinfo(in);
 *   common_type(in):
 *   int p1, s1, p2, s2: prec1,scale1,prec2 and scale2
 */
static bool
pt_update_compatible_info (PARSER_CONTEXT * parser, SEMAN_COMPATIBLE_INFO * cinfo, PT_TYPE_ENUM common_type,
			   SEMAN_COMPATIBLE_INFO * att1_info, SEMAN_COMPATIBLE_INFO * att2_info)
{
  bool is_compatible = false;

  assert (parser != NULL && cinfo != NULL);
  assert (att1_info != NULL && att2_info != NULL);

  switch (common_type)
    {
    case PT_TYPE_CHAR:
    case PT_TYPE_VARCHAR:
    case PT_TYPE_BIT:
    case PT_TYPE_VARBIT:
      is_compatible = true;

      if (common_type == PT_TYPE_CHAR || common_type == PT_TYPE_VARCHAR)
	{
	  cinfo->type_enum = PT_TYPE_VARCHAR;
	}
      else
	{
	  cinfo->type_enum = PT_TYPE_VARBIT;
	}

      if (att1_info->prec == DB_DEFAULT_PRECISION || att2_info->prec == DB_DEFAULT_PRECISION)
	{
	  cinfo->prec = DB_DEFAULT_PRECISION;
	}
      else
	{
	  cinfo->prec = MAX (att1_info->prec, att2_info->prec);
	  if (cinfo->prec == 0)
	    {
	      cinfo->prec = DB_DEFAULT_PRECISION;
	    }
	}
      break;

    case PT_TYPE_NUMERIC:
      is_compatible = true;

      cinfo->type_enum = common_type;

      cinfo->scale = DB_DEFAULT_NUMERIC_SCALE;
      cinfo->prec = DB_DEFAULT_NUMERIC_PRECISION;
      break;

    case PT_TYPE_SET:
    case PT_TYPE_MULTISET:
    case PT_TYPE_SEQUENCE:
      /* NEVER try to fix set types */
      is_compatible = true;
      break;
    case PT_TYPE_NONE:
      is_compatible = false;
      break;

    default:
      is_compatible = true;
      cinfo->type_enum = common_type;
      break;
    }

  return is_compatible;
}

/* pt_values_query_to_compatible_cast () - cast select list with cinfo
 *   return:
 *   parser(in):
 *   node(in):
 *   cinfo(in):
 */
static PT_NODE *
pt_values_query_to_compatible_cast (PARSER_CONTEXT * parser, PT_NODE * node, SEMAN_COMPATIBLE_INFO * cinfo,
				    int num_cinfo)
{
  PT_NODE *node_list, *result = node;
  int i;
  PT_NODE *attrs, *att;
  PT_NODE *prev_att, *next_att, *new_att = NULL;
  bool new_cast_added;
  bool need_to_cast;
  PT_NODE_LIST_INFO *cur_node_list_info;
  bool is_select_data_type_set = false;
  SEMAN_COMPATIBLE_INFO att_cinfo;

  assert (parser != NULL && node != NULL && cinfo != NULL);
  assert (node->node_type == PT_SELECT && PT_IS_VALUE_QUERY (node));

  node_list = node->info.query.q.select.list;
  assert (node_list);

  for (; node_list; node_list = node_list->next)
    {
      cur_node_list_info = &node_list->info.node_list;
      attrs = cur_node_list_info->list;

      prev_att = NULL;
      for (att = attrs, i = 0; i < num_cinfo && att != NULL; ++i, att = next_att)
	{
	  bool is_cast_allowed = true;

	  new_cast_added = false;
	  next_att = att->next;
	  need_to_cast = false;
	  if (cinfo[i].idx == i)
	    {
	      if (!pt_is_compatible_without_cast (parser, &(cinfo[i]), att, &is_cast_allowed))
		{
		  need_to_cast = true;
		  if ((PT_IS_STRING_TYPE (att->type_enum) || att->type_enum == PT_TYPE_NUMERIC)
		      && att->data_type == NULL)
		    {
		      result = NULL;
		      goto end;
		    }
		}
	    }

	  if (need_to_cast)
	    {
	      if (!is_cast_allowed)
		{
		  result = NULL;
		  goto end;
		}

	      memcpy (&att_cinfo, &(cinfo[i]), sizeof (att_cinfo));

	      if (PT_HAS_COLLATION (att->type_enum) && att->data_type != NULL)
		{
		  /* keep the collation of the value, as pt_to_compatible_cast () does for a select list: the one in cinfo
		   * is not inferred, and the collation of a set operation already cast to it must stay */
		  att_cinfo.coll_infer.coll_id = att->data_type->info.data_type.collation_id;
		  att_cinfo.coll_infer.codeset = (INTL_CODESET) att->data_type->info.data_type.units;
		}

	      new_att = pt_make_cast_with_compatible_info (parser, att, next_att, &att_cinfo, &new_cast_added);
	      if (new_att == NULL)
		{
		  goto out_of_mem;
		}

	      if (new_cast_added)
		{
		  att = new_att;
		}

	      if (prev_att == NULL)
		{
		  cur_node_list_info->list = att;
		  if (is_select_data_type_set == false)
		    {
		      node->type_enum = att->type_enum;
		      if (node->data_type)
			{
			  parser_free_tree (parser, node->data_type);
			}
		      node->data_type = parser_copy_tree_list (parser, att->data_type);
		      is_select_data_type_set = true;
		    }
		}
	      else
		{
		  prev_att->next = att;
		}
	    }
	  prev_att = att;
	}
    }

end:
  return result;

out_of_mem:
  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
  return NULL;
}

/*
 * pt_type_union_bind () - CBRD-27583: in the compilation of a bind type signature, a user host
 *   variable a set operation's or a VALUES column leaves untyped (MAYBE) against a typed operand that is not a bind
 *   takes its value's type, so the column's common type and casts are a literal's of that type (a NULL's a NULL
 *   literal's); the position compiles as value-typed (pt_assign_host_var_positions records the value's domain).
 *   A bind its context types (expected domain, a PL static SQL bind's declared type), a column of binds alone
 *   (binds of different types fail with -494), and a bind against a number or a string keep their compilation: a
 *   typed bind is fully coercible and would pass the collation check, and a number's column keeps the type it has
 *   without a signature, whether or not another column makes the statement compile a signature.
 */
static void
pt_type_union_bind (PARSER_CONTEXT * parser, PT_NODE * att, const PT_NODE * mate)
{
  if (mate->node_type == PT_HOST_VAR || mate->type_enum == PT_TYPE_MAYBE || mate->type_enum == PT_TYPE_NONE
      || mate->type_enum == PT_TYPE_NULL || PT_IS_NUMERIC_TYPE (mate->type_enum)
      || PT_IS_STRING_TYPE (mate->type_enum) || PT_HAS_COLLATION (mate->type_enum))
    {
      return;
    }
  (void) pt_type_host_var_by_value (parser, att);
}

/*
 * pt_keep_typed_null_column () - keep the type of a typed NULL (CAST (NULL AS T)) in a set operation or VALUES
 *				   column; folding would make it an untyped NULL after the column was typed T
 *   return: none
 *   att(in): column of a select list or VALUES row
 */
static void
pt_keep_typed_null_column (PT_NODE * att)
{
  /* bit strings are left out as in pt_null_takes_info_of */
  if (att->node_type == PT_EXPR && att->info.expr.op == PT_CAST && att->type_enum != PT_TYPE_NULL
      && !PT_IS_BIT_STRING_TYPE (att->type_enum) && att->info.expr.arg1 != NULL
      && att->info.expr.arg1->type_enum == PT_TYPE_NULL)
    {
      att->flag.do_not_fold = 1;
    }
}

/*
 * pt_get_compatible_info () -
 *   return:  return a pointer of SEMAN_COMPATIBLE_INFO array or null on error
 *   parser(in): parser context
 *   node(in): values query node or union
 *   select_list1(in):
 *   select_list2(in):
 *   need_cast(in/out):
 *   current_row(in):  for value query error info
 *   note: the return pointer must be freed by free_and_init
 */
static SEMAN_COMPATIBLE_INFO *
pt_get_compatible_info (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * select_list1, PT_NODE * select_list2,
			bool * need_cast)
{
  PT_NODE *att1, *att2, *p, *q;
  PT_UNION_COMPATIBLE compatible;
  SEMAN_COMPATIBLE_INFO *cinfo = NULL, *result = NULL;
  bool is_object_type;
  int i, k;
  int cnt1, cnt2;
  bool need_cast_tmp = false;

  assert (parser != NULL && node != NULL && select_list1 != NULL && select_list2 != NULL && need_cast != NULL);

  *need_cast = false;

  p = select_list1;
  q = select_list2;

  if (p->node_type == PT_NODE_LIST)
    {
      assert (q->node_type == PT_NODE_LIST);

      select_list1 = p->info.node_list.list;
      select_list2 = q->info.node_list.list;
    }

  cnt1 = pt_length_of_select_list (select_list1, EXCLUDE_HIDDEN_COLUMNS);
  cnt2 = pt_length_of_select_list (select_list2, EXCLUDE_HIDDEN_COLUMNS);

  if (cnt1 != cnt2)
    {
      if (select_list1->node_type == PT_NODE_LIST)
	{
	  PT_ERRORmf4 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ARITY_OF_VALUES_CLAUSE_MISMATCH, cnt1,
		       pt_short_print (parser, p), cnt2, pt_short_print (parser, q));
	}
      else
	{
	  PT_ERRORmf2 (parser, select_list1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ARITY_MISMATCH, cnt1, cnt2);
	}
      goto end;
    }

  /* compare the columns */
  for (i = 0, att1 = select_list1, att2 = select_list2; i < cnt1; ++i, att1 = att1->next, att2 = att2->next)
    {
      pt_keep_typed_null_column (att1);
      pt_keep_typed_null_column (att2);

      if (node->node_type != PT_CTE)
	{
	  /* a recursive CTE's recursive part was typed with its non-recursive part's binds untyped */
	  pt_type_union_bind (parser, att1, att2);
	  pt_type_union_bind (parser, att2, att1);
	}
      compatible = pt_union_compatible (parser, att1, att2, false, &is_object_type);
      if (compatible == PT_UNION_INCOMP)
	{
	  /* alloc compatible info array */
	  if (cinfo == NULL)
	    {
	      cinfo = (SEMAN_COMPATIBLE_INFO *) malloc (cnt1 * sizeof (SEMAN_COMPATIBLE_INFO));
	      if (cinfo == NULL)
		{
		  goto out_of_mem;
		}

	      for (k = 0; k < cnt1; ++k)
		{
		  cinfo[k].idx = -1;
		  cinfo[k].type_enum = PT_TYPE_NONE;
		  cinfo[k].prec = DB_DEFAULT_PRECISION;
		  cinfo[k].scale = DB_DEFAULT_SCALE;
		  cinfo[k].force_cast = false;
		  cinfo[k].coll_infer.coll_id = LANG_SYS_COLLATION;
		  cinfo[k].coll_infer.codeset = LANG_SYS_CODESET;
		  cinfo[k].coll_infer.coerc_level = PT_COLLATION_NOT_COERC;
		  cinfo[k].coll_infer.can_force_cs = false;
		  cinfo[k].ref_att = NULL;
		}
	    }

	  if (pt_get_common_type_for_union (parser, att1, att2, &cinfo[i], i, &need_cast_tmp) == NULL)
	    {
	      goto end;
	    }
	  *need_cast |= need_cast_tmp;
	}
      else if (compatible == PT_UNION_INCOMP_CANNOT_FIX || compatible == PT_UNION_ERROR)
	{
	  if (!is_object_type)
	    {
	      PT_ERRORmf2 (parser, att1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNION_INCOMPATIBLE,
			   pt_short_print (parser, att1), pt_short_print (parser, att2));
	      goto end;
	    }
	}
    }

  result = cinfo;

end:
  if (result != cinfo && cinfo != NULL)
    {
      free_and_init (cinfo);
    }
  return result;

out_of_mem:
  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
  return NULL;
}

/*
 * pt_make_cast_with_compatible_info () -
 *   return:  return a pointer to PT_EXPR node (cast)
 *   parser(in): parser context
 *   att(in): current attribute
 *   next_att(in): next attribute
 *   cinfo(in): compatible info
 *   new_cast_added(out): true if a new PT_EXPR node for cast if allocated, else false
 */
static PT_NODE *
pt_make_cast_with_compatible_info (PARSER_CONTEXT * parser, PT_NODE * att, PT_NODE * next_att,
				   SEMAN_COMPATIBLE_INFO * cinfo, bool * new_cast_added)
{
  PT_EXPR_INFO *temp_expr;
  PT_DATA_TYPE_INFO *temp_data_type;
  PT_NODE *new_att = NULL, *new_dt = NULL;

  assert (parser != NULL && att != NULL && cinfo != NULL && new_cast_added != NULL);

  *new_cast_added = false;
  if (att->node_type == PT_EXPR && att->info.expr.op == PT_CAST && att->etc != NULL)
    {
      /* system added cast operator */
      temp_expr = &att->info.expr;
      temp_expr->cast_type->type_enum = cinfo->type_enum;

      temp_data_type = &temp_expr->cast_type->info.data_type;
      temp_data_type->precision = cinfo->prec;
      temp_data_type->dec_precision = cinfo->scale;
      if (PT_HAS_COLLATION (cinfo->type_enum))
	{
	  temp_data_type->collation_id = cinfo->coll_infer.coll_id;
	  temp_data_type->units = (int) cinfo->coll_infer.codeset;
	}

      att->type_enum = att->info.expr.cast_type->type_enum;
      att->data_type->type_enum = cinfo->type_enum;
      temp_data_type = &att->data_type->info.data_type;
      temp_data_type->precision = cinfo->prec;
      temp_data_type->dec_precision = cinfo->scale;
      if (PT_HAS_COLLATION (cinfo->type_enum))
	{
	  temp_data_type->collation_id = cinfo->coll_infer.coll_id;
	  temp_data_type->units = (int) cinfo->coll_infer.codeset;
	}

      new_att = att;
    }
  else
    {
      /* create new cast node */
      att->next = NULL;

      new_att = parser_new_node (parser, PT_EXPR);
      new_dt = parser_new_node (parser, PT_DATA_TYPE);
      if (new_att == NULL || new_dt == NULL)
	{
	  if (new_att)
	    {
	      parser_free_tree (parser, new_att);
	      new_att = NULL;
	    }
	  if (new_dt)
	    {
	      parser_free_tree (parser, new_dt);
	      new_dt = NULL;
	    }

	  goto out_of_mem;
	}

      /* move alias */
      new_att->line_number = att->line_number;
      new_att->column_number = att->column_number;
      if (att->alias_print == NULL && att->node_type == PT_NAME)
	{
	  new_att->alias_print = att->info.name.original;
	}
      else
	{
	  new_att->alias_print = att->alias_print;
	}
      att->alias_print = NULL;

      new_dt->type_enum = cinfo->type_enum;
      temp_data_type = &new_dt->info.data_type;
      temp_data_type->precision = cinfo->prec;
      temp_data_type->dec_precision = cinfo->scale;
      if (PT_HAS_COLLATION (cinfo->type_enum))
	{
	  temp_data_type->collation_id = cinfo->coll_infer.coll_id;
	  temp_data_type->units = (int) cinfo->coll_infer.codeset;
	}

      new_att->type_enum = new_dt->type_enum;
      temp_expr = &new_att->info.expr;
      temp_expr->op = PT_CAST;
      temp_expr->cast_type = new_dt;
      temp_expr->arg1 = att;
      new_att->next = next_att;
      new_att->etc = cinfo;	/* to make this as system added */
      new_att->flag.is_value_query = att->flag.is_value_query;

      new_att->data_type = parser_copy_tree_list (parser, new_dt);
      PT_EXPR_INFO_SET_FLAG (new_att, PT_EXPR_INFO_CAST_SHOULD_FOLD);

      *new_cast_added = true;
    }

  /* folding would turn the cast NULL back into an untyped NULL and drop the column type (bit strings are left out
   * as in pt_null_takes_info_of) */
  if (new_att->info.expr.arg1->type_enum == PT_TYPE_NULL && !PT_IS_BIT_STRING_TYPE (new_att->type_enum))
    {
      new_att->flag.do_not_fold = 1;
    }

  return new_att;

out_of_mem:
  /* the error msg will be set in the caller */
  return NULL;
}

/*
 * pt_get_values_query_compatible_info () -
 *   return:  return a pointer of SEMAN_COMPATIBLE_INFO array or null on error
 *   parser(in): parser context
 *   node(in): values query node
 *   need_cast(in/out):
 *
 *   note: the return pointer must be freed by free_and_init
 */
static SEMAN_COMPATIBLE_INFO *
pt_get_values_query_compatible_info (PARSER_CONTEXT * parser, PT_NODE * node, bool * need_cast)
{
  PT_NODE *attrs1, *attrs2, *att1, *att2, *node_list, *next_node_list;
  SEMAN_COMPATIBLE_INFO *cinfo = NULL, *cinfo_cur = NULL, *result = NULL;
  int i, count;
  bool is_compatible, need_cast_cond = false;

  assert (parser);

  *need_cast = false;

  if (node == NULL || node->node_type != PT_SELECT || !PT_IS_VALUE_QUERY (node))
    {
      return NULL;
    }

  node_list = node->info.query.q.select.list;
  if (node_list == NULL)
    {
      return NULL;
    }
  attrs1 = node_list->info.node_list.list;

  next_node_list = node_list->next;
  /* only one row */
  if (next_node_list == NULL)
    {
      return NULL;
    }
  attrs2 = next_node_list->info.node_list.list;

  count = pt_length_of_select_list (attrs1, EXCLUDE_HIDDEN_COLUMNS);

  /* get compatible_info for cast */
  while (next_node_list != NULL)
    {
      cinfo_cur = pt_get_compatible_info (parser, node, node_list, next_node_list, &need_cast_cond);
      if (cinfo_cur == NULL && need_cast_cond)
	{
	  goto end;
	}

      if (cinfo == NULL)
	{
	  cinfo = cinfo_cur;
	  *need_cast = need_cast_cond;
	  cinfo_cur = NULL;	/* do not free */
	}
      else
	{
	  /* compare cinfo[i].type_enum and cinfo_cur[i].type_enum and save the compatible type_enum in cinfo[i] */
	  if (need_cast_cond)
	    {
	      is_compatible = true;
	      for (i = 0, att1 = attrs1, att2 = attrs2; i < count; ++i, att1 = att1->next, att2 = att2->next)
		{
		  if (cinfo_cur[i].idx == -1)
		    {
		      continue;
		    }

		  if (cinfo[i].idx == -1)
		    {
		      cinfo[i] = cinfo_cur[i];
		      *need_cast = true;
		      continue;
		    }

		  /* if equal, skip the following steps */
		  if (cinfo[i].type_enum == cinfo_cur[i].type_enum && cinfo[i].prec == cinfo_cur[i].prec
		      && cinfo[i].scale == cinfo_cur[i].scale
		      && cinfo[i].coll_infer.coll_id == cinfo_cur[i].coll_infer.coll_id)
		    {
		      assert (cinfo[i].idx == cinfo_cur[i].idx);
		      continue;
		    }

		  /* combine the two cinfos */
		  is_compatible = pt_combine_compatible_info (parser, cinfo + i, cinfo_cur + i, att1, att2, i);
		  if (!is_compatible)
		    {
		      break;
		    }

		  *need_cast = true;
		}

	      if (!is_compatible)
		{
		  PT_ERRORmf2 (parser, att1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNION_INCOMPATIBLE,
			       pt_short_print (parser, att1), pt_short_print (parser, att2));
		  goto end;
		}
	    }
	}

      attrs1 = attrs2;
      node_list = next_node_list;
      next_node_list = next_node_list->next;
      if (next_node_list != NULL)
	{
	  attrs2 = next_node_list->info.node_list.list;
	}

      /* free cinfo_cur */
      free_and_init (cinfo_cur);
    }

  /* assign cinfo to return value */
  result = cinfo;

end:
  if (cinfo_cur != NULL)
    {
      free_and_init (cinfo_cur);
    }
  if (result != cinfo && cinfo != NULL)
    {
      free_and_init (cinfo);
    }
  return result;
}

/*
 * pt_check_compatible_node_for min(), max()
 */
bool
pt_check_compatible_node_for_min_max_optimize (PARSER_CONTEXT * parser, PT_NODE * order, PT_NODE * column)
{
  PT_NODE *arg1;
  PT_TYPE_ENUM type1;

  /* only min(), max() is allowed */
  if (order == NULL || column == NULL || order->node_type != PT_FUNCTION)
    {
      return false;
    }

  if (order->info.function.function_type != PT_MIN && order->info.function.function_type != PT_MAX)
    {
      return false;
    }

  arg1 = order->info.function.arg_list;
  if (arg1->node_type != column->node_type || arg1->node_type != PT_NAME)
    {
      return false;
    }

  if (pt_check_path_eq (parser, arg1, column) != 0)
    {
      return false;
    }

  /* only numeric, string, date-time type is allowed
   * Only string type : Do not consider 'CAST (enum_col as VARCHAR)' equal to 'enum_col' */
  type1 = arg1->type_enum;

  if (PT_IS_NUMERIC_TYPE (type1) || PT_IS_STRING_TYPE (type1) || PT_IS_DATE_TIME_TYPE (type1))
    {
      return true;
    }

  return false;
}

/*
 * pt_check_compatible_node_for_orderby ()
 */
bool
pt_check_compatible_node_for_orderby (PARSER_CONTEXT * parser, PT_NODE * order, PT_NODE * column)
{
  PT_NODE *arg1, *cast_type;
  PT_TYPE_ENUM type1, type2;

  if (order == NULL || column == NULL || order->node_type != PT_EXPR || order->info.expr.op != PT_CAST)
    {
      return false;
    }

  arg1 = order->info.expr.arg1;
  if (arg1->node_type != column->node_type)
    {
      return false;
    }

  if (arg1->node_type != PT_NAME && arg1->node_type != PT_DOT_)
    {
      return false;
    }

  if (pt_check_path_eq (parser, arg1, column) != 0)
    {
      return false;
    }

  cast_type = order->info.expr.cast_type;
  assert (cast_type != NULL);

  type1 = arg1->type_enum;
  type2 = cast_type->type_enum;

  if (PT_IS_NUMERIC_TYPE (type1) && PT_IS_NUMERIC_TYPE (type2))
    {
      return true;
    }

  /* Only string type : Do not consider 'CAST (enum_col as VARCHAR)' equal to 'enum_col' */
  if (PT_IS_STRING_TYPE (type1) && PT_IS_STRING_TYPE (type2))
    {
      int c1, c2;

      c1 = arg1->data_type->info.data_type.collation_id;
      c2 = cast_type->info.data_type.collation_id;
      return c1 == c2;
    }

  if (PT_IS_DATE_TIME_TYPE (type1) && PT_IS_DATE_TIME_TYPE (type2))
    {
      if ((type1 == PT_TYPE_TIME && type2 != PT_TYPE_TIME) || (type1 != PT_TYPE_TIME && type2 == PT_TYPE_TIME))
	{
	  return false;
	}
      return true;
    }

  return false;
}

/*
 * pt_check_cast_op () - Checks to see if the cast operator is well-formed
 *   return: none
 *   parser(in):
 *   node(in): the node to check
 */
bool
pt_check_cast_op (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *arg1;
  PT_TYPE_ENUM cast_type = PT_TYPE_NONE, arg_type;
  PT_CAST_VAL cast_is_valid = PT_CAST_VALID;

  if (node == NULL || node->node_type != PT_EXPR || node->info.expr.op != PT_CAST)
    {
      /* this should not happen, but don't crash and burn if it does */
      assert (false);
      return false;
    }

  /* check special CAST : COLLATE modifier */
  if (PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_CAST_COLL_MODIFIER))
    {
      LANG_COLLATION *lc;
      PT_NODE *arg_dt = NULL;

      if (node->info.expr.arg1 != NULL && node->info.expr.arg1->type_enum != PT_TYPE_NONE
	  && !PT_HAS_COLLATION (node->info.expr.arg1->type_enum))
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_COLLATE_NOT_ALLOWED);
	  return false;
	}
      /* arg1 may have been set NULL due to previous semantic errors */
      arg_dt = (node->info.expr.arg1 != NULL) ? node->info.expr.arg1->data_type : NULL;

      lc = lang_get_collation (PT_GET_COLLATION_MODIFIER (node));
      if (arg_dt != NULL && lc->codeset != arg_dt->info.data_type.units)
	{
	  /* cannot change codeset with COLLATE */
	  PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CS_MATCH_COLLATE,
		       lang_get_codeset_name (arg_dt->info.data_type.units), lang_get_codeset_name (lc->codeset));
	  return false;
	}
    }

  /* get cast type */
  if (node->info.expr.cast_type != NULL)
    {
      cast_type = node->info.expr.cast_type->type_enum;
    }
  else
    {
      if (!pt_has_error (parser) && !PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_CAST_COLL_MODIFIER))
	{
	  PT_INTERNAL_ERROR (parser, "null cast type");
	}
      return false;
    }

  /* get argument */
  arg1 = node->info.expr.arg1;
  if (arg1 == NULL)
    {
      /* a parse error might have occurred lower in the parse tree of arg1; don't register another error unless no
       * error has been set */

      if (!pt_has_error (parser))
	{
	  PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO, "(null)",
		       pt_show_type_enum (cast_type));
	}
      return false;
    }

  /* CAST (arg_type AS cast_type) */
  if (arg1->node_type == PT_EXPR && arg1->info.expr.op == PT_CAST)
    {
      /* arg1 is a cast, so arg1.type_enum is not yet set; pull type from expression's cast type */
      if (arg1->info.expr.cast_type == NULL)
	{
	  /* arg1 is a COLLATE modifier whose type could not be resolved (e.g. COLLATE on a non-string value).
	   * Type checking does not stop at that error inside a collection constructor or an IN list, so the outer
	   * CAST still comes here; the error is already set. */
	  if (!pt_has_error (parser))
	    {
	      PT_INTERNAL_ERROR (parser, "null cast type");
	    }
	  return false;
	}
      arg_type = arg1->info.expr.cast_type->type_enum;
    }
  else
    {
      /* arg1 is not a cast */
      arg_type = arg1->type_enum;
    }

  cast_is_valid = pt_get_cast_validity (arg_type, cast_type);
  if (arg_type == PT_TYPE_OBJECT && PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_CAST_SHOULD_FOLD))
    {
      /* some functions like DECODE, CASE perform wrap with CAST, allow it */
      cast_is_valid = PT_CAST_VALID;
    }

  switch (cast_is_valid)
    {
    case PT_CAST_VALID:
      break;
    case PT_CAST_INVALID:
      PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
		   pt_short_print (parser, node->info.expr.arg1), pt_show_type_enum (cast_type));
      break;
    case PT_CAST_UNSUPPORTED:
      PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_COERCE_UNSUPPORTED,
		   pt_short_print (parser, node->info.expr.arg1), pt_show_type_enum (cast_type));
      break;
    }

  return (cast_is_valid == PT_CAST_VALID) ? true : false;
}

/*
 * pt_get_cast_validity () - the verdict of CAST (arg_type AS cast_type) from the two types alone
 *   return: PT_CAST_VALID, PT_CAST_INVALID or PT_CAST_UNSUPPORTED
 *   arg_type(in): type of the value being cast
 *   cast_type(in): type it is cast to
 */
static PT_CAST_VAL
pt_get_cast_validity (PT_TYPE_ENUM arg_type, PT_TYPE_ENUM cast_type)
{
  PT_CAST_VAL cast_is_valid = PT_CAST_VALID;

  switch (arg_type)
    {
    case PT_TYPE_INTEGER:
    case PT_TYPE_BIGINT:
    case PT_TYPE_FLOAT:
    case PT_TYPE_DOUBLE:
    case PT_TYPE_SMALLINT:
    case PT_TYPE_MONETARY:
    case PT_TYPE_NUMERIC:
      switch (cast_type)
	{
	case PT_TYPE_BIT:
	case PT_TYPE_VARBIT:
	case PT_TYPE_BLOB:
	case PT_TYPE_CLOB:
	case PT_TYPE_DATE:
	  /* allow numeric to TIME and TIMESTAMP conversions */
	case PT_TYPE_DATETIME:
	case PT_TYPE_DATETIMETZ:
	case PT_TYPE_DATETIMELTZ:
	case PT_TYPE_SET:
	case PT_TYPE_MULTISET:
	case PT_TYPE_SEQUENCE:
	case PT_TYPE_BFILE:
	case PT_TYPE_CFILE:
	case PT_TYPE_OBJECT:
	  cast_is_valid = PT_CAST_INVALID;
	  break;
	default:
	  break;
	}
      break;
    case PT_TYPE_DATE:
      switch (cast_type)
	{
	case PT_TYPE_INTEGER:
	case PT_TYPE_BIGINT:
	case PT_TYPE_FLOAT:
	case PT_TYPE_DOUBLE:
	case PT_TYPE_SMALLINT:
	case PT_TYPE_MONETARY:
	case PT_TYPE_NUMERIC:
	case PT_TYPE_BIT:
	case PT_TYPE_VARBIT:
	case PT_TYPE_BLOB:
	case PT_TYPE_CLOB:
	case PT_TYPE_TIME:
	case PT_TYPE_SET:
	case PT_TYPE_MULTISET:
	case PT_TYPE_SEQUENCE:
	case PT_TYPE_BFILE:
	case PT_TYPE_CFILE:
	case PT_TYPE_OBJECT:
	  cast_is_valid = PT_CAST_INVALID;
	  break;
	default:
	  break;
	}
      break;
    case PT_TYPE_TIME:
      switch (cast_type)
	{
	case PT_TYPE_INTEGER:
	case PT_TYPE_BIGINT:
	case PT_TYPE_FLOAT:
	case PT_TYPE_DOUBLE:
	case PT_TYPE_SMALLINT:
	case PT_TYPE_MONETARY:
	case PT_TYPE_NUMERIC:
	case PT_TYPE_BIT:
	case PT_TYPE_VARBIT:
	case PT_TYPE_BLOB:
	case PT_TYPE_CLOB:
	case PT_TYPE_DATE:
	case PT_TYPE_SET:
	case PT_TYPE_MULTISET:
	case PT_TYPE_SEQUENCE:
	case PT_TYPE_BFILE:
	case PT_TYPE_CFILE:
	case PT_TYPE_OBJECT:
	  cast_is_valid = PT_CAST_INVALID;
	  break;
	case PT_TYPE_TIMESTAMP:
	case PT_TYPE_TIMESTAMPLTZ:
	case PT_TYPE_TIMESTAMPTZ:
	case PT_TYPE_DATETIME:
	case PT_TYPE_DATETIMELTZ:
	case PT_TYPE_DATETIMETZ:
	  cast_is_valid = PT_CAST_UNSUPPORTED;
	  break;
	default:
	  break;
	}
      break;
    case PT_TYPE_TIMESTAMP:
    case PT_TYPE_TIMESTAMPTZ:
    case PT_TYPE_TIMESTAMPLTZ:
      switch (cast_type)
	{
	case PT_TYPE_INTEGER:
	case PT_TYPE_BIGINT:
	case PT_TYPE_FLOAT:
	case PT_TYPE_DOUBLE:
	case PT_TYPE_SMALLINT:
	case PT_TYPE_MONETARY:
	case PT_TYPE_NUMERIC:
	case PT_TYPE_BIT:
	case PT_TYPE_VARBIT:
	case PT_TYPE_BLOB:
	case PT_TYPE_CLOB:
	case PT_TYPE_SET:
	case PT_TYPE_MULTISET:
	case PT_TYPE_SEQUENCE:
	case PT_TYPE_BFILE:
	case PT_TYPE_CFILE:
	case PT_TYPE_OBJECT:
	  cast_is_valid = PT_CAST_INVALID;
	  break;
	default:
	  break;
	}
      break;
    case PT_TYPE_DATETIME:
    case PT_TYPE_DATETIMETZ:
    case PT_TYPE_DATETIMELTZ:
      switch (cast_type)
	{
	case PT_TYPE_INTEGER:
	case PT_TYPE_FLOAT:
	case PT_TYPE_DOUBLE:
	case PT_TYPE_SMALLINT:
	case PT_TYPE_MONETARY:
	case PT_TYPE_NUMERIC:
	case PT_TYPE_BIT:
	case PT_TYPE_VARBIT:
	case PT_TYPE_BLOB:
	case PT_TYPE_CLOB:
	case PT_TYPE_SET:
	case PT_TYPE_MULTISET:
	case PT_TYPE_SEQUENCE:
	case PT_TYPE_BFILE:
	case PT_TYPE_CFILE:
	case PT_TYPE_OBJECT:
	  cast_is_valid = PT_CAST_INVALID;
	  break;
	default:
	  break;
	}
      break;
    case PT_TYPE_CHAR:
    case PT_TYPE_VARCHAR:
      switch (cast_type)
	{
	case PT_TYPE_SET:
	case PT_TYPE_MULTISET:
	case PT_TYPE_SEQUENCE:
	  cast_is_valid = PT_CAST_UNSUPPORTED;
	  break;
	case PT_TYPE_OBJECT:
	  cast_is_valid = PT_CAST_INVALID;
	  break;
	default:
	  break;
	}
      break;
    case PT_TYPE_BIT:
    case PT_TYPE_VARBIT:
      switch (cast_type)
	{
	case PT_TYPE_INTEGER:
	case PT_TYPE_BIGINT:
	case PT_TYPE_FLOAT:
	case PT_TYPE_DOUBLE:
	case PT_TYPE_SMALLINT:
	case PT_TYPE_MONETARY:
	case PT_TYPE_NUMERIC:
	case PT_TYPE_DATE:
	case PT_TYPE_TIME:
	case PT_TYPE_TIMESTAMP:
	case PT_TYPE_TIMESTAMPTZ:
	case PT_TYPE_TIMESTAMPLTZ:
	case PT_TYPE_DATETIME:
	case PT_TYPE_DATETIMELTZ:
	case PT_TYPE_DATETIMETZ:
	case PT_TYPE_SET:
	case PT_TYPE_MULTISET:
	case PT_TYPE_SEQUENCE:
	case PT_TYPE_OBJECT:
	  cast_is_valid = PT_CAST_INVALID;
	  break;
	case PT_TYPE_CLOB:
	case PT_TYPE_CFILE:
	  cast_is_valid = PT_CAST_UNSUPPORTED;
	  break;
	default:
	  break;
	}
      break;
    case PT_TYPE_BLOB:
      switch (cast_type)
	{
	case PT_TYPE_BIT:
	case PT_TYPE_VARBIT:
	case PT_TYPE_BLOB:
	case PT_TYPE_ENUMERATION:
	  break;
	case PT_TYPE_CLOB:
	case PT_TYPE_CFILE:
	  cast_is_valid = PT_CAST_UNSUPPORTED;
	  break;
	default:
	  cast_is_valid = PT_CAST_INVALID;
	  break;
	}
      break;
    case PT_TYPE_CLOB:
      switch (cast_type)
	{
	case PT_TYPE_CHAR:
	case PT_TYPE_VARCHAR:
	case PT_TYPE_CLOB:
	case PT_TYPE_ENUMERATION:
	  break;
	case PT_TYPE_BLOB:
	case PT_TYPE_BFILE:
	  cast_is_valid = PT_CAST_UNSUPPORTED;
	  break;
	default:
	  cast_is_valid = PT_CAST_INVALID;
	  break;
	}
      break;
    case PT_TYPE_OBJECT:
      cast_is_valid = PT_CAST_UNSUPPORTED;
      break;
    case PT_TYPE_SET:
    case PT_TYPE_MULTISET:
    case PT_TYPE_SEQUENCE:
      switch (cast_type)
	{
	case PT_TYPE_INTEGER:
	case PT_TYPE_BIGINT:
	case PT_TYPE_FLOAT:
	case PT_TYPE_DOUBLE:
	case PT_TYPE_SMALLINT:
	case PT_TYPE_MONETARY:
	case PT_TYPE_NUMERIC:
	case PT_TYPE_BIT:
	case PT_TYPE_VARBIT:
	case PT_TYPE_BLOB:
	case PT_TYPE_DATE:
	case PT_TYPE_TIME:
	case PT_TYPE_TIMESTAMP:
	case PT_TYPE_TIMESTAMPTZ:
	case PT_TYPE_TIMESTAMPLTZ:
	case PT_TYPE_DATETIME:
	case PT_TYPE_DATETIMETZ:
	case PT_TYPE_DATETIMELTZ:
	case PT_TYPE_BFILE:
	case PT_TYPE_CFILE:
	case PT_TYPE_OBJECT:
	  cast_is_valid = PT_CAST_INVALID;
	  break;
	case PT_TYPE_CLOB:
	case PT_TYPE_CHAR:
	case PT_TYPE_VARCHAR:
	  cast_is_valid = PT_CAST_UNSUPPORTED;
	  break;
	default:
	  break;
	}
      break;
    case PT_TYPE_BFILE:
      switch (cast_type)
	{
	case PT_TYPE_BIT:
	case PT_TYPE_VARBIT:
	case PT_TYPE_BFILE:
	case PT_TYPE_ENUMERATION:
	  break;
	case PT_TYPE_CFILE:
	  cast_is_valid = PT_CAST_UNSUPPORTED;
	  break;
	default:
	  cast_is_valid = PT_CAST_INVALID;
	  break;
	}
      break;
    case PT_TYPE_CFILE:
      switch (cast_type)
	{
	case PT_TYPE_CHAR:
	case PT_TYPE_VARCHAR:
	case PT_TYPE_CFILE:
	case PT_TYPE_ENUMERATION:
	  break;
	case PT_TYPE_BFILE:
	  cast_is_valid = PT_CAST_UNSUPPORTED;
	  break;
	default:
	  cast_is_valid = PT_CAST_INVALID;
	  break;
	}
      break;
    default:
      break;
    }

  return cast_is_valid;
}

/*
 * pt_is_cast_valid () - whether a value of arg_type can be cast to cast_type; the same table that
 *	validates a CAST operator
 *   return: true if the cast is valid
 *   arg_type(in):
 *   cast_type(in):
 */
bool
pt_is_cast_valid (PT_TYPE_ENUM arg_type, PT_TYPE_ENUM cast_type)
{
  return pt_get_cast_validity (arg_type, cast_type) == PT_CAST_VALID;
}

/*
 * pt_check_user_exists () -  given 'user.class', check that 'user' exists
 *   return:  _db_user instance if user exists, NULL otherwise.
 *   parser(in): the parser context used to derive cls_ref
 *   cls_ref(in): a PT_NAME node
 *
 * Note :
 *   this routine is needed only in the context of checking create stmts,
 *   ie, in checking 'create vclass usr.cls ...'.
 *   Otherwise, pt_check_user_owns_class should be used.
 */
static DB_OBJECT *
pt_check_user_exists (PARSER_CONTEXT * parser, PT_NODE * cls_ref)
{
  const char *user_name = NULL;
  DB_OBJECT *result;

  assert (parser != NULL);

  user_name = pt_get_qualifier_name (parser, cls_ref);
  if (user_name == NULL || user_name[0] == '\0')
    {
      return NULL;
    }

  result = db_find_user (user_name);
  if (!result)
    {
      PT_ERRORmf (parser, cls_ref, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, user_name);
    }

  return result;
}

/*
 * pt_check_user_owns_class () - given user.class, check that user owns class
 *   return:  _db_user instance if 'user' exists & owns 'class', NULL otherwise
 *   parser(in): the parser context used to derive cls_ref
 *   cls_ref(in): a PT_NAME node
 */
DB_OBJECT *
pt_check_user_owns_class (PARSER_CONTEXT * parser, PT_NODE * cls_ref)
{
  DB_OBJECT *result, *cls, *owner;

  if ((result = pt_check_user_exists (parser, cls_ref)) == NULL || (cls = cls_ref->info.name.db_object) == NULL)
    {
      return NULL;
    }

  /* This is the case when the loaddb utility is executed with the --no-user-specified-name option as the dba user. */
  if (db_get_client_type () == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2)
    {
      return result;
    }

  owner = db_get_owner (cls);
  result = (ws_is_same_object (owner, result) ? result : NULL);
  if (!result)
    {
      PT_ERRORmf2 (parser, cls_ref, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_DOESNT_OWN_CLS,
		   cls_ref->info.name.resolved, cls_ref->info.name.original);
    }

  return result;
}

/*
 * pt_derive_attribute () - derive a new ATTR_DEF node from a query_spec
 *                          column
 *   return:  a new ATTR_DEF node derived from c if all OK, NULL otherwise.
 *   parser(in): the parser context to use for creating the ATTR_DEF node
 *   c(in): a query_spec column
 */
static PT_NODE *
pt_derive_attribute (PARSER_CONTEXT * parser, PT_NODE * c)
{
  PT_NODE *attr = NULL;
  PT_NODE *cname = NULL;

  assert (parser != NULL);

  if (c == NULL)
    {
      return NULL;
    }

  if (c->alias_print != NULL)
    {
      cname = pt_name (parser, c->alias_print);
    }
  else if (c->node_type == PT_NAME)
    {
      if (c->type_enum == PT_TYPE_OBJECT && c->info.name.meta_class == PT_OID_ATTR
	  && (c->info.name.original == NULL || strlen (c->info.name.original) == 0))
	{
	  cname = pt_name (parser, c->info.name.resolved);
	}
      else
	{
	  cname = pt_name (parser, c->info.name.original);
	}
    }
  else
    {
      return NULL;
    }

  if (cname == NULL)
    {
      return NULL;
    }

  attr = parser_new_node (parser, PT_ATTR_DEF);
  if (attr == NULL)
    {
      return NULL;
    }

  attr->data_type = NULL;
  attr->info.attr_def.attr_name = cname;
  attr->info.attr_def.attr_type = PT_NORMAL;

  return attr;
}

/*
 * pt_get_attributes () - get & return the attribute list of
 *                        a {class|vclass|view}
 *   return:  c's attribute list if successful, NULL otherwise.
 *   parser(in): the parser context to use for creating the list
 *   c(in): a {class|vclass|view} object
 */
/* TODO modify the function so that we can distinguish between a class having
 *      no attributes and an execution error.
 */
static PT_NODE *
pt_get_attributes (PARSER_CONTEXT * parser, const DB_OBJECT * c)
{
  DB_ATTRIBUTE *attributes;
  const char *class_name;
  PT_NODE *i_attr, *name, *typ, *types, *list = NULL;
  DB_OBJECT *cls;
  DB_DOMAIN *dom;

  assert (parser != NULL);

  if (!c || !(class_name = db_get_class_name ((DB_OBJECT *) c)))
    {
      return list;
    }

  attributes = db_get_attributes ((DB_OBJECT *) c);
  while (attributes)
    {
      /* create a new attribute node */
      i_attr = parser_new_node (parser, PT_ATTR_DEF);
      if (i_attr == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  return NULL;
	}

      /* its name is class_name.attribute_name */
      i_attr->info.attr_def.attr_name = name = pt_name (parser, db_attribute_name (attributes));
      name->info.name.resolved = pt_append_string (parser, NULL, class_name);
      PT_NAME_INFO_SET_FLAG (name, PT_NAME_DEFAULTF_ACCEPTS);
      name->info.name.meta_class = (db_attribute_is_shared (attributes) ? PT_SHARED : PT_NORMAL);

      /* set its data type */
      i_attr->type_enum = pt_db_to_type_enum (db_attribute_type (attributes));
      switch (i_attr->type_enum)
	{
	case PT_TYPE_OBJECT:
	  cls = db_domain_class (db_attribute_domain (attributes));
	  if (cls)
	    {
	      name = pt_name (parser, db_get_class_name (cls));
	      name->info.name.meta_class = PT_CLASS;
	      name->info.name.db_object = cls;
	      name->info.name.spec_id = (UINTPTR) name;
	      i_attr->data_type = typ = parser_new_node (parser, PT_DATA_TYPE);
	      if (typ)
		{
		  typ->info.data_type.entity = name;
		}
	    }
	  break;

	case PT_TYPE_SET:
	case PT_TYPE_SEQUENCE:
	case PT_TYPE_MULTISET:
	  types = NULL;
	  dom = db_domain_set (db_attribute_domain (attributes));
	  while (dom)
	    {
	      typ = pt_domain_to_data_type (parser, dom);
	      if (typ)
		{
		  typ->next = types;
		}
	      types = typ;
	      dom = db_domain_next (dom);
	    }
	  i_attr->data_type = types;
	  break;

	default:
	  dom = attributes->domain;
	  typ = pt_domain_to_data_type (parser, dom);
	  i_attr->data_type = typ;
	  break;
	}

      list = parser_append_node (i_attr, list);

      /* advance to next attribute */
      attributes = db_attribute_next (attributes);
    }
  return list;
}

/*
 * pt_get_class_type () - return a class instance's type
 *   return:  PT_CLASS, PT_VCLASS, or PT_MISC_DUMMY
 *   cls(in): a class instance
 */
static PT_MISC_TYPE
pt_get_class_type (PARSER_CONTEXT * parser, const DB_OBJECT * cls)
{
  if (!cls)
    {
      return PT_MISC_DUMMY;
    }

  if (db_is_vclass ((DB_OBJECT *) cls) > 0)
    {
      return PT_VCLASS;
    }

  if (db_is_class ((DB_OBJECT *) cls) > 0)
    {
      return PT_CLASS;
    }

  return PT_MISC_DUMMY;
}

/*
 * pt_number_of_attributes () - determine the number of attributes
 *      of the new class to be created by a create_vclass statement,
 *	or the number of attributes of the new definition of a view
 *	in the case of "ALTER VIEW xxx AS SELECT ...".
 *   return:  number of attributes of the new class to be created by stmt
 *   parser(in): the parser context used to derive stmt
 *   stmt(in): a create_vclass statement
 *   attrs(out): the attributes of the new class to be created by stmt
 *
 * Note :
 * non-inherited class_attributes are excluded from the attribute count.
 */
static int
pt_number_of_attributes (PARSER_CONTEXT * parser, PT_NODE * stmt, PT_NODE ** attrs)
{
  int count = 0;
  PT_NODE *crt_attr = NULL;
  PT_NODE *crt_parent = NULL;
  PT_NODE *t_attr = NULL;
  PT_NODE *inherited_attrs = NULL;
  PT_NODE *r = NULL;
  PT_NODE *i_attr = NULL;
  PT_NODE *next_node = NULL;

  if (stmt == NULL || attrs == NULL)
    {
      return count;
    }

  if ((stmt->node_type == PT_ALTER) && (stmt->info.alter.code == PT_RESET_QUERY))
    {
      *attrs = stmt->info.alter.alter_clause.query.attr_def_list;
      count = pt_length_of_list (*attrs);
      return count;
    }

  assert (stmt->node_type == PT_CREATE_ENTITY);
  if (stmt->node_type != PT_CREATE_ENTITY)
    {
      return count;
    }

  *attrs = stmt->info.create_entity.attr_def_list;
  count = pt_length_of_list (*attrs);

  /* Exclude class_attributes from count but keep them in the attrs list. */
  for (crt_attr = *attrs; crt_attr != NULL; crt_attr = crt_attr->next)
    {
      if (crt_attr->info.attr_def.attr_type == PT_META_ATTR)
	{
	  count--;
	}
    }

  /* collect into one list all inherited attributes from all parents */
  inherited_attrs = NULL;
  for (crt_parent = stmt->info.create_entity.supclass_list; crt_parent != NULL; crt_parent = crt_parent->next)
    {
      /* get this parent's attributes & append them to the list */
      PT_NODE *const parent_attrs = pt_get_attributes (parser, crt_parent->info.name.db_object);

      inherited_attrs = parser_append_node (parent_attrs, inherited_attrs);
    }

  /* Rule 2: If two or more superclasses have attributes with the same name and domain but different origins, the class
   * may inherit one or more of the attributes, but the user needs to specify inheritance. Implementation: scan through
   * the inheritance list and do any attribute renaming specified by the user. */
  for (r = stmt->info.create_entity.resolution_list; r != NULL; r = r->next)
    {
      PT_NODE *const new_name = r->info.resolution.as_attr_mthd_name;
      PT_NODE *const resolv_class = r->info.resolution.of_sup_class_name;
      PT_NODE *const resolv_attr = r->info.resolution.attr_mthd_name;

      if (new_name == NULL)
	{
	  continue;
	}

      for (i_attr = inherited_attrs; i_attr != NULL; t_attr = i_attr, i_attr = i_attr->next)
	{
	  PT_NODE *const name = i_attr->info.attr_def.attr_name;

	  if (pt_str_compare (resolv_attr->info.name.original, name->info.name.original, CASE_INSENSITIVE) == 0
	      && pt_user_specified_name_compare (resolv_class->info.name.original, name->info.name.resolved) == 0)
	    {
	      name->info.name.original = new_name->info.name.original;
	    }
	}
    }

  /* Rule 2 implementation continued: remove from inherited_attrs all inherited attributes that conflict with any
   * user-specified inheritance. */
  for (r = stmt->info.create_entity.resolution_list; r != NULL; r = r->next)
    {
      PT_NODE *const resolv_class = r->info.resolution.of_sup_class_name;
      PT_NODE *const resolv_attr = r->info.resolution.attr_mthd_name;

      if (r->info.resolution.as_attr_mthd_name != NULL)
	{
	  continue;
	}

      /* user wants class to inherit this attribute without renaming */
      for (i_attr = inherited_attrs; i_attr != NULL; i_attr = i_attr->next)
	{
	  PT_NODE *const name = i_attr->info.attr_def.attr_name;

	  if (pt_str_compare (resolv_attr->info.name.original, name->info.name.original, CASE_INSENSITIVE) != 0)
	    {
	      /* i_attr is a keeper so advance t_attr. */
	      t_attr = i_attr;
	    }
	  else
	    {
	      if (pt_user_specified_name_compare (resolv_class->info.name.original, name->info.name.resolved) == 0)
		{
		  /* i_attr is a keeper. keep the user-specified inherited attribute */
		  t_attr = i_attr;
		  continue;
		}
	      /* delete inherited attribute that conflicts with resolv_attr */
	      if (i_attr == inherited_attrs)
		{
		  inherited_attrs = i_attr->next;
		}
	      else
		{
		  t_attr->next = i_attr->next;
		}
	      /* i_attr is a goner. do NOT advance t_attr! */
	    }
	}
    }

  /*
   * At this point, the conflicting attributes that the user wants us to keep have been safely preserved and renamed in
   * inherited_attrs. It is now safe to start weeding out remaining attribute conflicts. */

  /*
   * Rule 1: If the name of an attribute in a class C conflicts (i.e., is the same as) with that of an attribute in a
   * superclass S, the name in class C is used; that is, the attribute is not inherited. Implementation: remove from
   * inherited_attrs each attribute whose name matches some non-inherited attribute name. */
  for (crt_attr = stmt->info.create_entity.attr_def_list; crt_attr != NULL; crt_attr = crt_attr->next)
    {
      for (i_attr = inherited_attrs; i_attr; i_attr = i_attr->next)
	{
	  if (pt_str_compare (crt_attr->info.attr_def.attr_name->info.name.original,
			      i_attr->info.attr_def.attr_name->info.name.original, CASE_INSENSITIVE) != 0)
	    {
	      /* i_attr is a keeper. */
	      t_attr = i_attr;
	    }
	  else
	    {
	      /* delete it from inherited_attrs */
	      if (i_attr == inherited_attrs)
		{
		  inherited_attrs = i_attr->next;
		}
	      else
		{
		  t_attr->next = i_attr->next;
		}
	      /* i_attr is a goner. do NOT advance t_attr! */
	    }
	}
    }

  /*
   * Rule 2 continued: If the user does not specify the attributes (to be inherited), the system will pick one
   * arbitrarily, and notify the user. Jeff probably knows how to 'pick one arbitrarily', but until we learn how, the
   * following will do for TPR.  We lump together Rules 2 & 3 and implement them as: given a group of attributes with
   * the same name, keep the first and toss the rest. */
  for (i_attr = inherited_attrs, next_node = i_attr ? i_attr->next : NULL; i_attr != NULL;
       i_attr = next_node, next_node = i_attr ? i_attr->next : NULL)
    {
      for (r = i_attr->next; r != NULL; r = r->next)
	{
	  if (pt_str_compare (i_attr->info.attr_def.attr_name->info.name.original,
			      r->info.attr_def.attr_name->info.name.original, CASE_INSENSITIVE) != 0)
	    {
	      /* r is a keeper so advance t_attr. */
	      t_attr = r;
	    }
	  else
	    {
	      if (r == i_attr->next)
		{
		  i_attr->next = r->next;
		}
	      else
		{
		  t_attr->next = r->next;
		}
	      /* r is a goner. do NOT advance t_attr! */
	    }
	}
    }

  /* Append the non-inherited attributes to the inherited attributes. */
  if (inherited_attrs != NULL)
    {
      count += pt_length_of_list (inherited_attrs);
      *attrs = parser_append_node (*attrs, inherited_attrs);
    }

  return count;
}

/*
 * pt_is_real_class_of_vclass () - determine if s_class is a
 *                                 real class of d_class
 *   return:  1 if s_class is a real class of the view d_class
 *   parser(in): the parser context
 *   s_class(in): a PT_DATA_TYPE node whose type_enum is PT_TYPE_OBJECT
 *   d_class(in): a PT_DATA_TYPE node whose type_enum is PT_TYPE_OBJECT
 */
static int
pt_is_real_class_of_vclass (PARSER_CONTEXT * parser, const PT_NODE * s_class, const PT_NODE * d_class)
{
  if (!d_class || d_class->node_type != PT_DATA_TYPE || !s_class || s_class->node_type != PT_DATA_TYPE)
    {
      return 0;
    }

  return mq_is_real_class_of_vclass (parser, s_class->info.data_type.entity, d_class->info.data_type.entity);
}

/*
 * pt_objects_assignable () - determine if src is assignable to data_type dest
 *   return:  1 iff src is assignable to dest, 0 otherwise
 *   parser(in): the parser context
 *   d_class_dt(in): data_type of target attribute
 *   s_class(in): source PT_NODE
 */
static int
pt_objects_assignable (PARSER_CONTEXT * parser, const PT_NODE * d_class_dt, const PT_NODE * s_class)
{
  PT_NODE *s_class_type, *d_class_dt_type = NULL;

  if (!s_class || s_class->type_enum != PT_TYPE_OBJECT)
    {
      return 0;
    }

  if (!d_class_dt || (d_class_dt->node_type == PT_DATA_TYPE && !(d_class_dt_type = d_class_dt->info.data_type.entity)))
    {
      /* a wildcard destination object matches any other object type */
      return 1;
    }

  else if ((d_class_dt && d_class_dt->node_type != PT_DATA_TYPE) || !s_class->data_type
	   || s_class->data_type->node_type != PT_DATA_TYPE)
    {
      /* weed out structural errors as failures */
      return 0;
    }
  else
    {
      /* s_class is assignable to d_class_dt if s_class is a subclass of d_class_dt this is what it should be: return
       * pt_is_subset_of(parser, s_class_type, d_class_dt_type); but d_class_dt->info.data_type.entity does not have
       * ALL the subclasses of the type, ie, if d_class_dt's type is "glo", it shows only "glo" instead of: "glo,
       * audio, etc." so we do this instead: */
      if (!(s_class_type = s_class->data_type->info.data_type.entity))
	{
	  return 1;		/* general object type */
	}
      else
	{
	  return ((s_class_type->info.name.db_object == d_class_dt_type->info.name.db_object)
		  || (db_is_subclass (s_class_type->info.name.db_object, d_class_dt_type->info.name.db_object) > 0));
	}
    }
}

/*
 * pt_class_assignable () - determine if s_class is assignable to d_class_dt
 *   return:  1 if s_class is assignable to d_class
 *   parser(in): the parser context
 *   d_class_dt(in): a PT_DATA_TYPE node whose type_enum is PT_TYPE_OBJECT
 *   s_class(in): a PT_NODE whose type_enum is PT_TYPE_OBJECT
 */
int
pt_class_assignable (PARSER_CONTEXT * parser, const PT_NODE * d_class_dt, const PT_NODE * s_class)
{

  /* a wildcard destination object accepts any other object type */
  if (!d_class_dt || (d_class_dt->node_type == PT_DATA_TYPE && !d_class_dt->info.data_type.entity))
    {
      return 1;
    }

  /* weed out structural errors as failures */
  if (!s_class || (d_class_dt && d_class_dt->node_type != PT_DATA_TYPE))
    {
      return 0;
    }

  /* NULL is assignable to any class type */
  if (s_class->type_enum == PT_TYPE_NA || s_class->type_enum == PT_TYPE_NULL)
    {
      return 1;
    }

  /* make sure we are dealing only with object types */
  if (s_class->type_enum != PT_TYPE_OBJECT)
    {
      return 0;
    }

  return (pt_objects_assignable (parser, d_class_dt, s_class)
	  || pt_is_real_class_of_vclass (parser, s_class->data_type, d_class_dt)
	  || pt_is_real_class_of_vclass (parser, d_class_dt, s_class->data_type));
}

/*
 * pt_class_compatible () - determine if two classes have compatible domains
 *   return:  1 if class1 and class2 have compatible domains
 *   parser(in): the parser context
 *   class1(in): a PT_NODE whose type_enum is PT_TYPE_OBJECT
 *   class2(in): a PT_NODE whose type_enum is PT_TYPE_OBJECT
 *   view_definition_context(in):
 */
static int
pt_class_compatible (PARSER_CONTEXT * parser, const PT_NODE * class1, const PT_NODE * class2,
		     bool view_definition_context)
{
  if (!class1 || class1->type_enum != PT_TYPE_OBJECT || !class2 || class2->type_enum != PT_TYPE_OBJECT)
    {
      return 0;
    }

  if (view_definition_context)
    {
      return pt_class_assignable (parser, class1->data_type, class2);
    }
  else
    {
      return (pt_class_assignable (parser, class1->data_type, class2)
	      || pt_class_assignable (parser, class2->data_type, class1));
    }
}

/*
 * pt_vclass_compatible () - determine if att is vclass compatible with qcol
 *   return:  true if att is vclass compatible with qcol
 *   parser(in): the parser context
 *   att(in): PT_DATA_TYPE node of a vclass attribute def
 *   qcol(in): a query spec column
 */
static bool
pt_vclass_compatible (PARSER_CONTEXT * parser, const PT_NODE * att, const PT_NODE * qcol)
{
  PT_NODE *entity, *qcol_entity, *qcol_typ;
  DB_OBJECT *vcls = NULL;
  const char *clsnam = NULL, *qcol_typnam = NULL, *spec, *qs_clsnam;
  DB_QUERY_SPEC *specs;

  /* a wildcard object accepts any other object type but is not vclass_compatible with any other object */
  if (!att || (att->node_type == PT_DATA_TYPE && !att->info.data_type.entity))
    {
      return false;
    }

  /* weed out structural errors as failures */
  if (!qcol || (att && att->node_type != PT_DATA_TYPE) || (entity = att->info.data_type.entity) == NULL
      || entity->node_type != PT_NAME || ((vcls = entity->info.name.db_object) == NULL
					  && (clsnam = entity->info.name.original) == NULL))
    {
      return false;
    }

  /* make sure we are dealing only with object types that can be union vclass_compatible with vcls. */
  if (qcol->type_enum != PT_TYPE_OBJECT || (qcol_typ = qcol->data_type) == NULL || qcol_typ->node_type != PT_DATA_TYPE
      || (qcol_entity = qcol_typ->info.data_type.entity) == NULL || qcol_entity->node_type != PT_NAME
      || (qcol_typnam = qcol_entity->info.name.original) == NULL)
    {
      return false;
    }

  /* make sure we have the vclass */
  if (!vcls)
    {
      vcls = db_find_class (clsnam);
    }
  if (!vcls)
    {
      return false;
    }

  /* return true iff att is a vclass & qcol is in att's query_spec list */
  bool bret = false;
  PARSER_CONTEXT *tmp_parser = parser_create_parser ();
  if (tmp_parser == NULL)
    {
      return false;
    }

  for (specs = db_get_query_specs (vcls); specs && (spec = db_query_spec_string (specs));
       specs = db_query_spec_next (specs))
    {
      qs_clsnam = pt_get_proxy_spec_name (tmp_parser, spec);
      if (qs_clsnam && intl_identifier_casecmp (qs_clsnam, qcol_typnam) == 0)
	{
	  bret = true;		/* att is vclass_compatible with qcol */
	  break;
	}
    }

  parser_free_parser (tmp_parser);
  return bret;			/* att is not vclass_compatible with qcol */
}

/*
 * pt_type_assignable () - determine if s_type is assignable to d_type
 *   return:  1 if s_type is assignable to d_type
 *   parser(in): the parser context
 *   d_type(in): a PT_DATA_TYPE node whose type_enum is PT_TYPE_OBJECT
 *   s_type(in): a PT_DATA_TYPE node whose type_enum is PT_TYPE_OBJECT
 */
static int
pt_type_assignable (PARSER_CONTEXT * parser, const PT_NODE * d_type, const PT_NODE * s_type)
{
  PT_NODE *src_type, *dest_type = NULL;

  /* a wildcard destination object accepts any other object type */
  if (!d_type || (d_type->node_type == PT_DATA_TYPE && !d_type->info.data_type.entity))
    {
      return 1;
    }

  /* weed out structural errors as failures */
  if (!s_type || (d_type && d_type->node_type != PT_DATA_TYPE))
    {
      return 0;
    }

  /* make sure we are dealing only with object types */
  if (s_type->type_enum != PT_TYPE_OBJECT)
    {
      return 0;
    }

  dest_type = d_type->info.data_type.entity;
  src_type = s_type->info.data_type.entity;
  if (!dest_type || !src_type)
    {
      return 0;
    }

  /* If the destination isn't resolved, resolve it. */
  if (!dest_type->info.name.db_object)
    {
      dest_type->info.name.db_object = db_find_class (dest_type->info.name.original);
      dest_type->info.name.meta_class = PT_CLASS;
    }

  return (src_type->info.name.db_object == dest_type->info.name.db_object
	  || (db_is_subclass (src_type->info.name.db_object, dest_type->info.name.db_object) > 0)
	  || mq_is_real_class_of_vclass (parser, src_type, dest_type));
}

/*
 * pt_collection_assignable () - determine if s_col is assignable to d_col
 *   return:  1 if s_col is assignable to d_col
 *   parser(in): the parser context
 *   d_col(in): a PT_NODE whose type_enum is a PT_IS_COLLECTION_TYPE
 *   s_col(in): a PT_NODE whose type_enum is a PT_IS_COLLECTION_TYPE
 */
static int
pt_collection_assignable (PARSER_CONTEXT * parser, const PT_NODE * d_col, const PT_NODE * s_col)
{
  int assignable = 1;		/* innocent until proven guilty */

  if (!d_col || !s_col || !PT_IS_COLLECTION_TYPE (d_col->type_enum))
    {
      return 0;
    }

  /* NULL is assignable to any class type */
  if (s_col->type_enum == PT_TYPE_NA || s_col->type_enum == PT_TYPE_NULL)
    {
      return 1;
    }

  /* make sure we are dealing only with collection types */
  if (!PT_IS_COLLECTION_TYPE (s_col->type_enum))
    {
      return 0;
    }

  /* can't assign a multiset or a sequence to a set, or a multiset to a sequence */
  if (((d_col->type_enum == PT_TYPE_SET)
       && ((s_col->type_enum == PT_TYPE_MULTISET) || (s_col->type_enum == PT_TYPE_SEQUENCE)))
      || ((d_col->type_enum == PT_TYPE_SEQUENCE) && (s_col->type_enum == PT_TYPE_MULTISET)))
    {
      assignable = 0;
    }
  else if (!d_col->data_type)
    {
      /* the wildcard set (set of anything) can be assigned a set of any type. */
      assignable = 1;
    }
  else if (!s_col->data_type)
    {
      /* in this case, we have a wild card set being assigned to a non-wildcard set. */
      assignable = 0;
    }
  else
    {
      /* Check to see that every type in the source collection is in the destination collection.  That is, the source
       * types must be a subset of the destination types.  There is no coercion allowed. */
      PT_NODE *st, *dt;
      int found;

      for (st = s_col->data_type; st != NULL; st = st->next)
	{
	  found = 0;
	  for (dt = d_col->data_type; dt != NULL; dt = dt->next)
	    {
	      if (st->type_enum == dt->type_enum)
		{
		  if ((st->type_enum != PT_TYPE_OBJECT) || (pt_type_assignable (parser, dt, st)))
		    {
		      found = 1;
		      break;
		    }
		}
	    }

	  if (!found)
	    {
	      assignable = 0;
	      break;
	    }
	}
    }

  return assignable;
}				/* pt_collection_assignable */

/*
 * pt_collection_compatible () - determine if two collections
 *                               have compatible domains
 *   return:  1 if c1 and c2 have compatible domains
 *   parser(in): the parser context
 *   col1(in): a PT_NODE whose type_enum is PT_TYPE_OBJECT
 *   col2(in): a PT_NODE whose type_enum is PT_TYPE_OBJECT
 *   view_definition_context(in):
 */
static int
pt_collection_compatible (PARSER_CONTEXT * parser, const PT_NODE * col1, const PT_NODE * col2,
			  bool view_definition_context)
{
  if (!col1 || !PT_IS_COLLECTION_TYPE (col1->type_enum) || !col2 || !PT_IS_COLLECTION_TYPE (col2->type_enum))
    {
      return 0;
    }

  if (view_definition_context)
    {
      return pt_collection_assignable (parser, col1, col2);
    }
  else
    {
      return (col1->type_enum == col2->type_enum
	      && (pt_collection_assignable (parser, col1, col2) || pt_collection_assignable (parser, col2, col1)));
    }
}

/*
 * pt_union_compatible () - determine if two select_list items are
 *                          union compatible
 *   return:  1 if item1 and item2 are union compatible.
 *   parser(in): the parser context
 *   item1(in): an element of a select_list or attribute_list
 *   item2(in): an element of a select_list or attribute_list
 *   view_definition_context(in):
 *   is_object_type(in):
 *
 * Note :
 *   return 1 if:
 *   - item1 or  item2 is "NA", or
 *   - item1 and item2 have identical types, or
 *   - item1 is a literal that can be coerced to item2's type, or
 *   - item2 is a literal that can be coerced to item1's type.
 */

static PT_UNION_COMPATIBLE
pt_union_compatible (PARSER_CONTEXT * parser, PT_NODE * item1, PT_NODE * item2, bool view_definition_context,
		     bool * is_object_type)
{
  PT_TYPE_ENUM typ1, typ2, common_type;
  PT_NODE *dt1, *dt2, *data_type;
  int r;

  typ1 = item1->type_enum;
  typ2 = item2->type_enum;
  *is_object_type = false;

  if (typ1 == typ2 && typ1 != PT_TYPE_OBJECT && !PT_IS_COLLECTION_TYPE (typ1))
    {
      if (typ1 == PT_TYPE_NONE)	/* is not compatible with anything */
	{
	  return PT_UNION_INCOMP_CANNOT_FIX;
	}

      if (typ1 == PT_TYPE_MAYBE)
	{
	  /* assume hostvars are compatible */
	  return PT_UNION_COMP;
	}

      if (!view_definition_context)
	{
	  dt1 = item1->data_type;
	  dt2 = item2->data_type;
	  common_type = typ1;

	  if (dt1 && dt2)
	    {
	      /* numeric type, fixed size string type */
	      if (common_type == PT_TYPE_NUMERIC || PT_IS_STRING_TYPE (common_type))
		{
		  if ((dt1->info.data_type.precision != dt2->info.data_type.precision)
		      || (dt1->info.data_type.dec_precision != dt2->info.data_type.dec_precision)
		      || (dt1->info.data_type.units != dt2->info.data_type.units))
		    {
		      /* different numeric and fixed size string types are incompatible */
		      return PT_UNION_INCOMP;
		    }
		}
	    }
	  else
	    {
	      return PT_UNION_INCOMP;
	    }
	}
      return PT_UNION_COMP;
    }

  /* an untyped NULL does not type the column: cast it to the other side's domain */
  if (!view_definition_context && (typ1 == PT_TYPE_NULL || typ2 == PT_TYPE_NULL))
    {
      SEMAN_COMPATIBLE_INFO other_info;

      pt_get_compatible_info_from_node ((typ1 == PT_TYPE_NULL) ? item2 : item1, &other_info);
      if (pt_null_takes_info_of (&other_info))
	{
	  return PT_UNION_INCOMP;
	}
    }

  if (typ2 == PT_TYPE_NA || typ2 == PT_TYPE_NULL)
    {
      /* NA is compatible with any type except PT_TYPE_NONE */
      return ((typ1 != PT_TYPE_NONE) ? PT_UNION_COMP : PT_UNION_INCOMP_CANNOT_FIX);
    }

  if (typ1 == PT_TYPE_NA || typ1 == PT_TYPE_NULL)
    {
      /* NA is compatible with any type except PT_TYPE_NONE */
      return ((typ2 != PT_TYPE_NONE) ? PT_UNION_COMP : PT_UNION_INCOMP_CANNOT_FIX);
    }

  if (view_definition_context)
    {
      common_type = typ1;
    }
  else
    {
      common_type = pt_common_type (typ1, typ2);
    }

  if (common_type == PT_TYPE_NONE)	/* not union compatible */
    {
      return PT_UNION_INCOMP_CANNOT_FIX;
    }

  if (item1->node_type == PT_VALUE || item2->node_type == PT_VALUE)
    {
      data_type = NULL;
      if (common_type == PT_TYPE_NUMERIC)
	{
	  SEMAN_COMPATIBLE_INFO ci1, ci2;

	  pt_get_compatible_info_from_node (item1, &ci1);
	  pt_get_compatible_info_from_node (item2, &ci2);

	  data_type = parser_new_node (parser, PT_DATA_TYPE);
	  if (data_type == NULL)
	    {
	      return PT_UNION_ERROR;
	    }
	  data_type->info.data_type.precision = DB_DEFAULT_NUMERIC_PRECISION;
	  data_type->info.data_type.dec_precision = DB_DEFAULT_NUMERIC_SCALE;
	}

      if (item1->type_enum == common_type && item2->type_enum == common_type)
	{
	  return PT_UNION_COMP;
	}
      else
	{
	  return PT_UNION_INCOMP;
	}
    }
  else if (common_type == PT_TYPE_OBJECT)
    {
      *is_object_type = true;
      if ((item1->node_type == PT_NAME && item1->info.name.meta_class == PT_VID_ATTR)
	  || (item2->node_type == PT_NAME && item2->info.name.meta_class == PT_VID_ATTR))
	{
	  /* system-added OID */
	  return PT_UNION_COMP;
	}
      else
	{
	  r = pt_class_compatible (parser, item1, item2, view_definition_context);
	  return ((r == 1) ? PT_UNION_COMP : PT_UNION_INCOMP_CANNOT_FIX);
	}
    }
  else if (PT_IS_COLLECTION_TYPE (common_type))
    {
      r = pt_collection_compatible (parser, item1, item2, view_definition_context);
      return ((r == 1) ? PT_UNION_COMP : PT_UNION_INCOMP_CANNOT_FIX);
    }

  return PT_UNION_INCOMP;	/* not union compatible */
}

/*
 * pt_is_compatible_without_cast () -
 *   return: true/false
 *   parser(in):
 *   dest_type_enum(in):
 *   dest_prec(in):
 *   dest_scale(in):
 *   src(in):
 */
static bool
pt_is_compatible_without_cast (PARSER_CONTEXT * parser, SEMAN_COMPATIBLE_INFO * dest_sci, PT_NODE * src,
			       bool * is_cast_allowed)
{
  assert (dest_sci != NULL);
  assert (src != NULL);
  assert (is_cast_allowed != NULL);

  *is_cast_allowed = true;

  if (dest_sci->force_cast && dest_sci->type_enum == PT_TYPE_JSON)
    {
      return false;
    }

  if (dest_sci->type_enum != src->type_enum)
    {
      return false;
    }

  if (PT_HAS_COLLATION (src->type_enum))
    {
      if (src->data_type != NULL && src->data_type->info.data_type.collation_id != dest_sci->coll_infer.coll_id)
	{
	  INTL_CODESET att_cs;

	  att_cs = (INTL_CODESET) src->data_type->info.data_type.units;

	  if (!INTL_CAN_COERCE_CS (att_cs, dest_sci->coll_infer.codeset))
	    {
	      *is_cast_allowed = false;
	    }

	  return false;
	}
    }

  if (PT_IS_STRING_TYPE (dest_sci->type_enum))
    {
      assert_release (dest_sci->prec != 0);
      if (src->data_type && dest_sci->prec == src->data_type->info.data_type.precision)
	{
	  return true;
	}
      else
	{
	  return false;
	}
    }
  else if (dest_sci->type_enum == PT_TYPE_NUMERIC)
    {
      assert_release (dest_sci->prec != 0);
      if (src->data_type && dest_sci->prec == src->data_type->info.data_type.precision
	  && dest_sci->scale == src->data_type->info.data_type.dec_precision)
	{
	  return true;
	}
      else
	{
	  return false;
	}
    }
  else if (dest_sci->type_enum == PT_TYPE_ENUMERATION)
    {
      /* enumerations might not have the same domain */
      return false;
    }
  else if (PT_IS_COLLECTION_TYPE (dest_sci->type_enum))
    {
      /* collections might not have the same domain */
      return false;
    }

  return true;			/* is compatible, no need to cast */
}

/*
 * pt_to_compatible_cast () -
 *   return:
 *   parser(in):
 *   node(in):
 *   cinfo(in):
 */
static PT_NODE *
pt_to_compatible_cast (PARSER_CONTEXT * parser, PT_NODE * node, SEMAN_COMPATIBLE_INFO * cinfo, int num_cinfo)
{
  PT_NODE *attrs, *att;
  PT_NODE *prev_att, *next_att, *new_att = NULL, *new_dt = NULL;
  int i;
  bool new_cast_added;
  bool need_to_cast;

  assert (parser != NULL);

  if (!node || !pt_is_query (node))
    {
      return NULL;
    }

  if (pt_is_select (node))
    {
      if (PT_IS_VALUE_QUERY (node))
	{
	  node = pt_values_query_to_compatible_cast (parser, node, cinfo, num_cinfo);
	}
      else
	{
	  attrs = pt_get_select_list (parser, node);
	  if (attrs == NULL)
	    {
	      return NULL;
	    }

	  prev_att = NULL;
	  for (att = attrs, i = 0; i < num_cinfo && att; att = next_att, i++)
	    {
	      bool is_cast_allowed = true;

	      new_cast_added = false;

	      next_att = att->next;	/* save next link */

	      need_to_cast = false;
	      /* find incompatible attr */
	      if (cinfo[i].idx == i)
		{
		  if (!pt_is_compatible_without_cast (parser, &(cinfo[i]), att, &is_cast_allowed))
		    {
		      need_to_cast = true;

		      /* assertion check */
		      if (need_to_cast)
			{
			  if (PT_IS_STRING_TYPE (att->type_enum) || att->type_enum == PT_TYPE_NUMERIC)
			    {
			      if (att->data_type == NULL)
				{
				  assert_release (att->data_type != NULL);
				  return NULL;
				}
			    }
			}
		    }
		}

	      if (need_to_cast)
		{
		  SEMAN_COMPATIBLE_INFO att_cinfo;

		  if (!is_cast_allowed)
		    {
		      return NULL;
		    }

		  memcpy (&att_cinfo, &(cinfo[i]), sizeof (att_cinfo));

		  if (PT_HAS_COLLATION (att->type_enum) && att->data_type != NULL)
		    {
		      /* use collation and codeset of original attribute the values from cinfo are not usable */
		      att_cinfo.coll_infer.coll_id = att->data_type->info.data_type.collation_id;
		      att_cinfo.coll_infer.codeset = (INTL_CODESET) att->data_type->info.data_type.units;
		    }

		  new_att = pt_make_cast_with_compatible_info (parser, att, next_att, &att_cinfo, &new_cast_added);
		  if (new_att == NULL)
		    {
		      goto out_of_mem;
		    }

		  if (new_cast_added)
		    {
		      att = new_att;
		    }

		  if (prev_att == NULL)
		    {
		      node->info.query.q.select.list = att;
		      node->type_enum = att->type_enum;
		      if (node->data_type)
			{
			  parser_free_tree (parser, node->data_type);
			}
		      node->data_type = parser_copy_tree_list (parser, att->data_type);
		    }
		  else
		    {
		      prev_att->next = att;
		    }
		}

	      prev_att = att;
	    }
	}
    }
  else
    {				/* PT_UNION, PT_DIFFERENCE, PT_INTERSECTION */
      if (!pt_to_compatible_cast (parser, node->info.query.q.union_.arg1, cinfo, num_cinfo)
	  || !pt_to_compatible_cast (parser, node->info.query.q.union_.arg2, cinfo, num_cinfo))
	{
	  return NULL;
	}

      if (node->data_type)
	{
	  parser_free_tree (parser, node->data_type);
	}
      node->data_type = parser_copy_tree_list (parser, node->info.query.q.union_.arg1->data_type);
    }

  return node;

out_of_mem:
  if (new_att)
    {
      parser_free_tree (parser, new_att);
    }

  if (new_dt)
    {
      parser_free_tree (parser, new_dt);
    }

  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
  return NULL;
}

/*
 * pt_get_compatible_info_from_node () -
 *   return:
 *   att(in):
 *   cinfo(out):
 */
static void
pt_get_compatible_info_from_node (const PT_NODE * att, SEMAN_COMPATIBLE_INFO * cinfo)
{
  assert (cinfo != NULL);

  cinfo->coll_infer.coll_id = -1;
  cinfo->coll_infer.codeset = INTL_CODESET_NONE;
  cinfo->coll_infer.coerc_level = PT_COLLATION_NOT_COERC;
  cinfo->coll_infer.can_force_cs = false;
  cinfo->prec = cinfo->scale = 0;
  cinfo->ref_att = att;
  cinfo->force_cast = false;

  cinfo->type_enum = att->type_enum;

  switch (att->type_enum)
    {
    case PT_TYPE_SMALLINT:
      cinfo->prec = 6;
      cinfo->scale = 0;
      break;
    case PT_TYPE_INTEGER:
      cinfo->prec = 10;
      cinfo->scale = 0;
      break;
    case PT_TYPE_BIGINT:
      cinfo->prec = 19;
      cinfo->scale = 0;
      break;
    case PT_TYPE_NUMERIC:
      cinfo->prec = (att->data_type) ? att->data_type->info.data_type.precision : 0;
      cinfo->scale = (att->data_type) ? att->data_type->info.data_type.dec_precision : 0;
      break;
    case PT_TYPE_CHAR:
    case PT_TYPE_VARCHAR:
      cinfo->prec = (att->data_type) ? att->data_type->info.data_type.precision : 0;
      cinfo->scale = 0;
      break;
    default:
      break;
    }

  if (PT_HAS_COLLATION (att->type_enum))
    {
      (void) pt_get_collation_info ((PT_NODE *) att, &(cinfo->coll_infer));
    }
}

/*
 * pt_get_common_type_for_union () -
 *   return:
 *   parser(in):
 *   att1(in):
 *   att2(in):
 *   cinfo(out):
 *   idx(in):
 *   need_cast(out):
 */
static PT_NODE *
pt_get_common_type_for_union (PARSER_CONTEXT * parser, PT_NODE * att1, PT_NODE * att2, SEMAN_COMPATIBLE_INFO * cinfo,
			      int idx, bool * need_cast)
{
  PT_NODE *dt1, *dt2;
  PT_TYPE_ENUM common_type;
  bool is_compatible = false;

  dt1 = att1->data_type;
  dt2 = att2->data_type;

  if ((att1->type_enum == PT_TYPE_NULL) != (att2->type_enum == PT_TYPE_NULL))
    {
      PT_NODE *other = (att1->type_enum == PT_TYPE_NULL) ? att2 : att1;
      SEMAN_COMPATIBLE_INFO other_info;

      /* an untyped NULL does not type the column: the other side keeps its domain, the NULL side is cast to it */
      pt_get_compatible_info_from_node (other, &other_info);
      if (pt_null_takes_info_of (&other_info))
	{
	  other_info.idx = idx;
	  *cinfo = other_info;
	  *need_cast = true;
	  return att1;
	}
    }

  if ((PT_IS_STRING_TYPE (att1->type_enum) && att2->type_enum == PT_TYPE_MAYBE)
      || (PT_IS_STRING_TYPE (att2->type_enum) && att1->type_enum == PT_TYPE_MAYBE))
    {
      common_type = (att1->type_enum == PT_TYPE_MAYBE ? att2->type_enum : att1->type_enum);
    }
  else
    {
      common_type = pt_common_type (att1->type_enum, att2->type_enum);
    }

  if (common_type != PT_TYPE_NONE)
    {
      SEMAN_COMPATIBLE_INFO att1_info, att2_info;
      /* save attr idx and compatible type */
      cinfo->idx = idx;

      pt_get_compatible_info_from_node (att1, &att1_info);
      pt_get_compatible_info_from_node (att2, &att2_info);

      is_compatible = pt_update_compatible_info (parser, cinfo, common_type, &att1_info, &att2_info);

      if (is_compatible)
	{
	  *need_cast = true;
	}
    }

  if (!is_compatible)
    {
      PT_ERRORmf2 (parser, att1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNION_INCOMPATIBLE,
		   pt_short_print (parser, att1), pt_short_print (parser, att2));
      return NULL;
    }

  return att1;
}

/*
 * pt_check_union_compatibility () - check two query_specs for
 *                                   union compatibility
 *   return:  node on success, NULL otherwise.
 *   parser(in): the parser context used to derive qry1 and qry2
 *   node(in): a query node
 *
 * Note :
 *   the definition of union compatible is: same number of pairwise
 *   union-compatible attributes from the two query_specs.
 *   two vclass compatible attributes are considered union-compatible.
 */

PT_NODE *
pt_check_union_compatibility (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *attrs1, *attrs2, *result = node;
  PT_NODE *arg1, *arg2;
  int cnt1, cnt2;
  SEMAN_COMPATIBLE_INFO *cinfo = NULL;
  bool need_cast;

  assert (parser != NULL);

  if (node == NULL
      || (node->node_type != PT_UNION && node->node_type != PT_INTERSECTION && node->node_type != PT_DIFFERENCE
	  && node->node_type != PT_CTE))
    {
      return NULL;
    }

  if (node->node_type == PT_CTE)
    {
      arg1 = node->info.cte.non_recursive_part;
      arg2 = node->info.cte.recursive_part;
    }
  else
    {
      arg1 = node->info.query.q.union_.arg1;
      arg2 = node->info.query.q.union_.arg2;
    }

  attrs1 = pt_get_select_list (parser, arg1);
  if (attrs1 == NULL)
    {
      return NULL;
    }
  attrs2 = pt_get_select_list (parser, arg2);
  if (attrs2 == NULL)
    {
      return NULL;
    }

  /* CBRD-26782: LOB family (BFILE / CFILE / BLOB / CLOB) columns are not
   * allowed in UNION / INTERSECT / DIFFERENCE select lists. Only the visible
   * select-list columns participate in the set operation (arity/compat below
   * use EXCLUDE_HIDDEN_COLUMNS), so skip system-added hidden columns here.
   * UNION ALL compares no values, so it carries a CLOB/BLOB as develop's LOB. */
  {
    PT_NODE *lob_iter;
    bool is_union_all = (node->node_type == PT_UNION && node->info.query.all_distinct == PT_ALL);

    for (lob_iter = attrs1; lob_iter != NULL; lob_iter = lob_iter->next)
      {
	if (lob_iter->flag.is_hidden_column)
	  {
	    continue;
	  }
	if (PT_IS_LOBFILE_TYPE (lob_iter->type_enum) || (!is_union_all && PT_IS_LOB_TYPE (lob_iter->type_enum)))
	  {
	    PT_ERRORmf2 (parser, lob_iter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNION_INCOMPATIBLE,
			 pt_short_print (parser, lob_iter), pt_show_type_enum (lob_iter->type_enum));
	    return NULL;
	  }
      }
    for (lob_iter = attrs2; lob_iter != NULL; lob_iter = lob_iter->next)
      {
	if (lob_iter->flag.is_hidden_column)
	  {
	    continue;
	  }
	if (PT_IS_LOBFILE_TYPE (lob_iter->type_enum) || (!is_union_all && PT_IS_LOB_TYPE (lob_iter->type_enum)))
	  {
	    PT_ERRORmf2 (parser, lob_iter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNION_INCOMPATIBLE,
			 pt_short_print (parser, lob_iter), pt_show_type_enum (lob_iter->type_enum));
	    return NULL;
	  }
      }
  }

  cnt1 = pt_length_of_select_list (attrs1, EXCLUDE_HIDDEN_COLUMNS);
  cnt2 = pt_length_of_select_list (attrs2, EXCLUDE_HIDDEN_COLUMNS);

  if (cnt1 != cnt2)
    {
      PT_ERRORmf2 (parser, attrs1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ARITY_MISMATCH, cnt1, cnt2);
      return NULL;
    }

  /* get compatible info */
  cinfo = pt_get_compatible_info (parser, node, attrs1, attrs2, &need_cast);
  if (cinfo == NULL && need_cast)
    {
      result = NULL;
    }

  /* convert attrs type to compatible type */
  if (result && need_cast == true)
    {
      if (!pt_to_compatible_cast (parser, arg1, cinfo, cnt1) || !pt_to_compatible_cast (parser, arg2, cinfo, cnt1))
	{
	  result = NULL;
	}
      else
	{
	  /* copy the new data_type to the actual UNION node */
	  if (node->data_type != NULL)
	    {
	      parser_free_tree (parser, node->data_type);
	    }

	  node->data_type = parser_copy_tree (parser, arg1->data_type);
	}
    }

  if (cinfo)
    {
      free_and_init (cinfo);
    }

  return result;
}

/*
 * pt_check_type_compatibility_of_values_query () - check rows for
 *                                          values query compatibility
 *   return:  node on success, NULL otherwise.
 *   parser(in): the parser context used to derive qry1 and qry2
 *   node(in): a query node
 *
 * Note :
 *   the definition of values query compatible is: same number of
 *   attributes from rows.
 *   every two rows' compatible attributes are considered union-compatible.
 */
PT_NODE *
pt_check_type_compatibility_of_values_query (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *node_list, *result = node;
  SEMAN_COMPATIBLE_INFO *cinfo = NULL;
  bool need_cast = false;
  PT_NODE *attrs;
  int count;

  assert (parser);

  if (node == NULL || node->node_type != PT_SELECT || !PT_IS_VALUE_QUERY (node))
    {
      return NULL;
    }

  node_list = node->info.query.q.select.list;
  if (node_list == NULL)
    {
      return NULL;
    }
  attrs = node_list->info.node_list.list;

  node_list = node_list->next;
  /* only one row */
  if (node_list == NULL)
    {
      return result;
    }

  count = pt_length_of_select_list (attrs, EXCLUDE_HIDDEN_COLUMNS);

  /* get compatible_info for cast */
  cinfo = pt_get_values_query_compatible_info (parser, node, &need_cast);

  if (cinfo == NULL && need_cast)
    {
      result = NULL;
      goto end;
    }

  /* convert attrs type to compatible type */
  if (need_cast && cinfo != NULL)
    {
      result = pt_values_query_to_compatible_cast (parser, node, cinfo, count);
    }

end:
  if (cinfo)
    {
      free_and_init (cinfo);
    }

  return result;
}

/*
 * pt_check_union_values_query_compatibility () - check compatibility
 *                                                when union values query
 *   return:  node on success, NULL otherwise.
 *   parser(in): the parser context used to derive qry1 and qry2
 *   node(in): a query node
 *
 * Note :
 *   please see pt_check_union_compatibility
 *   and pt_check_type_compatibility_of_values_query
 */
PT_NODE *
pt_check_union_type_compatibility_of_values_query (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *attrs1, *attrs2, *att1, *att2, *result = node;
  int cnt1, cnt2, i;
  SEMAN_COMPATIBLE_INFO *cinfo = NULL;
  SEMAN_COMPATIBLE_INFO *cinfo_arg1 = NULL;
  SEMAN_COMPATIBLE_INFO *cinfo_arg2 = NULL;
  SEMAN_COMPATIBLE_INFO *cinfo_arg3 = NULL;
  bool need_cast;
  PT_NODE *arg1, *arg2, *tmp;
  bool is_compatible;

  assert (parser != NULL);

  if (!node
      || !(node->node_type == PT_UNION || node->node_type == PT_INTERSECTION || node->node_type == PT_DIFFERENCE
	   || node->node_type == PT_CTE))
    {
      return NULL;
    }

  if (node->node_type == PT_CTE)
    {
      arg1 = node->info.cte.non_recursive_part;
      arg2 = node->info.cte.recursive_part;
    }
  else
    {
      arg1 = node->info.query.q.union_.arg1;
      arg2 = node->info.query.q.union_.arg2;
    }

  if (!arg1 || !arg2 || !(attrs1 = pt_get_select_list (parser, arg1)) || !(attrs2 = pt_get_select_list (parser, arg2)))
    {
      return NULL;
    }

  cnt1 = pt_length_of_select_list (attrs1, EXCLUDE_HIDDEN_COLUMNS);
  cnt2 = pt_length_of_select_list (attrs2, EXCLUDE_HIDDEN_COLUMNS);
  if (cnt1 != cnt2)
    {
      PT_ERRORmf2 (parser, attrs1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ARITY_MISMATCH, cnt1, cnt2);
      return NULL;
    }

  if (PT_IS_VALUE_QUERY (arg1) && PT_IS_VALUE_QUERY (arg2))	/* two values query */
    {
      need_cast = false;
      cinfo_arg1 = pt_get_values_query_compatible_info (parser, arg1, &need_cast);
      if (cinfo_arg1 == NULL && need_cast)
	{
	  result = NULL;
	  goto end;
	}

      need_cast = false;
      cinfo_arg2 = pt_get_values_query_compatible_info (parser, arg2, &need_cast);
      if (cinfo_arg2 == NULL && need_cast)
	{
	  result = NULL;
	  goto end;
	}

      /* compare cinfo_arg1 and cinfo_arg2 save the compatible cinfo in cinfo_arg1 */
      if (cinfo_arg1 != NULL && cinfo_arg2 != NULL)
	{
	  is_compatible = true;

	  for (i = 0, att1 = attrs1, att2 = attrs2; i < cnt1; ++i, att1 = att1->next, att2 = att2->next)
	    {
	      is_compatible = pt_combine_compatible_info (parser, cinfo_arg1 + i, cinfo_arg2 + i, att1, att2, i);
	      if (!is_compatible)
		{
		  result = NULL;
		  goto end;
		}
	    }
	}
      else if (cinfo_arg2 != NULL)
	{
	  cinfo_arg1 = cinfo_arg2;
	  cinfo_arg2 = NULL;
	}

      /* compare the select list */
      cinfo_arg3 = pt_get_compatible_info (parser, node, attrs1, attrs2, &need_cast);
      if (cinfo_arg3 == NULL && need_cast)
	{
	  result = NULL;
	  goto end;
	}

      if (need_cast)
	{
	  if (cinfo_arg1 != NULL)
	    {
	      is_compatible = true;
	      for (i = 0, att1 = attrs1, att2 = attrs2; i < cnt1; ++i, att1 = att1->next, att2 = att2->next)
		{
		  is_compatible = pt_combine_compatible_info (parser, cinfo_arg1 + i, cinfo_arg3 + i, att1, att2, i);
		  if (!is_compatible)
		    {
		      result = NULL;
		      goto end;
		    }
		}
	    }
	  else
	    {
	      cinfo_arg1 = cinfo_arg3;
	      cinfo_arg3 = NULL;
	    }
	}

      cinfo = cinfo_arg1;
    }
  else if (PT_IS_VALUE_QUERY (arg1) || PT_IS_VALUE_QUERY (arg2))	/* one values query, one select */
    {
      /* make arg1->is_value_query==1 */
      if (PT_IS_VALUE_QUERY (arg2))
	{
	  tmp = arg1;
	  arg1 = arg2;
	  arg2 = tmp;
	}

      /* arg1 is the values query */
      need_cast = false;
      cinfo_arg1 = pt_get_values_query_compatible_info (parser, arg1, &need_cast);
      if (cinfo_arg1 == NULL && need_cast)
	{
	  result = NULL;
	  goto end;
	}

      /* get the cinfo of select */
      attrs1 = pt_get_select_list (parser, arg1);
      attrs2 = pt_get_select_list (parser, arg2);
      cinfo_arg2 = pt_get_compatible_info (parser, node, attrs1, attrs2, &need_cast);
      if (cinfo_arg2 == NULL && need_cast)
	{
	  result = NULL;
	  goto end;
	}

      if (need_cast)
	{
	  /* compare cinfo_arg1 and cinfo_arg2 save the compatible cinfo in cinfo_arg1 */
	  if (cinfo_arg1 != NULL)
	    {
	      is_compatible = true;
	      for (i = 0, att1 = attrs1, att2 = attrs2; i < cnt1; ++i, att1 = att1->next, att2 = att2->next)
		{
		  is_compatible = pt_combine_compatible_info (parser, cinfo_arg1 + i, cinfo_arg2 + i, att1, att2, i);
		  if (!is_compatible)
		    {
		      result = NULL;
		      goto end;
		    }
		}
	    }
	  else
	    {
	      cinfo_arg1 = cinfo_arg2;
	      cinfo_arg2 = NULL;
	    }
	  cinfo = cinfo_arg1;
	}
    }
  else
    {
      /* should not be here */
      assert (false);
    }

  /* make the cast */
  if (cinfo != NULL)
    {
      if (pt_to_compatible_cast (parser, arg1, cinfo, cnt1) == NULL
	  || pt_to_compatible_cast (parser, arg2, cinfo, cnt1) == NULL)
	{
	  result = NULL;
	}
    }

end:
  if (cinfo_arg1)
    {
      free_and_init (cinfo_arg1);
    }
  if (cinfo_arg2)
    {
      free_and_init (cinfo_arg2);
    }
  if (cinfo_arg3)
    {
      free_and_init (cinfo_arg3);
    }

  return result;
}

#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
/*
 * pt_make_default_value () -
 *   return:  return a PT_NODE for the default value
 *   parser(in): parser context
 *   class_name(in): class name of the attr to be defined a default value
 *   attr_name(in): name of attr to be defined a default value
 */
static PT_NODE *
pt_make_default_value (PARSER_CONTEXT * parser, const char *class_name, const char *attr_name)
{
  DB_OBJECT *class_obj;
  DB_ATTRIBUTE *attr_obj;
  DB_VALUE *value;
  PT_NODE *node = NULL;
  char *value_string;

  class_obj = db_find_class (class_name);
  if (class_obj)
    {
      attr_obj = db_get_attribute (class_obj, attr_name);
      if (attr_obj)
	{
	  value = db_attribute_default (attr_obj);
	  if (value)
	    {
	      value_string = db_get_string (value);
	      node = pt_make_string_value (parser, value_string);
	    }
	}
    }
  return node;
}

/*
 * pt_make_parameter () -
 *   return:  return a PT_NODE for the parameter name
 *   parser(in): parser context
 *   name(in): parameter name to make up a PT_NODE
 *   is_out_parameter(in): whether input or output parameter
 */

static PT_NODE *
pt_make_parameter (PARSER_CONTEXT * parser, const char *name, int is_out_parameter)
{
  PT_NODE *node;

  node = parser_new_node (parser, PT_NAME);
  if (node)
    {
      node->info.name.original = pt_append_string (parser, NULL, name);
      node->info.name.meta_class = PT_PARAMETER;
      if (is_out_parameter)
	{			/* to skip parameter binding */
	  node->info.name.spec_id = (UINTPTR) node;
	  node->info.name.resolved = pt_append_string (parser, NULL, "out parameter");
	}
    }
  return node;
}

/*
 * pt_append_statements_on_add_attribute () -
 *   return:  return a list of statement string or null on error
 *   parser(in): parser context
 *   statement_list(in,out): statement strings to be created internally
 *   stmt_node(in): parse tree for a create or alter statement
 *   class_name(in): class name to add a attr
 *   attr_name(in): attr name to add
 *   attr(in/out): attr definition to add
 *
 * Note :
 *   rewrite rule is like this.
 *     create class c (..., a text constraint, ...);
 *     => (pre) create class c_text_a_ under db_text;
 *     => (main) create class c (..., a c_text_a_, ...);
 *     => (post) alter class c_text_a_ add tid c unique, tdata string constraint;
 *     => (post) create unique index on c(a);
 *     => (post) grant select on c to user;
 */

static PT_NODE *
pt_append_statements_on_add_attribute (PARSER_CONTEXT * parser, PT_NODE * statement_list, PT_NODE * stmt_node,
				       const char *class_name, const char *attr_name, PT_NODE * attr)
{
  PT_NODE *s1, *s2, *s3, *s4;
  char *text_class_name = NULL, *stmt = NULL;
  char *constraint_name = NULL;

  text_class_name = pt_append_string (parser, NULL, class_name);
  text_class_name = pt_append_string (parser, text_class_name, "_text_");
  text_class_name = pt_append_string (parser, text_class_name, attr_name);

  constraint_name = pt_append_string (parser, NULL, TEXT_CONSTRAINT_PREFIX);
  constraint_name = pt_append_string (parser, constraint_name, attr_name);

  if (db_find_class (text_class_name))
    {
      PT_ERRORmf (parser, stmt_node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_EXISTS, text_class_name);
      return NULL;
    }

  stmt = pt_append_string (parser, NULL, "CREATE CLASS ");
  stmt = pt_append_string (parser, stmt, text_class_name);
  stmt = pt_append_string (parser, stmt, " UNDER db_text;");
  s1 = pt_make_string_value (parser, stmt);

  stmt = pt_append_string (parser, NULL, "ALTER CLASS ");
  stmt = pt_append_string (parser, stmt, text_class_name);
  stmt = pt_append_string (parser, stmt, " ADD tid ");
  stmt = pt_append_string (parser, stmt, class_name);
  stmt = pt_append_string (parser, stmt, ", tdata STRING ");
  stmt = pt_append_string (parser, stmt, ((attr->info.attr_def.data_default)
					  ? parser_print_tree (parser, attr->info.attr_def.data_default) : ""));
  stmt = pt_append_string (parser, stmt, " ");
  stmt = pt_append_string (parser, stmt, ((attr->info.attr_def.constrain_not_null) ? "NOT NULL" : ""));
  stmt = pt_append_string (parser, stmt, ", CONSTRAINT ");
  stmt = pt_append_string (parser, stmt, constraint_name);
  stmt = pt_append_string (parser, stmt, " UNIQUE(tid)");
  stmt = pt_append_string (parser, stmt, ";");
  s2 = pt_make_string_value (parser, stmt);

  stmt = pt_append_string (parser, NULL, "CREATE UNIQUE INDEX ");
  stmt = pt_append_string (parser, stmt, constraint_name);
  stmt = pt_append_string (parser, stmt, " ON ");
  stmt = pt_append_string (parser, stmt, class_name);
  stmt = pt_append_string (parser, stmt, "([");
  stmt = pt_append_string (parser, stmt, attr_name);
  stmt = pt_append_string (parser, stmt, "]);");
  s3 = pt_make_string_value (parser, stmt);

  stmt = pt_append_string (parser, NULL, "GRANT SELECT ON ");
  stmt = pt_append_string (parser, stmt, text_class_name);
  stmt = pt_append_string (parser, stmt, " TO ");
  stmt = pt_append_string (parser, stmt, au_get_user_name (Au_user));
  stmt = pt_append_string (parser, stmt, " WITH GRANT OPTION");
  s4 = pt_make_string_value (parser, stmt);

  /* redefine the attribute definition */
  attr->type_enum = PT_TYPE_OBJECT;
  attr->data_type->type_enum = attr->type_enum;
  attr->data_type->info.data_type.entity = pt_name (parser, text_class_name);
  if (attr->data_type->info.data_type.entity == NULL)
    {
      PT_ERRORm (parser, attr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return NULL;
    }

  attr->data_type->info.data_type.units = 1;
  attr->data_type->info.data_type.precision = 0;

  parser_free_tree (parser, attr->info.attr_def.data_default);
  attr->info.attr_def.data_default = NULL;
  attr->info.attr_def.constrain_not_null = 0;

  /* indicate the time of doing statement, 'etc' points to the statement to do previously */
  s1->etc = NULL;
  s2->etc = stmt_node;
  s3->etc = stmt_node;
  s1->next = s2;
  s2->next = s3;
  s3->next = s4;

  if (statement_list)
    {
      s4->next = statement_list;
    }
  statement_list = s1;

  return statement_list;
}

/*
 * pt_append_statements_on_change_default () -
 *   return:  return a list of statement string or null on error
 *   parser(in): parser context
 *   statement_list(in,out): statement strings to be created internally
 *   stmt_node(in): parse tree for a alter default statement
 *   class_name(in): class name of a attr to redefine the default value
 *   attr_name(in): attr name to redefine the default value
 *   value(in/out): default value of the attr
 *
 * Note :
 *   rewrite rule is like this.
 *     alter class c change ..., a default value, ...;
 *     => (pre) alter class c_text_a_ change data default value;
 *     => (main) alter class c change ..., a default null, ...;
 */
static PT_NODE *
pt_append_statements_on_change_default (PARSER_CONTEXT * parser, PT_NODE * statement_list, PT_NODE * stmt_node,
					const char *class_name, const char *attr_name, PT_NODE * value)
{
  PT_NODE *s1, *save_next;
  char *text_class_name = NULL, *stmt = NULL;

  text_class_name = pt_append_string (parser, NULL, class_name);
  text_class_name = pt_append_string (parser, text_class_name, "_text_");
  text_class_name = pt_append_string (parser, text_class_name, attr_name);

  if (!db_find_class (text_class_name))
    {
      PT_ERRORmf (parser, stmt_node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_DOES_NOT_EXIST, text_class_name);
      return NULL;
    }

  stmt = pt_append_string (parser, NULL, "ALTER CLASS ");
  stmt = pt_append_string (parser, stmt, text_class_name);
  stmt = pt_append_string (parser, stmt, " CHANGE tdata DEFAULT ");
  stmt = pt_append_string (parser, stmt, parser_print_tree (parser, value));
  s1 = pt_make_string_value (parser, stmt);

  /* redefine the default value */
  save_next = value->next;
  parser_free_subtrees (parser, value);
  parser_reinit_node (value);
  value->type_enum = PT_TYPE_NULL;
  value->next = save_next;

  s1->etc = NULL;

  if (statement_list)
    {
      s1->next = statement_list;
    }
  statement_list = s1;

  return statement_list;
}

/*
 * pt_append_statements_on_drop_attributes () -
 *   return:  return a list of statement string or null on error
 *   parser(in): parser context
 *   statement_list(in/out): statement strings to be created internally
 *   class_name_list(in): a list of class name to drop
 *
 * Note :
 *   rewrite rule is like this.
 *     alter class c drop ..., a, ...;
 *     => (pre) drop class c_text_a_;
 *     => (main) alter class c drop ..., a, ...;
 *     drop class c;
 *     => (pre) drop class c_text_a_;
 *     => (main) drop class c;
 */

static PT_NODE *
pt_append_statements_on_drop_attributes (PARSER_CONTEXT * parser, PT_NODE * statement_list, const char *class_name_list)
{
  PT_NODE *s1;
  char *stmt = NULL;

  stmt = pt_append_string (parser, NULL, "DROP CLASS ");
  stmt = pt_append_string (parser, stmt, class_name_list);
  s1 = pt_make_string_value (parser, stmt);

  s1->etc = NULL;

  if (statement_list)
    {
      s1->next = statement_list;
    }
  statement_list = s1;

  return statement_list;
}

/*
 * pt_append_statements_on_insert () -
 *   return:  return a list of statement string or null on error
 *   parser(in): parser context
 *   stmt_node(in): parse tree for a insert statement
 *   class_name(in): class name to do insert
 *   attr_name(in): attr name to do insert
 *   value(in/out): value to do insert at the attr
 *   parameter(in): output parameter for the insert statement
 *
 * Note :
 *   rewrite rule is like this.
 *     insert into c (..., a, ...) values (..., v, ...);
 *     => (main) insert into c (..., a.object, ...) values (..., null, ...)
 *        into :obj1;
 *     => (post) insert into c_text_a_ values (:obj1, v) into :obj2;
 *     => (post) update c set a.object = :obj2 where c = :obj1;
 */
static PT_NODE *
pt_append_statements_on_insert (PARSER_CONTEXT * parser, PT_NODE * stmt_node, const char *class_name,
				const char *attr_name, PT_NODE * value, PT_NODE * parameter)
{
  PT_NODE *s1, *s2, *list;
  PT_NODE *save_next;
  char *text_class_name = NULL, *stmt = NULL;
  char param1_name[256], param2_name[256];
  char alias1_name[256];
  unsigned int save_custom;

  text_class_name = pt_append_string (parser, NULL, class_name);
  text_class_name = pt_append_string (parser, text_class_name, "_text_");
  text_class_name = pt_append_string (parser, text_class_name, attr_name);

  if (!db_find_class (text_class_name))
    {
      PT_ERRORmf (parser, stmt_node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_DOES_NOT_EXIST, text_class_name);
      return NULL;
    }

  if (parameter && parameter->info.name.original)
    {
      sprintf (param1_name, "%s", parameter->info.name.original);
    }
  else
    {
      sprintf (param1_name, "%s_%p", "p1", stmt_node);
    }
  sprintf (param2_name, "%s_%p", "p2", stmt_node);
  sprintf (alias1_name, "%s_%p", "c1", stmt_node);

  save_custom = parser->custom_print;
  parser->custom_print = parser->custom_print | PT_INTERNAL_PRINT;

  stmt = pt_append_string (parser, NULL, "INSERT INTO ");
  stmt = pt_append_string (parser, stmt, text_class_name);
  stmt = pt_append_string (parser, stmt, " VALUES (:");
  stmt = pt_append_string (parser, stmt, param1_name);
  stmt = pt_append_string (parser, stmt, ", ");
  stmt = pt_append_string (parser, stmt, parser_print_tree (parser, value));
  stmt = pt_append_string (parser, stmt, ") INTO :");
  stmt = pt_append_string (parser, stmt, param2_name);
  stmt = pt_append_string (parser, stmt, "; ");
  s1 = pt_make_string_value (parser, stmt);

  parser->custom_print = save_custom;

  stmt = pt_append_string (parser, NULL, "UPDATE ");
  stmt = pt_append_string (parser, stmt, class_name);
  stmt = pt_append_string (parser, stmt, " ");
  stmt = pt_append_string (parser, stmt, alias1_name);
  stmt = pt_append_string (parser, stmt, " SET [");
  stmt = pt_append_string (parser, stmt, attr_name);
  stmt = pt_append_string (parser, stmt, "].OBJECT = :");
  stmt = pt_append_string (parser, stmt, param2_name);
  stmt = pt_append_string (parser, stmt, " WHERE ");
  stmt = pt_append_string (parser, stmt, alias1_name);
  stmt = pt_append_string (parser, stmt, ".OBJECT = :");
  stmt = pt_append_string (parser, stmt, param1_name);
  s2 = pt_make_string_value (parser, stmt);

  /* redefine the insert value */
  save_next = value->next;
  parser_free_subtrees (parser, value);
  parser_reinit_node (value);
  value->node_type = PT_VALUE;
  value->type_enum = PT_TYPE_NULL;
  value->next = save_next;

  s1->etc = stmt_node;
  s2->etc = stmt_node;
  s1->next = s2;

  list = stmt_node->info.insert.internal_stmts;
  if (list == NULL)
    {
      stmt_node->info.insert.internal_stmts = s1;
    }
  else
    {
      while (list->next != NULL)
	{
	  list = list->next;
	}
      list->next = s1;
    }
  list = s1;

  return list;
}


/*
 * pt_append_statements_on_update () -
 *   return:  return a list of statement string or null on error
 *   parser(in): parser context
 *   stmt_node(in): parse tree for a update statement
 *   class_name(in): class name to do update
 *   attr_name(in): attr name to do update
 *   alias_name(in): alias for the class name
 *   value(in/out): value to do update at the attr
 *   where_ptr(in/out): pointer of a parse tree for the where clause of
 *                      the update statement
 *
 * Note :
 *   rewrite rule is like this.
 *     update c set ..., a = v, ... where condtion
 *     => (pre) select (select sum(set{a.object}) from c where condition)
 *         into :obj1 from db_root
 *     => (pre) update c_text_a_ set tdata = v where tid in
 *         (select c from c where a.object in :obj1)
 *     => (main) update c set ..., a.object = a.object, ...
 *         where a.object in :obj1
 */
static PT_NODE *
pt_append_statements_on_update (PARSER_CONTEXT * parser, PT_NODE * stmt_node, const char *class_name,
				const char *attr_name, const char *alias_name, PT_NODE * value, PT_NODE ** where_ptr)
{
  PT_NODE *s1, *s2, *list;
  PT_NODE *save_next;
  DB_VALUE *param1_dbvalp;
  char *text_class_name = NULL, *stmt = NULL;
  char param1_name[256];
  char alias1_name[256];
  unsigned int save_custom;

  text_class_name = pt_append_string (parser, NULL, class_name);
  text_class_name = pt_append_string (parser, text_class_name, "_text_");
  text_class_name = pt_append_string (parser, text_class_name, attr_name);

  if (!db_find_class (text_class_name))
    {
      PT_ERRORmf (parser, stmt_node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_DOES_NOT_EXIST, text_class_name);
      return NULL;
    }

  sprintf (param1_name, "%s_%p", "p1", attr_name);
  sprintf (alias1_name, "%s_%p", "c1", attr_name);

  save_custom = parser->custom_print;
  parser->custom_print = parser->custom_print | PT_INTERNAL_PRINT;

  stmt = pt_append_string (parser, NULL, "SELECT {null}+(SELECT SUM(SET{[");
  stmt = pt_append_string (parser, stmt, attr_name);
  stmt = pt_append_string (parser, stmt, "].OBJECT}) FROM ");
  stmt = pt_append_string (parser, stmt, class_name);
  stmt = pt_append_string (parser, stmt, " ");
  stmt = pt_append_string (parser, stmt, alias_name);
  if (*where_ptr)
    {
      stmt = pt_append_string (parser, stmt, " WHERE ");
      stmt = pt_append_string (parser, stmt, parser_print_tree (parser, *where_ptr));
    }
  stmt = pt_append_string (parser, stmt, ") INTO :");
  stmt = pt_append_string (parser, stmt, param1_name);
  stmt = pt_append_string (parser, stmt, " FROM db_root;");
  s1 = pt_make_string_value (parser, stmt);

  /* To resolve out parameter at compile time, put the parameter into the label table with null value */
  param1_dbvalp = db_value_create ();
  if (param1_dbvalp == NULL)
    {
      parser->custom_print = save_custom;
      return NULL;
    }
  else
    {
      db_make_set (param1_dbvalp, db_set_create_basic (NULL, NULL));
      if (pt_associate_label_with_value (param1_name, param1_dbvalp) != NO_ERROR)
	{
	  parser->custom_print = save_custom;
	  return NULL;
	}
    }

  stmt = pt_append_string (parser, NULL, "UPDATE ");
  stmt = pt_append_string (parser, stmt, text_class_name);
  stmt = pt_append_string (parser, stmt, " SET tdata = ");
  stmt = pt_append_string (parser, stmt, ((value->node_type == PT_NAME && value->info.name.meta_class == PT_NORMAL)
					  ? "tid." : ""));
  stmt = pt_append_string (parser, stmt, parser_print_tree (parser, value));
  stmt = pt_append_string (parser, stmt, " WHERE tid IN (SELECT ");
  stmt = pt_append_string (parser, stmt, alias1_name);
  stmt = pt_append_string (parser, stmt, " FROM ");
  stmt = pt_append_string (parser, stmt, class_name);
  stmt = pt_append_string (parser, stmt, " ");
  stmt = pt_append_string (parser, stmt, alias1_name);
  stmt = pt_append_string (parser, stmt, " WHERE [");
  stmt = pt_append_string (parser, stmt, attr_name);
  stmt = pt_append_string (parser, stmt, "].OBJECT IN :");
  stmt = pt_append_string (parser, stmt, param1_name);
  stmt = pt_append_string (parser, stmt, ")");
  s2 = pt_make_string_value (parser, stmt);

  parser->custom_print = save_custom;

  /* redefine where clause if the clause is redefined at first */
  if ((*where_ptr) == NULL || (*where_ptr)->etc != (*where_ptr))
    {
      if (*where_ptr)
	{
	  parser_free_tree (parser, *where_ptr);
	}
      *where_ptr = parser_new_node (parser, PT_EXPR);
      if (*where_ptr == NULL)
	{
	  return NULL;
	}
      (*where_ptr)->info.expr.op = PT_IS_IN;
      (*where_ptr)->info.expr.arg1 = pt_name (parser, attr_name);
      (*where_ptr)->info.expr.arg2 = pt_make_parameter (parser, param1_name, 0);
      (*where_ptr)->etc = (*where_ptr);	/* mark to prevent multiple rewrite */
      PT_NAME_INFO_SET_FLAG ((*where_ptr)->info.expr.arg1, PT_NAME_INFO_EXTERNAL);
    }

  /* redefine the assignment value */
  save_next = value->next;
  parser_free_subtrees (parser, value);
  parser_reinit_node (value);
  value->node_type = PT_NAME;
  value->info.name.original = pt_append_string (parser, NULL, attr_name);
  PT_NAME_INFO_SET_FLAG (value, PT_NAME_INFO_EXTERNAL);
  value->next = save_next;

  s1->etc = NULL;
  s2->etc = NULL;
  s1->next = s2;

  list = stmt_node->info.update.internal_stmts;
  if (list == NULL)
    {
      stmt_node->info.insert.internal_stmts = s1;
    }
  else
    {
      while (list->next != NULL)
	list = list->next;
      list->next = s1;
    }
  list = s1;

  parser->custom_print = save_custom;

  return list;
}

/*
 * pt_append_statements_on_delete () -
 *   return:  return a list of statement string or null on error
 *   parser(in): parser context
 *   stmt_node(in): parse tree for a delete statement
 *   class_name(in): class name to do delete
 *   attr_name(in): attr name to do delete
 *   alias_name(in): alias for the class name
 *   where_ptr(in/out): pointer of a parse tree for the where clause of
 *                      the delete statement
 *
 * Note :
 * rewrite rule is like this.
 *   delete from c where condition;
 *   => (pre) select (select sum(set{a.object}) from c where condition)
 *            into :obj1 from db_root
 *   => (pre) delete from c_text_a_ where tid in (select c from c where
 *            a.object in :obj1)
 *   => (main) delete from c where a.object in :obj1
 */

static PT_NODE *
pt_append_statements_on_delete (PARSER_CONTEXT * parser, PT_NODE * stmt_node, const char *class_name,
				const char *attr_name, const char *alias_name, PT_NODE ** where_ptr)
{
  PT_NODE *s1, *s2, *list;
  DB_VALUE *param1_dbvalp;
  char *text_class_name = NULL, *stmt = NULL;
  char param1_name[256];
  char alias1_name[256];
  unsigned int save_custom;

  text_class_name = pt_append_string (parser, NULL, class_name);
  text_class_name = pt_append_string (parser, text_class_name, "_text_");
  text_class_name = pt_append_string (parser, text_class_name, attr_name);

  if (!db_find_class (text_class_name))
    {
      PT_ERRORmf (parser, stmt_node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_DOES_NOT_EXIST, text_class_name);
      return NULL;
    }

  sprintf (param1_name, "%s_%p", "p1", attr_name);
  sprintf (alias1_name, "%s_%p", "c1", attr_name);

  save_custom = parser->custom_print;
  parser->custom_print = parser->custom_print | PT_INTERNAL_PRINT;

  stmt = pt_append_string (parser, NULL, "SELECT {null}+(SELECT SUM(SET{[");
  stmt = pt_append_string (parser, stmt, attr_name);
  stmt = pt_append_string (parser, stmt, "].OBJECT}) FROM ");
  stmt = pt_append_string (parser, stmt, class_name);
  stmt = pt_append_string (parser, stmt, " ");
  stmt = pt_append_string (parser, stmt, alias_name);
  if (*where_ptr)
    {
      stmt = pt_append_string (parser, stmt, " WHERE ");
      stmt = pt_append_string (parser, stmt, parser_print_tree (parser, *where_ptr));
    }
  stmt = pt_append_string (parser, stmt, ") INTO :");
  stmt = pt_append_string (parser, stmt, param1_name);
  stmt = pt_append_string (parser, stmt, " FROM db_root;");
  s1 = pt_make_string_value (parser, stmt);

  parser->custom_print = save_custom;

  /* To resolve out parameter at compile time, put the parameter into the label table with null value */
  param1_dbvalp = db_value_create ();
  if (param1_dbvalp == NULL)
    {
      return NULL;
    }
  else
    {
      db_make_set (param1_dbvalp, db_set_create_basic (NULL, NULL));
      if (pt_associate_label_with_value (param1_name, param1_dbvalp) != NO_ERROR)
	{
	  return NULL;
	}
    }
  stmt = pt_append_string (parser, NULL, "DELETE FROM ");
  stmt = pt_append_string (parser, stmt, text_class_name);
  stmt = pt_append_string (parser, stmt, " WHERE tid IN (SELECT ");
  stmt = pt_append_string (parser, stmt, alias1_name);
  stmt = pt_append_string (parser, stmt, " FROM ");
  stmt = pt_append_string (parser, stmt, class_name);
  stmt = pt_append_string (parser, stmt, " ");
  stmt = pt_append_string (parser, stmt, alias1_name);
  stmt = pt_append_string (parser, stmt, " WHERE [");
  stmt = pt_append_string (parser, stmt, attr_name);
  stmt = pt_append_string (parser, stmt, "].OBJECT IN :");
  stmt = pt_append_string (parser, stmt, param1_name);
  stmt = pt_append_string (parser, stmt, ")");
  s2 = pt_make_string_value (parser, stmt);

  /* redefine where clause if the clause is redefined at first */
  if ((*where_ptr) == NULL || (*where_ptr)->etc != (*where_ptr))
    {
      if (*where_ptr)
	{
	  parser_free_tree (parser, *where_ptr);
	}
      if ((*where_ptr = parser_new_node (parser, PT_EXPR)) == NULL)
	{
	  return NULL;
	}
      (*where_ptr)->info.expr.op = PT_IS_IN;
      (*where_ptr)->info.expr.arg1 = pt_name (parser, attr_name);
      (*where_ptr)->info.expr.arg2 = pt_make_parameter (parser, param1_name, 0);
      (*where_ptr)->etc = (*where_ptr);	/* mark to prevent multiple rewrite */
      PT_NAME_INFO_SET_FLAG ((*where_ptr)->info.expr.arg1, PT_NAME_INFO_EXTERNAL);
    }

  s1->etc = NULL;
  s2->etc = NULL;
  s1->next = s2;

  list = stmt_node->info.delete_.internal_stmts;
  if (list == NULL)
    {
      stmt_node->info.insert.internal_stmts = s1;
    }
  else
    {
      while (list->next != NULL)
	list = list->next;
      list->next = s1;
    }
  list = s1;

  return list;
}

/*
 * pt_resolve_insert_external () - create internal statements and
 *      rewrite a value to insert for TEXT typed attrs on into clause
 *      of a insert statement
 *   return:  none
 *   parser(in): parser context
 *   insert(in): parse tree of a insert statement
 */
static void
pt_resolve_insert_external (PARSER_CONTEXT * parser, PT_NODE * insert)
{
  PT_NODE *a, *v, *lhs, *rhs, *save_next;
  PT_NODE *spec, *entity, *value;
  const char *class_name, *attr_name;
  char *text_class_name = NULL, param1_name[256];

  spec = insert->info.insert.spec;
  entity = (spec ? spec->info.spec.entity_name : NULL);
  class_name = (entity ? entity->info.name.original : NULL);
  if (class_name == NULL)
    {
      return;
    }

  a = insert->info.insert.attr_list;

  if (insert->info.insert.is_value == PT_IS_SUBQUERY)
    {
      for (; a != NULL; a = a->next)
	{
	  if (PT_IS_DOT_NODE (a))
	    {
	      PT_ERRORmf2 (parser, a, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO, "subquery", "text");
	      return;
	    }
	}
    }
  else if (insert->info.insert.is_value == PT_IS_DEFAULT_VALUE)
    {
      for (; a != NULL; a = a->next)
	{
	  if (PT_IS_DOT_NODE (a))
	    {
	      /* replace "attr.tdata" with "attr" */
	      save_next = a->next;
	      lhs = a->info.expr.arg1;
	      rhs = a->info.expr.arg2;
	      *a = *lhs;
	      a->next = save_next;
	      parser_reinit_node (lhs);	/* not to free subtrees */
	      parser_free_tree (parser, lhs);
	      parser_free_tree (parser, rhs);

	      /* make a default value */
	      attr_name = a->info.name.original;
	      text_class_name = pt_append_string (parser, NULL, class_name);
	      text_class_name = pt_append_string (parser, text_class_name, "_text_");
	      text_class_name = pt_append_string (parser, text_class_name, attr_name);

	      if ((value = pt_make_default_value (parser, text_class_name, "tdata")) == NULL)
		{
		  goto exit_on_error;
		}

	      if (insert->info.insert.into_var == NULL)
		{
		  sprintf (param1_name, "p1_%p", insert);
		  insert->info.insert.into_var = pt_make_parameter (parser, param1_name, 1);
		}
	      if (pt_append_statements_on_insert (parser, insert, class_name, attr_name, value,
						  insert->info.insert.into_var) == NULL)
		{
		  goto exit_on_error;
		}
	    }
	}
    }
  else
    {
      v = insert->info.insert.value_clause;
      for (; a != NULL && v != NULL; a = a->next, v = v->next)
	{
	  if (PT_IS_DOT_NODE (a))
	    {
	      /* replace "attr.tdata" to "attr" */
	      save_next = a->next;
	      lhs = a->info.expr.arg1;
	      rhs = a->info.expr.arg2;
	      *a = *lhs;
	      a->next = save_next;
	      parser_reinit_node (lhs);	/* not to free subtrees */
	      parser_free_tree (parser, lhs);
	      parser_free_tree (parser, rhs);

	      /* if (pt_assignment_compatible(parser, attr, v)) */
	      attr_name = a->info.name.original;
	      if (a->type_enum != v->type_enum)
		{
		  if (insert->info.insert.into_var == NULL)
		    {
		      sprintf (param1_name, "p1_%p", insert);
		      insert->info.insert.into_var = pt_make_parameter (parser, param1_name, 1);
		    }
		  if (pt_append_statements_on_insert (parser, insert, class_name, attr_name, v,
						      insert->info.insert.into_var) == NULL)
		    {
		      goto exit_on_error;
		    }
		}
	    }
	}
    }
  return;

exit_on_error:

  PT_ERRORm (parser, insert, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
  return;
}

/*
 * pt_resolve_update_external () - create internal statements and redefine
 *      a value to do update for TEXT typed attrs on assignment clause of
 *      a update statement
 *   return:  none
 *   parser(in): parser context
 *   update(in): parse tree of a update statement
 */
static void
pt_resolve_update_external (PARSER_CONTEXT * parser, PT_NODE * update)
{
  PT_NODE *a, *lhs, *rhs;
  PT_NODE *spec, *entity, *alias;
  DB_OBJECT *db_obj;
  DB_ATTRIBUTE *db_att;
  const char *class_name, *attr_name, *alias_name;

  spec = update->info.update.spec;
  entity = (spec ? spec->info.spec.entity_name : NULL);
  class_name = (entity ? entity->info.name.original : NULL);
  alias = (spec ? spec->info.spec.range_var : NULL);
  alias_name = (alias ? alias->info.name.original : NULL);

  if (class_name && (db_obj = db_find_class (class_name)))
    {
      for (a = update->info.update.assignment; a; a = a->next)
	{
	  if (PT_IS_ASSIGN_NODE (a) && (lhs = a->info.expr.arg1) != NULL && (rhs = a->info.expr.arg2) != NULL)
	    {
	      if (PT_IS_NAME_NODE (lhs) && !PT_NAME_INFO_IS_FLAGED (lhs, PT_NAME_INFO_EXTERNAL))
		{
		  attr_name = lhs->info.name.original;
		  db_att = db_get_attribute (db_obj, attr_name);

		  if (db_att && sm_has_text_domain (db_att, 0))
		    {
		      PT_NAME_INFO_SET_FLAG (lhs, PT_NAME_INFO_EXTERNAL);
		      if (pt_append_statements_on_update (parser, update, class_name, attr_name, alias_name, rhs,
							  &update->info.update.search_cond) == NULL)
			{
			  goto exit_on_error;
			}
		    }
		}
	    }
	}
    }

  return;

exit_on_error:

  PT_ERRORm (parser, update, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
  return;
}

/*
 * pt_resolve_delete_external () - create internal statements
 *      for TEXT typed attrs defined in class to do delete statement
 *   return:  none
 *   parser(in): parser context
 *   delete(in): parse tree of a delete statement
 */
static void
pt_resolve_delete_external (PARSER_CONTEXT * parser, PT_NODE * delete)
{
  PT_NODE *spec, *entity, *alias;
  DB_OBJECT *db_obj;
  DB_ATTRIBUTE *db_att;
  const char *class_name, *alias_name;

  spec = delete->info.delete_.spec;
  entity = (spec ? spec->info.spec.entity_name : NULL);
  class_name = (entity ? entity->info.name.original : NULL);
  alias = (spec ? spec->info.spec.range_var : NULL);
  alias_name = (alias ? alias->info.name.original : NULL);

  if (class_name && (db_obj = db_find_class (class_name)))
    {
      db_att = db_get_attributes_force (db_obj);
      while (db_att)
	{
	  if (sm_has_text_domain (db_att, 0))
	    {
	      if (pt_append_statements_on_delete (parser, delete, class_name, db_attribute_name (db_att), alias_name,
						  &delete->info.delete_.search_cond) == NULL)
		{
		  goto exit_on_error;
		}
	    }
	  db_att = db_attribute_next (db_att);
	}
    }

  return;

exit_on_error:

  PT_ERRORm (parser, delete, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
  return;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * pt_resolve_default_external () - create internal statements
 *      for a TEXT typed attr to alter the default value
 *   return:  none
 *   parser(in): parser context
 *   alter(in): parse tree of a alter statement
 */
static void
pt_resolve_default_external (PARSER_CONTEXT * parser, PT_NODE * alter)
{
  PT_NODE *attr_name_list, *data_default_list, *stmt_list;
  PT_NODE *a, *v;
  PT_NODE *entity_name;
  DB_OBJECT *class_;
  DB_ATTRIBUTE *attr;
  const char *class_name;

  attr_name_list = alter->info.alter.alter_clause.ch_attr_def.attr_name_list;
  data_default_list = alter->info.alter.alter_clause.ch_attr_def.data_default_list;

  entity_name = alter->info.alter.entity_name;
  class_name = (entity_name ? entity_name->info.name.original : NULL);
  if (class_name && (class_ = db_find_class (class_name)) != NULL)
    {
      stmt_list = alter->info.alter.internal_stmts;
      for (a = attr_name_list, v = data_default_list; a != NULL && v != NULL; a = a->next, v = v->next)
	{
	  attr = db_get_attribute (class_, a->info.name.original);
#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
	  if (attr && sm_has_text_domain (attr, 0))
	    {
	      stmt_list =
		pt_append_statements_on_change_default (parser, stmt_list, alter, class_name, a->info.name.original, v);
	      if (stmt_list == NULL)
		{
		  PT_ERRORm (parser, alter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
		}
	    }
#endif /* ENABLE_UNUSED_FUNCTION */
	}
      alter->info.alter.internal_stmts = stmt_list;
    }

  return;
}

/*
 * pt_trim_whitespace_edges () - shrink [*str, *str + *len) past its leading
 *	and trailing whitespace; the string itself is not modified
 *   str(in/out): start of the region
 *   len(in/out): its length
 *
 * The parser printer leaves whitespace around some keyword tokens (e.g.
 * " unix_timestamp()"), so printed fragments are trimmed before they are
 * analyzed or embedded in the normalized DEFAULT text.
 */
static void
pt_trim_whitespace_edges (const char **str, size_t * len)
{
  while (*len > 0 && char_isspace ((*str)[0]))
    {
      (*str)++;
      (*len)--;
    }
  while (*len > 0 && char_isspace ((*str)[*len - 1]))
    {
      (*len)--;
    }
}

/*
 * pt_default_expr_normalized_text () - source text of a DEFAULT expression,
 *	wrapped in exactly one outer pair of parentheses
 *   return: parser-allocated normalized text (NULL on failure)
 *   parser(in): parser context
 *   node(in): the DEFAULT expression (pre-fold)
 *   wrap(in): false to leave the text without the outer parentheses
 *
 * The parser printer parenthesizes binary operators ("1+1" prints as "(1+1)")
 * but not function calls or unary expressions, so normalize to a single
 * canonical "(expr)" form for display / DDL round-trip.  Parentheses inside
 * single-quoted string literals are ignored when deciding whether the printed
 * text is already a single fully-parenthesized group.
 */
static char *
pt_default_expr_normalized_text (PARSER_CONTEXT * parser, PT_NODE * node, bool wrap)
{
  const char *printed;
  size_t len, i;
  int depth;
  bool in_string, fully_wrapped;
  char c;
  char *result;

  printed = parser_print_tree (parser, node);
  if (printed == NULL)
    {
      return NULL;
    }

  /* trim up front so the wrapped-group detection below sees the parentheses */
  len = strlen (printed);
  pt_trim_whitespace_edges (&printed, &len);

  fully_wrapped = false;
  if (len >= 2 && printed[0] == '(' && printed[len - 1] == ')')
    {
      depth = 0;
      in_string = false;
      fully_wrapped = true;
      for (i = 0; i < len; i++)
	{
	  c = printed[i];
	  if (in_string)
	    {
	      if (c == '\'')
		{
		  in_string = false;
		}
	    }
	  else if (c == '\'')
	    {
	      in_string = true;
	    }
	  else if (c == '(')
	    {
	      depth++;
	    }
	  else if (c == ')')
	    {
	      depth--;
	      if (depth == 0 && i != len - 1)
		{
		  /* the first '(' closes before the end: not a single group */
		  fully_wrapped = false;
		  break;
		}
	    }
	}
    }

  if (fully_wrapped)
    {
      /* drop the printer's own parentheses (re-wrapped below) and trim again */
      printed++;
      len -= 2;
      pt_trim_whitespace_edges (&printed, &len);
    }

  result = (char *) parser_alloc (parser, (int) len + 3);
  if (result == NULL)
    {
      return NULL;
    }
  if (!wrap)
    {
      memcpy (result, printed, len);
      result[len] = '\0';
      return result;
    }
  result[0] = '(';
  memcpy (result + 1, printed, len);
  result[len + 1] = ')';
  result[len + 2] = '\0';
  return result;
}

/*
 * pt_is_signed_numeric_literal () - whether a DEFAULT value is a signed numeric
 *	literal such as "DEFAULT -5".
 *   return: true if node is PT_UNARY_MINUS applied to a single numeric PT_VALUE
 *   node(in): the DEFAULT value parse node
 *
 * The column DEFAULT grammar routes its value through expression_, so a signed
 * numeric literal arrives as PT_UNARY_MINUS over a numeric PT_VALUE rather than
 * the negative literal that signed_literal_ builds.  It is a plain literal, not
 * a compound expression: keep it off the expression-DEFAULT path (the volatility
 * classification would reject the unary minus, which is not an admissible
 * DEFAULT operator) so the constant folder simply negates it to a plain value
 * (stored / shown as the literal).
 */
static bool
pt_is_signed_numeric_literal (const PT_NODE * node)
{
  const PT_NODE *arg;

  if (node == NULL || node->node_type != PT_EXPR || node->info.expr.op != PT_UNARY_MINUS
      || node->info.expr.arg2 != NULL || node->info.expr.arg3 != NULL)
    {
      return false;
    }

  arg = node->info.expr.arg1;
  if (arg == NULL || arg->node_type != PT_VALUE || arg->next != NULL)
    {
      return false;
    }

  return PT_IS_NUMERIC_TYPE (arg->type_enum);
}

/*
 * pt_default_expr_unclassified_name () - display name of the node that made a
 *	DEFAULT expression's volatility unclassified, for error reporting
 *   return: the name to print
 *   parser(in): parser context
 *   node(in): the unclassified node recorded by pt_get_expr_tree_volatility
 */
static const char *
pt_default_expr_unclassified_name (PARSER_CONTEXT * parser, PT_NODE * node)
{
  switch (node->node_type)
    {
    case PT_EXPR:
      return pt_show_binopcode (node->info.expr.op);
    case PT_FUNCTION:
      if (node->info.function.function_type == PT_GENERIC)
	{
	  /* a function the parser does not know, such as a stored function, has no code to name it by */
	  return parser_print_tree (parser, node);
	}
      return fcode_get_lowercase_name (node->info.function.function_type);
    default:
      /* names (column refs), host vars, sub-queries: print the node itself */
      return parser_print_tree (parser, node);
    }
}

/*
 * pt_is_argless_legacy_pseudo () - whether node is a legacy DEFAULT pseudo-column (the
 *	DB_DEFAULT_EXPR_TYPE set without TO_CHAR) used without arguments
 *   return: true if so
 *   node(in): a DEFAULT (sub)expression
 */
static bool
pt_is_argless_legacy_pseudo (const PT_NODE * node)
{
  if (node == NULL || !PT_IS_EXPR_NODE (node))
    {
      return false;
    }

  if (pt_default_expr_type_from_op (node->info.expr.op) == DB_DEFAULT_NONE)
    {
      return false;
    }
  return node->info.expr.arg1 == NULL && node->info.expr.arg2 == NULL && node->info.expr.arg3 == NULL;
}

/*
 * pt_is_bare_legacy_default_form () - whether node is a legacy DEFAULT function written without parentheses, which
 *	is evaluated as the parenthesized form: an argument-less legacy pseudo-column, UUID(<numeric literal>), or
 *	TO_CHAR(<argument-less legacy pseudo-column> [, <literal>])
 *   return: true if so
 *   node(in): the top-level node of the DEFAULT expression
 */
static bool
pt_is_bare_legacy_default_form (const PT_NODE * node)
{
  const PT_NODE *arg1;

  if (node == NULL || !PT_IS_EXPR_NODE (node))
    {
      return false;
    }

  if (pt_is_argless_legacy_pseudo (node))
    {
      return true;
    }

  if (node->info.expr.op == PT_UUID)
    {
      /* the version argument must be a numeric literal (UUID() was handled above) */
      arg1 = node->info.expr.arg1;
      return arg1 != NULL && arg1->node_type == PT_VALUE && arg1->next == NULL
	&& PT_IS_NUMERIC_TYPE (arg1->type_enum) && node->info.expr.arg2 == NULL && node->info.expr.arg3 == NULL;
    }

  if (node->info.expr.op == PT_TO_CHAR)
    {
      arg1 = node->info.expr.arg1;
      if (arg1 == NULL)
	{
	  return false;
	}
      /* the format must be a literal */
      if (node->info.expr.arg2 != NULL && node->info.expr.arg2->node_type != PT_VALUE)
	{
	  return false;
	}
      /* over a constant it is an expression without parentheses, which stands for its value */
      return pt_is_argless_legacy_pseudo (arg1);
    }

  return false;
}

/*
 * pt_find_not_value_expr_form () - the first node of an expression that keeps it from being evaluated to a value on
 *	its own: anything but a literal, an operator or a function the client evaluates
 *   return: the node, NULL if there is none
 *   node(in): an untyped expression (a single value, not a list)
 *
 * pt_find_default_not_allowed walks the same shapes for a column DEFAULT: keep the two in step.
 */
static PT_NODE *
pt_find_not_value_expr_form (PT_NODE * node)
{
  PT_NODE *found, *arg;

  if (node == NULL)
    {
      return NULL;
    }

  switch (node->node_type)
    {
    case PT_VALUE:
      return NULL;

    case PT_EXPR:
      found = pt_find_not_value_expr_form (node->info.expr.arg1);
      if (found == NULL)
	{
	  found = pt_find_not_value_expr_form (node->info.expr.arg2);
	}
      if (found == NULL)
	{
	  found = pt_find_not_value_expr_form (node->info.expr.arg3);
	}
      return found;

    case PT_FUNCTION:
      if (!pt_is_expr_wrapped_fcode (node->info.function.function_type))
	{
	  return node;
	}
      for (arg = node->info.function.arg_list; arg != NULL; arg = arg->next)
	{
	  found = pt_find_not_value_expr_form (arg);
	  if (found != NULL)
	    {
	      return found;
	    }
	}
      return NULL;

    default:
      return node;
    }
}

/*
 * pt_find_legacy_default_function () - the first function of an expression that a legacy DEFAULT evaluates at each
 *	INSERT (SYS_DATE, UNIX_TIMESTAMP(), USER, UUID and the like); UNIX_TIMESTAMP of an argument is a plain function
 *	of it
 *   return: the node, NULL if there is none
 *   node(in): an untyped expression that pt_find_not_value_expr_form accepts
 */
static PT_NODE *
pt_find_legacy_default_function (PT_NODE * node)
{
  PT_NODE *args[3] = { NULL, NULL, NULL };
  PT_NODE *arg, *found;
  int i;

  if (node == NULL)
    {
      return NULL;
    }

  if (PT_IS_EXPR_NODE (node) && pt_default_expr_type_from_op (node->info.expr.op) != DB_DEFAULT_NONE
      && !(node->info.expr.op == PT_UNIX_TIMESTAMP && node->info.expr.arg1 != NULL))
    {
      return node;
    }

  if (node->node_type == PT_EXPR)
    {
      args[0] = node->info.expr.arg1;
      args[1] = node->info.expr.arg2;
      args[2] = node->info.expr.arg3;
    }
  else if (node->node_type == PT_FUNCTION)
    {
      args[0] = node->info.function.arg_list;
    }

  for (i = 0; i < 3; i++)
    {
      for (arg = args[i]; arg != NULL; arg = arg->next)
	{
	  found = pt_find_legacy_default_function (arg);
	  if (found != NULL)
	    {
	      return found;
	    }
	}
    }

  return NULL;
}

/*
 * pt_fold_legacy_to_char_format () - fold the format of TO_CHAR over an argument-less legacy pseudo-column written
 *	without parentheses, as in TO_CHAR (SYS_DATE, 'YY' || 'YY'), so that it is the legacy form, as earlier versions
 *	took it; a format that does not fold is left as written
 *   return: NO_ERROR, or an error code (reported)
 *   parser(in): parser context
 *   node(in/out): the top-level node of the DEFAULT expression
 */
static int
pt_fold_legacy_to_char_format (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *format;

  if (node == NULL || !PT_IS_EXPR_NODE (node) || node->info.expr.op != PT_TO_CHAR || node->info.expr.paren_type != 0
      || !pt_is_argless_legacy_pseudo (node->info.expr.arg1))
    {
      return NO_ERROR;
    }

  format = node->info.expr.arg2;
  if (format == NULL || format->node_type == PT_VALUE || pt_find_not_value_expr_form (format) != NULL
      || pt_find_legacy_default_function (format) != NULL)
    {
      return NO_ERROR;
    }

  /* typed on a copy, so that a format that does not fold reaches the checks below untyped */
  format = pt_semantic_type (parser, parser_copy_tree (parser, format), NULL);
  if (format == NULL || pt_has_error (parser))
    {
      parser_free_tree (parser, format);
      return ER_FAILED;
    }

  if (format->node_type != PT_VALUE)
    {
      parser_free_tree (parser, format);
      return NO_ERROR;
    }

  /* stored and shown as the literal: the text of the format could hold a function an expression DEFAULT refuses */
  format->expr_before_const_folding = NULL;
  format->info.value.text = NULL;
  parser_free_tree (parser, node->info.expr.arg2);
  node->info.expr.arg2 = format;
  return NO_ERROR;
}

/*
 * pt_evaluate_default_once () - evaluate a typed DEFAULT expression that folding left, and put its value in its place
 *   return: the value node, or NULL on an error (reported)
 *   parser(in): parser context
 *   data_default(in/out): the DEFAULT clause
 *
 * This is before the execution fetches the statement clock, so an expression that reads the clock has it fetched
 * here.
 */
static PT_NODE *
pt_evaluate_default_once (PARSER_CONTEXT * parser, PT_NODE * data_default)
{
  PT_NODE *default_value = data_default->info.data_default.default_value;
  PT_NODE *result;
  DB_VALUE value;

  if ((pt_get_expr_tree_si_requirement (default_value) & PT_SI_SYS_DATETIME) != 0
      && db_ensure_server_info (parser, SI_SYS_DATETIME) != NO_ERROR)
    {
      PT_ERRORc (parser, default_value, er_msg ());
      return NULL;
    }

  db_make_null (&value);
  pt_evaluate_tree (parser, default_value, &value, 1);
  if (pt_has_error (parser))
    {
      PT_ERRORmf (parser, default_value, MSGCAT_SET_PARSER_RUNTIME, MSGCAT_RUNTIME__CAN_NOT_EVALUATE,
		  pt_short_print (parser, default_value));
      db_value_clear (&value);
      return NULL;
    }

  result = pt_dbval_to_value (parser, &value);
  db_value_clear (&value);
  if (result == NULL)
    {
      PT_ERRORm (parser, data_default, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return NULL;
    }

  parser_free_tree (parser, default_value);
  data_default->info.data_default.default_value = result;
  return result;
}

/*
 * pt_bind_default_row_count () - parser_walk_tree post function: replace ROW_COUNT () in a DEFAULT written without
 *	parentheses with its current value
 *   return: the value node, or node itself if it is not ROW_COUNT () or on error
 *   parser(in): parser context
 *   node(in): a node of the DEFAULT expression
 *   arg(in): unused
 *   continue_walk(in/out): PT_STOP_WALK on error
 *
 * Constant folding leaves ROW_COUNT (), as each execution of a statement reads its own.  Such a DEFAULT stands for its
 * value when the DDL runs.
 */
static PT_NODE *
pt_bind_default_row_count (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *value_node;

  if (node == NULL || !PT_IS_EXPR_NODE_WITH_OPERATOR (node, PT_ROW_COUNT))
    {
      return node;
    }

  value_node = pt_make_integer_value (parser, pt_get_row_count ());
  if (value_node == NULL)
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  value_node->line_number = node->line_number;
  value_node->column_number = node->column_number;
  value_node->next = node->next;
  node->next = NULL;
  parser_free_tree (parser, node);

  return value_node;
}

/*
 * pt_bind_default_session_variable () - parser_walk_tree post function: replace a session variable read in a
 *	DEFAULT with its current value
 *   return: the value node, or node itself if it is not a session variable read or on error
 *   parser(in): parser context
 *   node(in): a node of the DEFAULT expression
 *   arg(in): unused
 *   continue_walk(in/out): PT_STOP_WALK on error
 *
 * A session variable belongs to the session that runs the DDL, so a DEFAULT takes its value when the DDL runs, as
 * earlier versions stored it.
 */
static PT_NODE *
pt_bind_default_session_variable (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  DB_VALUE *name;
  DB_VALUE value;
  PT_NODE *value_node;

  if (node == NULL || node->node_type != PT_EXPR || node->info.expr.op != PT_EVALUATE_VARIABLE)
    {
      return node;
    }

  assert (node->info.expr.arg1 != NULL && node->info.expr.arg1->node_type == PT_VALUE);
  name = pt_value_to_db (parser, node->info.expr.arg1);
  if (name == NULL)
    {
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  db_make_null (&value);
  if (db_get_variable (name, &value) != NO_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      PT_ERRORc (parser, node, er_msg ());
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  value_node = pt_dbval_to_value (parser, &value);
  pr_clear_value (&value);
  if (value_node == NULL)
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  value_node->line_number = node->line_number;
  value_node->column_number = node->column_number;
  value_node->next = node->next;
  node->next = NULL;
  parser_free_tree (parser, node);

  return value_node;
}

/*
 * pt_check_data_default () - checks data_default for semantic errors
 *
 * result	    	 : modified data_default
 * parser(in)	    	 : parser context
 * data_default_list(in) : data default node
 * owner(in)		 : what the DEFAULT is written for.  The column DEFAULT rules do not apply to a class attribute.
 *			   A stored procedure parameter follows them.
 */
static PT_NODE *
pt_check_data_default (PARSER_CONTEXT * parser, PT_NODE * data_default_list, PT_DEFAULT_OWNER owner)
{
  PT_NODE *result;
  PT_NODE *default_value;
  PT_NODE *save_next;
  PT_NODE *node_ptr;
  PT_NODE *data_default;
  PT_NODE *prev;
  bool has_query;
  PT_VOLATILITY expr_vol;
  char *edl_text;
  PT_NODE *unclassified_node;
  bool column_rules;
  bool unparenthesized;
  bool bare_value;
  int held_do_not_fold;

  if (pt_has_error (parser))
    {
      /* do nothing */
      return data_default_list;
    }

  if (data_default_list == NULL || data_default_list->node_type != PT_DATA_DEFAULT)
    {
      /* do nothing */
      return data_default_list;
    }

  prev = NULL;
  has_query = false;
  for (data_default = data_default_list; data_default; data_default = data_default->next)
    {
      save_next = data_default->next;
      data_default->next = NULL;
      unclassified_node = NULL;
      held_do_not_fold = -1;

      default_value = data_default->info.data_default.default_value;

      (void) parser_walk_tree (parser, default_value, pt_find_query, &has_query, NULL, NULL);
      if (has_query)
	{
	  PT_ERRORm (parser, default_value, MSGCAT_SET_PARSER_SEMANTIC,
		     MSGCAT_SEMANTIC_SUBQUERY_NOT_ALLOWED_IN_DEFAULT_CLAUSE);
	  /* skip other checks */
	  goto end;
	}

      /* LEVEL and the like have no value outside a hierarchical query */
      node_ptr = NULL;
      (void) parser_walk_tree (parser, default_value, pt_find_hierarchical_op, &node_ptr, NULL, NULL);
      if (node_ptr != NULL)
	{
	  PT_ERRORmf (parser, node_ptr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DEFAULT_EXPR_NOT_ALLOWED,
		      pt_show_binopcode (node_ptr->info.expr.op));
	  goto end;
	}

      /* The column DEFAULT rules -- the bare-expression rule and the Stored DEFAULT Forms classification -- apply
       * to a column DEFAULT written in the statement: not to a SHARED value or the DEFAULT of a class attribute,
       * both evaluated once at DDL time, and not to the copy of a stored DEFAULT (CREATE VIEW), which arrives with
       * its text and volatility set. */
      expr_vol = data_default->info.data_default.expr_volatility;
      edl_text = data_default->info.data_default.expr_text;
      column_rules = (data_default->info.data_default.shared == PT_DEFAULT && owner != PT_DEFAULT_OF_CLASS_ATTRIBUTE
		      && expr_vol == PT_VOLATILITY_UNSET);

      /* a session variable stands for its value when the DDL runs: bare or in parentheses, it is a literal from
       * here on */
      if (column_rules)
	{
	  data_default->info.data_default.is_session_variable =
	    PT_IS_EXPR_NODE_WITH_OPERATOR (default_value, PT_EVALUATE_VARIABLE);
	  default_value = parser_walk_tree (parser, default_value, NULL, NULL, pt_bind_default_session_variable, NULL);
	  data_default->info.data_default.default_value = default_value;
	  if (pt_has_error (parser) || pt_fold_legacy_to_char_format (parser, default_value) != NO_ERROR)
	    {
	      goto end;
	    }
	}

      /* An expression written without parentheses, other than a legacy DEFAULT function on its own or a signed
       * numeric literal, stands for its value when the DDL runs, whatever its operators, as earlier versions stored
       * it: it is folded or evaluated once here, and neither its text nor its volatility is kept.  An expression to
       * evaluate at each INSERT or call is written in parentheses, and follows the column rules. */
      unparenthesized = (default_value != NULL && PT_IS_EXPR_NODE (default_value)
			 && default_value->info.expr.paren_type == 0);
      bare_value = (column_rules && unparenthesized && !pt_is_bare_legacy_default_form (default_value)
		    && !pt_is_signed_numeric_literal (default_value));
      if (bare_value)
	{
	  node_ptr = pt_find_not_value_expr_form (default_value);
	  if (node_ptr != NULL)
	    {
	      PT_ERRORmf (parser, node_ptr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DEFAULT_EXPR_NOT_ALLOWED,
			  pt_default_expr_unclassified_name (parser, node_ptr));
	      goto end;
	    }

	  /* a function a legacy DEFAULT evaluates at each INSERT would be fixed here, as in UUID(1+3) or SYS_DATE + 1:
	   * refused, as earlier versions did, so that the parentheses say which is meant */
	  node_ptr = pt_find_legacy_default_function (default_value);
	  if (node_ptr != NULL)
	    {
	      PT_ERRORmf (parser, node_ptr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DEFAULT_REQUIRES_PARENS,
			  pt_default_expr_unclassified_name (parser, node_ptr));
	      goto end;
	    }

	  default_value = parser_walk_tree (parser, default_value, NULL, NULL, pt_bind_default_row_count, NULL);
	  data_default->info.data_default.default_value = default_value;
	  if (pt_has_error (parser))
	    {
	      goto end;
	    }
	  column_rules = false;
	}

      /* An expression DEFAULT (not a plain literal): every operator and function in it must be allowed in a
       * DEFAULT, which is decided by code before type checking, where constant folding has not dissolved any of
       * them into a literal.  Its normalized source text is captured BEFORE folding too, because pt_semantic_type
       * folds an Immutable expression down to a single literal. */
      if (column_rules && default_value != NULL
	  && (PT_IS_EXPR_NODE (default_value) || default_value->node_type == PT_FUNCTION)
	  && !pt_is_signed_numeric_literal (default_value))
	{
	  PT_NODE *not_allowed = pt_find_default_not_allowed (default_value);

	  if (not_allowed != NULL)
	    {
	      /* held back or forbidden: rejected alike, so that an unclassified DEFAULT expression does not
	       * silently freeze to a DDL-time constant */
	      PT_ERRORmf (parser, not_allowed, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DEFAULT_EXPR_NOT_ALLOWED,
			  pt_default_expr_unclassified_name (parser, not_allowed));
	      goto end;
	    }

	  /* a parameter DEFAULT is shown as it was written: a bare legacy form without the parentheses */
	  edl_text = pt_default_expr_normalized_text (parser, default_value,
						      !(owner == PT_DEFAULT_OF_SP_PARAM && unparenthesized));

	  /* the persisted text surfaces through catalog columns declared as
	   * VARCHAR (DB_MAX_DEFAULT_EXPR_LENGTH); a longer one would be
	   * silently truncated there, so reject it up front (the same
	   * policy PL/CSQL applies to its parameter defaults).
	   * NOTE: catalog_class.c appends " ON UPDATE <expr>" (at most ~28 characters,
	   * ON UPDATE stays a pseudo-column enum) to the same cell, so a text within
	   * the limit can still lose that suffix to the catalog truncation. */
	  if (edl_text != NULL && strlen (edl_text) > DB_MAX_DEFAULT_EXPR_LENGTH)
	    {
	      PT_ERRORmf (parser, default_value, MSGCAT_SET_PARSER_SEMANTIC,
			  MSGCAT_SEMANTIC_SP_PARAM_DEFAULT_STR_TOO_BIG, DB_MAX_DEFAULT_EXPR_LENGTH);
	      goto end;
	    }

	  /* the DDL checks the type of the expression against the column, and a folded NULL carries none: hold
	   * the root back from the folding pass, record its type once typed, then fold it below (a root the
	   * grammar keeps from folding, such as UUID (), stays so).  Folding never reads the statement clock,
	   * which is fetched only when the DDL executes: an operator that reads it has no constant operand or is
	   * kept from folding */
	  held_do_not_fold = default_value->flag.do_not_fold;
	  default_value->flag.do_not_fold = 1;
	}

      result = pt_semantic_type (parser, data_default, NULL);
      if (result != NULL)
	{
	  /* change data_default */
	  if (prev)
	    {
	      prev->next = result;
	    }
	  else
	    {
	      data_default_list = result;
	    }
	  data_default = result;

	  default_value = data_default->info.data_default.default_value;
	  if (bare_value && PT_IS_EXPR_NODE (default_value) && default_value->info.expr.op == PT_TO_CHAR)
	    {
	      /* TO_CHAR over an argument that did not fold, as in TO_CHAR (DRANDOM ()): refused, as earlier versions
	       * did, rather than fixed to one value */
	      node_ptr = (PT_IS_EXPR_NODE (default_value->info.expr.arg1) ? default_value->info.expr.arg1
			  : PT_IS_EXPR_NODE (default_value->info.expr.arg2) ? default_value->info.expr.arg2 : NULL);
	      if (node_ptr != NULL)
		{
		  PT_ERRORmf (parser, node_ptr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DEFAULT_REQUIRES_PARENS,
			      pt_default_expr_unclassified_name (parser, node_ptr));
		  goto end;
		}
	    }
	  if (bare_value && default_value->node_type != PT_VALUE)
	    {
	      /* constant folding left it: evaluate it once */
	      default_value = pt_evaluate_default_once (parser, data_default);
	      if (default_value == NULL)
		{
		  goto end;
		}
	    }
	  if (held_do_not_fold >= 0)
	    {
	      data_default->info.data_default.expr_type = default_value->type_enum;
	      default_value->flag.do_not_fold = held_do_not_fold;
	      if (held_do_not_fold == 0)
		{
		  default_value = pt_fold_const_node (parser, default_value, NULL);
		  data_default->info.data_default.default_value = default_value;
		  if (default_value == NULL || pt_has_error (parser))
		    {
		      goto end;
		    }
		}

	      /* type checking stamped each node with the volatility of its matched overload.  What survived folding
	       * decides: a STABLE operator over constant arguments (TO_CHAR (123)) folds to a literal and is kept as
	       * an Expression-Derived Literal */
	      expr_vol = pt_get_expr_tree_volatility (default_value, &unclassified_node);
	      if (expr_vol == PT_VOLATILITY_UNSET)
		{
		  /* allowed in a DEFAULT but without a volatility: a classification the completeness gate refuses */
		  assert (false);
		  PT_ERRORmf (parser, default_value, MSGCAT_SET_PARSER_SEMANTIC,
			      MSGCAT_SEMANTIC_DEFAULT_EXPR_NOT_ALLOWED,
			      pt_default_expr_unclassified_name (parser, unclassified_node != NULL
								 ? unclassified_node : default_value));
		  goto end;
		}

	      if (expr_vol == PT_VOLATILITY_IMMUTABLE && default_value->node_type != PT_VALUE)
		{
		  /* folding keeps a CAST the user wrote, a COLLATE included, for its collation and its truncation:
		   * evaluate the typed expression once instead, as a SELECT of it would */
		  default_value = pt_evaluate_default_once (parser, data_default);
		  if (default_value == NULL)
		    {
		      goto end;
		    }
		}
	    }

	  /* Record the original text and volatility so storage and DDL execution
	   * derive the stored forms from them.  An IMMUTABLE expression counts
	   * only if it actually folded to a single literal (Expression-Derived
	   * Literal); a residual (STABLE or VOLATILE) keeps its expression. */
	  if (PT_VOLATILITY_IS_RESIDUAL (expr_vol)
	      || (expr_vol == PT_VOLATILITY_IMMUTABLE && default_value != NULL && default_value->node_type == PT_VALUE))
	    {
	      data_default->info.data_default.expr_text = edl_text;
	      data_default->info.data_default.expr_volatility = expr_vol;
	    }
	}
      else
	{
	  /* an error has occurred, skip other checks */
	  goto end;
	}

      node_ptr = NULL;
      parser_walk_tree (parser, default_value, pt_find_aggregate_function, &node_ptr, NULL, NULL);
      if (node_ptr != NULL)
	{
	  PT_ERRORmf (parser,
		      node_ptr,
		      MSGCAT_SET_PARSER_SEMANTIC,
		      MSGCAT_SEMANTIC_DEFAULT_EXPR_NOT_ALLOWED,
		      fcode_get_lowercase_name (node_ptr->info.function.function_type));
	  goto end;
	}

      node_ptr = NULL;
      parser_walk_tree (parser, default_value, pt_find_method_call, &node_ptr, NULL, NULL);
      if (node_ptr != NULL)
	{
	  PT_ERRORmf (parser,
		      node_ptr,
		      MSGCAT_SET_PARSER_SEMANTIC,
		      MSGCAT_SEMANTIC_DEFAULT_EXPR_NOT_ALLOWED, parser_print_tree (parser, default_value));
	  goto end;
	}

      node_ptr = NULL;
      parser_walk_tree (parser, default_value, pt_find_invalid_uuid_version, &node_ptr, NULL, NULL);
      if (node_ptr != NULL)
	{
	  PT_ERRORm (parser, node_ptr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UUID_INVALID_ARG);
	  goto end;
	}

    end:
      data_default->next = save_next;
      prev = data_default;
    }

  return data_default_list;
}

/*
 * pt_attr_check_default_cs_coll () - checks attribute's collation and
 *			  codeset. If necessary, they are replaced with the
 *			  ones passed as arguments.
 *
 * parser(in): parser context
 * attr(in/out) : data default node
 * default_cs(in): codeset of the attribute's class, or override value
 *		   if special value = -1 is given, then charset implied by
 *		   default_coll argument is used
 * default_coll(in): collation of the attribute's class, or override value
 */
int
pt_attr_check_default_cs_coll (PARSER_CONTEXT * parser, PT_NODE * attr, int default_cs, int default_coll)
{
  int attr_cs;
  int attr_coll;
  LANG_COLLATION *lc;
  int err = NO_ERROR;

  assert (default_coll >= 0);

  if (attr->data_type == NULL)
    {
      /* A view column derived from a NULL literal or a NULL-typed expression (e.g. "select null m",
       * "select concat (null, null) m") is typed VARCHAR without a data type node. Leave it as is: the default domain
       * is used, the same as when the view is first created. */
      return NO_ERROR;
    }

  attr_cs = attr->data_type->info.data_type.units;
  attr_coll = attr->data_type->info.data_type.collation_id;

  if (attr->data_type->info.data_type.has_cs_spec)
    {
      if (attr->data_type->info.data_type.has_coll_spec == false)
	{
	  /* use binary collation of attribute's charset specifier */
	  attr_coll = LANG_GET_BINARY_COLLATION (attr_cs);
	}
    }
  else if (attr->data_type->info.data_type.has_coll_spec)
    {
      lc = lang_get_collation (attr_coll);
      assert (lc != NULL);
      attr_cs = lc->codeset;
    }
  else
    {
      /* attribute does not have a codeset or collation spec; use defaults */
      attr_coll = default_coll;
      if (default_cs == -1)
	{
	  lc = lang_get_collation (default_coll);
	  assert (lc != NULL);
	  attr_cs = lc->codeset;
	}
      else
	{
	  attr_cs = default_cs;
	}
    }

  if (attr->type_enum == PT_TYPE_ENUMERATION && attr->data_type != NULL)
    {
      /* coerce each element of enum to actual attribute codeset */
      PT_NODE *elem = NULL;

      elem = attr->data_type->info.data_type.enumeration;
      while (elem != NULL)
	{
	  assert (elem->node_type == PT_VALUE);
	  assert (PT_HAS_COLLATION (elem->type_enum));

	  if ((elem->data_type != NULL && elem->data_type->info.data_type.units != attr_cs)
	      || (elem->data_type == NULL && attr_cs != LANG_SYS_CODESET))
	    {
	      PT_NODE *dt;

	      if (elem->data_type != NULL)
		{
		  dt = parser_copy_tree (parser, elem->data_type);
		}
	      else
		{
		  dt = parser_new_node (parser, PT_DATA_TYPE);
		  dt->type_enum = elem->type_enum;
		  dt->info.data_type.precision = DB_DEFAULT_PRECISION;
		}
	      dt->info.data_type.collation_id = attr_coll;
	      dt->info.data_type.units = attr_cs;

	      if (attr_cs == INTL_CODESET_RAW_BYTES)
		{
		  /* conversion from multi-byte to binary must keep text */
		  if (elem->info.value.data_value.str != NULL)
		    {
		      dt->info.data_type.precision = elem->info.value.data_value.str->length;
		    }
		  else if (elem->info.value.db_value_is_initialized)
		    {
		      dt->info.data_type.precision = db_get_string_size (&(elem->info.value.db_value));
		    }
		}

	      err = pt_coerce_value (parser, elem, elem, elem->type_enum, dt);
	      if (err != NO_ERROR)
		{
		  return err;
		}

	      parser_free_tree (parser, dt);
	    }
	  elem = elem->next;
	}
    }

  attr->data_type->info.data_type.units = attr_cs;
  attr->data_type->info.data_type.collation_id = attr_coll;

  return err;
}

/*
 * pt_find_method_call () - search for a method call
 *
 * result	  : parser tree node
 * parser(in)	  : parser
 * tree(in)	  : parser tree node
 * arg(in/out)	  : true, if the stored procedure is found
 * continue_walk  : Continue walk.
 */
static PT_NODE *
pt_find_method_call (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  PT_NODE **sp = (PT_NODE **) arg;

  if (tree == NULL)
    {
      *continue_walk = PT_STOP_WALK;
    }

  if (tree->node_type == PT_METHOD_CALL || (tree->node_type == PT_FUNCTION && tree->info.function.function_type == PT_GENERIC)	/* not resolved yet */
    )
    {
      *sp = tree;
      *continue_walk = PT_STOP_WALK;
    }

  return tree;
}

/*
 * pt_find_invalid_uuid_version () - search for a UUID call whose version is a numeric literal other than 0, 4 and 7
 *
 * result	  : parser tree node
 * parser(in)	  : parser
 * tree(in)	  : parser tree node
 * arg(in/out)	  : the UUID call found
 * continue_walk  : Continue walk.
 *
 * Note: a version computed by an expression is checked when it is evaluated.
 */
static PT_NODE *
pt_find_invalid_uuid_version (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  PT_NODE **uuid = (PT_NODE **) arg;
  PT_NODE *version;
  DB_VALUE *literal;
  DB_VALUE int_version;
  bool valid;

  if (tree->node_type != PT_EXPR || tree->info.expr.op != PT_UUID || tree->info.expr.arg1 == NULL)
    {
      return tree;
    }

  /* type checking may have wrapped the literal in a cast to INTEGER */
  version = tree->info.expr.arg1;
  if (version->node_type == PT_EXPR && version->info.expr.op == PT_CAST && version->info.expr.arg1 != NULL)
    {
      version = version->info.expr.arg1;
    }
  if (version->node_type != PT_VALUE || !PT_IS_NUMERIC_TYPE (version->type_enum))
    {
      return tree;
    }
  literal = pt_value_to_db (parser, version);
  if (literal == NULL)
    {
      return tree;
    }

  db_make_null (&int_version);
  valid = (tp_value_coerce (literal, &int_version, &tp_Integer_domain) == DOMAIN_COMPATIBLE
	   && (db_get_int (&int_version) == 0 || db_get_int (&int_version) == 4 || db_get_int (&int_version) == 7));
  pr_clear_value (&int_version);

  if (!valid)
    {
      *uuid = tree;
      *continue_walk = PT_STOP_WALK;
    }

  return tree;
}

/*
 * pt_find_hierarchical_op () - search for an operator that only a hierarchical query can evaluate
 *
 * result	  : parser tree node
 * parser(in)	  : parser
 * tree(in)	  : parser tree node
 * arg(in/out)	  : the operator node found, if any
 * continue_walk  : Continue walk.
 */
static PT_NODE *
pt_find_hierarchical_op (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  PT_NODE **found = (PT_NODE **) arg;

  if (PT_IS_EXPR_NODE (tree) && PT_REQUIRES_HIERARCHICAL_QUERY (tree->info.expr.op))
    {
      *found = tree;
      *continue_walk = PT_STOP_WALK;
    }

  return tree;
}

/*
 * pt_find_query () - search for a query
 *
 * result	  : parser tree node
 * parser(in)	  : parser
 * tree(in)	  : parser tree node
 * arg(in/out)	  : true, if the query is found
 * continue_walk  : Continue walk.
 */
static PT_NODE *
pt_find_query (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *has_query = (bool *) arg;
  assert (has_query != NULL);

  if (PT_IS_QUERY (tree))
    {
      *has_query = true;
      *continue_walk = PT_STOP_WALK;
    }

  return tree;
}


/*
 * pt_find_aggregate_function () - check if current expression contains an
 *				    aggregate function
 *
 * result	  :
 * parser(in)	  :
 * tree(in)	  :
 * arg(in)	  : will point to an aggregate function if any is found
 * continue_walk  :
 */
static PT_NODE *
pt_find_aggregate_function (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  PT_NODE **agg_function = (PT_NODE **) arg;

  if (tree == NULL || (!PT_IS_EXPR_NODE (tree) && !PT_IS_FUNCTION (tree)))
    {
      /* not under this node, but the nodes after it are still searched */
      *continue_walk = PT_LIST_WALK;
    }

  if (pt_is_aggregate_function (parser, tree))
    {
      *agg_function = tree;
      *continue_walk = PT_STOP_WALK;
    }

  return tree;
}

/*
 * pt_find_aggregate_analytic_pre ()
 *                 - check if current expression contains an aggregate or
 *                   analytic function
 *
 * result         :
 * parser(in)     :
 * tree(in)       :
 * arg(in)        : will point to the function if any is found
 * continue_walk  :
 */
static PT_NODE *
pt_find_aggregate_analytic_pre (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  PT_NODE **function = (PT_NODE **) arg;

  if (*continue_walk == PT_STOP_WALK)
    {
      return tree;
    }

  assert (*function == NULL);

  if (tree && PT_IS_QUERY_NODE_TYPE (tree->node_type))
    {
      PT_NODE *find = NULL;

      /* For sub-queries, searching is limited to range of WHERE clause */
      find = pt_find_aggregate_analytic_in_where (parser, tree);
      if (find)
	{
	  *function = find;
	}

      /*
       * Don't search children nodes of this query node, since
       * pt_find_aggregate_analytic_in_where already did it.
       * The nodes after it (the next arguments of a function, the next items of a list) are still searched
       * unless one was found here.
       */
      *continue_walk = (find != NULL) ? PT_STOP_WALK : PT_LIST_WALK;
    }
  else if (PT_IS_FUNCTION (tree))
    {
      if (pt_is_aggregate_function (parser, tree) || pt_is_analytic_function (parser, tree))
	{
	  *function = tree;
	  *continue_walk = PT_STOP_WALK;
	}
    }

  return tree;
}

/*
 * pt_find_aggregate_analytic_post ()
 *
 * result         :
 * parser(in)     :
 * tree(in)       :
 * arg(in)        :
 * continue_walk  :
 */
static PT_NODE *
pt_find_aggregate_analytic_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  PT_NODE **function = (PT_NODE **) arg;

  if (tree && PT_IS_QUERY_NODE_TYPE (tree->node_type) && *function == NULL)
    {
      /* Need to search the rest part of tree */
      *continue_walk = PT_CONTINUE_WALK;
    }
  return tree;
}

/*
 * pt_find_aggregate_analytic_in_where ()
 *                 - find an aggregate or analytic function in where clause
 *
 * result         : point to the found function if any; NULL otherwise
 * parser(in)     :
 * node(in)       :
 * continue_walk  :
 *
 * [Note]
 * This function will search whether an aggregate or analytic function exists
 * in WHERE clause of below statements:
 *     INSERT, UPDATE, DO, SET, DELETE, SELECT, UNION, DIFFERENCE, INTERSECTION, and
 *     MERGE.
 * It stops searching when meets the first aggregate or analytic function.
 *
 * 1) For below node types, searching is limited to child node who containing
 *    SET clause:
 *     PT_UPDATE
 *    WHERE clause:
 *     PT_DO, PT_DELETE, PT_SET_SESSION_VARIABLES, PT_SELECT, PT_UPDATE
 *
 * 2) For below node types, searching is executed on its args:
 *     PT_UNION, PT_DIFFERENCE, PT_INTERSECTION
 *
 * 3) For below node types, searching is executed on its all nested nodes:
 *     PT_FUNCTION, PT_EXPR, PT_MERGE, PT_INSERT
 */
static PT_NODE *
pt_find_aggregate_analytic_in_where (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *find = NULL;

  if (node == NULL)
    {
      return NULL;
    }

  switch (node->node_type)
    {
    case PT_DO:
      find = pt_find_aggregate_analytic_in_where (parser, node->info.do_.expr);
      break;

    case PT_SET_SESSION_VARIABLES:
      find = pt_find_aggregate_analytic_in_where (parser, node->info.set_variables.assignments);
      break;

    case PT_DELETE:
      find = pt_find_aggregate_analytic_in_where (parser, node->info.delete_.search_cond);
      break;

    case PT_SELECT:
      find = pt_find_aggregate_analytic_in_where (parser, node->info.query.q.select.where);
      break;

    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      /* search in args recursively */
      find = pt_find_aggregate_analytic_in_where (parser, node->info.query.q.union_.arg1);
      if (find)
	{
	  break;
	}

      find = pt_find_aggregate_analytic_in_where (parser, node->info.query.q.union_.arg2);
      break;

    case PT_FUNCTION:
      if (pt_is_aggregate_function (parser, node) || pt_is_analytic_function (parser, node))
	{
	  find = node;
	  break;
	}
      [[fallthrough]];

    case PT_EXPR:
    case PT_MERGE:
    case PT_INSERT:
      /* walk tree to search */
      (void) parser_walk_tree (parser, node, pt_find_aggregate_analytic_pre, &find, pt_find_aggregate_analytic_post,
			       &find);
      break;

    case PT_UPDATE:
      /* For UPDATE JOIN statements, aggregate functions or analytic functions cannot be used
       * in the SET and WHERE clauses.  Aggregate functions cannot be used in the UPDATE statement,
       * even if it is not an UPDATE JOIN statement.  Whether aggregate functions are used is checked
       * in the pt_semantic_check_local function.
       */
      if (node->info.update.spec->next != NULL)
	{
	  find = pt_find_aggregate_analytic_in_where (parser, node->info.update.assignment);
	  if (find != NULL)
	    {
	      break;
	    }

	  find = pt_find_aggregate_analytic_in_where (parser, node->info.update.search_cond);
	}
      break;

    default:
      /* for the rest node types, no need to search */
      break;
    }

  return find;
}

/*
 * pt_check_attribute_domain () - enforce composition hierarchy restrictions
 *      on a given list of attribute type definitions
 *   return:  none
 *   parser(in): the parser context
 *   attr_defs(in): a list of PT_ATTR_DEF nodes
 *   class_type(in): class, vclass, or proxy
 *   self(in): name of new class (for create case) or NULL (for alter case)
 *   reuse_oid(in): whether the class being created or altered is marked as
 *                  reusable OID (non-referable)
 *   stmt(in): current statement
 *
 * Note :
 * - enforce the composition hierarchy rules:
 *     1. enforce the (temporary?) restriction that no proxy may have an
 *        attribute whose type is heterogeneous set/multiset/sequence of
 *        some object and something else (homogeneous sets/sequences are OK)
 *     2. no attribute may have a domain of set(vclass), multiset(vclass)
 *        or sequence(vclass).
 *     3. an attribute of a class may NOT have a domain of a vclass or a proxy
 *        but may still have a domain of another class
 *     4. an attribute of a vclass may have a domain of a vclass or class
 *     5. an attribute of a proxy may have a domain of another proxy but not
 *        a class or vclass.
 *     6. an attribute cannot have a reusable OID class (a non-referable
 *        class) as a domain, neither directly nor as the domain of a set
 * - 'create class c (a c)' is not an error but a feature.
 */

static void
pt_check_attribute_domain (PARSER_CONTEXT * parser, PT_NODE * attr_defs, PT_MISC_TYPE class_type, const char *self,
			   const bool reuse_oid, PT_NODE * stmt)
{
  PT_NODE *def, *att, *dtyp, *sdtyp;
  DB_OBJECT *cls;
  const char *att_nam, *typ_nam, *styp_nam;

  for (def = attr_defs; def != NULL && def->node_type == PT_ATTR_DEF; def = def->next)
    {
      att = def->info.attr_def.attr_name;
      att_nam = att->info.name.original;

      /* if it is an auto_increment column, check its domain */
      if (def->info.attr_def.auto_increment != NULL)
	{
	  dtyp = def->data_type;
	  switch (def->type_enum)
	    {
	    case PT_TYPE_INTEGER:
	    case PT_TYPE_BIGINT:
	    case PT_TYPE_SMALLINT:
	      break;

	    case PT_TYPE_NUMERIC:
	      if (dtyp->info.data_type.dec_precision != 0)
		{
		  PT_ERRORmf (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_AUTO_INCREMENT_DOMAIN,
			      att_nam);
		}
	      break;

	    default:
	      PT_ERRORmf (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_AUTO_INCREMENT_DOMAIN,
			  att_nam);
	    }
	}

      /* we don't allow sets/multisets/sequences of vclasses or reusable OID classes */
      if (pt_is_set_type (def))
	{
	  for (dtyp = def->data_type; dtyp != NULL; dtyp = dtyp->next)
	    {
	      if ((dtyp->type_enum == PT_TYPE_OBJECT) && (sdtyp = dtyp->info.data_type.entity)
		  && (sdtyp->node_type == PT_NAME) && (styp_nam = sdtyp->info.name.original))
		{
		  cls = db_find_class (styp_nam);
		  if (cls != NULL)
		    {
		      if (db_is_vclass (cls) > 0)
			{
			  PT_ERRORm (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_WANT_NO_VOBJ_IN_SETS);
			  break;
			}
		      if (sm_is_reuse_oid_class (cls))
			{
			  PT_ERRORmf (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NON_REFERABLE_VIOLATION,
				      styp_nam);
			  break;
			}
		    }
		  else if (self != NULL && intl_identifier_casecmp (self, styp_nam) == 0)
		    {
		      if (reuse_oid)
			{
			  PT_ERRORmf (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NON_REFERABLE_VIOLATION,
				      styp_nam);
			  break;
			}
		    }
		}
	    }
	}

      if (def->type_enum == PT_TYPE_OBJECT && def->data_type && def->data_type->node_type == PT_DATA_TYPE
	  && (dtyp = def->data_type->info.data_type.entity) != NULL && dtyp->node_type == PT_NAME
	  && (typ_nam = dtyp->info.name.original) != NULL)
	{
	  /* typ_nam must be a class in the database */
	  cls = db_find_class (typ_nam);
	  if (!cls)
	    {
	      if (self != NULL && intl_identifier_casecmp (self, typ_nam) == 0)
		{
		  if (reuse_oid)
		    {
		      PT_ERRORmf (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NON_REFERABLE_VIOLATION,
				  typ_nam);
		    }
		}
	      else
		{
		  PT_ERRORmf (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_DEFINED, typ_nam);
		}
	    }
	  else
	    {
	      /* if dtyp is 'user.class' then check that 'user' owns 'class' */
	      dtyp->info.name.db_object = cls;
	      pt_check_user_owns_class (parser, dtyp);
	      if (sm_is_reuse_oid_class (cls))
		{
		  PT_ERRORmf (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NON_REFERABLE_VIOLATION,
			      typ_nam);
		}

	      switch (class_type)
		{
		case PT_CLASS:
		  /* an attribute of a class must be of type class */
		  if (db_is_vclass (cls) > 0)
		    {
		      PT_ERRORmf (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CAN_NOT_BE_VCLASS, att_nam);
		    }
		  break;
		case PT_VCLASS:
		  /* an attribute of a vclass must be of type vclass or class */
		  break;
		default:
		  break;
		}
	    }
	}

      if (def->type_enum == PT_TYPE_ENUMERATION)
	{
	  (void) pt_check_enum_data_type (parser, def->data_type);
	}

#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
      /* if a defined attr is TEXT, rewrite the definition */
      if (def->info.attr_def.attr_type == PT_NORMAL && PT_NAME_INFO_IS_FLAGED (att, PT_NAME_INFO_EXTERNAL))
	{
	  if ((class_type != PT_CLASS) || (def->info.attr_def.data_default != NULL)
	      || (def->info.attr_def.constrain_not_null == 1))
	    {
	      /* prevent vclass definition or set default */
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_REGU_NOT_IMPLEMENTED, 1, rel_major_release_string ());
	      PT_ERROR (parser, stmt, er_msg ());
	      return;
	    }
	  if (stmt->node_type == PT_CREATE_ENTITY)
	    {
	      stmt->info.create_entity.internal_stmts =
		pt_append_statements_on_add_attribute (parser, stmt->info.create_entity.internal_stmts, stmt, self,
						       att_nam, def);
	      if (stmt->info.create_entity.internal_stmts == NULL)
		{
		  return;
		}
	    }
	  else if (stmt->node_type == PT_ALTER)
	    {
	      PT_NODE *entity_nam;
	      const char *cls_nam;

	      entity_nam = stmt->info.alter.entity_name;
	      cls_nam = entity_nam->info.name.original;
	      stmt->info.alter.internal_stmts =
		pt_append_statements_on_add_attribute (parser, stmt->info.alter.internal_stmts, stmt, cls_nam, att_nam,
						       def);
	      if (stmt->info.alter.internal_stmts == NULL)
		{
		  return;
		}
	    }
	}
#endif /* ENABLE_UNUSED_FUNCTION */
    }
}

/*
 * pt_check_mutable_attributes () - assert that a given list of attributes are
 *                                  indigenous to a given class
 *   return:  none
 *   parser(in): the parser context
 *   cls(in): a class object
 *   attr_defs(in): a list of attribute type definitions
 */

static void
pt_check_mutable_attributes (PARSER_CONTEXT * parser, DB_OBJECT * cls, PT_NODE * attr_defs)
{
  PT_NODE *def, *att;
  const char *att_nam, *cls_nam;
  DB_ATTRIBUTE *db_att;
  DB_OBJECT *super;

  assert (parser != NULL);

  if (!cls || (cls_nam = db_get_class_name (cls)) == NULL)
    {
      return;
    }

  for (def = attr_defs; def != NULL && def->node_type == PT_ATTR_DEF; def = def->next)
    {
      att = def->info.attr_def.attr_name;
      att_nam = att->info.name.original;
      db_att = db_get_attribute_force (cls, att_nam);
      if (!db_att)
	{
	  PT_ERRORmf2 (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_ATTRIBUTE_OF, att_nam, cls_nam);
	}
      else
	{
	  super = db_attribute_class (db_att);
	  if (super != cls)
	    PT_ERRORmf2 (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_HEIR_CANT_CHANGE_IT, att_nam,
			 db_get_class_name (super));
	}
    }
}

/*
 * pt_ddl_has_host_var () - CBRD-27763: whether a DDL statement has a host variable itself: parser->host_var_count counts
 *   those of every statement of the text
 *   return: true if the statement has a host variable
 *   parser(in): parser context used to derive the statement
 *   stmt(in): a DDL statement, before any check that may put the value of a host variable in it
 */
static bool
pt_ddl_has_host_var (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  int num_markers = 0;

  if (parser->host_var_count > 0)
    {
      (void) parser_walk_tree (parser, stmt, pt_count_input_markers, &num_markers, NULL, NULL);
    }
  return num_markers > 0;
}

/*
 * pt_report_no_memory () - a lookup of a synonym or a class failed just now: a lack of memory is an error of the statement
 *   return: none
 *   parser(in): the parser context
 *   node(in): the statement
 */
static void
pt_report_no_memory (PARSER_CONTEXT * parser, PT_NODE * node)
{
  if (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      PT_ERRORc (parser, node, er_msg ());
    }
}

/*
 * pt_check_alter () -  semantic check an alter statement
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   alter(in): an alter statement
 *   has_host_var(in): the statement has a host variable (pt_ddl_has_host_var)
 */
static void
pt_check_alter (PARSER_CONTEXT * parser, PT_NODE * alter, bool has_host_var)
{
  DB_OBJECT *db, *super;
  PT_ALTER_CODE code;
  PT_MISC_TYPE type;
  PT_NODE *name, *sup, *att, *qry, *attr;
  const char *cls_nam, *sup_nam, *att_nam;
  DB_ATTRIBUTE *db_att;
  DB_METHOD *db_mthd;
  int is_meta;
  int is_partitioned = 0, ss_partition, trigger_involved = 0;
  char keyattr[DB_MAX_IDENTIFIER_LENGTH + 1];
#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
  DB_OBJECT *dom_cls;
  char *drop_name_list = NULL;
#endif /* ENABLE_UNUSED_FUNCTION */
  bool reuse_oid = false;
  int collation_id = -1;
  bool for_update;

  /* look up the class */
  name = alter->info.alter.entity_name;
  cls_nam = name->info.name.original;

  if (alter->info.alter.code == PT_CHANGE_ATTR || alter->info.alter.code == PT_ADD_INDEX_CLAUSE)
    {
      for_update = false;
    }
  else
    {
      for_update = true;
    }

  /* We cannot change the schema of a class by using synonym names. */
  if (db_find_synonym (cls_nam) != NULL)
    {
      PT_ERRORmf (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_DOES_NOT_EXIST, cls_nam);
      return;
    }
  else
    {
      ASSERT_ERROR ();

      if (er_errid () == ER_SYNONYM_NOT_EXIST)
	{
	  er_clear ();
	}
      else
	{
	  pt_report_no_memory (parser, alter);
	  return;
	}
    }

  db = pt_find_class (parser, name, for_update);
  if (!db)
    {
      PT_ERRORmf (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_DOES_NOT_EXIST, cls_nam);
      return;
    }

  if (sm_get_class_collation (db, &collation_id) != NO_ERROR)
    {
      PT_ERROR (parser, alter, er_msg ());
      return;
    }

  reuse_oid = sm_is_reuse_oid_class (db);

  /* attach object */
  name->info.name.db_object = db;
  pt_check_user_owns_class (parser, name);

  /* check that class type is what it's supposed to be */
  if (alter->info.alter.entity_type == PT_MISC_DUMMY)
    {
      alter->info.alter.entity_type = pt_get_class_type (parser, db);
    }
  else
    {
      type = alter->info.alter.entity_type;
      if ((type == PT_CLASS && db_is_class (db) <= 0) || (type == PT_VCLASS && db_is_vclass (db) <= 0))
	{
	  PT_ERRORmf2 (parser, alter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_A, cls_nam,
		       pt_show_misc_type (type));
	  return;
	}
    }

  type = alter->info.alter.entity_type;
  if (do_is_partitioned_subclass (&is_partitioned, cls_nam, keyattr))
    {
      PT_ERRORmf (parser, alter->info.alter.entity_name, MSGCAT_SET_PARSER_SEMANTIC,
		  MSGCAT_SEMANTIC_INVALID_PARTITION_REQUEST, cls_nam);
      return;
    }

  code = alter->info.alter.code;
  switch (code)
    {
    case PT_ADD_ATTR_MTHD:
      if (type == PT_VCLASS)
	{
	  for (attr = alter->info.alter.alter_clause.attr_mthd.attr_def_list; attr; attr = attr->next)
	    {
	      if (attr->info.attr_def.auto_increment != NULL)
		{
		  PT_ERRORm (parser, alter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_VCLASS_ATT_CANT_BE_AUTOINC);
		  return;
		}
	      if (attr->info.attr_def.attr_invisible != PT_ATTR_INVISIBLE_UNSET)
		{
		  /* attempt to set visibility in vclass */
		  PT_ERRORm (parser, alter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_VCLASS_ATT_CANT_SET_VISIBILITY);
		  return;
		}
	    }
	}

      for (attr = alter->info.alter.alter_clause.attr_mthd.attr_def_list; attr; attr = attr->next)
	{
	  if (PT_HAS_COLLATION (attr->type_enum) && attr->node_type == PT_ATTR_DEF)
	    {
	      if (pt_attr_check_default_cs_coll (parser, attr, -1, collation_id) != NO_ERROR)
		{
		  return;
		}
	    }
	}

      pt_check_attribute_domain (parser, alter->info.alter.alter_clause.attr_mthd.attr_def_list, type, NULL, reuse_oid,
				 alter);
      for (attr = alter->info.alter.alter_clause.attr_mthd.attr_def_list; attr; attr = attr->next)
	{
	  attr->info.attr_def.data_default =
	    pt_check_data_default (parser, attr->info.attr_def.data_default, PT_ATTR_DEFAULT_OWNER (attr));
	}
      break;

    case PT_ALTER_DEFAULT:
      for (attr = alter->info.alter.alter_clause.ch_attr_def.attr_name_list; attr; attr = attr->next)
	{
	  att_nam = attr->info.name.original;
	  is_meta = (attr->info.name.meta_class == PT_META_ATTR);
	  db_att =
	    (DB_ATTRIBUTE *) (is_meta ? db_get_class_attribute (db, att_nam) : db_get_attribute_force (db, att_nam));
	  if (db_att != NULL && (db_att->auto_increment != NULL || db_att->header.name_space == ID_SHARED_ATTRIBUTE))
	    {
	      PT_ERRORm (parser, alter, MSGCAT_SET_PARSER_SEMANTIC,
			 MSGCAT_SEMANTIC_INVALID_AUTO_INCREMENT_ON_DEFAULT_SHARED);
	      return;
	    }
	}
      attr = alter->info.alter.alter_clause.ch_attr_def.attr_name_list;
      alter->info.alter.alter_clause.ch_attr_def.data_default_list =
	pt_check_data_default (parser, alter->info.alter.alter_clause.ch_attr_def.data_default_list,
			       (attr != NULL && attr->info.name.meta_class == PT_META_ATTR
				? PT_DEFAULT_OF_CLASS_ATTRIBUTE : PT_DEFAULT_OF_COLUMN));

      [[fallthrough]];

    case PT_MODIFY_DEFAULT:
      pt_resolve_default_external (parser, alter);
      break;

    case PT_CHANGE_ATTR:
      {
	PT_NODE *const att_def = alter->info.alter.alter_clause.attr_mthd.attr_def_list;

	if (att_def->next != NULL || att_def->node_type != PT_ATTR_DEF)
	  {
	    assert (false);
	    break;
	  }

	if (alter->info.alter.entity_type != PT_CLASS)
	  {
	    PT_ERRORm (parser, alter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ALTER_CHANGE_ONLY_TABLE);
	    break;
	  }

	for (attr = alter->info.alter.alter_clause.attr_mthd.attr_def_list; attr; attr = attr->next)
	  {
	    if (PT_HAS_COLLATION (attr->type_enum) && attr->node_type == PT_ATTR_DEF)
	      {
		if (pt_attr_check_default_cs_coll (parser, attr, -1, collation_id) != NO_ERROR)
		  {
		    return;
		  }
	      }
	  }

	pt_check_attribute_domain (parser, att_def, type, NULL, reuse_oid, alter);
	for (attr = alter->info.alter.alter_clause.attr_mthd.attr_def_list; attr; attr = attr->next)
	  {
	    attr->info.attr_def.data_default =
	      pt_check_data_default (parser, attr->info.attr_def.data_default, PT_ATTR_DEFAULT_OWNER (attr));
	  }
      }
      break;

    case PT_MODIFY_ATTR_MTHD:
      pt_check_attribute_domain (parser, alter->info.alter.alter_clause.attr_mthd.attr_def_list, type, NULL, reuse_oid,
				 alter);
      pt_check_mutable_attributes (parser, db, alter->info.alter.alter_clause.attr_mthd.attr_def_list);
      for (attr = alter->info.alter.alter_clause.attr_mthd.attr_def_list; attr; attr = attr->next)
	{
	  attr->info.attr_def.data_default =
	    pt_check_data_default (parser, attr->info.attr_def.data_default, PT_ATTR_DEFAULT_OWNER (attr));
	}
      break;

    case PT_RENAME_ATTR_MTHD:
      if (is_partitioned && keyattr[0] && (alter->info.alter.alter_clause.rename.element_type == PT_ATTRIBUTE))
	{
	  if (!strncmp (alter->info.alter.alter_clause.rename.old_name->info.name.original, keyattr,
			DB_MAX_IDENTIFIER_LENGTH))
	    {
	      PT_ERRORmf (parser, alter->info.alter.alter_clause.rename.old_name, MSGCAT_SET_PARSER_SEMANTIC,
			  MSGCAT_SEMANTIC_PARTITION_KEY_COLUMN, keyattr);
	    }
	}
      break;

    case PT_DROP_ATTR_MTHD:
      for (att = alter->info.alter.alter_clause.attr_mthd.attr_mthd_name_list; att != NULL && att->node_type == PT_NAME;
	   att = att->next)
	{
	  att_nam = att->info.name.original;
	  is_meta = (att->info.name.meta_class == PT_META_ATTR);
	  db_att =
	    (DB_ATTRIBUTE *) (is_meta ? db_get_class_attribute (db, att_nam) : db_get_attribute_force (db, att_nam));
	  if (db_att)
	    {
	      /* an inherited attribute can not be dropped by the heir */
	      super = (DB_OBJECT *) db_attribute_class (db_att);
	      if (super != db)
		{
		  PT_ERRORmf2 (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_HEIR_CANT_CHANGE_IT, att_nam,
			       db_get_class_name (super));
		}
	      if (is_partitioned && keyattr[0])
		{
		  if (!strncmp (att_nam, keyattr, DB_MAX_IDENTIFIER_LENGTH))
		    {
		      PT_ERRORmf (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_PARTITION_KEY_COLUMN,
				  att_nam);
		    }
		}

#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
	      /* if it is TEXT typed attr, collect name of the domain class */
	      if (sm_has_text_domain (db_att, 0))
		{
		  dom_cls = (DB_OBJECT *) db_domain_class (db_attribute_domain (db_att));
		  if (drop_name_list != NULL)
		    {
		      drop_name_list = pt_append_string (parser, drop_name_list, ",");
		    }
		  drop_name_list = pt_append_string (parser, drop_name_list, db_get_class_name (dom_cls));
		}
#endif /* ENABLE_UNUSED_FUNCTION */

	    }
	  else
	    {
	      /* perhaps it's a method */
	      db_mthd = (DB_METHOD *) (is_meta ? db_get_class_method (db, att_nam) : db_get_method (db, att_nam));
	      if (!db_mthd)
		{
		  if (!is_meta)
		    {
		      PT_ERRORmf2 (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_METHOD_OR_ATTR, att_nam,
				   cls_nam);
		    }
		  else
		    {
		      PT_ERRORmf2 (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_CLASS_ATTR_MTHD,
				   att_nam, cls_nam);
		    }
		}
	    }
	}

#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
      /* create internal statements to drop the TEXT saving classes */
      if (drop_name_list)
	{
	  if ((alter->info.alter.internal_stmts =
	       pt_append_statements_on_drop_attributes (parser, alter->info.alter.internal_stmts,
							drop_name_list)) == NULL)
	    {
	      PT_ERRORm (parser, alter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	      return;
	    }
	}
#endif /* ENABLE_UNUSED_FUNCTION */
      break;

    case PT_APPLY_PARTITION:
    case PT_REMOVE_PARTITION:
    case PT_ANALYZE_PARTITION:
    case PT_DROP_PARTITION:
    case PT_ADD_PARTITION:
    case PT_ADD_HASHPARTITION:
    case PT_REORG_PARTITION:
    case PT_COALESCE_PARTITION:
    case PT_PROMOTE_PARTITION:
      if (sm_class_has_triggers (db, &trigger_involved, TR_EVENT_ALL) == NO_ERROR)
	{
	  if (trigger_involved)
	    {
	      PT_ERRORmf (parser, alter->info.alter.entity_name, MSGCAT_SET_PARSER_SEMANTIC,
			  MSGCAT_SEMANTIC_CANT_PARTITION_MNG_TRIGGERS, cls_nam);
	      break;
	    }
	}

      if (code == PT_APPLY_PARTITION)
	{
	  if (is_partitioned)
	    {
	      PT_ERRORmf (parser, alter->info.alter.entity_name, MSGCAT_SET_PARSER_SEMANTIC,
			  MSGCAT_SEMANTIC_ALREADY_PARTITIONED_CLASS, cls_nam);
	      break;
	    }
	  if (alter->info.alter.alter_clause.partition.info)
	    {
	      pt_check_partitions (parser, alter, db, has_host_var);
	    }
	}
      else
	{
	  if (!is_partitioned)
	    {
	      PT_ERRORmf (parser, alter->info.alter.entity_name, MSGCAT_SET_PARSER_SEMANTIC,
			  MSGCAT_SEMANTIC_IS_NOT_PARTITIONED_CLASS, cls_nam);
	      break;
	    }
	  if (code != PT_REMOVE_PARTITION)
	    {
	      pt_check_alter_partition (parser, alter, db, has_host_var);
	    }
	}
      break;

    case PT_ADD_QUERY:
    case PT_MODIFY_QUERY:
      if (type != PT_CLASS && (qry = alter->info.alter.alter_clause.query.query) != NULL)
	{
	  MOP me = NULL;
	  MOP owner = NULL;
	  bool change_owner_flag = false;
	  PT_NODE *const save_next = qry->next;
	  PT_NODE *checked = NULL;

	  if (db_client_type_is_loaddb ())
	    {
	      const char *user_name = pt_get_qualifier_name (parser, alter->info.alter.entity_name);
	      if (user_name != NULL)
		{
		  me = db_get_user ();
		  owner = au_find_user (user_name);
		  if (owner != NULL && !ws_is_same_object (owner, me))
		    {
		      /* set user to owner to translate query specification. */
		      AU_SET_USER (owner);
		      change_owner_flag = true;
		    }
		}
	    }

	  (void) pt_validate_query_spec (parser, qry, db, &checked);
	  if (checked != NULL)
	    {
	      /* the checks can leave another node in place of the query and free the query, as a set operation whose
	       * operands are all empty folds into one of them: the statement takes that node, as ALTER VIEW ... AS does
	       * (pt_check_create_view ()). Left with the freed node, do_alter () got no query, so ADD QUERY added none
	       * and CHANGE QUERY failed (CBRD-28385). On an error too: a check that fails after the fold leaves the
	       * statement on the node in place, not the freed one (CBRD-28746); the error stays in the parser */
	      checked->next = save_next;
	      alter->info.alter.alter_clause.query.query = checked;
	    }

	  if (change_owner_flag)
	    {
	      /* restore user */
	      AU_SET_USER (me);
	    }
	}
      [[fallthrough]];

    case PT_DROP_QUERY:
      if (type == PT_CLASS)
	{
	  PT_ERRORmf (parser, alter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_HAVE_NO_QUERY_SPEC, cls_nam);
	}
      break;

    case PT_RESET_QUERY:
      if (type == PT_CLASS)
	{
	  /* only allow views, not classes here */
	  PT_ERRORmf (parser, alter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_HAVE_NO_QUERY_SPEC, cls_nam);
	}
      else if (db_get_subclasses (db) != NULL || db_get_superclasses (db) != NULL)
	{
	  /* disallow resetting query for views that have children or parents */
	  PT_ERRORmf (parser, alter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ALTER_VIEW_IN_HIERARCHY, cls_nam);
	}
      else if ((qry = alter->info.alter.alter_clause.query.query) == NULL)
	{
	  break;
	}
      else
	{
	  pt_check_create_view (parser, alter);
	}
      break;

    case PT_ADD_SUPCLASS:
    case PT_DROP_SUPCLASS:
      for (sup = alter->info.alter.super.sup_class_list; sup != NULL; sup = sup->next)
	{
	  sup_nam = sup->info.name.original;
	  super = pt_find_class (parser, sup, true);
	  if (super == NULL)
	    {
	      PT_ERRORmf (parser, alter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_DOES_NOT_EXIST, sup_nam);
	      break;
	    }
	  if (sm_partitioned_class_type (super, &ss_partition, NULL, NULL) != NO_ERROR)
	    {
	      PT_ERROR (parser, alter, er_msg ());
	      break;
	    }
	  if (ss_partition == DB_PARTITION_CLASS)
	    {
	      PT_ERRORm (parser, alter, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_REQUEST);
	      break;
	    }
	  if (code == PT_ADD_SUPCLASS)
	    {
#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
	      if (sm_has_text_domain (db_get_attributes (super), 1))
		{
		  /* prevent to define it as a superclass */
		  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_REGU_NOT_IMPLEMENTED, 1, rel_major_release_string ());
		  PT_ERROR (parser, alter, er_msg ());
		  break;
		}
#endif /* ENABLE_UNUSED_FUNCTION */
	    }
	  sup->info.name.db_object = super;
	  pt_check_user_owns_class (parser, sup);
	  if (code == PT_DROP_SUPCLASS)
	    {
	      if (db_is_superclass (super, db) <= 0)
		{
		  PT_ERRORmf2 (parser, sup, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_SUPERCLASS_OF, sup_nam,
			       cls_nam);
		}
	    }
	  else			/* PT_ADD_SUPCLASS */
	    {
	      switch (type)
		{
		case PT_CLASS:
		  if (db_is_class (super) <= 0)
		    {
		      PT_ERRORmf2 (parser, sup, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NONCLASS_PARENT, cls_nam,
				   sup_nam);
		    }
		  break;
		case PT_VCLASS:
		  if (db_is_vclass (super) <= 0)
		    {
		      PT_ERRORmf2 (parser, sup, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NONVCLASS_PARENT, cls_nam,
				   sup_nam);
		    }
		  break;
		default:
		  break;
		}

	      if (db_is_superclass (super, db))
		{
		  PT_ERRORmf2 (parser, sup, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ALREADY_SUPERCLASS, sup_nam,
			       cls_nam);
		}
	      if (db == super)
		{
		  PT_ERRORmf (parser, sup, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SUPERCLASS_CYCLE, sup_nam);
		}
	      if (db_is_subclass (super, db))
		{
		  PT_ERRORmf2 (parser, sup, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ALREADY_SUBCLASS, sup_nam,
			       cls_nam);
		}
	    }
	}
      break;
    case PT_CHANGE_OWNER:
      {
	const char *new_owner;
	MOP new_owner_mop = NULL;
	SM_CLASS *class_ = NULL;
	char new_cls_nam[DB_MAX_IDENTIFIER_LENGTH];
	new_cls_nam[0] = '\0';
	int error = NO_ERROR;

	new_owner = alter->info.alter.alter_clause.user.user_name->info.name.original;

	new_owner_mop = au_find_user (new_owner);
	if (new_owner_mop == NULL)
	  {
	    PT_ERRORmf (parser, name, MSGCAT_SET_ERROR, -(ER_AU_INVALID_USER), new_owner);
	    break;
	  }

	error = au_fetch_class_force (db, &class_, AU_FETCH_UPDATE);
	if (error != NO_ERROR)
	  {
	    ASSERT_ERROR_AND_SET (error);
	    break;
	  }

	/* To change the owner of a system class is not allowed. */
	if (sm_issystem (class_))
	  {
	    PT_ERRORmf (parser, name, MSGCAT_SET_ERROR, -(ER_AU_CANT_ALTER_OWNER_OF_SYSTEM_CLASS), "");
	    return;
	  }

	/* When changing to the same owner, a No-Operation is performed. */
	if (ws_is_same_object (class_->owner, new_owner_mop))
	  {
	    break;
	  }

	/* When changing the owner of a class, the synonym name cannot be changed to be the same as the class name. */
	snprintf (new_cls_nam, DB_MAX_IDENTIFIER_LENGTH, "%s.%s", new_owner, sm_remove_qualifier_name (cls_nam));

	if (db_find_synonym (new_cls_nam) != NULL)
	  {
	    PT_ERRORmf (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_ALREADY_EXIST, new_cls_nam);
	    break;
	  }
	else
	  {
	    ASSERT_ERROR ();

	    if (er_errid () == ER_SYNONYM_NOT_EXIST)
	      {
		er_clear ();
	      }
	    else
	      {
		pt_report_no_memory (parser, alter);
		break;
	      }
	  }

	/* When changing the owner of a class, the class name cannot be changed to be the same as the class name. */
	if (db_find_class (new_cls_nam) != NULL)
	  {
	    PT_ERRORmf (parser, name, MSGCAT_SET_ERROR, -(ER_LC_CLASSNAME_EXIST), new_cls_nam);
	    break;
	  }
	else
	  {
	    ASSERT_ERROR ();

	    if (er_errid () == ER_LC_UNKNOWN_CLASSNAME)
	      {
		er_clear ();
	      }
	    else
	      {
		break;
	      }
	  }
      }
      break;
    default:
      break;
    }
}

/*
 * attribute_name () -  return the name of this attribute
 *   return:  printable name of att
 *   parser(in): the parser context
 *   att(in): an attribute
 */
static const char *
attribute_name (PARSER_CONTEXT * parser, PT_NODE * att)
{
  if (!att)
    {
      return NULL;
    }

  if (att->node_type == PT_ATTR_DEF)
    {
      att = att->info.attr_def.attr_name;
    }

  if (att->node_type != PT_NAME)
    {
      return NULL;
    }

  return att->info.name.original;
}

/*
 * is_shared_attribute () -  is this a shared attribute?
 *   return:  nonzero if att is a shared attribute
 *   parser(in): the parser context
 *   att(in): an attribute
 */
static int
is_shared_attribute (PARSER_CONTEXT * parser, PT_NODE * att)
{
  if (!att)
    {
      return 0;
    }

  if (att->node_type == PT_ATTR_DEF)
    {
      if (att->info.attr_def.attr_type == PT_SHARED)
	{
	  return 1;
	}

      if (!(att = att->info.attr_def.attr_name))
	{
	  return 0;
	}
    }

  if (att->node_type != PT_NAME)
    {
      return 0;
    }

  return (att->info.name.meta_class == PT_SHARED);
}

/*
 * pt_find_partition_column_count_func () - find the number of the name node
 *					    which can be used as the partition
 *					    column
 *   return:
 *   func(in):
 *   name_node(in/out):
 */
static int
pt_find_partition_column_count_func (PT_NODE * func, PT_NODE ** name_node)
{
  int cnt = 0, ret;
  PT_NODE *f_arg;

  if (func == NULL)
    {
      return 0;
    }

  if (func->node_type != PT_FUNCTION)
    {
      return 0;
    }

  switch (func->info.function.function_type)
    {
    case F_INSERT_SUBSTRING:
    case F_ELT:
    case F_JSON_ARRAY:
    case F_JSON_ARRAY_APPEND:
    case F_JSON_ARRAY_INSERT:
    case F_JSON_CONTAINS:
    case F_JSON_CONTAINS_PATH:
    case F_JSON_DEPTH:
    case F_JSON_EXTRACT:
    case F_JSON_GET_ALL_PATHS:
    case F_JSON_KEYS:
    case F_JSON_INSERT:
    case F_JSON_LENGTH:
    case F_JSON_MERGE:
    case F_JSON_MERGE_PATCH:
    case F_JSON_OBJECT:
    case F_JSON_PRETTY:
    case F_JSON_QUOTE:
    case F_JSON_REMOVE:
    case F_JSON_REPLACE:
    case F_JSON_SEARCH:
    case F_JSON_SET:
    case F_JSON_TYPE:
    case F_JSON_UNQUOTE:
    case F_JSON_VALID:
      break;
    default:
      return 0;			/* unsupported function */
    }

  f_arg = func->info.function.arg_list;
  while (f_arg != NULL)
    {
      if (f_arg->node_type == PT_NAME)
	{
	  cnt++;
	  *name_node = f_arg;
	}
      else if (f_arg->node_type == PT_EXPR)
	{
	  ret = pt_find_partition_column_count (f_arg, name_node);
	  if (ret > 0)
	    {
	      cnt += ret;
	    }
	}
      f_arg = f_arg->next;
    }

  return cnt;
}

/*
 * pt_find_partition_column_count () - find the number of the name node which
 *                                     can be used as the partition column
 *   return:
 *   expr(in):
 *   name_node(in/out):
 */
static int
pt_find_partition_column_count (PT_NODE * expr, PT_NODE ** name_node)
{
  int cnt = 0, ret;

  if (expr == NULL)
    {
      return 0;
    }

  if (expr->node_type != PT_EXPR)
    {
      return 0;
    }

  switch (expr->info.expr.op)
    {
    case PT_FUNCTION_HOLDER:
      assert (expr->info.expr.arg1 != NULL);
      return pt_find_partition_column_count_func (expr->info.expr.arg1, name_node);
    case PT_PLUS:
    case PT_MINUS:
    case PT_TIMES:
    case PT_DIVIDE:
    case PT_UNARY_MINUS:
    case PT_BIT_NOT:
    case PT_BIT_AND:
    case PT_BIT_OR:
    case PT_BIT_XOR:
    case PT_BITSHIFT_LEFT:
    case PT_BITSHIFT_RIGHT:
    case PT_DIV:
    case PT_MOD:
    case PT_ACOS:
    case PT_ASIN:
    case PT_ATAN:
    case PT_ATAN2:
    case PT_COS:
    case PT_SIN:
    case PT_TAN:
    case PT_COT:
    case PT_DEGREES:
    case PT_RADIANS:
    case PT_PI:
    case PT_LN:
    case PT_LOG2:
    case PT_LOG10:
    case PT_FORMAT:
    case PT_DATE_FORMAT:
    case PT_STR_TO_DATE:
    case PT_CONCAT:
    case PT_CONCAT_WS:
    case PT_FIELD:
    case PT_LEFT:
    case PT_RIGHT:
    case PT_LOCATE:
    case PT_MID:
    case PT_STRCMP:
    case PT_REVERSE:
    case PT_BIT_COUNT:
    case PT_ADDDATE:
    case PT_DATE_ADD:
    case PT_SUBDATE:
    case PT_DATE_SUB:
    case PT_DATEF:
    case PT_TIMEF:
    case PT_DATEDIFF:
    case PT_TIMEDIFF:
    case PT_MODULUS:
    case PT_POSITION:
    case PT_FINDINSET:
    case PT_SUBSTRING:
    case PT_SUBSTRING_INDEX:
    case PT_OCTET_LENGTH:
    case PT_BIT_LENGTH:
    case PT_CHAR_LENGTH:
    case PT_LOWER:
    case PT_UPPER:
    case PT_HEX:
    case PT_ASCII:
    case PT_CONV:
    case PT_BIN:
    case PT_MD5:
    case PT_TO_BASE64:
    case PT_FROM_BASE64:
    case PT_TRIM:
    case PT_LTRIM:
    case PT_RTRIM:
    case PT_LIKE_LOWER_BOUND:
    case PT_LIKE_UPPER_BOUND:
    case PT_LPAD:
    case PT_RPAD:
    case PT_REPEAT:
    case PT_SPACE:
    case PT_REPLACE:
    case PT_TRANSLATE:
    case PT_ADD_MONTHS:
    case PT_LAST_DAY:
    case PT_MONTHS_BETWEEN:
    case PT_TO_DATE:
    case PT_TO_NUMBER:
    case PT_TO_TIME:
    case PT_TO_TIMESTAMP:
    case PT_TO_DATETIME:
    case PT_SCHEMA:
    case PT_DATABASE:
    case PT_VERSION:
    case PT_TIME_FORMAT:
    case PT_TIMESTAMP:
    case PT_YEARF:
    case PT_MONTHF:
    case PT_DAYF:
    case PT_DAYOFMONTH:
    case PT_HOURF:
    case PT_MINUTEF:
    case PT_SECONDF:
    case PT_QUARTERF:
    case PT_WEEKDAY:
    case PT_DAYOFWEEK:
    case PT_DAYOFYEAR:
    case PT_TODAYS:
    case PT_FROMDAYS:
    case PT_TIMETOSEC:
    case PT_SECTOTIME:
    case PT_WEEKF:
    case PT_MAKEDATE:
    case PT_MAKETIME:
    case PT_ADDTIME:
    case PT_UNIX_TIMESTAMP:
    case PT_FROM_UNIXTIME:
    case PT_EXTRACT:
    case PT_TO_CHAR:
    case PT_CAST:
    case PT_STRCAT:
    case PT_FLOOR:
    case PT_CEIL:
    case PT_POWER:
    case PT_ROUND:
    case PT_ABS:
    case PT_LOG:
    case PT_EXP:
    case PT_SQRT:
    case PT_TRUNC:
    case PT_BIT_TO_BFILE:
    case PT_BFILE_FROM_FILE:
    case PT_BFILE_LENGTH:
    case PT_BFILE_TO_BIT:
    case PT_CHAR_TO_BFILE:
    case PT_CHAR_TO_CFILE:
    case PT_CFILE_FROM_FILE:
    case PT_CFILE_LENGTH:
    case PT_CFILE_TO_CHAR:
    case PT_BIT_TO_BLOB:
    case PT_BLOB_FROM_FILE:
    case PT_BLOB_LENGTH:
    case PT_BLOB_TO_BIT:
    case PT_CHAR_TO_BLOB:
    case PT_CHAR_TO_CLOB:
    case PT_CLOB_FROM_FILE:
    case PT_CLOB_LENGTH:
    case PT_CLOB_TO_CHAR:
    case PT_BFILE_TO_BLOB:
    case PT_BLOB_TO_BFILE:
    case PT_CFILE_TO_CLOB:
    case PT_CLOB_TO_CFILE:
    case PT_TYPEOF:
    case PT_INET_ATON:
    case PT_INET_NTOA:
    case PT_DBTIMEZONE:
    case PT_SESSIONTIMEZONE:
    case PT_FROM_TZ:
    case PT_NEW_TIME:
    case PT_TO_DATETIME_TZ:
    case PT_TO_TIMESTAMP_TZ:
    case PT_CONV_TZ:
      break;
    default:
      return -1;		/* unsupported expression */
    }

  if (expr->info.expr.arg1 != NULL)
    {
      if (expr->info.expr.arg1->node_type == PT_NAME)
	{
	  *name_node = expr->info.expr.arg1;
	  cnt++;
	}
      else if (expr->info.expr.arg1->node_type == PT_VALUE)
	{
	  if (expr->info.expr.arg1->type_enum == PT_TYPE_NULL)
	    {
	      return -1;
	    }
	}
      else if (expr->info.expr.arg1->node_type == PT_EXPR)
	{
	  ret = pt_find_partition_column_count (expr->info.expr.arg1, name_node);
	  if (ret < 0)
	    {
	      return -1;
	    }
	  cnt += ret;
	}
    }

  if (expr->info.expr.arg2 != NULL)
    {
      if (expr->info.expr.arg2->node_type == PT_NAME)
	{
	  *name_node = expr->info.expr.arg2;
	  cnt++;
	}
      else if (expr->info.expr.arg2->node_type == PT_VALUE)
	{			/* except default NULL parameter */
	  if (expr->info.expr.arg2->type_enum == PT_TYPE_NULL
	      && ((expr->info.expr.arg2->line_number != expr->info.expr.arg3->line_number)
		  || (expr->info.expr.arg2->column_number != expr->info.expr.arg3->column_number)))
	    {
	      return -1;
	    }
	}
      else if (expr->info.expr.arg2->node_type == PT_EXPR)
	{
	  ret = pt_find_partition_column_count (expr->info.expr.arg2, name_node);
	  if (ret < 0)
	    {
	      return -1;
	    }
	  cnt += ret;
	}
    }

  if (expr->info.expr.arg3 != NULL)
    {
      if (expr->info.expr.arg3->node_type == PT_NAME)
	{
	  *name_node = expr->info.expr.arg3;
	  cnt++;
	}
      else if (expr->info.expr.arg3->node_type == PT_VALUE)
	{
	  if (expr->info.expr.arg3->type_enum == PT_TYPE_NULL)
	    {
	      return -1;
	    }
	}
      else if (expr->info.expr.arg3->node_type == PT_EXPR)
	{
	  ret = pt_find_partition_column_count (expr->info.expr.arg3, name_node);
	  if (ret < 0)
	    {
	      return -1;
	    }
	  cnt += ret;
	}
    }
  return cnt;
}

/*
 * pt_value_links_add () -
 *   return:
 *   parser(in):
 *   parts(in):
 *   val(in):
 *   ptl(in):
 */
static int
pt_value_links_add (PARSER_CONTEXT * parser, PT_NODE * parts, PT_NODE * val, PT_VALUE_LINKS * ptl)
{
  PT_VALUE_LINKS *vblk, *blks;

  vblk = (PT_VALUE_LINKS *) malloc (sizeof (PT_VALUE_LINKS));
  if (vblk == NULL)
    {
      PT_ERRORm (parser, val, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return ER_FAILED;
    }

  vblk->vallink = val;
  vblk->next = ptl->next;
  if (ptl->next == NULL)
    {				/* first item */
      ptl->next = vblk;
      return 0;
    }

  for (blks = ptl->next; blks; blks = blks->next)
    {
      if (val == NULL)
	{
	  if (blks->vallink == NULL)
	    {
	      /* MAXVALUE or NULL duplicate */
	      goto duplicate_error;
	    }
	}
      else if (blks->vallink != NULL)
	{
	  if (db_value_compare (pt_value_to_db (parser, val), pt_value_to_db (parser, blks->vallink)) == DB_EQ)
	    {
	      goto duplicate_error;
	    }
	}
    }

  ptl->next = vblk;

  return NO_ERROR;

duplicate_error:
  if (vblk != NULL)
    {
      free_and_init (vblk);
    }
  PT_ERRORmf (parser, val, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_PARTITION_DEF,
	      parts->info.parts.name->info.name.original);
  return ER_FAILED;
}

/*
 * pt_check_partition_values () - perform semantic check on partition
 *				  range/list specification
 *   return: error code or NO_ERROR
 *   parser(in)	      : parser context
 *   desired_type(in) : desired type for partition values
 *   data_type(in)    : data type for desired_type
 *   ptl(in)	      : values context
 *   parts (in)	      : node specifying one partition
 */
static int
pt_check_partition_values (PARSER_CONTEXT * parser, PT_TYPE_ENUM desired_type, PT_NODE * data_type,
			   PT_VALUE_LINKS * ptl, PT_NODE * parts)
{
  int error = NO_ERROR;
  PT_NODE *val = NULL;
  const char *value_text = NULL;

  if (parts->info.parts.values == NULL)
    {
      /* MAXVALUE specification */
      return pt_value_links_add (parser, parts, NULL, ptl);
    }

  for (val = parts->info.parts.values; val != NULL; val = val->next)
    {
      bool has_different_collation = false;
      bool has_different_codeset = false;

      if (val->node_type != PT_VALUE)
	{
	  /* Only values are allowed in partition LIST or RANGE specification. */
	  assert_release (val->node_type != PT_VALUE);
	  PT_ERROR (parser, val, er_msg ());
	  error = ER_FAILED;
	  break;
	}

      if (PT_HAS_COLLATION (val->type_enum) && data_type != NULL && PT_HAS_COLLATION (data_type->type_enum))
	{
	  if ((val->data_type != NULL && data_type->info.data_type.units != val->data_type->info.data_type.units)
	      || (val->data_type == NULL && data_type->info.data_type.units != LANG_SYS_CODESET))
	    {
	      has_different_codeset = true;
	    }

	  if ((val->data_type != NULL
	       && data_type->info.data_type.collation_id != val->data_type->info.data_type.collation_id)
	      || (val->data_type == NULL && data_type->info.data_type.collation_id != LANG_SYS_COLLATION))
	    {
	      has_different_collation = true;
	    }
	}

      if (has_different_codeset == true)
	{
	  int val_codeset;

	  val_codeset = (val->data_type != NULL) ? val->data_type->info.data_type.units : LANG_SYS_CODESET;

	  error = ER_FAILED;
	  PT_ERRORmf2 (parser, val, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_PARTITION_VAL_CODESET,
		       lang_charset_introducer ((INTL_CODESET) val_codeset),
		       lang_charset_introducer ((INTL_CODESET) data_type->info.data_type.units));
	  break;
	}

      if (val->type_enum != PT_TYPE_NULL && (val->type_enum != desired_type || has_different_collation == true))
	{
	  /* Coerce this value to the desired type. We have to preserve the original text of the value for replication
	   * reasons. The coercion below will either be successful or fail, but it should not alter the way in which
	   * the original statement is printed */
	  value_text = val->info.value.text;
	  val->info.value.text = NULL;
	  error = pt_coerce_value (parser, val, val, desired_type, data_type);
	  val->info.value.text = value_text;
	  if (error != NO_ERROR)
	    {
	      break;
	    }
	}

      /* add this value to the values list */
      if (val->type_enum == PT_TYPE_NULL)
	{
	  error = pt_value_links_add (parser, parts, NULL, ptl);
	}
      else
	{
	  error = pt_value_links_add (parser, parts, val, ptl);
	}

      if (error != NO_ERROR)
	{
	  break;
	}
    }

  return error;
}


/*
 * pt_check_partitions () - do semantic checks on a partition clause
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   stmt(in): a create class or alter class statement
 *   dbobj(in):
 *   has_host_var(in): the statement has a host variable (pt_ddl_has_host_var)
 *
 * Note :
 * check that
 * - stmt's expression have an attribute
 * - expression's attribute is not set nor object type
 * - partition type is equals to partition definitions
 * - partition max
 * - valid hash size
 */

static void
pt_check_partitions (PARSER_CONTEXT * parser, PT_NODE * stmt, MOP dbobj, bool has_host_var)
{
  PT_NODE *pinfo, *pcol, *attr, *pattr, *parts;
  int name_count, valchk, parts_cnt;
  PT_VALUE_LINKS vlinks = { NULL, NULL };
  PT_VALUE_LINKS *pvl, *delpvl;
  SEMANTIC_CHK_INFO sc_info = { NULL, NULL, 0, 0, 0, false, false, false };
  PT_NODE *expr_type;
  SM_CLASS *smclass;
  SM_ATTRIBUTE *smatt;
  bool chkflag = false;
  DB_QUERY_TYPE *query_columns = NULL, *column = NULL;
  int error = NO_ERROR;

  assert (parser != NULL);

  if (!stmt || (stmt->node_type != PT_CREATE_ENTITY && stmt->node_type != PT_ALTER))
    {
      return;
    }

  if (stmt->node_type == PT_CREATE_ENTITY)
    {
      pinfo = stmt->info.create_entity.partition_info;
    }
  else
    {
      pinfo = stmt->info.alter.alter_clause.partition.info;
    }

  if (pinfo == NULL || pinfo->node_type != PT_PARTITION || pinfo->info.partition.type > PT_PARTITION_LIST)
    {
      PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_DEFINITION);
      return;
    }

  if (has_host_var)
    {
      PT_ERRORm (parser, pinfo, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_HOSTVAR_IN_DDL);
      return;
    }

  pcol = pinfo->info.partition.expr;
  if (pcol->node_type != PT_NAME && pcol->node_type != PT_EXPR)
    {
      PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NO_PARTITION_COLUMN);
      return;
    }

  if (pcol->node_type == PT_EXPR)
    {
      name_count = pt_find_partition_column_count (pcol, &pcol);
      if (name_count < 0)
	{			/* NULL constant exist */
	  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_DEFINITION);
	  return;
	}
      else if (name_count == 0)
	{
	  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NO_PARTITION_COLUMN);
	  return;
	}
      else if (name_count > 1)
	{
	  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ONLYONE_PARTITION_COLUMN);
	  return;
	}
    }

  assert (pcol->node_type == PT_NAME);

  if (stmt->node_type == PT_CREATE_ENTITY)
    {
      for (attr = stmt->info.create_entity.attr_def_list, chkflag = false; attr && attr->node_type == PT_ATTR_DEF;
	   attr = attr->next)
	{
	  pattr = attr->info.attr_def.attr_name;
	  if (pattr == NULL)
	    {
	      continue;
	    }

	  if (!intl_identifier_casecmp (pcol->info.name.original, pattr->info.name.original))
	    {
	      if (attr->info.attr_def.attr_type != PT_NORMAL)
		{
		  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_COLUMN_TYPE);
		  return;
		}
	      pcol->type_enum = attr->type_enum;
	      if (attr->data_type != NULL)
		{
		  assert (pcol->data_type == NULL);
		  pcol->data_type = parser_copy_tree (parser, attr->data_type);
		}
	      else
		{
		  TP_DOMAIN *d;

		  d = pt_type_enum_to_db_domain (pcol->type_enum);
		  d = tp_domain_cache (d);
		  pcol->data_type = pt_domain_to_data_type (parser, d);
		}
	      pinfo->info.partition.keycol = parser_copy_tree (parser, pcol);
	      chkflag = true;
	      break;
	    }
	}

      /* check if partitioning is requested by a column in SELECT query */
      if (!chkflag && stmt->info.create_entity.create_select != NULL)
	{
	  int error = NO_ERROR;
	  PT_NODE *qry_select = stmt->info.create_entity.create_select;
	  /* get columns from SELECT result */

	  error = pt_get_select_query_columns (parser, qry_select, &query_columns);
	  if (error != NO_ERROR)
	    {
	      /* error message already set at the above compilation step */
	      return;
	    }

	  for (column = query_columns; column != NULL; column = db_query_format_next (column))
	    {
	      if (!intl_identifier_casecmp (column->original_name, pcol->info.name.original))
		{
		  pcol->type_enum = pt_db_to_type_enum (column->db_type);

		  assert (column->domain != NULL);
		  pcol->data_type = pt_domain_to_data_type (parser, column->domain);
		  pinfo->info.partition.keycol = parser_copy_tree (parser, pcol);
		  chkflag = true;
		  break;
		}
	    }
	  if (query_columns != NULL)
	    {
	      db_free_query_format (query_columns);
	      query_columns = NULL;
	    }
	  assert (NULL == query_columns);
	}

    }
  else
    {
      if (au_fetch_class (dbobj, &smclass, AU_FETCH_READ, AU_SELECT) == NO_ERROR)
	{
	  for (smatt = smclass->attributes; smatt != NULL; smatt = (SM_ATTRIBUTE *) smatt->header.next)
	    {
	      if (SM_COMPARE_NAMES (smatt->header.name, pcol->info.name.original) == 0)
		{
		  if (smatt->class_mop != stmt->info.alter.entity_name->info.name.db_object)
		    {
		      PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC,
				 MSGCAT_SEMANTIC_INVALID_PARTITION_INHERITED_ATTR);
		    }
		  pcol->type_enum = pt_db_to_type_enum (smatt->type->id);
		  assert (smatt->domain != NULL);
		  pcol->data_type = pt_domain_to_data_type (parser, smatt->domain);
		  pinfo->info.partition.keycol = parser_copy_tree (parser, pcol);
		  chkflag = true;
		  break;
		}
	    }
	}
    }

  if (chkflag)
    {
      switch (pcol->type_enum)
	{
	case PT_TYPE_INTEGER:
	case PT_TYPE_BIGINT:
	case PT_TYPE_SMALLINT:
	case PT_TYPE_DATE:
	case PT_TYPE_TIME:
	case PT_TYPE_TIMESTAMP:
	case PT_TYPE_TIMESTAMPTZ:
	case PT_TYPE_TIMESTAMPLTZ:
	case PT_TYPE_DATETIME:
	case PT_TYPE_DATETIMETZ:
	case PT_TYPE_DATETIMELTZ:
	case PT_TYPE_CHAR:
	case PT_TYPE_VARCHAR:
	  break;
	default:
	  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_COLUMN_TYPE);
	  return;
	}
    }
  else
    {
      bool found = false;

      if (stmt->node_type == PT_CREATE_ENTITY && stmt->info.create_entity.supclass_list)
	{
	  DB_OBJECT *sup_dbobj = stmt->info.create_entity.supclass_list->info.name.db_object;

	  if (au_fetch_class (sup_dbobj, &smclass, AU_FETCH_READ, AU_SELECT) == NO_ERROR)
	    {
	      for (smatt = smclass->attributes; smatt != NULL; smatt = (SM_ATTRIBUTE *) smatt->header.next)
		{
		  if (SM_COMPARE_NAMES (smatt->header.name, pcol->info.name.original) == 0)
		    {
		      PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC,
				 MSGCAT_SEMANTIC_INVALID_PARTITION_INHERITED_ATTR);
		      found = true;
		    }
		}
	    }
	}

      if (!found)
	{
	  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NO_PARTITION_COLUMN);
	}
    }

  pcol = pinfo->info.partition.expr;
  sc_info.top_node = pcol;
  sc_info.donot_fold = false;
  expr_type = pt_semantic_type (parser, pcol, &sc_info);
  if (expr_type)
    {
      switch (expr_type->type_enum)
	{
	case PT_TYPE_INTEGER:
	case PT_TYPE_BIGINT:
	case PT_TYPE_SMALLINT:
	case PT_TYPE_DATE:
	case PT_TYPE_TIME:
	case PT_TYPE_TIMESTAMP:
	case PT_TYPE_TIMESTAMPTZ:
	case PT_TYPE_TIMESTAMPLTZ:
	case PT_TYPE_DATETIME:
	case PT_TYPE_DATETIMETZ:
	case PT_TYPE_DATETIMELTZ:
	case PT_TYPE_CHAR:
	case PT_TYPE_VARCHAR:
	  break;
	default:
	  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_COLUMN_TYPE);
	  return;
	}
    }
  else
    {
      PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_DEFINITION);
      return;
    }

  if (pinfo->info.partition.type == PT_PARTITION_HASH)
    {
      PT_NODE *hashsize_nodep;

      hashsize_nodep = pinfo->info.partition.hashsize;
      if (hashsize_nodep == NULL || hashsize_nodep->type_enum != PT_TYPE_INTEGER
	  || hashsize_nodep->info.value.data_value.i < 1 || hashsize_nodep->info.value.data_value.i > MAX_PARTITIONS)
	{
	  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_SIZE);
	}
    }
  else
    {				/* RANGE or LIST */
      parts = pinfo->info.partition.parts;
      if (parts == NULL)
	{
	  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_DEFINITION);
	  return;
	}

      parts_cnt = 0;
      for (chkflag = false; parts && parts->node_type == PT_PARTS; parts = parts->next)
	{
	  PT_NODE *fpart;

	  if (parts->info.parts.type != pinfo->info.partition.type)
	    {
	      chkflag = true;
	      break;
	    }
	  if (parts->info.parts.values != NULL)
	    {
	      parts->info.parts.values =
		parser_walk_tree (parser, parts->info.parts.values, pt_check_and_replace_hostvar, &valchk, NULL, NULL);
	      if ((pinfo->info.partition.type == PT_PARTITION_RANGE)
		  && parts->info.parts.values->type_enum == PT_TYPE_NULL)
		{
		  PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CONSTANT_TYPE_MISMATCH,
			      parts->info.parts.name->info.name.original);

		  goto pvl_free_end;
		}
	    }

	  valchk = pt_check_partition_values (parser, expr_type->type_enum, expr_type->data_type, &vlinks, parts);
	  if (valchk != NO_ERROR)
	    {
	      goto pvl_free_end;
	    }

	  for (fpart = parts->next; fpart && fpart->node_type == PT_PARTS; fpart = fpart->next)
	    {
	      if (!intl_identifier_casecmp (parts->info.parts.name->info.name.original,
					    fpart->info.parts.name->info.name.original))
		{
		  PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_PARTITION_DEF,
			      fpart->info.parts.name->info.name.original);

		  goto pvl_free_end;
		}
	    }

	  /* check value increasing for range partition */
	  if (pinfo->info.partition.type == PT_PARTITION_RANGE)
	    {
	      error = pt_check_range_partition_strict_increasing (parser, stmt, parts, parts->next, NULL);
	      if (error != NO_ERROR)
		{
		  assert (pt_has_error (parser));

		  goto pvl_free_end;
		}
	    }

	  parts_cnt++;
	}

      if (parts_cnt > MAX_PARTITIONS)
	{
	  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_SIZE);
	}
      else if (chkflag)
	{
	  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_DEFINITION);
	}
    }

pvl_free_end:

  pvl = vlinks.next;
  while (pvl)
    {
      delpvl = pvl;
      pvl = pvl->next;
      free_and_init (delpvl);
    }
}

/*
 * partition_range_min_max () - find min/max value
 *   return:  0-process, 1-duplicate, -1-out of memory
 *   dest(in/out): min or max value
 *   inval(in): input value
 *   min_max(in): RANGE_MIN, RANGE_MAX
 *
 * Note :
 * check that
 * - stmt's expression have an attribute
 * - expression's attribute is not set nor object type
 * - partition type is equals to partition definitions
 * - partition max
 * - valid hash size
 */
static int
partition_range_min_max (DB_VALUE ** dest, DB_VALUE * inval, int min_max)
{
  int op, rst;
  DB_VALUE nullval;

  if (dest == NULL)
    {
      return 0;
    }

  if (inval == NULL)
    {
      db_make_null (&nullval);
      inval = &nullval;
    }

  if (DB_IS_NULL (inval))
    {				/* low or high infinite */
      if (*dest != NULL)
	{
	  if (DB_IS_NULL (*dest))
	    {
	      return 1;
	    }
	  pr_free_ext_value (*dest);
	}
      *dest = db_value_copy (inval);
      return (*dest != NULL) ? 0 : -1;
    }

  if (*dest == NULL)
    {
      *dest = db_value_copy (inval);
      return (*dest != NULL) ? 0 : -1;
    }
  else
    {
      if (DB_IS_NULL (*dest))
	{			/* low or high infinite */
	  if (DB_IS_NULL (inval))
	    {
	      return 1;
	    }
	  else
	    {
	      return 0;
	    }
	}
      op = (min_max == RANGE_MIN) ? DB_GT : DB_LT;
      rst = db_value_compare (*dest, inval);
      if (rst == op)
	{
	  pr_free_ext_value (*dest);
	  *dest = db_value_copy (inval);
	  return (*dest != NULL) ? 0 : -1;
	}
      else if (rst == DB_EQ)
	{
	  return 1;
	}
    }

  return 0;
}

/*
 * db_value_list_add () -
 *   return:
 *   ptail(out):
 *   val(in):
 */
static int
db_value_list_add (DB_VALUE_PLIST ** ptail, DB_VALUE * val)
{
  DB_VALUE_PLIST *tmp_vallist;
  DB_VALUE nullval, *chkval;

  if (ptail == NULL)
    {
      return -1;
    }

  if (val == NULL)
    {
      db_make_null (&nullval);
      chkval = &nullval;
    }
  else
    {
      chkval = val;
    }

  tmp_vallist = (DB_VALUE_PLIST *) malloc (sizeof (DB_VALUE_PLIST));
  if (tmp_vallist == NULL)
    {
      return -1;
    }

  if (*ptail == NULL)
    {
      *ptail = tmp_vallist;
    }
  else
    {
      (*ptail)->next = tmp_vallist;
      *ptail = tmp_vallist;
    }

  (*ptail)->next = NULL;
  (*ptail)->val = db_value_copy (chkval);

  return 0;
}

/*
 * db_value_list_find () -
 *   return:
 *   phead(in):
 *   val(in):
 */
static int
db_value_list_find (const DB_VALUE_PLIST * phead, const DB_VALUE * val)
{
  DB_VALUE_PLIST *tmp;
  DB_VALUE nullval, *chkval;

  if (phead == NULL)
    {
      return 0;
    }

  if (val == NULL)
    {
      db_make_null (&nullval);
      chkval = &nullval;
    }
  else
    {
      chkval = (DB_VALUE *) val;
    }

  for (tmp = (DB_VALUE_PLIST *) phead; tmp; tmp = tmp->next)
    {
      if ((DB_IS_NULL (tmp->val) && DB_IS_NULL (chkval)) || db_value_compare (tmp->val, chkval) == DB_EQ)
	{
	  return 1;
	}
    }

  return 0;
}

/*
 * db_value_list_finddel () -
 *   return:
 *   phead(in/out):
 *   val(in):
 */
static int
db_value_list_finddel (DB_VALUE_PLIST ** phead, DB_VALUE * val)
{
  DB_VALUE_PLIST *tmp, *pre = NULL;
  DB_VALUE nullval, *chkval;

  if (phead == NULL)
    {
      return 0;
    }

  if (val == NULL)
    {
      db_make_null (&nullval);
      chkval = &nullval;
    }
  else
    {
      chkval = val;
    }

  for (tmp = *phead; tmp; tmp = tmp->next)
    {
      if ((DB_IS_NULL (tmp->val) && DB_IS_NULL (chkval)) || db_value_compare (tmp->val, chkval) == DB_EQ)
	{
	  if (pre == NULL)
	    {
	      *phead = tmp->next;
	    }
	  else
	    {
	      pre->next = tmp->next;
	    }

	  pr_free_ext_value (tmp->val);
	  free_and_init (tmp);

	  return 1;
	}
      pre = tmp;
    }

  return 0;
}

/*
 * pt_check_alter_partition () - do semantic checks on a alter partition clause
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   stmt(in): a alter class statement
 *   dbobj(in):
 *   has_host_var(in): the statement has a host variable (pt_ddl_has_host_var)
 *
 * Note :
 * check that
 * - partition type is equals to original partition definitions
 * - partition min/max
 */

static void
pt_check_alter_partition (PARSER_CONTEXT * parser, PT_NODE * stmt, MOP dbobj, bool has_host_var)
{
  PT_NODE *name_list, *part_list;
  PT_NODE *names, *parts, *val, *next_parts;
  PT_ALTER_CODE cmd;
  SM_CLASS *smclass, *subcls;
  DB_OBJLIST *objs;
  int i, setsize;
  int orig_cnt = 0, name_cnt = 0, parts_cnt = 0, chkflag = 0;
  DB_VALUE *psize;
  char *class_name, *part_name;
  DB_VALUE minele, maxele, *minval = NULL, *maxval = NULL;
  DB_VALUE *parts_val, *partmin = NULL, *partmax = NULL;
  DB_VALUE null_val;
  DB_VALUE_PLIST *minmax_head = NULL, *minmax_tail = NULL;
  DB_VALUE_PLIST *outlist_head = NULL, *outlist_tail = NULL;
  DB_VALUE_PLIST *inlist_head = NULL, *inlist_tail = NULL;
  DB_VALUE_PLIST *min_list, *max_list;
  DB_VALUE_PLIST *p, *next;
  PT_NODE *column_dt = NULL;
  PARSER_CONTEXT *tmp_parser = NULL;
  PT_NODE **statements = NULL;
  const char *expr_sql = NULL;
  int error = NO_ERROR;

  assert (parser != NULL);

  if (stmt == NULL)
    {
      return;
    }

  db_make_null (&minele);
  db_make_null (&maxele);
  db_make_null (&null_val);

  class_name = (char *) stmt->info.alter.entity_name->info.name.original;
  cmd = stmt->info.alter.code;
  if (cmd == PT_DROP_PARTITION || cmd == PT_ANALYZE_PARTITION || cmd == PT_REORG_PARTITION
      || cmd == PT_PROMOTE_PARTITION)
    {
      name_list = stmt->info.alter.alter_clause.partition.name_list;
    }
  else
    {
      name_list = NULL;
    }

  if (has_host_var)
    {
      PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_HOSTVAR_IN_DDL);
      return;
    }

  if (cmd == PT_ADD_HASHPARTITION || cmd == PT_COALESCE_PARTITION)
    {
      psize = pt_value_to_db (parser, stmt->info.alter.alter_clause.partition.size);
    }
  else
    {
      psize = NULL;
    }

  if (cmd == PT_ADD_PARTITION || cmd == PT_REORG_PARTITION)
    {
      part_list = stmt->info.alter.alter_clause.partition.parts;
    }
  else
    {
      part_list = NULL;
    }

  switch (cmd)
    {				/* parameter check */
    case PT_DROP_PARTITION:	/* name_list */
    case PT_PROMOTE_PARTITION:
      if (name_list == NULL)
	{
	  chkflag = 1;
	}
      break;
    case PT_ANALYZE_PARTITION:	/* NULL = ALL */
      break;
    case PT_ADD_PARTITION:	/* parts */
      if (part_list == NULL)
	{
	  chkflag = 1;
	}
      break;
    case PT_ADD_HASHPARTITION:	/* psize */
    case PT_COALESCE_PARTITION:	/* psize */
      if (psize == NULL)
	{
	  chkflag = 1;
	}
      break;
    case PT_REORG_PARTITION:	/* name_list, parts */
      if (name_list == NULL || part_list == NULL)
	{
	  chkflag = 1;
	}
      break;
    default:
      chkflag = 1;
      break;
    }

  if (chkflag)
    {
      PT_ERRORmf (parser, stmt->info.alter.entity_name, MSGCAT_SET_PARSER_SEMANTIC,
		  MSGCAT_SEMANTIC_INVALID_PARTITION_REQUEST, class_name);
      return;
    }

  /* get partition information : count, name, type */
  if (au_fetch_class (dbobj, &smclass, AU_FETCH_READ, AU_SELECT) != NO_ERROR || smclass->partition == NULL)
    {
      PT_ERRORmf (parser, stmt->info.alter.entity_name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SELECT_AUTH_FAILURE,
		  class_name);
      return;
    }

  if (smclass->partition->partition_type != PT_PARTITION_HASH)
    {
      PT_NODE *select_list;

      tmp_parser = parser_create_parser ();
      if (tmp_parser == NULL)
	{
	  assert (er_errid () != NO_ERROR);

	  goto check_end;
	}

      /* get partition expr */
      expr_sql = smclass->partition->expr;

      /* compile the select statement and get the correct data_type */
      statements = parser_parse_string (tmp_parser, expr_sql);
      if (statements == NULL)
	{
	  if (er_errid () == NO_ERROR)
	    {
	      PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_INFO);
	    }

	  goto check_end;
	}

      statements[0] = pt_compile (tmp_parser, statements[0]);
      if (statements[0] == NULL)
	{
	  if (er_errid () == NO_ERROR)
	    {
	      PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_INFO);
	    }

	  goto check_end;
	}

      assert (statements[0]->node_type == PT_SELECT && statements[0]->info.query.q.select.list != NULL);

      select_list = statements[0]->info.query.q.select.list;
      if (select_list->data_type != NULL)
	{
	  column_dt = parser_copy_tree (parser, select_list->data_type);
	}
      else
	{
	  column_dt = pt_domain_to_data_type (parser,
					      tp_domain_resolve_default (pt_type_enum_to_db (select_list->type_enum)));
	}

      parser_free_parser (tmp_parser);
      tmp_parser = NULL;
    }

  chkflag = 0;
  switch (cmd)
    {				/* possible action check */
    case PT_DROP_PARTITION:	/* RANGE/LIST */
    case PT_ADD_PARTITION:
    case PT_REORG_PARTITION:
    case PT_PROMOTE_PARTITION:
      if (smclass->partition->partition_type == PT_PARTITION_HASH)
	{
	  chkflag = 1;
	}
      break;

    case PT_ANALYZE_PARTITION:	/* ALL */
      break;

    case PT_ADD_HASHPARTITION:	/* HASH */
    case PT_COALESCE_PARTITION:
      if (smclass->partition->partition_type != PT_PARTITION_HASH)
	{
	  chkflag = 1;
	}
      break;

    default:
      break;
    }

  if (chkflag)
    {
      PT_ERRORmf (parser, stmt->info.alter.entity_name, MSGCAT_SET_PARSER_SEMANTIC,
		  MSGCAT_SEMANTIC_INVALID_PARTITION_REQUEST, class_name);
      goto check_end;
    }

  db_make_null (&null_val);
  for (objs = smclass->users; objs; objs = objs->next)
    {
      if (au_fetch_class (objs->op, &subcls, AU_FETCH_READ, AU_SELECT) != NO_ERROR)
	{
	  PT_ERRORc (parser, stmt, er_msg ());
	  goto check_end;
	}

      if (!subcls->partition)
	{
	  continue;		/* not partitioned */
	}

      orig_cnt++;

      db_make_null (&minele);
      db_make_null (&maxele);

      if (psize == NULL)
	{			/* RANGE or LIST */
	  if (subcls->partition == NULL || subcls->partition->pname == NULL)
	    {
	      /* get partition type */
	      goto invalid_partition_info_fail;
	    }

	  if (smclass->partition->partition_type == DB_PARTITION_RANGE && cmd != PT_DROP_PARTITION
	      && cmd != PT_PROMOTE_PARTITION)
	    {
	      if (set_get_element_nocopy (subcls->partition->values, 0, &minele) != NO_ERROR)
		{
		  goto invalid_partition_info_fail;	/* RANGE MIN */
		}
	      if (set_get_element_nocopy (subcls->partition->values, 1, &maxele) != NO_ERROR)
		{
		  goto invalid_partition_info_fail;	/* RANGE MAX */
		}

	      /* MAX VALUE find for ADD PARTITION */
	      if (cmd == PT_ADD_PARTITION)
		{
		  if (partition_range_min_max (&maxval, &maxele, RANGE_MAX) < 0)
		    {
		      goto out_of_mem_fail;
		    }
		}
	    }

	  for (names = name_list, chkflag = 0; names; names = names->next)
	    {
	      if (!names->flag.partition_pruned
		  && !intl_identifier_casecmp (names->info.name.original, subcls->partition->pname))
		{
		  chkflag = 1;
		  names->flag.partition_pruned = 1;	/* existence marking */
		  names->info.name.db_object = objs->op;

		  if (smclass->partition->partition_type == DB_PARTITION_RANGE && cmd == PT_REORG_PARTITION)
		    {
		      if (partition_range_min_max (&maxval, &maxele, RANGE_MAX) < 0
			  || partition_range_min_max (&minval, &minele, RANGE_MIN) < 0)
			{
			  goto out_of_mem_fail;
			}
		    }

		  if (smclass->partition->partition_type == DB_PARTITION_LIST && cmd == PT_REORG_PARTITION)
		    {
		      setsize = set_size (subcls->partition->values);
		      for (i = 0; i < setsize; i++)
			{	/* in-list old value */
			  if (set_get_element_nocopy (subcls->partition->values, i, &minele) != NO_ERROR)
			    {
			      goto invalid_partition_info_fail;
			    }

			  if (db_value_list_add (&inlist_tail, &minele))
			    {
			      goto out_of_mem_fail;
			    }

			  if (inlist_head == NULL)
			    {
			      inlist_head = inlist_tail;
			    }
			}
		    }
		}
	    }

	  if (chkflag == 0)
	    {
	      if (smclass->partition->partition_type == DB_PARTITION_LIST)
		{
		  setsize = set_size (subcls->partition->values);
		  for (i = 0; i < setsize; i++)
		    {		/* out-list value */
		      if (set_get_element_nocopy (subcls->partition->values, i, &minele) != NO_ERROR)
			{
			  goto invalid_partition_info_fail;
			}

		      if (db_value_list_add (&outlist_tail, &minele))
			{
			  goto out_of_mem_fail;
			}

		      if (outlist_head == NULL)
			{
			  outlist_head = outlist_tail;
			}
		    }
		}
	      else if (smclass->partition->partition_type == DB_PARTITION_RANGE && cmd == PT_REORG_PARTITION)
		{
		  /* for non-continuous or overlap ranges check */
		  if (db_value_list_add (&minmax_tail, &minele))
		    {
		      goto out_of_mem_fail;
		    }

		  if (minmax_head == NULL)
		    {
		      minmax_head = minmax_tail;
		    }

		  if (db_value_list_add (&minmax_tail, &maxele))
		    {
		      goto out_of_mem_fail;
		    }
		}
	    }


	  for (parts = part_list; parts; parts = parts->next)
	    {
	      if (!parts->flag.partition_pruned
		  && !intl_identifier_casecmp (parts->info.parts.name->info.name.original, subcls->partition->pname))
		{
		  parts->flag.partition_pruned = 1;	/* existence marking */
		}
	    }
	}
    }

  if (name_list)
    {				/* checks unknown partition */
      for (names = name_list; names; names = names->next)
	{
	  if (!names->flag.partition_pruned)
	    {
	      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_PARTITION_DOES_NOT_EXIST,
			  names->info.name.original);
	      goto check_end;
	    }
	  name_cnt++;
	}
    }

  if (part_list)
    {				/* checks duplicated definition */
      for (parts = part_list; parts; parts = parts->next)
	{
	  if (smclass->partition->partition_type != (int) parts->info.parts.type)
	    {
	      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_PARTITION_TYPE_MISMATCH,
			  parts->info.parts.name->info.name.original);
	      goto check_end;
	    }

	  /* next part */
	  next_parts = parts->next;
	  if (next_parts != NULL && smclass->partition->partition_type != (int) next_parts->info.parts.type)
	    {
	      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_PARTITION_TYPE_MISMATCH,
			  next_parts->info.parts.name->info.name.original);
	      goto check_end;
	    }

	  part_name = (char *) parts->info.parts.name->info.name.original;
	  if (parts->info.parts.values)
	    {
	      parts->info.parts.values =
		parser_walk_tree (parser, parts->info.parts.values, pt_check_and_replace_hostvar, &chkflag, NULL, NULL);
	      if (parts->info.parts.type == PT_PARTITION_RANGE && parts->info.parts.values->type_enum == PT_TYPE_NULL)
		{
		  PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CONSTANT_TYPE_MISMATCH,
			      part_name);
		  goto check_end;
		}
	    }

	  if (smclass->partition->partition_type == PT_PARTITION_RANGE)
	    {
	      /* corece the partition value */
	      val = parts->info.parts.values;

	      if (val != NULL)
		{
		  error = pt_coerce_partition_value_with_data_type (parser, val, column_dt);
		  if (error != NO_ERROR)
		    {
		      error = MSGCAT_SEMANTIC_CONSTANT_TYPE_MISMATCH;

		      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, error, part_name);

		      goto check_end;
		    }
		}

	      /* check strict increasing rule */
	      error = pt_check_range_partition_strict_increasing (parser, stmt, parts, next_parts, column_dt);
	      if (error != NO_ERROR)
		{
		  assert (pt_has_error (parser));

		  goto check_end;
		}

	      parts_val = pt_value_to_db (parser, parts->info.parts.values);
	      if (parts_val == NULL)
		{
		  parts_val = &null_val;
		}

	      if (db_value_list_find (inlist_head, parts_val))
		{
		  PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_PARTITION_DEF,
			      part_name);
		  goto check_end;
		}

	      if (db_value_list_add (&inlist_tail, parts_val))
		{
		  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
		  goto check_end;
		}
	      if (inlist_head == NULL)
		{
		  inlist_head = inlist_tail;
		}

	      if (partition_range_min_max (&partmax, parts_val, RANGE_MAX) < 0)
		{
		  goto out_of_mem_fail;
		}
	      if (!DB_IS_NULL (parts_val))
		{		/* MAXVALUE */
		  if (partition_range_min_max (&partmin, parts_val, RANGE_MIN) < 0)
		    {
		      goto out_of_mem_fail;
		    }
		}
	    }
	  else
	    {			/* LIST */
	      for (val = parts->info.parts.values; val && val->node_type == PT_VALUE; val = val->next)
		{
		  error = pt_coerce_partition_value_with_data_type (parser, val, column_dt);
		  if (error != NO_ERROR)
		    {
		      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CONSTANT_TYPE_MISMATCH,
				  part_name);

		      goto check_end;
		    }

		  parts_val = pt_value_to_db (parser, val);
		  if (parts_val == NULL)
		    {
		      parts_val = &null_val;
		    }

		  /* new-list duplicate check */
		  if (db_value_list_find (minmax_head, parts_val))
		    {
		      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_PARTITION_DEF,
				  part_name);
		      goto check_end;
		    }

		  if (db_value_list_add (&minmax_tail, parts_val))
		    {
		      PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
		      goto check_end;
		    }
		  if (minmax_head == NULL)
		    {
		      minmax_head = minmax_tail;
		    }

		  /* out-list duplicate check */
		  if (db_value_list_find (outlist_head, parts_val))
		    {
		      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_PARTITION_DEF,
				  part_name);
		      goto check_end;
		    }

		  /* in-list delete - lost check */
		  db_value_list_finddel (&inlist_head, parts_val);
		}
	    }

	  /* check if has duplicated name in parts_list of itself */
	  for (next_parts = parts->next; next_parts; next_parts = next_parts->next)
	    {
	      if (!intl_identifier_casecmp (next_parts->info.parts.name->info.name.original, part_name))
		{
		  PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_PARTITION_DEF,
			      part_name);
		  goto check_end;
		}
	    }

	  parts_cnt++;
	  if (parts->flag.partition_pruned)
	    {
	      if (name_list)
		{
		  for (names = name_list; names; names = names->next)
		    {
		      if (!intl_identifier_casecmp (part_name, names->info.name.original))
			{
			  names->flag.partition_pruned = 0;
			  break;	/* REORG partition name reuse */
			}
		    }
		  if (names != NULL)
		    {
		      continue;
		    }
		}

	      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_PARTITION_DEF, part_name);
	      goto check_end;
	    }
	}
    }

  if (psize == NULL)
    {				/* RANGE or LIST */
      orig_cnt = orig_cnt - name_cnt + parts_cnt;
      if (cmd != PT_PROMOTE_PARTITION)
	{
	  if (orig_cnt < 1 && cmd == PT_DROP_PARTITION)
	    {
	      PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANNOT_DROP_ALL_PARTITIONS);
	      goto check_end;
	    }

	  if (orig_cnt < 1 || orig_cnt > MAX_PARTITIONS)
	    {
	      PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_SIZE);
	      goto check_end;
	    }
	}

      if (smclass->partition->partition_type == PT_PARTITION_RANGE)
	{
	  if (cmd == PT_ADD_PARTITION)
	    {
	      if (DB_IS_NULL (maxval) || (partmin != NULL && db_value_compare (maxval, partmin) != DB_LT))
		{
		  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_END_OF_PARTITION);
		  goto check_end;
		}

	      /* maxval save for do_create_partition */
	      stmt->info.alter.alter_clause.partition.info = pt_dbval_to_value (parser, maxval);
	    }
	  else if (cmd == PT_REORG_PARTITION)
	    {
	      if (partmin == NULL)
		{
		  /* reorganizing into one partition with MAXVALUE */
		  if (parts_cnt != 1)
		    {
		      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_PARTITION_RANGE_INVALID,
				  class_name);
		      goto check_end;
		    }
		}
	      else if (!DB_IS_NULL (minval) && db_value_compare (partmin, minval) != DB_GT)
		{
		range_invalid_error:
		  PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_PARTITION_RANGE_INVALID,
			      class_name);
		  goto check_end;
		}
	      if ((DB_IS_NULL (maxval) && !DB_IS_NULL (partmax))
		  || (!DB_IS_NULL (maxval) && !DB_IS_NULL (partmax) && db_value_compare (maxval, partmax) == DB_GT))
		{
		  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DATA_LOSS_IS_NOT_ALLOWED);
		  goto check_end;
		}

	      /* checks non-continuous or overlap ranges */
	      for (min_list = minmax_head, max_list = (min_list) ? min_list->next : NULL; (min_list && max_list);
		   min_list = max_list->next, max_list = (min_list) ? min_list->next : NULL)
		{
		  if (DB_IS_NULL (partmax))
		    {		/* new-high infinite */
		      if (DB_IS_NULL (max_list->val))
			{
			  goto range_invalid_error;
			}
		      continue;
		    }

		  if (DB_IS_NULL (min_list->val))
		    {		/* orig-low infinite */
		      if (db_value_compare (partmin, max_list->val) != DB_GT)
			{
			  goto range_invalid_error;
			}
		      continue;
		    }

		  if (DB_IS_NULL (max_list->val))
		    {		/* orig-high infinite */
		      if (db_value_compare (min_list->val, partmax) == DB_LT)
			{
			  goto range_invalid_error;
			}
		      continue;
		    }

		  if ((db_value_compare (minval, min_list->val) != DB_GT
		       && db_value_compare (min_list->val, partmax) == DB_LT)
		      || (db_value_compare (minval, max_list->val) == DB_LT
			  && db_value_compare (max_list->val, partmax) != DB_GT)
		      || (db_value_compare (min_list->val, minval) != DB_GT
			  && db_value_compare (minval, max_list->val) == DB_LT)
		      || (db_value_compare (min_list->val, partmax) == DB_LT
			  && db_value_compare (partmax, max_list->val) != DB_GT))
		    {
		      goto range_invalid_error;
		    }
		}
	    }
	}			/* end RANGE */
      else
	{			/* LIST */
	  if (cmd == PT_REORG_PARTITION && inlist_head != NULL)
	    {
	      PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DATA_LOSS_IS_NOT_ALLOWED);
	      goto check_end;
	    }
	}
    }
  else
    {				/* HASH */
      if (cmd == PT_ADD_HASHPARTITION)
	{
	  orig_cnt += psize->data.i;
	}
      else
	{
	  orig_cnt -= psize->data.i;
	}

      if (orig_cnt < 1 || psize->data.i < 1 || orig_cnt > MAX_PARTITIONS)
	{
	  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_SIZE);
	  goto check_end;
	}
    }

check_end:
  if (tmp_parser != NULL)
    {
      parser_free_parser (tmp_parser);
      tmp_parser = NULL;
    }

  if (column_dt != NULL)
    {
      parser_free_tree (parser, column_dt);
      column_dt = NULL;
    }

  if (maxval)
    {
      pr_free_ext_value (maxval);
    }
  if (minval)
    {
      pr_free_ext_value (minval);
    }
  if (partmax)
    {
      pr_free_ext_value (partmax);
    }
  if (partmin)
    {
      pr_free_ext_value (partmin);
    }

  for (p = minmax_head; p; p = next)
    {
      next = p->next;
      pr_free_ext_value (p->val);
      free_and_init (p);
    }
  for (p = inlist_head; p; p = next)
    {
      next = p->next;
      pr_free_ext_value (p->val);
      free_and_init (p);
    }
  for (p = outlist_head; p; p = next)
    {
      next = p->next;
      pr_free_ext_value (p->val);
      free_and_init (p);
    }

  return;

  /* minele and maxele are not cleared: their strings belong to the partition values of the cached class */
out_of_mem_fail:
  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
  goto check_end;

invalid_partition_info_fail:
  PT_ERRORm (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_INFO);
  goto check_end;
}

/*
 * pt_attr_refers_to_self () - is this a self referencing attribute?
 *   return:  1 if attr refers to self
 *   parser(in): the parser context
 *   attr(in): an attribute
 *   self(in): name of vclass being created/altered
 */
static bool
pt_attr_refers_to_self (PARSER_CONTEXT * parser, PT_NODE * attr, const char *self)
{
  PT_NODE *type;
  DB_OBJECT *self_obj, *attr_obj;

  if (!attr || attr->type_enum != PT_TYPE_OBJECT || !attr->data_type || attr->data_type->node_type != PT_DATA_TYPE
      || !self)
    {
      return false;
    }

  for (type = attr->data_type->info.data_type.entity; type && type->node_type == PT_NAME; type = type->next)
    {
      /* self is a string because in the create case, self does not exist yet */
      if (!pt_user_specified_name_compare (self, type->info.name.original))
	{
	  return true;
	}

      /* an attribute whose type is a subclass of self is also considered a self-referencing attribute */
      self_obj = db_find_class (self);
      attr_obj = type->info.name.db_object;
      if (self_obj && attr_obj && db_is_subclass (attr_obj, self_obj) > 0)
	{
	  return true;
	}
    }

  return false;
}

/*
 * pt_is_compatible_type () -
 *   return:  true on compatible type
 *   arg1_type(in):
 *   arg2_type(in):
 */
static bool
pt_is_compatible_type (const PT_TYPE_ENUM arg1_type, const PT_TYPE_ENUM arg2_type)
{
  bool is_compatible = false;
  if (arg1_type == arg2_type)
    {
      is_compatible = true;
    }
  else
    switch (arg1_type)
      {
      case PT_TYPE_SMALLINT:
      case PT_TYPE_INTEGER:
      case PT_TYPE_BIGINT:
      case PT_TYPE_FLOAT:
      case PT_TYPE_DOUBLE:
      case PT_TYPE_NUMERIC:
      case PT_TYPE_MONETARY:
	switch (arg2_type)
	  {
	  case PT_TYPE_SMALLINT:
	  case PT_TYPE_INTEGER:
	  case PT_TYPE_BIGINT:
	  case PT_TYPE_FLOAT:
	  case PT_TYPE_DOUBLE:
	  case PT_TYPE_NUMERIC:
	  case PT_TYPE_MONETARY:
	  case PT_TYPE_LOGICAL:	/* logical is compatible with these types */
	    is_compatible = true;
	    break;
	  default:
	    break;
	  }
	break;
      case PT_TYPE_CHAR:
      case PT_TYPE_VARCHAR:
	switch (arg2_type)
	  {
	  case PT_TYPE_CHAR:
	  case PT_TYPE_VARCHAR:
	    is_compatible = true;
	    break;
	  default:
	    break;
	  }
	break;
      case PT_TYPE_BIT:
      case PT_TYPE_VARBIT:
	switch (arg2_type)
	  {
	  case PT_TYPE_BIT:
	  case PT_TYPE_VARBIT:
	    is_compatible = true;
	    break;
	  default:
	    break;
	  }
	break;
      default:
	break;
      }

  return is_compatible;
}

/*
 * pt_check_vclass_union_spec () -
 *   return:
 *   parser(in):
 *   qry(in):
 *   attrs(in):
 */
static PT_NODE *
pt_check_vclass_union_spec (PARSER_CONTEXT * parser, PT_NODE * qry, PT_NODE * attrds)
{
  PT_NODE *attrd = NULL;
  PT_NODE *attrs1 = NULL;
  PT_NODE *attrs2 = NULL;
  PT_NODE *att1 = NULL;
  PT_NODE *att2 = NULL;
  PT_NODE *result_stmt = NULL;

  /* parser assures us that it's a query but better make sure */
  if (!pt_is_query (qry))
    {
      return NULL;
    }

  if (!(qry->node_type == PT_UNION || qry->node_type == PT_DIFFERENCE || qry->node_type == PT_INTERSECTION))
    {
      assert (qry->node_type == PT_SELECT);
      return qry;
    }

  result_stmt = pt_check_vclass_union_spec (parser, qry->info.query.q.union_.arg1, attrds);
  if (pt_has_error (parser) || result_stmt == NULL)
    {
      return NULL;
    }
  result_stmt = pt_check_vclass_union_spec (parser, qry->info.query.q.union_.arg2, attrds);
  if (pt_has_error (parser) || result_stmt == NULL)
    {
      return NULL;
    }

  attrs1 = pt_get_select_list (parser, qry->info.query.q.union_.arg1);
  if (attrs1 == NULL)
    {
      return NULL;
    }
  attrs2 = pt_get_select_list (parser, qry->info.query.q.union_.arg2);
  if (attrs2 == NULL)
    {
      return NULL;
    }

  for (attrd = attrds, att1 = attrs1, att2 = attrs2;
       attrd != NULL && att1 != NULL && att2 != NULL; attrd = attrd->next, att1 = att1->next, att2 = att2->next)
    {
      /* bypass any class_attribute in the vclass attribute defs */
      if (attrd->info.attr_def.attr_type == PT_META_ATTR)
	{
	  continue;
	}

      /* we have a vclass attribute def context, so do union vclass compatibility checks where applicable */
      if (attrd->type_enum != PT_TYPE_OBJECT)
	{
	  continue;
	}

      if (pt_vclass_compatible (parser, attrd->data_type, att1)
	  && pt_vclass_compatible (parser, attrd->data_type, att2))
	{
	  continue;
	}

      if (!pt_class_assignable (parser, attrd->data_type, att1))
	{
	  PT_ERRORmf2 (parser, att1, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ATT_INCOMPATIBLE_COL,
		       attribute_name (parser, attrd), pt_short_print (parser, att1));
	  return NULL;
	}
      if (!pt_class_assignable (parser, attrd->data_type, att2))
	{
	  PT_ERRORmf2 (parser, att2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ATT_INCOMPATIBLE_COL,
		       attribute_name (parser, attrd), pt_short_print (parser, att2));
	  return NULL;
	}
    }

  assert (attrd == NULL && att1 == NULL && att2 == NULL);

  return qry;
}

/*
 * pt_check_cyclic_reference_in_view_spec () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
PT_NODE *
pt_check_cyclic_reference_in_view_spec (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  const char *spec_name = NULL;
  PT_NODE *entity_name = NULL;
  DB_OBJECT *class_object;
  DB_QUERY_SPEC *db_query_spec;
  PT_NODE **result;
  PT_NODE *query_spec;
  const char *query_spec_string;
  const char *self = (const char *) arg;
  PARSER_CONTEXT *query_cache;

  if (node == NULL)
    {
      return node;
    }

  switch (node->node_type)
    {
    case PT_SPEC:

      entity_name = node->info.spec.entity_name;
      if (entity_name == NULL)
	{
	  return node;
	}
      if (entity_name->node_type != PT_NAME)
	{
	  return node;
	}

      spec_name = pt_get_name (entity_name);
      if (pt_str_compare (spec_name, self, CASE_INSENSITIVE) == 0)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CYCLIC_REFERENCE_VIEW_SPEC, self);
	  *continue_walk = PT_STOP_WALK;
	  return node;
	}

      class_object = entity_name->info.name.db_object;
      if (db_is_vclass (class_object) <= 0)
	{
	  return node;
	}

      query_cache = parser_create_parser ();
      if (query_cache == NULL)
	{
	  return node;
	}

      db_query_spec = db_get_query_specs (class_object);
      while (db_query_spec)
	{
	  query_spec_string = db_query_spec_string (db_query_spec);
	  result = parser_parse_string_use_sys_charset (query_cache, query_spec_string);

	  if (result != NULL)
	    {
	      query_spec = *result;
	      /* specs referring a CTE are not views; resolve them so that they are not compared with self */
	      query_spec = parser_walk_tree (query_cache, query_spec, NULL, NULL, pt_resolve_cte_specs, NULL);
	      parser_walk_tree (query_cache, query_spec, pt_check_cyclic_reference_in_view_spec, arg, NULL, NULL);
	    }

	  if (pt_has_error (query_cache))
	    {
	      PT_ERROR (parser, node, query_cache->error_msgs->info.error_msg.error_message);

	      *continue_walk = PT_STOP_WALK;
	      break;
	    }

	  db_query_spec = db_query_spec_next (db_query_spec);
	}
      parser_free_parser (query_cache);
      break;

    default:
      break;
    }

  return node;
}

/*
 * pt_check_vclass_query_spec () -  do semantic checks on a vclass query spec
 *   return:
 *   parser(in): the parser context used to derive the qry
 *   qry(in): a vclass query specification
 *   attrs(in): the attributes of the vclass
 *   self(in): name of vclass being created/altered
 *   do_semantic_check(in): run the semantic check of qry first
 *   reached(out): if not NULL, the node the checks left in place of qry so far, on an error too. The semantic check
 *		   can leave another node and free qry, as a set operation whose operands are all empty folds into one
 *		   of them, and a later check can still fail and return NULL: a caller that keeps qry takes this node
 *		   (CBRD-28746)
 *
 * Note :
 * check that query_spec:
 * - count(attrs) == count(columns)
 * - corresponding attribute and query_spec column match type-wise
 * - query_spec column that corresponds to a shared attribute must be NA
 */

static PT_NODE *
pt_check_vclass_query_spec (PARSER_CONTEXT * parser, PT_NODE * qry, PT_NODE * attrs, const char *self,
			    const bool do_semantic_check, PT_NODE ** reached)
{
  PT_NODE *columns, *col, *attr;
  int col_count, attr_count;

  if (reached != NULL)
    {
      *reached = qry;
    }

  if (!pt_is_query (qry))
    {
      return NULL;
    }

  if (qry->info.query.into_list != NULL)
    {
      PT_ERRORm (parser, qry, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_WANT_NO_INTO_CLAUSE);
      return NULL;
    }

  if (do_semantic_check)
    {
      qry = pt_semantic_check (parser, qry);
      if (pt_has_error (parser) || qry == NULL)
	{
	  /* no node to hand back: the check failed before it left one */
	  if (reached != NULL)
	    {
	      *reached = NULL;
	    }
	  return NULL;
	}
      if (reached != NULL)
	{
	  *reached = qry;
	}
    }

  (void) parser_walk_tree (parser, qry, pt_check_cyclic_reference_in_view_spec, (void *) self, NULL, NULL);
  if (pt_has_error (parser))
    {
      return NULL;
    }

  /* count(attrs) == count(query spec columns) */
  columns = pt_get_select_list (parser, qry);
  col_count = pt_length_of_select_list (columns, EXCLUDE_HIDDEN_COLUMNS);
  attr_count = pt_length_of_list (attrs);
  if (attr_count != col_count)
    {
      PT_ERRORmf2 (parser, qry, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ATT_CNT_NE_COL_CNT, attr_count, col_count);
      return NULL;
    }

  qry = pt_check_vclass_union_spec (parser, qry, attrs);
  if (pt_has_error (parser) || qry == NULL)
    {
      return NULL;
    }
  if (reached != NULL)
    {
      *reached = qry;
    }

  /* foreach normal/shared attribute and query_spec column do */
  for (attr = attrs, col = columns; attr != NULL && col != NULL; attr = attr->next, col = col->next)
    {
      /* bypass any class_attribute */
      if (attr->info.attr_def.attr_type == PT_META_ATTR)
	{
	  attr = attr->next;
	  continue;
	}

      if (col->node_type == PT_HOST_VAR)
	{
	  PT_ERRORm (parser, col, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_HOSTVAR_NOT_ALLOWED_ON_QUERY_SPEC);
	}
      else if (attr->type_enum == PT_TYPE_NONE)
	{
	  if (col->node_type == PT_VALUE && col->type_enum == PT_TYPE_NULL)
	    {
	      attr->type_enum = PT_TYPE_VARCHAR;
	    }
	  else
	    {
	      pt_fixup_column_type (col);

	      attr->type_enum = col->type_enum;
	      if (col->data_type)
		{
		  attr->data_type = parser_copy_tree_list (parser, col->data_type);
		}
	    }
	}
      /* attribute and query_spec column must match type-wise */
      else if (attr->type_enum == PT_TYPE_OBJECT)
	{
	  if (!pt_attr_refers_to_self (parser, attr, self) && !pt_vclass_compatible (parser, attr->data_type, col)
	      && !pt_class_assignable (parser, attr->data_type, col))
	    {
	      PT_ERRORmf2 (parser, col, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ATT_INCOMPATIBLE_COL,
			   attribute_name (parser, attr), pt_short_print (parser, col));
	    }
	}
      else if (PT_IS_COLLECTION_TYPE (attr->type_enum))
	{
	  if (!pt_collection_assignable (parser, attr, col))
	    {
	      PT_ERRORmf2 (parser, col, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ATT_INCOMPATIBLE_COL,
			   attribute_name (parser, attr), pt_short_print (parser, col));
	    }
	}

      /* any shared attribute must correspond to NA in the query_spec */
      if (is_shared_attribute (parser, attr) && col->type_enum != PT_TYPE_NA && col->type_enum != PT_TYPE_NULL)
	{
	  PT_ERRORmf (parser, col, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_QSPEC_COL_NOT_NA,
		      attribute_name (parser, attr));
	}
    }

  return qry;
}

/*
 * pt_type_cast_vclass_query_spec_column () -
 *   return:  current or new column
 *   parser(in): the parser context used to derive the qry
 *   attr(in): the attributes of the vclass
 *   col(in): the query_spec column of the vclass
 */

PT_NODE *
pt_type_cast_vclass_query_spec_column (PARSER_CONTEXT * parser, PT_NODE * attr, PT_NODE * col)
{
  bool is_object_type;
  PT_UNION_COMPATIBLE c;
  PT_NODE *new_col, *new_dt, *next_col;

  /* guarantees PT_TYPE_OBJECT and SET types are fully compatible. */
  if (attr->type_enum == PT_TYPE_OBJECT || PT_IS_COLLECTION_TYPE (attr->type_enum))
    {
      return col;
    }

  c = pt_union_compatible (parser, attr, col, true, &is_object_type);
  if (((c == PT_UNION_COMP)
       && (attr->type_enum == col->type_enum && PT_IS_PARAMETERIZED_TYPE (attr->type_enum) && attr->data_type
	   && col->data_type)
       && ((attr->data_type->info.data_type.precision != col->data_type->info.data_type.precision)
	   || (attr->data_type->info.data_type.dec_precision != col->data_type->info.data_type.dec_precision)))
      || (c == PT_UNION_INCOMP))
    {
      /* rewrite */
      next_col = col->next;
      col->next = NULL;
      new_col = new_dt = NULL;

      new_col = parser_new_node (parser, PT_EXPR);
      if (new_col == NULL)
	{
	  PT_ERRORm (parser, col, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	  return col;		/* give up */
	}

      new_dt = parser_new_node (parser, PT_DATA_TYPE);
      if (new_dt == NULL)
	{
	  PT_ERRORm (parser, col, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	  parser_free_tree (parser, new_col);
	  return col;		/* give up */
	}

      /* move alias */
      new_col->line_number = col->line_number;
      new_col->column_number = col->column_number;
      new_col->alias_print = col->alias_print;
      col->alias_print = NULL;
      new_dt->type_enum = attr->type_enum;
      if (attr->data_type)
	{
	  new_dt->info.data_type.precision = attr->data_type->info.data_type.precision;
	  new_dt->info.data_type.dec_precision = attr->data_type->info.data_type.dec_precision;
	  new_dt->info.data_type.units = attr->data_type->info.data_type.units;
	  new_dt->info.data_type.collation_id = attr->data_type->info.data_type.collation_id;
	  assert (new_dt->info.data_type.collation_id >= 0);
	  new_dt->info.data_type.enumeration =
	    parser_copy_tree_list (parser, attr->data_type->info.data_type.enumeration);
	}
      new_col->type_enum = new_dt->type_enum;
      new_col->info.expr.op = PT_CAST;
      new_col->info.expr.cast_type = new_dt;
      new_col->info.expr.arg1 = col;
      new_col->next = next_col;
      new_col->data_type = parser_copy_tree_list (parser, new_dt);
      PT_EXPR_INFO_SET_FLAG (new_col, PT_EXPR_INFO_CAST_SHOULD_FOLD);
      col = new_col;
    }

  return col;
}

/*
 * pt_type_cast_vclass_query_spec () -
 *   return:
 *   parser(in):
 *   qry(in):
 *   attrs(in):
 */
static PT_NODE *
pt_type_cast_vclass_query_spec (PARSER_CONTEXT * parser, PT_NODE * qry, PT_NODE * attrs)
{
  PT_NODE *columns, *col, *attr;
  PT_NODE *new_col, *prev_col;
  PT_NODE *node_list;

  /* parser assures us that it's a query but better make sure */
  if (!pt_is_query (qry))
    {
      return NULL;
    }

  if (qry->node_type != PT_SELECT)
    {
      if (!pt_type_cast_vclass_query_spec (parser, qry->info.query.q.union_.arg1, attrs) || pt_has_error (parser)
	  || (!pt_type_cast_vclass_query_spec (parser, qry->info.query.q.union_.arg2, attrs)) || pt_has_error (parser))
	{
	  return NULL;
	}
    }

  if (qry->node_type != PT_SELECT)
    {
      return qry;		/* already done */
    }

  if (PT_IS_VALUE_QUERY (qry))
    {
      for (node_list = qry->info.query.q.select.list; node_list != NULL; node_list = node_list->next)
	{
	  assert (node_list->node_type == PT_NODE_LIST);

	  columns = node_list->info.node_list.list;

	  col = columns;
	  attr = attrs;
	  prev_col = NULL;

	  while (attr != NULL && col != NULL)
	    {
	      /* skip class attribute */
	      if (attr->info.attr_def.attr_type == PT_META_ATTR)
		{
		  attr = attr->next;
		  continue;
		}

	      new_col = pt_type_cast_vclass_query_spec_column (parser, attr, col);
	      if (new_col != col)
		{
		  if (prev_col == NULL)
		    {
		      node_list->info.node_list.list = new_col;
		      qry->type_enum = new_col->type_enum;
		      if (qry->data_type)
			{
			  parser_free_tree (parser, qry->data_type);
			}
		      qry->data_type = parser_copy_tree_list (parser, new_col->data_type);
		    }
		  else
		    {
		      prev_col->next = new_col;
		    }

		  col = new_col;
		}

	      prev_col = col;
	      col = col->next;
	      attr = attr->next;
	    }
	}
    }
  else
    {

      columns = pt_get_select_list (parser, qry);

      /* foreach normal/shared attribute and query_spec column do */
      attr = attrs;
      col = columns;
      prev_col = NULL;

      while (attr && col)
	{
	  /* bypass any class_attribute */
	  if (attr->info.attr_def.attr_type == PT_META_ATTR)
	    {
	      attr = attr->next;
	      continue;
	    }

	  new_col = pt_type_cast_vclass_query_spec_column (parser, attr, col);
	  if (new_col != col)
	    {
	      if (prev_col == NULL)
		{
		  qry->info.query.q.select.list = new_col;
		  qry->type_enum = new_col->type_enum;
		  if (qry->data_type)
		    {
		      parser_free_tree (parser, qry->data_type);
		    }
		  qry->data_type = parser_copy_tree_list (parser, new_col->data_type);
		}
	      else
		{
		  prev_col->next = new_col;
		}

	      col = new_col;
	    }

	  /* save previous link */
	  prev_col = col;
	  /* advance to next attribute and column */
	  attr = attr->next;
	  col = col->next;
	}
    }

  return qry;
}

/*
 * pt_check_create_view () - do semantic checks on a create vclass statement
 *   or an "ALTER VIEW AS SELECT" statement
 *
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   stmt(in): a create vclass statement
 *
 * Note :
 * This function is also called when doing "ALTER VIEW xxx AS SELECT ...",
 * which is a simplified case, since it does not support class inheritance.
 *
 * check that
 * - stmt's query_specs are union compatible with each other
 * - if no attributes are given, derive them from the query_spec columns
 * - if an attribute has no data type then derive it from its
 *   matching query_spec column
 * - corresponding attribute and query_spec column must match type-wise
 * - count(attributes) == count(query_spec columns)
 * - query_spec column that corresponds to a shared attribute must be NA
 * - we allow order by clauses in the queries
 */

static void
pt_check_create_view (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  PT_NODE *all_attrs = NULL;
  PT_NODE *derived_attr = NULL;
  PT_NODE *result_stmt = NULL;
  PT_NODE **qry_specs_ptr = NULL;
  PT_NODE *crt_qry = NULL;
  PT_NODE **prev_qry_link_ptr = NULL;
  PT_NODE **attr_def_list_ptr = NULL;
  PT_NODE *prev_qry;
  const char *name = NULL;
  int attr_count = 0;
  bool do_not_replace_orderby;

  assert (parser != NULL);

  if (stmt == NULL)
    {
      return;
    }
  if (stmt->node_type == PT_CREATE_ENTITY)
    {
      if (stmt->info.create_entity.entity_type != PT_VCLASS || stmt->info.create_entity.entity_name == NULL)
	{
	  return;
	}
    }
  else if ((stmt->node_type == PT_ALTER) && (stmt->info.alter.code == PT_RESET_QUERY))
    {
      if (stmt->info.alter.entity_type != PT_VCLASS || stmt->info.alter.entity_name == NULL)
	{
	  return;
	}
    }
  else
    {
      return;
    }


  if (stmt->node_type == PT_CREATE_ENTITY)
    {
      name = stmt->info.create_entity.entity_name->info.name.original;
      qry_specs_ptr = &stmt->info.create_entity.as_query_list;
      attr_def_list_ptr = &stmt->info.create_entity.attr_def_list;
    }
  else
    {
      assert ((stmt->node_type == PT_ALTER) && (stmt->info.alter.code == PT_RESET_QUERY));
      name = stmt->info.alter.entity_name->info.name.original;
      qry_specs_ptr = &stmt->info.alter.alter_clause.query.query;
      attr_def_list_ptr = &stmt->info.alter.alter_clause.query.attr_def_list;
    }

  if (*qry_specs_ptr == NULL || pt_has_error (parser))
    {
      return;
    }

  prev_qry = NULL;
  for (crt_qry = *qry_specs_ptr, prev_qry_link_ptr = qry_specs_ptr; crt_qry != NULL;
       prev_qry_link_ptr = &crt_qry->next, crt_qry = crt_qry->next)
    {
      PT_NODE *const save_next = crt_qry->next;

      crt_qry->next = NULL;

      /* TODO This seems to flag too many queries as view specs because it also traverses the tree to subqueries. It
       * might need a pre_function that returns PT_STOP_WALK for subqueries. */
      do_not_replace_orderby = true;
      result_stmt =
	parser_walk_tree (parser, crt_qry, pt_set_is_view_spec, (void *) &do_not_replace_orderby, NULL, NULL);
      if (result_stmt == NULL)
	{
	  assert (false);
	  PT_ERRORm (parser, stmt, MSGCAT_SET_ERROR, -(ER_GENERIC_ERROR));
	  return;
	}
      crt_qry = result_stmt;

      result_stmt = pt_semantic_check (parser, crt_qry);
      if (pt_has_error (parser))
	{
	  if (prev_qry)
	    {
	      prev_qry->next = save_next;
	    }
	  crt_qry = NULL;
	  (*prev_qry_link_ptr) = crt_qry;
	  return;
	}

      if (result_stmt == NULL)
	{
	  assert (false);
	  PT_ERRORm (parser, stmt, MSGCAT_SET_ERROR, -(ER_GENERIC_ERROR));
	  return;
	}

      if (pt_has_parameters (parser, result_stmt))
	{
	  PT_ERRORmf (parser, crt_qry, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_VARIABLE_NOT_ALLOWED, 0);
	  return;
	}

      crt_qry = result_stmt;

      crt_qry->next = save_next;
      (*prev_qry_link_ptr) = crt_qry;
      prev_qry = crt_qry;
    }

  attr_count = pt_number_of_attributes (parser, stmt, &all_attrs);

  /* if no attributes are given, try to derive them from the query_spec columns. */
  if (attr_count <= 0)
    {
      PT_NODE *crt_attr = NULL;
      PT_NODE *const qspec_attr = pt_get_select_list (parser, *qry_specs_ptr);

      assert (attr_count == 0);
      assert (*attr_def_list_ptr == NULL);

      for (crt_attr = qspec_attr; crt_attr != NULL; crt_attr = crt_attr->next)
	{
	  PT_NODE *s_attr = NULL;

	  if (crt_attr->alias_print)
	    {
	      s_attr = crt_attr;
	    }
	  else
	    {
	      /* allow attributes to be derived only from path expressions. */
	      s_attr = pt_get_end_path_node (crt_attr);
	      if (s_attr->node_type != PT_NAME)
		{
		  s_attr = NULL;
		}
	    }

	  if (s_attr == NULL)
	    {
	      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_MISSING_ATTR_NAME,
			  pt_short_print (parser, crt_attr));
	      return;
	    }
	  else if (s_attr->node_type == PT_HOST_VAR)
	    {
	      PT_ERRORm (parser, s_attr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_HOSTVAR_NOT_ALLOWED_ON_QUERY_SPEC);
	      return;
	    }
	  else if (s_attr->node_type == PT_VALUE && s_attr->type_enum == PT_TYPE_NULL)
	    {
	      s_attr->type_enum = PT_TYPE_VARCHAR;
	    }

	  derived_attr = pt_derive_attribute (parser, s_attr);
	  if (derived_attr == NULL)
	    {
	      PT_ERRORm (parser, stmt, MSGCAT_SET_ERROR, -(ER_GENERIC_ERROR));
	      return;
	    }

	  *attr_def_list_ptr = parser_append_node (derived_attr, *attr_def_list_ptr);
	}

      attr_count = pt_number_of_attributes (parser, stmt, &all_attrs);
    }

  assert (attr_count >= 0);

  /* do other checks on query specs */
  for (crt_qry = *qry_specs_ptr, prev_qry_link_ptr = qry_specs_ptr; crt_qry != NULL;
       prev_qry_link_ptr = &crt_qry->next, crt_qry = crt_qry->next)
    {
      PT_NODE *const save_next = crt_qry->next;

      crt_qry->next = NULL;

      result_stmt = pt_check_vclass_query_spec (parser, crt_qry, all_attrs, name, false, NULL);
      if (pt_has_error (parser))
	{
	  return;
	}
      if (result_stmt == NULL)
	{
	  PT_ERRORm (parser, stmt, MSGCAT_SET_ERROR, -(ER_GENERIC_ERROR));
	  return;
	}
      crt_qry = result_stmt;

      result_stmt = pt_type_cast_vclass_query_spec (parser, crt_qry, all_attrs);
      if (pt_has_error (parser))
	{
	  return;
	}
      if (result_stmt == NULL)
	{
	  assert (false);
	  PT_ERRORm (parser, stmt, MSGCAT_SET_ERROR, -(ER_GENERIC_ERROR));
	  return;
	}
      crt_qry = result_stmt;

      crt_qry->next = save_next;
      (*prev_qry_link_ptr) = crt_qry;
    }
}

/*
 * pt_check_create_user () - semantic check a create user statement
 * return	: none
 * parser(in)	: the parser context
 * node(in)	: create user node
 */
static void
pt_check_create_user (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *user_name;
  const char *name;
  int name_upper_size;

  if (!node)
    {
      return;
    }
  if (node->node_type != PT_CREATE_USER)
    {
      return;
    }

  user_name = node->info.create_user.user_name;
  if (user_name->node_type != PT_NAME)
    {
      return;
    }

  name = user_name->info.name.original;
  if (name == NULL)
    {
      return;
    }
  name_upper_size = intl_identifier_upper_string_size (name);
  if (name_upper_size >= DB_MAX_USER_LENGTH)
    {
      PT_ERRORm (parser, user_name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_NAME_TOO_LONG);
    }
}

static PT_NODE *
pt_check_query_cache_in_create_entity (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *has_cache_hint = (bool *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (node->node_type == PT_SELECT)
    {
      if (node->info.query.hint & PT_HINT_QUERY_CACHE)
	{
	  *has_cache_hint = true;
	  *continue_walk = PT_STOP_WALK;
	}
    }

  return node;
}

/*
 * pt_check_create_entity () - semantic check a create class/vclass
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a create statement
 */

static void
pt_check_create_entity (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *parent, *qry_specs, *name, *create_like;
  PT_NODE *all_attrs, *r, *resolv_class, *attr;
  PT_NODE *tbl_opt_charset, *cs_node, *tbl_opt_coll, *coll_node;
  PT_NODE *tbl_opt = NULL;
  PT_MISC_TYPE entity_type;
  DB_OBJECT *db_obj, *existing_entity;
  DB_OBJECT *owner = NULL;
  const char *owner_name = NULL;
  int found, partition_status = DB_NOT_PARTITIONED_CLASS;
  int collation_id, charset;
  bool found_reuse_oid_option = false, reuse_oid = false;
  bool found_auto_increment = false;
  bool found_tbl_comment = false;
  bool found_tbl_encrypt = false;
  bool found_tbl_replication = false;
  int error = NO_ERROR;
  /* before the checks below put the values of its host variables in the statement */
  const bool has_host_var = pt_ddl_has_host_var (parser, node);

  entity_type = node->info.create_entity.entity_type;

  if (entity_type != PT_CLASS && entity_type != PT_VCLASS)
    {
      /* control should never reach here if tree is well-formed */
      assert (false);
      return;
    }

  tbl_opt_charset = tbl_opt_coll = NULL;
  for (tbl_opt = node->info.create_entity.table_option_list; tbl_opt != NULL; tbl_opt = tbl_opt->next)
    {
      assert (tbl_opt->node_type == PT_TABLE_OPTION);

      switch (tbl_opt->info.table_option.option)
	{
	case PT_TABLE_OPTION_REUSE_OID:
	  {
	    if (found_reuse_oid_option)
	      {
		PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_TABLE_OPTION,
			    parser_print_tree (parser, tbl_opt));
		return;
	      }
	    else
	      {
		found_reuse_oid_option = true;
		reuse_oid = true;
	      }
	  }
	  break;

	case PT_TABLE_OPTION_DONT_REUSE_OID:
	  {
	    if (found_reuse_oid_option)
	      {
		PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_TABLE_OPTION,
			    parser_print_tree (parser, tbl_opt));
		return;
	      }
	    else
	      {
		found_reuse_oid_option = true;
		reuse_oid = false;
	      }
	  }
	  break;

	case PT_TABLE_OPTION_AUTO_INCREMENT:
	  {
	    if (found_auto_increment)
	      {
		PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_TABLE_OPTION,
			    parser_print_tree (parser, tbl_opt));
		return;
	      }
	    else
	      {
		if (tbl_opt->info.table_option.val != NULL)
		  {
		    found_auto_increment = true;
		    assert (tbl_opt->info.table_option.val->node_type == PT_VALUE);
		    assert (tbl_opt->info.table_option.val->type_enum == PT_TYPE_NUMERIC);
		  }
	      }
	  }
	  break;

	case PT_TABLE_OPTION_CHARSET:
	  {
	    if (tbl_opt_charset != NULL)
	      {
		PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_TABLE_OPTION,
			    parser_print_tree (parser, tbl_opt));
		return;
	      }
	    else
	      {
		tbl_opt_charset = tbl_opt;
	      }
	  }
	  break;

	case PT_TABLE_OPTION_COLLATION:
	  {
	    if (tbl_opt_coll != NULL)
	      {
		PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_TABLE_OPTION,
			    parser_print_tree (parser, tbl_opt));
		return;
	      }
	    else
	      {
		tbl_opt_coll = tbl_opt;
	      }
	  }
	  break;
	case PT_TABLE_OPTION_COMMENT:
	  {
	    if (found_tbl_comment)
	      {
		PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_TABLE_OPTION,
			    parser_print_tree (parser, tbl_opt));
		return;
	      }
	    else
	      {
		found_tbl_comment = true;
	      }
	  }
	  break;
	case PT_TABLE_OPTION_ENCRYPT:
	  {
	    if (found_tbl_encrypt)
	      {
		PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_TABLE_OPTION,
			    parser_print_tree (parser, tbl_opt));
		return;
	      }
	    else
	      {
		found_tbl_encrypt = true;
	      }
	  }
	  break;
	case PT_TABLE_OPTION_REPLICATION:
	  {
	    if (found_tbl_replication)
	      {
		PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DUPLICATE_TABLE_OPTION,
			    parser_print_tree (parser, tbl_opt));
		return;
	      }
	    else
	      {
		found_tbl_replication = true;
	      }
	  }
	  break;
	default:
	  /* should never arrive here */
	  assert (false);
	  break;
	}
    }

  /* get default value of reuse_oid from system parameter and create pt_node and add it into table_option_list, if don't use table option related reuse_oid */
  if (!found_reuse_oid_option && entity_type == PT_CLASS)
    {
      PT_NODE *tmp;

      reuse_oid = prm_get_bool_value (PRM_ID_TB_DEFAULT_REUSE_OID);
      tmp = pt_table_option (parser, reuse_oid ? PT_TABLE_OPTION_REUSE_OID : PT_TABLE_OPTION_DONT_REUSE_OID, NULL);

      if (tmp)
	{
	  tmp->next = node->info.create_entity.table_option_list;
	  node->info.create_entity.table_option_list = tmp;
	}
    }

  /* validate charset and collation options, if any */
  cs_node = (tbl_opt_charset) ? tbl_opt_charset->info.table_option.val : NULL;
  coll_node = (tbl_opt_coll) ? tbl_opt_coll->info.table_option.val : NULL;
  charset = LANG_SYS_CODESET;
  collation_id = LANG_SYS_COLLATION;
  if ((cs_node != NULL || coll_node != NULL)
      && pt_check_grammar_charset_collation (parser, cs_node, coll_node, &charset, &collation_id) != NO_ERROR)
    {
      return;
    }

  name = node->info.create_entity.entity_name;
  owner_name = pt_get_qualifier_name (parser, name);
  if (owner_name)
    {
      owner = db_find_user (owner_name);
      if (owner == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);

	  if (er_errid () == ER_AU_INVALID_USER)
	    {
	      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, owner_name);
	    }

	  return;
	}

      if (!ws_is_same_object (owner, Au_user) && !au_is_dba_group_member (Au_user))
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CREATE_TABLE_VIEW_NOT_OWNER);
	  return;
	}
    }
  else
    {
      /* In system class names, owner name can be NULL. Otherwise, owner name must not be NULL. */
      assert (au_is_dba_group_member (Au_user));
      assert (sm_check_system_class_by_name (PT_NAME_ORIGINAL (name)));
    }

  /* We cannot use an existing synonym name as a class name. */
  if (db_find_synonym (name->info.name.original) != NULL)
    {
      PT_ERRORmf (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_EXISTS, name->info.name.original);
      return;
    }
  else
    {
      /* db_find_synonym () == NULL */
      ASSERT_ERROR ();

      if (er_errid () == ER_SYNONYM_NOT_EXIST)
	{
	  er_clear ();
	}
      else
	{
	  pt_report_no_memory (parser, node);
	  return;
	}
    }

  /* check name doesn't already exist as a class */
  existing_entity = pt_find_class (parser, name, false);
  if (existing_entity != NULL)
    {
      if (!(entity_type == PT_VCLASS && node->info.create_entity.or_replace == 1 && db_is_vclass (existing_entity) > 0)
	  /* If user sets "IF NOT EXISTS", do not throw ERROR if TABLE or VIEW with the same name exists, to stay
	   * compatible with MySQL. */
	  && !(entity_type == PT_CLASS && node->info.create_entity.if_not_exists == 1))
	{
	  PT_ERRORmf (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_EXISTS, name->info.name.original);
	  return;
	}
    }
  else
    {
      if (er_errid () == ER_LC_UNKNOWN_CLASSNAME && er_get_severity () == ER_WARNING_SEVERITY)
	{
	  /* Because the class is still inexistent, normally, here we will have to encounter some errors/warnings like
	   * ER_LC_UNKNOWN_CLASSNAME which is unuseful for current context indeed and may disturb other subsequent
	   * routines. Thus, we can/should clear the errors safely. */
	  er_clear ();
	}
    }

  pt_check_user_exists (parser, name);

  /* check uniqueness of non-inherited attribute names */
  all_attrs = node->info.create_entity.attr_def_list;
  pt_check_unique_attr (parser, name->info.name.original, all_attrs, PT_ATTR_DEF);

  if (entity_type == PT_CLASS)
    {
      /* for regular classes (no views) set default collation if needed */
      for (attr = node->info.create_entity.attr_def_list; attr; attr = attr->next)
	{
	  if (attr->node_type == PT_ATTR_DEF && PT_HAS_COLLATION (attr->type_enum))
	    {
	      if (pt_attr_check_default_cs_coll (parser, attr, charset, collation_id) != NO_ERROR)
		{
		  return;
		}
	    }
	}
    }

  /* enforce composition hierarchy restrictions on attr type defs */
  pt_check_attribute_domain (parser, all_attrs, entity_type, name->info.name.original, reuse_oid, node);

  /* check that any and all super classes do exist */
  for (parent = node->info.create_entity.supclass_list; parent != NULL; parent = parent->next)
    {
      db_obj = pt_find_class (parser, parent, false);
      if (db_obj != NULL)
	{
	  parent->info.name.db_object = db_obj;
	  error = sm_partitioned_class_type (db_obj, &partition_status, NULL, NULL);
	  if (error != NO_ERROR)
	    {
	      PT_ERROR (parser, node, er_msg ());
	      break;
	    }
	  if (partition_status == DB_PARTITION_CLASS)
	    {
	      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_RUNTIME, MSGCAT_RUNTIME_NOT_ALLOWED_ACCESS_TO_PARTITION,
			  parent->info.name.original);
	      break;
	    }
	  pt_check_user_owns_class (parser, parent);
#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
	  if (sm_has_text_domain (db_get_attributes (db_obj), 1))
	    {
	      /* prevent to define it as a superclass */
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_REGU_NOT_IMPLEMENTED, 1, rel_major_release_string ());
	      PT_ERROR (parser, node, er_msg ());
	      break;
	    }
#endif /* ENABLE_UNUSED_FUNCTION */
	}
      else
	{
	  PT_ERRORmf2 (parser, parent, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NONEXISTENT_SUPCLASS,
		       parent->info.name.original, pt_short_print (parser, node));
	  return;
	}
    }

  if (error != NO_ERROR)
    {
      return;
    }

  /* an INHERIT_clause in a create_vclass_stmt without a SUBCLASS_clause is not meaningful. */
  if (node->info.create_entity.resolution_list && !node->info.create_entity.supclass_list)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_WANT_SUBCLASS_CLAUSE,
		  pt_short_print_l (parser, node->info.create_entity.resolution_list));
      return;
    }
  else
    {
      /* the INHERIT_clause can only reference classes that are in the SUBCLASS_clause. */
      for (r = node->info.create_entity.resolution_list; r; r = r->next)
	{
	  resolv_class = r->info.resolution.of_sup_class_name;
	  found = 0;

	  for (parent = node->info.create_entity.supclass_list; parent && !found; parent = parent->next)
	    {
	      found = !pt_user_specified_name_compare (resolv_class->info.name.original, parent->info.name.original);
	    }

	  if (!found)
	    {
	      PT_ERRORmf2 (parser, resolv_class, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_IN_SUBCLASS_LIST,
			   parser_print_tree (parser, r), pt_short_print_l (parser,
									    node->info.create_entity.supclass_list));
	      return;
	    }
	}
    }

  if (entity_type == PT_VCLASS)
    {
      /* The grammar restricts table options to CREATE CLASS / TABLE */
      assert (node->info.create_entity.table_option_list == NULL);

      for (attr = all_attrs; attr; attr = attr->next)
	{
	  if (attr->info.attr_def.auto_increment != NULL)
	    {
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_VCLASS_ATT_CANT_BE_AUTOINC);
	      return;
	    }
	  if (attr->info.attr_def.attr_invisible != PT_ATTR_INVISIBLE_UNSET)
	    {
	      /* attempt to set visibility in vclass */
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_VCLASS_ATT_CANT_SET_VISIBILITY);
	      return;
	    }
	}
    }

  qry_specs = node->info.create_entity.as_query_list;
  if (node->info.create_entity.entity_type == PT_CLASS)
    {
      PT_NODE *select = node->info.create_entity.create_select;
      PT_NODE *crt_attr = NULL;
      PT_NODE *const qspec_attr = pt_get_select_list (parser, select);

      /* simple CLASSes must not have any query specs */
      if (qry_specs)
	{
	  PT_ERRORm (parser, qry_specs, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_NO_QUERY_SPEC);
	  return;
	}
      /* user variables are not allowed in select list for CREATE ... AS SELECT ... */
      if (select != NULL)
	{
	  for (crt_attr = qspec_attr; crt_attr != NULL; crt_attr = crt_attr->next)
	    {
	      if (crt_attr->alias_print == NULL && crt_attr->node_type != PT_NAME && crt_attr->node_type != PT_DOT_)
		{
		  PT_ERRORmf (parser, qry_specs, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_MISSING_ATTR_NAME,
			      pt_short_print (parser, crt_attr));
		  return;
		}
	    }

	  if (select->info.query.with != NULL)
	    {
	      // run semantic check only for CREATE ... AS WITH ...
	      if ((crt_attr = pt_check_with_clause (parser, select)) != NULL)
		{
		  /* no alias for CTE select list */
		  PT_ERRORmf (parser, qry_specs, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_MISSING_ATTR_NAME,
			      pt_short_print (parser, crt_attr));
		  return;
		}

	      /* the check folds a set operation into another node and frees the one the statement holds */
	      select = pt_semantic_check (parser, select);
	      node->info.create_entity.create_select = select;
	    }
	  /* INSERT ... SELECT needs to do a semantic check to handle the subquery cache. */
	  else
	    {
	      bool has_cache_hint = false;

	      (void *) parser_walk_tree (parser, select, pt_check_query_cache_in_create_entity, &has_cache_hint, NULL,
					 NULL);

	      if (has_cache_hint)
		{
		  select = pt_semantic_check (parser, select);
		  node->info.create_entity.create_select = select;
		}
	    }

	  if (pt_has_parameters (parser, select))
	    {
	      PT_ERRORmf (parser, select, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_VARIABLE_NOT_ALLOWED, 0);
	      return;
	    }
	}
      if (!pt_has_error (parser) && node->info.create_entity.partition_info)
	{
	  pt_check_partitions (parser, node, NULL, has_host_var);
	}
    }
  else				/* must be a CREATE VCLASS statement */
    {
      MOP me = NULL;
      MOP owner = NULL;
      bool change_owner_flag = false;

      if (db_client_type_is_loaddb ())
	{
	  const char *user_name = pt_get_qualifier_name (parser, node->info.create_entity.entity_name);
	  if (user_name != NULL)
	    {
	      me = db_get_user ();
	      owner = au_find_user (user_name);
	      if (owner != NULL && !ws_is_same_object (owner, me))
		{
		  /* set user to owner to translate query specification. */
		  AU_SET_USER (owner);
		  change_owner_flag = true;
		}
	    }
	}

      pt_check_create_view (parser, node);

      if (change_owner_flag)
	{
	  /* restore user */
	  AU_SET_USER (me);
	}
    }

  /* check that all constraints look valid */
  if (!pt_has_error (parser))
    {
      (void) pt_check_constraints (parser, node);
    }

  /*
   * check the auto_increment table option, AND REWRITE IT as
   * a constraint for the (single) AUTO_INCREMENT column.
   */
  if (found_auto_increment)
    {
      (void) pt_check_auto_increment_table_option (parser, node);
    }

  create_like = node->info.create_entity.create_like;
  if (create_like != NULL)
    {
      assert (entity_type == PT_CLASS);

      db_obj = pt_find_class (parser, create_like, false);
      if (db_obj == NULL)
	{
	  PT_ERRORmf (parser, create_like, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_DOES_NOT_EXIST,
		      create_like->info.name.original);
	  return;
	}
      else
	{
	  create_like->info.name.db_object = db_obj;
	  pt_check_user_owns_class (parser, create_like);
	  if (db_is_class (db_obj) <= 0)
	    {
	      PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_A,
			   create_like->info.name.original, pt_show_misc_type (PT_CLASS));
	      return;
	    }
	}
    }

  for (attr = node->info.create_entity.attr_def_list; attr; attr = attr->next)
    {
      /* a class attribute may be written in the column list */
      attr->info.attr_def.data_default =
	pt_check_data_default (parser, attr->info.attr_def.data_default, PT_ATTR_DEFAULT_OWNER (attr));
    }
  for (attr = node->info.create_entity.class_attr_def_list; attr; attr = attr->next)
    {
      attr->info.attr_def.data_default =
	pt_check_data_default (parser, attr->info.attr_def.data_default, PT_DEFAULT_OF_CLASS_ATTRIBUTE);
    }
}

/*
 * pt_check_create_index () - semantic check a create index
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a create index statement
 */

static void
pt_check_create_index (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *name, *prefix_length, *col, *col_expr;
  DB_OBJECT *db_obj;
  int is_partition = DB_NOT_PARTITIONED_CLASS;

  /* check that there trying to create an index on a class */
  name = node->info.index.indexed_class->info.spec.entity_name;

  /* We cannot create index of a class by using synonym names. */
  if (db_find_synonym (name->info.name.original) != NULL)
    {
      PT_ERRORmf (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_A_CLASS, name->info.name.original);
      return;
    }
  else
    {
      /* db_find_synonym () == NULL */
      ASSERT_ERROR ();

      if (er_errid () == ER_SYNONYM_NOT_EXIST)
	{
	  er_clear ();
	}
      else
	{
	  pt_report_no_memory (parser, node);
	  return;
	}
    }

  db_obj = db_find_class (name->info.name.original);
  if (db_obj == NULL)
    {
      PT_ERRORmf (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_A_CLASS, name->info.name.original);
      return;
    }
  else
    {
      /* make sure it's not a virtual class */
      if (db_is_class (db_obj) <= 0)
	{
	  PT_ERRORm (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NO_INDEX_ON_VCLASS);
	  return;
	}
      /* check if this is a partition class */
      if (sm_partitioned_class_type (db_obj, &is_partition, NULL, NULL) != NO_ERROR)
	{
	  PT_ERROR (parser, node, er_msg ());
	  return;
	}

      if (is_partition == DB_PARTITION_CLASS)
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PARTITION_REQUEST);
	  return;
	}

      /* Check if the columns are valid. We only allow expressions and attribute names. The actual expressions will be
       * validated later, we're only interested in the node type */
      for (col = node->info.index.column_names; col != NULL; col = col->next)
	{
	  if (col->node_type != PT_SORT_SPEC)
	    {
	      assert_release (col->node_type == PT_SORT_SPEC);
	      return;
	    }
	  col_expr = col->info.sort_spec.expr;
	  if (col_expr == NULL)
	    {
	      continue;
	    }
	  if (col_expr->node_type == PT_NAME)
	    {
	      /* make sure this is not a parameter */
	      if (col_expr->info.name.meta_class != PT_NORMAL)
		{
		  PT_ERRORmf (parser, col_expr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_INDEX_COLUMN,
			      pt_short_print (parser, col_expr));
		  return;
		}
	    }
	  else if (col_expr->node_type != PT_EXPR)
	    {
	      PT_ERRORmf (parser, col_expr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_INDEX_COLUMN,
			  pt_short_print (parser, col_expr));
	      return;
	    }
	}
      /* make sure we don't mix up index types */

      pt_check_function_index_expr (parser, node);
      if (pt_has_error (parser))
	{
	  return;
	}

      if (node->info.index.function_expr)
	{
	  if (node->info.index.prefix_length || node->info.index.where)
	    {
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_CREATE_INDEX);
	    }
	  return;
	}

      name->info.name.db_object = db_obj;

      /* check that there is only one column to index on */
      pt_check_unique_attr (parser, NULL, node->info.index.column_names, PT_SORT_SPEC);
      if (pt_has_error (parser))
	{
	  return;
	}
      pt_check_user_owns_class (parser, name);
      if (pt_has_error (parser))
	{
	  return;
	}

      prefix_length = node->info.index.prefix_length;
      if (prefix_length)
	{
	  PT_NODE *index_column;

	  if (prefix_length->type_enum != PT_TYPE_INTEGER || prefix_length->info.value.data_value.i == 0)
	    {
	      /*
	       * Parser can read PT_TYPE_BIGINT or PT_TYPE_NUMERIC values
	       * but domain precision is defined as integer.
	       * So, we accept only non-zero values of PT_TYPE_INTEGER.
	       */
	      PT_ERRORmf (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_PREFIX_LENGTH,
			  prefix_length->info.value.text);
	      return;
	    }

	  assert (node->info.index.column_names != NULL);

	  /* check if prefix index is allowed for this type of column */
	  for (index_column = node->info.index.column_names; index_column != NULL; index_column = index_column->next)
	    {
	      PT_NODE *col_dt;

	      if (index_column->node_type != PT_SORT_SPEC || index_column->info.sort_spec.expr == NULL
		  || index_column->info.sort_spec.expr->node_type != PT_NAME)
		{
		  continue;
		}

	      col_dt = index_column->info.sort_spec.expr->data_type;

	      if (col_dt != NULL && PT_HAS_COLLATION (col_dt->type_enum))
		{
		  LANG_COLLATION *lc;

		  lc = lang_get_collation (col_dt->info.data_type.collation_id);

		  assert (lc != NULL);

		  if (!(lc->options.allow_prefix_index))
		    {
		      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_PREFIX_LENGTH_COLLATION,
				  index_column->info.sort_spec.expr->info.name.original);
		      return;
		    }
		}
	    }
	}
    }

  /* if this is a filter index, check that the filter is a valid filter expression. */
  pt_check_filter_index_expr (parser, node->info.index.column_names, node->info.index.where, db_obj);
}


static void
pt_check_alter_synonym (PARSER_CONTEXT * parser, PT_NODE * node)
{
  DB_OBJECT *synonym_obj = NULL;
  DB_OBJECT *owner_obj = NULL;
  const char *name = NULL;
  const char *owner_name = NULL;

  if (parser == NULL || node == NULL)
    {
      return;
    }

  assert (node->node_type == PT_ALTER_SYNONYM);

  /* syntax is not supported. */
  assert (PT_SYNONYM_ACCESS_MODIFIER (node) != PT_PUBLIC);

  /* synonym_name */
  name = PT_NAME_ORIGINAL (PT_SYNONYM_NAME (node));
  assert (name != NULL && *name != '\0');
  if (sm_check_system_class_by_name (name) == true)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_INVALID_NAME, name);
      return;
    }

  /* synonym_owner_name */
  owner_name = PT_NAME_ORIGINAL (PT_SYNONYM_OWNER_NAME (node));
  assert (owner_name != NULL && *owner_name != '\0');
  owner_obj = db_find_user (owner_name);
  if (owner_obj == NULL)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, owner_name);
      return;
    }

  if (ws_is_same_object (owner_obj, Au_user) == false && au_is_dba_group_member (Au_user) == false)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DBA_OR_OWNER_ONLY, "ALTER SYNONYM");
      return;
    }

  /* Check if a synonym exists. */
  synonym_obj = db_find_synonym (name);
  if (synonym_obj == NULL)
    {
      ASSERT_ERROR ();

      if (er_errid () == ER_SYNONYM_NOT_EXIST)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_NOT_EXIST, name);
	}
      else
	{
	  pt_report_no_memory (parser, node);
	}

      return;
    }

  /* synonym_obj != NULL */

  if (PT_SYNONYM_TARGET_NAME (node) == NULL)
    {
      /* If only the comment is changed, PT_SYNONYM_TARGET_NAME (node) can be NULL.
       * If both PT_SYNONYM_TARGET_NAME (node) and PT_SYNONYM_COMMENT (node) are NULL,
       * an error occurred in yyparse() and it should not have come here. */
      assert (PT_SYNONYM_COMMENT (node) != NULL);
    }
  else
    {
      /* PT_SYNONYM_TARGET_NAME (node) != NULL */

      /* target_owner_name */
      if (!PT_SYNONYM_IS_DBLINKED (node))
	{
	  owner_name = PT_NAME_ORIGINAL (PT_SYNONYM_TARGET_OWNER_NAME (node));
	  assert (owner_name != NULL && *owner_name != '\0');
	  owner_obj = db_find_user (owner_name);
	  if (owner_obj == NULL)
	    {
	      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, owner_name);
	      return;
	    }
	}
    }
}

static void
pt_check_create_synonym (PARSER_CONTEXT * parser, PT_NODE * node)
{
  DB_OBJECT *synonym_obj = NULL;
  DB_OBJECT *owner_obj = NULL;
  const char *name = NULL;
  const char *owner_name = NULL;

  if (parser == NULL || node == NULL)
    {
      return;
    }

  assert (node->node_type == PT_CREATE_SYNONYM);

  /* syntax is not supported. */
  assert (PT_SYNONYM_ACCESS_MODIFIER (node) != PT_PUBLIC);

  /* synonym_name */
  name = PT_NAME_ORIGINAL (PT_SYNONYM_NAME (node));
  assert (name != NULL && *name != '\0');
  if (sm_check_system_class_by_name (name) == true)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_INVALID_NAME, name);
      return;
    }

  /* synonym_owner_name */
  owner_name = PT_NAME_ORIGINAL (PT_SYNONYM_OWNER_NAME (node));
  assert (owner_name != NULL && *owner_name != '\0');
  owner_obj = db_find_user (owner_name);
  if (owner_obj == NULL)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, owner_name);
      return;
    }

  if (ws_is_same_object (owner_obj, Au_user) == false && au_is_dba_group_member (Au_user) == false)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DBA_OR_OWNER_ONLY, "CREATE SYNONYM");
      return;
    }

  /* or_replace */
  synonym_obj = db_find_synonym (name);
  if (synonym_obj != NULL)
    {
      if (PT_SYNONYM_OR_REPLACE (node) == FALSE)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_ALREADY_EXIST, name);
	  return;
	}
    }
  else
    {
      /* synonym_obj == NULL */
      ASSERT_ERROR ();

      if (er_errid () == ER_SYNONYM_NOT_EXIST)
	{
	  er_clear ();
	}
      else
	{
	  pt_report_no_memory (parser, node);
	  return;
	}

      /* Check if class exists by name. */
      if (db_find_class (name) != NULL)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_EXISTS, name);
	  return;
	}
      else
	{
	  /* db_find_class () == NULL */
	  ASSERT_ERROR ();

	  if (er_errid () == ER_LC_UNKNOWN_CLASSNAME)
	    {
	      er_clear ();
	    }
	  else
	    {
	      return;
	    }
	}
    }

  /* (synonym_obj != NULL && PT_SYNONYM_OR_REPLACE () == TRUE)
   * || (synonym_obj == NULL && db_find_class () == NULL && er_errid () == ER_LC_UNKNOWN_CLASSNAME) */

  /* target_owner_name */
  if (!PT_SYNONYM_IS_DBLINKED (node))
    {
      owner_name = PT_NAME_ORIGINAL (PT_SYNONYM_TARGET_OWNER_NAME (node));
      assert (owner_name != NULL && *owner_name != '\0');
      owner_obj = db_find_user (owner_name);
      if (owner_obj == NULL)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, owner_name);
	  return;
	}
    }
}

static void
pt_check_drop_synonym (PARSER_CONTEXT * parser, PT_NODE * node)
{
  DB_OBJECT *synonym_obj = NULL;
  DB_OBJECT *owner_obj = NULL;
  const char *name = NULL;
  const char *owner_name = NULL;

  if (parser == NULL || node == NULL)
    {
      return;
    }

  assert (node->node_type == PT_DROP_SYNONYM);

  /* syntax is not supported. */
  assert (PT_SYNONYM_ACCESS_MODIFIER (node) != PT_PUBLIC);

  /* synonym_name */
  name = PT_NAME_ORIGINAL (PT_SYNONYM_NAME (node));
  assert (name != NULL && *name != '\0');
  if (sm_check_system_class_by_name (name) == true)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_INVALID_NAME, name);
      return;
    }

  /* synonym_owner_name */
  owner_name = PT_NAME_ORIGINAL (PT_SYNONYM_OWNER_NAME (node));
  assert (owner_name != NULL && *owner_name != '\0');
  owner_obj = db_find_user (owner_name);
  if (owner_obj == NULL)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, owner_name);
      return;
    }

  if (ws_is_same_object (owner_obj, Au_user) == false && au_is_dba_group_member (Au_user) == false)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DBA_OR_OWNER_ONLY, "DROP SYNONYM");
      return;
    }

  /* if_exists */
  synonym_obj = db_find_synonym (name);
  if (synonym_obj == NULL)
    {
      ASSERT_ERROR ();

      if (er_errid () != ER_SYNONYM_NOT_EXIST)
	{
	  pt_report_no_memory (parser, node);
	  return;
	}

      if (PT_SYNONYM_IF_EXISTS (node) == FALSE)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_NOT_EXIST, name);
	  return;
	}

      er_clear ();
    }

  /* (synonym_obj != NULL) || (synonym_obj == NULL && PT_SYNONYM_IF_EXISTS () == TRUE) */
}

static void
pt_check_rename_synonym (PARSER_CONTEXT * parser, PT_NODE * node)
{
  DB_OBJECT *old_synonym_obj = NULL;
  DB_OBJECT *new_synonym_obj = NULL;
  DB_OBJECT *old_owner_obj = NULL;
  DB_OBJECT *new_owner_obj = NULL;
  const char *old_name = NULL;
  const char *new_name = NULL;
  const char *old_owner_name = NULL;
  const char *new_owner_name = NULL;

  if (parser == NULL || node == NULL)
    {
      return;
    }

  assert (node->node_type == PT_RENAME_SYNONYM);

  /* syntax is not supported. */
  assert (PT_SYNONYM_ACCESS_MODIFIER (node) != PT_PUBLIC);

  /* old_synonym_name */
  old_name = PT_NAME_ORIGINAL (PT_SYNONYM_OLD_NAME (node));
  assert (old_name != NULL && *old_name != '\0');
  if (sm_check_system_class_by_name (old_name) == true)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_INVALID_NAME, old_name);
      return;
    }

  /* old_synonym_owner_name */
  old_owner_name = PT_NAME_ORIGINAL (PT_SYNONYM_OLD_OWNER_NAME (node));
  assert (old_owner_name != NULL && *old_owner_name != '\0');
  old_owner_obj = db_find_user (old_owner_name);
  if (old_owner_obj == NULL)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, old_owner_name);
      return;
    }

  if (ws_is_same_object (old_owner_obj, Au_user) == false && au_is_dba_group_member (Au_user) == false)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DBA_OR_OWNER_ONLY, "RENAME SYNONYM");
      return;
    }

  old_synonym_obj = db_find_synonym (old_name);
  if (old_synonym_obj == NULL)
    {
      ASSERT_ERROR ();

      if (er_errid () == ER_SYNONYM_NOT_EXIST)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_NOT_EXIST, old_name);
	}
      else
	{
	  pt_report_no_memory (parser, node);
	}

      return;
    }

  /* old_synonym_obj != NULL */

  /* new_synonym_name */
  new_name = PT_NAME_ORIGINAL (PT_SYNONYM_NEW_NAME (node));
  assert (new_name != NULL && *new_name != '\0');
  if (sm_check_system_class_by_name (new_name) == true)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_INVALID_NAME, new_name);
      return;
    }

  /* new_synonym_owner_name */
  new_owner_name = PT_NAME_ORIGINAL (PT_SYNONYM_NEW_OWNER_NAME (node));
  assert (new_owner_name != NULL && *new_owner_name != '\0');
  new_owner_obj = db_find_user (new_owner_name);
  if (new_owner_obj == NULL)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, new_owner_name);
      return;
    }

  if (ws_is_same_object (old_owner_obj, new_owner_obj) == false)
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_RENAME_CANNOT_CHANGE_OWNER);
      return;
    }

  new_synonym_obj = db_find_synonym (new_name);
  if (new_synonym_obj != NULL)
    {
      if (ws_is_same_object (old_synonym_obj, new_synonym_obj) == true)
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_RENAME_CANNOT_SAME_NAME);
	  return;
	}

      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SYNONYM_ALREADY_EXIST, new_name);
      return;
    }
  else
    {
      /* new_synonym_obj == NULL */
      ASSERT_ERROR ();

      if (er_errid () == ER_SYNONYM_NOT_EXIST)
	{
	  er_clear ();
	}
      else
	{
	  pt_report_no_memory (parser, node);
	  return;
	}

      /* Check if class exists by name. */
      if (db_find_class (new_name) != NULL)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_EXISTS, new_name);
	  return;
	}
      else
	{
	  ASSERT_ERROR ();

	  if (er_errid () == ER_LC_UNKNOWN_CLASSNAME)
	    {
	      er_clear ();
	    }
	  else
	    {
	      return;
	    }
	}
    }

  /* old_synonym_obj != NULL && new_synonym_obj == NULL && er_errid () == ER_LC_UNKNOWN_CLASSNAME */
}

/*
 * pt_check_sensitivity_label () - static checks of CREATE/ALTER/DROP SENSITIVITY LABEL
 *   return: none
 *   parser(in): parser context
 *   node(in): the statement
 *
 *   Whether a name or a level is registered is checked at execution, since it can change after prepare.
 */
static void
pt_check_sensitivity_label (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_SENSITIVITY_LABEL_INFO *info = &node->info.sensitivity_label;
  PT_NODE *target, *other;

  if (info->level != NULL && info->level->info.value.data_value.i < 1)
    {
      PT_ERRORm (parser, info->level, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SENSITIVITY_LABEL_INVALID_LEVEL);
      return;
    }

  if (node->node_type == PT_ALTER_SENSITIVITY_LABEL && info->new_name == NULL && info->level == NULL
      && info->comment == NULL)
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SENSITIVITY_LABEL_ALTER_NO_OPTION);
      return;
    }

  if (info->kind != PT_SENSITIVITY_LABEL_COLUMN)
    {
      return;
    }

  /* pt_set_user_specified_name () has put the current user on each class name written without an owner, so t.a and
   * <current user>.t.a compare equal */
  for (target = info->target_list; target != NULL; target = target->next)
    {
      for (other = target->next; other != NULL; other = other->next)
	{
	  if (!pt_str_compare (PT_NAME_ORIGINAL (target->info.dot.arg1), PT_NAME_ORIGINAL (other->info.dot.arg1),
			       CASE_INSENSITIVE)
	      && !pt_str_compare (PT_NAME_ORIGINAL (target->info.dot.arg2), PT_NAME_ORIGINAL (other->info.dot.arg2),
				  CASE_INSENSITIVE))
	    {
	      PT_ERRORmf2 (parser, other, MSGCAT_SET_PARSER_SEMANTIC,
			   MSGCAT_SEMANTIC_SENSITIVITY_LABEL_DUPLICATE_COLUMN, PT_NAME_ORIGINAL (other->info.dot.arg2),
			   PT_NAME_ORIGINAL (other->info.dot.arg1));
	      return;
	    }
	}
    }
}

static bool
pt_is_defined_class (PARSER_CONTEXT * parser, PT_NODE * data_type)
{
  if (data_type && data_type->node_type == PT_DATA_TYPE && data_type->type_enum == PT_TYPE_OBJECT)
    {
      PT_NODE *name = data_type->info.data_type.entity;
      if (name && name->node_type == PT_NAME)
	{
	  if (!db_find_class (name->info.name.original))
	    {
	      PT_ERRORmf (parser, data_type, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_DEFINED,
			  name->info.name.original);
	      return false;
	    }
	}
    }

  return true;
}

static PT_TYPE_ENUM
pt_get_type_enum_of_table_column (PARSER_CONTEXT * parser, PT_NODE * data_type)
{
  PT_NODE *table_column = data_type->info.data_type.table_column;
  assert (PT_IS_DOT_NODE (table_column));
  PT_NODE *table_name = table_column->info.dot.arg1;
  PT_NODE *column_name = table_column->info.dot.arg2;
  assert (PT_IS_NAME_NODE (table_name));
  assert (PT_IS_NAME_NODE (column_name));
  const char *table_name_cstr = table_name->info.name.original;
  const char *column_name_cstr = column_name->info.name.original;

  DB_ATTRIBUTE *attr = db_get_attribute_by_name (table_name_cstr, column_name_cstr);
  if (attr == NULL)
    {
      PT_ERRORmf2 (parser, table_column, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNDEFINED_TABLE_COLUMN,
		   table_name_cstr, column_name_cstr);
      return PT_TYPE_NONE;
    }

  DB_DOMAIN *domain = db_attribute_domain (attr);
  assert (domain);
  int db_type = TP_DOMAIN_TYPE (domain);

  return pt_db_to_type_enum ((DB_TYPE) db_type);
}

static bool
pt_is_type_supported_by_sp (PARSER_CONTEXT * parser, PT_TYPE_ENUM & type_enum, PT_NODE * data_type)
{

  if (type_enum == PT_TYPE_NONE && data_type && data_type->type_enum == PT_TYPE_TABLE_COLUMN)
    {
      // type specification of the form <table>.<column>%type
      type_enum = pt_get_type_enum_of_table_column (parser, data_type);
      if (type_enum == PT_TYPE_NONE)
	{
	  return false;
	}
    }

  switch (type_enum)
    {
    case PT_TYPE_SMALLINT:
    case PT_TYPE_INTEGER:
    case PT_TYPE_BIGINT:
    case PT_TYPE_NUMERIC:
    case PT_TYPE_FLOAT:
    case PT_TYPE_DOUBLE:
    case PT_TYPE_CHAR:
    case PT_TYPE_VARCHAR:
    case PT_TYPE_DATE:
    case PT_TYPE_TIME:
    case PT_TYPE_DATETIME:
    case PT_TYPE_TIMESTAMP:
    case PT_TYPE_RESULTSET:
      return true;

    case PT_TYPE_OBJECT:
      return pt_is_defined_class (parser, data_type);

    case PT_TYPE_SET:
    case PT_TYPE_MULTISET:
    case PT_TYPE_SEQUENCE:
      {
	PT_NODE *dt;
	for (dt = data_type; dt; dt = dt->next)
	  {
	    if (!pt_is_defined_class (parser, dt))
	      {
		return false;
	      }
	  }
      }
      return true;

    default:
      return false;
    }
}

static const char *
pt_get_type_name (PT_TYPE_ENUM type_enum, PT_NODE * data_type)
{

  if (type_enum == PT_TYPE_OBJECT)
    {
      if (data_type && data_type->node_type == PT_DATA_TYPE)
	{
	  PT_NODE *dt_name = data_type->info.data_type.entity;
	  if (dt_name && dt_name->node_type == PT_NAME)
	    {
	      return dt_name->info.name.original;
	    }
	}
    }

  return pt_show_type_enum (type_enum);
}

/*
 * pt_evaluate_sp_param_default () - check the DEFAULT of a stored procedure parameter, checked by
 *				     pt_check_data_default (), against the type of the parameter: an expression a DEFAULT
 *				     may not hold, an incoercible type, a type an argument cannot have
 *   return: error code
 *   parser(in): the parser context
 *   default_value_node(in): a PT_DATA_DEFAULT node, checked by pt_check_data_default ()
 *   type_enum(in): the type of the parameter
 *   data_type(in): the data type node of the parameter, or NULL
 */
static int
pt_evaluate_sp_param_default (PARSER_CONTEXT * parser, PT_NODE * default_value_node, PT_TYPE_ENUM type_enum,
			      PT_NODE * data_type)
{
  int error = NO_ERROR;
  PT_NODE *default_value = NULL;
  PT_NODE *dummy = NULL;
  const char *default_value_print = NULL;

  default_value = default_value_node->info.data_default.default_value;
  default_value_print = pt_short_print (parser, default_value);

  if (PT_IS_RESIDUAL_DEFAULT (default_value_node))
    {
      /* evaluated at each call: only its type is checked here, as that of a column DEFAULT is */
      PT_TYPE_ENUM expr_type = default_value_node->info.data_default.expr_type;
      DB_TYPE expr_db_type;

      if (expr_type == PT_TYPE_NONE)
	{
	  expr_type = default_value->type_enum;
	}
      if (!pt_is_cast_valid (expr_type, type_enum))
	{
	  PT_ERRORmf2 (parser, default_value, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
		       default_value_node->info.data_default.expr_text, pt_get_type_name (type_enum, data_type));
	  return ER_FAILED;
	}

      /* its value is passed as the argument a call left out, uncast, so it must be of a type an argument can have */
      expr_db_type = pt_type_enum_to_db (expr_type);
      if (expr_db_type != DB_TYPE_NULL && !jsp_is_param_type_supported (expr_db_type))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_NOT_SUPPORTED_ARG_TYPE, 1, pr_type_name (expr_db_type));
	  PT_ERRORc (parser, default_value, er_msg ());
	  return ER_FAILED;
	}
      return NO_ERROR;
    }

  /* a literal, as written or as the expression folded to it */
  if (default_value->node_type != PT_VALUE)
    {
      PT_ERRORmf (parser, default_value, MSGCAT_SET_PARSER_RUNTIME, MSGCAT_RUNTIME__CAN_NOT_EVALUATE,
		  default_value_print);
      return ER_FAILED;
    }
  dummy = parser_new_node (parser, PT_VALUE);
  error = pt_coerce_value_for_default_value (parser, default_value, dummy, type_enum, data_type, false);
  parser_free_node (parser, dummy);
  if (error != NO_ERROR)
    {
      PT_ERRORmf2 (parser, default_value, MSGCAT_SET_PARSER_SEMANTIC,
		   (error ==
		    ER_IT_DATA_OVERFLOW) ? MSGCAT_SEMANTIC_OVERFLOW_COERCING_TO : MSGCAT_SEMANTIC_CANT_COERCE_TO,
		   default_value_print, pt_get_type_name (type_enum, data_type));
    }

  return error;
}

/*
 * pt_check_default_value_param_for_stored_procedure () - do semantic checks for default value params' invalid form: Out parameter, an expression a DEFAULT may not hold, incoercible type, a type an argument cannot have
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a statement
 */
static int
pt_check_default_value_param_for_stored_procedure (PARSER_CONTEXT * parser, PT_NODE * param)
{
  PT_NODE *default_value_node = NULL;

  default_value_node = param->info.sp_param.default_value =
    pt_check_data_default (parser, param->info.sp_param.default_value, PT_DEFAULT_OF_SP_PARAM);
  if (pt_has_error (parser))
    {
      return ER_FAILED;
    }

  assert (default_value_node != NULL && default_value_node->info.data_default.shared == PT_DEFAULT);

  if (param->info.sp_param.mode != PT_INPUT && param->info.sp_param.mode != PT_NOPUT)
    {
      PT_ERRORmf (parser,
		  param,
		  MSGCAT_SET_PARSER_SEMANTIC,
		  MSGCAT_SEMANTIC_SP_OUT_DEFAULT_ARG_NOT_ALLOWED, pt_short_print (parser, param->info.sp_param.name));
      return ER_FAILED;
    }

  return pt_evaluate_sp_param_default (parser, default_value_node, param->type_enum, param->data_type);
}

/*
 * pt_check_pkg_sp_param_default () - do the semantic checks of pt_check_default_value_param_for_stored_procedure ()
 *				      on the DEFAULT of an IN parameter of a package routine
 *   return: the checked PT_DATA_DEFAULT node, or NULL on an error
 *   parser(in): the parser context
 *   default_value_node(in): a PT_DATA_DEFAULT node
 *   type_enum(in): the type of the parameter
 */
PT_NODE *
pt_check_pkg_sp_param_default (PARSER_CONTEXT * parser, PT_NODE * default_value_node, PT_TYPE_ENUM type_enum)
{
  default_value_node = pt_check_data_default (parser, default_value_node, PT_DEFAULT_OF_SP_PARAM);
  if (pt_has_error (parser))
    {
      return NULL;
    }

  assert (default_value_node != NULL && default_value_node->info.data_default.shared == PT_DEFAULT);

  if (pt_evaluate_sp_param_default (parser, default_value_node, type_enum, NULL) != NO_ERROR)
    {
      return NULL;
    }

  return default_value_node;
}

/*
 * pt_check_create_package ()
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a statement
 */
static void
pt_check_create_package (PARSER_CONTEXT * parser, PT_NODE * node)
{
  DB_OBJECT *owner = NULL;
  PT_NODE *name = node->info.pkg.name;
  const char *owner_name;

  /* a system class name is left unqualified (see pt_set_user_specified_name ()) */
  if (sm_check_system_class_by_name (PT_NAME_ORIGINAL (name)))
    {
      PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SP_PKG_INVALID_NAME,
		   MSGCAT_GET_GLOSSARY_MSG (MSGCAT_GLOSSARY_PACKAGE), PT_NAME_ORIGINAL (name));
      return;
    }

  owner_name = pt_get_qualifier_name (parser, name);
  assert (owner_name != NULL);

  owner = db_find_user (owner_name);
  if (owner == NULL)
    {
      ASSERT_ERROR ();

      if (er_errid () == ER_AU_INVALID_USER)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, owner_name);
	}
      return;
    }

  if (au_is_dba_group_member (Au_user) == false && ws_is_same_object (owner, Au_user) == false)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DBA_OR_OWNER_ONLY,
		  node->info.pkg.for_body ? "CREATE PACKAGE BODY" : "CREATE PACKAGE");
    }
}

/*
 * pt_check_create_stored_procedure () - do semantic checks on the create procedure/function statement
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a statement
 */
static void
pt_check_create_stored_procedure (PARSER_CONTEXT * parser, PT_NODE * node)
{
  int error = NO_ERROR;
  PT_NODE *param = NULL;
  PT_NODE *default_value_node = NULL;
  PT_NODE *default_value = NULL;
  PT_NODE *initial_def_val = NULL;
  int param_count = 0;
  bool has_default_value = false;
  bool is_plcsql = (node->info.sp.body->info.sp_body.lang == SP_LANG_PLCSQL);

  DB_OBJECT *owner = NULL;
  PT_NODE *name = node->info.sp.name;
  const char *owner_name;

  /* a system class name is left unqualified (see pt_set_user_specified_name ()) */
  if (sm_check_system_class_by_name (PT_NAME_ORIGINAL (name)))
    {
      PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SP_PKG_INVALID_NAME,
		   MSGCAT_GET_GLOSSARY_MSG (node->info.sp.type == PT_SP_FUNCTION ? MSGCAT_GLOSSARY_FUNCTION :
					    MSGCAT_GLOSSARY_PROCEDURE), PT_NAME_ORIGINAL (name));
      return;
    }

  owner_name = pt_get_qualifier_name (parser, name);
  if (owner_name)
    {
      owner = db_find_user (owner_name);
      if (owner == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);

	  if (er_errid () == ER_AU_INVALID_USER)
	    {
	      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, owner_name);
	    }
	  return;
	}
      else if (au_is_dba_group_member (Au_user) == false && ws_is_same_object (owner, Au_user) == false)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DBA_OR_OWNER_ONLY,
		      "CREATE PROCEDURE/FUNCTION");
	  return;
	}
    }

  for (param = node->info.sp.param_list; param; param = param->next)
    {
      if (param->type_enum == PT_TYPE_NONE)
	{

	  // only when the param type is of the form <table>.<column>%TYPE
	  assert (param->data_type->type_enum == PT_TYPE_TABLE_COLUMN);

	  if (!is_plcsql)
	    {
	      PT_ERRORm (parser, param, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_ALLOWED_PERCENT_TYPE);
	      return;
	    }
	}

      if (pt_is_type_supported_by_sp (parser, param->type_enum, param->data_type))
	{
	  assert (param->type_enum != PT_TYPE_NONE);
	}
      else
	{
	  if (!pt_has_error (parser))
	    {
	      PT_ERRORmf (parser, param, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_SUPPORTED_SP_ARG_TYPE,
			  pt_get_type_name (param->type_enum, param->data_type));
	    }
	  goto end;
	}

      /* check trailing arguments */
      if (param->info.sp_param.default_value != NULL)
	{
	  has_default_value = true;
	  // check default value
	  error = pt_check_default_value_param_for_stored_procedure (parser, param);
	  if (error != NO_ERROR)
	    {
	      goto end;
	    }
	}
      else
	{
	  // error for non-trailing arguments
	  if (has_default_value)
	    {
	      PT_ERRORmf (parser,
			  param,
			  MSGCAT_SET_PARSER_SEMANTIC,
			  MSGCAT_SEMANTIC_SP_NON_TRAILING_OPTIONAL_PARAMS,
			  pt_short_print (parser, param->info.sp_param.name));
	      goto end;
	    }
	}
    }

  if (node->info.sp.type == PT_SP_FUNCTION)
    {
      if (node->info.sp.ret_type == PT_TYPE_NONE)
	{

	  // only when the return type is of the form <table>.<column>%TYPE
	  assert (node->info.sp.ret_data_type->type_enum == PT_TYPE_TABLE_COLUMN);

	  if (!is_plcsql)
	    {
	      PT_ERRORm (parser, node->info.sp.ret_data_type, MSGCAT_SET_PARSER_SEMANTIC,
			 MSGCAT_SEMANTIC_NOT_ALLOWED_PERCENT_TYPE);
	      return;
	    }
	}

      if (pt_is_type_supported_by_sp (parser, node->info.sp.ret_type, node->info.sp.ret_data_type))
	{
	  assert (node->info.sp.ret_type != PT_TYPE_NONE);
	}
      else
	{
	  if (!pt_has_error (parser))
	    {
	      PT_ERRORmf (parser, node->info.sp.ret_data_type, MSGCAT_SET_PARSER_SEMANTIC,
			  MSGCAT_SEMANTIC_NOT_SUPPORTED_SP_RET_TYPE, pt_get_type_name (node->info.sp.ret_type,
										       node->info.sp.ret_data_type));
	    }
	  goto end;
	}
    }

end:
  return;
}

/*
 * pt_check_drop () - do semantic checks on the drop statement
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a statement
 */
static void
pt_check_drop (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *temp;
  PT_NODE *name;
  const char *entity_name;
  DB_OBJECT *db_obj;
  DB_ATTRIBUTE *attributes;
  PT_FLAT_SPEC_INFO info;
#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
  DB_OBJECT *domain_class;
  char *drop_name_list = NULL;
#endif /* ENABLE_UNUSED_FUNCTION */

  if (node->info.drop.if_exists)
    {
      PT_NODE *prev_node, *free_node, *tmp1, *tmp2;
      prev_node = free_node = node->info.drop.spec_list;

      while ((free_node != NULL) && (free_node->node_type == PT_SPEC))
	{
	  /* check if class name exists. if not, we remove the corresponding node from spec_list. */
	  if ((name = free_node->info.spec.entity_name) != NULL && name->node_type == PT_NAME
	      && (entity_name = name->info.name.original) != NULL)
	    {
	      /* We cannot change the schema of a class by using synonym names. */
	      if (db_find_synonym (entity_name) == NULL)
		{
		  ASSERT_ERROR ();

		  if (er_errid () == ER_SYNONYM_NOT_EXIST)
		    {
		      er_clear ();
		    }
		  else
		    {
		      pt_report_no_memory (parser, node);
		      return;
		    }

		  if ((db_obj = db_find_class_with_purpose (entity_name, true)) != NULL)
		    {
		      prev_node = free_node;
		      free_node = free_node->next;

		      continue;
		    }
		  if (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
		    {
		      pt_report_no_memory (parser, node);	/* the class can exist */
		      return;
		    }
		}

	      /* db_find_synonym () != NULL || db_find_class_with_purpose () == NULL */
	      if (free_node == node->info.drop.spec_list)
		{
		  node->info.drop.spec_list = node->info.drop.spec_list->next;
		  prev_node = free_node->next;
		  parser_free_node (parser, free_node);
		  free_node = node->info.drop.spec_list;
		}
	      else
		{
		  prev_node->next = free_node->next;
		  parser_free_node (parser, free_node);
		  free_node = prev_node->next;
		}
	    }
	  else
	    {
	      prev_node = free_node;
	      free_node = free_node->next;
	    }
	}
      /* For each class, we check if it has previously been placed in spec_list. We also check if every class has a
       * superclass marked with PT_ALL previously placed in spec_list. If any of the two cases above occurs, we mark
       * for deletion the corresponding node in spec_list. Marking is done by setting the entity_name as NULL. */

      if (node->info.drop.spec_list && (node->info.drop.spec_list)->next)
	{
	  tmp1 = (node->info.drop.spec_list)->next;
	  while ((tmp1 != NULL) && (tmp1->node_type == PT_SPEC))
	    {
	      tmp2 = node->info.drop.spec_list;
	      while ((tmp2 != NULL) && (tmp2 != tmp1) && (tmp2->node_type == PT_SPEC))
		{
		  DB_OBJECT *db_obj1, *db_obj2;
		  PT_NODE *name1, *name2;
		  const char *cls_name1, *cls_name2;

		  name1 = tmp1->info.spec.entity_name;
		  name2 = tmp2->info.spec.entity_name;
		  if (name1 && name2)
		    {
		      cls_name1 = name1->info.name.original;
		      cls_name2 = name2->info.name.original;

		      db_obj1 = db_find_class_with_purpose (cls_name1, true);
		      db_obj2 = db_find_class_with_purpose (cls_name2, true);

		      if ((db_obj1 == db_obj2)
			  || ((tmp2->info.spec.only_all == PT_ALL) && db_is_subclass (db_obj1, db_obj2)))
			{
			  parser_free_node (parser, name1);
			  tmp1->info.spec.entity_name = NULL;
			  break;
			}
		    }

		  tmp2 = tmp2->next;
		}

	      tmp1 = tmp1->next;
	    }
	}

      /* now we remove the nodes with entity_name NULL */

      prev_node = free_node = node->info.drop.spec_list;

      while ((free_node != NULL) && (free_node->node_type == PT_SPEC))
	{
	  if ((name = free_node->info.spec.entity_name) == NULL)
	    {
	      if (free_node == node->info.drop.spec_list)
		{
		  node->info.drop.spec_list = node->info.drop.spec_list->next;
		  prev_node = free_node->next;
		  parser_free_node (parser, free_node);
		  free_node = node->info.drop.spec_list;
		}
	      else
		{
		  prev_node->next = free_node->next;
		  parser_free_node (parser, free_node);
		  free_node = prev_node->next;
		}
	    }
	  else
	    {
	      prev_node = free_node;
	      free_node = free_node->next;
	    }
	}
    }
  else
    {
      for (temp = node->info.drop.spec_list; temp && temp->node_type == PT_SPEC; temp = temp->next)
	{
	  if ((name = temp->info.spec.entity_name) != NULL && name->node_type == PT_NAME
	      && (entity_name = name->info.name.original) != NULL)
	    {
	      /* We cannot change the schema of a class by using synonym names. */
	      if (db_find_synonym (entity_name) != NULL)
		{
		  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_DOES_NOT_EXIST,
			      entity_name);
		  return;
		}
	      else
		{
		  /* db_find_synonym () == NULL */
		  ASSERT_ERROR ();

		  if (er_errid () == ER_SYNONYM_NOT_EXIST)
		    {
		      er_clear ();
		    }
		  else
		    {
		      pt_report_no_memory (parser, node);
		      return;
		    }
		}
	    }
	}
    }

  info.spec_parent = NULL;
  info.for_update = true;
  /* Replace each Entity Spec with an Equivalent flat list */
  parser_walk_tree (parser, node, pt_flat_spec_pre, &info, pt_continue_walk, NULL);

  if (node->info.drop.entity_type != PT_MISC_DUMMY || node->info.drop.is_cascade_constraints)
    {
      PT_MISC_TYPE typ = node->info.drop.entity_type;

      /* verify declared class type is correct */
      for (temp = node->info.drop.spec_list; temp && temp->node_type == PT_SPEC; temp = temp->next)
	{
	  if ((name = temp->info.spec.entity_name) != NULL && name->node_type == PT_NAME
	      && (entity_name = name->info.name.original) != NULL && (db_obj = db_find_class (entity_name)) != NULL)
	    {
	      if (typ != PT_MISC_DUMMY)
		{
		  name->info.name.db_object = db_obj;
		  pt_check_user_owns_class (parser, name);
		  if ((typ == PT_CLASS && db_is_class (db_obj) <= 0)
		      || (typ == PT_VCLASS && db_is_vclass (db_obj) <= 0))
		    {
		      PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_A, entity_name,
				   pt_show_misc_type (typ));
		    }
		}

	      if (node->info.drop.is_cascade_constraints && db_is_vclass (db_obj) > 0)
		{
		  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC,
			      MSGCAT_SEMANTIC_VIEW_CASCADE_CONSTRAINTS_NOT_ALLOWED, entity_name);
		}
	    }
	}
    }

  /* for the classes to drop, check if a TEXT attr is defined on the class, and if defined, drop the reference class
   * for the attr */
  for (temp = node->info.drop.spec_list; temp && temp->node_type == PT_SPEC; temp = temp->next)
    {
      if ((name = temp->info.spec.entity_name) != NULL && name->node_type == PT_NAME
	  && (entity_name = name->info.name.original) != NULL && (db_obj = db_find_class (entity_name)) != NULL)
	{
	  attributes = db_get_attributes_force (db_obj);
	  while (attributes)
	    {
	      if (db_attribute_type (attributes) == DB_TYPE_OBJECT)
		{
#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
		  if (sm_has_text_domain (attributes, 0))
		    {
		      domain_class = db_domain_class (db_attribute_domain (attributes));
		      if (drop_name_list != NULL)
			{
			  drop_name_list = pt_append_string (parser, drop_name_list, ",");
			}

		      drop_name_list = pt_append_string (parser, drop_name_list, db_get_class_name (domain_class));
		    }
#endif /* ENABLE_UNUSED_FUNCTION */
		}
	      attributes = db_attribute_next (attributes);
	    }
	}
    }

#if defined (ENABLE_UNUSED_FUNCTION)	/* to disable TEXT */
  if (drop_name_list)
    {
      node->info.drop.internal_stmts =
	pt_append_statements_on_drop_attributes (parser, node->info.drop.internal_stmts, drop_name_list);
      if (node->info.drop.internal_stmts == NULL)
	{
	  PT_ERRORm (parser, temp, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	  return;
	}
    }
#endif /* ENABLE_UNUSED_FUNCTION */
}

/*
 * pt_check_grant_revoke () - do semantic checks on the grant statement
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a statement
 */

static void
pt_check_grant_revoke (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *user;
  const char *username;
  PT_FLAT_SPEC_INFO info;

  bool is_for_spec = true;
  bool is_package = false;
  PT_NODE *auth_cmd_list = node->info.grant.auth_cmd_list;
  const AU_SYSTEM_OBJECT *sys_obj = au_find_system_object (PT_GET_SYSTEM_OBJECT (node));

  while (auth_cmd_list)
    {
      PT_PRIV_TYPE pt_auth = auth_cmd_list->info.auth_cmd.auth_cmd;
      if (pt_auth == PT_EXECUTE_PROCEDURE_PRIV || pt_auth == PT_EXECUTE_PACKAGE_PRIV)
	{
	  is_for_spec = false;
	  is_package = (pt_auth == PT_EXECUTE_PACKAGE_PRIV);
	  break;
	}

      auth_cmd_list = auth_cmd_list->next;
    }

  if (sys_obj != NULL)
    {
      if (node->node_type == PT_GRANT && node->info.grant.grant_option == PT_GRANT_OPTION)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_AU_GRANT_OPTION_NOT_ALLOWED,
		      sys_obj->name);
	}

      for (auth_cmd_list = PT_GET_AUTH_CMD_LIST (node); auth_cmd_list != NULL; auth_cmd_list = auth_cmd_list->next)
	{
	  if ((pt_auth_to_db_auth (auth_cmd_list) & sys_obj->privileges) == 0)
	    {
	      PT_ERRORmf (parser, auth_cmd_list, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_ALLOWED_HERE,
			  pt_show_priv (auth_cmd_list->info.auth_cmd.auth_cmd));
	      break;
	    }
	}
    }
  else if (is_for_spec == true)
    {
      /* Replace each Entity Spec with an Equivalent flat list */
      info.spec_parent = NULL;
      info.for_update = false;
      parser_walk_tree (parser, node, pt_flat_spec_pre, &info, pt_continue_walk, NULL);
    }
  else
    {
      /* check grant option */
      if (node->info.grant.grant_option == PT_GRANT_OPTION)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_AU_GRANT_OPTION_NOT_ALLOWED,
		      is_package ? MSGCAT_GET_GLOSSARY_MSG (MSGCAT_GLOSSARY_PACKAGE) :
		      MSGCAT_GET_GLOSSARY_MSG (MSGCAT_GLOSSARY_PROCEDURE));
	}

      /* check spec_list (procedures/functions or packages) exists */
      for (PT_NODE * procs = node->info.grant.spec_list; procs != NULL; procs = procs->next)
	{
	  // [TODO] Resovle user schema name, built-in package name
	  const char *obj_name = procs->info.name.original;
	  bool exists;
	  if (is_package)
	    {
	      exists = (jsp_is_existing_package (obj_name) != 0);
	    }
	  else
	    {
	      /* a package routine is granted only through its package */
	      MOP sp_mop;
	      int err = jsp_find_standalone_routine (obj_name, (node->node_type == PT_GRANT) ? "GRANT" : "REVOKE",
						     &sp_mop);
	      if (err != NO_ERROR && err != ER_SP_NOT_EXIST)
		{
		  PT_ERRORc (parser, procs, er_msg ());
		  break;
		}
	      er_clear ();
	      exists = (err == NO_ERROR);
	    }
	  if (!exists)
	    {
	      PT_ERRORmf (parser, procs, MSGCAT_SET_PARSER_SEMANTIC,
			  is_package ? MSGCAT_SEMANTIC_PKG_NOT_EXIST : MSGCAT_SEMANTIC_SP_NOT_EXIST, obj_name);
	      break;
	    }
	}
    }

  /* make sure the grantees/revokees exist */
  for ((user = (node->node_type == PT_GRANT ? node->info.grant.user_list : node->info.revoke.user_list)); user;
       user = user->next)
    {
      if (user->node_type == PT_NAME && (username = user->info.name.original) && !db_find_user (username))
	{
	  PT_ERRORmf (parser, user, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, username);
	}
    }
}

/*
 * pt_check_method () - semantic checking for method calls in expressions.
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a statement
 */

static void
pt_check_method (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *target;
  DB_VALUE val;
  const char *method_name;
  DB_OBJECT *class_op;
  DB_METHOD *method = NULL;

  /* Note: it is possible that an error has been raised eariler. An example is that, method_name is NULL due to a
   * connection lost, i.e. db_Connect_status is 0, 'MSGCAT_SEMANTIC_METH_NO_TARGET' is set. So we must check error
   * first. */

  assert (parser != NULL);

  if (pt_has_error (parser))
    {
      return;
    }

  assert (node != NULL && node->info.method_call.method_name != NULL);

  db_make_null (&val);

  /* check if call has a target */
  target = node->info.method_call.on_call_target;
  if (target == NULL)
    {
      if (jsp_is_existing_stored_procedure (node->info.method_call.method_name->info.name.original))
	{
	  return;
	}
      else
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_METH_NO_TARGET);
	  return;
	}
    }

  /* if we have a null target, constant folding has determined we have no target, there is nothing to check. */
  if ((target->node_type == PT_VALUE) && (target->type_enum == PT_TYPE_NULL))
    {
      return;
    }

  if ((!target->data_type) || (!target->data_type->info.data_type.entity))
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_METH_TARGET_NOT_OBJ);
      return;
    }

  if (!(class_op = target->data_type->info.data_type.entity->info.name.db_object))
    {
      PT_INTERNAL_ERROR (parser, "semantic");
      return;
    }

  method_name = node->info.method_call.method_name->info.name.original;
  method = (DB_METHOD *) db_get_method (class_op, method_name);
  if (method == NULL)
    {
      if (er_errid () == ER_OBJ_INVALID_METHOD)
	{
	  er_clear ();
	}

      method = (DB_METHOD *) db_get_class_method (class_op, method_name);
      if (method == NULL)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_METH_DOESNT_EXIST, method_name);
	  return;
	}
      else
	{
	  /* Check to see that they are calling the class method on a class object.  We check the initial value if it
	   * is a parameter knowing that the user could change it at run time.  We probably need to add runtime checks
	   * if we are not already doing this. Also we probably shouldn't get PT_VALUES here now that parameters are
	   * not bound until runtime (but we'll guard against them anyway). */
	  if (((target->node_type != PT_NAME) || (target->info.name.meta_class != PT_PARAMETER)
	       || !pt_eval_path_expr (parser, target, &val) || db_is_instance (db_get_object (&val)) <= 0)
	      && target->node_type != PT_VALUE
	      && (target->data_type->info.data_type.entity->info.name.meta_class != PT_META_CLASS))
	    {
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_METH_MIX_CLASS_INST);
	      return;
	    }
	}
    }
  else
    {
      /* Check to see that they are calling the instance method on an instance object.  We check the initial value if
       * it is a parameter knowing that the user could change it at run time.  We probably need to add runtime checks
       * if we are not already doing this. Also we probably shouldn't get PT_VALUES here now that parameters are not
       * bound until runtime (but we'll guard against them anyway). */
      if (((target->node_type != PT_NAME) || (target->info.name.meta_class != PT_PARAMETER)
	   || !pt_eval_path_expr (parser, target, &val) || db_is_instance (db_get_object (&val)) <= 0)
	  && target->node_type != PT_VALUE
	  && (target->data_type->info.data_type.entity->info.name.meta_class != PT_CLASS))
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_METH_MIX_INST_CLASS);
	  return;
	}
    }

  /* check if number of parameters match */
  if (db_method_arg_count (method) != pt_length_of_list (node->info.method_call.arg_list))
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_METH_ARG_NE_DEFINED);
      return;
    }

}

/*
 * pt_check_truncate () - do semantic checks on the truncate statement
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a statement
 */
static void
pt_check_truncate (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *temp;
  PT_NODE *name;
  PT_FLAT_SPEC_INFO info;
  DB_OBJECT *db_obj;

  /* replace entity spec with an equivalent flat list */
  info.spec_parent = NULL;
  info.for_update = false;
  parser_walk_tree (parser, node, pt_flat_spec_pre, &info, pt_continue_walk, NULL);

  temp = node->info.truncate.spec;
  if (temp && temp->node_type == PT_SPEC)
    {
      const char *cls_nam;

      if ((name = temp->info.spec.entity_name) != NULL && name->node_type == PT_NAME
	  && (cls_nam = name->info.name.original) != NULL)
	{
	  /* We cannot change the schema of a class by using synonym names. */
	  if (db_find_synonym (cls_nam) != NULL)
	    {
	      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_DOES_NOT_EXIST, cls_nam);
	      return;
	    }
	  else
	    {
	      /* db_find_synonym () == NULL */
	      ASSERT_ERROR ();

	      if (er_errid () == ER_SYNONYM_NOT_EXIST)
		{
		  er_clear ();
		}
	      else
		{
		  pt_report_no_memory (parser, node);
		  return;
		}
	    }

	  if ((db_obj = db_find_class (cls_nam)) != NULL)
	    {
	      name->info.name.db_object = db_obj;
	      pt_check_user_owns_class (parser, name);
	      if (db_is_class (db_obj) <= 0)
		{
		  PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_A, cls_nam,
			       pt_show_misc_type (PT_CLASS));
		}
	    }
	}
    }
}

/*
 * pt_check_kill () - do semantic checks on the kill statement
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a statement
 */
static void
pt_check_kill (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *tran_id;

  for (tran_id = node->info.killstmt.tran_id_list; tran_id != NULL; tran_id = tran_id->next)
    {
      if (tran_id->type_enum != PT_TYPE_INTEGER)
	{
	  PT_ERRORm (parser, tran_id, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_TRANSACTION_ID_WANT_INTEGER);
	  break;
	}
    }
}

/*
 * pt_check_alter_serial () - do semantic checks on the alter serial statement
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a statement
 */
static void
pt_check_alter_serial (PARSER_CONTEXT * parser, PT_NODE * node)
{
  DB_OBJECT *serial_class = NULL, *serial_object = NULL;
  DB_IDENTIFIER serial_obj_id;
  DB_OBJECT *owner_object = NULL;
  PT_NODE *start_val = NULL;
  PT_NODE *increment_val = NULL;
  PT_NODE *max_val = NULL;
  PT_NODE *min_val = NULL;
  int cyclic;
  int no_max;
  int no_min;
  int no_cyclic;
  PT_NODE *cached_num_val = NULL;
  int no_cache;
  const char *name = NULL;
  const char *owner_name = NULL;

  OID_SET_NULL (&serial_obj_id);

  assert (node->node_type == PT_ALTER_SERIAL);

  /* find _db_serial class */
  serial_class = sm_find_class (CT_SERIAL_NAME);
  if (serial_class == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_DB_SERIAL_NOT_FOUND, 0);
      return;
    }

  /* serial_name */
  name = node->info.serial.serial_name->info.name.original;
  if (name == NULL)
    {
      assert (sm_check_system_class_by_name (name));
    }

  /* Check if a serial object exists. */
  serial_object = do_get_serial_obj_id (&serial_obj_id, serial_class, name);
  if (serial_object == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_SERIAL_NOT_FOUND, 1, name);
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_RUNTIME, MSGCAT_RUNTIME_RT_SERIAL_NOT_DEFINED, name);
      return;
    }

  switch (node->info.serial.code)
    {
    case PT_SERIAL_OPTION:
      start_val = node->info.serial.start_val;
      increment_val = node->info.serial.increment_val;
      max_val = node->info.serial.max_val;
      min_val = node->info.serial.min_val;
      cyclic = node->info.serial.cyclic;
      no_max = node->info.serial.no_max;
      no_min = node->info.serial.no_min;
      no_cyclic = node->info.serial.no_cyclic;
      cached_num_val = node->info.serial.cached_num_val;
      no_cache = node->info.serial.no_cache;

      if (!start_val && !increment_val && !max_val && !min_val
	  && cyclic == 0 && no_max == 0 && no_min == 0
	  && no_cyclic == 0 && !cached_num_val && no_cache == 0 && node->info.serial.comment == NULL)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SERIAL_ALTER_NO_OPTION, 0);
	  return;
	}
      break;

    case PT_CHANGE_OWNER:
      if (node->info.serial.owner_name == NULL && node->info.serial.comment == NULL)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SERIAL_ALTER_NO_OPTION, 0);
	  return;
	}

      /* serial_owner_name */
      owner_name = node->info.serial.owner_name->info.name.original;
      assert (owner_name != NULL && *owner_name != '\0');
      owner_object = db_find_user (owner_name);
      if (owner_object == NULL)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, owner_name);
	  return;
	}

      if (au_is_dba_group_member (Au_user) == false)
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SERIAL_NOT_OWNER);
	  return;
	}
      break;

    default:
      assert (false);
      break;
    }
}

/*
 * pt_check_one_server_owner () - is the caller authorized for one owner named on a server statement?
 *   return:  false if it raised an error, true otherwise
 *   parser(in): the parser context used to derive the statement
 *   node(in): the statement, for error positioning
 *   owner_name(in): the owner qualifier, or NULL when the statement carries none
 *   statement(in): the statement name to name in the error
 */
static bool
pt_check_one_server_owner (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * owner_name, const char *statement)
{
  const char *name = NULL;
  DB_OBJECT *owner = NULL;
  DB_VALUE owner_val;

  if (owner_name == NULL)
    {
      /* No qualifier, so the caller's own schema. */
      return true;
    }

  assert (owner_name->node_type == PT_NAME);
  name = PT_NAME_ORIGINAL (owner_name);
  assert (name != NULL && *name != '\0');

  owner = db_find_user (name);
  if (owner == NULL)
    {
      assert (er_errid () != NO_ERROR);

      /* Only a name that is not a user is a semantic error. Anything else - a down server, say -
       * is left standing for the execution path, which maps it. */
      if (er_errid () == ER_AU_INVALID_USER)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_USER_IS_NOT_IN_DB, name);
	  return false;
	}
      return true;
    }

  db_make_object (&owner_val, owner);
  if (au_is_server_authorized_user (&owner_val) == false)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DBA_OR_OWNER_ONLY, statement);
      return false;
    }

  return true;
}

/*
 * pt_check_server_owners () - is the caller authorized for the owners named on a dblink server statement?
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a server statement
 *
 * Note: the check sits here rather than in server_find () so that it does not depend on whether the
 * object exists. DROP ... IF EXISTS then still means "skip a missing object", not "skip one the caller
 * is not authorized for". DROP SYNONYM orders its two checks the same way.
 */
static void
pt_check_server_owners (PARSER_CONTEXT * parser, PT_NODE * node)
{
  if (parser == NULL || node == NULL)
    {
      return;
    }

  switch (node->node_type)
    {
    case PT_CREATE_SERVER:
      pt_check_one_server_owner (parser, node, node->info.create_server.owner_name, "CREATE SERVER");
      break;

    case PT_ALTER_SERVER:
      /* Two owners can be named - the one the object sits under, and the one OWNER TO moves it to. */
      if (pt_check_one_server_owner (parser, node, node->info.alter_server.current_owner_name, "ALTER SERVER")
	  && node->info.alter_server.xbits.bit_owner != 0)
	{
	  /* The grammar dereferences owner_name when it sets bit_owner, so it is here. */
	  pt_check_one_server_owner (parser, node, node->info.alter_server.owner_name, "ALTER SERVER OWNER TO");
	}
      break;

    case PT_DROP_SERVER:
      pt_check_one_server_owner (parser, node, node->info.drop_server.owner_name, "DROP SERVER");
      break;

    case PT_RENAME_SERVER:
      pt_check_one_server_owner (parser, node, node->info.rename_server.owner_name, "RENAME SERVER");
      break;

    default:
      assert (false);
      break;
    }
}

/*
 * pt_check_update_stats () - do semantic checks on the UPDATE STATISTICS statement
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   node(in): a statement
 */
static void
pt_check_update_stats (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *class_name_node;
  PT_FLAT_SPEC_INFO info;

  assert (node->node_type == PT_UPDATE_STATS);

  if (node->info.update_stats.all_classes != 0)
    {
      /* The following UPDATE STATISTICS statements do not need to be checked because class names are not used.
       *   - UPDATE STATISTICS ON ALL CLASSES     : (PT_NODE *)->info.update_stats.all_classes == 1
       *   - UPDATE STATISTICS ON CATALOG CLASSES : (PT_NODE *)->info.update_stats.all_classes == -1
       */
      return;
    }

  /* replace entity spec with an equivalent flat list */
  info.spec_parent = NULL;
  info.for_update = false;
  parser_walk_tree (parser, node, pt_flat_spec_pre, &info, pt_continue_walk, NULL);

  for (class_name_node = node->info.update_stats.class_list; class_name_node != NULL;
       class_name_node = class_name_node->next)
    {
      assert (class_name_node->node_type == PT_NAME);
      assert (class_name_node->info.name.original != NULL);

      const char *class_name = class_name_node->info.name.original;

      /* The use of synonyms is not allowed in the update statistics statement. */
      if (db_find_synonym (class_name) != NULL)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_DOES_NOT_EXIST, class_name);
	  return;
	}
      else
	{
	  /* db_find_synonym () == NULL */
	  ASSERT_ERROR ();

	  if (er_errid () == ER_SYNONYM_NOT_EXIST)
	    {
	      er_clear ();
	    }
	  else
	    {
	      pt_report_no_memory (parser, node);
	      return;
	    }
	}
    }
}

/*
 * pt_check_single_valued_node () - looks for names outside an aggregate
 *      which are not in group by list. If it finds one, raises an error
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in/out):
 *   continue_walk(in/out):
 */
static PT_NODE *
pt_check_single_valued_node (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_AGG_CHECK_INFO *info = (PT_AGG_CHECK_INFO *) arg;
  PT_NODE *spec, *arg2, *group, *expr;
  char *node_str;

  *continue_walk = PT_CONTINUE_WALK;

  if (pt_is_aggregate_function (parser, node))
    {
      *continue_walk = PT_LIST_WALK;
    }
  else if (node->node_type == PT_SELECT)
    {
      /* Can not increment level for list portion of walk. Since those queries are not sub-queries of this query.
       * Consequently, we recurse separately for the list leading from a query.  Can't just call
       * pt_to_uncorr_subquery_list() directly since it needs to do a leaf walk and we want to do a full walk on the
       * next list. */
      if (node->next)
	{
	  (void) parser_walk_tree (parser, node->next, pt_check_single_valued_node, info,
				   pt_check_single_valued_node_post, info);
	}

      /* don't get confused by uncorrelated, set-derived subqueries. */
      if (node->info.query.correlation_level == 0 && (spec = node->info.query.q.select.from)
	  && spec->info.spec.derived_table && spec->info.spec.derived_table_type == PT_IS_SET_EXPR)
	{
	  /* no need to dive into the uncorrelated subquery */
	  *continue_walk = PT_STOP_WALK;
	}
      else
	{
	  *continue_walk = PT_LEAF_WALK;
	}

      /* increase query depth as we dive into subqueries */
      info->depth++;
    }
  else
    {
      switch (node->node_type)
	{
	case PT_NAME:
	  *continue_walk = PT_LIST_WALK;

	  if (pt_find_spec (parser, info->from, node) && pt_find_attribute (parser, node, info->group_by) < 0)
	    {
	      if ((!PT_IS_OID_NAME (node) || parser->oid_included != PT_INCLUDE_OID_TRUSTME)
		  && !PT_IS_CLASSOID_NAME (node) && node->info.name.meta_class != PT_METHOD
		  && node->info.name.meta_class != PT_META_ATTR && node->info.name.meta_class != PT_META_CLASS
		  && node->info.name.meta_class != PT_PARAMETER)
		{
		  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_SINGLE_VALUED,
			      pt_short_print (parser, node));
		}
	    }
	  break;

	case PT_DOT_:
	  *continue_walk = PT_LIST_WALK;

	  if ((arg2 = node->info.dot.arg2) && pt_find_spec (parser, info->from, arg2)
	      && (pt_find_attribute (parser, arg2, info->group_by) < 0))
	    {
	      if (!PT_IS_OID_NAME (node->info.dot.arg2) || parser->oid_included != PT_INCLUDE_OID_TRUSTME)
		{
		  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_SINGLE_VALUED,
			      pt_short_print (parser, node));
		}
	    }
	  break;

	case PT_VALUE:
	  /* watch out for parameters of type object--don't walk their data_type list */
	  *continue_walk = PT_LIST_WALK;
	  break;

	case PT_EXPR:
	  if (node->info.expr.op == PT_INST_NUM || node->info.expr.op == PT_ROWNUM || node->info.expr.op == PT_PRIOR
	      || node->info.expr.op == PT_CONNECT_BY_ROOT || node->info.expr.op == PT_SYS_CONNECT_BY_PATH)
	    {
	      if (info->depth == 0)
		{		/* not in subqueries */
		  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_SINGLE_VALUED,
			      pt_short_print (parser, node));
		}
	    }
	  else if (node->info.expr.op == PT_LEVEL || node->info.expr.op == PT_CONNECT_BY_ISCYCLE
		   || node->info.expr.op == PT_CONNECT_BY_ISLEAF)
	    {
	      if (info->depth == 0)
		{		/* not in subqueries */
		  for (group = info->group_by; group; group = group->next)
		    {
		      expr = group->info.sort_spec.expr;
		      if (expr->node_type == PT_EXPR && expr->info.expr.op == node->info.expr.op)
			{
			  break;
			}
		    }
		  if (group == NULL)
		    {
		      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_SINGLE_VALUED,
				  pt_short_print (parser, node));
		    }
		}
	    }
	  else
	    {
	      unsigned int save_custom;

	      save_custom = parser->custom_print;	/* save */

	      parser->custom_print |= PT_CONVERT_RANGE;
	      node_str = parser_print_tree (parser, node);

	      for (group = info->group_by; group; group = group->next)
		{
		  expr = group->info.sort_spec.expr;
		  if (expr->node_type == PT_EXPR && pt_str_compare_print (node_str, expr->alias_print) == 0)
		    {
		      /* find matched expression */
		      *continue_walk = PT_LIST_WALK;
		      break;
		    }
		}

	      parser->custom_print = save_custom;	/* restore */
	    }
	  break;

	default:
	  break;
	}
    }

  return node;
}

/*
 * pt_check_single_valued_node_post () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in/out):
 *   continue_walk(in/out):
 */
static PT_NODE *
pt_check_single_valued_node_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_AGG_CHECK_INFO *info = (PT_AGG_CHECK_INFO *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (node->node_type == PT_SELECT)
    {
      info->depth--;		/* decrease query depth */
    }

  return node;
}

/*
 * pt_check_into_clause_for_static_sql ()
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   qry(in): a SELECT/UNION/INTERSECTION/DIFFERENCE statement
 */
static void
pt_check_into_clause_for_static_sql (PARSER_CONTEXT * parser, PT_NODE * qry, int into_cnt)
{
  // set external into labels in parser context
  int i = 0;
  int is_fail = 1;
  PT_NODE *into = qry->info.query.into_list;

  char **external_into_label = (char **) malloc (into_cnt * sizeof (char *));
  if (external_into_label == NULL)
    {
      goto error_exit;
    }

  for (i = 0; i < into_cnt; i++)
    {
      external_into_label[i] = strdup (into->info.name.original);
      if (external_into_label[i] == NULL)
	{
	  goto error_exit;
	}
      into = into->next;
    }
  is_fail = 0;

error_exit:
  if (is_fail == 1)
    {
      // clear memory
      if (external_into_label)
	{
	  for (--i; i >= 0; i--)
	    {
	      free (external_into_label[i]);
	    }
	  free (external_into_label);
	  external_into_label = NULL;
	}

      PT_ERRORm (parser, qry, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      into_cnt = 0;
    }

  parser->external_into_label_cnt = into_cnt;
  parser->external_into_label = external_into_label;

  parser_free_tree (parser, qry->info.query.into_list);
  qry->info.query.into_list = NULL;
}

/*
 * pt_semi_anti_ref_info - context for detecting column references to a spec
 */
typedef struct pt_semi_anti_ref_info PT_SEMI_ANTI_REF_INFO;
struct pt_semi_anti_ref_info
{
  UINTPTR inner_id;		/* spec id of the semi/anti inner */
  PT_NODE *from_list;		/* the local from-list; qualifies what counts as a local "outer" ref */
  bool found_inner;		/* a reference to the inner spec was found */
  bool found_outer;		/* a reference to a local from-list spec other than the inner was found */
  bool skip_nested_for_outer_gate;	/* outer-gate: do not descend into nested subqueries (their refs are not
					   modelled by the freeze). ANTI-leak check leaves this false and keeps descending. */
};

/*
 * pt_spec_id_in_from () - true iff spec_id belongs to a spec in the local from-list
 */
static bool
pt_spec_id_in_from (PT_NODE * from_list, UINTPTR spec_id)
{
  PT_NODE *s;

  for (s = from_list; s != NULL; s = s->next)
    {
      if (s->info.spec.id == spec_id)
	{
	  return true;
	}
    }
  return false;
}

/*
 * pt_semi_anti_ref_pre () - walk helper: classify PT_NAME references as inner/outer.
 *      "outer" is restricted to specs of the local from-list so that the semantic gate matches
 *      the optimizer's local dep-set freeze; references reaching into a nested subquery (whose
 *      specs are neither the inner nor a local from-list spec) do not count as a local outer.
 */
static PT_NODE *
pt_semi_anti_ref_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_SEMI_ANTI_REF_INFO *info = (PT_SEMI_ANTI_REF_INFO *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (info->skip_nested_for_outer_gate
      && (node->node_type == PT_SELECT
	  || node->node_type == PT_UNION || node->node_type == PT_DIFFERENCE || node->node_type == PT_INTERSECTION))
    {
      /* outer-gate: nested-subquery ref not modelled by the freeze; skip subtree, keep walking siblings */
      *continue_walk = PT_LIST_WALK;
      return node;
    }

  if (node->node_type == PT_NAME && node->info.name.spec_id != 0)
    {
      if (node->info.name.spec_id == info->inner_id)
	{
	  info->found_inner = true;
	}
      else if (pt_spec_id_in_from (info->from_list, node->info.name.spec_id))
	{
	  info->found_outer = true;
	}
    }

  return node;
}

/*
 * pt_semi_anti_conjunct_pre () - classify one ON leaf conjunct: inner ref, nested query, distinct outers, other specs.
 */
PT_NODE *
pt_semi_anti_conjunct_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_SEMI_ANTI_CONJUNCT_INFO *info = (PT_SEMI_ANTI_CONJUNCT_INFO *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (node->node_type == PT_SELECT
      || node->node_type == PT_UNION || node->node_type == PT_DIFFERENCE || node->node_type == PT_INTERSECTION)
    {
      /* nested query disqualifies a direct join conjunct; skip subtree, keep walking siblings */
      info->has_nested = true;
      *continue_walk = PT_LIST_WALK;
      return node;
    }

  if (node->node_type == PT_DATA_TYPE)
    {
      /* the names in a data type are class names, not references */
      *continue_walk = PT_LIST_WALK;
      return node;
    }

  if (node->node_type == PT_NAME && node->info.name.spec_id != 0)
    {
      if (node->info.name.spec_id == info->inner_id)
	{
	  info->found_inner = true;
	}
      else if (pt_spec_id_in_from (info->from_list, node->info.name.spec_id))
	{
	  if (info->outer_id == 0)
	    {
	      info->outer_id = node->info.name.spec_id;
	    }
	  else if (info->outer_id != node->info.name.spec_id)
	    {
	      info->multi_outer = true;
	    }
	}
      else
	{
	  info->found_other = true;
	}
    }

  return node;
}

/*
 * pt_semi_anti_has_direct_join_conjunct () - true iff the given ON conjunct directly links the inner to a
 *      single local-outer table. A pre-CNF ON is a PT_AND expression tree, split into conjuncts here by
 *      recursive PT_AND descent (AND = expression nesting). The leaf walk isolates ->next, so a caller may
 *      also pass a single element of a CNF ->next list (e.g. an already-CNF'd subquery WHERE reused as an ON
 *      condition). A qualifying conjunct references the inner and exactly one local-outer spec, with no
 *      nested query and no third table.
 */
bool
pt_semi_anti_has_direct_join_conjunct (PARSER_CONTEXT * parser, PT_NODE * cond, UINTPTR inner_id, PT_NODE * from_list)
{
  PT_SEMI_ANTI_CONJUNCT_INFO info;

  if (cond == NULL)
    {
      return false;
    }

  if (cond->node_type == PT_EXPR && cond->info.expr.op == PT_AND)
    {
      return (pt_semi_anti_has_direct_join_conjunct (parser, cond->info.expr.arg1, inner_id, from_list)
	      || pt_semi_anti_has_direct_join_conjunct (parser, cond->info.expr.arg2, inner_id, from_list));
    }

  info.inner_id = inner_id;
  info.from_list = from_list;
  info.found_inner = false;
  info.has_nested = false;
  info.outer_id = 0;
  info.multi_outer = false;
  info.found_other = false;

  /* inspect only THIS conjunct: detach ->next so the walk cannot spill into sibling conjuncts when a caller
   * passes one element of a CNF list. or_next stays (OR alternatives still seen); no-op for a pre-CNF tree. */
  {
    PT_NODE *save_next = cond->next;
    cond->next = NULL;
    (void) parser_walk_tree (parser, cond, pt_semi_anti_conjunct_pre, &info, NULL, NULL);
    cond->next = save_next;
  }

  return info.found_inner && !info.has_nested && info.outer_id != 0 && !info.multi_outer;
}

/*
 * pt_mark_click_counter_targets () - mark the specs whose rows the click counters of a SELECT list change
 *   return:  none
 *   parser(in): the parser context
 *   select(in): a select statement
 *
 * Note: mq_translate_tree () checks UPDATE on the marked specs, and mq_translate_helper () rejects a click counter
 *       whose target spec at the end of the translation is not marked.
 */
static void
pt_mark_click_counter_targets (PARSER_CONTEXT * parser, PT_NODE * select)
{
  PT_NODE *from = select->info.query.q.select.from;
  PT_NODE *col, *spec, *top_spec, *entity;
  bool is_path_spec;

  for (col = select->info.query.q.select.list; col != NULL; col = col->next)
    {
      if (col->node_type != PT_EXPR || (col->info.expr.op != PT_INCR && col->info.expr.op != PT_DECR))
	{
	  continue;
	}

      spec = pt_find_click_counter_spec (parser, select, col->info.expr.arg1);
      if (spec == NULL)
	{
	  goto not_permitted;
	}

      is_path_spec = true;
      for (top_spec = from; top_spec != NULL; top_spec = top_spec->next)
	{
	  if (top_spec == spec)
	    {
	      is_path_spec = false;
	      break;
	    }
	  if (pt_find_entity (parser, top_spec->info.spec.path_entities, spec->info.spec.id) == spec)
	    {
	      break;
	    }
	}

      if (top_spec != NULL && top_spec->info.spec.meta_class == PT_META_CLASS)
	{
	  if (!is_path_spec)
	    {
	      goto not_permitted;
	    }
	  /* mq_translate_tree () checks the path specs of a class spec (FROM CLASS) only when the class spec is marked */
	  top_spec->info.spec.flag = (PT_SPEC_FLAG) (top_spec->info.spec.flag | PT_SPEC_FLAG_CLICK_COUNTER_TARGET);
	}

      /* the mark of a path spec is not moved to the base specs of a view, so a path to a view object is rejected */
      for (entity = spec->info.spec.flat_entity_list; is_path_spec && entity != NULL; entity = entity->next)
	{
	  if (db_is_vclass (entity->info.name.db_object) > 0)
	    {
	      goto not_permitted;
	    }
	}

      spec->info.spec.flag = (PT_SPEC_FLAG) (spec->info.spec.flag | PT_SPEC_FLAG_CLICK_COUNTER_TARGET);
    }

  return;

not_permitted:
  PT_ERRORf (parser, col, "Attribute of derived class is not permitted in %s()",
	     (col->info.expr.op == PT_INCR ? "INCR" : "DECR"));
}

/*
 * pt_semi_anti_do_not_fold_pre () - walk helper: set the do_not_fold flag of each expression of an ON condition
 *      that is not a constant, and mark the ones it sets with semi_anti_do_not_fold.
 */
static PT_NODE *
pt_semi_anti_do_not_fold_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if ((node->node_type == PT_EXPR || node->node_type == PT_FUNCTION) && !node->flag.do_not_fold
      && !pt_is_const_expr_node (node))
    {
      node->flag.do_not_fold = 1;
      node->flag.semi_anti_do_not_fold = 1;
    }

  return node;
}

/*
 * pt_check_semi_anti_join () - enforce v1 SEMI/ANTI JOIN semantic rules:
 *      (1) the ON predicate must reference the outer (left) side;
 *      (2) inner columns may not be referenced outside the join's own ON predicate.
 *   return:  none
 *   parser(in): the parser context
 *   stmt(in): a select, update, delete or insert statement
 *
 * Note: an UPDATE or DELETE is turned into a SELECT by pt_to_upd_del_query () only when its XASL is built,
 *       after the semantic check, so the rules are checked on the statement itself. Of an INSERT, only the ON
 *       DUPLICATE KEY UPDATE is checked: pt_bind_names () binds it in the scope of the SELECT's FROM, and the
 *       SELECT is checked on its own.
 */
static void
pt_check_semi_anti_join (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  PT_NODE *spec, *from, *connect_by = NULL;
  PT_NODE *targets[9];
  int target_cnt;

  if (stmt == NULL)
    {
      return;
    }

  /* the local from-list and the clauses in which the inner may not be referenced */
  switch (stmt->node_type)
    {
    case PT_SELECT:
      from = stmt->info.query.q.select.from;
      connect_by = stmt->info.query.q.select.connect_by;
      targets[0] = stmt->info.query.q.select.list;
      targets[1] = stmt->info.query.q.select.where;
      targets[2] = stmt->info.query.q.select.group_by;
      targets[3] = stmt->info.query.q.select.having;
      targets[4] = stmt->info.query.order_by;
      targets[5] = stmt->info.query.q.select.connect_by;
      targets[6] = stmt->info.query.q.select.start_with;
      targets[7] = stmt->info.query.orderby_for;
      targets[8] = stmt->info.query.q.select.with_increment;
      target_cnt = 9;
      break;

    case PT_UPDATE:
      /* the assignment list covers both sides: SET u.w = ... names the inner on its lhs */
      from = stmt->info.update.spec;
      targets[0] = stmt->info.update.assignment;
      targets[1] = stmt->info.update.search_cond;
      targets[2] = stmt->info.update.order_by;
      targets[3] = stmt->info.update.orderby_for;
      target_cnt = 4;
      break;

    case PT_DELETE:
      from = stmt->info.delete_.spec;
      targets[0] = stmt->info.delete_.search_cond;
      target_cnt = 1;
      break;

    case PT_INSERT:
      if (!PT_IS_SELECT (stmt->info.insert.value_clauses->info.node_list.list))
	{
	  return;
	}
      from = stmt->info.insert.value_clauses->info.node_list.list->info.query.q.select.from;
      targets[0] = stmt->info.insert.odku_assignments;
      target_cnt = 1;
      break;

    default:
      return;
    }

  for (spec = from; spec != NULL; spec = spec->next)
    {
      if (spec->info.spec.join_type != PT_JOIN_SEMI && spec->info.spec.join_type != PT_JOIN_ANTI)
	{
	  continue;
	}

      /* v1: SEMI/ANTI JOIN is NL-inner only and does not compose with CONNECT BY -- the hierarchical
         traversal bypasses the NL semi/anti inner handling and yields wrong results, so reject it here
         instead of silently producing them. */
      if (connect_by != NULL)
	{
	  PT_ERRORm (parser, spec, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SEMI_ANTI_JOIN_NOT_WITH_CONNECT_BY);
	  continue;
	}

      /* (1) ON must reference a local-outer from-list spec (matches the optimizer's local dep-set freeze) */
      {
	PT_SEMI_ANTI_REF_INFO info;
	info.inner_id = spec->info.spec.id;
	info.from_list = from;
	info.found_inner = false;
	info.found_outer = false;
	info.skip_nested_for_outer_gate = true;	/* nested-subquery refs not modelled by the freeze */

	if (spec->info.spec.on_cond != NULL)
	  {
	    (void) parser_walk_tree (parser, spec->info.spec.on_cond, pt_semi_anti_ref_pre, &info, NULL, NULL);
	  }

	/* require a direct 2-node inner<->local-outer join conjunct (the only shape the optimizer freeze
	 * models); reject nested-subquery-only and n>=3-table-only outer refs. The SELECT of an INSERT passed this
	 * before constant folding, which may since have reduced the ON to a constant. */
	if (stmt->node_type != PT_INSERT
	    && (spec->info.spec.on_cond == NULL || !info.found_outer
		|| !pt_semi_anti_has_direct_join_conjunct (parser, spec->info.spec.on_cond, spec->info.spec.id, from)))
	  {
	    PT_ERRORm (parser, spec, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SEMI_ANTI_JOIN_NEEDS_OUTER_PRED);
	    continue;
	  }
      }

      /* a create/alter view and a trigger store the query printed after the semantic check, and each use checks (1) on
       * that text again: keep the ON condition as written (CBRD-28792). a trigger also runs that query, so
       * pt_compile_trigger_stmt () clears the flags after printing it */
      if (stmt->flag.do_not_replace_orderby || parser->flag.is_parsing_trigger)
	{
	  (void) parser_walk_tree (parser, spec->info.spec.on_cond, pt_semi_anti_do_not_fold_pre, NULL, NULL, NULL);
	}

      /* (2) inner cols allowed only in this join's own ON; scan the statement's clauses, sibling ON and derived tables.
       * both forms stop scanning the inner early -- ANTI survives only when it fetched nothing at all, and
       * SEMI stops at the first match -- so which inner row (if any) is left behind is a plan artifact.
       * exposing its columns outside the ON would make the answer depend on the access path. */
      {
	PT_SEMI_ANTI_REF_INFO info;
	PT_NODE *other, *t_node;
	int i;

	info.inner_id = spec->info.spec.id;
	info.from_list = from;
	info.found_inner = false;
	info.found_outer = false;
	info.skip_nested_for_outer_gate = false;	/* the leak check must descend into subqueries */

	for (i = 0; i < target_cnt && !info.found_inner; i++)
	  {
	    if (targets[i] != NULL)
	      {
		(void) parser_walk_tree (parser, targets[i], pt_semi_anti_ref_pre, &info, NULL, NULL);
	      }
	  }

	/* Check derived tables and other specs' ON conditions; only this spec's own ON is exempt. This spec's own
	 * derived table is skipped as well: it cannot refer to this spec, and the names bound to this spec in it
	 * are the column definitions of a JSON_TABLE or a DBLink table. */
	for (other = from; other != NULL && !info.found_inner; other = other->next)
	  {
	    if (other == spec)
	      {
		continue;
	      }
	    if (other->info.spec.on_cond != NULL)
	      {
		(void) parser_walk_tree (parser, other->info.spec.on_cond, pt_semi_anti_ref_pre, &info, NULL, NULL);
	      }
	    if (!info.found_inner && other->info.spec.derived_table != NULL)
	      {
		(void) parser_walk_tree (parser, other->info.spec.derived_table, pt_semi_anti_ref_pre, &info, NULL,
					 NULL);
	      }
	  }

	/* a DELETE target names the inner as a whole (DELETE u FROM t SEMI JOIN u ...): the rows it would delete
	 * are the ones the scan happened to stop at */
	if (stmt->node_type == PT_DELETE)
	  {
	    for (t_node = stmt->info.delete_.target_classes; t_node != NULL && !info.found_inner; t_node = t_node->next)
	      {
		if (pt_find_spec_in_statement (parser, stmt, t_node) == spec)
		  {
		    info.found_inner = true;
		  }
	      }
	  }

	if (info.found_inner)
	  {
	    PT_ERRORmf (parser, spec, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SEMI_ANTI_JOIN_RHS_NOT_ALLOWED,
			spec->info.spec.range_var ? spec->info.spec.range_var->info.name.original : "");
	  }
      }
    }
}

/*
 * pt_check_into_clause_in_set_operand () - parser_walk_tree function to reject INTO clause
 *                                          in an operand of a set operation of a static SQL
 *   return:  node
 *   parser(in): the parser context
 *   node(in): a node of the statement
 *
 * Note: INTO variables of PL/CSQL can receive only the final result of the query
 */
static PT_NODE *
pt_check_into_clause_in_set_operand (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *operands[2];
  int i;

  if (!PT_IS_UNION (node) && !PT_IS_INTERSECTION (node) && !PT_IS_DIFFERENCE (node))
    {
      return node;
    }

  operands[0] = node->info.query.q.union_.arg1;
  operands[1] = node->info.query.q.union_.arg2;
  for (i = 0; i < 2; i++)
    {
      if (operands[i] != NULL && operands[i]->node_type == PT_SELECT && operands[i]->info.query.into_list != NULL)
	{
	  PT_ERRORm (parser, operands[i], MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SELECT_INTO_IN_SET_OPERAND);
	  *continue_walk = PT_STOP_WALK;
	  break;
	}
    }

  return node;
}

/*
 * pt_check_into_clause () - check arity of any into_clause
 *                           equals arity of query
 *   return:  none
 *   parser(in): the parser context used to derive the statement
 *   qry(in): a SELECT/UNION/INTERSECTION/DIFFERENCE statement
 */
static void
pt_check_into_clause (PARSER_CONTEXT * parser, PT_NODE * qry)
{
  PT_NODE *into;
  int tgt_cnt, col_cnt;

  assert (parser != NULL);

  if (!qry)
    return;

  if (!(into = qry->info.query.into_list))
    return;

  if (qry->info.query.is_subquery != 0)
    {
      /* current query execution mechanism can not handle select_into inside subqueries, since only the results of
       * the main query are available on the client, where the select_into assignment is done
       */
      PT_ERRORm (parser, qry, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SELECT_INTO_IN_SUBQUERY);
    }

  tgt_cnt = pt_length_of_list (into);
  col_cnt = pt_length_of_select_list (pt_get_select_list (parser, qry), EXCLUDE_HIDDEN_COLUMNS);
  if (tgt_cnt != col_cnt)
    {
      if (parser->flag.is_parsing_static_sql == 1 && tgt_cnt == 1)
	{
	  // OK. the single target can be a record
	}
      else
	{
	  PT_ERRORmf2 (parser, into, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_COL_CNT_NE_INTO_CNT, col_cnt, tgt_cnt);
	}
    }

  if (parser->flag.is_parsing_static_sql == 1)
    {
      pt_check_into_clause_for_static_sql (parser, qry, tgt_cnt);
    }
}

static int
pt_normalize_path (PARSER_CONTEXT * parser, REFPTR (char, c))
{
  std::string normalized_path;

  int error_code = db_json_normalize_path_string (c, normalized_path);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  char *normalized = (char *) parser_alloc (parser, (int) (normalized_path.length () + 1) * sizeof (char));
  strcpy (normalized, normalized_path.c_str ());
  c = normalized;
  return NO_ERROR;
}

static int
pt_json_str_codeset_normalization (PARSER_CONTEXT * parser, REFPTR (char, c))
{
  DB_VALUE res_str, temp;
  db_make_string (&temp, c);

  int error_code = db_string_convert_to (&temp, &res_str, INTL_CODESET_UTF8, LANG_COLL_UTF8_BINARY);
  if (error_code != NO_ERROR)
    {
      pr_clear_value (&res_str);
      ASSERT_ERROR ();
      return error_code;
    }

  c = (char *) parser_alloc (parser, db_get_string_size (&res_str));
  strcpy (c, db_get_string (&res_str));

  pr_clear_value (&res_str);
  return NO_ERROR;
}

/*
 * pt_check_json_table_node () - check json_table's paths and type check ON_ERROR & ON_EMPTY
 *
 *   return:  NO_ERROR or ER_JSON_INVALID_PATH
 *   node(in): json_table node
 */
static int
pt_check_json_table_node (PARSER_CONTEXT * parser, PT_NODE * node)
{
  assert (node != NULL && node->node_type == PT_JSON_TABLE_NODE);

  int error_code = pt_json_str_codeset_normalization (parser, node->info.json_table_node_info.path);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  error_code = pt_normalize_path (parser, node->info.json_table_node_info.path);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  for (PT_NODE * col = node->info.json_table_node_info.columns; col; col = col->next)
    {
      PT_JSON_TABLE_COLUMN_INFO & col_info = col->info.json_table_column_info;
      if (col_info.on_empty.m_behavior == JSON_TABLE_DEFAULT_VALUE)
	{
	  assert (col_info.on_empty.m_default_value != NULL);

	  if (DB_IS_STRING (col_info.on_empty.m_default_value))
	    {
	      error_code = db_json_convert_to_utf8 (col_info.on_empty.m_default_value);
	      if (error_code != NO_ERROR)
		{
		  return NO_ERROR;
		}
	    }

	  TP_DOMAIN *domain = pt_xasl_node_to_domain (parser, col);
	  if (domain == NULL)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      return error_code;
	    }
	  TP_DOMAIN_STATUS status_cast =
	    tp_value_cast (col_info.on_empty.m_default_value, col_info.on_empty.m_default_value, domain, false);
	  if (status_cast != DOMAIN_COMPATIBLE)
	    {
	      return tp_domain_status_er_set (status_cast, ARG_FILE_LINE, col_info.on_empty.m_default_value, domain);
	    }
	}

      if (col_info.on_error.m_behavior == JSON_TABLE_DEFAULT_VALUE)
	{
	  assert (col_info.on_error.m_default_value != NULL);

	  if (DB_IS_STRING (col_info.on_error.m_default_value))
	    {
	      error_code = db_json_convert_to_utf8 (col_info.on_error.m_default_value);
	      if (error_code != NO_ERROR)
		{
		  return NO_ERROR;
		}
	    }

	  TP_DOMAIN *domain = pt_xasl_node_to_domain (parser, col);
	  if (domain == NULL)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      return error_code;
	    }
	  TP_DOMAIN_STATUS status_cast =
	    tp_value_cast (col_info.on_error.m_default_value, col_info.on_error.m_default_value, domain, false);
	  if (status_cast != DOMAIN_COMPATIBLE)
	    {
	      return tp_domain_status_er_set (status_cast, ARG_FILE_LINE, col_info.on_error.m_default_value, domain);
	    }
	}

      if (col_info.func == JSON_TABLE_ORDINALITY)
	{
	  // ORDINALITY columns do not have a path
	  assert (col_info.path == NULL);
	  continue;
	}
      error_code = pt_normalize_path (parser, col_info.path);
      if (error_code)
	{
	  return error_code;
	}
    }

  for (PT_NODE * nested_col = node->info.json_table_node_info.nested_paths; nested_col; nested_col = nested_col->next)
    {
      error_code = pt_check_json_table_node (parser, nested_col);
      if (error_code)
	{
	  return error_code;
	}
    }
  return NO_ERROR;
}

/*
 * pt_semantic_check_local () - checks semantics on a particular statement
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
pt_semantic_check_local (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  SEMANTIC_CHK_INFO *info = (SEMANTIC_CHK_INFO *) arg;
  PT_NODE *next, *top_node = info->top_node;
  PT_NODE *orig = node;
  PT_NODE *t_node;
  PT_NODE *entity, *derived_table;
  PT_ASSIGNMENTS_HELPER ea;
  STATEMENT_SET_FOLD fold_as;
  PT_FUNCTION_INFO *func_info_p = NULL;

  assert (parser != NULL);

  if (!node)
    return NULL;

  next = node->next;
  node->next = NULL;

  switch (node->node_type)
    {
      /* Every type of node that can appear at the highest level should be listed here, unless no semantic check is
       * required. */
    case PT_DELETE:
      if (top_node->flag.cannot_prepare == 1)
	{
	  node->flag.cannot_prepare = 1;
	}

      entity = NULL;

      /* Make sure that none of the classes that are subject for delete is a derived table */
      t_node = node->info.delete_.target_classes;

      if (t_node == NULL)
	{
	  /* this is not a multi-table delete; check all specs for derived tables */
	  entity = node->info.delete_.spec;

	  while (entity)
	    {
	      assert (entity->node_type == PT_SPEC);

	      if (entity->info.spec.derived_table != NULL)
		{
		  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DELETE_DERIVED_TABLE);
		  break;
		}
	    }
	}
      else
	{
	  /* multi-table delete */
	  while (t_node)
	    {
	      entity = pt_find_spec_in_statement (parser, node, t_node);

	      if (entity == NULL)
		{
		  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_RESOLUTION_FAILED,
			      t_node->info.name.original);
		  break;
		}

	      /* The target of a remote sink has the derived shape, to take its columns. */
	      if (entity->info.spec.derived_table != NULL
		  && !PT_DBLINK_DML_IS_SINK (entity->info.spec.remote_server_name))
		{
		  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DELETE_DERIVED_TABLE);
		  break;
		}

	      t_node = t_node->next;
	    }
	}

      /* inner columns of a SEMI / ANTI JOIN may not be filtered on, nor the inner deleted */
      pt_check_semi_anti_join (parser, node);

      node = pt_semantic_type (parser, node, info);
      break;

    case PT_INSERT:
      if (top_node && top_node->flag.cannot_prepare == 1)
	{
	  node->flag.cannot_prepare = 1;
	}

      if (node->info.insert.into_var != NULL && node->info.insert.value_clauses->next != NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DO_INSERT_TOO_MANY, 0);
	  if (!pt_has_error (parser))
	    {
	      PT_ERRORc (parser, node, db_error_string (3));
	    }
	  break;
	}

      if (node->info.insert.odku_assignments != NULL)
	{
	  node = pt_check_odku_assignments (parser, node);
	  if (node == NULL || pt_has_error (parser))
	    {
	      break;
	    }

	  /* inner columns of a SEMI / ANTI JOIN in the SELECT may not be assigned from */
	  pt_check_semi_anti_join (parser, node);
	}

      /* Flag streaming LOB source nodes that are the direct value for an internal LOB column before
       * pt_semantic_type () runs constant folding.  Only these direct INSERT values may produce streaming markers. */
      if (node != NULL && node->info.insert.value_clauses != NULL)
	{
	  PT_NODE *value_clause;

	  for (value_clause = node->info.insert.value_clauses; value_clause != NULL; value_clause = value_clause->next)
	    {
	      if (value_clause->info.node_list.list_type == PT_IS_VALUE)
		{
		  pt_mark_direct_internal_lob_values (parser, node->info.insert.attr_list,
						      value_clause->info.node_list.list);
		}
	    }
	}
      pt_allow_direct_internal_lob_file_dml_prepare (parser, node);

      /* semantic check value clause for SELECT and INSERT subclauses */
      if (node)
	{
	  node = pt_semantic_type (parser, node, info);
	}

      /* try to coerce insert_values into types indicated by insert_attributes. A remote target with its columns,
       * in the derived dblink table shape, gets the count check the function does. */
      if (node && node->info.insert.spec && !PT_SPEC_IS_REMOTE_WITHOUT_COLUMNS (node->info.insert.spec))
	{
	  pt_coerce_insert_values (parser, node);
	}

      if (pt_has_error (parser))
	{
	  break;
	}

      if (node->info.insert.value_clauses->info.node_list.list_type != PT_IS_SUBQUERY)
	{
	  /* Search and check sub-inserts in value list */
	  (void) parser_walk_tree (parser, node->info.insert.value_clauses, pt_check_sub_insert, NULL, NULL, NULL);
	}
      if (pt_has_error (parser))
	{
	  break;
	}

      if (top_node && top_node->node_type != PT_INSERT && top_node->node_type != PT_SCOPE)
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INS_EXPR_IN_INSERT);
	}
      break;

    case PT_EVALUATE:
      if (node)
	{
	  node = pt_semantic_type (parser, node, info);
	}
      break;

    case PT_METHOD_CALL:
      if (node->info.method_call.call_or_expr == PT_IS_MTHD_EXPR)
	{
	  pt_check_method (parser, node);
	  if (top_node != NULL)
	    {
	      /* a statement that calls a procedure in an expression; a view whose query does carries this up to the
	       * statements that read it */
	      top_node->flag.has_sp_call = 1;
	    }
	}
      else if (node->info.method_call.call_or_expr == PT_IS_CALL_STMT)
	{
	  if (node->info.method_call.method_type == PT_SP_PROCEDURE && node->info.method_call.to_return_var != NULL)
	    {
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SP_CALL_WITH_INTO_CLAUSE);
	      break;
	    }

	  if ((node->info.method_call.method_type == PT_SP_PROCEDURE
	       || node->info.method_call.method_type == PT_SP_FUNCTION)
	      && jsp_check_out_args_of_call (parser, node) != NO_ERROR)
	    {
	      break;
	    }

	  /* Expressions in method calls from a CALL statement need to be typed explicitly since they are not wrapped
	   * in a query and are not explicitly type-checked via pt_check_method().  This is due to a bad decision which
	   * allowed users to refrain from fully typing methods before the advent of methods in queries. */
	  node->info.method_call.arg_list = pt_semantic_type (parser, node->info.method_call.arg_list, info);
	  node->info.method_call.on_call_target =
	    pt_semantic_type (parser, node->info.method_call.on_call_target, info);
	}
      break;

    case PT_FUNCTION:
      func_info_p = &node->info.function;

      if (func_info_p->function_type == PT_GENERIC && (pt_length_of_list (func_info_p->arg_list) > NUM_F_GENERIC_ARGS))
	{
	  PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_GEN_FUNC_TOO_MANY_ARGS,
		       func_info_p->generic_name, NUM_F_GENERIC_ARGS);
	}

      /* check order by for aggregate function */
      if (func_info_p->function_type == PT_GROUP_CONCAT)
	{
	  if (pt_check_group_concat_order_by (parser, node) != NO_ERROR)
	    {
	      break;
	    }
	}
      else if (func_info_p->function_type == PT_CUME_DIST || func_info_p->function_type == PT_PERCENT_RANK)
	{
	  /* for CUME_DIST and PERCENT_RANK aggregate function */
	  if (pt_check_cume_dist_percent_rank_order_by (parser, node) != NO_ERROR)
	    {
	      break;
	    }
	}

      break;

    case PT_UNION:
    case PT_INTERSECTION:
    case PT_DIFFERENCE:
      if (top_node->flag.cannot_prepare == 1)
	{
	  node->flag.cannot_prepare = 1;
	}

      /* semantic check {union|intersection|difference} operands */
      if (pt_has_error (parser))
	{
	  break;
	}

      /* WITH INCREMENT FOR of an operand sets the flag after the grammar did it for INCR () */
      node->flag.is_click_counter |= (node->info.query.q.union_.arg1->flag.is_click_counter
				      | node->info.query.q.union_.arg2->flag.is_click_counter);

      fold_as = pt_check_union_is_foldable (parser, node);
      if (fold_as != STATEMENT_SET_FOLD_NOTHING)
	{
	  node = pt_fold_union (parser, node, fold_as);

	  /* don't need do the following steps */
	  break;
	}

      pt_check_into_clause (parser, node);

      /* check the orderby clause if present (all 3 nodes have SAME structure) */
      if (pt_check_order_by (parser, node) != NO_ERROR)
	{
	  break;		/* error */
	}

      node = pt_semantic_type (parser, node, info);
      if (node == NULL)
	{
	  break;
	}

      if (!PT_IS_UNION (node) && !PT_IS_INTERSECTION (node) && !PT_IS_DIFFERENCE (node))
	{
	  /* the type checking folded the set operation into a value or one of its operands (pt_fold_union ()), which
	   * it does when an operand is known to be empty only after its CTE is folded: nothing is left to check */
	  break;
	}

      /* only root UNION nodes */
      if (node->info.query.q.union_.is_leaf_node == false)
	{
	  PT_NODE *attrs = NULL;
	  int cnt, k;
	  SEMAN_COMPATIBLE_INFO *cinfo = NULL;
	  PT_UNION_COMPATIBLE status;

	  /* do collation inference necessary */
	  attrs = pt_get_select_list (parser, node->info.query.q.union_.arg1);
	  cnt = pt_length_of_select_list (attrs, EXCLUDE_HIDDEN_COLUMNS);

	  cinfo = (SEMAN_COMPATIBLE_INFO *) malloc (cnt * sizeof (SEMAN_COMPATIBLE_INFO));
	  if (cinfo == NULL)
	    {
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	      break;
	    }

	  for (k = 0; k < cnt; ++k)
	    {
	      cinfo[k].idx = -1;
	      cinfo[k].type_enum = PT_TYPE_NONE;
	      cinfo[k].prec = DB_DEFAULT_PRECISION;
	      cinfo[k].scale = DB_DEFAULT_SCALE;
	      cinfo[k].coll_infer.coll_id = LANG_SYS_COLLATION;
	      cinfo[k].coll_infer.codeset = LANG_SYS_CODESET;
	      cinfo[k].coll_infer.coerc_level = PT_COLLATION_NOT_COERC;
	      cinfo[k].coll_infer.can_force_cs = false;
	      cinfo[k].ref_att = NULL;
	    }

	  status = pt_get_select_list_coll_compat (parser, node, cinfo, cnt);
	  if (status == PT_UNION_INCOMP)
	    {
	      (void) pt_apply_union_select_list_collation (parser, node, cinfo, cnt);
	      free (cinfo);
	      break;
	    }

	  free (cinfo);
	}
      break;

    case PT_SELECT:
      if (top_node->flag.cannot_prepare == 1)
	{
	  node->flag.cannot_prepare = 1;
	}

      if (node->info.query.flag.single_tuple == 1)
	{
	  if (pt_length_of_select_list (node->info.query.q.select.list, EXCLUDE_HIDDEN_COLUMNS) != 1)
	    {
	      /* illegal multi-column subquery */
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_SINGLE_COL);
	    }
	}

      pt_check_into_clause (parser, node);

      /* CBRD-26782: SELECT DISTINCT on LOB family column is not allowed. */
      if (node->info.query.all_distinct == PT_DISTINCT)
	{
	  PT_NODE *sel_col;
	  for (sel_col = node->info.query.q.select.list; sel_col != NULL; sel_col = sel_col->next)
	    {
	      if (sel_col->flag.is_hidden_column)
		{
		  continue;
		}
	      if (PT_IS_LOB_FAMILY_TYPE (sel_col->type_enum))
		{
		  PT_ERRORmf2 (parser, sel_col, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OP_NOT_DEFINED_ON_1,
			       "DISTINCT", pt_show_type_enum (sel_col->type_enum));
		  break;
		}
	    }
	}

      pt_check_semi_anti_join (parser, node);

      if (node->info.query.q.select.with_increment)
	{
	  PT_NODE *select_list = node->info.query.q.select.list;
	  PT_NODE *hidden_list = node->info.query.q.select.with_increment;

	  (void) parser_append_node (hidden_list, select_list);
	  node->info.query.q.select.with_increment = NULL;

	  /* Click count functions (e.g., INCR, DECR) can be used only in a top-level SELECT statement.
	   * Setting the is_click_counter flag on both top_node and node may seem redundant,
	   * but it is necessary in UPDATE statements where top_node and node are not the same. */
	  top_node->flag.is_click_counter = 1;
	  node->flag.is_click_counter = 1;
	}

      pt_mark_click_counter_targets (parser, node);

      /* check the group by */
      if (pt_check_group_by (parser, node) != NO_ERROR)
	{
	  break;		/* error */
	}

      if (pt_has_analytic (parser, node))
	{
	  (void) parser_walk_tree (parser, node->info.query.q.select.list, pt_check_analytic_function, (void *) node,
				   NULL, NULL);
	}

      /* check the CONNECT BY before the ORDER BY: for a single-tuple aggregate with LIMIT, pt_check_order_by () moves
       * the hierarchical clauses into a derived table (mq_rewrite_aggregate_as_derived ()), which this check would
       * then no longer see */
      if (node->info.query.q.select.connect_by)
	{
	  bool has_level_greater, has_level_lesser;
	  int disallow_ops[] = {
	    2,			/* number of operators */
	    PT_CONNECT_BY_ISCYCLE,
	    PT_CONNECT_BY_ISLEAF,
	  };
	  (void) parser_walk_tree (parser, node->info.query.q.select.connect_by, pt_expr_disallow_op_pre, disallow_ops,
				   NULL, NULL);

	  /* check if the LEVEL of connect by is limited */
	  pt_check_level_expr (parser, node->info.query.q.select.connect_by, &has_level_greater, &has_level_lesser);
	  if (has_level_lesser)
	    {
	      /* override checking cycles to be ignored */
	      if (node->info.query.q.select.check_cycles == CONNECT_BY_CYCLES_NONE)
		{
		  node->info.query.q.select.check_cycles = CONNECT_BY_CYCLES_NONE_IGNORE;
		}
	      else
		{
		  node->info.query.q.select.check_cycles = CONNECT_BY_CYCLES_IGNORE;
		}
	    }
	}

      /* check for session variable assignments: a loose index scan would skip rows that assign. pt_check_order_by () can move
       * the clauses into a derived table, which takes the flag set here */
      {
	PT_NODE *const clauses[] = {
	  node->info.query.q.select.list, node->info.query.q.select.where, node->info.query.q.select.group_by,
	  node->info.query.q.select.having, node->info.query.order_by
	};
	int arg[2];

	arg[0] = PT_DEFINE_VARIABLE;	/* type */
	arg[1] = 0;		/* found */

	for (size_t i = 0; i < DIM (clauses); i++)
	  {
	    (void) parser_walk_tree (parser, clauses[i], pt_find_op_type_pre, arg, NULL, NULL);
	  }

	if (arg[1])		/* an assignment was found */
	  {
	    PT_SELECT_INFO_SET_FLAG (node, PT_SELECT_INFO_DISABLE_LOOSE_SCAN);
	  }
      }

      /* check the order by */
      if (pt_check_order_by (parser, node) != NO_ERROR)
	{
	  break;		/* error */
	}

      entity = node->info.query.q.select.from;
      if (entity != NULL && entity->info.spec.derived_table_type == PT_IS_SHOWSTMT
	  && (derived_table = entity->info.spec.derived_table) != NULL && derived_table->node_type == PT_SHOWSTMT)
	{
	  SHOWSTMT_TYPE show_type;
	  SHOW_SEMANTIC_CHECK_FUNC check_func = NULL;

	  show_type = derived_table->info.showstmt.show_type;
	  check_func = showstmt_get_metadata (show_type)->semantic_check_func;
	  if (check_func != NULL)
	    {
	      node = (*check_func) (parser, node);
	    }
	}

      node = pt_semantic_type (parser, node, info);
      break;

    case PT_DO:
      node = pt_semantic_type (parser, node, info);
      break;

    case PT_SET_XACTION:
      /* Check for multiple isolation settings and multiple timeout settings */
      (void) pt_check_xaction_list (parser, node->info.set_xaction.xaction_modes);

      /* Check for mismatch of schema and instance isolation levels */
      (void) parser_walk_tree (parser, node->info.set_xaction.xaction_modes, pt_check_isolation_lvl, NULL, NULL, NULL);
      break;

    case PT_UPDATE:
      if (top_node->flag.cannot_prepare == 1)
	{
	  node->flag.cannot_prepare = 1;
	}

      if (pt_has_aggregate (parser, node))
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UPDATE_NO_AGGREGATE);
	}

      pt_check_assignments (parser, node);
      if (pt_has_error (parser))
	{
	  return NULL;
	}

      /* inner columns of a SEMI / ANTI JOIN may be neither assigned, assigned from nor filtered on */
      pt_check_semi_anti_join (parser, node);

      pt_no_double_updates (parser, node);

      /* cannot update derived tables */
      pt_init_assignments_helper (parser, &ea, node->info.update.assignment);
      while ((t_node = pt_get_next_assignment (&ea)) != NULL)
	{
	  entity = pt_find_spec_in_statement (parser, node, t_node);

	  if (entity == NULL)
	    {
	      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_RESOLUTION_FAILED,
			  t_node->info.name.original);
	      break;
	    }

	  /* The target of a remote sink has the derived shape, to take its columns. */
	  if ((entity->info.spec.derived_table != NULL && !PT_DBLINK_DML_IS_SINK (entity->info.spec.remote_server_name))
	      || PT_SPEC_IS_CTE (entity))
	    {
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UPDATE_DERIVED_TABLE);
	      break;
	    }

	  /* Update of views hierarchies not allowed */
	  if (entity->info.spec.flat_entity_list	/* for local query only, but not for remote */
	      && db_is_vclass (entity->info.spec.flat_entity_list->info.name.db_object) > 0
	      && entity->info.spec.only_all == PT_ALL)
	    {
	      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UPDATE_SUBVCLASS_NOT_ALLOWED,
			  t_node->info.name.original);
	      break;
	    }
	}

      /* Replace left to right attribute references in assignments before doing semantic check. The type checking phase
       * might have to perform some coercions on the replaced names. */
      node = pt_replace_names_in_update_values (parser, node);

      /* Flag streaming LOB source nodes that are the direct RHS of an assignment to an internal LOB column
       * before pt_semantic_type () runs constant folding. */
      if (node != NULL)
	{
	  PT_NODE *upd_assign;

	  for (upd_assign = node->info.update.assignment; upd_assign != NULL; upd_assign = upd_assign->next)
	    {
	      if (PT_IS_ASSIGN_NODE (upd_assign) && upd_assign->info.expr.arg1 != NULL)
		{
		  pt_mark_direct_internal_lob_source (parser, upd_assign->info.expr.arg1->type_enum,
						      upd_assign->info.expr.arg2);
		}
	    }
	}
      pt_allow_direct_internal_lob_file_dml_prepare (parser, node);

      node = pt_semantic_type (parser, node, info);

      if (node != NULL && node->info.update.order_by != NULL)
	{
	  PT_NODE *order;
	  for (order = node->info.update.order_by; order != NULL; order = order->next)
	    {
	      PT_NODE *r = order->info.sort_spec.expr;
	      if (r != NULL && r->node_type == PT_VALUE)
		{
		  PT_ERRORmf (parser, r, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NO_ORDERBY_ALLOWED,
			      pt_short_print (parser, r));
		  break;
		}
	    }
	}
      break;

    case PT_SET_SESSION_VARIABLES:
      node = pt_semantic_type (parser, node, info);
      break;

    case PT_EXPR:
      if (node->info.expr.op == PT_CAST)
	{
	  node = pt_semantic_type (parser, node, info);
	  if (node == NULL)
	    {
	      break;
	    }

	  if (node->node_type == PT_EXPR && node->info.expr.op == PT_CAST)
	    {
	      (void) pt_check_cast_op (parser, node);
	    }
	}

      /* check instnum compatibility */
      if (pt_is_instnum (node) && PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_INSTNUM_NC))
	{
	  PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INSTNUM_COMPATIBILITY_ERR,
		       "INST_NUM() or ROWNUM", "INST_NUM() or ROWNUM");
	}

      /* check default function */
      if (node->info.expr.op == PT_DEFAULTF)
	{
	  pt_check_defaultf (parser, node);
	}

      break;

    case PT_SPEC:
      {
	PT_NODE *derived_table, *a, *b, *select_list;
	int attr_cnt, col_cnt, i, j;

	/* check ambiguity in as_attr_list of derived-query */
	for (a = node->info.spec.as_attr_list; a && !pt_has_error (parser); a = a->next)
	  {
	    for (b = a->next; b && !pt_has_error (parser); b = b->next)
	      {
		if (a->node_type == PT_NAME && b->node_type == PT_NAME
		    && !pt_str_compare (a->info.name.original, b->info.name.original, CASE_INSENSITIVE))
		  {
		    PT_ERRORmf (parser, b, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_AMBIGUOUS_REF_TO,
				b->info.name.original);
		  }
	      }
	  }

	/* check hidden column of subquery-derived table */
	if (!pt_has_error (parser) && node->info.spec.derived_table_type == PT_IS_SUBQUERY
	    && (derived_table = node->info.spec.derived_table) && derived_table->node_type == PT_SELECT
	    && derived_table->info.query.order_by && (select_list = pt_get_select_list (parser, derived_table)))
	  {
	    attr_cnt = pt_length_of_list (node->info.spec.as_attr_list);
	    col_cnt = pt_length_of_select_list (select_list, INCLUDE_HIDDEN_COLUMNS);
	    if (col_cnt - attr_cnt > 0)
	      {
		/* make hidden column attrs */
		for (i = attr_cnt, j = attr_cnt; i < col_cnt; i++)
		  {
		    t_node = pt_name (parser, mq_generate_name (parser, "ha", &j));
		    node->info.spec.as_attr_list = parser_append_node (t_node, node->info.spec.as_attr_list);
		  }
	      }
	  }
      }
      break;

    case PT_NAME:
      if (PT_IS_OID_NAME (node) && !PT_NAME_INFO_IS_FLAGED (node, PT_NAME_INFO_GENERATED_OID)
	  && !PT_NAME_INFO_IS_FLAGED (node, PT_NAME_ALLOW_REUSABLE_OID))
	{
	  PT_NODE *data_type = node->data_type;

	  if (data_type != NULL && data_type->type_enum == PT_TYPE_OBJECT)
	    {
	      const char *name = data_type->info.data_type.entity->info.name.original;
	      DB_OBJECT *class_obj = db_find_class (name);

	      if (class_obj != NULL && sm_is_reuse_oid_class (class_obj))
		{
		  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NON_REFERABLE_VIOLATION, name);
		}
	    }
	}
      break;

    case PT_MERGE:
      if (pt_has_error (parser))
	{
	  break;
	}

      if (top_node->flag.cannot_prepare == 1)
	{
	  node->flag.cannot_prepare = 1;
	}

      if (pt_has_aggregate (parser, node))
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_WANT_NO_AGGREGATE);
	  break;
	}

      pt_check_assignments (parser, node);
      if (pt_has_error (parser))
	{
	  return NULL;
	}

      pt_no_double_updates (parser, node);

      /* check destination derived table. A remote target with its columns is in the derived dblink
       * table shape. */
      entity = node->info.merge.into;
      if (entity->info.spec.derived_table != NULL && entity->info.spec.remote_server_name == NULL)
	{
	  PT_ERRORm (parser, entity, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_MERGE_DERIVED_TABLE);
	  break;
	}

      /* check update spec */
      pt_init_assignments_helper (parser, &ea, node->info.merge.update.assignment);
      while ((t_node = pt_get_next_assignment (&ea)) != NULL)
	{
	  entity = pt_find_spec_in_statement (parser, node, t_node);

	  if (entity == NULL)
	    {
	      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_RESOLUTION_FAILED,
			  t_node->info.name.original);
	      break;
	    }
	  /* update assign spec should be merge target */
	  if (entity->info.spec.id != node->info.merge.into->info.spec.id)
	    {
	      PT_ERRORm (parser, t_node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_MERGE_CANT_AFFECT_SOURCE_TABLE);
	      break;
	    }
	  /* A remote target's ENUM column is here without its elements, as DBLink cannot read the
	   * type. Type checking fails with an internal error when it turns a literal into such an
	   * ENUM. Any other value passes it, and the remote takes it into the ENUM. So does a
	   * NULL. */
	  if (entity->info.spec.remote_server_name != NULL && t_node->type_enum == PT_TYPE_ENUMERATION
	      && ea.rhs != NULL && ea.rhs->node_type == PT_VALUE && ea.rhs->type_enum != PT_TYPE_NULL)
	    {
	      PT_ERRORf (parser, ea.rhs,
			 "dblink: remote MERGE with a local source cannot set an ENUM target column to a literal, as "
			 "the ENUM's elements are not known here; %s", pt_short_print (parser, ea.assignment));
	      break;
	    }
	  pt_mark_direct_internal_lob_source (parser, t_node->type_enum, ea.rhs);
	}
      if (pt_has_error (parser))
	{
	  break;
	}

      if (node->info.merge.insert.value_clauses)
	{
	  if (node->info.merge.insert.value_clauses->next)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DO_INSERT_TOO_MANY, 0);
	      if (!pt_has_error (parser))
		{
		  PT_ERRORc (parser, node, db_error_string (3));
		}
	      break;
	    }
	  /* check insert attributes list */
	  for (entity = node->info.merge.insert.attr_list; entity; entity = entity->next)
	    {
	      if (entity->info.name.spec_id != node->info.merge.into->info.spec.id)
		{
		  PT_ERRORm (parser, entity, MSGCAT_SET_PARSER_SEMANTIC,
			     MSGCAT_SEMANTIC_MERGE_CANT_AFFECT_SOURCE_TABLE);
		  break;
		}
	    }
	  if (pt_has_error (parser))
	    {
	      break;
	    }

	  /* Flag direct Internal LOB sources in the MERGE INSERT clause before pt_semantic_type () can fold them. */
	  if (node->info.merge.insert.value_clauses != NULL
	      && node->info.merge.insert.value_clauses->info.node_list.list_type == PT_IS_VALUE)
	    {
	      pt_mark_direct_internal_lob_values (parser, node->info.merge.insert.attr_list,
						  node->info.merge.insert.value_clauses->info.node_list.list);
	    }
	}
      pt_allow_direct_internal_lob_file_dml_prepare (parser, node);

      node = pt_semantic_type (parser, node, info);

      /* try to coerce insert_values into types indicated by insert_attributes. A remote target
       * with its columns, in the derived dblink table shape, gets its values coerced, as a local
       * target's are. */
      if (node && node->info.merge.into && !PT_SPEC_IS_REMOTE_WITHOUT_COLUMNS (node->info.merge.into))
	{
	  pt_coerce_insert_values (parser, node);
	}
      break;

    case PT_JSON_TABLE:
      if (pt_has_error (parser))
	{
	  break;
	}

      if (!pt_is_json_doc_type (node->info.json_table_info.expr->type_enum))
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_WANT_TYPE,
		      pt_show_type_enum (PT_TYPE_JSON));
	}

      if (pt_check_json_table_node (parser, node->info.json_table_info.tree))
	{
	  ASSERT_ERROR ();
	  PT_ERRORc (parser, node, er_msg ());
	}

      break;

    case PT_DBLINK_TABLE:
    case PT_DBLINK_TABLE_DML:
      if (pt_has_error (parser))
	{
	  break;
	}

      break;

    default:			/* other node types */
      break;
    }

  /* Select Aliasing semantic checking of select aliasing, check if it is zero-length string, i.e. "" Only appropriate
   * PT_NODE to be check will have 'alias' field as not NULL pointer because the initialized value of 'alias' is NULL
   * pointer. So it is safe to do semantic checking of aliasing out of the scope of above 'switch' statement and
   * without considering type of the PT_NODE. */
  if (node && node->alias_print && *(node->alias_print) == '\0')
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_DEFINED, "\"\"");
    }

  /* restore list link, if any */
  if (node)
    {
      node->next = next;
    }

  if (pt_has_error (parser))
    {
      if (node)
	{
	  pt_register_orphan (parser, node);
	}
      else
	{
	  pt_register_orphan (parser, orig);
	}
      return NULL;
    }
  else
    {
      return node;
    }
}

/*
 * pt_gen_isnull_preds () - Construct the IS NULL disjuncts for the expanded
 *                          list of path segments
 *   return:
 *   parser(in):
 *   pred(in):
 *   chain(in):
 */
static PT_NODE *
pt_gen_isnull_preds (PARSER_CONTEXT * parser, PT_NODE * pred, PT_CHAIN_INFO * chain)
{
  PT_NODE *disj, *arg1, *next_spec, *conj, *new_path, *new_expr;
  PT_NODE *new_pred = NULL;
  UINTPTR next_spec_id;
  int i;

  /* The algorithm here is that we will incrementally build each new "IS NULL" disjunct.  Each successive disjunct will
   * contain the previous path expression extended with the next path segment.  We will use arg1 to build each
   * successive path expression.  new_pred will collect the new disjuncts as we build them. */

  arg1 = NULL;
  for (i = 0; i < chain->chain_length - 1; i++)
    {
      /* Remember that the chain was constructed from the end of the path expression to the beginning.  Thus, in path
       * expr a.b.c.d is null, segment d is in chain[0], c is in chain[1], b is in chain[2], and a is in chain[3].
       * Also, by convention, the path conjuncts implied by a path expression segment are hung off the path entity that
       * is generated by the path expression segment.  In our case, this is the next spec in the chain. */

      next_spec = chain->chain_ptr[chain->chain_length - i - 2];
      next_spec_id = next_spec->info.spec.id;
      conj = next_spec->info.spec.path_conjuncts;

      /* check for structural errors */
      if ((conj->node_type != PT_EXPR) || (!conj->info.expr.arg1) || (!conj->info.expr.arg2)
	  || (conj->info.expr.arg1->node_type != PT_NAME) || (conj->info.expr.arg2->node_type != PT_NAME)
	  || (conj->info.expr.arg2->info.name.spec_id != next_spec_id))
	{
	  goto error;
	}

      if (arg1 == NULL)
	{
	  /* This is the first segment in the path expression.  In this case we want to use the exposed name of the
	   * spec found in the last chain slot.  (i should be 0 here) */
	  arg1 = parser_copy_tree (parser, conj->info.expr.arg1);
	  if (arg1 == NULL)
	    {
	      goto out_of_mem;
	    }
	}
      else
	{
	  PT_NODE *arg2;

	  /* we are building a new segment on the previous path expr */
	  if (((new_path = parser_new_node (parser, PT_DOT_)) == NULL)
	      || ((arg2 = parser_copy_tree (parser, conj->info.expr.arg1)) == NULL))
	    {
	      goto out_of_mem;
	    }

	  /* We need to null the resolved field of arg2 according to path expression conventions.  This is necessary
	   * since we copied part of the conjunct which is fully resolved. */
	  arg2->info.name.resolved = NULL;

	  /* attach both arguments to the new path segment */
	  new_path->info.expr.arg1 = parser_copy_tree (parser, arg1);
	  if (new_path->info.expr.arg1 == NULL)
	    {
	      goto out_of_mem;
	    }

	  new_path->info.expr.arg2 = arg2;

	  /* attach the data type */
	  new_path->line_number = pred->line_number;
	  new_path->column_number = pred->column_number;
	  new_path->type_enum = arg2->type_enum;
	  if (arg2->data_type && ((new_path->data_type = parser_copy_tree_list (parser, arg2->data_type)) == NULL))
	    {
	      goto out_of_mem;
	    }

	  /* Maintain the loop invariant that arg1 always is the path expression that we build on. */
	  arg1 = new_path;
	}

      /* Link it in with a disjunct. */
      disj = parser_new_node (parser, PT_EXPR);
      if (disj == NULL)
	{
	  goto out_of_mem;
	}

      disj->line_number = pred->line_number;
      disj->column_number = pred->column_number;
      disj->type_enum = PT_TYPE_LOGICAL;
      disj->info.expr.op = PT_IS_NULL;
      disj->info.expr.arg1 = arg1;

      if (new_pred == NULL)
	{
	  /* Maintain the loop invariant that new_pred contains the predicate built so far. */
	  new_pred = disj;
	}
      else
	{
	  new_expr = parser_new_node (parser, PT_EXPR);
	  if (new_expr == NULL)
	    {
	      goto out_of_mem;
	    }

	  new_expr->line_number = pred->line_number;
	  new_expr->column_number = pred->column_number;
	  new_expr->type_enum = PT_TYPE_LOGICAL;
	  new_expr->info.expr.op = PT_OR;
	  new_expr->info.expr.arg1 = new_pred;
	  new_expr->info.expr.arg2 = disj;

	  /* Maintain the loop invariant that new_pred contains the predicate built so far. */
	  new_pred = new_expr;
	}
    }

  new_expr = parser_new_node (parser, PT_EXPR);
  if (new_expr == NULL)
    {
      goto out_of_mem;
    }

  new_expr->line_number = pred->line_number;
  new_expr->column_number = pred->column_number;
  new_expr->type_enum = PT_TYPE_LOGICAL;
  new_expr->info.expr.op = PT_OR;
  new_expr->info.expr.arg1 = pred;
  new_expr->info.expr.arg2 = new_pred;
  new_expr->info.expr.paren_type = 1;

  return new_expr;

out_of_mem:
  PT_ERRORm (parser, pred, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
  return NULL;

error:
  PT_INTERNAL_ERROR (parser, "resolution");
  return NULL;
}

/*
 * pt_path_chain () - Construct the list of path entities that are used
 *                    in a path expression
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
pt_path_chain (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_CHAIN_INFO *chain = (PT_CHAIN_INFO *) arg;
  PT_NODE *tmp;

  switch (node->node_type)
    {
    case PT_SPEC:
      if (node->info.spec.id == (UINTPTR) chain->spec_id)
	{
	  /* This is the spec to which the final path segment resolves. Start gathering the spec chain. */
	  chain->chain_ptr[0] = node;
	  chain->chain_length = 1;
	}
      else if (chain->chain_length > 0)
	{
	  /* This indicates that we are currently walking up the chain. Need to check if this spec is the parent of the
	   * last spec. */
	  for (tmp = node->info.spec.path_entities; tmp != NULL; tmp = tmp->next)
	    {
	      if (tmp == chain->chain_ptr[chain->chain_length - 1])
		{
		  /* This is the parent, add it to the list. First check if we have space. */
		  if (chain->chain_length == chain->chain_size)
		    {
		      /* Need to expand, just double the size. */

		      chain->chain_size *= 2;
		      if (chain->chain_ptr == chain->chain)
			{
			  /* This will be the first time we need to alloc. */
			  chain->chain_ptr = (PT_NODE **) malloc (chain->chain_size * sizeof (PT_NODE *));
			  if (chain->chain_ptr == NULL)
			    {
			      goto out_of_mem;
			    }
			  memcpy (chain->chain_ptr, &chain->chain, (chain->chain_length * sizeof (PT_NODE *)));
			}
		      else
			{
			  PT_NODE **tmp;

			  tmp = (PT_NODE **) realloc (chain->chain_ptr, (chain->chain_size * sizeof (PT_NODE *)));
			  if (tmp == NULL)
			    {
			      goto out_of_mem;
			    }
			  chain->chain_ptr = tmp;
			}
		    }

		  /* Add in the parent. */
		  chain->chain_ptr[chain->chain_length] = node;
		  chain->chain_length++;
		}
	    }
	}
      break;

    case PT_SELECT:
    case PT_DELETE:
    case PT_UPDATE:
    case PT_MERGE:
      if (chain->chain_length > 0)
	{
	  /* We are about to leave the scope where the chain was found, we can safely stop the walk since we must have
	   * found the whole chain. */
	  *continue_walk = PT_STOP_WALK;
	}
      break;

    default:
      break;
    }

  return node;

out_of_mem:
  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);

  *continue_walk = PT_STOP_WALK;
  return node;
}

/*
 * pt_expand_isnull_preds_helper () - expand path_expr "IS NULL" predicates to
 *                                    include any path segment being NULL
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
pt_expand_isnull_preds_helper (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *statement = (PT_NODE *) arg;
  PT_CHAIN_INFO chain_info;

  if (node->node_type == PT_EXPR && node->info.expr.op == PT_IS_NULL && node->info.expr.arg1->node_type == PT_DOT_)
    {
      chain_info.chain_ptr = chain_info.chain;
      chain_info.chain_size = PT_CHAIN_LENGTH;
      chain_info.chain_length = 0;
      chain_info.spec_id = node->info.expr.arg1->info.dot.arg2->info.name.spec_id;

      (void) parser_walk_tree (parser, statement, NULL, NULL, pt_path_chain, &chain_info);

      /* now that we have the chain, we need to construct the new "IS NULL" disjuncts. */
      if (!pt_has_error (parser) && chain_info.chain_length > 1)
	{
	  node = pt_gen_isnull_preds (parser, node, &chain_info);
	}

      /* Free any allocated memory for the spec chain. */
      if (chain_info.chain_ptr != chain_info.chain)
	{
	  free_and_init (chain_info.chain_ptr);
	}
    }

  return node;
}

/*
 * pt_expand_isnull_preds () - expand path_expr "IS NULL" predicates to
 *                             include any path segment being NULL
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
pt_expand_isnull_preds (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *statement = (PT_NODE *) arg;
  PT_NODE **pred = NULL;

  switch (node->node_type)
    {
    case PT_UPDATE:
      pred = &node->info.update.search_cond;
      break;

    case PT_DELETE:
      pred = &node->info.delete_.search_cond;
      break;

    case PT_SELECT:
      pred = &node->info.query.q.select.where;
      break;

    case PT_MERGE:
      pred = &node->info.merge.insert.search_cond;
      if (pred)
	{
	  *pred = parser_walk_tree (parser, *pred, NULL, NULL, pt_expand_isnull_preds_helper, statement);
	}
      pred = &node->info.merge.update.search_cond;
      if (pred)
	{
	  *pred = parser_walk_tree (parser, *pred, NULL, NULL, pt_expand_isnull_preds_helper, statement);
	}
      pred = &node->info.merge.update.del_search_cond;
      if (pred)
	{
	  *pred = parser_walk_tree (parser, *pred, NULL, NULL, pt_expand_isnull_preds_helper, statement);
	}
      pred = &node->info.merge.search_cond;
      break;

    default:
      break;
    }

  if (pred)
    {
      *pred = parser_walk_tree (parser, *pred, NULL, NULL, pt_expand_isnull_preds_helper, statement);
    }

  return node;
}

/*
 * pt_check_and_replace_hostvar () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in/out):
 */
static PT_NODE *
pt_check_and_replace_hostvar (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *value;
  DB_VALUE *dbval;
  DB_TYPE type;
  int *check = (int *) arg;

  /* do not replace path expression */
  if (pt_is_dot_node (node))
    {
      if (pt_is_input_parameter (node->info.dot.arg1) || pt_is_input_parameter (node->info.dot.arg2))
	{
	  *check = 1;		/* this statement cannot be prepared */
	}
      *continue_walk = PT_LIST_WALK;
      return node;
    }

  /* method check */
  if (pt_is_method_call (node))
    {
      *check = 1;		/* this statement cannot be prepared */
      return node;
    }

  /* replace input host var/parameter with its value if given */
  if ((pt_is_input_hostvar (node) && parser->host_var_count > node->info.host_var.index
       && parser->flag.set_host_var == 1) || pt_is_input_parameter (node))
    {
      type = pt_node_to_db_type (node);
      if (type == DB_TYPE_OBJECT || type == DB_TYPE_VOBJ || TP_IS_SET_TYPE (type))
	{
	  if (pt_is_input_parameter (node))
	    {
	      *check = 1;	/* this statement cannot be prepared */
	    }
	  return node;
	}

      dbval = pt_value_to_db (parser, node);
      if (dbval && !pr_is_set_type (db_value_type (dbval)))
	{
	  value = pt_dbval_to_value (parser, dbval);
	  if (value)
	    {
	      if (PT_HAS_COLLATION (value->type_enum))
		{
		  value->info.value.print_charset = true;
		  value->info.value.print_collation = true;
		  value->info.value.is_collate_allowed = true;
		}
	      if (pt_is_input_hostvar (node))
		{
		  /* save host_var index */
		  value->info.value.host_var_index = node->info.host_var.index;
		}
	      PT_NODE_MOVE_NUMBER_OUTERLINK (value, node);
	      parser_free_tree (parser, node);
	      node = value;
	    }
	}
    }

  return node;
}

/*
 * pt_check_with_clause () -
 *   do semantic checks on "create entity" has "with clause"
 *   this function is called from pt_check_create_entity only
 *   so, not needed to check NULL for node
 *
 *   return:  NULL if no errors, attribute of CTE otherwise
 *   node(in): a "with" statement that needs to be checked.
 */

static PT_NODE *
pt_check_with_clause (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *cte = node->info.query.with->info.with_clause.cte_definition_list;

  if (cte)
    {
      PT_NODE *cte_part;
      PT_NODE *cte_attr;

      if (cte->info.cte.as_attr_list == NULL)
	{
	  cte_part = cte->info.cte.non_recursive_part;
	  if (cte_part)
	    {
	      for (cte_attr = pt_get_select_list (parser, cte_part); cte_attr != NULL; cte_attr = cte_attr->next)
		{
		  if (cte_attr->alias_print == NULL && cte_attr->node_type != PT_NAME && cte_attr->node_type != PT_DOT_)
		    {
		      return cte_attr;
		    }
		}
	    }

	  cte_part = cte->info.cte.recursive_part;
	  if (cte_part)
	    {
	      for (cte_attr = pt_get_select_list (parser, cte_part); cte_attr != NULL; cte_attr = cte_attr->next)
		{
		  if (cte_attr->alias_print == NULL && cte_attr->node_type != PT_NAME && cte_attr->node_type != PT_DOT_)
		    {
		      return cte_attr;
		    }
		}
	    }
	}
    }

  return NULL;
}

/*
 * pt_dblink_dml_translate_subq () - Translate a local subquery that a remote DML sink evaluates
 *   stand-alone.
 *   return: the translated subquery, or NULL with the parser error set
 *   parser(in)   : parser context
 *   stmt(in/out) : the remote DML, marked when the subquery calls a stored procedure. May be NULL.
 *   subq(in)     : the local subquery, already resolved and checked
 *   fail_msg(in) : PT_INTERNAL_ERROR message if mq_translate returns NULL without setting an error
 *
 * Note: The remote DML path skips the statement-level mq_translate (db_vdb.c), as the whole
 *   statement is sent to the remote server. So the local subquery is translated here. That expands
 *   views, rewrites dblink derived tables and marks set-operator operands, so their XASLs reach
 *   aptr_list. A NULL result is a failure even when no error was recorded, as in db_vdb.c.
 *   Without this the stale subquery would reach XASL generation.
 *   mq_translate takes the subquery as the top query here. So it would accept FOR UPDATE
 *   on it and mark its specs for update. That clause is refused first, with the message
 *   of a local DML.
 */
static PT_NODE *
pt_dblink_dml_translate_subq (PARSER_CONTEXT * parser, PT_NODE * stmt, PT_NODE * subq, const char *fail_msg)
{
  if (subq != NULL && subq->node_type == PT_SELECT && PT_SELECT_INFO_IS_FLAGED (subq, PT_SELECT_INFO_FOR_UPDATE))
    {
      PT_ERRORm (parser, subq, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_USE_FOR_UPDATE_CLAUSE);
      return NULL;
    }

  if (subq != NULL)
    {
      /* the source SELECT of an INSERT or MERGE is not marked, and its rows are not the result of the statement */
      subq->info.query.is_subquery = PT_IS_SUBQUERY;
    }
  subq = mq_translate (parser, subq);
  if (subq == NULL && !pt_has_error (parser))
    {
      PT_INTERNAL_ERROR (parser, fail_msg);
    }

  if (subq != NULL && stmt != NULL && subq->flag.has_sp_call)
    {
      /* mq_translate marks the subquery when a view in it calls a stored procedure */
      stmt->flag.has_sp_call = 1;
    }

  return subq;
}

/*
 * pt_dblink_odku_carry_values_and_translate () - Carry the bound ON DUPLICATE KEY UPDATE values of a remote
 *   INSERT ... SELECT in its source SELECT, then translate the source SELECT.
 *   return: none. On failure the parser error is set.
 *   parser(in): parser context
 *   node(in/out): the INSERT, its target resolved with its columns
 *
 * Note: A value bound from the source row has no place in the row unless the source SELECT selects it. Each
 *   such value is copied to the end of the select list as a hidden column, after name resolution and the
 *   semantic check, so no position, DISTINCT or single value check sees it. A local INSERT ... ON DUPLICATE KEY
 *   UPDATE adds the columns its values refer to after these checks too, before view translation
 *   (mq_carry_odku_source_refs). The copies are hidden here because num_vals is counted from the visible
 *   columns. The copy and the value in the clause are
 *   marked (is_dblink_odku_value): XASL generation binds the value in the clause and finds the copies in the
 *   row by the mark.
 */
static void
pt_dblink_odku_carry_values_and_translate (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *subq = pt_get_subquery_of_insert_select (node);
  PT_NODE *assign, *value, *spec, *copy, *item;
  int num_copies = 0, len_before = 0, len_after, pos, num_visible = 0;

  if (subq == NULL)
    {
      return;
    }

  if (subq->node_type == PT_SELECT)
    {
      /* An INSERT with these copies is a statement checked again. Its source SELECT is translated
       * already. */
      for (item = subq->info.query.q.select.list; item != NULL; item = item->next)
	{
	  if (item->flag.is_dblink_odku_value)
	    {
	      return;
	    }
	}

      for (assign = node->info.insert.odku_assignments; assign != NULL; assign = assign->next)
	{
	  if (assign->node_type != PT_EXPR || assign->info.expr.op != PT_ASSIGN)
	    {
	      continue;
	    }
	  value = assign->info.expr.arg2;
	  if (value == NULL || value->node_type != PT_NAME)
	    {
	      continue;
	    }

	  /* A target column goes out as text for the remote to read on its row. */
	  if (value->info.name.spec_id == node->info.insert.spec->info.spec.id)
	    {
	      continue;
	    }

	  /* pt_dblink_dml_check_odku () let a column in only when it was resolved to a table of the
	   * source SELECT or to the target. Any other column would be printed into the remote
	   * statement as the user wrote it. */
	  for (spec = subq->info.query.q.select.from; spec != NULL; spec = spec->next)
	    {
	      if (spec->info.spec.id == value->info.name.spec_id)
		{
		  break;
		}
	    }
	  if (spec == NULL || value->info.name.spec_id == 0)
	    {
	      PT_INTERNAL_ERROR (parser, "remote INSERT SELECT: an ODKU value is not a column of the source SELECT");
	      return;
	    }

	  copy = parser_copy_tree (parser, value);
	  if (copy == NULL)
	    {
	      PT_ERRORm (parser, assign, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	      return;
	    }
	  copy->flag.is_hidden_column = 1;
	  copy->flag.is_dblink_odku_value = 1;
	  value->flag.is_dblink_odku_value = 1;
	  subq->info.query.q.select.list = parser_append_node (copy, subq->info.query.q.select.list);
	  PT_SELECT_INFO_SET_FLAG (subq, PT_SELECT_INFO_READ_BY_ODKU);
	  num_copies++;
	}
      len_before = pt_length_of_select_list (subq->info.query.q.select.list, INCLUDE_HIDDEN_COLUMNS);
      num_visible = pt_length_of_select_list (subq->info.query.q.select.list, EXCLUDE_HIDDEN_COLUMNS);
    }

  subq = pt_dblink_dml_translate_subq (parser, node, subq,
				       "remote INSERT SELECT: failed to translate the SELECT subquery");
  if (subq == NULL)
    {
      return;
    }

  if (num_copies > 0)
    {
      /* Translation may put a new node in place of a copy, as when a derived table in FROM is merged into the
       * query, and that node has no mark. It leaves the items before the copies where they were: the hidden sort
       * keys a merged view adds, for its ORDER BY (mq_update_order_by) or its analytic functions
       * (mq_update_analytic_sort_spec_expr), are appended to the end. So the copies are marked again at the
       * positions they were appended to, the visible columns must be as many as before, and anything after the
       * copies must be hidden. */
      item = (subq->node_type == PT_SELECT) ? subq->info.query.q.select.list : NULL;
      len_after = pt_length_of_select_list (item, INCLUDE_HIDDEN_COLUMNS);
      for (pos = 0; item != NULL; item = item->next, pos++)
	{
	  if (pos >= len_before - num_copies && pos < len_before)
	    {
	      item->flag.is_hidden_column = 1;
	      item->flag.is_dblink_odku_value = 1;
	    }
	  else if (pos >= len_before && !item->flag.is_hidden_column)
	    {
	      break;
	    }
	}
      if (subq->node_type != PT_SELECT || len_after < len_before || item != NULL
	  || pt_length_of_select_list (subq->info.query.q.select.list, EXCLUDE_HIDDEN_COLUMNS) != num_visible)
	{
	  PT_INTERNAL_ERROR (parser, "remote INSERT SELECT: translation moved the bound ODKU values");
	  return;
	}
    }

  node->info.insert.value_clauses->info.node_list.list = subq;
}

/*
 * pt_dblink_dml_target_as_derived () - Give a remote DML target the derived dblink table shape a
 *   remote SELECT spec has, so that name resolution fetches its columns from the remote and binds
 *   names to them.
 *   return: NO_ERROR, or ER_FAILED with no parser error set
 *   parser(in): parser context
 *   spec(in/out): the target spec, its connection info resolved
 *
 * Note: The PT_DBLINK_TABLE_DML node stays in remote_server_name. db_vdb.c skips mq_translate for a
 *   remote DML and the sink dispatch finds the statement by it. All the visible columns are
 *   fetched, with "SELECT * FROM <table>". pt_gather_dblink_cols_in_dml_target () adds the columns
 *   the statement names, so an invisible one is found too.
 */
static int
pt_dblink_dml_target_as_derived (PARSER_CONTEXT * parser, PT_NODE * spec)
{
  PT_NODE *dml = spec->info.spec.remote_server_name;
  PT_NODE *entity = spec->info.spec.entity_name;
  PT_NODE *tbl, *range_var, *star;
  PT_DBLINK_INFO *info;

  if (dml == NULL || dml->node_type != PT_DBLINK_TABLE_DML || entity == NULL || dml->info.dblink_table.url == NULL)
    {
      return ER_FAILED;
    }

  tbl = parser_new_node (parser, PT_DBLINK_TABLE);
  range_var = parser_new_node (parser, PT_NAME);
  star = parser_new_node (parser, PT_NAME);
  if (tbl == NULL || range_var == NULL || star == NULL)
    {
      return ER_FAILED;
    }

  info = &tbl->info.dblink_table;
  info->remote_table_name = NULL;
  if (entity->info.name.resolved != NULL)
    {
      info->remote_table_name = pt_append_string (parser, info->remote_table_name, entity->info.name.resolved);
      info->remote_table_name = pt_append_string (parser, info->remote_table_name, ".");
    }
  info->remote_table_name = pt_append_string (parser, info->remote_table_name, entity->info.name.original);

  info->is_name = true;
  info->conn = dml->info.dblink_table.conn;
  info->owner_name = dml->info.dblink_table.owner_name;
  info->url = dml->info.dblink_table.url;
  info->user = dml->info.dblink_table.user;
  info->pwd = dml->info.dblink_table.pwd;
  info->cols = NULL;

  star->type_enum = PT_TYPE_STAR;
  info->sel_list = star;

  range_var->info.name.original = (spec->info.spec.range_var != NULL)
    ? spec->info.spec.range_var->info.name.original : entity->info.name.original;

  /* pt_remake_dblink_select_list () reads the name and the alias from qstr */
  info->qstr = entity;
  entity->next = spec->info.spec.range_var;
  spec->info.spec.entity_name = NULL;
  spec->info.spec.range_var = range_var;
  spec->info.spec.derived_table = tbl;
  spec->info.spec.derived_table_type = PT_DERIVED_DBLINK_TABLE;

  return NO_ERROR;
}

/*
 * pt_dblink_update_fold_driving_values () - Make the values of a remote UPDATE's IN / = ANY driving
 *   subquery distinct, after its row cut.
 *   return: the subquery to use, or NULL on error (parser error set)
 *   parser(in) : parser context
 *   subq(in)   : the bound driving subquery
 *
 * One statement goes out per value the driving subquery produces, so a repeated value writes the
 * same remote row twice. The equality shapes this sink admits match disjoint rows for distinct
 * values, so the values are de-duplicated. A scalar comparison is left as written. DISTINCT would
 * hide its "more than a single tuple" error. DELETE does not need this, because a second statement
 * finds the row gone.
 * Distinct values match disjoint rows only when they are of the column's type family.
 * pt_dblink_update_driving_types_agree () asks that first.
 *
 * This runs at the end of the statement's semantic check (pt_dblink_dml_sink_finish). That is ahead
 * of the subquery cache prepare in do_prepare_statement (). When pt_try_set_subquery_distinct ()
 * declines, the subquery is wrapped and folded outside.
 */
static PT_NODE *
pt_dblink_update_fold_driving_values (PARSER_CONTEXT * parser, PT_NODE * subq)
{
  PT_NODE *wrapped;

  /* The check can fold a set operation whose arms are empty into a value. XASL generation refuses it. */
  if (!PT_IS_QUERY (subq))
    {
      return subq;
    }

  if (pt_try_set_subquery_distinct (parser, subq))
    {
      return subq;
    }

  wrapped = mq_rewrite_query_as_derived (parser, subq);
  if (wrapped == NULL)
    {
      if (!pt_has_error (parser))
	{
	  PT_INTERNAL_ERROR (parser, "remote UPDATE: failed to wrap the WHERE subquery");
	}
      return NULL;
    }
  PT_NODE_MOVE_NUMBER_OUTERLINK (wrapped, subq);
  wrapped->info.query.q.select.flavor = PT_USER_SELECT;
  wrapped->info.query.is_subquery = PT_IS_SUBQUERY;
  wrapped->info.query.correlation_level = 0;
  wrapped->info.query.all_distinct = PT_DISTINCT;

  parser_free_tree (parser, subq);
  return wrapped;
}

/*
 * pt_bind_remote_dml_subq () - Bind the source SELECT of a remote MERGE with a local source, which
 *   the sink evaluates stand-alone: run the same steps a top-level SELECT receives
 *   (pt_resolve_names -> pt_check_where -> pt_mark_union_leaf_nodes -> pt_semantic_check_local ->
 *   mq_translate). The SELECT is built after the statement is resolved, so it is not resolved with
 *   the statement.
 *   return: the translated subquery, or NULL on failure (parser error already set)
 *   parser(in)         : parser context
 *   subq(in)            : the source SELECT
 *   sc_info_ptr(in/out) : semantic check info; top_node is set to subq for the duration, then restored
 *   fail_msg(in)        : PT_INTERNAL_ERROR message if mq_translate returns NULL without setting an error
 */
static PT_NODE *
pt_bind_remote_dml_subq (PARSER_CONTEXT * parser, PT_NODE * subq, SEMANTIC_CHK_INFO * sc_info_ptr, const char *fail_msg)
{
  PT_NODE *saved_top = sc_info_ptr->top_node;

  pt_resolve_names (parser, subq, sc_info_ptr);
  if (pt_has_error (parser))
    {
      return NULL;
    }

  sc_info_ptr->top_node = subq;
  subq = pt_check_where (parser, subq);
  if (subq != NULL && !pt_has_error (parser))
    {
      subq = parser_walk_tree (parser, subq, pt_mark_union_leaf_nodes, NULL, pt_continue_walk, NULL);
    }
  if (subq != NULL && !pt_has_error (parser))
    {
      subq = parser_walk_tree (parser, subq, NULL, NULL, pt_semantic_check_local, sc_info_ptr);
    }
  if (subq != NULL && !pt_has_error (parser))
    {
      /* db_vdb.c skips the statement-level mq_translate for a remote DML, so the SELECT is
       * translated here */
      subq = pt_dblink_dml_translate_subq (parser, saved_top, subq, fail_msg);
    }
  sc_info_ptr->top_node = saved_top;

  return pt_has_error (parser) ? NULL : subq;
}

/* the SELECT list pt_dblink_merge_add_select_col builds */
typedef struct pt_dblink_merge_select_cols PT_DBLINK_MERGE_SELECT_COLS;
struct pt_dblink_merge_select_cols
{
  PT_NODE *list;
  bool out_of_memory;
};

/* A pt_dblink_merge_walk_binds callback. It appends the source column to the SELECT list being
 * built, by its name alone. The list is bound over a copy of the source, so the column's own
 * resolution does not carry over. */
static void
pt_dblink_merge_add_select_col (PARSER_CONTEXT * parser, PT_NODE * value, bool is_key, void *arg)
{
  PT_DBLINK_MERGE_SELECT_COLS *cols = (PT_DBLINK_MERGE_SELECT_COLS *) arg;
  PT_NODE *name = pt_name (parser, value->info.name.original);

  if (name == NULL)
    {
      cols->out_of_memory = true;
      return;
    }
  cols->list = parser_append_node (name, cols->list);
}

/*
 * pt_dblink_merge_source_select () - Build and bind the SELECT a remote MERGE with a local source
 *   scans. It reads FROM a copy of the USING source taken before name resolution. It has one column
 *   per bound source column, in pt_dblink_merge_walk_binds () order.
 *   return: the bound SELECT, or NULL on failure (parser error set)
 *   parser(in): parser context
 *   merge(in): the statement's remote_stmt_as_written
 *   from(in): the copy of the USING spec
 *   sc_info_ptr(in/out): semantic check info, passed through to pt_bind_remote_dml_subq
 *
 * Note: The source alone is in the SELECT's FROM, so a column found by its name is the source's.
 *   A column the walk reports was resolved to the source, so the name is found there again.
 */
static PT_NODE *
pt_dblink_merge_source_select (PARSER_CONTEXT * parser, PT_NODE * merge, PT_NODE * from,
			       SEMANTIC_CHK_INFO * sc_info_ptr)
{
  PT_DBLINK_MERGE_SELECT_COLS cols = { NULL, false };
  PT_NODE *select;

  (void) pt_dblink_merge_walk_binds (parser, merge, pt_dblink_merge_add_select_col, &cols);
  if (pt_has_error (parser))
    {
      goto error_exit;
    }
  if (cols.out_of_memory)
    {
      PT_ERRORm (parser, merge, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      goto error_exit;
    }
  if (cols.list == NULL)
    {
      PT_INTERNAL_ERROR (parser, "remote MERGE: no value to bind from the source");
      goto error_exit;
    }
  select = parser_new_node (parser, PT_SELECT);
  if (select == NULL)
    {
      PT_ERRORm (parser, merge, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      goto error_exit;
    }
  select->info.query.q.select.list = cols.list;
  select->info.query.q.select.from = from;

  return pt_bind_remote_dml_subq (parser, select, sc_info_ptr, "remote MERGE: failed to translate the source");

error_exit:
  /* the list is not in a SELECT yet. from stays the caller's. */
  parser_free_tree (parser, cols.list);
  return NULL;
}

/*
 * pt_dblink_dml_sink_target () - Find the target of a remote DML that sends values to a sink.
 *   return: the target spec, or NULL when the statement is not such a sink
 *   node(in): a statement
 *
 * Note: A remote INSERT is such a sink only with a source SELECT. A remote MERGE is one with a
 *   local source.
 */
static PT_NODE *
pt_dblink_dml_sink_target (PT_NODE * node)
{
  PT_NODE *spec = NULL;

  switch (node->node_type)
    {
    case PT_INSERT:
      spec = (pt_get_subquery_of_insert_select (node) != NULL) ? node->info.insert.spec : NULL;
      break;
    case PT_DELETE:
      spec = node->info.delete_.spec;
      break;
    case PT_UPDATE:
      spec = node->info.update.spec;
      break;
    case PT_MERGE:
      spec = node->info.merge.into;
      break;
    default:
      break;
    }

  return (spec != NULL && PT_DBLINK_DML_IS_SINK (spec->info.spec.remote_server_name)) ? spec : NULL;
}

/* what pt_dblink_dml_spec_ref () looks for, and whether it found one */
typedef struct
{
  UINTPTR spec_id;
  bool found;
} PT_DBLINK_DML_SPEC_REF;

/*
 * pt_dblink_dml_spec_ref () - walk callback, tells whether a resolved tree reads a column of a spec
 *   arg(in/out): PT_DBLINK_DML_SPEC_REF
 */
static PT_NODE *
pt_dblink_dml_spec_ref (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_DBLINK_DML_SPEC_REF *ref = (PT_DBLINK_DML_SPEC_REF *) arg;

  (void) parser;

  if (node->node_type == PT_NAME && ref->spec_id != 0 && node->info.name.spec_id == ref->spec_id)
    {
      ref->found = true;
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/*
 * pt_dblink_dml_sink_subq () - Check and translate a local subquery of a remote DELETE or UPDATE
 *   sink.
 *   return: the subquery to use, or NULL with the parser error set
 *   parser(in): parser context
 *   stmt(in): the DELETE or the UPDATE, for error reporting
 *   target(in): its target spec
 *   subq(in): the subquery, resolved and checked with the statement
 *   clause(in): "WHERE" or "SET", to name the clause in both messages
 *
 * Note: The sink evaluates the subquery once, with no target row. So a subquery that reads a target
 *   column is refused. The names were resolved with the statement, so the reference is found by its
 *   spec id, qualified or not. db_vdb.c skips the statement-level mq_translate for a remote DML, so
 *   the subquery is translated here.
 */
static PT_NODE *
pt_dblink_dml_sink_subq (PARSER_CONTEXT * parser, PT_NODE * stmt, PT_NODE * target, PT_NODE * subq, const char *clause)
{
  PT_DBLINK_DML_SPEC_REF ref = { target->info.spec.id, false };
  const char *dml = pt_dblink_dml_stmt_name (stmt, false);
  char msg[128];

  parser_walk_tree (parser, subq, pt_dblink_dml_spec_ref, &ref, NULL, NULL);
  if (ref.found)
    {
      snprintf (msg, sizeof (msg), "dblink: remote %s with a local subquery supports only a %s subquery that "
		"does not read the target", dml, clause);
      PT_ERRORc (parser, stmt, msg);
      return NULL;
    }

  snprintf (msg, sizeof (msg), "remote %s: failed to translate the %s subquery", dml, clause);

  return pt_dblink_dml_translate_subq (parser, stmt, subq, msg);
}

/*
 * pt_dblink_dml_has_marked_literal () - Tell whether a value holds a literal written with a charset
 *   introducer or a COLLATE modifier.
 *   return: true if so
 *   value(in): a literal, or an expression over literals and names
 *
 * Note: Such a literal goes out as written, and the remote need not read it alike. So no remote
 *   DML sink sends one. A literal inside a braced collection is not looked at.
 */
bool
pt_dblink_dml_has_marked_literal (PT_NODE * value)
{
  if (value == NULL)
    {
      return false;
    }

  if (value->node_type == PT_EXPR)
    {
      return pt_dblink_dml_has_marked_literal (value->info.expr.arg1)
	|| pt_dblink_dml_has_marked_literal (value->info.expr.arg2);
    }

  return value->node_type == PT_VALUE
    && (value->info.value.has_cs_introducer || value->info.value.print_charset || value->info.value.print_collation
	|| value->info.value.coll_modifier != 0);
}

/*
 * pt_dblink_dml_classify_value () - Tell how a remote DML sink sends a value of the statement.
 *   return: the class of the value
 *   value(in): the value, resolved
 *   target(in): the target spec
 *   source(in): the FROM list of the source SELECT of an INSERT, or NULL
 *
 * Note: A name is told by the spec it was resolved to. A literal, a target column and + - * / (and
 *   unary -) over those go out as text. A bare subquery and a column of the source are computed
 *   here and bound. A host variable would print as "?" with no bind, and a function call is text
 *   nothing checks, so both are refused. "||" is refused too. CUBRID and Oracle concatenate with
 *   it, and MySQL reads it as OR unless PIPES_AS_CONCAT is set. A literal with a charset introducer
 *   or a COLLATE modifier is refused as well.
 */
PT_DBLINK_VALUE_CLASS
pt_dblink_dml_classify_value (PT_NODE * value, PT_NODE * target, PT_NODE * source)
{
  PT_NODE *spec;

  if (value == NULL)
    {
      return PT_DBLINK_VALUE_REJECT;
    }

  if (PT_IS_QUERY (value))
    {
      return PT_DBLINK_VALUE_LOCAL_BIND;
    }

  switch (value->node_type)
    {
    case PT_VALUE:
      return pt_dblink_dml_has_marked_literal (value) ? PT_DBLINK_VALUE_REJECT : PT_DBLINK_VALUE_REMOTE_TEXT;

    case PT_NAME:
      if (value->info.name.meta_class != PT_NORMAL || value->info.name.spec_id == 0)
	{
	  return PT_DBLINK_VALUE_REJECT;
	}
      if (value->info.name.spec_id == target->info.spec.id)
	{
	  return PT_DBLINK_VALUE_REMOTE_TEXT;
	}
      for (spec = source; spec != NULL; spec = spec->next)
	{
	  if (value->info.name.spec_id == spec->info.spec.id)
	    {
	      return PT_DBLINK_VALUE_LOCAL_BIND;
	    }
	}
      return PT_DBLINK_VALUE_REJECT;

    case PT_EXPR:
      switch (value->info.expr.op)
	{
	case PT_PLUS:
	case PT_MINUS:
	case PT_TIMES:
	case PT_DIVIDE:
	case PT_UNARY_MINUS:
	  break;
	default:
	  return PT_DBLINK_VALUE_REJECT;
	}

      if (value->info.expr.arg3 != NULL
	  || pt_dblink_dml_classify_value (value->info.expr.arg1, target, source) != PT_DBLINK_VALUE_REMOTE_TEXT
	  || (value->info.expr.arg2 != NULL
	      && pt_dblink_dml_classify_value (value->info.expr.arg2, target, source) != PT_DBLINK_VALUE_REMOTE_TEXT))
	{
	  return PT_DBLINK_VALUE_REJECT;
	}
      return PT_DBLINK_VALUE_REMOTE_TEXT;

    default:
      return PT_DBLINK_VALUE_REJECT;
    }
}

/*
 * pt_dblink_dml_is_subquery_pred () - Tell whether a predicate compares something with a subquery
 *   through an operator the sink can push: IN, a quantified ANY or a scalar comparison.
 *   return: true if so. What stands on the left is not looked at.
 *   cond(in): a WHERE predicate
 *
 * Note: Each such shape is met by pushing the local values one at a time and letting the remote
 *   compare each. ALL is not. It needs a reduction ordered by the remote column.
 */
static bool
pt_dblink_dml_is_subquery_pred (PT_NODE * cond)
{
  if (cond == NULL || cond->node_type != PT_EXPR)
    {
      return false;
    }

  switch (cond->info.expr.op)
    {
    case PT_IS_IN:
    case PT_EQ_SOME:
    case PT_NE_SOME:
    case PT_LT_SOME:
    case PT_GT_SOME:
    case PT_LE_SOME:
    case PT_GE_SOME:
    case PT_EQ:
    case PT_NE:
    case PT_LT:
    case PT_GT:
    case PT_LE:
    case PT_GE:
      break;
    default:
      return false;
    }

  return cond->info.expr.arg2 != NULL && PT_IS_QUERY (cond->info.expr.arg2);
}

/*
 * pt_dblink_dml_pred_targets_can_overlap () - Tell whether the per-value remote predicates of a
 *   driving predicate can match the same remote row more than once.
 *   return: true if so
 *   cond(in): a driving predicate
 *
 * Note: The sink sends one statement per local value. Equality never overlaps. Distinct values
 *   match disjoint rows, and the values are de-duplicated. Every other quantified comparison
 *   overlaps. "col < 2" and "col < 3" share every row below 2. DELETE does not care, as a row is
 *   not deleted twice. UPDATE would write the row again, so only UPDATE asks this.
 */
static bool
pt_dblink_dml_pred_targets_can_overlap (PT_NODE * cond)
{
  switch (cond->info.expr.op)
    {
    case PT_NE_SOME:
    case PT_LT_SOME:
    case PT_GT_SOME:
    case PT_LE_SOME:
    case PT_GE_SOME:
      return true;

    default:
      return false;
    }
}

/*
 * pt_dblink_dml_exposed_name () - The name a spec is referred to by: its alias, or its table name
 *   without the owner. A local table's range variable carries its owner, and a remote target's does
 *   not.
 *   return: the name, or NULL
 *   spec(in): a spec
 */
static const char *
pt_dblink_dml_exposed_name (PT_NODE * spec)
{
  const char *name = NULL;

  if (spec->info.spec.range_var != NULL)
    {
      name = spec->info.spec.range_var->info.name.original;
    }
  else if (spec->info.spec.entity_name != NULL && spec->info.spec.entity_name->node_type == PT_NAME)
    {
      name = spec->info.spec.entity_name->info.name.original;
    }

  return (name != NULL) ? sm_remove_qualifier_name (name) : NULL;
}

/*
 * pt_dblink_dml_value_reads_name () - Tell whether a value sent as remote text reads a name.
 *   return: true if a name is in it
 *   value(in): the value, which pt_dblink_dml_classify_value () told to be remote text
 */
static bool
pt_dblink_dml_value_reads_name (PT_NODE * value)
{
  if (value == NULL)
    {
      return false;
    }
  if (value->node_type == PT_NAME)
    {
      return true;
    }
  if (value->node_type == PT_EXPR)
    {
      return pt_dblink_dml_value_reads_name (value->info.expr.arg1)
	|| pt_dblink_dml_value_reads_name (value->info.expr.arg2);
    }
  return false;
}

/*
 * pt_dblink_dml_check_odku () - Tell whether every ON DUPLICATE KEY UPDATE assignment of a remote
 *   INSERT ... SELECT can go to the remote.
 *   return: true if so
 *   node(in): the INSERT, resolved
 *   target(in): its target spec
 *
 * Note: A literal the remote reads the same way is printed into the statement. So is a target
 *   column, or + - * / over target columns and literals, which the remote computes on the row it
 *   updates, as for an UPDATE SET value. A column of the source SELECT is bound per row. Anything
 *   else is refused, an expression over source columns included. A computed value belongs in the
 *   source SELECT.
 *   When a table of the source has the exposed name of the target, a name qualified by it could
 *   mean either. Name resolution takes the target, and the user may have meant the source. A value
 *   that reads a name is refused then.
 */
static bool
pt_dblink_dml_check_odku (PT_NODE * node, PT_NODE * target)
{
  PT_NODE *subq = pt_get_subquery_of_insert_select (node);
  PT_NODE *source, *assign, *lhs, *rhs, *spec;
  const char *target_name;
  bool name_in_source = false;

  /* The bound values are carried in one select list, which a set operation does not have. */
  source = (subq != NULL && subq->node_type == PT_SELECT) ? subq->info.query.q.select.from : NULL;

  target_name = pt_dblink_dml_exposed_name (target);
  for (spec = source; spec != NULL && target_name != NULL; spec = spec->next)
    {
      if (pt_str_compare (pt_dblink_dml_exposed_name (spec), target_name, CASE_INSENSITIVE) == 0)
	{
	  name_in_source = true;
	  break;
	}
    }

  for (assign = node->info.insert.odku_assignments; assign != NULL; assign = assign->next)
    {
      if (assign->node_type != PT_EXPR || assign->info.expr.op != PT_ASSIGN)
	{
	  return false;
	}

      lhs = assign->info.expr.arg1;
      if (lhs == NULL || lhs->node_type != PT_NAME || lhs->info.name.original == NULL
	  || lhs->info.name.original[0] == '\0')
	{
	  return false;
	}

      rhs = assign->info.expr.arg2;
      switch (pt_dblink_dml_classify_value (rhs, target, source))
	{
	case PT_DBLINK_VALUE_LOCAL_BIND:
	  if (rhs->node_type != PT_NAME)
	    {
	      return false;
	    }
	  continue;

	case PT_DBLINK_VALUE_REMOTE_TEXT:
	  if (name_in_source && pt_dblink_dml_value_reads_name (rhs))
	    {
	      return false;
	    }
	  if (rhs->node_type == PT_NAME
	      || (rhs->node_type == PT_EXPR
		  && !(rhs->info.expr.op == PT_UNARY_MINUS && rhs->info.expr.arg1 != NULL
		       && rhs->info.expr.arg1->node_type == PT_VALUE)))
	    {
	      /* Over target columns. Its literals are not looked at, as in an UPDATE SET value. */
	      continue;
	    }
	  break;

	default:
	  return false;
	}

      /* A negative literal is a sign over the number until it is folded. */
      if (rhs->node_type == PT_EXPR && rhs->info.expr.op == PT_UNARY_MINUS)
	{
	  rhs = rhs->info.expr.arg1;
	  if (!PT_IS_NUMERIC_TYPE (rhs->type_enum))
	    {
	      return false;
	    }
	}

      /* A braced container of literals is a value node too, and so is a parenthesized list. So the
       * types that may go are named. */
      if (rhs->node_type != PT_VALUE
	  || !(PT_IS_NUMERIC_TYPE (rhs->type_enum) || PT_IS_SIMPLE_CHAR_STRING_TYPE (rhs->type_enum)
	       || PT_IS_DATE_TIME_TYPE (rhs->type_enum) || rhs->type_enum == PT_TYPE_NULL))
	{
	  return false;
	}
    }

  return true;
}

/* what pt_dblink_dml_cte_ref () looks for, and whether it found one */
typedef struct
{
  PT_NODE *cte_list;
  bool found;
} PT_DBLINK_DML_CTE_REF;

/*
 * pt_dblink_dml_cte_ref () - walk callback, tells whether a resolved tree reads one of the given
 *   CTEs
 *   arg(in/out): PT_DBLINK_DML_CTE_REF
 */
static PT_NODE *
pt_dblink_dml_cte_ref (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_DBLINK_DML_CTE_REF *ref = (PT_DBLINK_DML_CTE_REF *) arg;
  PT_NODE *cte;

  (void) parser;

  if (node->node_type != PT_SPEC || !PT_SPEC_IS_CTE (node))
    {
      return node;
    }

  for (cte = ref->cte_list; cte != NULL; cte = cte->next)
    {
      if (node->info.spec.cte_pointer->info.pointer.node == cte)
	{
	  ref->found = true;
	  *continue_walk = PT_STOP_WALK;
	  break;
	}
    }
  return node;
}

/*
 * pt_dblink_dml_check_sink () - Judge the shape of a remote DML sink.
 *   return: none. When the sink cannot run the statement, the parser error is set.
 *   parser(in): parser context
 *   node(in): the INSERT, the DELETE or the UPDATE, its names resolved
 *   target(in): its target spec
 *
 * Note: The gate chose the sink before name resolution, by what the statement reads. The shape is
 *   judged here, where a name is told by the spec it was resolved to. A SET column and the key of
 *   the predicate are both columns of the target, so they are matched by name.
 *   A DELETE needs a single WHERE predicate, <target column> <op> (subquery). An UPDATE takes that
 *   predicate or no WHERE. Each SET value of it is a bare subquery or text the remote computes, and
 *   the SET leaves the column of an IN or = ANY predicate alone. A row one statement writes could
 *   otherwise match the key of a later statement and be updated again.
 */
static void
pt_dblink_dml_check_sink (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * target)
{
  PT_NODE *cond, *with, *key = NULL;
  PT_ASSIGNMENTS_HELPER ea;
  const char *dml, *accepted = NULL;
  bool driving_pred, other_op, has_local = false;
  char errmsg[256];

  if (node->node_type == PT_INSERT)
    {
      if (node->info.insert.odku_assignments != NULL && !pt_dblink_dml_check_odku (node, target))
	{
	  PT_ERROR (parser, target, "dblink: remote INSERT with local data supports only constants, source columns "
		    "and + - * / over target columns in ON DUPLICATE KEY UPDATE");
	  return;
	}
      return;
    }

  dml = pt_dblink_dml_stmt_name (node, false);
  cond = (node->node_type == PT_DELETE) ? node->info.delete_.search_cond : node->info.update.search_cond;

  /* The sink runs each subquery on its own. It builds nothing for a WITH clause of the statement,
   * so a subquery that reads one has no producer. A WITH clause inside the subquery is run with
   * it. A WITH clause of the statement that nothing reads does no harm. */
  with = (node->node_type == PT_DELETE) ? node->info.delete_.with : node->info.update.with;
  if (with != NULL)
    {
      PT_DBLINK_DML_CTE_REF cte_ref = { with->info.with_clause.cte_definition_list, false };

      parser_walk_tree (parser, cond, pt_dblink_dml_cte_ref, &cte_ref, NULL, NULL);
      if (!cte_ref.found && node->node_type == PT_UPDATE)
	{
	  parser_walk_tree (parser, node->info.update.assignment, pt_dblink_dml_cte_ref, &cte_ref, NULL, NULL);
	}
      if (cte_ref.found)
	{
	  snprintf (errmsg, sizeof (errmsg), "dblink: remote %s with a local subquery supports only a WITH clause "
		    "written inside the subquery, not on the statement", dml);
	  PT_ERRORc (parser, target, errmsg);
	  return;
	}
    }

  driving_pred = (cond != NULL && cond->next == NULL && pt_dblink_dml_is_subquery_pred (cond));
  /* a single predicate over a subquery, through an operator the sink does not push */
  other_op = (!driving_pred && cond != NULL && cond->next == NULL && cond->node_type == PT_EXPR
	      && cond->info.expr.arg2 != NULL && PT_IS_QUERY (cond->info.expr.arg2));
  if (driving_pred)
    {
      key = cond->info.expr.arg1;
      if (key == NULL || key->node_type != PT_NAME
	  || pt_dblink_dml_classify_value (key, target, NULL) != PT_DBLINK_VALUE_REMOTE_TEXT)
	{
	  /* The statement has a single subquery predicate. It lacks a single column for the remote
	   * to compare each value against. */
	  snprintf (errmsg, sizeof (errmsg), "dblink: remote %s with a local subquery supports only a single "
		    "column on the left of the WHERE subquery predicate", dml);
	  PT_ERRORc (parser, target, errmsg);
	  return;
	}

      /* The remote compares the column with each local value. DBLink does not read a value of
       * this type, so nothing tells how to send a local value for the comparison to come out as it
       * would here. */
      if (pt_dblink_type_is_unreadable (key->type_enum))
	{
	  snprintf (errmsg, sizeof (errmsg), "dblink: remote %s with a local subquery supports only a column of a "
		    "type DBLink can read on the left of the WHERE subquery predicate", dml);
	  PT_ERRORc (parser, target, errmsg);
	  return;
	}
    }

  if (node->node_type == PT_DELETE)
    {
      if (!driving_pred)
	{
	  accepted = other_op
	    ? "IN, a quantified ANY or a scalar comparison in the WHERE subquery predicate"
	    : "a single uncorrelated WHERE subquery";
	}
    }
  else if (driving_pred && pt_dblink_dml_pred_targets_can_overlap (cond))
    {
      accepted = "IN, = ANY or a scalar comparison; the other quantified forms would update a row twice";
    }
  else if (cond != NULL && !driving_pred)
    {
      accepted = other_op
	? "IN, = ANY or a scalar comparison in the WHERE subquery predicate"
	: "a single uncorrelated WHERE subquery, or no WHERE";
    }
  else
    {
      has_local = driving_pred;

      pt_init_assignments_helper (parser, &ea, node->info.update.assignment);
      while (accepted == NULL && pt_get_next_assignment (&ea))
	{
	  if (!ea.is_n_column && ea.rhs != NULL && PT_IS_QUERY (ea.rhs))
	    {
	      has_local = true;
	    }
	  else if (ea.is_n_column || pt_dblink_dml_classify_value (ea.rhs, target, NULL) != PT_DBLINK_VALUE_REMOTE_TEXT)
	    {
	      accepted = pt_dblink_dml_has_marked_literal (ea.rhs)
		? "SET literals with no charset introducer and no COLLATE modifier"
		: "SET values that are a bare subquery or an expression the remote computes";
	    }
	}

      if (accepted == NULL && driving_pred && (cond->info.expr.op == PT_IS_IN || cond->info.expr.op == PT_EQ_SOME))
	{
	  pt_init_assignments_helper (parser, &ea, node->info.update.assignment);
	  while (accepted == NULL && pt_get_next_assignment (&ea))
	    {
	      if (ea.lhs != NULL && ea.lhs->node_type == PT_NAME
		  && pt_str_compare (ea.lhs->info.name.original, key->info.name.original, CASE_INSENSITIVE) == 0)
		{
		  accepted = "a SET that leaves the IN or = ANY column unchanged; assigning it would update a "
		    "row twice";
		}
	    }
	}

      if (accepted == NULL && !has_local)
	{
	  PT_ERROR (parser, target, "dblink: this combination of local and remote references is not supported");
	  return;
	}
    }

  if (accepted != NULL)
    {
      snprintf (errmsg, sizeof (errmsg), "dblink: remote %s with a local subquery supports only %s", dml, accepted);
      PT_ERRORc (parser, target, errmsg);
      return;
    }
}

/*
 * pt_dblink_dml_type_family () - Tell the family of a type, for the driving values of a remote
 *   UPDATE.
 *   return: 0 for a type of no family, or a number that two types of one family share
 *   type(in): a type
 */
static int
pt_dblink_dml_type_family (PT_TYPE_ENUM type)
{
  if (PT_IS_NUMERIC_TYPE (type))
    {
      return 1;
    }
  if (PT_IS_CHAR_STRING_TYPE (type))
    {
      return 2;
    }
  if (PT_IS_BIT_STRING_TYPE (type))
    {
      return 3;
    }
  if (PT_IS_DATE_TIME_TYPE (type))
    {
      return 4;
    }
  if (type == PT_TYPE_JSON)
    {
      return 5;
    }
  return 0;
}

/*
 * pt_dblink_update_driving_types_agree () - Tell whether the values of a remote UPDATE's IN / = ANY
 *   driving subquery are of the type family of the column they are compared with.
 *   return: true if so
 *   parser(in): parser context
 *   key(in): the target column
 *   subq(in): the driving subquery, type checked
 *
 * Note: The values are made distinct here, in their own type, and the remote compares each with the
 *   column in the column's type. '1' and '01' are two values here and one INT there, so the row
 *   would be updated twice. Within a family, values that differ here differ there too, as long as
 *   a remote string column has a binary collation. DBLink does not support a remote string column
 *   of another collation, such as a case-insensitive one, where two values could find one row.
 *   A value with no type yet, as a host variable has, cannot be told and is refused. A null
 *   changes no row.
 */
static bool
pt_dblink_update_driving_types_agree (PARSER_CONTEXT * parser, PT_NODE * key, PT_NODE * subq)
{
  PT_NODE *value = pt_get_select_list (parser, subq);
  int key_family, value_family;

  if (value == NULL || PT_IS_NULL_NODE (value))
    {
      return true;
    }

  key_family = pt_dblink_dml_type_family (key->type_enum);
  value_family = pt_dblink_dml_type_family (value->type_enum);

  return key_family != 0 && key_family == value_family;
}

/*
 * pt_dblink_dml_sink_finish () - Finish the semantic check of a remote DML sink resolved with its
 *   target's columns.
 *   return: none. On failure the parser error is set.
 *   parser(in): parser context
 *   node(in/out): the INSERT, the DELETE or the UPDATE, resolved and checked
 *
 * Note: The local subqueries are translated, since nothing else translates them. The driving
 *   subquery is the right side of the single WHERE predicate. An UPDATE holds one more per SET
 *   assignment. The values of an UPDATE's IN / = ANY driving subquery are made distinct. They must
 *   be of the column's type family for that.
 */
static void
pt_dblink_dml_sink_finish (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *target, *cond, *subq;
  PT_ASSIGNMENTS_HELPER ea;

  if (node->node_type == PT_INSERT)
    {
      pt_dblink_odku_carry_values_and_translate (parser, node);
      return;
    }

  target = (node->node_type == PT_DELETE) ? node->info.delete_.spec : node->info.update.spec;
  cond = (node->node_type == PT_DELETE) ? node->info.delete_.search_cond : node->info.update.search_cond;

  /* The type check folds a subquery whose WHERE is constant false into a null value. The driving
   * subquery then has no value to send, so the statement changes no row. Its WHERE becomes a
   * false value, which is what a local statement gets, and no statement goes to the remote. This
   * holds because every operator pt_dblink_dml_check_sink () lets in (IN, ANY, a scalar
   * comparison) matches no row on an empty set. */
  if (cond != NULL && cond->next == NULL && cond->node_type == PT_EXPR && cond->info.expr.arg2 != NULL
      && cond->info.expr.arg2->node_type == PT_VALUE && cond->info.expr.arg2->info.value.is_false_where)
    {
      PT_NODE *false_where = parser_new_node (parser, PT_VALUE);

      if (false_where == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  return;
	}
      false_where->line_number = cond->line_number;
      false_where->column_number = cond->column_number;
      false_where->type_enum = PT_TYPE_LOGICAL;
      false_where->info.value.data_value.i = 0;
      (void) pt_value_to_db (parser, false_where);

      parser_free_tree (parser, cond);
      if (node->node_type == PT_DELETE)
	{
	  node->info.delete_.search_cond = false_where;
	}
      else
	{
	  node->info.update.search_cond = false_where;
	}
      return;
    }

  if (cond != NULL && cond->next == NULL && cond->node_type == PT_EXPR && cond->info.expr.arg2 != NULL
      && PT_IS_QUERY (cond->info.expr.arg2))
    {
      if (node->node_type == PT_UPDATE && (cond->info.expr.op == PT_IS_IN || cond->info.expr.op == PT_EQ_SOME)
	  && cond->info.expr.arg1 != NULL && cond->info.expr.arg1->node_type == PT_NAME
	  && !pt_dblink_update_driving_types_agree (parser, cond->info.expr.arg1, cond->info.expr.arg2))
	{
	  PT_ERROR (parser, target, "dblink: remote UPDATE with a local subquery supports only IN or = ANY values of "
		    "the type family of the column; a value of another family could update a row twice");
	  return;
	}

      subq = pt_dblink_dml_sink_subq (parser, node, target, cond->info.expr.arg2, "WHERE");
      if (subq != NULL && node->node_type == PT_UPDATE
	  && (cond->info.expr.op == PT_IS_IN || cond->info.expr.op == PT_EQ_SOME))
	{
	  subq = pt_dblink_update_fold_driving_values (parser, subq);
	}
      if (subq != NULL)
	{
	  cond->info.expr.arg2 = subq;
	}
    }

  if (node->node_type != PT_UPDATE)
    {
      return;
    }

  pt_init_assignments_helper (parser, &ea, node->info.update.assignment);
  while (!pt_has_error (parser) && pt_get_next_assignment (&ea))
    {
      if (ea.rhs != NULL && PT_IS_QUERY (ea.rhs))
	{
	  subq = pt_dblink_dml_sink_subq (parser, node, target, ea.rhs, "SET");
	  if (subq != NULL)
	    {
	      ea.assignment->info.expr.arg2 = subq;
	    }
	}
    }
}

/*
 * pt_check_with_info () -  do name resolution & semantic checks on this tree
 *   return:  statement if no errors, NULL otherwise
 *   parser(in): the parser context
 *   node(in): a parsed sql statement that needs to be checked.
 *   info(in): NULL or info->attrdefs is a vclass' attribute defs list
 */

static PT_NODE *
pt_check_with_info (PARSER_CONTEXT * parser, PT_NODE * node, SEMANTIC_CHK_INFO * info)
{
  PT_NODE *next;
  SEMANTIC_CHK_INFO sc_info = { NULL, NULL, 0, 0, 0, false, false, false };
  SEMANTIC_CHK_INFO *sc_info_ptr = info;
  bool save_donot_fold = false;
  /* The copy of the USING that the source SELECT of a remote MERGE with a local source reads,
   * taken before name resolution. It is set only on the statement's first check, so the steps it
   * guards run once. */
  PT_NODE *merge_src_from = NULL;
  bool ddl_has_host_var = false;

  assert (parser != NULL);

  if (!node)
    {
      return NULL;
    }

  /* If it is an internally created statement, set its host variable info again to search host variables at parent
   * parser */
  SET_HOST_VARIABLES_IF_INTERNAL_STATEMENT (parser);

  if (sc_info_ptr == NULL)
    {
      sc_info_ptr = &sc_info;
    }
  if (info)
    {
      save_donot_fold = sc_info_ptr->donot_fold;	/* save */
    }

  sc_info_ptr->top_node = node;
  sc_info_ptr->donot_fold = false;
  next = node->next;
  node->next = NULL;

  switch (node->node_type)
    {
    case PT_UPDATE:
      /*
       * If it is an update object, get the object to update, and create an
       * entity so that pt_resolve_names will work.
       * THIS NEEDS TO BE MOVED INTO RESOLVE NAMES.
       */
      if (node->info.update.object_parameter != NULL)
	{
	  pt_resolve_object (parser, node);
	}
      [[fallthrough]];

    case PT_HOST_VAR:
    case PT_EXPR:
    case PT_NAME:
    case PT_VALUE:
    case PT_FUNCTION:

    case PT_DELETE:
    case PT_INSERT:
    case PT_METHOD_CALL:
    case PT_UNION:
    case PT_INTERSECTION:
    case PT_DIFFERENCE:
    case PT_SELECT:
    case PT_EVALUATE:
    case PT_SET_XACTION:
    case PT_SCOPE:
    case PT_DO:
    case PT_SET_SESSION_VARIABLES:
    case PT_MERGE:
#if 0				/* to disable TEXT */
      /* we postpone TEXT resolution of a insert statement at '*' resolution if (node->node_type == PT_INSERT) {
       * pt_resolve_insert_external(parser, node); } else */
      if (node->node_type == PT_DELETE)
	{
	  pt_resolve_delete_external (parser, node);
	}
      else if (node->node_type == PT_UPDATE)
	{
	  pt_resolve_update_external (parser, node);
	}
#endif /* 0 */

      sc_info_ptr->system_class = false;
      if (!pt_has_error (parser))
	{
	  if ((node->node_type == PT_INSERT && node->info.insert.spec->info.spec.remote_server_name)
	      || (node->node_type == PT_DELETE && node->info.delete_.spec->info.spec.remote_server_name)
	      || (node->node_type == PT_UPDATE && node->info.update.spec->info.spec.remote_server_name)
	      || (node->node_type == PT_MERGE && node->info.merge.into->info.spec.remote_server_name))
	    {
	      PT_NODE *sink_target = pt_dblink_dml_sink_target (node);

	      /* A statement sent as text is parsed and checked by the remote server. Its remote
	       * columns have no type here, so it leaves now. */
	      if (sink_target == NULL)
		{
		  if (parser->host_var_classified == node)
		    {
		      /* CBRD-27583: a remote DML resolves no names here, so its positions are classified on their own */
		      parser->host_var_classified = NULL;
		      node = pt_classify_host_var_positions (parser, node, NULL, NULL);
		    }
		  break;
		}

	      /* A sink resolves its names with the rest of the statement, so its target takes its
	       * columns first. The statement then goes on to the steps below. A target already in
	       * that shape is a statement checked again. */
	      if (!PT_SPEC_IS_DERIVED (sink_target))
		{
		  if (pt_dblink_dml_target_as_derived (parser, sink_target) != NO_ERROR)
		    {
		      PT_INTERNAL_ERROR (parser, "remote DML sink: failed to take the target's columns");
		      break;
		    }
		  /* Asked now. Name resolution fills an empty column list with the target's
		   * columns. */
		  if (node->node_type == PT_INSERT && node->info.insert.attr_list == NULL)
		    {
		      sink_target->info.spec.remote_server_name->info.dblink_table.dml_no_col_list = true;
		    }
		  pt_gather_dblink_cols_in_dml_target (parser, node, sink_target);

		  /* A remote MERGE with a local source scans a SELECT over its source. The SELECT
		   * reads a copy of the USING taken before name resolution. */
		  if (node->node_type == PT_MERGE)
		    {
		      merge_src_from = parser_copy_tree (parser, node->info.merge.using_clause);
		      if (merge_src_from == NULL)
			{
			  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
			  break;
			}
		    }
		}
	    }
	}

      if (parser->flag.is_parsing_static_sql == 1)
	{
	  /* must be done before pt_semantic_check_local () which takes INTO clauses out of the operands */
	  (void) parser_walk_tree (parser, node, pt_check_into_clause_in_set_operand, NULL, NULL, NULL);
	  if (pt_has_error (parser))
	    {
	      break;
	    }
	}

      node = pt_resolve_names (parser, node, sc_info_ptr);

      /* The shape of a sink is judged on the names just resolved, ahead of the type check. The
       * statement is still as written then, and a refused shape is named before a type error. */
      if (!pt_has_error (parser) && node != NULL)
	{
	  PT_NODE *sink_target = pt_dblink_dml_sink_target (node);

	  /* A MERGE is judged after the type check, on its clauses as written (merge_src_from below) */
	  if (sink_target != NULL && PT_SPEC_IS_DERIVED (sink_target) && node->node_type != PT_MERGE)
	    {
	      pt_dblink_dml_check_sink (parser, node, sink_target);
	    }
	}

      if (parser->flag.is_parsing_static_sql && !pt_has_error (parser))
	{
	  /* the text of a static SQL is taken before type checking and view translation transform the tree */
	  pt_collect_static_sql_edits (parser, node);
	}

      if (!pt_has_error (parser))
	{
	  node = pt_check_where (parser, node);
	}

      if (!pt_has_error (parser))
	{
	  if (sc_info_ptr->system_class && PT_IS_QUERY (node))
	    {
	      /* do not cache the result if a system class is involved in the query */
	      node->info.query.flag.reexecute = 1;
	      node->info.query.flag.do_cache = 0;
	      node->info.query.flag.do_not_cache = 1;
	      node->info.query.flag.has_system_class = 1;
	    }

	  if (node->node_type == PT_UPDATE || node->node_type == PT_DELETE || node->node_type == PT_INSERT
	      || node->node_type == PT_UNION || node->node_type == PT_INTERSECTION || node->node_type == PT_DIFFERENCE
	      || node->node_type == PT_SELECT || node->node_type == PT_DO || node->node_type == PT_SET_SESSION_VARIABLES
	      || node->node_type == PT_MERGE)
	    {
	      /* may have WHERE clause */
	      int check = 0;

	      node = parser_walk_tree (parser, node, pt_check_and_replace_hostvar, &check, pt_continue_walk, NULL);
	      if (check)
		{
		  node->flag.cannot_prepare = 1;
		}

	      /* because the statement has some object type PT_PARAMETER, it cannot be prepared */
	      if (parent_parser != NULL)
		{
		  node->flag.cannot_prepare = 1;
		}
	    }

	  node = parser_walk_tree (parser, node, pt_mark_union_leaf_nodes, NULL, pt_continue_walk, NULL);

	  if (merge_src_from != NULL && !pt_has_error (parser))
	    {
	      /* A remote MERGE with a local source sends its clauses as written. Type checking
	       * below wraps a value in a CUBRID cast, turns a SET literal into a CUBRID literal
	       * of the column type, and computes a constant expression ahead. Another vendor
	       * may not take the result. */
	      node->info.merge.remote_stmt_as_written = parser_copy_tree (parser, node);
	      if (node->info.merge.remote_stmt_as_written == NULL)
		{
		  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
		}
	    }

	  if (!pt_has_error (parser))
	    {
	      /* remove unnecessary variable */
	      node = parser_walk_tree (parser, node, NULL, NULL, pt_semantic_check_local, sc_info_ptr);

	      if (!pt_has_error (parser))
		{
		  /* This must be done before CNF since we are adding disjuncts to the "IS NULL" expression. */
		  node = parser_walk_tree (parser, node, pt_expand_isnull_preds, node, NULL, NULL);
		}
	    }

	  if (merge_src_from != NULL && node != NULL && !pt_has_error (parser))
	    {
	      /* A remote MERGE with a local source. The keys are checked on the statement, where
	       * type checking marks a key that compares with a conversion. The gate reads the
	       * clauses as they are sent, and the source SELECT is laid out from them too, as
	       * XASL generation lays out the remote text. So the bound columns are the ones those
	       * clauses name. */
	      if (pt_dblink_merge_check_key_types (parser, node) == NO_ERROR
		  && pt_dblink_merge_is_inscope (parser, node->info.merge.remote_stmt_as_written))
		{
		  node->info.merge.remote_source_select =
		    pt_dblink_merge_source_select (parser, node->info.merge.remote_stmt_as_written, merge_src_from,
						   sc_info_ptr);
		}
	    }
	}

      /* A sink resolved with its target's columns is finished here, after the checks above. */
      if (!pt_has_error (parser) && node != NULL)
	{
	  PT_NODE *sink_target = pt_dblink_dml_sink_target (node);

	  if (sink_target != NULL && PT_SPEC_IS_DERIVED (sink_target) && node->node_type != PT_MERGE)
	    {
	      pt_dblink_dml_sink_finish (parser, node);
	    }
	}

      break;

    case PT_CREATE_INDEX:
    case PT_ALTER_INDEX:
    case PT_DROP_INDEX:
      if (pt_ddl_has_host_var (parser, node))
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_HOSTVAR_IN_DDL);
	}
      else
	{
	  sc_info_ptr->system_class = false;
	  node = pt_resolve_names (parser, node, sc_info_ptr);
	  if (!pt_has_error (parser) && node->node_type == PT_CREATE_INDEX)
	    {
	      pt_check_create_index (parser, node);
	    }

	  if (!pt_has_error (parser) && (node->node_type == PT_DROP_INDEX || node->node_type == PT_ALTER_INDEX))
	    {
	      pt_check_function_index_expr (parser, node);
	    }

	  if (!pt_has_error (parser) && node->node_type == PT_ALTER_INDEX)
	    {
	      DB_OBJECT *db_obj = NULL;
	      PT_NODE *name = NULL;

	      if (node->info.index.indexed_class)
		{
		  name = node->info.index.indexed_class->info.spec.entity_name;
		  db_obj = db_find_class (name->info.name.original);

		  if (db_obj == NULL)
		    {
		      PT_ERRORmf (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_A_CLASS,
				  name->info.name.original);
		    }
		}

	      if (!pt_has_error (parser))
		{
		  pt_check_filter_index_expr (parser, node->info.index.column_names, node->info.index.where, db_obj);
		}
	    }

	  if (!pt_has_error (parser))
	    {
	      node = pt_semantic_type (parser, node, info);
	    }

	  if (node && !pt_has_error (parser))
	    {
	      if (node->info.index.where && pt_false_search_condition (parser, node->info.index.where))
		{
		  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_FILTER_INDEX,
			      pt_short_print (parser, node->info.index.where));
		}
	    }

	  if (node && !pt_has_error (parser))
	    {
	      if (node->info.index.function_expr
		  && !pt_is_function_index_expr (parser, node->info.index.function_expr->info.sort_spec.expr, true))
		{
		  break;
		}
	    }

	  if (node && !pt_has_error (parser))
	    {
	      node = parser_walk_tree (parser, node, NULL, NULL, pt_semantic_check_local, sc_info_ptr);

	      if (!pt_has_error (parser))
		{
		  /* This must be done before CNF since we are adding disjuncts to the "IS NULL" expression. */
		  node = parser_walk_tree (parser, node, pt_expand_isnull_preds, node, NULL, NULL);
		}
	    }
	}
      break;

    case PT_SAVEPOINT:
      if ((node->info.savepoint.save_name) && (node->info.savepoint.save_name->info.name.meta_class == PT_PARAMETER))
	{
	  node = pt_resolve_names (parser, node, sc_info_ptr);
	}
      break;

    case PT_ROLLBACK_WORK:
      if ((node->info.rollback_work.save_name)
	  && (node->info.rollback_work.save_name->info.name.meta_class == PT_PARAMETER))
	{
	  node = pt_resolve_names (parser, node, sc_info_ptr);
	}
      break;

    case PT_AUTH_CMD:
      break;			/* see GRANT/REVOKE */

    case PT_DROP:
      pt_check_drop (parser, node);
      break;

    case PT_VACUUM:
      pt_check_vacuum (parser, node);
      break;

    case PT_GRANT:
    case PT_REVOKE:
      pt_check_grant_revoke (parser, node);
      break;

    case PT_TRUNCATE:
      pt_check_truncate (parser, node);
      if (parser->flag.is_parsing_static_sql && !pt_has_error (parser))
	{
	  /* the text of a static SQL is kept as written (see pt_collect_static_sql_edits ()) */
	  pt_collect_static_sql_edits (parser, node);
	}
      break;

    case PT_KILL_STMT:
      pt_check_kill (parser, node);
      break;

    case PT_ALTER_SERIAL:
      pt_check_alter_serial (parser, node);
      break;
    case PT_ALTER_TRIGGER:
    case PT_ALTER_USER:
    case PT_CREATE_SERIAL:
    case PT_CREATE_TRIGGER:
    case PT_DROP_SERIAL:
    case PT_DROP_TRIGGER:
    case PT_DROP_USER:
    case PT_RENAME:
    case PT_RENAME_TRIGGER:
      break;

    case PT_UPDATE_STATS:
      pt_check_update_stats (parser, node);
      break;

    case PT_CREATE_SERVER:
    case PT_ALTER_SERVER:
    case PT_DROP_SERVER:
    case PT_RENAME_SERVER:
      pt_check_server_owners (parser, node);
      break;

    case PT_ALTER:
      ddl_has_host_var = pt_ddl_has_host_var (parser, node);
      pt_check_alter (parser, node, ddl_has_host_var);

      if (node->info.alter.code == PT_ADD_ATTR_MTHD || node->info.alter.code == PT_ADD_INDEX_CLAUSE)
	{
	  if (ddl_has_host_var)
	    {
	      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_HOSTVAR_IN_DDL);
	      break;
	    }
	}

      if (node->info.alter.code == PT_ADD_INDEX_CLAUSE)
	{
	  /* apply typechecking on ALTER TABLE ADD INDEX statements, to check the expression in the WHERE clause of
	   * a partial index */
	  PT_NODE *p = node->info.alter.create_index;
	  assert (p != NULL);

	  while (p)
	    {
	      sc_info_ptr->system_class = false;
	      p = pt_resolve_names (parser, p, sc_info_ptr);
	      if (p && !pt_has_error (parser))
		{
		  pt_check_create_index (parser, p);
		}

	      if (!pt_has_error (parser))
		{
		  p = pt_semantic_type (parser, p, info);
		}

	      if (p && !pt_has_error (parser))
		{
		  p = parser_walk_tree (parser, p, NULL, NULL, pt_semantic_check_local, sc_info_ptr);

		  if (p && !pt_has_error (parser))
		    {
		      /* This must be done before CNF since we are adding disjuncts to the "IS NULL" expression. */
		      p = parser_walk_tree (parser, p, pt_expand_isnull_preds, p, NULL, NULL);
		    }
		}

	      if (p != NULL && !pt_has_error (parser) && p->info.index.function_expr != NULL
		  && !pt_is_function_index_expr (parser, p->info.index.function_expr->info.sort_spec.expr, true))
		{
		  break;
		}
	      if (p && !pt_has_error (parser))
		{
		  p = p->next;
		}
	      else
		{
		  break;
		}
	    }
	}
      break;

    case PT_CREATE_ENTITY:
      pt_check_create_entity (parser, node);
      break;

    case PT_CREATE_USER:
      pt_check_create_user (parser, node);
      break;

    case PT_ALTER_SYNONYM:
      pt_check_alter_synonym (parser, node);
      break;

    case PT_CREATE_SYNONYM:
      pt_check_create_synonym (parser, node);
      break;

    case PT_DROP_SYNONYM:
      pt_check_drop_synonym (parser, node);
      break;

    case PT_RENAME_SYNONYM:
      pt_check_rename_synonym (parser, node);
      break;

    case PT_CREATE_SENSITIVITY_LABEL:
    case PT_ALTER_SENSITIVITY_LABEL:
    case PT_DROP_SENSITIVITY_LABEL:
      pt_check_sensitivity_label (parser, node);
      break;

    case PT_CREATE_STORED_PROCEDURE:
      pt_check_create_stored_procedure (parser, node);
      break;

    case PT_CREATE_PACKAGE:
      pt_check_create_package (parser, node);
      break;

    default:
      break;
    }

  /* restore list link, if any */
  if (node)
    {
      node->next = next;
    }

  if (info)
    {
      sc_info_ptr->donot_fold = save_donot_fold;	/* restore */
    }

  RESET_HOST_VARIABLES_IF_INTERNAL_STATEMENT (parser);

  if (er_errid () == ER_LK_UNILATERALLY_ABORTED)
    {
      PT_ERRORc (parser, node, db_error_string (3));
    }

  if (pt_has_error (parser))
    {
      pt_register_orphan (parser, node);
      return NULL;
    }
  else
    {
      return node;
    }
}

/*
 * pt_semantic_quick_check_node () - perform semantic validation on a
 *				     node that is not necessarily part of a
 *				     statement
 * return : modified node or NULL on error
 * parser (in)	    : parser context
 * entity_name (in) : PT_NAME of the class containing attributes from node
 * node (in)	    : node to check
 *
 *  Note: Callers of this function need both the spec and the node after
 *  the call. This is why we have to pass pointers to PT_NODE*
 */
PT_NODE *
pt_semantic_quick_check_node (PARSER_CONTEXT * parser, PT_NODE ** spec_p, PT_NODE ** node_p)
{
  SEMANTIC_CHK_INFO sc_info = { NULL, NULL, 0, 0, 0, false, false, false };
  int error = NO_ERROR;
  PT_NODE *node = NULL;

  /* resolve names */
  error = pt_quick_resolve_names (parser, spec_p, node_p, &sc_info);
  if (error != NO_ERROR || pt_has_error (parser))
    {
      return NULL;
    }

  node = *node_p;

  /* perform semantic check */
  node = pt_semantic_type (parser, node, &sc_info);
  if (node == NULL)
    {
      return NULL;
    }
  node_p = &node;
  return node;
}

/*
 * pt_semantic_check () -
 *   return: PT_NODE *(modified) if no errors, else NULL if errors
 *   parser(in):
 *   node(in): statement a parsed sql statement that needs to be checked
 */

PT_NODE *
pt_semantic_check (PARSER_CONTEXT * parser, PT_NODE * node)
{
  return pt_check_with_info (parser, node, NULL);
}

/*
 * pt_find_class () -
 *   return: DB_OBJECT * for the class whose name is in p,
 *           NULL if not a class name
 *   parser(in):
 *   p(in): a PT_NAME node
 *
 * Note :
 * Finds CLASS VCLASS VIEW only
 */
static DB_OBJECT *
pt_find_class (PARSER_CONTEXT * parser, PT_NODE * p, bool for_update)
{
  if (!p)
    return 0;

  if (p->node_type != PT_NAME)
    return 0;

  return db_find_class_with_purpose (p->info.name.original, for_update);
}


/*
 * pt_check_unique_attr () - check that there are no duplicate attr
 *                           in given list
 *   return: none
 *   parser(in): the parser context
 *   entity_name(in): class name or index name
 *   att(in): an attribute definition list
 *   att_type(in): an attribute definition type list
 */
static void
pt_check_unique_attr (PARSER_CONTEXT * parser, const char *entity_name, PT_NODE * att, PT_NODE_TYPE att_type)
{
  PT_NODE *p, *q, *p_nam, *q_nam;

  assert (parser != NULL);
  if (!att)
    {
      return;
    }

  for (p = att; p; p = p->next)
    {
      if (p->node_type != att_type)
	{
	  continue;		/* give up */
	}

      p_nam = NULL;		/* init */
      if (att_type == PT_ATTR_DEF)
	{
	  p_nam = p->info.attr_def.attr_name;
	}
      else if (att_type == PT_SORT_SPEC)
	{
	  p_nam = p->info.sort_spec.expr;
	}

      if (p_nam == NULL || p_nam->node_type != PT_NAME)
	{
	  continue;		/* give up */
	}

      for (q = p->next; q; q = q->next)
	{
	  if (q->node_type != att_type)
	    {
	      continue;		/* give up */
	    }

	  q_nam = NULL;		/* init */
	  if (att_type == PT_ATTR_DEF)
	    {
	      q_nam = q->info.attr_def.attr_name;
	    }
	  else if (att_type == PT_SORT_SPEC)
	    {
	      q_nam = q->info.sort_spec.expr;
	    }

	  if (q_nam == NULL || q_nam->node_type != PT_NAME)
	    {
	      continue;		/* give up */
	    }

	  /* a class attribute and a normal attribute can have identical names */
	  if (att_type == PT_ATTR_DEF)
	    {
	      if (p->info.attr_def.attr_type != q->info.attr_def.attr_type)
		{
		  continue;	/* OK */
		}
	    }

	  if (!pt_str_compare (p_nam->info.name.original, q_nam->info.name.original, CASE_INSENSITIVE))
	    {
	      if (att_type == PT_ATTR_DEF)	/* is class entity */
		{
		  PT_ERRORmf2 (parser, q_nam, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_ATTR_DUPLICATED,
			       q_nam->info.name.original, entity_name);
		}
	      else		/* is index entity */
		{
		  PT_ERRORmf (parser, q_nam, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INDEX_ATTR_DUPLICATED,
			      q_nam->info.name.original);
		}
	    }
	}
    }
}

/*
 * pt_assignment_class_compatible () - Make sure that the rhs is a valid
 *                                     candidate for assignment into the lhs
 *   return: error_code
 *   parser(in): handle to context used to parse the insert statement
 *   lhs(in): the AST form of an attribute from the namelist part of an insert
 *   rhs(in): the AST form of an expression from the values part of an insert
 */
static int
pt_assignment_class_compatible (PARSER_CONTEXT * parser, PT_NODE * lhs, PT_NODE * rhs)
{
  assert (parser != NULL);
  assert (lhs != NULL);
  assert (lhs->node_type == PT_NAME);
  assert (lhs->type_enum != PT_TYPE_NONE);
  assert (rhs != NULL);

  if (lhs->node_type == PT_NAME)
    {
      if (lhs->type_enum == PT_TYPE_OBJECT)
	{
	  if (!pt_class_assignable (parser, lhs->data_type, rhs))
	    {
	      /* incompatible object domains */
	      PT_ERRORmf (parser, rhs, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INCOMP_TYPE_ON_ATTR,
			  lhs->info.name.original);
	      return ER_FAILED;
	    }
	}
    }

  return NO_ERROR;
}

/*
 * pt_assignment_compatible () - Make sure that the rhs is a valid candidate
 *	                         for assignment into the lhs
 *   return: the rhs node if compatible, NULL for errors
 *   parser(in): handle to context used to parse the insert statement
 *   lhs(in): the AST form of an attribute from the namelist part of an insert
 *   rhs(in): the AST form of an expression from the values part of an insert
 */
static PT_NODE *
pt_assignment_compatible (PARSER_CONTEXT * parser, PT_NODE * lhs, PT_NODE * rhs)
{
  assert (parser != NULL);
  assert (lhs != NULL);
  assert (lhs->node_type == PT_NAME);
  assert (rhs != NULL);

  if (lhs->type_enum == PT_TYPE_OBJECT)
    {
      if (rhs->node_type == PT_HOST_VAR && (rhs->type_enum == PT_TYPE_NONE || rhs->type_enum == PT_TYPE_MAYBE))
	{
	  rhs->type_enum = lhs->type_enum;
	  rhs->data_type = parser_copy_tree_list (parser, lhs->data_type);
	  return rhs;
	}

      if (pt_assignment_class_compatible (parser, lhs, rhs) != NO_ERROR)
	{
	  return NULL;
	}
    }
  else
    {
      SEMAN_COMPATIBLE_INFO sci = {
	0, PT_TYPE_NONE, 0, 0, false, pt_coll_infer (), NULL
      };
      bool is_cast_allowed = true;

      sci.type_enum = lhs->type_enum;
      if (lhs->data_type)
	{
	  sci.prec = lhs->data_type->info.data_type.precision;
	  sci.scale = lhs->data_type->info.data_type.dec_precision;
	  if (lhs->type_enum == PT_TYPE_JSON && lhs->data_type->info.data_type.json_schema != NULL)
	    {
	      sci.force_cast = true;
	    }
	}

      if (PT_HAS_COLLATION (lhs->type_enum))
	{
	  (void) pt_get_collation_info (lhs, &(sci.coll_infer));
	}

      if (lhs->type_enum == PT_TYPE_CLOB && rhs->type_enum != PT_TYPE_NULL)
	{
	  /* Allow only character string family: CHAR/VARCHAR/NCHAR/VARNCHAR/CLOB */
	  if (PT_IS_CHAR_STRING_TYPE (rhs->type_enum))
	    {
	      /* If already CLOB, keep it. Otherwise wrap with CAST to CLOB. */
	      if (rhs->type_enum != PT_TYPE_CLOB)
		{
		  PT_NODE *cast_dt = lhs->data_type;	/* usually NULL */
		  rhs = pt_wrap_with_cast_op (parser, rhs, PT_TYPE_CLOB, 0, 0, cast_dt);
		}
	      return rhs;
	    }
	  /* Not compatible with CLOB */
	  return NULL;
	}

      if (lhs->type_enum == PT_TYPE_BLOB && rhs->type_enum != PT_TYPE_NULL)
	{
	  /* Allow only binary family: BIT/VARBIT/BLOB */
	  if (rhs->type_enum == PT_TYPE_BIT || rhs->type_enum == PT_TYPE_VARBIT || rhs->type_enum == PT_TYPE_BLOB)
	    {
	      if (rhs->type_enum != PT_TYPE_BLOB)
		{
		  PT_NODE *cast_dt = lhs->data_type;	/* usually NULL */
		  rhs = pt_wrap_with_cast_op (parser, rhs, PT_TYPE_BLOB, 0, 0, cast_dt);
		}
	      return rhs;
	    }
	  /* Not compatible with BLOB */
	  return NULL;
	}

      if (pt_is_compatible_without_cast (parser, &sci, rhs, &is_cast_allowed))
	{
	  return rhs;
	}

      if (!is_cast_allowed)
	{
	  return NULL;
	}

      if (rhs->type_enum != PT_TYPE_NULL)
	{
	  if (rhs->type_enum == PT_TYPE_MAYBE)
	    {
	      TP_DOMAIN *d;

	      if (lhs->type_enum == PT_TYPE_ENUMERATION)
		{
		  d = pt_data_type_to_db_domain (parser, lhs->data_type, NULL);
		  d = tp_domain_cache (d);
		}
	      else
		{
		  DB_TYPE lhs_dbtype;

		  assert_release (!(PT_IS_STRING_TYPE (lhs->type_enum) || lhs->type_enum == PT_TYPE_NUMERIC)
				  || lhs->data_type != NULL);
		  lhs_dbtype = pt_type_enum_to_db (lhs->type_enum);

		  if (rhs->node_type != PT_HOST_VAR)
		    {
		      // TODO: It should be considered for parameterized types, refer to PT_IS_PARAMETERIZED_TYPE()
		      if (lhs->type_enum == PT_TYPE_NUMERIC && lhs->data_type != NULL)
			{
			  d = tp_domain_resolve (lhs_dbtype, NULL, sci.prec, sci.scale, NULL, 0);
			}
		      else
			{
			  d = tp_domain_resolve_default (lhs_dbtype);
			}
		    }
		  else
		    {
		      TP_DOMAIN *hv_domain = NULL;

		      /* node_type is PT_HOST_VAR set host var's expected domain with next order of priority. 1.
		       * host_var->host_var_expected_domains[index] 2. lhs's expected domain 3. default domain of lhs
		       * type */
		      if (rhs->info.host_var.index < parser->host_var_count && parser->host_var_expected_domains)
			{
			  hv_domain = parser->host_var_expected_domains[rhs->info.host_var.index];
			}

		      if (hv_domain && hv_domain->type->id != DB_TYPE_UNKNOWN)
			{
			  /* host var's expected domain is already set */
			  d = hv_domain;
			  if (TP_TYPE_HAS_COLLATION (TP_DOMAIN_TYPE (d)))
			    {
			      d->codeset = sci.coll_infer.codeset;
			      d->collation_id = sci.coll_infer.coll_id;
			    }
			}
		      else
			{
			  /* use lhs's expected_domain */
			  if (lhs->expected_domain != NULL)
			    {
			      d = lhs->expected_domain;
			    }
			  else
			    {
			      // TODO: It should be considered for parameterized types, refer to PT_IS_PARAMETERIZED_TYPE()
			      if (lhs->type_enum == PT_TYPE_NUMERIC && lhs->data_type != NULL)
				{
				  d = tp_domain_resolve (lhs_dbtype, NULL, sci.prec, sci.scale, NULL, 0);
				}
			      else
				{
				  d = tp_domain_resolve_default (lhs_dbtype);
				}
			    }

			  if (PT_HAS_COLLATION (lhs->type_enum))
			    {
			      d = tp_domain_copy (d, false);
			      d->codeset = sci.coll_infer.codeset;
			      d->collation_id = sci.coll_infer.coll_id;
			      d = tp_domain_cache (d);
			    }
			}
		    }
		}

	      pt_set_expected_domain (rhs, d);
	      if (rhs->node_type == PT_HOST_VAR)
		{
		  pt_preset_hostvar (parser, rhs);
		}
	    }
	  else
	    {
	      bool rhs_is_collection_with_str = false;
	      PT_NODE *cast_dt = NULL;

	      assert_release (!(PT_IS_STRING_TYPE (lhs->type_enum) || lhs->type_enum == PT_TYPE_NUMERIC)
			      || lhs->data_type != NULL);

	      if (PT_IS_COLLECTION_TYPE (rhs->type_enum) && lhs->data_type == NULL && rhs->data_type != NULL)
		{
		  PT_NODE *dt_element;

		  dt_element = rhs->data_type;

		  while (dt_element != NULL)
		    {
		      if (PT_IS_CHAR_STRING_TYPE (dt_element->type_enum))
			{
			  rhs_is_collection_with_str = true;
			  break;
			}
		      dt_element = dt_element->next;
		    }
		}

	      if (PT_IS_COLLECTION_TYPE (lhs->type_enum) && PT_IS_COLLECTION_TYPE (rhs->type_enum)
		  && lhs->data_type == NULL && rhs_is_collection_with_str == true)
		{
		  PT_NODE *dt_element;

		  /* create a data type for lhs with with string having DB charset */
		  cast_dt = parser_copy_tree_list (parser, rhs->data_type);

		  dt_element = cast_dt;

		  while (dt_element != NULL)
		    {
		      if (PT_IS_CHAR_STRING_TYPE (dt_element->type_enum))
			{
			  dt_element->info.data_type.collation_id = LANG_SYS_COLLATION;
			  dt_element->info.data_type.units = lang_charset ();
			  dt_element->info.data_type.collation_flag = TP_DOMAIN_COLL_NORMAL;
			}
		      dt_element = dt_element->next;
		    }
		}
	      else
		{
		  cast_dt = lhs->data_type;
		}

	      rhs = pt_wrap_with_cast_op (parser, rhs, lhs->type_enum, 0, 0, cast_dt);
	      if (cast_dt != NULL && cast_dt != lhs->data_type)
		{
		  parser_free_tree (parser, cast_dt);
		  cast_dt = NULL;
		}
	      /* the call to pt_wrap_with_cast_op might fail because a call to allocate memory failed. In this case,
	       * the error message is set by the calls inside pt_wrap_with_cast_op and we just return NULL */
	    }
	}
    }

  return rhs;
}

/*
 * pt_check_assignments () - assert that the lhs of the set clause are
 *      all pt_name nodes.
 *      This will guarantee that there are no complex path expressions.
 *      Also asserts that the right hand side is assignment compatible.
 *   return:  none
 *   parser(in): the parser context
 *   stmt(in): an update or merge statement
 */

static void
pt_check_assignments (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  PT_NODE *a, *next, *lhs, *rhs, *list, *rhs_list;
  PT_NODE *assignment_list;
  bool dblinked;

  assert (parser != NULL);

  assignment_list = pt_get_assignments (stmt, &dblinked);
  if (assignment_list == NULL)
    {
      return;
    }

  for (a = assignment_list; a; a = next)
    {
      next = a->next;		/* save next link */
      if (a->node_type == PT_EXPR && a->info.expr.op == PT_ASSIGN && (lhs = a->info.expr.arg1) != NULL
	  && (rhs = a->info.expr.arg2) != NULL)
	{
	  if (lhs->node_type == PT_NAME)
	    {
	      if (pt_is_query (rhs))
		{
		  /* check select list length */
		  rhs_list = pt_get_select_list (parser, rhs);
		  assert (rhs_list != NULL);
		  if (pt_length_of_select_list (rhs_list, EXCLUDE_HIDDEN_COLUMNS) != 1)
		    {
		      /* e.g., a = (select 1, 2 from ...) */
		      PT_ERRORm (parser, lhs, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ILLEGAL_RHS);
		    }
		  else if (!dblinked)	/* for local query only */
		    {
		      (void) pt_assignment_class_compatible (parser, lhs, rhs_list);
		    }
		}
	      else
		{
		  /* Not a query, just check if assignment is possible. The call below will wrap the rhs node with a
		   * cast to the type of the lhs_node */
		  if (!dblinked)	/* for local query only */
		    {
		      (void) pt_assignment_class_compatible (parser, lhs, rhs);
		    }
		}
	    }
	  else if (lhs->node_type == PT_EXPR && PT_IS_N_COLUMN_UPDATE_EXPR (lhs) && (list = lhs->info.expr.arg1))
	    {
	      /* multi-column update with subquery CASE1: always-false subquery is already converted NULL.  so, change
	       * NULL into NULL paren-expr (a) = NULL -> a = NULL (a, b) = NULL -> a = NULL, b = NULL CASE2: (a, b) =
	       * subquery */

	      if (rhs->type_enum == PT_TYPE_NA || rhs->type_enum == PT_TYPE_NULL)
		{
		  /* CASE 1: flatten multi-column assignment expr */
		  PT_NODE *e1, *e1_next, *e2, *tmp;

		  a->next = NULL;	/* cut-off expr link */
		  lhs->info.expr.arg1 = NULL;	/* cut-off lhs link */

		  parser_free_tree (parser, lhs);	/* free exp, arg1 */
		  parser_free_tree (parser, rhs);	/* free exp, arg1 */

		  e2 = parser_new_node (parser, PT_VALUE);
		  if (e2 == NULL)
		    {
		      PT_ERRORm (parser, a, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
		      return;
		    }

		  e2->type_enum = PT_TYPE_NULL;
		  a->info.expr.arg1 = list;
		  a->info.expr.arg2 = e2;
		  e1 = list->next;
		  list->next = NULL;
		  tmp = NULL;	/* init */

		  for (; e1; e1 = e1_next)
		    {
		      e1_next = e1->next;
		      e1->next = NULL;

		      e2 = parser_new_node (parser, PT_VALUE);
		      if (e2 == NULL)
			{
			  PT_ERRORm (parser, a, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
			  return;
			}
		      e2->type_enum = PT_TYPE_NULL;

		      tmp = parser_new_node (parser, PT_EXPR);
		      if (tmp == NULL)
			{
			  PT_ERRORm (parser, a, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
			  return;
			}

		      tmp->info.expr.op = PT_ASSIGN;
		      tmp->info.expr.arg1 = e1;
		      tmp->info.expr.arg2 = e2;
		      parser_append_node (tmp, a);
		    }

		  if (tmp == NULL)
		    {
		      a->next = next;	/* (a) = NULL */
		    }
		  else
		    {
		      tmp->next = next;	/* (a, b) = NULL */
		    }
		}
	      else if (pt_is_query (rhs))
		{
		  /* check select list length */
		  rhs_list = pt_get_select_list (parser, rhs);
		  assert (rhs_list != NULL);
		  if (pt_length_of_list (list) != pt_length_of_select_list (rhs_list, EXCLUDE_HIDDEN_COLUMNS))
		    {
		      PT_ERRORm (parser, lhs, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ILLEGAL_LHS);
		    }
		  else
		    {
		      for (; list && rhs_list; rhs_list = rhs_list->next)
			{
			  if (rhs_list->flag.is_hidden_column)
			    {
			      /* skip hidden column */
			      continue;
			    }

			  (void) pt_assignment_class_compatible (parser, list, rhs_list);
			  list = list->next;
			}
		      assert (list == NULL);
		      assert (rhs_list == NULL);
		    }
		}
	    }
	  else
	    {
	      PT_ERRORm (parser, lhs, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ILLEGAL_LHS);
	    }
	}
      else
	{
	  /* malformed assignment list */
	  PT_INTERNAL_ERROR (parser, "semantic");
	}
    }
}

/*
 * pt_replace_names_in_update_values () - Walk through update assignments and
 *					  replace references to attributes
 *					  with assignments for those
 *					  attributes
 * return : UPDATE statement or NULL
 * parser (in) : parser context
 * update (in) : UPDATE parse tree
 *
 *  Note: Update assignments are considered to be evaluate left to right.
 *   For each attribute referenced on the right side of an assignment, if the
 *   attribute was referenced in an assignment which appears in the UPDATE
 *   statement before this assignment (i.e.: to the left of this assigment)
 *   replace the value with that assignment.
 */
static PT_NODE *
pt_replace_names_in_update_values (PARSER_CONTEXT * parser, PT_NODE * update)
{
  PT_NODE *attr = NULL, *val = NULL;
  PT_NODE *node = NULL, *prev = NULL;

  if (!prm_get_bool_value (PRM_ID_UPDATE_USE_ATTRIBUTE_REFERENCES))
    {
      /* Use SQL standard approach which always uses the existing value for an attribute rather than the updated value */
      return update;
    }

  if (update == NULL)
    {
      return NULL;
    }

  prev = update->info.update.assignment;
  if (prev == NULL)
    {
      return NULL;
    }

  if (prev->next == NULL)
    {
      /* only one assignment, nothing to be done */
      return update;
    }

  for (node = prev->next; node != NULL; prev = node, node = node->next)
    {
      if (!PT_IS_EXPR_NODE (node) || node->info.expr.op != PT_ASSIGN)
	{
	  /* this is probably an error but it will be caught later */
	  continue;
	}

      attr = node->info.expr.arg1;
      if (PT_IS_N_COLUMN_UPDATE_EXPR (attr))
	{
	  /* Cannot reference other assignments in N_COLUMN_UPDATE_EXPR */
	  continue;
	}

      val = node->info.expr.arg2;
      if (val == NULL || PT_IS_CONST (val))
	{
	  /* nothing to be done for constants */
	  continue;
	}

      /* This assignment is attr = expr. Walk expr and replace all occurrences of attributes with previous assignments.
       * Set prev->next to NULL so that we only search in assignments to the left of the current one. */
      prev->next = NULL;

      val =
	parser_walk_tree (parser, val, pt_replace_referenced_attributes, update->info.update.assignment, NULL, NULL);

      if (val != NULL && val != node->info.expr.arg2)
	{
	  parser_free_tree (parser, node->info.expr.arg2);
	  node->info.expr.arg2 = val;
	}

      /* repair node and list */
      prev->next = node;
    }

  return update;
}

/*
 * pt_replace_referenced_attributes () - replace an attributes with
 *					 expressions from previous assignments
 * return : node or NULL
 * parser (in) :
 * node (in) :
 * arg (in) :
 * continue_walk (in) :
 */
static PT_NODE *
pt_replace_referenced_attributes (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *assignment = NULL, *val = NULL;
  PT_NODE *assignments = (PT_NODE *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (!pt_is_attr (node))
    {
      return node;
    }

  if (node->node_type != PT_NAME)
    {
      /* this is a PT_DOT, we don't have to go further */
      *continue_walk = PT_LIST_WALK;
    }

  if (assignments == NULL)
    {
      assert_release (assignments != NULL);
      return node;
    }

  /* search for name in assignments */
  for (assignment = assignments; assignment != NULL; assignment = assignment->next)
    {
      if (PT_IS_N_COLUMN_UPDATE_EXPR (assignment))
	{
	  continue;
	}

      if (pt_name_equal (parser, assignment->info.expr.arg1, node))
	{
	  /* Found the attribute we're looking for */
	  break;
	}
    }

  if (assignment == NULL)
    {
      /* Did not find the attribute. This means that UPDATE should use the existing value */
      return node;
    }

  /* Replace node with rhs from the assignment. Notice that we're stopping at the first encounter of this attribute.
   * Normally, we should find the last assignment (from left to right), but, since CUBRID does not allow multiple
   * assignments to the same attribute, the first occurrence is the only one. */
  val = parser_copy_tree (parser, assignment->info.expr.arg2);

  if (val == NULL)
    {
      /* set error and return original node */
      PT_INTERNAL_ERROR (parser, "allocate new node");
      return node;
    }

  /* do not recurse into this node */
  *continue_walk = PT_LIST_WALK;

  return val;
}

/*
 * pt_no_attr_and_meta_attr_updates () - check for mixed (class, non-class)
 *    assignments in the same update/merge statement
 *   return:  none
 *   parser(in): the parser context
 *   stmt(in): an update/merge statement
 */
void
pt_no_attr_and_meta_attr_updates (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  bool has_attrib = false, has_meta_attrib = false;
  PT_ASSIGNMENTS_HELPER ea;
  PT_NODE *assignments;
  bool dblinked;

  assignments = pt_get_assignments (statement, &dblinked);
  if (assignments == NULL)
    {
      return;
    }

  pt_init_assignments_helper (parser, &ea, assignments);
  while (pt_get_next_assignment (&ea) && (!has_attrib || !has_meta_attrib))
    {
      if (ea.lhs->info.name.meta_class == PT_META_ATTR)
	{
	  has_meta_attrib = true;
	}
      else
	{
	  has_attrib = true;
	}
    }
  if (has_attrib && has_meta_attrib)
    {
      PT_ERRORm (parser, statement, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UPDATE_MIX_CLASS_NON_CLASS);
    }
}

/*
 * pt_node_double_insert_assignments () - Check if an attribute is assigned
 *					  more than once.
 *
 * return      : Void.
 * parser (in) : Parser context.
 * stmt (in)   : Insert statement.
 */
void
pt_no_double_insert_assignments (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  PT_NODE *attr = NULL, *spec = NULL;
  PT_NODE *entity_name;
  const char *class_name;

  if (stmt == NULL || stmt->node_type != PT_INSERT)
    {
      return;
    }

  spec = stmt->info.insert.spec;
  entity_name = spec->info.spec.entity_name;
  if (entity_name == NULL && spec->info.spec.remote_server_name != NULL && spec->info.spec.derived_table != NULL
      && spec->info.spec.derived_table->node_type == PT_DBLINK_TABLE)
    {
      /* A remote target in the derived dblink table shape has no entity name. The name node it had is gone too:
       * pt_remake_dblink_select_list () replaced it with the query text. */
      class_name = spec->info.spec.derived_table->info.dblink_table.remote_table_name;
    }
  else
    {
      if (entity_name == NULL)
	{
	  assert (false);
	  PT_ERROR (parser, stmt,
		    "The parse tree of the insert statement is incorrect." " entity_name of spec must be set.");
	  return;
	}
      class_name = entity_name->info.name.original;
    }

  if (class_name == NULL)
    {
      assert (false);
      PT_ERROR (parser, stmt, er_msg ());
      return;
    }

  /* check for duplicate assignments */
  for (attr = stmt->info.insert.attr_list; attr != NULL; attr = attr->next)
    {
      PT_NODE *attr2;
      for (attr2 = attr->next; attr2 != NULL; attr2 = attr2->next)
	{
	  if (pt_name_equal (parser, attr, attr2))
	    {
	      PT_ERRORmf2 (parser, attr2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_GT_1_ASSIGNMENT_TO,
			   class_name, attr2->info.name.original);
	      return;
	    }
	}
    }
}

/*
 * pt_no_double_updates () - assert that there are no multiple assignments to
 *      the same attribute in the given update or merge statement
 *   return:  none
 *   parser(in): the parser context
 *   stmt(in): an update or merge statement
 */

void
pt_no_double_updates (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  PT_NODE *a, *b, *att_a, *att_b;
  PT_NODE *assignment_list;
  bool dblinked;

  assert (parser != NULL);

  assignment_list = pt_get_assignments (stmt, &dblinked);
  if (assignment_list == NULL)
    {
      return;
    }

  for (a = assignment_list; a; a = a->next)
    {
      if (!(a->node_type == PT_EXPR && a->info.expr.op == PT_ASSIGN && (att_a = a->info.expr.arg1)))
	{
	  goto exit_on_error;
	}

      if (att_a->node_type != PT_NAME)
	{
	  if (PT_IS_N_COLUMN_UPDATE_EXPR (att_a))
	    {
	      att_a = att_a->info.expr.arg1;
	    }
	  else
	    {
	      goto exit_on_error;
	    }
	}

      for (; att_a; att_a = att_a->next)
	{
	  /* first, check current node */
	  for (att_b = att_a->next; att_b; att_b = att_b->next)
	    {
	      if (att_b->node_type != PT_NAME || att_b->info.name.original == NULL)
		{
		  goto exit_on_error;
		}
	      /* for multi-table we must check name and spec id */
	      if (!pt_str_compare (att_a->info.name.original, att_b->info.name.original, CASE_INSENSITIVE)
		  && att_a->info.name.spec_id == att_b->info.name.spec_id)
		{
		  PT_ERRORmf2 (parser, att_a, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_GT_1_ASSIGNMENT_TO,
			       att_a->info.name.resolved, att_a->info.name.original);
		  return;
		}
	    }

	  /* then, check the following node */
	  for (b = a->next; b; b = b->next)
	    {
	      if (!(b->node_type == PT_EXPR && b->info.expr.op == PT_ASSIGN && (att_b = b->info.expr.arg1)))
		{
		  goto exit_on_error;
		}

	      if (att_b->node_type != PT_NAME)
		{
		  if (PT_IS_N_COLUMN_UPDATE_EXPR (att_b))
		    {
		      att_b = att_b->info.expr.arg1;
		    }
		  else
		    {
		      goto exit_on_error;
		    }
		}

	      for (; att_b; att_b = att_b->next)
		{
		  if (att_b->node_type != PT_NAME || att_b->info.name.original == NULL)
		    {
		      goto exit_on_error;
		    }
		  /* for multi-table we must check name and spec id */
		  if (!pt_str_compare (att_a->info.name.original, att_b->info.name.original, CASE_INSENSITIVE)
		      && att_a->info.name.spec_id == att_b->info.name.spec_id)
		    {
		      PT_ERRORmf2 (parser, att_a, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_GT_1_ASSIGNMENT_TO,
				   att_a->info.name.resolved, att_a->info.name.original);
		      return;
		    }
		}
	    }
	}
    }

  return;

exit_on_error:
  /* malformed assignment list */
  PT_INTERNAL_ERROR (parser, "semantic");
  return;
}

/*
 * pt_invert () -
 *   return:
 *   parser(in):
 *   name_expr(in): an expression from a select list
 *   result(out): written in terms of the same single variable or path-expr
 *
 * Note :
 * Given an expression p that involves only:
 *   + - / * ( ) constants and a single variable (which occurs only once).
 *
 * Find the functional inverse of the expression.
 * [ f and g are functional inverses if f(g(x)) == x ]
 *
 *       function       inverse
 *       --------       --------
 *          -x              -x
 *          4*x            x/4
 *          4*x+10         (x-10)/4
 *          6+x            x-6
 *
 * Can't invert:  x+y;  x+x;  x*x; constants ; count(*);  f(x) ;
 */
PT_NODE *
pt_invert (PARSER_CONTEXT * parser, PT_NODE * name_expr, PT_NODE * result)
{
  int result_isnull = 0;
  PT_NODE *tmp;
  PT_NODE *msgs;
  SEMANTIC_CHK_INFO sc_info = { NULL, NULL, 0, 0, 0, false, false, false };

  assert (parser != NULL);
  msgs = parser->error_msgs;

  /* find the variable and return if none */
  if (pt_find_var (name_expr, &tmp) != 1 || tmp == NULL)
    {
      return NULL;
    }

  /* walk through the expression, inverting as you go */
  while (name_expr)
    {
      /* Got a path expression, you're done. ( result = path expr ) */
      if (name_expr->node_type == PT_NAME)
	break;

      /* not an expression? then can't do it */
      if (name_expr->node_type != PT_EXPR)
	{
	  result = 0;
	  break;
	}

      /* the inverse of any expression involving NULL is NULL */
      result_isnull = result->type_enum == PT_TYPE_NULL;
      switch (name_expr->info.expr.op)
	{
	case PT_UNARY_MINUS:
	  /* ( result = -expr ) <=> ( -result = expr ) */
	  name_expr = name_expr->info.expr.arg1;
	  if (!result_isnull)
	    {
	      tmp = parser_new_node (parser, PT_EXPR);
	      if (tmp == NULL)
		{
		  PT_INTERNAL_ERROR (parser, "allocate new node");
		  return NULL;
		}

	      tmp->info.expr.op = PT_UNARY_MINUS;
	      tmp->info.expr.arg1 = result;
	      if (tmp->info.expr.arg1->node_type == PT_EXPR)
		{
		  tmp->info.expr.arg1->info.expr.paren_type = 1;
		}
	      result = tmp;
	    }
	  break;

	case PT_PLUS:
	  /* ( result = A + B ) <=> ( result - A = B ) */
	  if (pt_find_var (name_expr->info.expr.arg1, 0))
	    {
	      if (result_isnull)
		{
		  /* no need to invert result because result already has a null */
		  name_expr = name_expr->info.expr.arg1;
		}
	      else
		{
		  tmp = parser_new_node (parser, PT_EXPR);
		  if (tmp == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "allocate new node");
		      return NULL;
		    }

		  tmp->info.expr.op = PT_MINUS;
		  tmp->info.expr.arg1 = result;
		  tmp->info.expr.arg2 = parser_copy_tree (parser, name_expr->info.expr.arg2);

		  if (tmp->info.expr.arg2 == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "parser_copy_tree");
		      return NULL;
		    }

		  if (tmp->info.expr.arg1->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg1->info.expr.paren_type = 1;
		    }
		  if (tmp->info.expr.arg2->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg2->info.expr.paren_type = 1;
		    }
		  name_expr = name_expr->info.expr.arg1;
		  result = tmp;
		}
	      break;
	    }

	  if (pt_find_var (name_expr->info.expr.arg2, 0))
	    {
	      if (result_isnull)
		{
		  /* no need to invert result because result already has a null */
		  name_expr = name_expr->info.expr.arg2;
		}
	      else
		{
		  tmp = parser_new_node (parser, PT_EXPR);
		  if (tmp == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "allocate new node");
		      return NULL;
		    }

		  tmp->info.expr.op = PT_MINUS;
		  tmp->info.expr.arg1 = result;
		  tmp->info.expr.arg2 = parser_copy_tree (parser, name_expr->info.expr.arg1);
		  if (tmp->info.expr.arg2 == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "parser_copy_tree");
		      return NULL;
		    }

		  if (tmp->info.expr.arg1->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg1->info.expr.paren_type = 1;
		    }
		  if (tmp->info.expr.arg2->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg2->info.expr.paren_type = 1;
		    }
		  name_expr = name_expr->info.expr.arg2;
		  result = tmp;
		}
	      break;
	    }

	  return NULL;

	case PT_MINUS:
	  /* ( result = A-B ) <=> ( result+B = A ) ( result = A-B ) <=> ( A-result = B ) */
	  if (pt_find_var (name_expr->info.expr.arg1, 0))
	    {
	      if (result_isnull)
		{
		  /* no need to invert result because result already has a null */
		  name_expr = name_expr->info.expr.arg1;
		}
	      else
		{
		  tmp = parser_new_node (parser, PT_EXPR);
		  if (tmp == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "allocate new node");
		      return NULL;
		    }

		  tmp->info.expr.op = PT_PLUS;
		  tmp->info.expr.arg1 = result;
		  tmp->info.expr.arg2 = parser_copy_tree (parser, name_expr->info.expr.arg2);
		  if (tmp->info.expr.arg2 == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "parser_copy_tree");
		      return NULL;
		    }

		  if (tmp->info.expr.arg1->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg1->info.expr.paren_type = 1;
		    }
		  if (tmp->info.expr.arg2->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg2->info.expr.paren_type = 1;
		    }
		  name_expr = name_expr->info.expr.arg1;
		  result = tmp;
		}
	      break;
	    }

	  if (pt_find_var (name_expr->info.expr.arg2, 0))
	    {
	      if (result_isnull)
		{
		  /* no need to invert result because result already has a null */
		  name_expr = name_expr->info.expr.arg2;
		}
	      else
		{
		  tmp = parser_new_node (parser, PT_EXPR);
		  if (tmp == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "allocate new node");
		      return NULL;
		    }

		  tmp->info.expr.op = PT_MINUS;
		  tmp->info.expr.arg2 = result;
		  tmp->info.expr.arg1 = parser_copy_tree (parser, name_expr->info.expr.arg1);
		  if (tmp->info.expr.arg1 == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "parser_copy_tree");
		      return NULL;
		    }

		  if (tmp->info.expr.arg1->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg1->info.expr.paren_type = 1;
		    }
		  if (tmp->info.expr.arg2->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg2->info.expr.paren_type = 1;
		    }
		  name_expr = name_expr->info.expr.arg2;
		  result = tmp;
		}
	      break;
	    }

	  return NULL;

	case PT_DIVIDE:
	  /* ( result = A/B ) <=> ( result*B = A ) ( result = A/B ) <=> ( A/result = B ) */
	  if (pt_find_var (name_expr->info.expr.arg1, 0))
	    {
	      if (result_isnull)
		{
		  /* no need to invert result because result already has a null */
		  name_expr = name_expr->info.expr.arg1;
		}
	      else
		{
		  tmp = parser_new_node (parser, PT_EXPR);
		  if (tmp == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "allocate new node");
		      return NULL;
		    }

		  tmp->info.expr.op = PT_TIMES;
		  tmp->info.expr.arg1 = result;
		  tmp->info.expr.arg2 = parser_copy_tree (parser, name_expr->info.expr.arg2);
		  if (tmp->info.expr.arg2 == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "parser_copy_tree");
		      return NULL;
		    }

		  if (tmp->info.expr.arg1->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg1->info.expr.paren_type = 1;
		    }
		  if (tmp->info.expr.arg2->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg2->info.expr.paren_type = 1;
		    }
		  name_expr = name_expr->info.expr.arg1;
		  result = tmp;
		}
	      break;
	    }

	  if (pt_find_var (name_expr->info.expr.arg2, 0))
	    {
	      if (result_isnull)
		{
		  /* no need to invert result because result already has a null */
		  name_expr = name_expr->info.expr.arg2;
		}
	      else
		{
		  tmp = parser_new_node (parser, PT_EXPR);
		  if (tmp == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "allocate new node");
		      return NULL;
		    }

		  tmp->info.expr.op = PT_DIVIDE;
		  tmp->info.expr.arg2 = result;
		  tmp->info.expr.arg1 = parser_copy_tree (parser, name_expr->info.expr.arg1);
		  if (tmp->info.expr.arg1 == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "parser_copy_tree");
		      return NULL;
		    }

		  if (tmp->info.expr.arg1->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg1->info.expr.paren_type = 1;
		    }
		  if (tmp->info.expr.arg2->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg2->info.expr.paren_type = 1;
		    }
		  name_expr = name_expr->info.expr.arg2;
		  result = tmp;
		}
	      break;
	    }

	  return NULL;

	case PT_TIMES:
	  /* ( result = A*B ) <=> ( result/A = B ) */
	  if (pt_find_var (name_expr->info.expr.arg1, 0))
	    {
	      if (result_isnull)
		{
		  /* no need to invert result because result already has a null */
		  name_expr = name_expr->info.expr.arg1;
		}
	      else
		{
		  tmp = parser_new_node (parser, PT_EXPR);
		  if (tmp == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "allocate new node");
		      return NULL;
		    }

		  tmp->info.expr.op = PT_DIVIDE;
		  tmp->info.expr.arg1 = result;
		  tmp->info.expr.arg2 = parser_copy_tree (parser, name_expr->info.expr.arg2);
		  if (tmp->info.expr.arg2 == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "parser_copy_tree");
		      return NULL;
		    }

		  if (tmp->info.expr.arg1->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg1->info.expr.paren_type = 1;
		    }
		  if (tmp->info.expr.arg2->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg2->info.expr.paren_type = 1;
		    }
		  name_expr = name_expr->info.expr.arg1;
		  result = tmp;
		}
	      break;
	    }

	  if (pt_find_var (name_expr->info.expr.arg2, 0))
	    {
	      if (result_isnull)
		{
		  /* no need to invert result because result already has a null */
		  name_expr = name_expr->info.expr.arg2;
		}
	      else
		{
		  tmp = parser_new_node (parser, PT_EXPR);
		  if (tmp == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "allocate new node");
		      return NULL;
		    }

		  tmp->info.expr.op = PT_DIVIDE;
		  tmp->info.expr.arg1 = result;
		  tmp->info.expr.arg2 = parser_copy_tree (parser, name_expr->info.expr.arg1);
		  if (tmp->info.expr.arg2 == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "parser_copy_tree");
		      return NULL;
		    }

		  if (tmp->info.expr.arg1->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg1->info.expr.paren_type = 1;
		    }
		  if (tmp->info.expr.arg2->node_type == PT_EXPR)
		    {
		      tmp->info.expr.arg2->info.expr.paren_type = 1;
		    }
		  name_expr = name_expr->info.expr.arg2;
		  result = tmp;
		}
	      break;
	    }

	  return NULL;

	case PT_CAST:
	  /* special case */
	  name_expr = name_expr->info.expr.arg1;
	  break;

	default:
	  return NULL;
	}
    }

  /* set type of expression */
  if (!result_isnull)
    {
      sc_info.top_node = name_expr;
      sc_info.donot_fold = false;
      result = pt_semantic_type (parser, result, &sc_info);
    }

  if (result)
    {
      /* return name and resulting expression */
      result->next = parser_copy_tree (parser, name_expr);
    }

  if (pt_has_error (parser))
    {
      /* if we got an error just indicate not-invertible, end return with previous error state. */
      parser->error_msgs = msgs;
      return NULL;
    }

  return result;
}

/*
 * pt_find_var () - Explores an expression looking for a path expr.
 *                  Count these and return the count
 *   return: number of path (PT_NAME node) expressions in the tree
 *   p(in): an parse tree representing the syntactic
 *   result(out): for returning a result expression pointer
 */

int
pt_find_var (PT_NODE * p, PT_NODE ** result)
{
  if (!p)
    return 0;

  /* got a name expression */
  if (p->node_type == PT_NAME || (p->node_type == PT_DOT_))
    {
      if (result)
	*result = p;
      return 1;
    }

  /* if an expr (binary op) count both paths */
  if (p->node_type == PT_EXPR)
    {
      return (pt_find_var (p->info.expr.arg1, result) + pt_find_var (p->info.expr.arg2, result));
    }

  return 0;
}

/*
 * pt_remove_from_list () -
 *   return: PT_NODE* to the list without "node" in it
 *   parser(in):
 *   node(in/out):
 *   list(in/out):
 */
PT_NODE *
pt_remove_from_list (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * list)
{
  PT_NODE *temp;

  if (!list)
    return list;

  if (node == list)
    {
      temp = node->next;
      node->next = NULL;
      parser_free_tree (parser, node);
      return temp;
    }

  temp = list;
  while (temp && temp->next != node)
    {
      temp = temp->next;
    }

  if (temp)
    {
      temp->next = node->next;
      node->next = NULL;
      parser_free_tree (parser, node);
    }

  return list;
}

/*
 * pt_find_order_value_in_list () - checking an ORDER_BY list for a node with
 *                                  the same value as sort_spec
 *   return: PT_NODE* the found match or NULL
 *   parser(in):
 *   sort_value(in):
 *   order_list(in):
 */

PT_NODE *
pt_find_order_value_in_list (PARSER_CONTEXT * parser, const PT_NODE * sort_value, const PT_NODE * order_list)
{
  PT_NODE *match = NULL;

  match = (PT_NODE *) order_list;

  while (match && sort_value && match->info.sort_spec.expr)
    {
      if (sort_value->node_type == PT_VALUE && match->info.sort_spec.expr->node_type == PT_VALUE
	  && (match->info.sort_spec.expr->info.value.data_value.i == sort_value->info.value.data_value.i))
	{
	  break;
	}
      else if (sort_value->node_type == PT_NAME && match->info.sort_spec.expr->node_type == PT_NAME
	       && (pt_check_path_eq (parser, sort_value, match->info.sort_spec.expr) == 0))
	{
	  /* when create/alter view, columns which are not in select list will not be replaced as value type. */
	  break;
	}
      else
	{
	  match = match->next;
	}
    }

  return match;
}

/*
 * pt_fold_single_tuple_orderby_num_pre () - keep the fold of ORDERBY_NUM () out of a nested query
 *   return: node
 *   parser(in):
 *   node(in):
 *   arg(in): the query whose ORDERBY_NUM () is folded
 *   continue_walk(in/out):
 *
 * Note: an ORDERBY_NUM () inside a subquery numbers the rows of that subquery, not the one row of the query.
 */
static PT_NODE *
pt_fold_single_tuple_orderby_num_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (node != (PT_NODE *) arg && PT_IS_QUERY (node))
    {
      *continue_walk = PT_LIST_WALK;
    }

  return node;
}

/*
 * pt_fold_single_tuple_orderby_num () - replace ORDERBY_NUM () with 1
 *   return: node, or the value 1 that replaces it
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 *
 * Note: an aggregate query without GROUP BY gives exactly one row, so the ORDERBY_NUM () of that row is 1. Its
 *       BUILDVALUE XASL neither numbers the row nor evaluates an ORDERBY_NUM () predicate (pt_to_buildvalue_proc ()),
 *       so pt_check_order_by () folds the number here. The value keeps the column title of the expression it
 *       replaces.
 */
static PT_NODE *
pt_fold_single_tuple_orderby_num (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *one;

  if (!PT_IS_ORDERBYNUM (node))
    {
      return node;
    }

  one = parser_new_node (parser, PT_VALUE);
  if (one == NULL)
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return node;
    }
  one->type_enum = PT_TYPE_BIGINT;
  one->info.value.data_value.bigint = 1;
  one->line_number = node->line_number;
  one->column_number = node->column_number;
  one->alias_print = node->alias_print;
  if (one->alias_print == NULL)
    {
      one->alias_print = pt_append_string (parser, NULL, pt_short_print (parser, node));
    }

  one->next = node->next;
  node->next = NULL;
  parser_free_tree (parser, node);

  return one;
}

/*
 * pt_check_order_by () - checking an ORDER_BY clause
 *   return:
 *   parser(in):
 *   query(in): query node has ORDER BY
 *
 * Note :
 * If it is an INTEGER, make sure it does not exceed the number of items
 * in the select list.
 * If it is a path expression, match it with an item in the select list and
 * replace it with the corresponding INTEGER.
 * IF not match, add hidden_column to select_list.
 * For the order-by clause of a UNION/INTERSECTION type query,
 * simply check that the items are ALL INTEGERS and it does not
 * exceed the number of items in the select list..
 */

int
pt_check_order_by (PARSER_CONTEXT * parser, PT_NODE * query)
{
  PT_NODE *select_list, *order_by, *col, *r, *temp, *order, *match;
  int n, i, select_list_len, select_list_full_len;
  bool ordbynum_flag;
  char *r_str = NULL;
  int error;
  bool skip_orderby_num = false;

  /* initinalize local variables */
  error = NO_ERROR;
  select_list = order_by = NULL;

  /* get select_list */
  switch (query->node_type)
    {
    case PT_SELECT:
      select_list = query->info.query.q.select.list;
      break;

    case PT_UNION:
    case PT_INTERSECTION:
    case PT_DIFFERENCE:
      {
	PT_NODE *arg1, *arg2;

	/* traverse through nested union */
	temp = query;
	while (1)
	  {
	    arg1 = temp->info.query.q.union_.arg1;
	    arg2 = temp->info.query.q.union_.arg2;

	    if (PT_IS_QUERY (arg1))
	      {
		if (arg1->node_type == PT_SELECT)
		  {		/* found, exit loop */
		    select_list = arg1->info.query.q.select.list;
		    break;
		  }
		else
		  {
		    temp = arg1;	/* continue */
		  }
	      }
	    else
	      {
		/* should not get here, that is an error! */
		error = MSGCAT_SEMANTIC_UNION_INCOMPATIBLE;
		PT_ERRORmf2 (parser, arg1, MSGCAT_SET_PARSER_SEMANTIC, error, pt_short_print (parser, arg1),
			     pt_short_print (parser, arg2));
		break;
	      }
	  }
      }
      break;

    default:
      break;
    }

  /* not query statement or error occurs */
  if (select_list == NULL)
    {
      return error;
    }

  if (query->node_type == PT_SELECT && pt_is_single_tuple (parser, query))
    {
      if (query->flag.do_not_replace_orderby)
	{
	  /* CREATE and ALTER VIEW store the query as it is written, and each query that reads the view changes it as
	   * below. ORDER BY, ORDERBY_NUM () and LIMIT depend on each other there, so a part of the changes would store a
	   * query that cannot be read. Check a copy, for the errors of these clauses. */
	  PT_NODE *copy = parser_copy_tree (parser, query);

	  if (copy == NULL)
	    {
	      PT_ERRORm (parser, query, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	      return MSGCAT_SEMANTIC_OUT_OF_MEMORY;
	    }
	  copy->flag.do_not_replace_orderby = 0;
	  error = pt_check_order_by (parser, copy);
	  if (error == NO_ERROR && query->info.query.limit != NULL && query->info.query.q.select.having != NULL)
	    {
	      /* HAVING that moves out with the aggregation for LIMIT can fail the type check, and then no query can read the
	       * view. Report it here, before CREATE OR REPLACE VIEW replaces a view that can be read. */
	      (void) pt_semantic_type (parser, copy, NULL);
	      if (pt_has_error (parser))
		{
		  return ER_FAILED;
		}
	    }
	  return error;
	}

      /*
       * This case means "select count(*) from athlete order by code"
       * we will remove order by clause to avoid error message
       * but, "select count(*) from athlete order by 2" should make out of range err
       */
      if (query->info.query.order_by != NULL && query->info.query.q.select.connect_by == NULL)
	{
	  /* the one row of the query is row 1 of its ORDER BY, and the BUILDVALUE XASL of the query evaluates neither
	   * FOR ORDERBY_NUM () nor ORDERBY_NUM () in the select list (CBRD-28197): fold the number to 1 and move the
	   * FOR condition to HAVING, which filters that row. It goes before the derived table of LIMIT below, which
	   * moves HAVING out with the row. */
	  if (query->info.query.orderby_for != NULL)
	    {
	      PT_NODE *for_pred;

	      for_pred = parser_walk_tree (parser, query->info.query.orderby_for, pt_fold_single_tuple_orderby_num_pre,
					   query, pt_fold_single_tuple_orderby_num, NULL);
	      query->info.query.orderby_for = NULL;
	      query->info.query.q.select.having = parser_append_node (for_pred, query->info.query.q.select.having);
	    }
	  query->info.query.q.select.list =
	    parser_walk_tree (parser, query->info.query.q.select.list, pt_fold_single_tuple_orderby_num_pre, query,
			      pt_fold_single_tuple_orderby_num, NULL);
	  select_list = query->info.query.q.select.list;
	  if (pt_has_error (parser))
	    {
	      return ER_FAILED;
	    }
	}

      if (query->info.query.order_by != NULL)
	{
	  PT_NODE head;
	  PT_NODE *last = &head;
	  PT_NODE *order_by = query->info.query.order_by;

	  last->next = NULL;
	  while (order_by != NULL)
	    {
	      PT_NODE *next = order_by->next;
	      order_by->next = NULL;

	      if (order_by->info.sort_spec.expr->node_type == PT_NAME
		  || order_by->info.sort_spec.expr->node_type == PT_EXPR)
		{
		  parser_free_node (parser, order_by);
		  skip_orderby_num = true;
		}
	      else
		{
		  // leave PT_VALUE, PT_HOST_VAR, in fact, PT_HOST_VAR will be rejected soon.
		  last->next = order_by;
		  last = order_by;
		}

	      order_by = next;
	    }

	  query->info.query.order_by = head.next;
	}

      /*
       * This case means "select count(*) from athlete limit ?"
       * This limit clause should be evaluated after "select count(*) from athlete"
       * So we will change it as subquery.
       */
      if (query->info.query.limit != NULL)
	{
	  SEMANTIC_CHK_INFO sc_info = { NULL, NULL, 0, 0, 0, false, false, false };
	  PT_NODE *limit = query->info.query.limit;
	  query->info.query.limit = NULL;

	  /* rewrite as derived table */
	  query = mq_rewrite_aggregate_as_derived (parser, query, true);
	  if (query == NULL || pt_has_error (parser))
	    {
	      return ER_FAILED;
	    }

	  /* The query reads the one row of the derived table now, and the aggregate functions of its ORDER BY are
	   * columns of that table. ORDER BY sorts nothing, so its items are removed. A position stays: its range is
	   * checked below against the select list of this query, which select_list is set to after the names are
	   * resolved again. */
	  {
	    PT_NODE *sort_spec, *sort_next, *kept = NULL;

	    for (sort_spec = query->info.query.order_by; sort_spec != NULL; sort_spec = sort_next)
	      {
		sort_next = sort_spec->next;
		sort_spec->next = NULL;

		if (sort_spec->info.sort_spec.expr != NULL
		    && (sort_spec->info.sort_spec.expr->node_type == PT_VALUE
			|| sort_spec->info.sort_spec.expr->node_type == PT_HOST_VAR))
		  {
		    kept = parser_append_node (sort_spec, kept);
		  }
		else
		  {
		    parser_free_tree (parser, sort_spec);
		  }
	      }

	    query->info.query.order_by = kept;
	  }

	  /* clear spec_ids of names referring derived table and re-run name resolving; their types are not resolved
	   * and, since we're on the post stage of the tree walk, this will not happen naturally; */
	  query->info.query.q.select.list =
	    mq_clear_ids (parser, query->info.query.q.select.list, query->info.query.q.select.from);

	  /* re-resolve names */
	  sc_info.donot_fold = true;
	  sc_info.top_node = query;
	  query = pt_resolve_names (parser, query, &sc_info);
	  if (pt_has_error (parser) || !query)
	    {
	      return ER_FAILED;
	    }

	  query->info.query.limit = limit;

	  /* the select list is the one of the query that reads the derived table now, not the list that moved */
	  select_list = query->info.query.q.select.list;
	}
    }

  /* get ORDER BY clause */
  order_by = query->info.query.order_by;
  if (order_by == NULL)
    {
      if (query->node_type == PT_SELECT)
	{
	  /* need to check select_list */
	  goto check_select_list;
	}

      /* union has not ORDER BY */
      return error;
    }

  /* save original length of select_list */
  select_list_len = 0;
  select_list_full_len = pt_length_of_select_list (select_list, INCLUDE_HIDDEN_COLUMNS);
#if !defined (NDEBUG)
  select_list_len = pt_length_of_select_list (select_list, EXCLUDE_HIDDEN_COLUMNS);
#endif /* !NDEBUG */

  for (order = order_by; order; order = order->next)
    {
      /* get the EXPR */
      r = order->info.sort_spec.expr;
      if (r == NULL)
	{			/* impossible case */
	  continue;
	}

      /* if a good integer, done */
      if (r->node_type == PT_VALUE)
	{
	  if (r->type_enum == PT_TYPE_INTEGER)
	    {
	      n = r->info.value.data_value.i;
	      /* check size of the integer */
	      if (select_list_full_len < n || n < 1)
		{
		  error = MSGCAT_SEMANTIC_SORT_SPEC_RANGE_ERR;
		  PT_ERRORmf (parser, r, MSGCAT_SET_PARSER_SEMANTIC, error, n);
		  /* go ahead */
		}
	      else
		{
		  /* the following invalid query cause error in here SELECT orderby_num() FROM t ORDER BY 1; */
		  for (col = select_list, i = 1; i < n; i++)
		    {
		      col = col->next;
		    }

		  /* sorting node should be either an existing select node or an hidden column added by system */
		  assert (n <= select_list_len || col->flag.is_hidden_column);

		  if (col->node_type == PT_EXPR && col->info.expr.op == PT_ORDERBY_NUM)
		    {
		      error = MSGCAT_SEMANTIC_SORT_SPEC_NAN_PATH;
		      PT_ERRORmf (parser, col, MSGCAT_SET_PARSER_SEMANTIC, error, "ORDERBY_NUM()");
		      /* go ahead */
		    }
		}
	    }
	  else
	    {
	      error = MSGCAT_SEMANTIC_SORT_SPEC_WANT_NUM;
	      PT_ERRORm (parser, r, MSGCAT_SET_PARSER_SEMANTIC, error);
	      /* go ahead */
	    }
	}
      else if (r->node_type == PT_HOST_VAR)
	{
	  PT_ERRORmf (parser, r, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NO_ORDERBY_ALLOWED,
		      pt_short_print (parser, r));
	  error = MSGCAT_SEMANTIC_NO_ORDERBY_ALLOWED;
	}
      else
	{
	  /* not an integer value. Try to match with something in the select list. */

	  n = 1;		/* a counter for position in select_list */
	  if (r->node_type != PT_NAME && r->node_type != PT_DOT_)
	    {
	      r_str = parser_print_tree (parser, r);
	    }

	  for (col = select_list; col; col = col->next)
	    {
	      /* if match, break; */
	      if (r->node_type == col->node_type)
		{
		  if (r->node_type == PT_NAME || r->node_type == PT_DOT_)
		    {
		      if (pt_check_path_eq (parser, r, col) == 0)
			{
			  break;	/* match */
			}
		    }
		  else
		    {
		      if (pt_str_compare_print (r_str, parser_print_tree (parser, col)) == 0)
			{
			  break;	/* match */
			}
		    }
		}
	      else if (pt_check_compatible_node_for_orderby (parser, r, col))
		{
		  break;
		}
	      n++;
	    }

	  /* if end of list, no match create a hidden column node and append to select_list */
	  if (col == NULL)
	    {
	      if (query->node_type != PT_SELECT)
		{
		  error = MSGCAT_SEMANTIC_ORDERBY_IS_NOT_INT;
		  PT_ERRORm (parser, r, MSGCAT_SET_PARSER_SEMANTIC, error);
		}
	      else if (query->info.query.all_distinct == PT_DISTINCT)
		{
		  error = MSGCAT_SEMANTIC_INVALID_ORDERBY_WITH_DISTINCT;
		  PT_ERRORm (parser, r, MSGCAT_SET_PARSER_SEMANTIC, error);
		}
	      else
		{
		  /* when check order by clause in create/alter view, do not change order_by and select_list. The order
		   * by clause will be replaced in mq_translate_subqueries() again. */
		  if (query->flag.do_not_replace_orderby)
		    {
		      continue;
		    }

		  col = parser_copy_tree (parser, r);
		  if (col == NULL)
		    {
		      error = MSGCAT_SEMANTIC_OUT_OF_MEMORY;
		      PT_ERRORm (parser, r, MSGCAT_SET_PARSER_SEMANTIC, error);
		      return error;	/* give up */
		    }
		  else
		    {
		      /* mark as a hidden column */
		      col->flag.is_hidden_column = 1;
		      parser_append_node (col, select_list);
		    }
		}
	    }

	  /* we got a match=n, Create a value node and replace expr with it */
	  temp = parser_new_node (parser, PT_VALUE);
	  if (temp == NULL)
	    {
	      error = MSGCAT_SEMANTIC_OUT_OF_MEMORY;
	      PT_ERRORm (parser, r, MSGCAT_SET_PARSER_SEMANTIC, error);
	    }
	  else
	    {
	      temp->type_enum = PT_TYPE_INTEGER;
	      temp->info.value.data_value.i = n;
	      pt_value_to_db (parser, temp);
	      parser_free_tree (parser, r);
	      order->info.sort_spec.expr = temp;
	    }
	}

      if (error != NO_ERROR)
	{			/* something wrong */
	  continue;		/* go ahead */
	}

      /* set order by position num */
      order->info.sort_spec.pos_descr.pos_no = n;
      if (query->node_type != PT_SELECT)
	{
	  continue;		/* OK */
	}

      /* at here, query->node_type == PT_SELECT set order_by domain info */
      if (col->type_enum != PT_TYPE_NONE && col->type_enum != PT_TYPE_MAYBE)
	{			/* is resolved */
	  order->info.sort_spec.pos_descr.dom = pt_xasl_node_to_domain (parser, col);
	}
    }				/* for (order = order_by; ...) */

  /* now check for duplicate entries.  - If they match on ascending/descending, remove the second.  - If they do not,
   * generate an error. */
  for (order = order_by; order; order = order->next)
    {
      while ((match = pt_find_order_value_in_list (parser, order->info.sort_spec.expr, order->next)))
	{
	  if ((order->info.sort_spec.asc_or_desc != match->info.sort_spec.asc_or_desc)
	      || (pt_to_null_ordering (order) != pt_to_null_ordering (match)))
	    {
	      error = MSGCAT_SEMANTIC_SORT_DIR_CONFLICT;
	      PT_ERRORmf (parser, match, MSGCAT_SET_PARSER_SEMANTIC, error, pt_short_print (parser, match));
	      break;
	    }
	  else
	    {
	      order->next = pt_remove_from_list (parser, match, order->next);
	    }
	}
    }

  if (error != NO_ERROR)
    {				/* give up */
      return error;
    }

check_select_list:

  /* orderby_num() in select list restriction check */
  for (col = select_list; col; col = col->next)
    {
      if (PT_IS_QUERY_NODE_TYPE (col->node_type))
	{
	  /* skip orderby_num() expression in subqueries */
	  continue;
	}

      if (col->node_type == PT_EXPR && col->info.expr.op == PT_ORDERBY_NUM)
	{
	  if (!order_by && !skip_orderby_num)
	    {
	      /* the following invalid query cause error in here; SELECT orderby_num() FROM t; */
	      error = MSGCAT_SEMANTIC_SORT_SPEC_NOT_EXIST;
	      PT_ERRORmf (parser, col, MSGCAT_SET_PARSER_SEMANTIC, error, "ORDERBY_NUM()");
	      break;
	    }
	}
      else
	{
	  /* the following query cause error in here; SELECT orderby_num()+1 FROM t; SELECT orderby_num()+1, a FROM t
	   * ORDER BY 2; SELECT {orderby_num()} FROM t; SELECT {orderby_num()+1}, a FROM t ORDER BY 2; */
	  ordbynum_flag = false;
	  (void) parser_walk_leaves (parser, col, pt_check_orderbynum_pre, NULL, pt_check_orderbynum_post,
				     &ordbynum_flag);
	  if (ordbynum_flag)
	    {
	      error = MSGCAT_SEMANTIC_ORDERBYNUM_SELECT_LIST_ERR;
	      PT_ERRORm (parser, col, MSGCAT_SET_PARSER_SEMANTIC, error);
	      break;
	    }
	}
    }

  return error;
}

/*
 * pt_check_order_by () - checking an GROUP_BY clause
 *   return:
 *   parser(in):
 *   query(in): query node has GROUP BY
 *
 * Note :
 * 1. If a position is specified on group by clause, rewrite the position to name or expression.
 * 2. check that grouped things are single valued.
 * 3. do not allow GROUP BY ... WITH ROLLUP and GROUPBY_NUM ()
 * 4. CONNECT_BY_ROOT, SYS_CONNECT_BY_PATH cannot be written with GROUP_BY
 */

int
pt_check_group_by (PARSER_CONTEXT * parser, PT_NODE * node)
{
  int error = NO_ERROR;
  PT_NODE *t_node;

  /* If a position is specified on group by clause, rewrite the position to name or expression. */
  if (pt_has_aggregate (parser, node))
    {
      PT_AGG_CHECK_INFO info;
      PT_NODE *r;
      QFILE_TUPLE_VALUE_POSITION pos;
      PT_NODE *referred_node;
      int max_position;

      /* STEP 1: init agg info */
      info.from = node->info.query.q.select.from;
      info.depth = 0;
      info.group_by = node->info.query.q.select.group_by;

      max_position = pt_length_of_select_list (node->info.query.q.select.list, EXCLUDE_HIDDEN_COLUMNS);

      /* If a position is specified on group by clause, rewrite the position to name or expression */
      for (t_node = info.group_by; t_node; t_node = t_node->next)
	{
	  r = t_node->info.sort_spec.expr;
	  if (r == NULL)
	    {
	      continue;
	    }

	  /* CBRD-26782: GROUP BY on LOB family (BFILE / CFILE / BLOB / CLOB) is not allowed.
	   * Mirror the top-level ORDER BY gate at semantic_check.c:15729. */
	  if (PT_IS_LOB_FAMILY_TYPE (r->type_enum))
	    {
	      PT_ERRORmf (parser, r, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NO_GROUPBY_ALLOWED,
			  pt_short_print (parser, r));
	      continue;
	    }

	  /*
	   * If a position is specified on group by clause,
	   * we should check its range.
	   */
	  if (r->node_type == PT_VALUE && r->alias_print == NULL)
	    {
	      if (r->type_enum != PT_TYPE_INTEGER)
		{
		  PT_ERRORm (parser, r, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SORT_SPEC_WANT_NUM);
		  continue;
		}
	      else if (r->info.value.data_value.i == 0 || r->info.value.data_value.i > max_position)
		{
		  PT_ERRORmf (parser, r, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SORT_SPEC_RANGE_ERR,
			      r->info.value.data_value.i);
		  continue;
		}
	    }
	  else if (r->node_type == PT_HOST_VAR)
	    {
	      PT_ERRORmf (parser, r, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NO_GROUPBY_ALLOWED,
			  pt_short_print (parser, r));
	      continue;
	    }

	  /* check for after group by position */
	  pt_to_pos_descr (parser, &pos, r, node, &referred_node, false);
	  if (pos.pos_no > 0)
	    {
	      /* set after group by position num, domain info */
	      t_node->info.sort_spec.pos_descr = pos;
	    }
	  /*
	   * If there is a node referred by the position,
	   * we should rewrite the position to real name or expression
	   * regardless of pos.pos_no.
	   */
	  if (referred_node != NULL)
	    {
	      t_node->info.sort_spec.expr = parser_copy_tree (parser, referred_node);
	      parser_free_node (parser, r);

	      /* CBRD-26782: a positional group key (e.g. GROUP BY 1) is resolved
	       * to a select-list column only here, after the type_enum check
	       * above. Re-check the resolved column so an ordinal cannot bypass
	       * the LOB family (BFILE / CFILE / BLOB / CLOB) gate. */
	      if (PT_IS_LOB_FAMILY_TYPE (referred_node->type_enum))
		{
		  PT_ERRORmf (parser, t_node->info.sort_spec.expr, MSGCAT_SET_PARSER_SEMANTIC,
			      MSGCAT_SEMANTIC_NO_GROUPBY_ALLOWED, pt_short_print (parser, t_node->info.sort_spec.expr));
		  continue;
		}
	    }
	}

      /* STEP 2: check that grouped things are single valued */
      if (prm_get_bool_value (PRM_ID_ONLY_FULL_GROUP_BY) || node->info.query.q.select.group_by == NULL)
	{
	  (void) parser_walk_tree (parser, node->info.query.q.select.list, pt_check_single_valued_node, &info,
				   pt_check_single_valued_node_post, &info);
	  (void) parser_walk_tree (parser, node->info.query.q.select.having, pt_check_single_valued_node, &info,
				   pt_check_single_valued_node_post, &info);
	}
    }

  /* do not allow GROUP BY ... WITH ROLLUP and GROUPBY_NUM () */
  if (node->info.query.q.select.group_by != NULL && node->info.query.q.select.group_by->flag.with_rollup)
    {
      bool has_gbynum = false;
      (void) parser_walk_tree (parser, node->info.query.q.select.having, pt_check_groupbynum_pre, NULL,
			       pt_check_groupbynum_post, (void *) &has_gbynum);

      if (has_gbynum)
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANNOT_USE_GROUPBYNUM_WITH_ROLLUP);
	}
    }

  /* CONNECT_BY_ROOT, SYS_CONNECT_BY_PATH cannot be written with GROUP_BY */
  if (node->info.query.q.select.group_by != NULL)
    {
      int disallow_ops[] = {
	2,			/* number of operators */
	PT_CONNECT_BY_ROOT,
	PT_SYS_CONNECT_BY_PATH,
      };
      parser_walk_tree (parser, node->info.query.q.select.list, pt_expr_disallow_op_except_agg, disallow_ops,
			NULL, NULL);

      if (node->info.query.order_by != NULL)
	{
	  parser_walk_tree (parser, node->info.query.order_by, pt_expr_disallow_op_except_agg, disallow_ops,
			    NULL, NULL);
	}
    }

  return error;
}

/*
 * pt_check_path_eq () - determine if two path expressions are the same
 *   return: 0 if two path expressions are the same, else non-zero.
 *   parser(in):
 *   p(in):
 *   q(in):
 */
int
pt_check_path_eq (PARSER_CONTEXT * parser, const PT_NODE * p, const PT_NODE * q)
{
  PT_NODE_TYPE n;

  if (p == NULL && q == NULL)
    {
      return 0;
    }

  if (p == NULL || q == NULL)
    {
      return 1;
    }

  CAST_POINTER_TO_NODE (p);
  CAST_POINTER_TO_NODE (q);

  /* check node types are same */
  if (p->node_type != q->node_type)
    {
      return 1;
    }

  n = p->node_type;
  switch (n)
    {
      /*
       * if a name, the original and resolved fields must match
       *
       * In order to distinguish User Schema, the original, resolved name may contain a user name
       * with a dot(.) as a separator. It is not necessary to attach a user name to its own table,
       * but the user name currently connected internally is attached. So, when comparing original and resolved names,
       * we need to compare names after dot(.).
       *
       */
    case PT_NAME:
      if (p->info.name.spec_id != q->info.name.spec_id)
	{
	  return 1;
	}
      if (pt_user_specified_name_compare (p->info.name.original, q->info.name.original))
	{
	  return 1;
	}
      if (pt_user_specified_name_compare (p->info.name.resolved, q->info.name.resolved))
	{
	  return 1;
	}
      break;			/* PT_NAME */

      /* EXPR must be X.Y.Z. */
    case PT_DOT_:
      if (pt_check_path_eq (parser, p->info.dot.arg1, q->info.dot.arg1))
	{
	  return 1;
	}

      /* A recursive call on arg2 should work, except that we have not yet recognised common sub-path expressions
       * However, it is also sufficient and true that the left path be strictly equal and arg2's names match. That even
       * allows us to use this very function to implement recognition of common path expressions. */
      if (p->info.dot.arg2 == NULL || q->info.dot.arg2 == NULL)
	{
	  return 1;
	}

      if (p->info.dot.arg2->node_type != PT_NAME || q->info.dot.arg2->node_type != PT_NAME)
	{
	  return 1;
	}

      if (pt_str_compare (p->info.dot.arg2->info.name.original, q->info.dot.arg2->info.name.original, CASE_INSENSITIVE))
	{
	  return 1;
	}

      break;			/* PT_DOT_ */

    case PT_EXPR:
      {
	if (p->info.expr.op != q->info.expr.op)
	  {
	    return 1;
	  }

	if (pt_check_path_eq (parser, p->info.expr.arg1, q->info.expr.arg1))
	  {
	    return 1;
	  }

	if (pt_check_path_eq (parser, p->info.expr.arg2, q->info.expr.arg2))
	  {
	    return 1;
	  }

	if (pt_check_path_eq (parser, p->info.expr.arg3, q->info.expr.arg3))
	  {
	    return 1;
	  }
      }
      break;			/* PT_EXPR */

    case PT_VALUE:
      {
	const char *p_str = NULL;
	const char *q_str = NULL;
	unsigned int save_custom;

	save_custom = parser->custom_print;	/* save */
	parser->custom_print |= PT_CONVERT_RANGE;

	p_str = parser_print_tree (parser, p);
	q_str = parser_print_tree (parser, q);

	parser->custom_print = save_custom;	/* restore */

	if (pt_str_compare_print (p_str, q_str))
	  {
	    return 1;
	  }
      }
      break;			/* PT_VALUE */

    default:
      PT_ERRORmf (parser, p, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SORT_SPEC_NAN_PATH,
		  pt_short_print (parser, p));
      return 1;
    }

  return 0;
}

/*
 * pt_check_class_eq () - determine if two class name expressions are the same
 *   return: 0 if two class name expressions are the same, else non-zero
 *   parser(in):
 *   p(in):
 *   q(in):
 */
int
pt_check_class_eq (PARSER_CONTEXT * parser, PT_NODE * p, PT_NODE * q)
{
  PT_NODE_TYPE n;

  if (p == NULL && q == NULL)
    {
      return 0;
    }

  if (p == NULL || q == NULL)
    {
      return 1;
    }

  /* check if node types are same */
  if (p->node_type != q->node_type)
    {
      return 1;
    }

  n = p->node_type;
  switch (n)
    {
      /* if a name, the resolved (class name) fields must match */
    case PT_NAME:
      if (p->info.name.spec_id != q->info.name.spec_id)
	{
	  return 1;
	}
      if (pt_str_compare (p->info.name.resolved, q->info.name.resolved, CASE_INSENSITIVE))
	{
	  return 1;
	}
      break;			/* PT_NAME */

    case PT_EXPR:
      {
	if (p->info.expr.op != q->info.expr.op)
	  {
	    return 1;
	  }

	if (pt_check_class_eq (parser, p->info.expr.arg1, q->info.expr.arg1))
	  {
	    return 1;
	  }

	if (pt_check_class_eq (parser, p->info.expr.arg2, q->info.expr.arg2))
	  {
	    return 1;
	  }

	if (pt_check_class_eq (parser, p->info.expr.arg3, q->info.expr.arg3))
	  {
	    return 1;
	  }
      }
      break;			/* PT_EXPR */

    default:
      PT_ERRORmf (parser, p, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SORT_SPEC_NAN_PATH,
		  pt_short_print (parser, p));
      return 1;
    }

  return 0;
}

/*
 * pt_coerce_insert_values () - try to coerce the insert values to the types
 *  	                        indicated by the insert attributes
 *   return:
 *   parser(in): handle to context used to parse the insert/merge statement
 *   stmt(in): the AST form of an insert/merge statement
 */
static PT_NODE *
pt_coerce_insert_values (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  PT_NODE *v = NULL, *a = NULL, *crt_list = NULL;
  int a_cnt = 0, v_cnt = 0;
  PT_NODE *prev = NULL;
  PT_NODE *attr_list = NULL;
  PT_NODE *value_clauses = NULL;

  /* preconditions are not met */
  if (stmt->node_type != PT_INSERT && stmt->node_type != PT_MERGE)
    {
      return NULL;
    }

  if (stmt->node_type == PT_INSERT)
    {
      if (stmt->info.insert.spec && PT_SPEC_IS_REMOTE_WITHOUT_COLUMNS (stmt->info.insert.spec))
	{
	  assert (stmt->info.insert.spec->info.spec.remote_server_name->node_type == PT_DBLINK_TABLE_DML);
	  return stmt;
	}
    }
  else if (stmt->node_type == PT_MERGE)
    {
      if (stmt->info.merge.into && PT_SPEC_IS_REMOTE_WITHOUT_COLUMNS (stmt->info.merge.into))
	{
	  assert (stmt->info.merge.into->info.spec.remote_server_name->node_type == PT_DBLINK_TABLE_DML);
	  return stmt;
	}
    }

  if (stmt->node_type == PT_INSERT)
    {
      attr_list = stmt->info.insert.attr_list;
      value_clauses = stmt->info.insert.value_clauses;
    }
  else
    {
      attr_list = stmt->info.merge.insert.attr_list;
      value_clauses = stmt->info.merge.insert.value_clauses;
    }

  a_cnt = pt_length_of_list (attr_list);
  if (stmt->node_type == PT_INSERT)
    {
      /* the last attributes that take the DEFAULTs of a view have no column in the source */
      a_cnt -= pt_length_of_list (stmt->info.insert.default_values);
    }

  for (crt_list = value_clauses; crt_list != NULL; crt_list = crt_list->next)
    {
      if (crt_list->info.node_list.list_type == PT_IS_DEFAULT_VALUE)
	{
	  v = NULL;
	}
      else if (crt_list->info.node_list.list_type == PT_IS_SUBQUERY)
	{
	  /* this sort of nods at union queries */
	  v = pt_get_select_list (parser, crt_list->info.node_list.list);
	  v_cnt = pt_length_of_select_list (v, EXCLUDE_HIDDEN_COLUMNS);
	  if (a_cnt != v_cnt)
	    {
	      PT_ERRORmf2 (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ATT_CNT_COL_CNT_NE, a_cnt, v_cnt);
	    }
	  else
	    {
	      continue;
	    }
	}
      else
	{
	  v = crt_list->info.node_list.list;
	  v_cnt = pt_length_of_list (v);
	  if (a_cnt != v_cnt)
	    {
	      PT_ERRORmf2 (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ATT_CNT_VAL_CNT_NE, a_cnt, v_cnt);
	    }
	}
      prev = NULL;
      for (a = attr_list; v != NULL && a != NULL; prev = v, v = v->next, a = a->next)
	{
	  /* test assignment compatibility. This sets parser->error_msgs */
	  PT_NODE *new_node;

	  if (parser->flag.is_parsing_static_sql == 1 && a->node_type != PT_NAME)
	    {
	      assert (a->node_type == PT_HOST_VAR);
	      PT_ERRORmf2 (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_HAS_NO_ATTR,
			   pt_short_print (parser, stmt->info.insert.spec->info.spec.entity_name),
			   a->info.host_var.label);
	      continue;
	    }

	  new_node = pt_assignment_compatible (parser, a, v);
	  if (new_node == NULL)
	    {
	      /* this in an error and the message was set by the call to pt_assignment_compatible. Just continue */
	      continue;
	    }

	  if (new_node != v)
	    {
	      v = new_node;
	      if (prev == NULL)
		{
		  /* first node in the list */
		  crt_list->info.node_list.list = v;
		}
	      else
		{
		  /* relink list to the wrapped node */
		  prev->next = v;
		}
	    }

	  if (v->node_type == PT_HOST_VAR && v->type_enum == PT_TYPE_MAYBE && v->expected_domain == NULL
	      && (PT_IS_NUMERIC_TYPE (a->type_enum) || PT_IS_STRING_TYPE (a->type_enum)))
	    {
	      TP_DOMAIN *d;

	      d = pt_node_to_db_domain (parser, a, NULL);
	      d = tp_domain_cache (d);
	      v->expected_domain = d;
	    }
	}
    }
  return stmt;
}

/*
 * pt_check_sub_insert () - Checks if sub-inserts are semantically correct
 *
 * return	      : Unchanged node argument.
 * parser (in)	      : Parser context.
 * node (in)	      : Parse tree node.
 * void_arg (in)      : Unused argument.
 * continue_walk (in) : Continue walk.
 */
static PT_NODE *
pt_check_sub_insert (PARSER_CONTEXT * parser, PT_NODE * node, void *void_arg, int *continue_walk)
{
  PT_NODE *entity_name = NULL, *value_clauses = NULL;

  if (*continue_walk == PT_STOP_WALK)
    {
      return node;
    }

  switch (node->node_type)
    {
    case PT_INSERT:
      /* continue to checks */
      *continue_walk = PT_LIST_WALK;
      break;
    case PT_SELECT:
    case PT_INTERSECTION:
    case PT_DIFFERENCE:
    case PT_UNION:
      /* stop advancing into this node */
      *continue_walk = PT_LIST_WALK;
      return node;
    default:
      /* do nothing */
      *continue_walk = PT_CONTINUE_WALK;
      return node;
    }
  /* Check current insert node */
  value_clauses = node->info.insert.value_clauses;
  if (value_clauses->next)
    {
      /* Only one row is allowed for sub-inserts */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DO_INSERT_TOO_MANY, 0);
      if (!pt_has_error (parser))
	{
	  PT_ERRORc (parser, node, db_error_string (3));
	}
      *continue_walk = PT_STOP_WALK;
      return node;
    }
  entity_name = node->info.insert.spec->info.spec.entity_name;
  if (entity_name == NULL || entity_name->info.name.db_object == NULL)
    {
      PT_INTERNAL_ERROR (parser, "Unresolved insert spec");
      *continue_walk = PT_STOP_WALK;
      return node;
    }
  if (sm_is_reuse_oid_class (entity_name->info.name.db_object))
    {
      /* Inserting Reusable OID is not allowed */
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NON_REFERABLE_VIOLATION,
		  entity_name->info.name.original);
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  /* check sub-inserts for this sub-insert */
  if (value_clauses->info.node_list.list_type != PT_IS_SUBQUERY)
    {
      (void) parser_walk_tree (parser, value_clauses, pt_check_sub_insert, NULL, NULL, NULL);
      if (pt_has_error (parser))
	{
	  *continue_walk = PT_STOP_WALK;
	}
    }
  return node;
}

/*
 * pt_count_input_markers () - If the node is a input host variable marker,
 *      compare its index+1 against *num_ptr and record the bigger of
 *      the two into *num_ptr
 *   return:
 *   parser(in):
 *   node(in): the node to check
 *   arg(in/out):
 *   continue_walk(in):
 */

PT_NODE *
pt_count_input_markers (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  int *num_markers;

  num_markers = (int *) arg;

  if (pt_is_input_hostvar (node))
    {
      if (*num_markers < node->info.host_var.index + 1)
	{
	  *num_markers = node->info.host_var.index + 1;
	}
    }

  return node;
}

/*
 * pt_count_output_markers () - If the node is a output host variable marker,
 *      compare its index+1 against *num_ptr and record the bigger of
 *      the two into *num_ptr
 *   return:
 *   parser(in):
 *   node(in): the node to check
 *   arg(in/out):
 *   continue_walk(in):
 */
PT_NODE *
pt_count_output_markers (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  int *num_markers;

  num_markers = (int *) arg;

  if (pt_is_output_hostvar (node))
    {
      if (*num_markers < node->info.host_var.index + 1)
	{
	  *num_markers = node->info.host_var.index + 1;
	}
    }

  return node;
}

/*
 * pt_has_using_index_clause () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
PT_NODE *
pt_has_using_index_clause (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *found = (bool *) arg;
  PT_NODE *ui_node;

  switch (node->node_type)
    {
    case PT_DELETE:
      ui_node = node->info.delete_.using_index;
      break;

    case PT_UPDATE:
      ui_node = node->info.update.using_index;
      break;

    case PT_SELECT:
      ui_node = node->info.query.q.select.using_index;
      break;

    default:
      ui_node = NULL;
      break;
    }

  if (ui_node)
    {
      *found = true;
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * pt_validate_query_spec () - check if a query_spec is compatible with a
 * 			       given {vclass} object
 *   return: an error code if checking found an error, NO_ERROR otherwise
 *   parser(in): handle to context used to parse the query_specs
 *   s(in): a query_spec in parse_tree form
 *   c(in): a vclass object
 *   checked(out): if not NULL, the query_spec as the checks left it, on an error too (NULL only when no check ran or
 *		   none left a node). The checks can leave another node in its place and free it, as a set operation
 *		   whose operands are all empty folds into one of them (CBRD-28385), so a caller that keeps the query_spec
 *		   takes this node -- also when a later check fails, or it keeps the freed one (CBRD-28746)
 */

int
pt_validate_query_spec (PARSER_CONTEXT * parser, PT_NODE * s, DB_OBJECT * c, PT_NODE ** checked)
{
  PT_NODE *attrs = NULL;
  int error_code = NO_ERROR;
  bool do_not_replace_orderby;

  assert (parser != NULL && s != NULL && c != NULL);

  if (checked != NULL)
    {
      *checked = NULL;
    }

  /* a syntax error for query_spec */
  if (pt_has_error (parser))
    {
      pt_report_to_ersys (parser, PT_SYNTAX);
      error_code = er_errid ();
      goto error_exit;
    }

  if (db_is_vclass (c) <= 0)
    {
      error_code = ER_OBJ_INVALID_ARGUMENTS;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
      goto error_exit;
    }

  do_not_replace_orderby = true;
  s = parser_walk_tree (parser, s, pt_set_is_view_spec, (void *) &do_not_replace_orderby, NULL, NULL);
  assert (s != NULL);

  /* specs referring a CTE have an entity name; resolve them to the CTE before name resolution */
  s = parser_walk_tree (parser, s, NULL, NULL, pt_resolve_cte_specs, NULL);
  if (s == NULL || pt_has_error (parser))
    {
      pt_report_to_ersys (parser, PT_SEMANTIC);
      error_code = er_errid ();
      goto error_exit;
    }

  attrs = pt_get_attributes (parser, c);

  /* apply semantic checks to query_spec */
  s = pt_check_vclass_query_spec (parser, s, attrs, db_get_class_name (c), true, checked);
  if (pt_has_error (parser))
    {
      pt_report_to_ersys (parser, PT_SEMANTIC);
      error_code = er_errid ();
      goto error_exit;
    }
  if (s == NULL)
    {
      error_code = ER_GENERIC_ERROR;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
      goto error_exit;
    }

  if (checked != NULL)
    {
      /* the node the checks left so far: the cast below can fail after the checks above folded the query */
      *checked = s;
    }
  s = pt_type_cast_vclass_query_spec (parser, s, attrs);
  if (pt_has_error (parser))
    {
      pt_report_to_ersys (parser, PT_SEMANTIC);
      error_code = er_errid ();
      goto error_exit;
    }
  if (s == NULL)
    {
      error_code = ER_GENERIC_ERROR;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
      goto error_exit;
    }

  if (checked != NULL)
    {
      *checked = s;
    }

  return error_code;

error_exit:
  return error_code;
}


/*
 * pt_check_xaction_list () - Checks to see if there is more than one
 *      isolation level clause or more than one timeout value clause
 *   return:
 *   parser(in):
 *   node(in): the node to check
 */

static void
pt_check_xaction_list (PARSER_CONTEXT * parser, PT_NODE * node)
{
  int num_iso_nodes = 0;
  int num_time_nodes = 0;

  (void) parser_walk_tree (parser, node, pt_count_iso_nodes, &num_iso_nodes, NULL, NULL);

  (void) parser_walk_tree (parser, node, pt_count_time_nodes, &num_time_nodes, NULL, NULL);

  if (num_iso_nodes > 1)
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_GT_1_ISOLATION_LVL);
    }

  if (num_time_nodes > 1)
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_GT_1_TIMEOUT_CLAUSES);
    }
}

/*
 * pt_count_iso_nodes () - returns node unchanged, count by reference
 *   return:
 *   parser(in):
 *   node(in): the node to check
 *   arg(in/out): count of isolation level nodes
 *   continue_walk(in):
 */

static PT_NODE *
pt_count_iso_nodes (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  int *cnt = (int *) arg;

  if (node->node_type == PT_ISOLATION_LVL)
    {
      (*cnt)++;
    }

  return node;
}

/*
 * pt_count_time_nodes () - returns node timeouted, count by reference
 *   return:
 *   parser(in):
 *   node(in): the node to check
 *   arg(in/out): count of timeout nodes
 *   continue_walk(in):
 */
static PT_NODE *
pt_count_time_nodes (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  int *cnt = (int *) arg;

  if (node->node_type == PT_TIMEOUT)
    {
      (*cnt)++;
    }

  return node;
}

/*
 * pt_check_isolation_lvl () - checks isolation level node
 *   return:
 *   parser(in):
 *   node(in/out): the node to check
 *   arg(in):
 *   continue_walk(in):
 *
 * Note :
 * checks
 * 1) if isolation levels for schema & instances are compatible.
 * 2) if isolation number entered, check to see if it is valid.
 */

static PT_NODE *
pt_check_isolation_lvl (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  DB_TRAN_ISOLATION cur_lvl;
  int dummy;

  if (node->node_type == PT_ISOLATION_LVL)
    {
      if (node->info.isolation_lvl.level != NULL)
	{
	  /* assume correct type, value checking will be done at run-time */
	  return node;
	}

      /* check to make sure an isolation level has been given */
      if ((node->info.isolation_lvl.schema == PT_NO_ISOLATION_LEVEL)
	  && (node->info.isolation_lvl.instances == PT_NO_ISOLATION_LEVEL)
	  && (node->info.isolation_lvl.async_ws == false))
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NO_ISOLATION_LVL_MSG);
	}

      /* get the current isolation level in case user is defaulting either the schema or the instances level. */
      (void) db_get_tran_settings (&dummy, &cur_lvl);

      if (node->info.isolation_lvl.schema == PT_NO_ISOLATION_LEVEL)
	{
	  switch (cur_lvl)
	    {
	    case TRAN_UNKNOWN_ISOLATION:
	      /* in this case, the user is specifying only the instance level when there was not a previous isolation
	       * level set.  Default the schema isolation level to the instance isolation level. */
	      node->info.isolation_lvl.schema = node->info.isolation_lvl.instances;
	      break;

	    case TRAN_READ_COMMITTED:
	    case TRAN_REPEATABLE_READ:
	      node->info.isolation_lvl.schema = PT_REPEATABLE_READ;
	      break;

	    case TRAN_SERIALIZABLE:
	      node->info.isolation_lvl.schema = PT_SERIALIZABLE;
	      break;
	    }
	}

      if (node->info.isolation_lvl.instances == PT_NO_ISOLATION_LEVEL)
	{
	  switch (cur_lvl)
	    {
	    case TRAN_UNKNOWN_ISOLATION:
	      /* in this case, the user is specifying only the schema level when there was not a previous isolation
	       * level set.  Default the instances isolation level to the schema isolation level. */
	      node->info.isolation_lvl.instances = node->info.isolation_lvl.schema;
	      break;

	    case TRAN_READ_COMMITTED:
	      node->info.isolation_lvl.instances = PT_READ_COMMITTED;
	      break;

	    case TRAN_REPEATABLE_READ:
	      node->info.isolation_lvl.instances = PT_REPEATABLE_READ;
	      break;

	    case TRAN_SERIALIZABLE:
	      node->info.isolation_lvl.instances = PT_SERIALIZABLE;
	      break;
	    }
	}

      /* coercing/correcting of incompatible level happens in do_set_xaction() */
    }

  return node;
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * pt_find_attr_def () - Finds the PT_NODE in attr_def_list with the same
 *  			 original_name as the given name
 *   return:  db_user instance if user exists, NULL otherwise.
 *   attr_def_list(in): the list of attr_def's in a CREATE_ENTITY node
 *   name(in): a PT_NAME node
 */

PT_NODE *
pt_find_attr_def (const PT_NODE * attr_def_list, const PT_NODE * name)
{
  PT_NODE *p;

  for (p = (PT_NODE *) attr_def_list; p; p = p->next)
    {
      if (intl_identifier_casecmp (p->info.attr_def.attr_name->info.name.original, name->info.name.original) == 0)
	{
	  break;
	}
    }

  return p;
}

/*
 * pt_find_cnstr_def () - Finds the PT_NODE in cnstr_def_list with the same
 *                        original_name as the given name
 *   return:  attribute instance iff attribute exists, NULL otherwise.
 *   cnstr_def_list(in): the list of constraint elements
 *   name(in): a PT_NAME node
 */
PT_NODE *
pt_find_cnstr_def (const PT_NODE * cnstr_def_list, const PT_NODE * name)
{
  PT_NODE *p;

  for (p = (PT_NODE *) cnstr_def_list; p; p = p->next)
    {
      if (intl_identifier_casecmp (p->info.name.original, name->info.name.original) == 0)
	{
	  break;
	}
    }

  return p;
}
#endif

/*
 * pt_check_constraint () - Checks the given constraint appears to be valid
 *   return:  the constraint node
 *   parser(in): the current parser context
 *   create(in): a CREATE_ENTITY node
 *   constraint(in): a CONSTRAINT node, assumed to have come from the
 *                   constraint_list of "create"
 *
 * Note :
 *    Right now single-column UNIQUE and NOT NULL constraints are the only
 *    ones that are understood.  All others are ignored (with a warning).
 *    Unfortunately, this can't do the whole job because at this point we know
 *    nothing about inherited attributes, etc.  For example, someone could be
 *    trying to add a UNIQUE constraint to an inherited attribute, but we won't
 *    be able to handle it because we'll be unable to resolve the name.  Under
 *    the current architecture the template stuff will need to be extended to
 *    understand constraints.
 */

static PT_NODE *
pt_check_constraint (PARSER_CONTEXT * parser, const PT_NODE * create, const PT_NODE * constraint)
{
  switch (constraint->info.constraint.type)
    {
    case PT_CONSTRAIN_UNKNOWN:
      goto warning;

    case PT_CONSTRAIN_NULL:
    case PT_CONSTRAIN_NOT_NULL:
    case PT_CONSTRAIN_UNIQUE:
      break;

    case PT_CONSTRAIN_PRIMARY_KEY:
    case PT_CONSTRAIN_FOREIGN_KEY:
    case PT_CONSTRAIN_CHECK:
      if (create->info.create_entity.entity_type != PT_CLASS)
	{
	  goto error;
	}
      else
	{
	  goto warning;
	}
    }

  return (PT_NODE *) constraint;

warning:
  PT_WARNINGmf (parser, constraint, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNIMPLEMENTED_CONSTRAINT,
		parser_print_tree (parser, constraint));
  return (PT_NODE *) constraint;

error:
  PT_ERRORm (parser, constraint, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_WANT_NO_CONSTRAINTS);
  return NULL;
}

/*
 * pt_check_constraints () - Checks all of the constraints given in
 *                           this CREATE_ENTITY node
 *   return:  the CREATE_ENTITY node
 *   parser(in): the current parser context
 *   create(in): a CREATE_ENTITY node
 */
static PT_NODE *
pt_check_constraints (PARSER_CONTEXT * parser, const PT_NODE * create)
{
  PT_NODE *constraint;

  for (constraint = create->info.create_entity.constraint_list; constraint; constraint = constraint->next)
    {
      (void) pt_check_constraint (parser, create, constraint);
    }

  return (PT_NODE *) create;
}

/*
 * pt_find_class_of_index () - Find the name of the class that has a given
 *                             index (specified by its name and type)
 *   return: a PT_NAME node with the class name or NULL on error
 *   parser(in):
 *   index_name(in):
 *   index_type(in):
 *
 * Note:
 *   Only constraint types that satisfy the DB_IS_CONSTRAINT_INDEX_FAMILY
 *   condition will be searched for.
 */
PT_NODE *
pt_find_class_of_index (PARSER_CONTEXT * parser, const char *const index_name, const DB_CONSTRAINT_TYPE index_type)
{
  PT_NODE *node = NULL;
  DB_OBJECT *const class_ = db_find_class_of_index (index_name, index_type);

  if (class_ == NULL)
    {
      return NULL;
    }
  node = pt_name (parser, db_get_class_name (class_));
  if (node == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      return NULL;
    }
  return node;
}

/*
 * pt_check_defaultf () - Checks to see if default function is well-formed
 *   return: none
 *   parser(in):
 *   node(in): the node to check
 */
static int
pt_check_defaultf (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *arg;

  assert (node != NULL && node->node_type == PT_EXPR && node->info.expr.op == PT_DEFAULTF);
  if (node == NULL || node->node_type != PT_EXPR || node->info.expr.op != PT_DEFAULTF)
    {
      PT_INTERNAL_ERROR (parser, "bad node type");
      return ER_FAILED;
    }

  arg = node->info.expr.arg1;

  if (arg == NULL && pt_has_error (parser))
    {
      /* the error that dropped the argument, as a DEFAULT that does not convert, is already reported */
      return ER_FAILED;
    }

  /* OIDs don't have default value */
  if (arg == NULL || arg->node_type != PT_NAME || arg->info.name.meta_class == PT_OID_ATTR
      || !PT_NAME_INFO_IS_FLAGED (arg, PT_NAME_DEFAULTF_ACCEPTS))
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_DEFAULT_JUST_COLUMN_NAME);
      return ER_FAILED;
    }

  /* Argument of DEFAULT function should be given. So, PT_NAME_INFO_FILL_DEFAULT bit might be always set when
   * expression node was created. The following assertion and defensive code will be used to handle unexpected
   * situation. */
  assert (PT_NAME_INFO_IS_FLAGED (arg, PT_NAME_INFO_FILL_DEFAULT) && arg->info.name.default_value != NULL);
  if (!PT_NAME_INFO_IS_FLAGED (arg, PT_NAME_INFO_FILL_DEFAULT) || arg->info.name.default_value == NULL)
    {
      PT_INTERNAL_ERROR (parser, "bad DEFAULTF node");
      return ER_FAILED;
    }

  /* In case of no default value defined on an attribute: DEFAULT function returns NULL when the attribute given as
   * argument has UNIQUE or no constraint, but it returns a semantic error for PRIMARY KEY or NOT NULL constraint. This
   * function does not return a semantic error for attributes with auto_increment because, regardless of the default
   * value, NULL will not be inserted there. */
  if (arg->info.name.resolved && arg->info.name.original)
    {
      DB_ATTRIBUTE *db_att = NULL;
      db_att = db_get_attribute_by_name (arg->info.name.resolved, arg->info.name.original);

      if (db_att && !db_attribute_is_auto_increment (db_att))
	{
	  if ((db_attribute_is_primary_key (db_att) || db_attribute_is_non_null (db_att))
	      && arg->info.name.default_value->node_type == PT_VALUE
	      && DB_IS_NULL (&(arg->info.name.default_value->info.value.db_value)))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_ATTRIBUTE_CANT_BE_NULL, 1, arg->info.name.original);
	      PT_ERRORc (parser, arg, er_msg ());
	      return ER_FAILED;
	    }
	}
    }
  return NO_ERROR;
}


/*
 * pt_check_auto_increment_table_option () - Checks that the AUTO_INCREMENT
 *	  table option has a non-ambiguous field to apply to and that
 *	  the respective field does not have an explicit auto_increment start
 *	  value.
 *
 *   NOTE:  the function also modifies the parse tree by rewriting the
 *	    table option as an AUTO_INCREMENT constraint for the respective field.
 *
 *   return: error code
 *   parser(in): the current parser context
 *   create(in): a CREATE_ENTITY node
 */
static int
pt_check_auto_increment_table_option (PARSER_CONTEXT * parser, PT_NODE * create)
{
  PT_NODE *attr = NULL;
  PT_NODE *auto_inc_attr = NULL;
  PT_NODE *start_val = NULL;
  PT_NODE *increment_val = NULL;
  PT_NODE *tbl_opt = NULL;
  PT_NODE *prev_tbl_opt = NULL;

  /* do we have EXACTLY ONE auto_increment node in our attr list? */
  for (attr = create->info.create_entity.attr_def_list; attr != NULL; attr = attr->next)
    {
      if (attr->info.attr_def.auto_increment != NULL)
	{
	  if (auto_inc_attr != NULL)
	    {
	      /* we already found an auto increment attr! */
	      PT_ERRORm (parser, create, MSGCAT_SET_ERROR, -(ER_AUTO_INCREMENT_SINGLE_COL_AMBIGUITY));
	      return ER_FAILED;
	    }
	  auto_inc_attr = attr;
	}
    }

  if (auto_inc_attr == NULL)
    {
      PT_ERRORm (parser, create, MSGCAT_SET_ERROR, -(ER_AUTO_INCREMENT_SINGLE_COL_AMBIGUITY));
      return ER_FAILED;
    }

  /* here we have exactly ONE attribute with auto_increment */

  if (auto_inc_attr->info.attr_def.auto_increment->info.auto_increment.start_val != NULL)
    {
      /* does it already have a start value? this is not good */
      PT_ERRORm (parser, create, MSGCAT_SET_ERROR, -(ER_AUTO_INCREMENT_SINGLE_COL_AMBIGUITY));
      return ER_FAILED;
    }

  /* alter the tree */

  /* locate the tbl opt, save its numeric value and destroy it */

  prev_tbl_opt = NULL;
  tbl_opt = create->info.create_entity.table_option_list;
  while (tbl_opt != NULL)
    {
      if (tbl_opt->info.table_option.option == PT_TABLE_OPTION_AUTO_INCREMENT)
	{
	  start_val = parser_copy_tree (parser, tbl_opt->info.table_option.val);
	  if (prev_tbl_opt != NULL)
	    {
	      prev_tbl_opt->next = tbl_opt->next;
	    }
	  else
	    {
	      create->info.create_entity.table_option_list = tbl_opt->next;
	    }

	  tbl_opt->next = NULL;
	  parser_free_tree (parser, tbl_opt);
	  break;

	}

      prev_tbl_opt = tbl_opt;
      tbl_opt = tbl_opt->next;
    }

  /* add the two nodes to the attribute definition */
  increment_val = pt_make_integer_value (parser, 1);

  if (start_val == NULL || increment_val == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      return NO_ERROR;
    }

  auto_inc_attr->info.attr_def.auto_increment->info.auto_increment.start_val = start_val;
  auto_inc_attr->info.attr_def.auto_increment->info.auto_increment.increment_val = increment_val;

  return NO_ERROR;
}

/*
 * pt_check_group_concat_order_by () - checks an ORDER_BY clause of a
 *			      GROUP_CONCAT aggregate function;
 *			      if the expression or identifier from
 *			      ORDER BY clause matches an argument of function,
 *			      the ORDER BY item is converted into associated
 *			      number.
 *   return:
 *   parser(in):
 *   query(in): query node has ORDER BY
 *
 *
 *  Note :
 *
 * Only one order by item is supported :
 *    - if it is an INTEGER, make sure it does not exceed the number of items
 *	in the argument list.
 *    - if it is a path expression, match it with an argument in the
 *	function's argument list and replace the node with a PT_VALUE
 *	with corresponding number.
 *    - if it doesn't match, an error is issued.
 */
static int
pt_check_group_concat_order_by (PARSER_CONTEXT * parser, PT_NODE * func)
{
  PT_NODE *arg_list = NULL;
  PT_NODE *order_by = NULL;
  PT_NODE *arg = NULL;
  PT_NODE *temp, *order;
  int n, i, arg_list_len;
  int error = NO_ERROR;
  PT_NODE *group_concat_sep_node_save = NULL;

  assert (func->info.function.function_type == PT_GROUP_CONCAT);

  /* get ORDER BY clause */
  order_by = func->info.function.order_by;
  if (order_by == NULL)
    {
      goto error_exit;
    }

  arg_list = func->info.function.arg_list;
  if (arg_list == NULL)
    {
      PT_ERRORmf (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_INTERNAL_FUNCTION, "GROUP_CONCAT");
      goto error_exit;
    }

  /* remove separator from list of arguments */
  group_concat_sep_node_save = func->info.function.arg_list->next;
  func->info.function.arg_list->next = NULL;

  /* save original length of select_list */
  arg_list_len = pt_length_of_list (arg_list);
  for (order = order_by; order != NULL; order = order->next)
    {
      /* get the EXPR */
      PT_NODE *r = order->info.sort_spec.expr;
      if (r == NULL)
	{			/* impossible case */
	  continue;
	}

      if (PT_IS_LOB_FAMILY_TYPE (r->type_enum))
	{
	  PT_ERRORmf (parser, r, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NO_ORDERBY_ALLOWED,
		      pt_short_print (parser, r));
	  goto error_exit;
	}

      /* if a good integer, done */
      if (r->node_type == PT_VALUE)
	{
	  if (r->type_enum == PT_TYPE_INTEGER)
	    {
	      n = r->info.value.data_value.i;
	      /* check size of the integer */
	      if (n > arg_list_len || n < 1)
		{
		  error = MSGCAT_SEMANTIC_SORT_SPEC_RANGE_ERR;
		  PT_ERRORmf (parser, r, MSGCAT_SET_PARSER_SEMANTIC, error, n);
		  /* go ahead */
		}
	      else
		{
		  /* goto associated argument: */
		  for (arg = arg_list, i = 1; i < n; i++)
		    {
		      arg = arg->next;
		    }
		}
	    }
	  else
	    {
	      error = MSGCAT_SEMANTIC_SORT_SPEC_WANT_NUM;
	      PT_ERRORm (parser, r, MSGCAT_SET_PARSER_SEMANTIC, error);
	      /* go ahead */
	    }
	}
      else
	{
	  char *r_str = NULL;
	  /* not an integer value. Try to match with something in the select list. */

	  n = 1;		/* a counter for position in select_list */
	  if (r->node_type != PT_NAME && r->node_type != PT_DOT_)
	    {
	      r_str = parser_print_tree (parser, r);
	    }

	  for (arg = arg_list; arg != NULL; arg = arg->next)
	    {
	      /* if match, break; */
	      if (r->node_type == arg->node_type)
		{
		  if (r->node_type == PT_NAME || r->node_type == PT_DOT_)
		    {
		      if (pt_check_path_eq (parser, r, arg) == 0)
			{
			  break;	/* match */
			}
		    }
		  else
		    {
		      if (pt_str_compare_print (r_str, parser_print_tree (parser, arg)) == 0)
			{
			  break;	/* match */
			}
		    }
		}
	      n++;
	    }

	  /* if end of list -> error : currently aggregate functions don't support other order by expression than
	   * arguments */
	  if (arg == NULL)
	    {
	      error = MSGCAT_SEMANTIC_GROUP_CONCAT_ORDERBY_SAME_EXPR;
	      PT_ERRORm (parser, r, MSGCAT_SET_PARSER_SEMANTIC, error);
	      /* go ahead */
	    }
	  else
	    {
	      /* we got a match=n, Create a value node and replace expr with it */
	      temp = parser_new_node (parser, PT_VALUE);
	      if (temp == NULL)
		{
		  error = MSGCAT_SEMANTIC_OUT_OF_MEMORY;
		  PT_ERRORm (parser, r, MSGCAT_SET_PARSER_SEMANTIC, error);
		}
	      else
		{
		  temp->type_enum = PT_TYPE_INTEGER;
		  temp->info.value.data_value.i = n;
		  pt_value_to_db (parser, temp);
		  parser_free_tree (parser, r);
		  order->info.sort_spec.expr = temp;
		}
	    }
	}

      if (error != NO_ERROR)
	{			/* something wrong, exit */
	  goto error_exit;
	}

      /* at this point <n> contains the sorting position : either specified in statement or computed, and <arg> is the
       * corresponding function argument */
      assert (arg != NULL);
      assert (n > 0 && n <= arg_list_len);

      /* set order by position num */
      order->info.sort_spec.pos_descr.pos_no = n;

      /* set order_by domain info */
      if (arg->type_enum != PT_TYPE_NONE && arg->type_enum != PT_TYPE_MAYBE)
	{			/* is resolved */
	  order->info.sort_spec.pos_descr.dom = pt_xasl_node_to_domain (parser, arg);
	}
    }

  assert (func->info.function.order_by->next == NULL);

error_exit:
  if (group_concat_sep_node_save != NULL)
    {
      func->info.function.arg_list->next = group_concat_sep_node_save;
    }

  return error;
}

/*
 * pt_check_cume_dist_percent_rank_order_by () - checks an ORDER_BY clause of a
 *			      CUME_DIST aggregate function;
 *			      if the expression or identifier from
 *			      ORDER BY clause matches an argument of function,
 *			      the ORDER BY item is converted into associated
 *			      number.
 *   return: NO_ERROR or error_code
 *   parser(in):
 *   func(in):
 *
 *
 *  Note :
 *    We need to check arguments and order by,
 *    because the arguments must be constant expression and
 *    match the ORDER BY clause by position.
 */

static int
pt_check_cume_dist_percent_rank_order_by (PARSER_CONTEXT * parser, PT_NODE * func)
{
  PT_NODE *arg_list = NULL;
  PT_NODE *order_by = NULL;
  PT_NODE *arg = NULL;
  PT_NODE *order = NULL;
  PT_NODE *order_expr = NULL;
  DB_OBJECT *obj = NULL;
  DB_ATTRIBUTE *att = NULL;
  TP_DOMAIN *dom = NULL;
  DB_VALUE *value = NULL;
  int i, arg_list_len, order_by_list_len;
  int error = NO_ERROR;
  const char *func_name;

  /* get function name for ERROR message */
  if (func->info.function.function_type == PT_CUME_DIST)
    {
      func_name = "CUME_DIST";
    }
  else if (func->info.function.function_type == PT_PERCENT_RANK)
    {
      func_name = "PERCENT_RANK";
    }
  else
    {
      assert (false);
      return ER_FAILED;
    }

  /* first check if the arguments are constant */
  arg_list = func->info.function.arg_list;
  order_by = func->info.function.order_by;

  /* for analytic function */
  if (func->info.function.analytic.is_analytic)
    {
      if (arg_list != NULL || order_by != NULL)
	{
	  error = ER_FAILED;
	  PT_ERRORmf (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_INTERNAL_FUNCTION, func_name);
	}
      goto error_exit;
    }

  /* aggregate function */
  if (arg_list == NULL || order_by == NULL)
    {
      error = ER_FAILED;
      PT_ERRORmf (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_INTERNAL_FUNCTION, func_name);
      goto error_exit;
    }

  /* save original length of select_list */
  arg_list_len = pt_length_of_list (arg_list);
  order_by_list_len = pt_length_of_list (order_by);
  if (arg_list_len != order_by_list_len)
    {
      PT_ERRORmf (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNMACHTED_ARG_ORDER, func_name);
      goto error_exit;
    }

  arg = arg_list;
  order = order_by;
  for (i = 0; i < arg_list_len; i++)
    {
      /* check argument type: arguments must be constant */
      if (!pt_is_const_expr_node (arg))
	{
	  PT_ERRORmf (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_CONSTANT_PARAMETER, func_name);
	  goto error_exit;
	}

      /* check order by */
      order_expr = order->info.sort_spec.expr;
      if (order->node_type != PT_SORT_SPEC || (order_expr->node_type != PT_NAME && order_expr->node_type != PT_VALUE)
	  || PT_IS_LOB_FAMILY_TYPE (order_expr->type_enum))
	{
	  PT_ERRORmf (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_FUNCTION_ORDERBY, func_name);
	  goto error_exit;
	}

      if (order_expr->node_type == PT_NAME)
	{
	  /* check if the arg matches order by clause by position */
	  dom = NULL;
	  obj = db_find_class (order_expr->info.name.resolved);
	  if (obj != NULL)
	    {
	      att = db_get_attribute (obj, order_expr->info.name.original);
	      if (att != NULL)
		{
		  dom = att->domain;
		}
	    }

	  /* Note: it is possible that class is not found. i.e. 'select PERCENT_RANK(null,3) within group (order by
	   * score,score1) from (select NULL score,'00001' score1 from db_root) S;' We just let it go if an attribute
	   * could not be found. */

	  /* for common values */
	  if (arg->node_type == PT_VALUE && dom != NULL)
	    {
	      value = &arg->info.value.db_value;
	      error = db_value_coerce (value, value, dom);
	      if (error != NO_ERROR)
		{
		  PT_ERRORmf2 (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
			       pt_short_print (parser, arg), pt_show_type_enum (order_expr->type_enum));
		  goto error_exit;
		}
	    }
	}

      /* to next */
      order->info.sort_spec.pos_descr.pos_no = i + 1;
      arg = arg->next;
      order = order->next;
    }

error_exit:

  return error;
}


/*
 * pt_has_parameters () - check if a statement uses session variables
 * return	: true if the statement uses session variables
 * parser (in)	: parser context
 * stmt (in)	: statement
 */
static bool
pt_has_parameters (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  bool has_paramenters = false;

  parser_walk_tree (parser, stmt, pt_is_parameter_node, &has_paramenters, NULL, NULL);

  return has_paramenters;
}

/*
 * pt_is_parameter_node () - check if a node is a session variable
 * return : node
 * parser (in) : parser context
 * node (in)   : node
 * arg (in)    :
 * continue_walk (in) :
 */
static PT_NODE *
pt_is_parameter_node (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *is_parameter = (bool *) arg;
  *continue_walk = PT_CONTINUE_WALK;

  if (*is_parameter)
    {
      /* stop checking, there already is a parameter in the statement */
      return node;
    }

  if (node->node_type == PT_EXPR)
    {
      if (node->info.expr.op == PT_EVALUATE_VARIABLE || node->info.expr.op == PT_DEFINE_VARIABLE)
	{
	  *is_parameter = true;
	  *continue_walk = PT_STOP_WALK;
	}
    }

  return node;
}

/*
 * pt_resolve_sort_spec_expr - resolves a sort spec expression
 *  returns: parser node or NULL on error
 *  sort_spec(in): PT_SORT_SPEC node whose expression must be resolved
 *  select_list(in): statement's select list for PT_VALUE lookup
 */
static PT_NODE *
pt_resolve_sort_spec_expr (PARSER_CONTEXT * parser, PT_NODE * sort_spec, PT_NODE * select_list)
{
  PT_NODE *expr, *resolved;

  if (parser == NULL || sort_spec == NULL)
    {
      /* nothing to do */
      return NULL;
    }

  if (sort_spec->node_type != PT_SORT_SPEC)
    {
      PT_INTERNAL_ERROR (parser, "expecting a sort spec");
      return NULL;
    }

  expr = sort_spec->info.sort_spec.expr;
  if (expr == NULL)
    {
      PT_INTERNAL_ERROR (parser, "null sort expression");
      return NULL;
    }

  if (expr->node_type == PT_EXPR && expr->info.expr.op == PT_UNARY_MINUS)
    {
      PT_ERRORm (parser, sort_spec, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SORT_SPEC_WANT_NUM);
      return NULL;
    }
  else if (expr->node_type != PT_VALUE)
    {
      return expr;
    }

  /* we have a PT_VALUE sort expression; look it up in select list */
  if (expr->type_enum == PT_TYPE_INTEGER)
    {
      int index = expr->info.value.data_value.i;
      resolved = pt_get_node_from_list (select_list, index - 1);

      if (resolved != NULL)
	{
	  return resolved;
	}
      else
	{
	  PT_ERRORmf (parser, sort_spec, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SORT_SPEC_RANGE_ERR, index);
	  return NULL;
	}
    }
  else
    {
      PT_ERRORm (parser, sort_spec, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SORT_SPEC_WANT_NUM);
      return NULL;
    }
}

/*
 * pt_compare_sort_spec_expr - compare two sort expressions
 *  returns: true if expressions are the same, false otherwise
 *  expr1(in): first expression
 *  expr2(in): second expression
 */
bool
pt_compare_sort_spec_expr (PARSER_CONTEXT * parser, PT_NODE * expr1, PT_NODE * expr2)
{
  if (parser == NULL || expr1 == NULL || expr2 == NULL || (expr1->node_type != expr2->node_type))
    {
      return false;
    }

  if ((expr1->node_type == PT_NAME || expr1->node_type == PT_DOT_)
      && (expr2->node_type == PT_NAME || expr2->node_type == PT_DOT_))
    {
      /* we have comparable names */
      if (pt_check_path_eq (parser, expr1, expr2) == 0)
	{
	  /* name match */
	  return true;
	}
    }
  else
    {
      /* brute method, compare printed trees */
      char *str_expr = parser_print_tree (parser, expr1);
      char *str_spec_expr = parser_print_tree (parser, expr2);

      if (pt_str_compare_print (str_expr, str_spec_expr) == 0)
	{
	  /* match */
	  return true;
	}
    }

  /* no match */
  return false;
}

/*
 * pt_find_matching_sort_spec - find a matching sort spec in a spec list
 *  return: match or NULL
 *  parser(in): parser context
 *  spec(in): sort spec to look for
 *  spec_list(in): sort spec list to look into
 *  select_list(in): statement's select list, for PT_VALUE lookup
 */
static PT_NODE *
pt_find_matching_sort_spec (PARSER_CONTEXT * parser, PT_NODE * spec, PT_NODE * spec_list, PT_NODE * select_list)
{
  PT_NODE *spec_expr, *expr;

  if (parser == NULL || spec == NULL || spec_list == NULL)
    {
      /* nothing to do here */
      return NULL;
    }

  /* fetch sort expression */
  spec_expr = pt_resolve_sort_spec_expr (parser, spec, select_list);
  if (spec_expr == NULL)
    {
      return NULL;
    }

  /* iterate list and check for match */
  while (spec_list)
    {
      /* fetch sort expression */
      expr = pt_resolve_sort_spec_expr (parser, spec_list, select_list);
      if (expr == NULL)
	{
	  return NULL;
	}

      /* compare */
      if (pt_compare_sort_spec_expr (parser, expr, spec_expr))
	{
	  /* found match */
	  return spec_list;
	}

      /* advance */
      spec_list = spec_list->next;
    }

  /* nothing was found */
  return NULL;
}

/*
 * pt_remove_unusable_sort_specs () - remove unusable sort specs
 *   return: new list, after filtering sort specs
 *   parser(in): parser context
 *   list(in): spec list
 *   select_list(in): statement's select list, for PT_VALUE lookup
 * Note:
 *  This call remove useless sort specs like NULL and constant expressions
 *  (e.g.: order by null, order by 1 + 5, etc), and the position of a constant
 *  or a constant expression in the select list (e.g.: select 7, ... over (order by 1))
 */
static PT_NODE *
pt_remove_unusable_sort_specs (PARSER_CONTEXT * parser, PT_NODE * list, PT_NODE * select_list)
{
  PT_NODE *item, *expr, *col, *save_next;

  /* check nulls */
  if (parser == NULL)
    {
      assert (false);
      return NULL;
    }

  if (list == NULL)
    {
      return NULL;
    }

  /* remove nulls */
  item = list;
  list = NULL;
  while (item)
    {
      /* unlink */
      save_next = item->next;
      item->next = NULL;

      if (item->node_type != PT_SORT_SPEC || item->info.sort_spec.expr == NULL)
	{
	  assert (false);
	  PT_INTERNAL_ERROR (parser, "invalid sort spec");
	}

      expr = item->info.sort_spec.expr;
      if (expr->node_type == PT_VALUE && expr->type_enum == PT_TYPE_NULL)
	{
	  /* NULL spec, get rid of it */
	  parser_free_tree (parser, item);
	}
      else if (expr->node_type == PT_EXPR && pt_is_const_expr_node (expr))
	{
	  /* order by constant which is not place holder, get rid of it */
	  parser_free_tree (parser, item);
	}
      else if (expr->node_type == PT_VALUE && expr->type_enum == PT_TYPE_INTEGER
	       && (col = pt_get_node_from_list (select_list, expr->info.value.data_value.i - 1)) != NULL
	       && pt_is_const_expr_node (col))
	{
	  /* place holder of a constant in the select list (e.g. select 7, ... or select -7, ...), get rid of it */
	  parser_free_tree (parser, item);
	}
      else
	{
	  /* normal spec, keep it */
	  list = parser_append_node (item, list);
	}

      /* continue */
      item = save_next;
    }

  /* list contains only normal specs */
  return list;
}

/*
 * pt_check_analytic_function () -
 *   return:
 *   parser(in):
 *   func(in): Function node
 *   arg(in): SELECT node
 *   continue_walk(in):
 *
 */
static PT_NODE *
pt_check_analytic_function (PARSER_CONTEXT * parser, PT_NODE * func, void *arg, int *continue_walk)
{
  PT_NODE *arg_list, *partition_by, *order_by, *select_list;
  PT_NODE *order, *query;
  PT_NODE *link = NULL, *order_list = NULL, *match = NULL;
  PT_NODE *new_order = NULL;

  if (func->node_type != PT_FUNCTION || !func->info.function.analytic.is_analytic)
    {
      return func;
    }

  query = (PT_NODE *) arg;
  if (query->node_type != PT_SELECT)
    {
      PT_ERRORmf (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_ALLOWED_HERE,
		  pt_short_print (parser, func));
      return func;
    }

  arg_list = func->info.function.arg_list;
  if (arg_list == NULL && func->info.function.function_type != PT_COUNT_STAR
      && func->info.function.function_type != PT_ROW_NUMBER && func->info.function.function_type != PT_RANK
      && func->info.function.function_type != PT_DENSE_RANK && func->info.function.function_type != PT_CUME_DIST
      && func->info.function.function_type != PT_PERCENT_RANK)
    {
      PT_ERRORmf (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_FUNCTION_NO_ARGS,
		  pt_short_print (parser, func));
      return func;
    }

  /* median doesn't support over(order by ...) */
  if (func->info.function.function_type == PT_MEDIAN)
    {
      if (func->info.function.analytic.order_by != NULL)
	{
	  PT_ERRORm (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_MEDIAN_FUNC_NOT_ALLOW_ORDER_BY);
	  return func;
	}
      else if (!PT_IS_CONST (arg_list))
	{
	  /* only sort data when arg is not constant */
	  new_order = parser_new_node (parser, PT_SORT_SPEC);
	  if (new_order == NULL)
	    {
	      PT_ERRORm (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	      return func;
	    }

	  new_order->info.sort_spec.asc_or_desc = PT_ASC;
	  new_order->info.sort_spec.nulls_first_or_last = PT_NULLS_DEFAULT;
	  new_order->info.sort_spec.expr = parser_copy_tree (parser, arg_list);
	  if (new_order->info.sort_spec.expr == NULL)
	    {
	      PT_ERRORm (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	      return func;
	    }

	  func->info.function.analytic.order_by = new_order;
	}
    }

  /* remove NULL specs */
  select_list = query->info.query.q.select.list;
  func->info.function.analytic.partition_by =
    pt_remove_unusable_sort_specs (parser, func->info.function.analytic.partition_by, select_list);
  func->info.function.analytic.order_by =
    pt_remove_unusable_sort_specs (parser, func->info.function.analytic.order_by, select_list);

  partition_by = func->info.function.analytic.partition_by;
  order_by = func->info.function.analytic.order_by;

  /* order_by sort direction has priority over partition_by direction */
  if (order_by != NULL && partition_by != NULL)
    {
      PT_NODE *part, *match;

      /* iterate partition_by nodes */
      for (part = partition_by; part; part = part->next)
	{
	  /* find matching sort spec in order_by list and copy direction */
	  match = pt_find_matching_sort_spec (parser, part, order_by, select_list);

	  if (match != NULL)
	    {
	      part->info.sort_spec.asc_or_desc = match->info.sort_spec.asc_or_desc;
	      part->info.sort_spec.nulls_first_or_last = match->info.sort_spec.nulls_first_or_last;
	    }
	}
    }

  /* link partition and order lists together */
  for (link = partition_by; link && link->next; link = link->next)
    {
      ;
    }
  if (link)
    {
      order_list = partition_by;
      link->next = order_by;
    }
  else
    {
      order_list = order_by;
    }

  /* check for nested analytic functions */
  if (pt_has_analytic (parser, order_list))
    {
      PT_ERRORm (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NESTED_ANALYTIC_FUNCTIONS);
      goto error_exit;
    }

  /* replace names/exprs with positions in select list where possible; this also re-processes PT_VALUE sort expressions
   * so we can identify and reduce cases like: SELECT a, b, a, AVG(b) OVER (PARTITION BY A ORDER BY 1 asc, 3 asc) */
  for (order = order_list; order; order = order->next)
    {
      PT_NODE *expr, *col, *temp;
      int index;

      /* resolve sort spec */
      expr = pt_resolve_sort_spec_expr (parser, order, select_list);
      if (expr == NULL)
	{
	  goto error_exit;
	}

      /* try to match with something in the select list */
      for (col = select_list, index = 1; col; col = col->next, index++)
	{
	  if (col->flag.is_hidden_column)
	    {
	      /* skip hidden columns; they might disappear later on */
	      continue;
	    }

	  if (pt_compare_sort_spec_expr (parser, expr, col))
	    {
	      /* found a match in select list */
	      break;
	    }
	}

      /* if we have a match in the select list, we can replace it on the spot; otherwise, wait for XASL generation */
      if (col != NULL)
	{
	  PT_NODE *save_next = col->next;

	  col->next = NULL;
	  if (pt_has_analytic (parser, col))
	    {
	      col->next = save_next;

	      /* sort expression contains analytic function */
	      PT_ERRORm (parser, func, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NESTED_ANALYTIC_FUNCTIONS);
	      goto error_exit;
	    }
	  else
	    {
	      col->next = save_next;
	    }

	  /* create a value node and replace expr with it */
	  temp = parser_new_node (parser, PT_VALUE);
	  if (temp == NULL)
	    {
	      PT_ERRORm (parser, expr, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	      goto error_exit;
	    }
	  else
	    {
	      temp->type_enum = PT_TYPE_INTEGER;
	      temp->info.value.data_value.i = index;
	      (void) pt_value_to_db (parser, temp);
	      parser_free_tree (parser, order->info.sort_spec.expr);
	      order->info.sort_spec.expr = temp;
	    }

	  /* set position descriptor and resolve domain */
	  order->info.sort_spec.pos_descr.pos_no = index;
	  if (col->type_enum != PT_TYPE_NONE && col->type_enum != PT_TYPE_MAYBE)
	    {			/* is resolved */
	      order->info.sort_spec.pos_descr.dom = pt_xasl_node_to_domain (parser, col);
	    }
	}
    }

  /* check for duplicate entries */
  for (order = order_list; order; order = order->next)
    {
      PT_NODE *temp;

      while ((match = pt_find_matching_sort_spec (parser, order, order->next, select_list)))
	{
	  if ((order->info.sort_spec.asc_or_desc != match->info.sort_spec.asc_or_desc)
	      || (pt_to_null_ordering (order) != pt_to_null_ordering (match)))
	    {
	      PT_ERRORmf (parser, match, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SORT_DIR_CONFLICT,
			  pt_short_print (parser, match));
	      goto error_exit;
	    }
	  else
	    {
	      /* check if we are going to remove the link */
	      if (link && match == link)
		{
		  temp = order_list;
		  while (temp->next != match)
		    {
		      temp = temp->next;
		    }
		  link = temp;
		}

	      /* check if we are going to remove the first ORDER BY node */
	      if (link && match == link->next)
		{
		  /* func may be printed again by pt_find_matching_sort_spec, make sure we don't reference garbage in
		   * order_by */
		  func->info.function.analytic.order_by = match->next;
		}

	      /* remove match */
	      order->next = pt_remove_from_list (parser, match, order->next);
	    }
	}
    }

error_exit:
  /* un-link partition and order lists */
  if (link)
    {
      func->info.function.analytic.order_by = link->next;
      link->next = NULL;
    }

  return func;
}

/* pt_check_function_index_expr () - check if there is at most one expression
 *				     in the index definition and , if one
 *				     expression does exist, it is checked to
 *				     see if it meets the constraints of being
 *				     part of an index
 * return :
 * parser(in) : parser context
 * node (in) : node - PT_CREATE_INDEX
 */
static void
pt_check_function_index_expr (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *col, *rem = NULL;
  int fnc_cnt = 0;
  int i = 0;

  for (col = node->info.index.column_names, i = 0; col != NULL; col = col->next, i++)
    {
      if (col->info.sort_spec.expr->node_type != PT_NAME)
	{
	  if (pt_is_function_index_expr (parser, col->info.sort_spec.expr, true))
	    {
	      (void) parser_walk_tree (parser, col->info.sort_spec.expr, pt_check_function_index_expr_pre, NULL, NULL,
				       NULL);
	      if (pt_has_error (parser))
		{
		  /* Stop. */
		  return;
		}
	      node->info.index.function_expr = parser_copy_tree (parser, col);
	      node->info.index.func_pos = i;
	      rem = col;
	    }
	  else
	    {
	      return;
	    }
	  fnc_cnt++;
	}
    }
  if (fnc_cnt > 1)
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_FUNCTION_INDEX);
    }
  else if (fnc_cnt > 0 && rem)
    {
      PT_NODE *list, *arg, *n;
      node->info.index.column_names = pt_remove_from_list (parser, rem, node->info.index.column_names);
      list = pt_expr_to_sort_spec (parser, node->info.index.function_expr->info.sort_spec.expr);

      for (arg = list; arg != NULL; arg = arg->next)
	{
	  for (n = node->info.index.column_names; n != NULL; n = n->next)
	    {
	      if (!pt_str_compare (arg->info.sort_spec.expr->info.name.original,
				   n->info.sort_spec.expr->info.name.original, CASE_INSENSITIVE))
		{
		  break;
		}
	    }
	  if (n == NULL)
	    {
	      PT_NODE *new_node = parser_copy_tree (parser, arg);
	      new_node->next = NULL;
	      node->info.index.column_names = parser_append_node (new_node, node->info.index.column_names);
	      node->info.index.func_no_args++;
	    }
	}
    }
}

/*
 * pt_check_function_index_expr_pre () - Helper function to check function
 *					 index semantic correctness.
 *
 * return		  : Current node.
 * parser (in)		  : Parser context.
 * node (in)		  : Current node.
 * arg (in/out)		  : Not used.
 * continue_walk (in/out) : Walker argument to know when to stop advancing.
 */
static PT_NODE *
pt_check_function_index_expr_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  assert (continue_walk != NULL);

  if (*continue_walk == PT_STOP_WALK || node == NULL)
    {
      return node;
    }
  if (node->node_type == PT_NAME && PT_IS_LTZ_TYPE (node->type_enum))
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NO_LTZ_IN_FUNCTION_FILTER_INDEX);
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/*
 * pt_check_filter_index_expr () - verify if an expression tree is allowed
 *				   to be used in the filter expression of an
 *				   index
 * return : true if expression tree is valid, false otherwise
 * parser (in)	: parser context
 * atts (in): an attribute definition list
 * node (in) : root node of expression tree
 * db_obj (in) : class mop
 */
static void
pt_check_filter_index_expr (PARSER_CONTEXT * parser, PT_NODE * atts, PT_NODE * node, MOP db_obj)
{
  PT_FILTER_INDEX_INFO info;
  int atts_count = 0, i = 0;

  if (node == NULL)
    {
      /* null node; nothing to check */
      return;
    }

  info.atts = atts;
  while (atts)
    {
      atts_count++;
      atts = atts->next;
    }

  info.atts_count = atts_count;
  info.is_null_atts = (bool *) malloc (atts_count * sizeof (bool));
  if (info.is_null_atts == NULL)
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return;
    }
  for (i = 0; i < atts_count; i++)
    {
      info.is_null_atts[i] = false;
    }
  info.is_valid_expr = true;
  info.is_constant_expression = true;
  info.has_keys_in_expression = false;
  info.depth = 0;
  info.has_not = false;

  (void) parser_walk_tree (parser, node, pt_check_filter_index_expr_pre, &info, pt_check_filter_index_expr_post, &info);

  /* at least one key must be contained in filter expression (without IS_NULL operator, or variations like "not a is
   * not null") or at least one key must be not null constrained */
  if (info.is_valid_expr == true && info.is_constant_expression == false && info.has_keys_in_expression == false)
    {
      PT_NODE *attr = NULL, *p_nam = NULL;
      SM_CLASS *smclass = NULL;
      SM_ATTRIBUTE *smatt = NULL;
      int i;
      bool has_not_null_constraint;

      /* search for null constraints */
      i = 0;
      has_not_null_constraint = false;
      for (attr = info.atts; attr != NULL && has_not_null_constraint == false; attr = attr->next, i++)
	{
	  if (attr->node_type == PT_SORT_SPEC)
	    {
	      p_nam = attr->info.sort_spec.expr;
	    }
	  else if (attr->node_type == PT_ATTR_DEF)
	    {
	      p_nam = attr->info.attr_def.attr_name;
	    }

	  if (p_nam == NULL || p_nam->node_type != PT_NAME)
	    {
	      continue;		/* give up */
	    }

	  if (smclass == NULL)
	    {
	      assert (db_obj != NULL);
	      if (au_fetch_class (db_obj, &smclass, AU_FETCH_READ, AU_SELECT) != NO_ERROR)
		{
		  info.is_valid_expr = false;
		  break;
		}
	    }

	  for (smatt = smclass->attributes; smatt != NULL; smatt = (SM_ATTRIBUTE *) smatt->header.next)
	    {
	      if (SM_COMPARE_NAMES (smatt->header.name, p_nam->info.name.original) == 0)
		{
		  if (db_attribute_is_non_null (smatt))
		    {
		      has_not_null_constraint = true;
		    }
		  break;
		}
	    }
	}

      if (has_not_null_constraint == false)
	{
	  info.is_valid_expr = false;
	}
    }
  if (info.is_valid_expr == false)
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_FILTER_INDEX,
		  pt_short_print (parser, node));
    }

  if (info.is_null_atts)
    {
      free_and_init (info.is_null_atts);
    }
}

/*
 * pt_check_filter_index_expr_post ()
 *
 * return : current node
 * parser (in)	: parser context
 * node (in)	: node
 * arg (in/out)	: (is_valid_expr, expression depth)
 * continue_walk (in) : continue walk
 */
static PT_NODE *
pt_check_filter_index_expr_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_FILTER_INDEX_INFO *info = (PT_FILTER_INDEX_INFO *) arg;
  assert (info != NULL);

  switch (node->node_type)
    {
    case PT_EXPR:
      info->depth--;
      switch (node->info.expr.op)
	{
	case PT_NOT:
	  info->has_not = !(info->has_not);
	  break;

	default:
	  break;
	}
      break;

    case PT_FUNCTION:
      info->depth--;
      break;

    default:
      break;
    }

  return node;
}

/*
 * pt_check_filter_index_expr () - verify if a node is allowed to be used
 *				   in the filter expression of an index
 * return : current node
 * parser (in)	: parser context
 * node (in)	: node
 * arg (in/out)	: PT_FILTER_INDEX_INFO *
 * continue_walk (in) : continue walk
 */
static PT_NODE *
pt_check_filter_index_expr_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_FILTER_INDEX_INFO *info = (PT_FILTER_INDEX_INFO *) arg;
  assert (info != NULL);

  if (node == NULL || info->is_valid_expr == false)
    {
      return node;
    }
  *continue_walk = PT_CONTINUE_WALK;

  switch (node->node_type)
    {
    case PT_EXPR:
      info->depth++;
      /* only allow expressions that have a deterministic result */
      switch (node->info.expr.op)
	{
	case PT_AND:
	case PT_BETWEEN:
	case PT_NOT_BETWEEN:
	case PT_LIKE:
	case PT_NOT_LIKE:
	case PT_IS_IN:
	case PT_IS_NOT_IN:
	case PT_IS:
	case PT_IS_NOT:
	case PT_EQ_SOME:
	case PT_NE_SOME:
	case PT_GE_SOME:
	case PT_GT_SOME:
	case PT_LT_SOME:
	case PT_LE_SOME:
	case PT_EQ_ALL:
	case PT_NE_ALL:
	case PT_GE_ALL:
	case PT_GT_ALL:
	case PT_LT_ALL:
	case PT_LE_ALL:
	case PT_EQ:
	case PT_NE:
	case PT_GE:
	case PT_GT:
	case PT_LT:
	case PT_LE:
	case PT_NULLSAFE_EQ:
	case PT_PLUS:
	case PT_MINUS:
	case PT_TIMES:
	case PT_DIVIDE:
	case PT_UNARY_MINUS:
	case PT_BIT_NOT:
	case PT_BIT_XOR:
	case PT_BIT_AND:
	case PT_BIT_OR:
	case PT_BIT_COUNT:
	case PT_BITSHIFT_LEFT:
	case PT_BITSHIFT_RIGHT:
	case PT_DIV:
	case PT_MOD:
	case PT_XOR:
	case PT_BETWEEN_AND:
	case PT_BETWEEN_GE_LE:
	case PT_BETWEEN_GE_LT:
	case PT_BETWEEN_GT_LE:
	case PT_BETWEEN_GT_LT:
	case PT_BETWEEN_EQ_NA:
	case PT_BETWEEN_INF_LE:
	case PT_BETWEEN_INF_LT:
	case PT_BETWEEN_GE_INF:
	case PT_BETWEEN_GT_INF:
	case PT_RANGE:
	case PT_MODULUS:
	case PT_POSITION:
	case PT_SUBSTRING:
	case PT_OCTET_LENGTH:
	case PT_BIT_LENGTH:
	case PT_SUBSTRING_INDEX:
	case PT_SPACE:
	case PT_CHAR_LENGTH:
	case PT_LOWER:
	case PT_UPPER:
	case PT_TRIM:
	case PT_LTRIM:
	case PT_RTRIM:
	case PT_LPAD:
	case PT_RPAD:
	case PT_REPLACE:
	case PT_TRANSLATE:
	case PT_REPEAT:
	case PT_ADD_MONTHS:
	case PT_LAST_DAY:
	case PT_MONTHS_BETWEEN:
	case PT_TO_CHAR:
	case PT_TO_DATE:
	case PT_TO_NUMBER:
	case PT_TO_TIME:
	case PT_TO_TIMESTAMP:
	case PT_TO_DATETIME:
	case PT_EXTRACT:
	case PT_LIKE_ESCAPE:
	case PT_CAST:
	case PT_FLOOR:
	case PT_CEIL:
	case PT_SIGN:
	case PT_POWER:
	case PT_ROUND:
	case PT_ABS:
	case PT_TRUNC:
	case PT_CHR:
	case PT_INSTR:
	case PT_LEAST:
	case PT_GREATEST:
	case PT_STRCAT:
	case PT_DECODE:
	case PT_LOG:
	case PT_EXP:
	case PT_SQRT:
	case PT_CONCAT:
	case PT_CONCAT_WS:
	case PT_FIELD:
	case PT_LEFT:
	case PT_RIGHT:
	case PT_LOCATE:
	case PT_MID:
	case PT_STRCMP:
	case PT_REVERSE:
	case PT_ACOS:
	case PT_ASIN:
	case PT_ATAN:
	case PT_ATAN2:
	case PT_COS:
	case PT_SIN:
	case PT_COT:
	case PT_TAN:
	case PT_DEGREES:
	case PT_RADIANS:
	case PT_PI:
	case PT_FORMAT:
	case PT_LN:
	case PT_LOG2:
	case PT_LOG10:
	case PT_TIME_FORMAT:
	case PT_TIMESTAMP:
	case PT_FROM_UNIXTIME:
	case PT_ADDDATE:
	case PT_DATE_ADD:
	case PT_SUBDATE:
	case PT_DATE_SUB:
	case PT_DATE_FORMAT:
	case PT_DATEF:
	case PT_TIMEF:
	case PT_YEARF:
	case PT_MONTHF:
	case PT_DAYF:
	case PT_HOURF:
	case PT_MINUTEF:
	case PT_SECONDF:
	case PT_DAYOFMONTH:
	case PT_WEEKDAY:
	case PT_DAYOFWEEK:
	case PT_DAYOFYEAR:
	case PT_QUARTERF:
	case PT_TODAYS:
	case PT_FROMDAYS:
	case PT_TIMETOSEC:
	case PT_SECTOTIME:
	case PT_MAKEDATE:
	case PT_MAKETIME:
	case PT_WEEKF:
	case PT_USER:
	case PT_DATEDIFF:
	case PT_TIMEDIFF:
	case PT_STR_TO_DATE:
	case PT_DEFAULTF:
	case PT_LIKE_LOWER_BOUND:
	case PT_LIKE_UPPER_BOUND:
	case PT_BFILE_LENGTH:
	case PT_BFILE_TO_BIT:
	case PT_CFILE_LENGTH:
	case PT_CFILE_TO_CHAR:
	case PT_BLOB_LENGTH:
	case PT_BLOB_TO_BIT:
	case PT_CLOB_LENGTH:
	case PT_CLOB_TO_CHAR:
	case PT_RLIKE:
	case PT_RLIKE_BINARY:
	case PT_NOT_RLIKE:
	case PT_NOT_RLIKE_BINARY:
	case PT_HEX:
	case PT_ADDTIME:
	case PT_ASCII:
	case PT_CONV:
	case PT_BIN:
	case PT_FINDINSET:
	case PT_INET_ATON:
	case PT_INET_NTOA:
	case PT_TZ_OFFSET:
	case PT_NEW_TIME:
	case PT_FROM_TZ:
	case PT_TO_DATETIME_TZ:
	case PT_TO_TIMESTAMP_TZ:
	case PT_CONV_TZ:
	  /* valid expression, nothing to do */
	  break;
	case PT_NOT:
	  info->has_not = !(info->has_not);
	  break;
	case PT_IS_NULL:
	case PT_IS_NOT_NULL:
	  {
	    PT_NODE *attr = NULL, *p_nam = NULL;
	    PT_NODE *arg1 = NULL;
	    int i = 0, j = 0;

	    if (node->info.expr.op == PT_IS_NULL)
	      {
		if (info->has_not == true)
		  {
		    /* not expression is null case */
		    break;
		  }
	      }
	    else if (info->has_not == false)
	      {
		/* expression is not null case */
		break;
	      }

	    arg1 = node->info.expr.arg1;
	    if (arg1 == NULL || info->atts == NULL)
	      {
		break;
	      }

	    if (arg1->node_type != PT_NAME)
	      {
		/* do not allow expression is null do not allow not expression is not null */
		info->is_valid_expr = false;

		break;
	      }

	    /* arg1 is PT_NAME node */
	    if (arg1->info.name.original == NULL)
	      {
		break;
	      }

	    i = 0;
	    for (attr = info->atts; attr != NULL; attr = attr->next, i++)
	      {
		if (attr->node_type == PT_SORT_SPEC)
		  {
		    p_nam = attr->info.sort_spec.expr;
		  }
		else if (attr->node_type == PT_ATTR_DEF)
		  {
		    p_nam = attr->info.attr_def.attr_name;
		  }

		if (p_nam == NULL || p_nam->node_type != PT_NAME)
		  {
		    continue;	/* give up */
		  }

		if (!pt_str_compare (p_nam->info.name.original, arg1->info.name.original, CASE_INSENSITIVE))
		  {
		    info->is_null_atts[i] = true;
		    for (j = 0; j < info->atts_count; j++)
		      {
			if (info->is_null_atts[j] == false)
			  {
			    break;
			  }
		      }
		    if (j == info->atts_count)
		      {
			info->is_valid_expr = false;
		      }

		    break;
		  }
	      }
	  }
	  break;

	case PT_FUNCTION_HOLDER:
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC,
		      MSGCAT_SEMANTIC_FUNCTION_CANNOT_BE_USED_FOR_FILTER_INDEX,
		      fcode_get_lowercase_name (node->info.expr.arg1->info.function.function_type));
	  info->is_valid_expr = false;
	  break;

	default:
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC,
		      MSGCAT_SEMANTIC_FUNCTION_CANNOT_BE_USED_FOR_FILTER_INDEX, pt_show_binopcode (node->info.expr.op));
	  info->is_valid_expr = false;
	  break;
	}
      break;

    case PT_FUNCTION:
      info->depth++;
      /* do not allow aggregates and analytic functions */
      switch (node->info.function.function_type)
	{
	case F_SET:
	case F_MULTISET:
	case F_SEQUENCE:
	  /* the functions above are used in the argument IN (values list) expression */
	case F_ELT:
	case F_INSERT_SUBSTRING:
	case F_JSON_ARRAY:
	case F_JSON_ARRAY_APPEND:
	case F_JSON_ARRAY_INSERT:
	case F_JSON_CONTAINS:
	case F_JSON_CONTAINS_PATH:
	case F_JSON_DEPTH:
	case F_JSON_EXTRACT:
	case F_JSON_GET_ALL_PATHS:
	case F_JSON_KEYS:
	case F_JSON_INSERT:
	case F_JSON_LENGTH:
	case F_JSON_MERGE:
	case F_JSON_MERGE_PATCH:
	case F_JSON_OBJECT:
	case F_JSON_PRETTY:
	case F_JSON_QUOTE:
	case F_JSON_REMOVE:
	case F_JSON_REPLACE:
	case F_JSON_SEARCH:
	case F_JSON_SET:
	case F_JSON_TYPE:
	case F_JSON_UNQUOTE:
	case F_JSON_VALID:
	  /* valid expression, nothing to do */
	  break;
	default:
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC,
		      MSGCAT_SEMANTIC_FUNCTION_CANNOT_BE_USED_FOR_FILTER_INDEX,
		      fcode_get_lowercase_name (node->info.function.function_type));
	  info->is_valid_expr = false;
	  break;
	}
      break;

    case PT_NAME:
      /* only allow attribute names */
      info->is_constant_expression = false;
      if (node->info.name.meta_class != PT_META_ATTR && node->info.name.meta_class != PT_NORMAL)
	{
	  /* valid expression, nothing to do */
	  info->is_valid_expr = false;
	}
      else if (PT_IS_LTZ_TYPE (node->type_enum))
	{
	  PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NO_LTZ_IN_FUNCTION_FILTER_INDEX);
	  info->is_valid_expr = false;
	}
      else if (info->has_keys_in_expression == false)
	{
	  PT_NODE *attr = NULL, *p_nam = NULL;
	  int i;
	  i = 0;
	  for (attr = info->atts; attr != NULL; attr = attr->next, i++)
	    {
	      if (attr->node_type == PT_SORT_SPEC)
		{
		  p_nam = attr->info.sort_spec.expr;
		}
	      else if (attr->node_type == PT_ATTR_DEF)
		{
		  p_nam = attr->info.attr_def.attr_name;
		}

	      if (p_nam == NULL || p_nam->node_type != PT_NAME)
		{
		  continue;	/* give up */
		}

	      if ((pt_str_compare (p_nam->info.name.original, node->info.name.original, CASE_INSENSITIVE) == 0)
		  && (info->is_null_atts[i] == 0))
		{
		  info->has_keys_in_expression = true;
		  break;
		}
	    }
	}
      break;

    case PT_VALUE:
      if (info->depth == 0)
	{
	  if (node->info.value.db_value_is_initialized && DB_VALUE_TYPE (&node->info.value.db_value) == DB_TYPE_INTEGER)
	    {
	      if (db_get_int (&node->info.value.db_value) == 0)
		{
		  info->is_valid_expr = false;
		}
	    }
	}
      break;
    case PT_DATA_TYPE:
      /* valid expression, nothing to do */
      break;

    default:
      info->is_valid_expr = false;
      break;
    }

  if (info->is_valid_expr == false)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * pt_get_assignments () - get assignment list for INSERT/UPDATE/MERGE
 *			   statements
 * return   : assignment list or NULL
 * node (in): statement node
 */
static PT_NODE *
pt_get_assignments (PT_NODE * node, bool * dblinked)
{
  PT_NODE *spec, *assignment;

  *dblinked = false;

  if (node == NULL)
    {
      return NULL;
    }

  switch (node->node_type)
    {
    case PT_UPDATE:
      spec = node->info.update.spec;
      assignment = node->info.update.assignment;
      break;
    case PT_MERGE:
      spec = node->info.merge.into;
      assignment = node->info.merge.update.assignment;
      break;
    case PT_INSERT:
      spec = node->info.insert.spec;
      assignment = node->info.insert.odku_assignments;
      break;
    default:
      return NULL;
    }

  if (spec && spec->info.spec.remote_server_name)
    {
      *dblinked = true;
    }

  return assignment;
}

/*
 * pt_check_odku_assignments () - check ON DUPLICATE KEY assignments of an
 *				  INSERT statement
 * return : node
 * parser (in) : parser context
 * insert (in) : insert statement
 *
 * Note: this function performs the following validations:
 *    - there are no double assignments
 *    - assignments are only performed to columns belonging to the insert spec
 *    - only instance attributes are updated
 */
PT_NODE *
pt_check_odku_assignments (PARSER_CONTEXT * parser, PT_NODE * insert)
{
  PT_NODE *assignment, *spec, *lhs;
  if (insert == NULL || insert->node_type != PT_INSERT)
    {
      return insert;
    }

  if (insert->info.insert.odku_assignments == NULL)
    {
      return insert;
    }

  pt_no_double_updates (parser, insert);
  if (pt_has_error (parser))
    {
      return NULL;
    }
  pt_check_assignments (parser, insert);
  if (pt_has_error (parser))
    {
      return NULL;
    }

  spec = insert->info.insert.spec;
  for (assignment = insert->info.insert.odku_assignments; assignment != NULL; assignment = assignment->next)
    {
      if (assignment->node_type != PT_EXPR || assignment->info.expr.op != PT_ASSIGN)
	{
	  assert (false);
	  PT_INTERNAL_ERROR (parser, "semantic");
	  return NULL;
	}
      lhs = assignment->info.expr.arg1;
      if (lhs == NULL || lhs->node_type != PT_NAME)
	{
	  assert (false);
	  PT_INTERNAL_ERROR (parser, "semantic");
	  return NULL;
	}
      pt_mark_direct_internal_lob_source (parser, lhs->type_enum, assignment->info.expr.arg2);
      if (lhs->info.name.spec_id != spec->info.spec.id)
	{
	  PT_ERRORm (parser, lhs, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ILLEGAL_LHS);
	  return NULL;
	}
    }
  return insert;
}

/*
 * pt_check_vacuum () - Check VACUUM statement.
 *
 * return      : Void.
 * parser (in) : Parser context.
 * node (in)   : VACUUM parse tree node.
 */
static void
pt_check_vacuum (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_FLAT_SPEC_INFO info;

  assert (parser != NULL);
  if (!PT_IS_VACUUM_NODE (node))
    {
      /* Not the scope of this function */
      return;
    }

  info.spec_parent = NULL;
  info.for_update = false;
  /* Replace each Entity Spec with an Equivalent flat list */
  parser_walk_tree (parser, node, pt_flat_spec_pre, &info, pt_continue_walk, NULL);
}

/*
 * pt_get_select_list_coll_compat () - scans a UNION parse tree and retains
 *				       for each column with collation the node
 *				       (and its compatibility info) having the
 *				       least (collation) coercible level
 *
 *   return:  compatibility status
 *   parser(in): the parser context
 *   query(in): query node
 *   cinfo(in/out): compatibility info array structure
 *   num_cinfo(in): number of elements in cinfo
 */
static PT_UNION_COMPATIBLE
pt_get_select_list_coll_compat (PARSER_CONTEXT * parser, PT_NODE * query, SEMAN_COMPATIBLE_INFO * cinfo, int num_cinfo)
{
  PT_NODE *attrs, *att;
  int i;
  PT_UNION_COMPATIBLE status = PT_UNION_COMP, status2;

  assert (query != NULL);

  switch (query->node_type)
    {
    case PT_SELECT:

      attrs = pt_get_select_list (parser, query);

      for (att = attrs, i = 0; i < num_cinfo && att != NULL; ++i, att = att->next)
	{
	  SEMAN_COMPATIBLE_INFO cinfo_att;

	  if (!PT_HAS_COLLATION (att->type_enum))
	    {
	      continue;
	    }

	  pt_get_compatible_info_from_node (att, &cinfo_att);

	  if (cinfo[i].type_enum == PT_TYPE_NONE)
	    {
	      /* first query, init this column */
	      memcpy (&(cinfo[i]), &cinfo_att, sizeof (cinfo_att));
	    }
	  else if (cinfo_att.coll_infer.coerc_level < cinfo[i].coll_infer.coerc_level)
	    {
	      assert (PT_HAS_COLLATION (cinfo[i].type_enum));

	      memcpy (&(cinfo[i].coll_infer), &(cinfo_att.coll_infer), sizeof (cinfo_att.coll_infer));
	      cinfo[i].ref_att = att;
	      status = PT_UNION_INCOMP;
	    }
	  else if (cinfo_att.coll_infer.coll_id != cinfo[i].coll_infer.coll_id)
	    {
	      status = PT_UNION_INCOMP;
	    }
	}
      break;
    case PT_UNION:
    case PT_INTERSECTION:
    case PT_DIFFERENCE:
      status = pt_get_select_list_coll_compat (parser, query->info.query.q.union_.arg1, cinfo, num_cinfo);

      if (status != PT_UNION_COMP && status != PT_UNION_INCOMP)
	{
	  break;
	}

      status2 = pt_get_select_list_coll_compat (parser, query->info.query.q.union_.arg2, cinfo, num_cinfo);
      if (status2 != PT_UNION_COMP)
	{
	  status = status2;
	}
      break;
    default:
      break;
    }

  return status;
}

/*
 * pt_apply_attr_list_collation () - casts each column of a select list, or of a row of a VALUES query, whose
 *				     collation differs from the one of the column in 'cinfo' array
 *
 *   return:  union compatibility status
 *   parser(in): the parser context
 *   query(in): the SELECT node that owns the list
 *   attrs(in/out): the head of the list, replaced when its first column gets a cast
 *   set_query_type(in): take the type of the query from the first column when it gets a cast
 *   cinfo(in): compatibility info array structure
 *   num_cinfo(in): number of elements in cinfo
 */
static PT_UNION_COMPATIBLE
pt_apply_attr_list_collation (PARSER_CONTEXT * parser, PT_NODE * query, PT_NODE ** attrs, bool set_query_type,
			      SEMAN_COMPATIBLE_INFO * cinfo, int num_cinfo)
{
  PT_NODE *att, *prev_att, *next_att, *new_att;
  int i;
  PT_UNION_COMPATIBLE status = PT_UNION_COMP;

  prev_att = NULL;
  next_att = NULL;

  for (att = *attrs, i = 0; i < num_cinfo && att != NULL; ++i, prev_att = att, att = next_att)
    {
      SEMAN_COMPATIBLE_INFO cinfo_att;

      next_att = att->next;

      if (!PT_HAS_COLLATION (att->type_enum))
	{
	  continue;
	}

      assert (PT_HAS_COLLATION (cinfo[i].type_enum));

      pt_get_compatible_info_from_node (att, &cinfo_att);

      if (cinfo_att.coll_infer.coll_id != cinfo[i].coll_infer.coll_id)
	{
	  bool new_cast_added = false;

	  if (pt_common_collation (&cinfo_att.coll_infer, &(cinfo[i].coll_infer), NULL, 2, false,
				   &cinfo_att.coll_infer.coll_id, &cinfo_att.coll_infer.codeset) != 0)
	    {
	      PT_ERRORmf2 (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNION_INCOMPATIBLE,
			   pt_short_print (parser, att), pt_short_print (parser, cinfo[i].ref_att));
	      return PT_UNION_INCOMP_CANNOT_FIX;
	    }

	  new_att = pt_make_cast_with_compatible_info (parser, att, next_att, &cinfo_att, &new_cast_added);
	  if (new_att == NULL)
	    {
	      PT_ERRORmf2 (parser, att, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNION_INCOMPATIBLE,
			   pt_short_print (parser, att), pt_short_print (parser, cinfo[i].ref_att));
	      return PT_UNION_INCOMP_CANNOT_FIX;
	    }

	  att = new_att;

	  if (new_cast_added)
	    {
	      if (prev_att == NULL)
		{
		  *attrs = att;
		  if (set_query_type)
		    {
		      query->type_enum = att->type_enum;
		      if (query->data_type)
			{
			  parser_free_tree (parser, query->data_type);
			}

		      query->data_type = parser_copy_tree_list (parser, att->data_type);
		    }
		}
	      else
		{
		  prev_att->next = att;
		}
	    }

	  status = PT_UNION_INCOMP;
	}
    }

  return status;
}

/*
 * pt_apply_union_select_list_collation () - scans a UNION parse tree and
 *		sets for each node with collation the collation corresponding
 *		of the column in 'cinfo' array
 *
 *   return:  union compatibility status
 *   parser(in): the parser context
 *   query(in): query node
 *   cinfo(in): compatibility info array structure
 *   num_cinfo(in): number of elements in cinfo
 */
static PT_UNION_COMPATIBLE
pt_apply_union_select_list_collation (PARSER_CONTEXT * parser, PT_NODE * query, SEMAN_COMPATIBLE_INFO * cinfo,
				      int num_cinfo)
{
  PT_NODE *row;
  PT_UNION_COMPATIBLE status = PT_UNION_COMP, status2;

  assert (query != NULL);

  switch (query->node_type)
    {
    case PT_SELECT:
      if (PT_IS_VALUE_QUERY (query))
	{
	  /* the select list of a VALUES query is its list of rows (pt_get_select_list () returns the values of the
	   * first one): each row takes the collations */
	  for (row = query->info.query.q.select.list; row != NULL; row = row->next)
	    {
	      status2 = pt_apply_attr_list_collation (parser, query, &row->info.node_list.list,
						      row == query->info.query.q.select.list, cinfo, num_cinfo);
	      if (status2 != PT_UNION_COMP && status2 != PT_UNION_INCOMP)
		{
		  return status2;
		}

	      if (status2 != PT_UNION_COMP)
		{
		  status = status2;
		}
	    }
	}
      else
	{
	  status = pt_apply_attr_list_collation (parser, query, &query->info.query.q.select.list, true, cinfo,
						 num_cinfo);
	}
      break;
    case PT_UNION:
    case PT_INTERSECTION:
    case PT_DIFFERENCE:
      status = pt_apply_union_select_list_collation (parser, query->info.query.q.union_.arg1, cinfo, num_cinfo);
      if (status != PT_UNION_COMP && status != PT_UNION_INCOMP)
	{
	  return status;
	}

      status2 = pt_apply_union_select_list_collation (parser, query->info.query.q.union_.arg2, cinfo, num_cinfo);

      if (status2 != PT_UNION_COMP && status2 != PT_UNION_INCOMP)
	{
	  return status;
	}

      if (status2 != PT_UNION_COMP)
	{
	  status = status2;
	}

      if (status == PT_UNION_INCOMP)
	{
	  if (query->data_type != NULL)
	    {
	      parser_free_tree (parser, query->data_type);
	    }

	  query->data_type = parser_copy_tree (parser, query->info.query.q.union_.arg1->data_type);
	}
      break;
    default:
      break;
    }

  return status;
}

/*
 * pt_mark_union_leaf_nodes () - walking function for setting for each UNION
 *				 DIFFERENCE/INTERSECTION query if it is a root
 *				 of a leaf node, and for each of its operands
 *				 that it is one.
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in/out):
 *
 * Note: the semantic check types an operand before it reaches the set operation (pt_semantic_check_local ()): an
 *	 operand is marked to stay a query here, ahead of the check, so that one that returns no row is left to the
 *	 set operation to fold (pt_eval_type ()).
 */
static PT_NODE *
pt_mark_union_leaf_nodes (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (PT_IS_UNION (node) || PT_IS_INTERSECTION (node) || PT_IS_DIFFERENCE (node))
    {
      PT_NODE *arg;

      arg = node->info.query.q.union_.arg1;
      if (PT_IS_UNION (arg) || PT_IS_INTERSECTION (arg) || PT_IS_DIFFERENCE (arg))
	{
	  arg->info.query.q.union_.is_leaf_node = 1;
	}
      if (arg != NULL && PT_IS_QUERY_NODE_TYPE (arg->node_type))
	{
	  arg->info.query.flag.stays_query = 1;
	}

      arg = node->info.query.q.union_.arg2;
      if (PT_IS_UNION (arg) || PT_IS_INTERSECTION (arg) || PT_IS_DIFFERENCE (arg))
	{
	  arg->info.query.q.union_.is_leaf_node = 1;
	}
      if (arg != NULL && PT_IS_QUERY_NODE_TYPE (arg->node_type))
	{
	  arg->info.query.flag.stays_query = 1;
	}
    }

  return node;
}

/*
 * pt_find_number_and_column () - find a number function and a value of the row it numbers in a condition
 *   return: node
 *   parser(in):
 *   node(in):
 *   arg(in/out): PT_NUMBER_TERM_INFO
 *   continue_walk(out):
 *
 * Note: a column of an outer query and a subquery that reads only outer queries are constant while the block runs, so
 *	 they are no value of the row. LEVEL and the other values of a hierarchical query change with the row as a column
 *	 does; they are looked for beside ROWNUM only.
 */
static PT_NODE *
pt_find_number_and_column (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NUMBER_TERM_INFO *info = (PT_NUMBER_TERM_INFO *) arg;

  if (PT_IS_QUERY (node))
    {
      info->has_column |= (node->info.query.correlation_level == 1);
      /* a number function in the subquery numbers the rows of the subquery */
      *continue_walk = PT_LIST_WALK;
    }
  else if (node->node_type == PT_NAME || node->node_type == PT_DOT_)
    {
      PT_NODE *name = pt_get_end_path_node (node);

      info->has_column |= (pt_is_attr (name) && name->info.name.spec_id != 0 && name->info.name.correlation_level == 0);
      *continue_walk = PT_LIST_WALK;
    }
  else if (info->is_orderby_for ? PT_IS_ORDERBYNUM (node) : PT_IS_INSTNUM (node))
    {
      info->has_number = true;
    }
  else if (!info->is_orderby_for && PT_IS_EXPR_NODE (node) && PT_REQUIRES_HIERARCHICAL_QUERY (node->info.expr.op))
    {
      info->has_column = true;
    }

  if (info->has_number && info->has_column)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * pt_term_has_number_and_column () - does one term hold a number function and a value of the row it numbers?
 *   return: true if it does; the terms it links with next are not searched
 *   parser(in):
 *   term(in):
 *   is_orderby_for(in): look for ORDERBY_NUM (), not for ROWNUM and INST_NUM ()
 */
bool
pt_term_has_number_and_column (PARSER_CONTEXT * parser, PT_NODE * term, bool is_orderby_for)
{
  PT_NUMBER_TERM_INFO info = { is_orderby_for, false, false };
  PT_NODE *next = term->next;

  term->next = NULL;
  (void) parser_walk_tree (parser, term, pt_find_number_and_column, &info, NULL, NULL);
  term->next = next;

  return info.has_number && info.has_column;
}

/*
 * pt_check_number_terms () - refuse each term of a condition that holds a number function and a value of the row
 *   return: void
 *   parser(in):
 *   cond(in): search condition of a block, or its ORDER BY ... FOR condition
 *   is_orderby_for(in): true for ORDER BY ... FOR
 *
 * Note: a FOR term is evaluated after the sort, where a column is the one of the last row scanned. The grammar refuses
 *	 only the mixes it sees in the operands of an expression (pt_orderbynum_compatibility ()), not one in the
 *	 arguments of a function, in the condition of CASE, DECODE and IF, or with a correlated subquery.
 *	 A term of WHERE is checked for a block with an analytic function only (pt_check_number_with_column ()).
 */
static void
pt_check_number_terms (PARSER_CONTEXT * parser, PT_NODE * cond, bool is_orderby_for)
{
  PT_NODE *term;

  for (term = cond; term != NULL; term = term->next)
    {
      if (PT_IS_EXPR_NODE_WITH_OPERATOR (term, PT_AND))
	{
	  pt_check_number_terms (parser, term->info.expr.arg1, is_orderby_for);
	  pt_check_number_terms (parser, term->info.expr.arg2, is_orderby_for);
	  continue;
	}

      if (pt_term_has_number_and_column (parser, term, is_orderby_for))
	{
	  if (is_orderby_for)
	    {
	      PT_ERRORmf2 (parser, term, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INSTNUM_COMPATIBILITY_ERR,
			   "ORDERBY_NUM()", "ORDERBY_NUM()");
	    }
	  else
	    {
	      PT_ERRORm (parser, term, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INSTNUM_COLUMN_WITH_ANALYTIC_ERR);
	    }
	}
    }
}

/*
 * pt_permit_number_pre () - let the numbers of a search condition stand beside columns and subqueries
 *   return: node
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(out):
 *
 * Note: pt_instnum_compatibility () marks a number that is an operand beside one, in every clause, and
 *	 pt_semantic_check_local () refuses the marked ones. The mark stays in the select list and in ORDER BY ... FOR.
 */
static PT_NODE *
pt_permit_number_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (PT_IS_QUERY (node))
    {
      /* its own conditions are checked when the walk of the statement reaches it */
      *continue_walk = PT_LIST_WALK;
    }
  else if (PT_IS_INSTNUM (node))
    {
      PT_EXPR_INFO_CLEAR_FLAG (node, PT_EXPR_INFO_INSTNUM_NC);
    }

  return node;
}

/*
 * pt_check_number_with_column () - check the number functions in the conditions of each block of a statement
 *   return: node
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 *
 * Note: a term of WHERE with a number is evaluated on the joined row, once the row has its number, so it may read columns
 *	 too. In a block with an analytic function it is evaluated after the last sort of the functions, where the columns
 *	 of the row are gone, also when only ORDER BY has the function: pt_check_order_by () adds it to the select list
 *	 later, but not for a view that is created. With an aggregate too, mq_translate_select () moves WHERE into a
 *	 derived table without the functions, so the term is evaluated there on the row. GROUPBY_NUM () is not checked,
 *	 HAVING evaluates it with the columns of its group.
 */
static PT_NODE *
pt_check_number_with_column (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  switch (node->node_type)
    {
    case PT_SELECT:
      (void) parser_walk_tree (parser, node->info.query.q.select.where, pt_permit_number_pre, NULL, NULL, NULL);
      if ((pt_has_analytic (parser, node) || pt_has_analytic (parser, node->info.query.order_by))
	  && !pt_has_aggregate (parser, node))
	{
	  pt_check_number_terms (parser, node->info.query.q.select.where, false);
	}
      pt_check_number_terms (parser, node->info.query.orderby_for, true);
      break;

    case PT_DELETE:
      (void) parser_walk_tree (parser, node->info.delete_.search_cond, pt_permit_number_pre, NULL, NULL, NULL);
      break;

    case PT_UPDATE:
      (void) parser_walk_tree (parser, node->info.update.search_cond, pt_permit_number_pre, NULL, NULL, NULL);
      if (pt_has_analytic (parser, node))
	{
	  /* in SET or ORDER BY: both become columns of the select that finds the rows (pt_to_upd_del_query ()) */
	  pt_check_number_terms (parser, node->info.update.search_cond, false);
	}
      pt_check_number_terms (parser, node->info.update.orderby_for, true);
      break;

    case PT_MERGE:
      (void) parser_walk_tree (parser, node->info.merge.update.search_cond, pt_permit_number_pre, NULL, NULL, NULL);
      (void) parser_walk_tree (parser, node->info.merge.insert.search_cond, pt_permit_number_pre, NULL, NULL, NULL);
      break;

    default:
      break;
    }

  return node;
}

/*
 * pt_check_where () -  do semantic checks on a node's where clause
 *   return:
 *   parser(in): the parser context
 *   node(in): the node to check
 */
static PT_NODE *
pt_check_where (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *function = NULL;

  /* check if exists aggregate/analytic functions in where clause */
  function = pt_find_aggregate_analytic_in_where (parser, node);
  if (function != NULL)
    {
      if (pt_is_aggregate_function (parser, function))
	{
	  PT_ERRORm (parser, function, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_AGGREGATE);
	}
      else
	{
	  PT_ERRORm (parser, function, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NESTED_ANALYTIC_FUNCTIONS);
	}
    }

  (void) parser_walk_tree (parser, node, pt_check_number_with_column, NULL, NULL, NULL);

  return node;
}

/*
 * pt_check_range_partition_strict_increasing () -
 *   return: NO_ERROR or error code
 *   parser(in): the parser context
 *   stmt(in): the top statement
 *   part(in): current partition
 *   part_next(in): the next partition
 *   column_dt(in): data type
 *
 */
static int
pt_check_range_partition_strict_increasing (PARSER_CONTEXT * parser, PT_NODE * stmt, PT_NODE * part,
					    PT_NODE * part_next, PT_NODE * column_dt)
{
  int error = NO_ERROR;
  PT_NODE *pt_val1 = NULL, *pt_val2 = NULL;
  DB_VALUE *db_val1 = NULL, *db_val2 = NULL;
  DB_VALUE null_val;
  DB_VALUE_COMPARE_RESULT compare_result;

  assert (parser != NULL && stmt != NULL && part != NULL && part->node_type == PT_PARTS);
  assert (part_next == NULL || part_next->node_type == PT_PARTS);
  assert (column_dt == NULL || column_dt->node_type == PT_DATA_TYPE);

  /* make sure value1 is the same type described by column_dt */
  pt_val1 = part->info.parts.values;
  assert (pt_val1 == NULL || column_dt == NULL
	  || (pt_val1->type_enum == column_dt->type_enum
	      && (!PT_IS_STRING_TYPE (pt_val1->type_enum)
		  || (pt_val1->data_type == NULL
		      || (pt_val1->data_type->info.data_type.collation_id ==
			  column_dt->info.data_type.collation_id)))));

  db_make_null (&null_val);

  /* next value */
  if (part_next != NULL)
    {
      /* the first value */
      db_val1 = pt_value_to_db (parser, pt_val1);
      if (db_val1 == NULL)
	{
	  if (pt_has_error (parser))
	    {
	      error = MSGCAT_SEMANTIC_PARTITION_RANGE_INVALID;

	      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, error, part->info.parts.name->info.name.original);

	      goto end;
	    }

	  db_val1 = &null_val;
	}

      pt_val2 = part_next->info.parts.values;

      /* if column_dt is not null, do the cast if needed */
      if (pt_val2 != NULL && column_dt != NULL)
	{
	  error = pt_coerce_partition_value_with_data_type (parser, pt_val2, column_dt);

	  if (error != NO_ERROR)
	    {
	      error = MSGCAT_SEMANTIC_CONSTANT_TYPE_MISMATCH;

	      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, error,
			  part_next->info.parts.name->info.name.original);

	      goto end;
	    }
	}

      db_val2 = pt_value_to_db (parser, pt_val2);
      if (db_val2 == NULL)
	{
	  if (pt_has_error (parser))
	    {
	      error = MSGCAT_SEMANTIC_PARTITION_RANGE_INVALID;

	      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, error,
			  part_next->info.parts.name->info.name.original);

	      goto end;
	    }

	  db_val2 = &null_val;
	}

      /* check the strict increasing */
      if (DB_IS_NULL (db_val1))
	{
	  /* this is an error */
	  error = MSGCAT_SEMANTIC_PARTITION_RANGE_ERROR;

	  PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, error, part);

	  goto end;
	}
      else if (!DB_IS_NULL (db_val2))
	{
	  compare_result = (DB_VALUE_COMPARE_RESULT) db_value_compare (db_val1, db_val2);
	  if (compare_result != DB_LT)
	    {
	      /* this is an error */
	      error = MSGCAT_SEMANTIC_PARTITION_RANGE_ERROR;

	      PT_ERRORmf (parser, stmt, MSGCAT_SET_PARSER_SEMANTIC, error, part_next);

	      goto end;
	    }
	}
    }

end:

  return error;
}

/*
 * pt_coerce_partition_value_with_data_type () - do the cast
 *   return: NO_ERROR or error code
 *   parser(in):
 *   value(in):
 *   data_type(in):
 *
 */
static int
pt_coerce_partition_value_with_data_type (PARSER_CONTEXT * parser, PT_NODE * value, PT_NODE * data_type)
{
  int error = NO_ERROR;

  assert (value != NULL && data_type != NULL && data_type->node_type == PT_DATA_TYPE);

  if (value->type_enum != data_type->type_enum
      || (PT_IS_STRING_TYPE (value->type_enum) && value->data_type != NULL
	  && value->data_type->info.data_type.collation_id != data_type->info.data_type.collation_id))
    {
      error = pt_coerce_value (parser, value, value, data_type->type_enum, data_type);
    }

  return error;
}

/*
 * pt_try_remove_order_by - verify and remove order_by clause after it has been decided it is unnecessary
 *  return: void
 *  parser(in): Parser context
 *  query(in/out): Processed query
 */
void
pt_try_remove_order_by (PARSER_CONTEXT * parser, PT_NODE * query)
{
  PT_NODE *col, *next;

  assert (PT_IS_QUERY_NODE_TYPE (query->node_type));

  if (query->info.query.order_by == NULL || query->info.query.orderby_for != NULL || query->info.query.limit != NULL)
    {
      /* order_by can not be removed when query has orderby_for or limit */
      return;
    }

  if (query->node_type == PT_SELECT && query->flag.do_not_replace_orderby && pt_is_single_tuple (parser, query))
    {
      /* a view definition is stored as it is written: an ORDERBY_NUM () in an expression needs the clause, and an
       * aggregate function can be only there (pt_check_order_by ()) */
      return;
    }

  /* if select list has orderby_num(), can not remove ORDER BY clause for example:
   * (i, j) = (select i, orderby_num() from t order by i)
   */
  for (col = pt_get_select_list (parser, query); col; col = col->next)
    {
      if (col->node_type == PT_EXPR && col->info.expr.op == PT_ORDERBY_NUM)
	{
	  break;		/* can not remove ORDER BY clause */
	}
    }

  if (!col)
    {
      /* no column is ORDERBY_NUM, order_by can be removed */
      parser_free_tree (parser, query->info.query.order_by);
      query->info.query.order_by = NULL;
      query->info.query.flag.order_siblings = 0;

      for (col = pt_get_select_list (parser, query); col && col->next; col = next)
	{
	  next = col->next;
	  if (next->flag.is_hidden_column)
	    {
	      parser_free_tree (parser, next);
	      col->next = NULL;
	      break;
	    }
	}
    }
}


/*
 * pt_try_set_subquery_distinct - remove an unnecessary order_by and mark the query DISTINCT if that keeps its values
 *  return: true if the query is DISTINCT afterwards, false if it could not be marked DISTINCT
 *  parser(in): Parser context
 *  query(in/out): Processed query
 *
 * Note: Only for a caller that needs the set of values, such as a range predicate.
 *       DISTINCT is not set where rows are counted after it. An ORDER BY that stays is kept for ORDERBY_NUM ()
 *       or a row cut. An orderby_for predicate and a LIMIT not yet rewritten cut rows after it.
 *       EXCEPT ALL would become EXCEPT, so DISTINCT is not set either.
 *       A false return sets no DISTINCT. The caller does not rely on the query being DISTINCT,
 *       or removes duplicates outside the query. A range predicate does not rely on it,
 *       and its join rewrite in qo_rewrite_subqueries () removes the duplicates outside.
 *       Called before pt_eval_type_pre () rewrites the LIMIT of a SELECT, it leaves that SELECT without DISTINCT.
 */
bool
pt_try_set_subquery_distinct (PARSER_CONTEXT * parser, PT_NODE * query)
{
  assert (PT_IS_QUERY_NODE_TYPE (query->node_type));

  pt_try_remove_order_by (parser, query);

  if (query->info.query.all_distinct == PT_DISTINCT)
    {
      return true;
    }

  if (query->info.query.order_by != NULL || query->info.query.orderby_for != NULL
      || (query->info.query.limit != NULL && query->info.query.flag.rewrite_limit)
      || (query->node_type == PT_DIFFERENCE && query->info.query.all_distinct == PT_ALL))
    {
      return false;
    }

  query->info.query.all_distinct = PT_DISTINCT;
  return true;
}


/*
 * pt_mark_set_operations_stay_queries () - mark the set operations and SELECTs a query is made of, to fold into an
 *					     empty operand instead of a value
 *   return: void
 *   node(in): the query, or one of its operands
 *
 * Note: called for the statement when it is compiled (db_compile_statement_local (), CBRD-28385), for the statement
 *	 of a trigger action (pt_compile_trigger_stmt (), CBRD-29057) and again on the copy that is typed with its
 *	 bound values (db_execute_and_keep_statement_local ()): a statement left as a value is not a query, and
 *	 nothing executes it. It does not go into a SELECT, so the set operations of its subqueries
 *	 and derived tables are not marked; neither are those of a view (pt_mark_view_query_stay_queries ()).
 *
 * Note: the operands of the statement's set operations are PT_IS_UNION_QUERY (mq_set_union_query ()), so typing does
 *	 not fold a SELECT operand into a value. It folds a set operation whose operands are all empty, which would
 *	 then leave the set operation above it without a query to fold into.
 */
void
pt_mark_set_operations_stay_queries (PT_NODE * node)
{
  while (PT_IS_UNION (node) || PT_IS_DIFFERENCE (node) || PT_IS_INTERSECTION (node))
    {
      node->info.query.flag.stays_query = 1;
      pt_mark_set_operations_stay_queries (node->info.query.q.union_.arg2);
      node = node->info.query.q.union_.arg1;
    }

  /* A SELECT in parentheses is typed as a subquery, which folds into a value when its WHERE turns out false only
   * after its CTE is folded (pt_eval_type ()): the statement, or the operand its set operation folds into, would be
   * left without a query. */
  if (node != NULL && node->node_type == PT_SELECT)
    {
      node->info.query.flag.stays_query = 1;
    }
}

/*
 * pt_mark_view_query_stay_queries () - mark the query of a view to fold into an empty operand instead of a value
 *   return: void
 *   parser(in): parser context
 *   query(in): the query of CREATE VIEW or ALTER VIEW, or the query spec of a view that a statement reads
 *
 * Note: a view takes its columns from its query, and a statement that reads the view types the query again from the
 *	 text the view keeps (mq_translate_subqueries ()): a set operation of empty operands, as over a CTE whose WHERE
 *	 is false, folded into a value there and left the view no query (CBRD-28385). Marked when the view is made and
 *	 when it is read, it stays a query that returns no row. The queries of its derived tables and CTEs fold as in
 *	 any statement: a view prints such a folded query in its place, not "(null)" (pt_print_false_query (),
 *	 CBRD-28222).
 */
void
pt_mark_view_query_stay_queries (PARSER_CONTEXT * parser, PT_NODE * query)
{
  if (!PT_IS_QUERY (query))
    {
      return;
    }

  pt_mark_set_operations_stay_queries (query);
}

/*
 * pt_mark_statement_stay_queries () - mark the queries of a statement that stay queries: the statement itself, or the
 *				       query it takes its rows or columns from
 *   return: void
 *   parser(in): parser context
 *   statement(in): the statement, or the statement a trigger action executes
 *
 * Note: INSERT ... SELECT (and REPLACE) takes its rows from its query, and CREATE TABLE ... AS SELECT, CREATE VIEW and
 *	 ALTER VIEW (AS, ADD QUERY, CHANGE QUERY) take their columns from theirs. A set operation there whose operands
 *	 are all empty from constant conditions folded into a value, which has no column: the INSERT failed on the
 *	 number of its columns, CREATE TABLE with no error message and the view with an internal error (CBRD-28385).
 *	 Marked, it folds into one of its empty operands, as a SELECT with a false WHERE stays a query there. A view
 *	 marks its query when it is read as well (pt_mark_view_query_stay_queries ()), and a trigger marks the INSERT
 *	 of its action when the action is compiled (pt_compile_trigger_stmt (), CBRD-29057).
 */
void
pt_mark_statement_stay_queries (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  PT_NODE *query;

  if (statement == NULL)
    {
      return;
    }

  switch (statement->node_type)
    {
    case PT_INSERT:
      if (statement->info.insert.value_clauses != NULL
	  && statement->info.insert.value_clauses->info.node_list.list_type == PT_IS_SUBQUERY)
	{
	  pt_mark_set_operations_stay_queries (statement->info.insert.value_clauses->info.node_list.list);
	}
      break;

    case PT_CREATE_ENTITY:
      pt_mark_set_operations_stay_queries (statement->info.create_entity.create_select);
      for (query = statement->info.create_entity.as_query_list; query != NULL; query = query->next)
	{
	  if (statement->info.create_entity.entity_type == PT_VCLASS)
	    {
	      pt_mark_view_query_stay_queries (parser, query);
	    }
	  else
	    {
	      pt_mark_set_operations_stay_queries (query);
	    }
	}
      break;

    case PT_ALTER:
      if (statement->info.alter.code == PT_RESET_QUERY || statement->info.alter.code == PT_ADD_QUERY
	  || statement->info.alter.code == PT_MODIFY_QUERY)
	{
	  for (query = statement->info.alter.alter_clause.query.query; query != NULL; query = query->next)
	    {
	      pt_mark_view_query_stay_queries (parser, query);
	    }
	}
      break;

    default:
      pt_mark_set_operations_stay_queries (statement);
      break;
    }
}

/*
 * pt_check_union_is_foldable - decide if union can be folded
 *
 *  return : union foldability
 *  parser(in) : Parser context.
 *  union_node(in) : Union node.
 */
STATEMENT_SET_FOLD
pt_check_union_is_foldable (PARSER_CONTEXT * parser, PT_NODE * union_node)
{
  PT_NODE *arg1, *arg2;
  bool arg1_is_null, arg2_is_null;
  STATEMENT_SET_FOLD fold_as;

  assert (union_node->node_type == PT_UNION || union_node->node_type == PT_INTERSECTION
	  || union_node->node_type == PT_DIFFERENCE || union_node->node_type == PT_CTE);

  if (union_node->node_type == PT_CTE)
    {
      /* A CTE is a union between the non_recursive and recursive parts */
      return STATEMENT_SET_FOLD_NOTHING;
    }

  arg1 = union_node->info.query.q.union_.arg1;
  arg2 = union_node->info.query.q.union_.arg2;

  arg1_is_null = pt_false_where (parser, arg1);
  arg2_is_null = pt_false_where (parser, arg2);

  if (!arg1_is_null && !arg2_is_null)
    {
      /* nothing to fold at this moment. */
      fold_as = STATEMENT_SET_FOLD_NOTHING;
    }
  else if (arg1_is_null && arg2_is_null)
    {
      /* fold the entire node as null */
      fold_as = STATEMENT_SET_FOLD_AS_NULL;
    }
  else if (arg1_is_null && !arg2_is_null)
    {
      if (union_node->node_type == PT_UNION)
	{
	  fold_as = STATEMENT_SET_FOLD_AS_ARG2;
	}
      else
	{
	  fold_as = STATEMENT_SET_FOLD_AS_NULL;
	}
    }
  else
    {
      assert (!arg1_is_null && arg2_is_null);

      if (union_node->node_type == PT_UNION || union_node->node_type == PT_DIFFERENCE)
	{
	  fold_as = STATEMENT_SET_FOLD_AS_ARG1;
	}
      else
	{
	  assert (union_node->node_type == PT_INTERSECTION);
	  fold_as = STATEMENT_SET_FOLD_AS_NULL;
	}
    }

  if (fold_as == STATEMENT_SET_FOLD_AS_NULL && union_node->info.query.flag.stays_query)
    {
      /* A set operation of a statement, as compiled or typed again with its bound values, is not folded into a
       * value, which would leave nothing to execute (pt_mark_set_operations_stay_queries ()). It folds into an empty
       * operand instead, which returns no row; a SELECT with a false WHERE on top is not even sent to the server
       * (do_select_internal ()). Neither is one that is itself an operand of a set operation, which reads the
       * domains of its columns when it folds (pt_fold_union_collation ()). An operand already folded into a value
       * cannot take its place. */
      if (arg1_is_null && PT_IS_QUERY_NODE_TYPE (arg1->node_type))
	{
	  fold_as = STATEMENT_SET_FOLD_AS_ARG1;
	}
      else if (arg2_is_null && PT_IS_QUERY_NODE_TYPE (arg2->node_type))
	{
	  fold_as = STATEMENT_SET_FOLD_AS_ARG2;
	}
    }

  if (fold_as == STATEMENT_SET_FOLD_AS_ARG1 || fold_as == STATEMENT_SET_FOLD_AS_ARG2)
    {
      PT_NODE *active = (fold_as == STATEMENT_SET_FOLD_AS_ARG1 ? arg1 : arg2);
      PT_NODE *select_list;

      /* Clauses of the active node that those of the set operation cannot join make the node a derived table of the
       * active node (pt_fold_union ()), whose SELECT sees only the columns of the set operation: an ORDER BY key
       * outside them is left to the set operation, which reports it as when its empty operand is not constant
       * (pt_check_order_by ()). Beside the WITH clause of the set operation, an active node with INTO or FOR UPDATE
       * is not folded either, as before. */
      if (PT_IS_QUERY_NODE_TYPE (active->node_type) && pt_fold_union_needs_derived (parser, union_node, active))
	{
	  select_list = pt_set_operation_select_list (parser, union_node, arg1);
	  if (select_list == NULL)
	    {
	      select_list = pt_get_select_list (parser, active);
	    }

	  if (!pt_orderby_matches_select_list (parser, union_node->info.query.order_by, select_list, false))
	    {
	      /* A set operation left with an operand folded into a value can neither check the key against the select
	       * list of that operand (pt_check_order_by ()) nor run (mq_set_union_query ()): the key is reported here,
	       * as the set operation reports it when its empty operand is not constant. */
	      if (!PT_IS_QUERY_NODE_TYPE (arg1->node_type) || !PT_IS_QUERY_NODE_TYPE (arg2->node_type))
		{
		  PT_ERRORm (parser, union_node->info.query.order_by, MSGCAT_SET_PARSER_SEMANTIC,
			     MSGCAT_SEMANTIC_ORDERBY_IS_NOT_INT);
		}
	      fold_as = STATEMENT_SET_FOLD_NOTHING;
	    }
	  else if (union_node->info.query.with != NULL && active->info.query.with != NULL
		   && pt_folds_without_distinct (active))
	    {
	      fold_as = STATEMENT_SET_FOLD_NOTHING;
	    }
	}
    }

  return fold_as;
}

/*
 * pt_fold_union_needs_derived - whether the operand a set operation folds to keeps clauses that those of the set
 *				  operation cannot join in its block
 *
 *  return : true when both have a WITH clause, or the operand has LIMIT and the set operation ORDER BY or LIMIT, or both
 *	     have an ORDER BY and that of the operand is stored in a view definition (pt_check_order_by ())
 *  parser (in) :
 *  union_node (in) : the set operation
 *  active (in) : the operand it folds to
 */
static bool
pt_fold_union_needs_derived (PARSER_CONTEXT * parser, PT_NODE * union_node, PT_NODE * active)
{
  if (active->info.query.with != NULL && union_node->info.query.with != NULL)
    {
      return true;
    }

  if (active->node_type == PT_SELECT && active->flag.do_not_replace_orderby && active->info.query.order_by != NULL
      && union_node->info.query.order_by != NULL && pt_is_single_tuple (parser, active))
    {
      return true;
    }

  return ((active->info.query.limit != NULL || active->info.query.orderby_for != NULL)
	  && (union_node->info.query.limit != NULL || union_node->info.query.order_by != NULL));
}

/*
 * pt_folds_without_distinct - whether a set operation folds to this operand as before, without DISTINCT
 *
 *  return : true for an operand with INTO or FOR UPDATE
 *  query (in) : the operand
 *
 *  Note: only a statement that is a SELECT assigns its INTO (do_select_internal ()) or locks the rows it reads
 *	  (FOR UPDATE). The operand that takes the place of the set operation keeps them as it is, which a derived
 *	  table of it would not (mq_rewrite_query_as_derived ()): INTO takes one row, so DISTINCT changes only a result
 *	  INTO refuses, and FOR UPDATE refuses DISTINCT (pt_for_update_prepare_query ()).
 */
static bool
pt_folds_without_distinct (PT_NODE * query)
{
  return (query->info.query.into_list != NULL
	  || (query->node_type == PT_SELECT && PT_SELECT_INFO_IS_FLAGED (query, PT_SELECT_INFO_FOR_UPDATE)));
}

/*
 * pt_set_operation_select_list - the select list that names the columns of a set operation
 *
 *  return : the select list of the first SELECT down the first operands, to which pt_check_order_by () matches the
 *	     ORDER BY of the set operation; when that operand was folded into a value, the copy of it a set operation
 *	     on the way kept when its select list was asked for before (pt_get_select_list ()), or NULL
 *  parser (in) : Parser context.
 *  union_node (in) : the set operation
 *  first (in) : its first operand, which may be moved out of it already
 */
static PT_NODE *
pt_set_operation_select_list (PARSER_CONTEXT * parser, PT_NODE * union_node, PT_NODE * first)
{
  PT_NODE *arg = first, *kept = union_node->info.query.q.union_.select_list;

  while (PT_IS_UNION (arg) || PT_IS_DIFFERENCE (arg) || PT_IS_INTERSECTION (arg))
    {
      if (kept == NULL)
	{
	  kept = arg->info.query.q.union_.select_list;
	}
      arg = arg->info.query.q.union_.arg1;
    }

  if (arg != NULL && arg->node_type == PT_SELECT)
    {
      return pt_get_select_list (parser, arg);
    }

  return kept;
}

/*
 * pt_orderby_matches_select_list - whether every ORDER BY key of a set operation is a column of its result
 *
 *  return : true when each key is a position in the select list or matches one of its columns, as
 *	     pt_check_order_by () matches it
 *  parser (in) : Parser context.
 *  order_by (in/out) : the ORDER BY of the set operation
 *  select_list (in) : the select list naming the columns of the set operation (pt_set_operation_select_list ())
 *  to_positions (in) : when every key matches, replace each one with its position, which the SELECT from a derived
 *			table of the operand left can order by (pt_fold_union_as_derived ())
 *
 *  Note: no error is raised here; a set operation reports a key outside its select list (pt_check_order_by ()).
 */
static bool
pt_orderby_matches_select_list (PARSER_CONTEXT * parser, PT_NODE * order_by, PT_NODE * select_list, bool to_positions)
{
  PT_NODE *order, *key, *col, *pos;
  const char *key_str;
  int n, count;

  count = pt_length_of_select_list (select_list, EXCLUDE_HIDDEN_COLUMNS);

  for (order = order_by; order != NULL; order = order->next)
    {
      key = (order->node_type == PT_SORT_SPEC ? order->info.sort_spec.expr : NULL);
      if (key == NULL)
	{
	  return false;
	}

      if (key->node_type == PT_VALUE)
	{
	  if (key->type_enum != PT_TYPE_INTEGER || key->info.value.data_value.i < 1
	      || key->info.value.data_value.i > count)
	    {
	      return false;
	    }
	  continue;
	}

      key_str = ((key->node_type == PT_NAME || key->node_type == PT_DOT_) ? NULL : parser_print_tree (parser, key));
      for (col = select_list, n = 1; col != NULL && n <= count; col = col->next, n++)
	{
	  if (key->node_type == col->node_type)
	    {
	      if (key_str == NULL ? pt_check_path_eq (parser, key, col) == 0
		  : pt_str_compare_print (key_str, parser_print_tree (parser, col)) == 0)
		{
		  break;
		}
	    }
	  else if (pt_check_compatible_node_for_orderby (parser, key, col))
	    {
	      break;
	    }
	}

      if (col == NULL || n > count)
	{
	  return false;
	}

      order->info.sort_spec.pos_descr.pos_no = n;
    }

  if (!to_positions)
    {
      return true;
    }

  for (order = order_by; order != NULL; order = order->next)
    {
      key = order->info.sort_spec.expr;
      if (key->node_type == PT_VALUE)
	{
	  continue;
	}

      pos = parser_new_node (parser, PT_VALUE);
      if (pos == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  return false;
	}
      pos->type_enum = PT_TYPE_INTEGER;
      pos->info.value.data_value.i = order->info.sort_spec.pos_descr.pos_no;
      pt_value_to_db (parser, pos);
      parser_free_tree (parser, key);
      order->info.sort_spec.expr = pos;
    }

  return true;
}

/*
 * pt_fold_union_collation - the collations in which a set operation compares the columns of the operand it folds to
 *
 *  return : false when they cannot be told, true otherwise
 *  parser (in) : Parser context.
 *  active (in) : the operand the set operation folds to
 *  empty_list (in) : the select list of its empty operand, NULL when that operand was folded into a value
 *  explicit_only (in) : take from the empty operand only a collation it gives with a COLLATE (pt_fold_union ())
 *  cinfo (out) : allocated when a column of the active node takes the collation of the empty operand, NULL
 *		  otherwise; the caller applies it (pt_apply_union_select_list_collation ()) and frees it
 *  cinfo_cnt (out) : the number of its elements
 *
 *  Note: a set operation compares a column in the collation of its less coercible operand, which the semantic check
 *	  infers for a set operation it does not fold (pt_semantic_check_local ()). Two collations of the same
 *	  coercibility leave it undecided (pt_common_collation ()), and an operand already folded into a value has no
 *	  column left to tell it.
 */
static bool
pt_fold_union_collation (PARSER_CONTEXT * parser, PT_NODE * active, PT_NODE * empty_list, bool explicit_only,
			 SEMAN_COMPATIBLE_INFO ** cinfo, int *cinfo_cnt)
{
  PT_NODE *att1, *att2;
  SEMAN_COMPATIBLE_INFO info2;
  INTL_CODESET codeset;
  int cnt, i, coll_id;
  bool changed = false;

  *cinfo = NULL;
  *cinfo_cnt = 0;

  att1 = pt_get_select_list (parser, active);
  att2 = empty_list;
  cnt = pt_length_of_select_list (att1, EXCLUDE_HIDDEN_COLUMNS);
  if (cnt <= 0)
    {
      return true;
    }

  *cinfo = (SEMAN_COMPATIBLE_INFO *) malloc (cnt * sizeof (SEMAN_COMPATIBLE_INFO));
  if (*cinfo == NULL)
    {
      PT_ERRORm (parser, active, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return false;
    }

  for (i = 0; i < cnt && att1 != NULL; i++, att1 = att1->next, att2 = (att2 != NULL ? att2->next : NULL))
    {
      pt_get_compatible_info_from_node (att1, &(*cinfo)[i]);
      if (!PT_HAS_COLLATION (att1->type_enum))
	{
	  continue;
	}

      if (att2 == NULL)
	{
	  /* the empty operand was folded into a value, which no longer tells the collation of the column */
	  free_and_init (*cinfo);
	  return false;
	}

      if (!PT_HAS_COLLATION (att2->type_enum))
	{
	  continue;
	}

      pt_get_compatible_info_from_node (att2, &info2);
      if ((*cinfo)[i].coll_infer.coll_id == info2.coll_infer.coll_id)
	{
	  continue;
	}

      if (pt_common_collation (&(*cinfo)[i].coll_infer, &info2.coll_infer, NULL, 2, false, &coll_id, &codeset) != 0)
	{
	  if (pt_fold_union_is_kept_collate (att2))
	    {
	      /* a COLLATE the empty operand keeps from a set operation folded into it, against a COLLATE of the active
	       * node: the active node keeps its collation, as it did when the empty operand did not keep the COLLATE */
	      continue;
	    }

	  free_and_init (*cinfo);
	  return false;
	}

      if (coll_id != (*cinfo)[i].coll_infer.coll_id)
	{
	  if (explicit_only && info2.coll_infer.coerc_level != PT_COLLATION_NOT_COERC)
	    {
	      /* the active node keeps its own collation, as before */
	      continue;
	    }

	  (*cinfo)[i] = info2;
	  changed = true;
	}
    }

  if (!changed)
    {
      free_and_init (*cinfo);
      return true;
    }

  *cinfo_cnt = cnt;
  return true;
}

/*
 * pt_fold_union_keep_collate - keep as a COLLATE the collation that a column of an empty operand took from a COLLATE
 *				of the operand folded away
 *
 *  return : void
 *  active (in) : the empty SELECT that takes the place of the set operation, its collations applied
 *  cinfo (in) : the collations it took (pt_fold_union_collation ())
 *  cinfo_cnt (in) : the number of their elements
 *
 *  Note: a set operation above the node compares a column in the collation of its least coercible operand
 *	  (pt_get_select_list_coll_compat (), pt_fold_union_collation ()). The cast that gave the column its collation
 *	  takes the coercibility of the column under it (pt_get_collation_info ()), so without the COLLATE of the
 *	  operand folded away a column of that set operation of the same coercibility left it undecided, and the set
 *	  operation dropped its DISTINCT (CBRD-28385).
 */
static void
pt_fold_union_keep_collate (PT_NODE * active, SEMAN_COMPATIBLE_INFO * cinfo, int cinfo_cnt)
{
  PT_NODE *att;
  int i;

  if (active->node_type != PT_SELECT || PT_IS_VALUE_QUERY (active))
    {
      return;
    }

  for (att = active->info.query.q.select.list, i = 0; att != NULL && i < cinfo_cnt; att = att->next, i++)
    {
      /* a column that took the collation is a cast (pt_make_cast_with_compatible_info ()); one with a COLLATE of its
       * own did not take it */
      if (cinfo[i].coll_infer.coerc_level == PT_COLLATION_NOT_COERC && att->node_type == PT_EXPR
	  && att->info.expr.op == PT_CAST && !PT_HAS_COLLATION_MODIFIER (att) && PT_HAS_COLLATION (att->type_enum)
	  && att->data_type != NULL && att->data_type->info.data_type.collation_id == cinfo[i].coll_infer.coll_id)
	{
	  PT_SET_NODE_COLL_MODIFIER (att, cinfo[i].coll_infer.coll_id);
	}
    }
}

/*
 * pt_fold_union_is_kept_collate - whether a column of an empty operand is a COLLATE it keeps from a set operation
 *				   folded into it (pt_fold_union_keep_collate ())
 *
 *  return : true for such a column
 *  col (in) : a column of a select list
 *
 *  Note: the cast the set operation put on the column folds and has a COLLATE of no COLLATE modifier cast; a COLLATE
 *	  written in the statement is a COLLATE modifier cast (pt_set_collation_modifier ()), and a cast the semantic
 *	  check puts on a constant of another codeset has no COLLATE (pt_coerce_node_collation ()).
 */
static bool
pt_fold_union_is_kept_collate (PT_NODE * col)
{
  return (col->node_type == PT_EXPR && col->info.expr.op == PT_CAST && PT_HAS_COLLATION_MODIFIER (col)
	  && PT_EXPR_INFO_IS_FLAGED (col, PT_EXPR_INFO_CAST_SHOULD_FOLD)
	  && !PT_EXPR_INFO_IS_FLAGED (col, PT_EXPR_INFO_CAST_COLL_MODIFIER));
}

/*
 * pt_set_operation_column_name - the name a column of a select list gives a column of the result
 *
 *  return : the name, as pt_get_attr_list_of_derived_table () tells it, or NULL when the column tells none
 *  parser (in) : Parser context.
 *  col (in) : a column of a select list
 *  printed (out) : whether the name is the text of an expression, printed here; may be NULL
 */
static const char *
pt_set_operation_column_name (PARSER_CONTEXT * parser, PT_NODE * col, bool * printed)
{
  PT_NODE *name_att;
  PARSER_VARCHAR *text;
  unsigned int save_custom;

  if (printed != NULL)
    {
      *printed = false;
    }

  if (col->alias_print != NULL)
    {
      return col->alias_print;
    }

  name_att = PT_IS_CAST_OF_UNTYPED_NULL (col) ? col->info.expr.arg1 : col;
  if (name_att->node_type == PT_NAME && name_att->info.name.original != NULL && name_att->info.name.original[0] != '\0')
    {
      return name_att->info.name.original;
    }
  else if (name_att->node_type == PT_VALUE && name_att->info.value.text != NULL && name_att->info.value.text[0] != '\0')
    {
      return name_att->info.value.text;
    }
  else if (name_att->node_type == PT_EXPR || name_att->node_type == PT_FUNCTION)
    {
      save_custom = parser->custom_print;
      parser->custom_print |= PT_PRINT_NO_SPECIFIED_USER_NAME;
      text = pt_print_bytes (parser, name_att);
      parser->custom_print = save_custom;
      if (text != NULL)
	{
	  if (printed != NULL)
	    {
	      *printed = true;
	    }
	  return (const char *) text->bytes;
	}
    }

  return NULL;
}

/*
 * pt_fold_union_name_columns - name the columns of the later operand a set operation folds to as the set operation
 *				 named them
 *
 *  return : void
 *  parser (in) : Parser context.
 *  active (in/out) : the operand the set operation folds to, which is not its first one
 *  select_list (in) : the select list naming the columns of the set operation (pt_set_operation_select_list ())
 *
 *  Note: a set operation takes the names of its columns from its first operand. What reads the names before the fold
 *	  has them (the titles of a statement, a derived table, a CTE), but what reads them after it would take
 *	  those of the operand left: a view (pt_check_create_view ()), or the titles of a statement whose first
 *	  operand selects "*" (pt_get_titles ()). Only a column whose name differs takes an alias, so the text of a
 *	  view over operands that name their columns alike stays as it is.
 *	  An active node that is a set operation tells its names in the copy of the select list it keeps
 *	  (pt_get_select_list ()) and, to a set operation above that folds later, in the first SELECT down its first
 *	  operands (pt_set_operation_select_list ()): both are named, and the copies of the set operations between.
 */
static void
pt_fold_union_name_columns (PARSER_CONTEXT * parser, PT_NODE * active, PT_NODE * select_list)
{
  PT_NODE *arg, *col, *name, *col_att;
  const char *col_name, *name_name;
  bool printed;

  for (arg = active; arg != NULL && PT_IS_QUERY_NODE_TYPE (arg->node_type); arg = arg->info.query.q.union_.arg1)
    {
      col = pt_get_select_list (parser, arg);
      if (col == select_list)
	{
	  /* a first operand folded into a value left no names but those of the active node */
	  return;
	}

      for (name = select_list;
	   col != NULL && name != NULL && !col->flag.is_hidden_column && !name->flag.is_hidden_column;
	   col = col->next, name = name->next)
	{
	  name_name = pt_set_operation_column_name (parser, name, &printed);
	  if (name_name == NULL)
	    {
	      continue;
	    }

	  /* an expression of the operand left is not printed only to compare its text */
	  col_att = PT_IS_CAST_OF_UNTYPED_NULL (col) ? col->info.expr.arg1 : col;
	  if (!printed && (col->alias_print != NULL || col_att->node_type == PT_NAME || col_att->node_type == PT_VALUE))
	    {
	      col_name = pt_set_operation_column_name (parser, col, NULL);
	      if (col_name != NULL && strcmp (col_name, name_name) == 0)
		{
		  continue;
		}
	    }

	  col->alias_print = name_name;
	}

      if (arg->node_type == PT_SELECT)
	{
	  break;
	}
    }
}

/*
 * pt_fold_union_as_derived - fold a set operation into a SELECT from a derived table of the operand it folds to
 *
 *  return : the SELECT that takes the place of the set operation, or NULL on error
 *  parser (in) : Parser context.
 *  active (in) : the operand the set operation folds to
 *  select_list (in) : the select list naming the columns of the set operation (pt_set_operation_select_list ())
 *  distinct (in) : whether the SELECT removes the duplicates, as the set operation without ALL did
 *
 *  Note: the columns of the derived table are named a_1, a_2, ... (mq_rewrite_query_as_derived ()). The SELECT names
 *	  its columns as the set operation named them, the way pt_get_attr_list_of_derived_table () does, so that a
 *	  derived table, a CTE, a view or a table made from the statement keeps them. When the statement is
 *	  translated, a SELECT that can be merged with its derived table is merged (mq_translate ()), DISTINCT and all.
 */
static PT_NODE *
pt_fold_union_as_derived (PARSER_CONTEXT * parser, PT_NODE * active, PT_NODE * select_list, bool distinct)
{
  PT_NODE *derived, *col, *name;
  const char *col_name;

  derived = mq_rewrite_query_as_derived (parser, active);
  if (derived == NULL)
    {
      assert (pt_has_error (parser));
      return NULL;
    }

  for (col = derived->info.query.q.select.list, name = select_list; col != NULL && name != NULL;
       col = col->next, name = name->next)
    {
      col_name = pt_set_operation_column_name (parser, name, NULL);
      if (col_name != NULL)
	{
	  col->alias_print = col_name;
	}
    }

  if (distinct)
    {
      derived->info.query.all_distinct = PT_DISTINCT;
      derived->info.query.flag.folded_distinct = 1;
    }

  /* A fold in a typing pass is not typed again (pt_eval_type ()), as a fold after the translation or with the values
   * bound at execution: the SELECT takes the type of its first column, as pt_eval_type () gives a SELECT, which an
   * expression over a subquery reads. */
  col = derived->info.query.q.select.list;
  if (col != NULL)
    {
      derived->type_enum = col->type_enum;
      if (col->data_type != NULL)
	{
	  derived->data_type = parser_copy_tree_list (parser, col->data_type);
	}
    }

  /* the derived table holds a copy of the active node (mq_rewrite_query_as_derived ()), and the set operation it was
   * taken out of no longer frees it: free it here, or it stays in the parser memory each time the statement is
   * folded (each execution of a statement typed again at execution). Only the strings the names above point to stay,
   * in the parser's string blocks. */
  parser_free_tree (parser, active);

  return derived;
}

/*
 * pt_fold_union_unwrap - the operand a set operation without ALL was folded to, in place of the SELECT DISTINCT from
 *			  a derived table of it, where only the set of the rows counts
 *
 *  return : the operand, or the query as it is when it is not such a SELECT
 *  parser (in) : Parser context.
 *  query (in) : the subquery of EXISTS, IN, or a comparison with ANY, SOME or ALL
 *
 *  Note: those predicates read only which rows the subquery returns, which duplicates do not change, and the
 *	  translation rewrites the operand itself into a semi join where it can. A correlated derived table is not
 *	  merged (mq_translate ()), so the SELECT DISTINCT would keep the subquery from that rewrite and run it for each
 *	  row of the outer query. A SELECT that took the ORDER BY, LIMIT or WITH clause of the set operation is kept.
 */
PT_NODE *
pt_fold_union_unwrap (PARSER_CONTEXT * parser, PT_NODE * query)
{
  PT_NODE *spec, *operand;

  /* the SELECT pt_fold_union_as_derived () made has no clause but its select list and FROM: one that took any other,
   * the ORDER BY, LIMIT or WITH of the set operation or a condition a later rewrite put on it, is kept */
  if (query == NULL || query->node_type != PT_SELECT || !query->info.query.flag.folded_distinct
      || query->info.query.order_by != NULL || query->info.query.orderby_for != NULL
      || query->info.query.limit != NULL || query->info.query.with != NULL
      || query->info.query.q.select.where != NULL || query->info.query.q.select.group_by != NULL
      || query->info.query.q.select.having != NULL || query->info.query.q.select.connect_by != NULL)
    {
      return query;
    }

  /* the derived table may be merged into the SELECT already (mq_translate ()) */
  spec = query->info.query.q.select.from;
  if (spec == NULL || spec->next != NULL || spec->info.spec.derived_table == NULL
      || spec->info.spec.derived_table_type != PT_IS_SUBQUERY)
    {
      return query;
    }

  operand = spec->info.spec.derived_table;
  spec->info.spec.derived_table = NULL;

  /* the derived table is one scope deeper than the SELECT (mq_rewrite_query_as_derived ()) */
  if (operand->info.query.correlation_level > 0)
    {
      operand = mq_bump_correlation_level (parser, operand, -1, operand->info.query.correlation_level);
    }

  /* the operand takes the place of the SELECT, and is a subquery as the SELECT was (pt_fold_union ()) */
  operand->info.query.is_subquery = query->info.query.is_subquery;
  operand->line_number = query->line_number;
  operand->column_number = query->column_number;
  operand->next = query->next;
  query->next = NULL;
  parser_free_tree (parser, query);

  return operand;
}

/*
 * pt_fold_union - fold union node following indicated method
 *
 *  return : union node folded
 *  parser (in) : Parser context.
 *  union_node (in) : Union node.
 *  fold_as (in) : indicated folding method
 */
PT_NODE *
pt_fold_union (PARSER_CONTEXT * parser, PT_NODE * union_node, STATEMENT_SET_FOLD fold_as)
{
  PT_NODE *new_node, *next;
  int line, column;
  const char *alias_print;
  char *sql_user_text;
  int sql_user_text_len;

  assert (union_node->node_type == PT_UNION || union_node->node_type == PT_INTERSECTION
	  || union_node->node_type == PT_DIFFERENCE);

  line = union_node->line_number;
  column = union_node->column_number;
  alias_print = union_node->alias_print;
  /* the parser puts a statement's length only on the statement node; its other nodes keep the length of the statement
   * before it in the text (0 for the first). The node that takes the place of the statement takes its text, which a
   * driver session compiles again for the types of its bind values */
  sql_user_text = union_node->sql_user_text;
  sql_user_text_len = union_node->sql_user_text_len;
  next = union_node->next;
  union_node->next = NULL;

  if (fold_as == STATEMENT_SET_FOLD_AS_NULL)
    {
      /* fold the statement set as null, we don't need to fold orderby clause because we return null. */
      parser_free_tree (parser, union_node);
      new_node = parser_new_node (parser, PT_VALUE);
      new_node->type_enum = PT_TYPE_NULL;
      /* the set operation returns no row, as a subquery with a false WHERE folded by pt_to_false_subquery () does:
       * EXISTS over it is false and NOT IN over it is true */
      new_node->info.value.is_false_where = true;
      /* the value prints as null even if the column of a view spec takes another type (pt_check_create_view ()) */
      (void) pt_value_to_db (parser, new_node);
    }
  else if (fold_as == STATEMENT_SET_FOLD_AS_ARG1 || fold_as == STATEMENT_SET_FOLD_AS_ARG2)
    {
      PT_NODE *active, *first, *empty, *select_list, *empty_list;
      PT_NODE *union_orderby, *union_orderby_for, *union_limit, *union_with_clause;
      unsigned int union_rewrite_limit;
      SEMAN_COMPATIBLE_INFO *cinfo = NULL;
      int cinfo_cnt = 0;
      bool keep_distinct, as_derived;
      bool types_united = false;

      /* An empty operand that takes the place of a set operation that stays a query returns no row but the columns
       * of the statement, so they take the set operation's types, as they do when no operand is folded away
       * (pt_eval_type ()): left as they are, they had the types of that operand (CBRD-28385). An operand with rows
       * keeps its types, as before, and so does a VALUES operand, typed with its rows. Operands of types the set
       * operation cannot unite fold as before, without an error. */
      active = (fold_as == STATEMENT_SET_FOLD_AS_ARG1 ? union_node->info.query.q.union_.arg1
		: union_node->info.query.q.union_.arg2);
      if (!pt_has_error (parser) && PT_IS_QUERY_NODE_TYPE (union_node->info.query.q.union_.arg1->node_type)
	  && PT_IS_QUERY_NODE_TYPE (union_node->info.query.q.union_.arg2->node_type)
	  && !PT_IS_VALUE_QUERY (union_node->info.query.q.union_.arg1)
	  && !PT_IS_VALUE_QUERY (union_node->info.query.q.union_.arg2) && pt_false_where (parser, active))
	{
	  /* The types are tried on a copy first: a column the set operation cannot unite leaves its error there, which
	   * is reset with the copy, and the node folds as before with its own types. pt_check_union_compatibility ()
	   * casts the first operand before it gets to the second, so it is not tried on the node itself; there, after
	   * the copy united, an error is a failure of its own (an allocation), which stays and fails the statement. */
	  PT_NODE *probe = parser_copy_tree (parser, union_node);

	  if (probe == NULL)
	    {
	      if (!pt_has_error (parser))
		{
		  PT_INTERNAL_ERROR (parser, "copy tree");
		}
	      return NULL;
	    }
	  (void) pt_check_union_compatibility (parser, probe);
	  parser_free_tree (parser, probe);
	  if (pt_has_error (parser))
	    {
	      /* pt_reset_error () also resets oid_included, which the statement keeps */
	      PT_INCLUDE_OID_TYPE oid_included = parser->oid_included;

	      pt_reset_error (parser);
	      parser->oid_included = oid_included;
	    }
	  else
	    {
	      (void) pt_check_union_compatibility (parser, union_node);
	      if (pt_has_error (parser))
		{
		  return NULL;
		}
	      types_united = true;
	    }
	}

      if (fold_as == STATEMENT_SET_FOLD_AS_ARG1)
	{
	  pt_move_node (active, union_node->info.query.q.union_.arg1);
	  first = active;
	  empty = union_node->info.query.q.union_.arg2;
	}
      else
	{
	  pt_move_node (active, union_node->info.query.q.union_.arg2);
	  first = empty = union_node->info.query.q.union_.arg1;
	}

      /* Only an empty operand that is still a query tells the collations of its columns. The copy of the select list a
       * set operation keeps for an operand folded into a value names the columns (pt_set_operation_select_list ()),
       * but not their domains: taken for the titles before the names are resolved, it is untyped (pt_get_titles ()),
       * and taken later, it carries the domains of the other operand (pt_get_select_list ()). */
      empty_list = (PT_IS_QUERY_NODE_TYPE (empty->node_type) ? pt_get_select_list (parser, empty) : NULL);

      /* The empty operand that took the types of the set operation above takes as well the collation that a COLLATE
       * of the operand folded away gives a column, which a set operation that is not folded compares and returns its
       * columns in (pt_semantic_check_local ()), so that its columns are those of the statement with its conditions
       * true. It keeps it as a COLLATE (pt_fold_union_keep_collate ()), which a set operation above it reads. A
       * collation that a column or an expression of that operand gives, it could take only with the coercibility of
       * its own column, which a set operation above it weighs otherwise: it keeps its own collation, as before. They
       * are applied below with the ones that keep_distinct infers for an operand with rows, which this one is not. */
      if (types_united && PT_IS_QUERY_NODE_TYPE (active->node_type)
	  && !pt_fold_union_collation (parser, active, empty_list, true, &cinfo, &cinfo_cnt) && pt_has_error (parser))
	{
	  return NULL;
	}

      /* A set operation without ALL returns each row once, and the empty operand took none away: the node takes over
       * that duplicate elimination (R UNION {} = R EXCEPT {} = DISTINCT R) as a SELECT DISTINCT from a derived table
       * of the active node, which leaves the block of the active node, with its LIMIT, numbering and grouping, as it
       * is (pt_fold_union_as_derived ()). The rows are compared in the collations of the set operation. An empty
       * active node has no row to remove, and one with INTO or FOR UPDATE, an ORDER BY key outside the select list or
       * collations that cannot be told fold as before. */
      select_list = pt_set_operation_select_list (parser, union_node, first);
      if (select_list == NULL)
	{
	  select_list = pt_get_select_list (parser, active);
	}
      keep_distinct = (union_node->info.query.all_distinct == PT_DISTINCT && PT_IS_QUERY_NODE_TYPE (active->node_type)
		       && active->info.query.all_distinct != PT_DISTINCT && !pt_false_where (parser, active)
		       && !pt_folds_without_distinct (active)
		       && pt_orderby_matches_select_list (parser, union_node->info.query.order_by, select_list, false)
		       && pt_fold_union_collation (parser, active, empty_list, false, &cinfo, &cinfo_cnt));
      as_derived = (PT_IS_QUERY_NODE_TYPE (active->node_type)
		    && (keep_distinct || pt_fold_union_needs_derived (parser, union_node, active)));

      if (cinfo != NULL)
	{
	  /* the columns of the active node take the collations of the set operation, as its operands do when it is
	   * not folded (pt_semantic_check_local ()) */
	  (void) pt_apply_union_select_list_collation (parser, active, cinfo, cinfo_cnt);
	  if (types_united)
	    {
	      pt_fold_union_keep_collate (active, cinfo, cinfo_cnt);
	    }
	  free_and_init (cinfo);
	  select_list = pt_set_operation_select_list (parser, union_node, first);
	  if (select_list == NULL)
	    {
	      select_list = pt_get_select_list (parser, active);
	    }
	}

      /* An operand is one scope deeper than its set operation, so its correlation levels are one higher. Lower them
       * since the operand takes the place of the set operation; otherwise a subquery correlated to the outer query
       * would be taken as correlated to a farther scope and evaluated only once. */
      if (PT_IS_QUERY_NODE_TYPE (active->node_type) && active->info.query.correlation_level > 0)
	{
	  active = mq_bump_correlation_level (parser, active, -1, active->info.query.correlation_level);
	}

      /* to save union's orderby or limit clause to arg1 or arg2 */
      pt_move_node (union_orderby, union_node->info.query.order_by);
      pt_move_node (union_orderby_for, union_node->info.query.orderby_for);
      pt_move_node (union_limit, union_node->info.query.limit);
      union_rewrite_limit = union_node->info.query.flag.rewrite_limit;
      pt_move_node (union_with_clause, union_node->info.query.with);

      /* The clauses of the set operation go on a SELECT from a derived table of the active node when the SELECT
       * removes the duplicates, or the active node keeps clauses of its own they cannot join: its WITH beside theirs,
       * or its LIMIT beside their ORDER BY or LIMIT (pt_fold_union_needs_derived ()). The SELECT sees only the
       * columns of the derived table, so the keys of their ORDER BY become positions, all of which
       * pt_check_union_is_foldable () made sure of. When a subquery has orderby clause without limit/orderby_for, it
       * may be ignored for meaningless cases. */
      if (as_derived)
	{
	  if (union_orderby != NULL)
	    {
	      (void) pt_orderby_matches_select_list (parser, union_orderby, select_list, true);
	    }

	  new_node = pt_fold_union_as_derived (parser, active, select_list, keep_distinct);
	  if (new_node == NULL)
	    {
	      return NULL;
	    }
	}
      else
	{
	  /* just use active node, under the names of the first operand when it is a later one */
	  if (fold_as == STATEMENT_SET_FOLD_AS_ARG2 && PT_IS_QUERY_NODE_TYPE (active->node_type))
	    {
	      pt_fold_union_name_columns (parser, active, select_list);
	    }
	  new_node = active;
	}

      /* the node takes the place of the set operation, and whether it stays a query with it. It is a subquery, an
       * operand or a CTE as the set operation was, not an operand of it any more: a subquery left marked as an operand
       * is printed without its parentheses (pt_select_prints_paren ()), and a view spec printed so cannot be parsed
       * again */
      if (PT_IS_QUERY_NODE_TYPE (new_node->node_type))
	{
	  new_node->info.query.flag.stays_query = union_node->info.query.flag.stays_query;
	  new_node->info.query.is_subquery = union_node->info.query.is_subquery;
	  /* CBRD-27351: and the share groups of the set operation, whose members it keeps */
	  new_node->info.query.flag.has_share_groups |= union_node->info.query.flag.has_share_groups;
	}

      /* free union node */
      parser_free_tree (parser, union_node);

      /* to fold the query with remaining parts */
      if (union_orderby != NULL)
	{
	  new_node->info.query.order_by = union_orderby;
	  new_node->info.query.orderby_for = union_orderby_for;
	}
      if (union_limit != NULL)
	{
	  new_node->info.query.limit = union_limit;
	  new_node->info.query.flag.rewrite_limit = union_rewrite_limit;
	}
      if (union_with_clause)
	{
	  assert (new_node->info.query.with == NULL);
	  new_node->info.query.with = union_with_clause;
	}

      /* check the union's orderby or limit clause if present */
      pt_check_order_by (parser, new_node);
    }
  else
    {
      assert (fold_as == STATEMENT_SET_FOLD_NOTHING);

      /* do nothing */
      new_node = union_node;
    }

  new_node->line_number = line;
  new_node->column_number = column;
  new_node->alias_print = alias_print;
  new_node->sql_user_text = sql_user_text;
  new_node->sql_user_text_len = sql_user_text_len;
  new_node->next = next;

  return new_node;
}
