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
 * XASL - all structures required for XASL.
 *
 * NOTE: interface for client optimizer/executor and server.
 */

#ifndef _XASL_H_
#define _XASL_H_

#include <assert.h>

#include "access_json_table.hpp"
#include "access_spec.hpp"
#include "eval_prop_def.h"
#include "memory_hash.h"

#include "query_hash_join.h"
#include "query_hash_scan.h"
#include "query_list.h"
#include "regu_var.hpp"
#include "storage_common.h"
#include "string_opfunc.h"
#include "subquery_cache.h"
#include "xasl_predicate.hpp"
#include "pl_signature.hpp"

#if defined (SERVER_MODE) || defined (SA_MODE)
#include "external_sort.h"
#include "heap_file.h"
#if defined (ENABLE_COMPOSITE_LOCK)
#include "lock_manager.h"
#endif /* defined (ENABLE_COMPOSITE_LOCK) */
#include "object_representation_sr.h"
#include "scan_manager.h"
#endif /* defined (SERVER_MODE) || defined (SA_MODE) */
#include "memory_cwrapper.h"

#if defined (SERVER_MODE) || defined (SA_MODE)
// forward definition
struct binary_heap;
#endif // SERVER_MODE || SA_MODE

#define UNPACK_SCALE 3		// Assumed memory ratio when unpacking stream to XASL
/* A buffer of the unpacking is not larger, stx_alloc_struct () takes the next when it is used up: a long stream mostly
 * holds long constants, which unpack into few structures. Below the size of a block that may be refused. */
#define UNPACK_BUFFER_MAX ((size_t) 1000 * 1024)

struct xasl_node;
typedef struct xasl_node XASL_NODE;
struct xasl_unpack_info;
typedef struct xasl_unpack_info XASL_UNPACK_INFO;

/* XASL HEADER */
/*
 * XASL_NODE_HEADER has useful information that needs to be passed to client
 * along with XASL_ID
 *
 * NOTE: Update XASL_NODE_HEADER_SIZE when this structure is changed
 */
typedef struct xasl_node_header XASL_NODE_HEADER;
struct xasl_node_header
{
  int xasl_flag;		/* query flags (e.g, multi range optimization) */
  int id;			/* id of the xasl */
};

#define XASL_NODE_HEADER_SIZE OR_INT_SIZE + OR_INT_SIZE	/* xasl_flag + id */

#define OR_PACK_XASL_NODE_HEADER(PTR, X) \
  do \
    { \
      if ((PTR) == NULL) \
        { \
	  break; \
        } \
      ASSERT_ALIGN ((PTR), INT_ALIGNMENT); \
      (PTR) = or_pack_int ((PTR), (X)->xasl_flag); \
      (PTR) = or_pack_int ((PTR), (X)->id); \
    } \
  while (0)

#define OR_UNPACK_XASL_NODE_HEADER(PTR, X) \
  do \
    { \
      if ((PTR) == NULL) \
        { \
	  break; \
        } \
      ASSERT_ALIGN ((PTR), INT_ALIGNMENT); \
      (PTR) = or_unpack_int ((PTR), &(X)->xasl_flag); \
      (PTR) = or_unpack_int ((PTR), &(X)->id); \
    } \
  while (0)

#define INIT_XASL_NODE_HEADER(X) \
  do \
    { \
      if ((X) == NULL) \
        { \
	  break; \
        } \
      memset ((X), 0x00, XASL_NODE_HEADER_SIZE); \
    } \
  while (0)

/* stmt_flags of an XASL, about the SQL statement it was generated for */
#define XASL_STMT_HAS_SP_CALL		0x01	/* a stored procedure is called while it runs */
#define XASL_STMT_WRITE_CASCADES	0x02	/* it updates or deletes rows, so a foreign key action can follow */
#define XASL_STMT_FOR_UPDATE		0x04	/* a SELECT ... FOR UPDATE, which locks the rows for write */

struct xasl_stmt_info;

/************************************************************************/
/* Enumerations                                                         */
/************************************************************************/

#if defined (SERVER_MODE) || defined (SA_MODE)
typedef enum
{
  XASL_BUILD,
  XASL_INITIALIZED,
  XASL_CLEARED,
  XASL_SUCCESS,
  XASL_FAILURE
} XASL_STATUS;
//#define IS_XASL_INITIAL_STATUS(s) ((s) == XASL_CLEARED || (s) == XASL_INITIALIZED || (s) == XASL_BUILD)
#define IS_XASL_INITIAL_STATUS(s) ((s) <= XASL_CLEARED)
#endif /* defined (SERVER_MODE) || defined (SA_MODE) */

/************************************************************************/
/* Ahead declarations                                                   */
/************************************************************************/

/* ACCESS SPEC */
typedef struct access_spec_node ACCESS_SPEC_TYPE;
typedef struct cls_spec_node CLS_SPEC_TYPE;
typedef struct list_spec_node LIST_SPEC_TYPE;
typedef struct showstmt_spec_node SHOWSTMT_SPEC_TYPE;
typedef struct set_spec_node SET_SPEC_TYPE;
typedef struct method_spec_node METHOD_SPEC_TYPE;
typedef struct dblink_spec_node DBLINK_SPEC_TYPE;
typedef struct hash_probe_spec_node HASH_PROBE_SPEC_TYPE;
typedef struct reguval_list_spec_node REGUVAL_LIST_SPEC_TYPE;
typedef union hybrid_node HYBRID_NODE;

// *INDENT-OFF*
namespace cubxasl
{
  struct aggregate_list_node;
  struct analytic_eval_type;
  struct pred_expr;
} // namespace cubxasl
using AGGREGATE_TYPE = cubxasl::aggregate_list_node;
using ANALYTIC_EVAL_TYPE = cubxasl::analytic_eval_type;
using PRED_EXPR = cubxasl::pred_expr;
// *INDENT-ON*

#if defined (SERVER_MODE) || defined (SA_MODE)
typedef struct analytic_stat ANALYTIC_STATS;
typedef struct groupby_stat GROUPBY_STATS;
typedef struct orderby_stat ORDERBY_STATS;
typedef struct xasl_stat XASL_STATS;
typedef struct func_stat FUNC_STATS;
typedef struct hash_lookup_info HASH_LOOKUP_INFO;
typedef struct memoize_stat MEMOIZE_STATS;

typedef struct topn_tuple TOPN_TUPLE;
typedef struct topn_tuples TOPN_TUPLES;

// *INDENT-OFF*
namespace cubquery
{
  struct aggregate_hash_context;
}
using AGGREGATE_HASH_CONTEXT = cubquery::aggregate_hash_context;
// *INDENT-ON*

typedef struct partition_spec_node PARTITION_SPEC_TYPE;
typedef struct gby_skip_state GBY_SKIP_STATE;
typedef struct upd_deferred_rows UPD_DEFERRED_ROWS;
struct pruning_context;
#endif /* defined (SERVER_MODE) || defined (SA_MODE) */

/************************************************************************/
/* XASL TREE                                                            */
/************************************************************************/

typedef enum
{
  UNION_PROC,
  DIFFERENCE_PROC,
  INTERSECTION_PROC,
  OBJFETCH_PROC,
  BUILDLIST_PROC,
  BUILDVALUE_PROC,
  SCAN_PROC,
  MERGELIST_PROC,
  HASHBUILD_PROC,
  UPDATE_PROC,
  DELETE_PROC,
  INSERT_PROC,
  CONNECTBY_PROC,
  DO_PROC,
  MERGE_PROC,
  BUILD_SCHEMA_PROC,
  CTE_PROC
} PROC_TYPE;

typedef struct qproc_db_value_list *QPROC_DB_VALUE_LIST;	/* TODO */
struct qproc_db_value_list
{
  QPROC_DB_VALUE_LIST next;
  DB_VALUE *val;
  TP_DOMAIN *dom;
};

typedef struct val_list_node VAL_LIST;	/* value list */
struct val_list_node
{
  QPROC_DB_VALUE_LIST valp;	/* first value node */
  int val_cnt;			/* value count */
};

/* To handle selected update list, click counter related */
typedef struct selupd_list SELUPD_LIST;
struct selupd_list
{
  SELUPD_LIST *next;		/* Next node */
  OID class_oid;		/* OID of class to update after select */
  HFID class_hfid;		/* Heap file ID of the class */
  int select_list_size;		/* Size of select_list */
  REGU_VARLIST_LIST select_list;	/* Regu list to be selected */
  int wait_msecs;		/* lock timeout in milliseconds */
};

/*update/delete class info structure */
typedef struct upddel_class_info UPDDEL_CLASS_INFO;
struct upddel_class_info
{
  int num_subclasses;		/* total number of subclasses */
  OID *class_oid;		/* OID's of the classes */
  HFID *class_hfid;		/* Heap file ID's of the classes */
  int num_attrs;		/* total number of attrs involved */
  int *att_id;			/* ID's of attributes (array) */
  int needs_pruning;		/* perform partition pruning */
  int has_uniques;		/* whether there are unique constraints */

  int *num_lobfile_attrs;	/* number of lobfile attributes for each subclass */
  int **lobfile_attr_ids;	/* list of log attribute ids for each subclass */

  int num_extra_assign_reev;	/* no of integers in mvcc_extra_assign_reev */
  int *mvcc_extra_assign_reev;	/* indexes of classes in the select list that are referenced in assignments to the
				 * attributes of current class and are not referenced in conditions */
};

/* assignment details structure for server update execution */
typedef struct update_assignment UPDATE_ASSIGNMENT;
struct update_assignment
{
  int cls_idx;			/* index of the class that contains attribute to be updated */
  int att_idx;			/* index in the class attributes array */
  DB_VALUE *constant;		/* constant to be assigned to an attribute or NULL */
  REGU_VARIABLE *regu_var;	/* regu variable for rhs in assignment */
  bool clear_value_at_clone_decache;	/* true, if need to clear constant db_value at clone decache */
  TP_DOMAIN *domain;		/* CBRD-27583: the attribute's domain, which the value converts into */
#if defined (SERVER_MODE) || defined (SA_MODE)
  DB_TYPE value_type;		/* CBRD-27583: the type the value comes in, chosen at unpack */
  TP_VALUE_CONVERTER conv;	/* CBRD-27583: value_type into domain (ASSIGN), chosen at unpack */
#endif				/* defined (SERVER_MODE) || defined (SA_MODE) */
};

/*on duplicate key update info structure */
typedef struct odku_info ODKU_INFO;
struct odku_info
{
  int num_assigns;		/* number of assignments */
  UPDATE_ASSIGNMENT *assignments;	/* assignments */
  HEAP_CACHE_ATTRINFO *attr_info;	/* attr info */
  int *attr_ids;		/* ID's of attributes (array) */

  // *INDENT-OFF*
  odku_info () = default;
  // *INDENT-ON*
};

/* new type used by function index for cleaner code */
typedef struct func_pred FUNC_PRED;
struct func_pred
{
  REGU_VARIABLE *func_regu;	/* function expression regulator variable */
  HEAP_CACHE_ATTRINFO *cache_attrinfo;

  // *INDENT-OFF*
  func_pred () = default;
  // *INDENT-ON*
};

/* UNION_PROC, DIFFERENCE_PROC, INTERSECTION_PROC */
typedef struct union_proc_node UNION_PROC_NODE;
struct union_proc_node
{
  XASL_NODE *left;		/* first subquery */
  XASL_NODE *right;		/* second subquery */
};

/* OBJFETCH_PROC */
typedef struct fetch_proc_node FETCH_PROC_NODE;
struct fetch_proc_node
{
  DB_VALUE *arg;		/* argument: oid or oid_set */
  PRED_EXPR *set_pred;		/* predicate expression */
  bool fetch_res;		/* path expr. fetch result */
  bool ql_flag;			/* on/off flag */
};

typedef struct buildlist_proc_node BUILDLIST_PROC_NODE;
struct buildlist_proc_node
{
  DB_VALUE **output_columns;	/* array of pointers to the value list that hold the values of temporary list file
				 * columns -- used only in XASL generator */
  XASL_NODE *eptr_list;		/* having subquery list */
  SORT_LIST *groupby_list;	/* sorting fields */
  SORT_LIST *after_groupby_list;	/* sorting fields */
  QFILE_LIST_ID *push_list_id;	/* file descriptor for push list */
  OUTPTR_LIST *g_outptr_list;	/* group_by output ptr list */
  REGU_VARIABLE_LIST g_regu_list;	/* group_by regu. list */
  VAL_LIST *g_val_list;		/* group_by value list */
  PRED_EXPR *g_having_pred;	/* having predicate */
  PRED_EXPR *g_grbynum_pred;	/* groupby_num() predicate */
  DB_VALUE *g_grbynum_val;	/* groupby_num() value result */
  AGGREGATE_TYPE *g_agg_list;	/* aggregate function list */
  REGU_VARIABLE_LIST g_hk_scan_regu_list;	/* group_by key regu list during scan */
  REGU_VARIABLE_LIST g_hk_sort_regu_list;	/* group_by key regu list during sort */
  REGU_VARIABLE_LIST g_scan_regu_list;	/* group_by regulist during scan */
  ANALYTIC_EVAL_TYPE *a_eval_list;	/* analytic functions evaluation groups */
  REGU_VARIABLE_LIST a_regu_list;	/* analytic regu list */
  REGU_VARIABLE_LIST a_scan_regu_list;	/* analytic regulist during scan */
  OUTPTR_LIST *a_outptr_list;	/* analytic output ptr list */
  OUTPTR_LIST *a_outptr_list_ex;	/* ext output ptr list */
  OUTPTR_LIST *a_outptr_list_interm;	/* intermediate output list */
  VAL_LIST *a_val_list;		/* analytic value list */
  int g_grbynum_flag;		/* stop or continue grouping? */
  bool g_with_rollup;		/* WITH ROLLUP clause for GROUP BY */
  bool g_hash_eligible;		/* eligible for hash aggregate evaluation */
  int g_first_tuple;		/* XASL_G_FIRST_TUPLE_*: where a hash GROUP BY keeps each group's first row */
  int g_order_free;		/* XASL_G_ORDER_*: whether the order of the groups may reach the result */
  int g_hkey_size;		/* group by key size */
  int g_func_count;		/* aggregate function count */
#if defined (SERVER_MODE) || defined (SA_MODE)
  EHID *upddel_oid_locator_ehids;	/* array of temporary extensible hash for UPDATE/DELETE generated SELECT
					 * statement */
  AGGREGATE_HASH_CONTEXT *agg_hash_context;	/* hash aggregate context, not serialized */
  GBY_SKIP_STATE *gby_skip_state;	/* GROUP BY skip aggregated during the scan, one execution's; not serialized */
  UPD_DEFERRED_ROWS *upd_deferred_rows;	/* rows of the UPDATE's select whose assignments failed on a version
					 * older than the last; one execution's, not serialized */
  const TP_DOMAIN **g_hk_compares;	/* per hash key column, the domain whose cmpval and collation compare its values
					 * (domain_compare_in_domain), decided at unpack; NULL: each execution's key domains;
					 * not serialized */
#endif				/* defined (SERVER_MODE) || defined (SA_MODE) */
};

typedef struct buildvalue_proc_node BUILDVALUE_PROC_NODE;
struct buildvalue_proc_node
{
  PRED_EXPR *having_pred;	/* having predicate */
  DB_VALUE *grbynum_val;	/* groupby_num() value result */
  AGGREGATE_TYPE *agg_list;	/* aggregate function list */
  ARITH_TYPE *outarith_list;	/* outside arithmetic list */
  /* XASL_OUTPUT_READS_SCAN: the scan columns of the last row the filters kept, copied as the row is aggregated
   * (qexec_keep_last_row ()) for the output list, which reads them after the scans are closed; not serialized */
  DB_VALUE *last_row;
  int last_row_cnt;
  bool last_row_kept;
  bool is_always_false;		/* always-false agg-query? */
};

typedef struct mergelist_proc_node MERGELIST_PROC_NODE;
struct mergelist_proc_node
{
  XASL_NODE *outer_xasl;	/* xasl node containing the outer list file */
  ACCESS_SPEC_TYPE *outer_spec_list;	/* access spec. list for outer */
  VAL_LIST *outer_val_list;	/* output-value list for outer */
  XASL_NODE *inner_xasl;	/* xasl node containing the inner list file */
  ACCESS_SPEC_TYPE *inner_spec_list;	/* access spec. list for inner */
  VAL_LIST *inner_val_list;	/* output-value list for inner */

  QFILE_LIST_MERGE_INFO ls_merge;	/* list file merge info */
  /* CBRD-27583: [ls_merge.ls_column_cnt] each merge column pair's comparison, decided at unpack; not serialized */
  const struct DOMAIN_COMPARE *merge_compares;
};

typedef struct hashbuild_proc_node HASHBUILD_PROC_NODE;
struct hashbuild_proc_node
{
  int key_cnt;			/* leading outptr_list columns [0 .. key_cnt - 1] are join keys */
  JOIN_TYPE join_type;		/* JOIN_INNER, JOIN_LEFT, JOIN_SEMI, JOIN_ANTI */
  bool has_during_join_pred;	/* true if probe stage has during_join_pred */
  bool swapped;			/* true if plan_generation swapped outer and inner */
  UINT64 mem_limit;		/* max_hash_list_scan_size captured at plan/XASL generation */
#if defined (SERVER_MODE) || defined (SA_MODE)
  struct hjoin_build_state *build_state;	/* runtime HT[0] + spill lists + Blocked Bloom RTF (owned) */
  struct hjoin_key_domain *key_domains;	/* [key_cnt] borrowed from probe_spec (not owned) */
  bool want_rtf;		/* true when probe keys can push a runtime filter to driving scan */
  HASHBUILD_STATS stats;	/* trace counters */
#endif				/* defined (SERVER_MODE) || defined (SA_MODE) */
};

/* common DBLink remote push-sink fields, shared by any DML proc that pushes rows to a remote
 * table via a per-row CCI bind (INSERT SELECT, DELETE + local subquery, UPDATE + local subquery,
 * MERGE + local source) */
typedef struct remote_dml_sink REMOTE_DML_SINK;
struct remote_dml_sink
{
  bool is_remote;		/* true if this proc pushes to a remote table via DBLink */
  char *url;			/* DBLink connection URL */
  char *user;			/* DBLink connection user */
  char *pwd;			/* DBLink connection password */
  char *table_name;		/* remote target table name */
  char *remote_key_col;		/* remote WHERE column the per-row value is compared to, NULL when the proc sends
				 * no WHERE (INSERT SELECT, and the UPDATE shape that updates every remote row) */
  char *remote_op;		/* comparison operator pushed to the remote WHERE, NULL together with remote_key_col */
  char *remote_key_cast_type;	/* type name the per-row value is cast to before the remote compares it, NULL to
				 * send it bare. Not used for a gateway remote. */
  char *remote_using_index;	/* the statement's USING INDEX clause, sent as written, NULL when there is none */
};

typedef struct update_proc_node UPDATE_PROC_NODE;
struct update_proc_node
{
  int num_classes;		/* total number of classes involved */
  bool no_logging;		/* no logging */
  bool no_supplemental_log;	/* no supplemental log */
  UPDDEL_CLASS_INFO *classes;	/* details for each class in the update list */
  PRED_EXPR *cons_pred;		/* constraint predicate */
  int num_assigns;		/* total no. of assignments */
  UPDATE_ASSIGNMENT *assigns;	/* assignments array */
  int wait_msecs;		/* lock timeout in milliseconds */
  int num_orderby_keys;		/* no of keys for ORDER_BY */
  int num_assign_reev_classes;
  int num_reev_classes;		/* no of classes involved in mvcc condition and assignment reevaluation */
  int *mvcc_reev_classes;	/* array of indexes into the SELECT list that references pairs of OID - CLASS OID used
				 * in conditions and assignment reevaluation */
  /* remote UPDATE + local subquery sink fields (UPDATE remote SET col = (SELECT FROM local)). A
   * local subquery becomes a bind placeholder; what pt_dblink_dml_classify_value () tells to be
   * remote text is deparsed into the SET text instead, its value not being computable on this side.
   */
  REMOTE_DML_SINK sink;
  char *remote_set_text;	/* SET clause with a placeholder per bound value: "c1 = ?, c2 = c2 + 1" */
  int remote_num_set_binds;	/* placeholders in remote_set_text; that many aptrs supply values, in chain order */
};

/* a residual (STABLE or VOLATILE) column DEFAULT compiled with the INSERT that fills it */
typedef struct insert_default_slot INSERT_DEFAULT_SLOT;
struct insert_default_slot
{
  int att_index;		/* place of the attribute in att_id: below num_default_expr for an attribute left
				 * out, from num_default_expr on for a listed one */
  PT_VOLATILITY volatility;	/* STABLE: evaluated once per statement, VOLATILE: once per row */
  REGU_VARIABLE *expr;		/* the DEFAULT expression */
  DB_VALUE *value;		/* a listed attribute: the value its own DEFAULT gives, which each VALUES row
				 * filling the attribute with it reads; NULL for an attribute left out */
};

typedef struct insert_proc_node INSERT_PROC_NODE;
struct insert_proc_node
{
  OID class_oid;		/* OID of the class involved */
  HFID class_hfid;		/* Heap file ID of the class */
  int num_vals;			/* total number of attrs involved */
  int num_default_expr;		/* total number of attrs which require a default value to be inserted */
  int *att_id;			/* ID's of attributes (array) */
  int num_default_slots;	/* number of default_slots */
  INSERT_DEFAULT_SLOT *default_slots;	/* residual DEFAULTs of the attributes left out, then of the listed
					 * attributes VALUES fills with their own DEFAULT, in att_id order */
  DB_VALUE **vals;		/* values (array) */
  PRED_EXPR *cons_pred;		/* constraint predicate */
  ODKU_INFO *odku;		/* ON DUPLICATE KEY UPDATE assignments */
  bool has_uniques;		/* whether there are unique constraints */
  bool no_logging;		/* no logging */
  bool do_replace;		/* duplicate tuples should be replaced */
  int wait_msecs;		/* lock timeout in milliseconds */
  int pruning_type;		/* DB_CLASS_PARTITION_TYPE indicating the way in which pruning should be performed */
  int num_val_lists;		/* number of value lists in values clause */
  VALPTR_LIST **valptr_lists;	/* OUTPTR lists for each list of values */
  DB_VALUE *obj_oid;		/* Inserted object OID, used for sub-inserts */
  /* remote INSERT SELECT sink fields (INSERT INTO remote SELECT FROM local) */
  REMOTE_DML_SINK sink;
  char **remote_attr_names;	/* remote target column names (array) */
  int remote_num_attrs;		/* length of remote_attr_names */
  char **remote_odku_cols;	/* remote columns the ON DUPLICATE KEY UPDATE clause assigns (array) */
  char **remote_odku_exprs;	/* their new values, printed as remote SQL, or NULL for a value bound per row
				 * from the source row (array, parallel to cols) */
  int remote_num_odku;		/* length of remote_odku_cols and remote_odku_exprs */
  int remote_odku_val_start;	/* position in the source row of the first value bound for a NULL remote_odku_exprs */
  int remote_num_odku_bound;	/* number of NULL remote_odku_exprs, as the plan counted them */
  TP_DOMAIN **att_domains;	/* CBRD-27583: the domain of each attribute, in att_id order */
#if defined (SERVER_MODE) || defined (SA_MODE)
  DB_TYPE *value_types;		/* CBRD-27583: the type each value comes in - per row of values and
				 * attribute, a single row for a SELECT - chosen at unpack */
  TP_VALUE_CONVERTER *convs;	/* CBRD-27583: each value_types entry into its attribute's domain */
#endif				/* defined (SERVER_MODE) || defined (SA_MODE) */
};

typedef struct delete_proc_node DELETE_PROC_NODE;
struct delete_proc_node
{
  UPDDEL_CLASS_INFO *classes;	/* classes info */
  int num_classes;		/* total number of classes involved */
  int wait_msecs;		/* lock timeout in milliseconds */
  int no_logging;		/* no logging */
  int no_supplemental_log;	/* no supplemental log */
  int num_reev_classes;		/* no of classes involved in mvcc condition */
  int *mvcc_reev_classes;	/* array of indexes into the SELECT list that references pairs of OID - CLASS OID used
				 * in conditions */
  /* remote DELETE + local subquery sink fields (DELETE FROM remote WHERE col op (SELECT FROM local)) */
  REMOTE_DML_SINK sink;
};

typedef struct connectby_proc_node CONNECTBY_PROC_NODE;
struct connectby_proc_node
{
  PRED_EXPR *start_with_pred;	/* START WITH predicate */
  PRED_EXPR *after_connect_by_pred;	/* after CONNECT BY predicate */
  QFILE_LIST_ID *input_list_id;	/* CONNECT BY input list file */
  QFILE_LIST_ID *start_with_list_id;	/* START WITH list file */
  REGU_VARIABLE_LIST regu_list_pred;	/* positional regu list for fetching val list */
  REGU_VARIABLE_LIST regu_list_rest;	/* rest of regu vars */
  VAL_LIST *prior_val_list;	/* val list for use with parent tuple */
  OUTPTR_LIST *prior_outptr_list;	/* out list for use with parent tuple */
  REGU_VARIABLE_LIST prior_regu_list_pred;	/* positional regu list for parent tuple */
  REGU_VARIABLE_LIST prior_regu_list_rest;	/* rest of regu vars */
  REGU_VARIABLE_LIST after_cb_regu_list_pred;	/* regu list for after_cb pred */
  REGU_VARIABLE_LIST after_cb_regu_list_rest;	/* rest of regu vars */
  bool single_table_opt;	/* single table optimizations */
  QFILE_TUPLE curr_tuple;	/* needed for operators and functions */
};

typedef struct merge_proc_node MERGE_PROC_NODE;
struct merge_proc_node
{
  XASL_NODE *update_xasl;	/* XASL for UPDATE part */
  XASL_NODE *insert_xasl;	/* XASL for INSERT part */
  bool has_delete;		/* MERGE statement has DELETE */
  /* remote MERGE + local source sink fields (MERGE INTO remote USING local). Each source row is
   * sent as MERGE INTO <table> <target alias> USING (SELECT <p1> AS c1, ...) <source alias>
   * <remote_clause_text>. <pn> is a "?", or a CAST of it. Bound value n (0-based) is the USING
   * column c<n + 1>. */
  REMOTE_DML_SINK sink;
  char *remote_target_alias;	/* the name the clauses qualify target columns with */
  char *remote_source_alias;	/* the one-row USING's alias, which qualifies source columns */
  char *remote_clause_text;	/* "ON (...) WHEN ...", source columns written as <alias>.c<n> */
  int remote_num_binds;		/* columns of the one-row USING */
  char **remote_bind_cast;	/* per column: CUBRID remote cast type, NULL for a bare "?" */
  int *remote_bind_char_len;	/* per column: a CHAR source's length, 0 otherwise. Gateway only */
  int remote_num_keys;		/* number of ON keys */
  int *remote_key_pos;		/* per key: 0-based column of the source row the duplicate check
				 * reads */
};

typedef struct cte_proc_node CTE_PROC_NODE;
struct cte_proc_node
{
  XASL_NODE *non_recursive_part;	/* non recursive part of the CTE */
  XASL_NODE *recursive_part;	/* recursive part of the CTE */
};

/*
 * Macros for xasl structure
 */

#define XASL_WAIT_MSECS_NOCHANGE  -2

#define XASL_ORDBYNUM_FLAG_SCAN_CONTINUE    0x01
#define XASL_ORDBYNUM_FLAG_SCAN_CHECK       0x02
#define XASL_ORDBYNUM_FLAG_SCAN_STOP        0x04

#define XASL_INSTNUM_FLAG_SCAN_CONTINUE     0x01
#define XASL_INSTNUM_FLAG_SCAN_CHECK        0x02
#define XASL_INSTNUM_FLAG_SCAN_STOP	    0x04
#define XASL_INSTNUM_FLAG_SCAN_LAST_STOP    0x08
#define XASL_INSTNUM_FLAG_EVAL_DEFER	    0x10
#define XASL_INSTNUM_FLAG_SCAN_STOP_AT_ANALYTIC	    0x20
#define XASL_INSTNUM_FLAG_READS_ROW	    0x40	/* instnum_pred reads a value of the row besides the number */
#define XASL_INSTNUM_FLAG_BOUND_VARIES	    0x80	/* instnum_pred reads no such value, but its bound can change */

/*
 * Macros for buildlist block
 */

/* BUILDLIST_PROC_NODE.g_first_tuple; KEEP and OUTPUT keep the values of the former g_output_first_tuple */
#define XASL_G_FIRST_TUPLE_KEEP     0	/* in its hash entry: the output reads more of the row than the keys */
#define XASL_G_FIRST_TUPLE_OUTPUT   1	/* in the list as it is: WITH ROLLUP sorts every group's first row */
#define XASL_G_FIRST_TUPLE_NONE     2	/* nowhere: the first row is aggregated like the others */

/* buildlist_proc_node::g_order_free (CBRD-28181): the order of the groups does not reach the result, as long as nothing
 * reads it before the result is made (a row or group number, a limit, analytics: qexec_gby_order_reaches_result ()) */
#define XASL_G_ORDER_FREE_SET       0x1	/* the query of a set predicate (IN, EXISTS, ...) */
#define XASL_G_ORDER_FREE_ORDERBY   0x2	/* the ORDER BY has every GROUP BY key: it orders the groups whole */
#define XASL_G_ORDER_KEPT           0x4	/* an output expression reads the groups in their order (a serial, a
					 * stored routine, ...): the order reaches the result anyway */
#define XASL_G_ORDER_ASKED          0x8	/* the query asked the groups in key order by an ORDER BY the GROUP BY covers */

#define XASL_G_GRBYNUM_FLAG_SCAN_CONTINUE   0x01
#define XASL_G_GRBYNUM_FLAG_SCAN_CHECK      0x02
#define XASL_G_GRBYNUM_FLAG_SCAN_STOP       0x04
#define XASL_G_GRBYNUM_FLAG_LIMIT_LT	    0x08
#define XASL_G_GRBYNUM_FLAG_LIMIT_GT_LT	    0x10

#define XASL_LINK_TO_REGU_VARIABLE	0x1	/* is linked to regu variable ? */
#define XASL_SKIP_ORDERBY_LIST		(0x1 << 1)	/* skip sorting for orderby_list ? */
#define XASL_ZERO_CORR_LEVEL		(0x1 << 2)	/* is zero-level uncorrelated subquery ? */
#define XASL_TOP_MOST_XASL		(0x1 << 3)	/* this is a top most XASL */
#define XASL_TO_BE_CACHED		(0x1 << 4)	/* the result will be cached */
#define	XASL_HAS_NOCYCLE		(0x1 << 5)	/* NOCYCLE is specified */
#define	XASL_HAS_CONNECT_BY		(0x1 << 6)	/* has CONNECT BY clause */
#define XASL_MULTI_UPDATE_AGG		(0x1 << 7)	/* is for multi-update with aggregate */
#define XASL_IGNORE_CYCLES	        (0x1 << 8)	/* is for LEVEL usage in connect by clause... sometimes cycles may be ignored */
#define	XASL_OBJFETCH_IGNORE_CLASSOID   (0x1 << 9)	/* fetch proc should ignore class oid */
#define XASL_IS_MERGE_QUERY	        (0x1 << 10)	/* query belongs to a merge statement */
#define XASL_USES_MRO		        (0x1 << 11)	/* query uses multi range optimization */
#define XASL_DECACHE_CLONE	       (0x1 << 12)	/* decache clone */
#define XASL_RETURN_GENERATED_KEYS     (0x1 << 13)	/* return generated keys */
#define XASL_NO_FIXED_SCAN	       (0x1 << 14)	/* disable fixed scan for this proc */
#define XASL_NEED_SINGLE_TUPLE_SCAN    (0x1 << 15)	/* for exists operation */
#define XASL_INCLUDES_TDE_CLASS	       (0x1 << 16)	/* is any tde class related */
#define XASL_NL_PER_ROW_PARTITIONS	(0x1 << 17)	/* a partitioned NL inner the optimizer drives per outer row: its partition
							 * is opened on a memo miss (qexec_open_row_partition ()) */
#define XASL_USES_SQ_CACHE	       (0x1 << 18)	/* subquery uses result cache */
#define XASL_NO_PARALLEL_SUBQUERY       (0x1 << 19)	/* disable parallel subquery */
#define XASL_ANALYTIC_USES_LIMIT_OPT (0x1 << 20)	/* analytic uses limit optimization */
#define XASL_ANALYTIC_SKIP_SORT (0x1 << 21)	/* analytic skip sort optimization */
#define XASL_DBLINK_CURSOR_REWIND	(0x1 << 22)	/* correlated DBLink subquery: rewind CCI cursor instead of re-issuing cci_execute per outer row */
#define XASL_CORR_DBLINK		(0x1 << 23)	/* correlated push-down (per-row bind); mutually exclusive with XASL_DBLINK_CURSOR_REWIND */
#define XASL_NL_SEMIJOIN		(0x1 << 24)	/* this scan proc is the inner of a NL semi join (first-match) */
#define XASL_NL_ANTIJOIN		(0x1 << 25)	/* this scan proc is the inner of a NL anti join (zero-match) */
#define XASL_LIST_BACKWARD		(0x1 << 26)	/* this proc's list file is scanned backward by its MERGELIST_PROC parent or cloned as-is into a top-most UNION_PROC's result */
#define XASL_NO_MEMOIZE		(0x1 << 27)	/* the optimizer found that memoizing this NL inner would not pay off */
#define XASL_NL_FOLLOWING_JOIN		(0x1 << 28)	/* this scan proc is a partitioned NL inner, or comes after one or after a
							 * NL semi/anti inner in the scan chain: driven per outer row */
#define XASL_HASH_PROBE_EXCHANGE_ELIGIBLE (0x1 << 29)	/* scan chain has TARGET_HASH_PROBE and passes px_scan worker-safety rules
							 * for adaptive serial-to-parallel probe exchange promotion */
#define XASL_OUTPUT_READS_SCAN		(0x1 << 30)	/* a BUILDVALUE whose output reads a column of its scans (pt_buildvalue_output_reads_scan ()) */
#define XASL_NO_ROW_BATCH		(0x1u << 31)	/* the block evaluates an expression whose value changes from row to row (pt_is_result_reuse_safe ()): its scans hold no rows to join later */
#define XASL_NO_HASH_LOOKUP		((INT64) 1 << 32)	/* IN lookups read this subquery's list without a hash */

#define XASL_IS_FLAGED(x, f)        (((x)->flag & (INT64) (f)) != 0)
#define XASL_IS_NL_SEMI_OR_ANTI(x)  (((x)->flag & (INT64) (XASL_NL_SEMIJOIN | XASL_NL_ANTIJOIN)) != 0)
/* driven per outer row instead of by the scan block iterator: a NL semi/anti inner and every scan proc after it */
#define XASL_IS_PER_OUTER_ROW(x)    (((x)->flag & (INT64) (XASL_NL_SEMIJOIN | XASL_NL_ANTIJOIN | XASL_NL_FOLLOWING_JOIN)) != 0)
#define IS_DBLINK_CURSOR_REWIND_XASL(x)     XASL_IS_FLAGED ((x), XASL_DBLINK_CURSOR_REWIND)
#define IS_CORR_DBLINK_XASL(x)		XASL_IS_FLAGED ((x), XASL_CORR_DBLINK)
#define XASL_SET_FLAG(x, f)         (x)->flag |= (INT64) (f)

/* qfile_open_list () backward-scan flag: set for the top-most XASL's result or a MERGELIST_PROC child list. */
#define XASL_LIST_BACKWARD_FLAG(x) \
  ((XASL_IS_FLAGED ((x), XASL_TOP_MOST_XASL) || XASL_IS_FLAGED ((x), XASL_LIST_BACKWARD)) ? QFILE_FLAG_BACKWARD : 0)
#define XASL_CLEAR_FLAG(x, f)       (x)->flag &= ~(INT64) (f)

#define EXECUTE_REGU_VARIABLE_XASL(thread_p, r, v) \
  do \
    { \
      XASL_NODE *_x = (r)->xasl; \
      \
      /* check for xasl node */ \
      if (_x) \
	{ \
	  if (XASL_IS_FLAGED (_x, XASL_LINK_TO_REGU_VARIABLE)) \
	    { \
	      /* clear correlated subquery list files */ \
	      if (IS_XASL_INITIAL_STATUS((_x)->status)) \
		{ \
		  /* a nested statement starts with no heap or B-tree page held: it may wait for a page, a lock or \
		   * another thread (CBRD-28426) */ \
		  assert (!pgbuf_holds_heap_or_btree_page (thread_p)); \
		  /* execute xasl query */ \
		  if (_x->sub_xasl_id) \
		    { \
		      /* execute xasl for subquery's result-cache */ \
		      if (qexec_execute_subquery_for_result_cache ((thread_p), _x, (v)->xasl_state) != NO_ERROR) \
			{ \
			  _x->status = XASL_FAILURE; \
			} \
		      /* fetch the single tuple from list_id */ \
		      else \
		        { \
			  if (_x->single_tuple) \
			    { \
		              if (qdata_get_single_tuple_from_list_id ((thread_p), _x->list_id, _x->single_tuple) != NO_ERROR) \
			        { \
		                  _x->status = XASL_FAILURE; \
			        } \
		              else \
			        { \
		                  (r)->value.dbvalptr = _x->single_tuple->valp->val; \
			        } \
			    } \
		        } \
		    } \
		  else if (qexec_execute_mainblock ((thread_p), _x, (v)->xasl_state, NULL) != NO_ERROR) \
		    { \
		      (_x)->status = XASL_FAILURE; \
		    } \
		} \
	    } \
	  else \
	    { \
	      /* currently, not-supported unknown case */ \
	      (_x)->status = XASL_FAILURE; /* return error */ \
	    } \
	} \
    } \
  while (0)

#define CHECK_REGU_VARIABLE_XASL_STATUS(r) \
    ((r)->xasl != NULL ? ((r)->xasl)->status : XASL_SUCCESS)

#define QPROC_IS_INTERPOLATION_FUNC(func_p) \
  (((func_p)->function == PT_MEDIAN) \
   || ((func_p)->function == PT_PERCENTILE_CONT) \
   || ((func_p)->function == PT_PERCENTILE_DISC))

/*
 * CBRD-27583: the terms an ORDERBY_NUM predicate's upper bound comes from (qexec_get_orderbynum_upper_bound):
 * the comparisons of its AND tree's leaves of ORDERBY_NUM () (a constant) with a value, a host variable or an
 * expression, on either side. xasl_rownum_comparison gives the bound and the relation with the bound on the
 * right, NULL for another term, and xasl_orderbynum_upper_bound keeps < and <= of them, while > and >= give a lower
 * bound (qexec_get_rownum_lower_bound). The compiler decides the operand coercion of bound - 1 of each <
 * (xasl_for_each_orderbynum_less_than, in that order), which the stream carries after the predicate with their
 * count. The compiler, unpack and the execution pick the terms with these two functions alone, which is why they pick
 * the same terms (unpack checks the count).
 */
inline REGU_VARIABLE *
xasl_rownum_comparison (const PRED_EXPR * pred, REL_OP * op)
{
  if (pred == NULL || op == NULL)
    {
      return NULL;
    }

  if (pred->type != T_EVAL_TERM || pred->pe.m_eval_term.et_type != T_COMP_EVAL_TERM)
    {
      return NULL;
    }

  const COMP_EVAL_TERM *term = &pred->pe.m_eval_term.et.et_comp;
  if (term->lhs == NULL || term->rhs == NULL)
    {
      /* Unary comparison terms such as R_NULL (IS NULL) or R_EXISTS have rhs == NULL. */
      return NULL;
    }

  REGU_VARIABLE *bound_regu = term->rhs;
  *op = term->rel_op;

  if (term->lhs->type != TYPE_CONSTANT)
    {
      /* The bound is on the left: normalize to `rownum <op> bound`. */
      if (term->rhs->type != TYPE_CONSTANT)
	{
	  return NULL;
	}

      bound_regu = term->lhs;
      switch (*op)
	{
	case R_GT:
	  *op = R_LT;
	  break;

	case R_GE:
	  *op = R_LE;
	  break;

	case R_LT:
	  *op = R_GT;
	  break;

	case R_LE:
	  *op = R_GE;
	  break;

	default:
	  *op = R_NONE;
	  break;
	}
    }

  if (bound_regu->type != TYPE_POS_VALUE && bound_regu->type != TYPE_DBVAL && bound_regu->type != TYPE_INARITH)
    {
      return NULL;
    }

  return bound_regu;
}

inline REGU_VARIABLE *
xasl_orderbynum_upper_bound (const PRED_EXPR * pred, REL_OP * op)
{
  REGU_VARIABLE *bound_regu = xasl_rownum_comparison (pred, op);
  return bound_regu != NULL && (*op == R_LT || *op == R_LE) ? bound_regu : NULL;
}

/* *INDENT-OFF* */
template <typename PRED, typename VISIT>
inline void
xasl_for_each_orderbynum_upper_bound (PRED * pred, VISIT && visit)
{
  if (pred == NULL)
    {
      return;
    }
  if (pred->type == T_PRED && pred->pe.m_pred.bool_op == B_AND)
    {
      xasl_for_each_orderbynum_upper_bound (pred->pe.m_pred.lhs, visit);
      xasl_for_each_orderbynum_upper_bound (pred->pe.m_pred.rhs, visit);
      return;
    }
  REL_OP op;
  const REGU_VARIABLE *bound = xasl_orderbynum_upper_bound (pred, &op);
  if (bound != NULL)
    {
      visit (&pred->pe.m_eval_term.et.et_comp, bound, op);
    }
}

template <typename PRED, typename VISIT>
inline void
xasl_for_each_orderbynum_less_than (PRED * pred, VISIT && visit)
{
  /* *INDENT-OFF* */
  xasl_for_each_orderbynum_upper_bound (pred, [&visit] (auto * term, const REGU_VARIABLE * bound, REL_OP op)
    {
      if (op == R_LT)
	{
	  visit (term, bound);
	}
    });
  /* *INDENT-ON* */
}

/* *INDENT-ON* */

 /* pseudocolumns offsets in tuple (from end) */
#define	PCOL_ISCYCLE_TUPLE_OFFSET	1
#define	PCOL_ISLEAF_TUPLE_OFFSET	2
#define	PCOL_LEVEL_TUPLE_OFFSET		3
#define	PCOL_PARENTPOS_TUPLE_OFFSET	4
#define	PCOL_FIRST_TUPLE_OFFSET		PCOL_PARENTPOS_TUPLE_OFFSET

/* XASL FILE IDENTIFICATION */

#define XASL_ID_SET_NULL(X) \
  do \
    { \
      (X)->sha1.h[0] = 0; \
      (X)->sha1.h[1] = 0; \
      (X)->sha1.h[2] = 0; \
      (X)->sha1.h[3] = 0; \
      (X)->sha1.h[4] = 0; \
      (X)->cache_flag = 0; \
      (X)->time_stored.sec = 0; \
      (X)->time_stored.usec = 0; \
    } \
  while (0)

#define XASL_ID_IS_NULL(X) (((XASL_ID *) (X) != NULL) && (X)->time_stored.sec == 0)

#define XASL_ID_COPY(X1, X2) \
  do \
    { \
      (X1)->sha1 = (X2)->sha1; \
      (X1)->time_stored = (X2)->time_stored; \
      /* Do not copy cache_flag. */ \
    } \
  while (0)

/* do not compare with X.time_stored */
#define XASL_ID_EQ(X1, X2) \
    ((X1) == (X2) \
     || (SHA1Compare (&(X1)->sha1, &(X2)->sha1) == 0 \
         && (X1)->time_stored.sec == (X2)->time_stored.sec \
         && (X1)->time_stored.usec == (X2)->time_stored.usec))

#define OR_XASL_ID_SIZE (OR_SHA1_SIZE + OR_CACHE_TIME_SIZE)

/* pack XASL_ID */
#define OR_PACK_XASL_ID(PTR, X) \
  do \
    { \
      assert ((X) != NULL); \
      PTR = or_pack_sha1 (PTR, &(X)->sha1); \
      OR_PACK_CACHE_TIME (PTR, &(X)->time_stored); \
    } \
  while (0)

/* unpack XASL_ID */
#define OR_UNPACK_XASL_ID(PTR, X) \
  do \
    { \
      assert ((X) != NULL); \
      PTR = or_unpack_sha1 (PTR, &(X)->sha1); \
      OR_UNPACK_CACHE_TIME (PTR, &((X)->time_stored)); \
    } \
  while (0)

/************************************************************************/
/* XASL stream                                                          */
/************************************************************************/

/* this must be non-0 and probably should be word aligned */
#define XASL_STREAM_HEADER 8

typedef struct xasl_stream XASL_STREAM;
struct xasl_stream
{
  XASL_ID *xasl_id;
  XASL_NODE_HEADER *xasl_header;

  char *buffer;
  int buffer_size;

  struct xasl_stmt_info *stmt_info;	/* requested by prepare when not NULL (xasl_stream.hpp) */
};

#define XASL_STREAM_HEADER_PTR(stream) \
    ((char *) (stream))
#define GET_XASL_STREAM_HEADER_SIZE(stream) \
    (*((int *) XASL_STREAM_HEADER_PTR(stream)))
#define SET_XASL_STREAM_HEADER_SIZE(stream, size) \
    (*((int *) XASL_STREAM_HEADER_PTR(stream)) = (size))
#define GET_XASL_STREAM_HEADER_DATA(stream) \
    ((char *) XASL_STREAM_HEADER_PTR(stream) + sizeof(int))
#define SET_XASL_STREAM_HEADER_DATA(stream, data, size) \
    SET_XASL_STREAM_HEADER_SIZE(stream, size); \
    (void) memcpy((void *) GET_XASL_STREAM_HEADER_DATA(stream), \
                  (void *) (data), (size_t) (size))

#define XASL_STREAM_BODY_PTR(stream) \
    (GET_XASL_STREAM_HEADER_DATA(stream) + GET_XASL_STREAM_HEADER_SIZE(stream))
#define GET_XASL_STREAM_BODY_SIZE(stream) \
    (*((int *) XASL_STREAM_BODY_PTR(stream)))
#define SET_XASL_STREAM_BODY_SIZE(stream, size) \
    (*((int *) XASL_STREAM_BODY_PTR(stream)) = (size))
#define GET_XASL_STREAM_BODY_DATA(stream) \
    ((char *) XASL_STREAM_BODY_PTR(stream) + sizeof(int))
#define SET_XASL_STREAM_BODY_DATA(stream, data, size) \
    (void) memcpy((void *) GET_XASL_STREAM_BODY_DATA(stream), \
                  (void *) (data), (size_t) (size))

#define GET_XASL_HEADER_CREATOR_OID(header) \
    ((OID *) header)
#define SET_XASL_HEADER_CREATOR_OID(header, oid) \
    (*((OID *) header) = *(oid))
#define GET_XASL_HEADER_N_OID_LIST(header) \
    (*((int *) ((char *) (header) + sizeof(OID))))
#define SET_XASL_HEADER_N_OID_LIST(header, n) \
    (*((int *) ((char *) (header) + sizeof(OID))) = (n))
#define GET_XASL_HEADER_CLASS_OID_LIST(header) \
    ((OID *) ((char *) (header) + sizeof(OID) + sizeof(int)))
#define SET_XASL_HEADER_CLASS_OID_LIST(header, list, n) \
    (void) memcpy((void *) GET_XASL_HEADER_CLASS_OID_LIST(header), \
                  (void *) (list), (size_t) sizeof(OID) * (n))
#define GET_XASL_HEADER_REPR_ID_LIST(header) \
    ((int *) ((char *) (header) + sizeof(OID) + sizeof(int) + \
                            GET_XASL_HEADER_N_OID_LIST(header) * sizeof(OID)))
#define SET_XASL_HEADER_REPR_ID_LIST(header, list, n) \
    (void) memcpy((void *) GET_XASL_HEADER_REPR_ID_LIST(header), \
                  (void *) (list), (size_t) sizeof(int) * (n))
#define GET_XASL_HEADER_DBVAL_CNT(header) \
    (*((int *) ((char *) (header) + sizeof(OID) + sizeof(int) + \
                            GET_XASL_HEADER_N_OID_LIST(header) * sizeof(OID) + \
                            GET_XASL_HEADER_N_OID_LIST(header) * sizeof(int))))
#define SET_XASL_HEADER_DBVAL_CNT(header, cnt) \
    (*((int *) ((char *) (header) + sizeof(OID) + sizeof(int) + \
                            GET_XASL_HEADER_N_OID_LIST(header) * sizeof(OID) + \
                            GET_XASL_HEADER_N_OID_LIST(header) * sizeof(int))) = (cnt))


/************************************************************************/
/* access spec                                                          */
/************************************************************************/

typedef enum
{
  TARGET_CLASS = 1,
  TARGET_CLASS_ATTR,
  TARGET_LIST,
  TARGET_SET,
  TARGET_JSON_TABLE,
  TARGET_METHOD,
  TARGET_REGUVAL_LIST,
  TARGET_SHOWSTMT,
  TARGET_DBLINK,
  TARGET_HASH_PROBE
} TARGET_TYPE;

typedef enum
{
  ACCESS_METHOD_SEQUENTIAL,	/* sequential scan access */
  ACCESS_METHOD_INDEX,		/* indexed access */
  ACCESS_METHOD_JSON_TABLE,	/* json table scan access */
  ACCESS_METHOD_SCHEMA,		/* schema access */
  ACCESS_METHOD_SEQUENTIAL_RECORD_INFO,	/* sequential scan that will read record info */
  ACCESS_METHOD_SEQUENTIAL_PAGE_SCAN,	/* sequential scan access that only scans pages without accessing record data */
  ACCESS_METHOD_INDEX_KEY_INFO,	/* indexed access to obtain key information */
  ACCESS_METHOD_INDEX_NODE_INFO	/* indexed access to obtain b-tree node info */
    /* ACCESS_METHOD_SEQUENTIAL_SAMPLING_SCAN was removed with the query-based statistics sampling path */
} ACCESS_METHOD;

#define IS_ANY_INDEX_ACCESS(access_) \
  ((access_) == ACCESS_METHOD_INDEX || (access_) == ACCESS_METHOD_INDEX_KEY_INFO \
   || (access_) == ACCESS_METHOD_INDEX_NODE_INFO)

typedef enum
{
  NO_SCHEMA,
  INDEX_SCHEMA,
  COLUMNS_SCHEMA,
  FULL_COLUMNS_SCHEMA
} ACCESS_SCHEMA_TYPE;

typedef enum
{
  ACCESS_SPEC_FLAG_NONE = 0,
  ACCESS_SPEC_FLAG_FOR_UPDATE = 0x1,	/* used with FOR UPDATE clause. The spec that will be locked. */
  ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN = 0x1 << 1,	/* used with parallel scan. */
  ACCESS_SPEC_FLAG_NUM_PARALLEL_THREADS = 0x1 << 2,	/* used with parallel heap scan. */
  ACCESS_SPEC_FLAG_MERGEABLE_LIST = 0x1 << 3,	/* used with parallel heap scan. */
  ACCESS_SPEC_FLAG_BUILDVALUE_OPT = 0x1 << 4,	/* used with parallel heap scan buildvalue aggregate optimization. */
  ACCESS_SPEC_FLAG_ONLY_MIN_MAX_SCAN = 0x1 << 5,	/* used with min/max aggregate. */
  ACCESS_SPEC_FLAG_PRUNE_PER_ROW = 0x1 << 6,	/* a partitioned NL inner walked per outer row prunes its partitions
						 * by the outer row's join values (CBRD-27866) */
  ACCESS_SPEC_FLAG_FOR_UPDATE_UNLESS_REEVALUATED = 0x1 << 7,	/* a DML target left to the force-phase reevaluation.
								 * Locked at select, as FOR UPDATE, where it does not
								 * run: see qexec_spec_is_for_update (). */
  ACCESS_SPEC_FLAG_BITMAP_HEAP_SCAN = 0x1 << 8,	/* an index scan reads its heap rows in file order, through a bitmap
						 * of the rows the index found (CBRD-28032) */
  ACCESS_SPEC_FLAG_SHARED_VIEW_READER = 0x1 << 9,	/* reads the result of its share group's producer (CBRD-27351) */
  ACCESS_SPEC_FLAG_ONE_KEY = 0x1 << 10	/* looks up one key of a unique index: a row at most, whatever the values */
} ACCESS_SPEC_FLAG;

#define ACCESS_SPEC_IS_FLAGED(spec, f)		((ACCESS_SPEC_FLAGS(spec) & (int) (f)) != 0)

/* The table of one worker of a bitmap heap scan and its buckets take the memory of an index scan's key buffer; an
 * entry (a page number and its slot bits) is found by a 16-bit place. The scan sizes its tables with these
 * (scan_bitmap_marks::init ()), and the optimizer prices the records of a scan whose pages do not fit them
 * (qo_plan_decide_bitmap_heap_scan ()). */
#define BITMAP_HEAP_ENTRY_SIZE		88
#define BITMAP_HEAP_MAX_BUCKETS		65536
#define BITMAP_HEAP_TABLE_BUCKETS(buckets, memory) \
  do \
    { \
      (buckets) = 256; \
      while ((size_t) (buckets) < 2 * ((size_t) (memory) / 96) && (buckets) < BITMAP_HEAP_MAX_BUCKETS) \
	{ \
	  (buckets) *= 2; \
	} \
    } \
  while (0)
#define BITMAP_HEAP_TABLE_ENTRIES(memory, buckets) \
  MAX (MIN ((int) (((size_t) (memory) - MIN ((size_t) (memory), (size_t) (buckets) * sizeof (unsigned short))) \
		   / BITMAP_HEAP_ENTRY_SIZE), (int) (buckets) / 2), DISK_SECTOR_NPAGES)
#define ACCESS_SPEC_SET_FLAG(spec, f)		(ACCESS_SPEC_FLAGS(spec) |= (int) (f))
#define ACCESS_SPEC_UNSET_FLAG(spec, f)		(ACCESS_SPEC_FLAGS(spec) &= (int) ~(f))

struct cls_spec_node
{
  REGU_VARIABLE_LIST cls_regu_list_key;	/* regu list for the key filter */
  REGU_VARIABLE_LIST cls_regu_list_pred;	/* regu list for the predicate */
  REGU_VARIABLE_LIST cls_regu_list_rest;	/* regu list for rest of attrs */
  REGU_VARIABLE_LIST cls_regu_list_range;	/* regu list for range part of a condition. Used only in reevaluation
						 * at index scan */
  OUTPTR_LIST *cls_output_val_list;	/* regu list writer for val list */
  REGU_VARIABLE_LIST cls_regu_val_list;	/* regu list reader for val list */
  HFID hfid;			/* heap file identifier */
  OID cls_oid;			/* class object identifier */
  ATTR_ID *attrids_key;		/* array of attr ids from the key filter */
  HEAP_CACHE_ATTRINFO *cache_key;	/* cache for the key filter attrs */
  int num_attrs_key;		/* number of atts from the key filter */
  int num_attrs_pred;		/* number of atts from the predicate */
  ATTR_ID *attrids_pred;	/* array of attr ids from the pred */
  HEAP_CACHE_ATTRINFO *cache_pred;	/* cache for the pred attrs */
  ATTR_ID *attrids_rest;	/* array of attr ids other than pred */
  HEAP_CACHE_ATTRINFO *cache_rest;	/* cache for the non-pred attrs */
  int num_attrs_rest;		/* number of atts other than pred */
  ACCESS_SCHEMA_TYPE schema_type;	/* schema type */
  DB_VALUE **cache_reserved;	/* cache for record information */
  int num_attrs_reserved;
  REGU_VARIABLE_LIST cls_regu_list_reserved;	/* regu list for record info */
  ATTR_ID *attrids_range;	/* array of attr ids from the range filter. Used only in reevaluation at index scan */
  HEAP_CACHE_ATTRINFO *cache_range;	/* cache for the range attributes. Used only in reevaluation at index scan */
  int num_attrs_range;		/* number of atts for the range filter. Used only in reevaluation at index scan */
};

struct list_spec_node
{
  REGU_VARIABLE_LIST list_regu_list_pred;	/* regu list for the predicate */
  REGU_VARIABLE_LIST list_regu_list_rest;	/* regu list for rest of attrs */
  REGU_VARIABLE_LIST list_regu_list_build;	/* regu list for hash build */
  REGU_VARIABLE_LIST list_regu_list_probe;	/* regu list for hash probe */
  int hash_list_scan_yn;	/* Is hash list scan possible? */
  XASL_NODE *xasl_node;		/* the XASL node that contains the list file identifier */
};

struct showstmt_spec_node
{
  SHOWSTMT_TYPE show_type;	/* show statement type */
  REGU_VARIABLE_LIST arg_list;	/* show statement args */
};

struct set_spec_node
{
  REGU_VARIABLE_LIST set_regu_list;	/* regulator variable list */
  REGU_VARIABLE *set_ptr;	/* set regu variable */
};

struct method_spec_node
{
  REGU_VARIABLE_LIST method_regu_list;	/* regulator variable list */
  XASL_NODE *xasl_node;		/* the XASL node that contains the */
  /* list file ID for the method */
  /* arguments */
  PL_SIGNATURE_ARRAY_TYPE *sig_array;	/* method signature array */
};

struct dblink_spec_node
{
  REGU_VARIABLE_LIST dblink_regu_list_pred;	/* regu list for the predicate */
  REGU_VARIABLE_LIST dblink_regu_list_rest;	/* regu list for rest of attrs */
  int corr_key_count;		/* correlated push-down key count; 0 if unused */
  REGU_VARIABLE_LIST corr_key_regu_list;	/* outer-column bind regs (list chain); owned by XASL heap */
  int host_var_count;		/* host variable count for dblink spec */
  int *host_var_index;		/* host variable indexes for dblink spec */
  char *conn_url;		/* connection URL for remote DB server */
  char *conn_user;		/* user name for remote DB server */
  char *conn_password;		/* password for remote user */
  char *conn_sql;		/* SQL command text for remote database */
};

struct hash_probe_spec_node
{
  XASL_NODE *build_xasl;	/* corresponding HASHBUILD_PROC on this probe SCAN_PROC's aptr_list */
  JOIN_TYPE join_type;		/* JOIN_INNER, JOIN_LEFT, JOIN_SEMI, JOIN_ANTI */
  bool swapped;			/* true if plan_generation swapped outer and inner */
  int key_cnt;			/* number of equi-join keys (> 0) */
  REGU_VARIABLE_LIST probe_key_list;	/* key_cnt probe key expressions over upstream val_lists */
  int build_val_cnt;		/* number of columns in probe SCAN_PROC's val_list */
  int *build_val_pos;		/* [build_val_cnt] build tuple column index for each val_list cell */
#if defined (SERVER_MODE) || defined (SA_MODE)
  struct hjoin_key_domain *key_domains;	/* [key_cnt] resolved at unpack (stx_alloc_struct) */
  struct hjoin_probe_state *probe_state;	/* runtime probe cursor + probe_spill[P] (owned) */
  HASHPROBE_STATS stats;	/* trace counters */
#endif				/* defined (SERVER_MODE) || defined (SA_MODE) */
};

struct reguval_list_spec_node
{
  VALPTR_LIST *valptr_list;	/* point to xasl.outptr_list */
};

union hybrid_node
{
  CLS_SPEC_TYPE cls_node;	/* class specification */
  LIST_SPEC_TYPE list_node;	/* list specification */
  SHOWSTMT_SPEC_TYPE showstmt_node;	/* show stmt specification */
  SET_SPEC_TYPE set_node;	/* set specification */
  METHOD_SPEC_TYPE method_node;	/* method specification */
  DBLINK_SPEC_TYPE dblink_node;	/* dblink specification */
  HASH_PROBE_SPEC_TYPE hash_probe_node;	/* streaming hash join probe specification */
  REGUVAL_LIST_SPEC_TYPE reguval_list_node;	/* reguval_list specification */
  json_table_spec_node json_table_node;	/* json_table specification */
};				/* class/list access specification */

/*
 * Macros for easier handling of the ACCESS_SPEC_TYPE members.
 */

#define ACCESS_SPEC_CLS_SPEC(ptr) \
        ((ptr)->s.cls_node)

#define ACCESS_SPEC_CLS_REGU_LIST(ptr) \
        ((ptr)->s.cls_node.cls_regu_list)

#define ACCESS_SPEC_HFID(ptr) \
        ((ptr)->s.cls_node.hfid)

#define ACCESS_SPEC_CLS_OID(ptr) \
        ((ptr)->s.cls_node.cls_oid)

#define ACCESS_SPEC_LIST_SPEC(ptr) \
        ((ptr)->s.list_node)

#define ACCESS_SPEC_SHOWSTMT_SPEC(ptr) \
        ((ptr)->s.showstmt_node)

#define ACCESS_SPEC_RLIST_SPEC(ptr) \
        ((ptr)->s.reguval_list_node)

#define ACCESS_SPEC_LIST_REGU_LIST(ptr) \
        ((ptr)->s.list_node.list_regu_list)

#define ACCESS_SPEC_XASL_NODE(ptr) \
        ((ptr)->s.list_node.xasl_node)

#define ACCESS_SPEC_LIST_ID(ptr) \
        (ACCESS_SPEC_XASL_NODE(ptr)->list_id)

#define ACCESS_SPEC_CONNECT_BY_LIST_ID(ptr) \
        (ACCESS_SPEC_XASL_NODE(ptr)->proc.connect_by.input_list_id)

#define ACCESS_SPEC_RLIST_VALPTR_LIST(ptr) \
        ((ptr)->s.reguval_list_node.valptr_list)

#define ACCESS_SPEC_SET_SPEC(ptr) \
        ((ptr)->s.set_node)

#define ACCESS_SPEC_SET_PTR(ptr) \
        ((ptr)->s.set_node.set_ptr)

#define ACCESS_SPEC_SET_REGU_LIST(ptr) \
        ((ptr)->s.set_node.set_regu_list)

#define ACCESS_SPEC_METHOD_SPEC(ptr) \
        ((ptr)->s.method_node)

#define ACCESS_SPEC_JSON_TABLE_SPEC(ptr) \
        ((ptr)->s.json_table_node)

#define ACCESS_SPEC_METHOD_XASL_NODE(ptr) \
        ((ptr)->s.method_node.xasl_node)

#define ACCESS_SPEC_METHOD_REGU_LIST(ptr) \
        ((ptr)->s.method_node.method_regu_list)

#define ACCESS_SPEC_METHOD_SIG_ARRAY(ptr) \
        ((ptr)->s.method_node.sig_array)

#define ACCESS_SPEC_METHOD_LIST_ID(ptr) \
        (ACCESS_SPEC_METHOD_XASL_NODE(ptr)->list_id)

#define ACCESS_SPEC_JSON_TABLE_ROOT_NODE(ptr) \
        ((ptr)->s.json_table_node.m_root_node)

#define ACCESS_SPEC_JSON_TABLE_REGU_VAR(ptr) \
        ((ptr)->s.json_table_node.m_json_reguvar)

#define ACCESS_SPEC_JSON_TABLE_M_NODE_COUNT(ptr) \
        ((ptr)->s.json_table_node.m_node_count)

#define ACCESS_SPEC_DBLINK_SPEC(ptr) \
	((ptr)->s.dblink_node)

#define ACCESS_SPEC_DBLINK_XASL_NODE(ptr) \
	((ptr)->s.dblink_node.xasl_node)

#define ACCESS_SPEC_DBLINK_LIST_ID(ptr) \
	(ACCESS_SPEC_DBLINK_XASL_NODE(ptr)->list_id)

#define ACCESS_SPEC_HASH_PROBE_SPEC(ptr) \
	((ptr)->s.hash_probe_node)

#define ACCESS_SPEC_FLAGS(ptr) \
	((ptr)->flags)

#if defined (SERVER_MODE) || defined (SA_MODE)
struct orderby_stat
{
  struct timeval orderby_time;
  bool orderby_filesort;
  bool orderby_topnsort;
  UINT64 orderby_pages;
  UINT64 orderby_ioreads;
  int parallel_num;
  UINT64 px_min_orderby_time;
  UINT64 px_max_orderby_time;
  UINT64 px_min_orderby_pages;
  UINT64 px_max_orderby_pages;
  UINT64 px_min_orderby_ioreads;
  UINT64 px_max_orderby_ioreads;
};

struct groupby_stat
{
  struct timeval groupby_time;
  UINT64 groupby_pages;
  UINT64 groupby_ioreads;
  int rows;
  INT64 read_rows;
  AGGREGATE_HASH_STATE groupby_hash;
  int groupby_hash_merge_parts;	/* partitions of the hash merge of the leftovers (qexec_gby_hash_merge ()), or 0 */
  int groupby_hash_merge_levels;	/* 2 when a partition of the merge was split once more, else 1 */
  int groupby_hash_merge_sorted;	/* the partitions of the merge left to the sort as they were */
  const char *groupby_hash_merge_skip;	/* why the hash merge left the leftovers to the sort (qexec_gby_hash_merge ():
					 * the decision its estimate of the groups made), or NULL -- a static string */
  int groupby_hash_merge_workers;	/* the workers that merged the partitions (qexec_gby_px_merge ()), or 0: printed
					 * with the partition count; parallel_num counts the same workers then */
  const char *groupby_hash_merge_why;	/* why no worker merged them, when they were to */
  struct timeval groupby_hash_merge_finish_time;	/* the leader's finish of the groups the workers merged (HAVING,
							 * the output list: qexec_gby_px_finish ()), after their rounds */
  INT64 groupby_hash_merge_finish_groups;	/* those groups */
  /* the page batch's hash GROUP BY node of the serial scan (qexec_batch_gby_consume ()): the rows it took, of which it handed some to the row path's table call (the rest it accumulated from
   * its cache of groups), the groups the cache took in, its flushes and clears, and its own time -- the row path's
   * calls are in groupby_time */
  INT64 batch_rows;
  INT64 batch_rows_rowpath;
  INT64 batch_groups_cached;
  INT64 batch_flushes;
  INT64 batch_clears;
  struct timeval batch_time;
  bool run_groupby;
  bool groupby_sort;
  int parallel_num;		/* the workers of the stage that ran in parallel: the sort of the leftovers
				 * (sort_end_parallelism ()) or their hash merge (qexec_gby_px_merge ()); below, the range
				 * over those workers */
  UINT64 px_min_groupby_time;	/* ms: the sort's run, or the merge's two rounds */
  UINT64 px_max_groupby_time;
  UINT64 px_min_groupby_pages;	/* sort data pages, or the temporary list pages a merge worker wrote */
  UINT64 px_max_groupby_pages;
  UINT64 px_min_groupby_ioreads;	/* sort I/O pages, or the pages a merge worker read from disk */
  UINT64 px_max_groupby_ioreads;
};

struct analytic_stat
{
  struct timeval analytic_time;
  UINT64 analytic_pages;
  UINT64 analytic_ioreads;
  int rows;
  bool analytic_stopkey;
  bool analytic_sort;
  int parallel_num;
  UINT64 px_min_analytic_time;
  UINT64 px_max_analytic_time;
  UINT64 px_min_analytic_pages;
  UINT64 px_max_analytic_pages;
  UINT64 px_min_analytic_ioreads;
  UINT64 px_max_analytic_ioreads;
  struct analytic_stat *next;
};

struct xasl_stat
{
  struct timeval elapsed_time;
  UINT64 fetches;
  UINT64 ioreads;
  UINT64 fetch_time;
};

struct func_stat
{
  UINT64 time;
  UINT64 fetches;
  UINT64 ioreads;
  UINT64 calls;
};

struct memoize_stat
{
  struct timeval elapsed_time;
  UINT64 hit;
  UINT64 miss;
  UINT64 size;			/* bytes */
  bool disabled;
};

/* top-n sorting object */
struct topn_tuples
{
  SORT_LIST *sort_items;	/* sort items position in tuple and sort order */
  const TP_DOMAIN **sort_domains;	/* per sort item: the domain its values compare in - the plan's for a variable
					 * one - or NULL where the values' types resolve */
  struct binary_heap *heap;	/* heap used to hold top-n tuples */
  TOPN_TUPLE *tuples;		/* actual tuples stored in memory */
  int values_count;		/* number of values in a tuple */
  UINT64 total_size;		/* size in bytes of stored tuples */
  UINT64 max_size;		/* maximum size which tuples may occupy */
};

struct topn_tuple
{
  DB_VALUE *values;		/* tuple values */
  int values_size;		/* total size in bytes occupied by the objects stored in the values array */
};

struct partition_spec_node
{
  OID oid;			/* class oid */
  HFID hfid;			/* class hfid */
  BTID btid;			/* index id */
  PARTITION_SPEC_TYPE *next;	/* next partition */
  int pos;			/* position among the class's partitions (pruningset_to_spec_list ()) */
  bool row_pruned;		/* left out for the current outer row (partition_prune_spec_for_row ()) */
  bool btid_int_cached;		/* btid_int is read from the partition's root page (scan_switch_index_partition ()) */
  bool scan_locked;		/* an index scan switched to this partition holds its IS_LOCK */
  BTID_INT btid_int;		/* the B+tree header of btid, for an index scan switched to this partition */
  SCAN_STATS scan_stats;
  const char *batch_why_not;	/* the page batch's last reason on this partition's heap scan (trace) */
  /* this partition's page bitmap between its scan's opens of one execution, as the access spec's page_list_keep */
  FILE_FTAB_COLLECTOR page_list_keep;
  unsigned int page_list_keep_snapshot;
  int page_list_keep_npages;
};
#endif /* defined (SERVER_MODE) || defined (SA_MODE) */

struct access_spec_node
{
  TARGET_TYPE type;		/* target class or list */
  ACCESS_METHOD access;		/* access method */
  INDX_INFO *indexptr;		/* index info if index accessing */
  BTID btid;
  PRED_EXPR *where_key;		/* key filter expression */
  PRED_EXPR *where_pred;	/* predicate expression */
  PRED_EXPR *where_range;	/* used in mvcc UPDATE/DELETE reevaluation */
  HYBRID_NODE s;		/* class/list access specification */
  QPROC_SINGLE_FETCH single_fetch;	/* open scan in single fetch mode */
  DB_VALUE *s_dbval;		/* single fetch mode db_value */
  ACCESS_SPEC_TYPE *next;	/* next access specification */
  int pruning_type;		/* how pruning should be performed on this access spec performed */
  int flags;			/* flags from ACCESS_SPEC_FLAG enum */
  int num_parallel_threads;	/* number of parallel threads for this spec */
#if defined (SERVER_MODE) || defined (SA_MODE)
  SCAN_ID s_id;			/* scan identifier */
  SCAN_BATCH_KEEP *batch_keep;	/* the page batch's plan between the scan's opens (scan_manager.h), or NULL */
  /* the heap's page bitmap between the scan's opens of one execution (scan_heap_scan_page_list ()): a scan opened
   * again under the same snapshot (a correlated subquery, once per outer row) reads it instead of the file table */
  FILE_FTAB_COLLECTOR page_list_keep;	/* partsect_ftab is NULL when nothing is kept */
  HFID page_list_keep_hfid;	/* the heap it lists (a partition's bitmap is kept in its partition_spec_node) */
  unsigned int page_list_keep_snapshot;	/* the snapshot build it follows (MVCC_SNAPSHOT.build_serial) */
  int page_list_keep_npages;	/* its pages: the parallel decision's count */
  PARTITION_SPEC_TYPE *parts;	/* partitions of the current spec */
  PARTITION_SPEC_TYPE *curent;	/* current partition */
  struct pruning_context *row_pruning;	/* pruning by the outer row's join values, loaded on its first row, or NULL */
  bool row_rewind_pending;	/* rewound for a new outer row, its partition not opened yet (qexec_open_row_partition ()) */
  bool grouped_scan;		/* grouped or regular scan? it is never true!!! */
  bool fixed_scan;		/* scan pages are kept fixed? */
  bool cached_scan;		/* runtime-only cached-scan activation; not serialized */
  bool pruned;			/* true if partition pruning has been performed */
  bool clear_value_at_clone_decache;	/* true, if need to clear s_dbval at clone decache */
  char *px_expr_compile_dump;	/* ;plan detail: the EXPR_COMPILE lines of a parallel worker that ran this scan's node, or
				 * NULL (xasl_merge_stats ()) */
#endif				/* #if defined (SERVER_MODE) || defined (SA_MODE) */
};
// *INDENT-OFF*
namespace parallel_query_execute
{
  class query_executor;
}
namespace memoize
{
  class storage;
}
// *INDENT-ON*
struct xasl_node
{
  XASL_NODE_HEADER header;	/* XASL header */
  XASL_NODE *next;		/* next XASL block */
  PROC_TYPE type;		/* XASL type */
  INT64 flag;			/* flags */
  QFILE_LIST_ID *list_id;	/* list file identifier */
  SORT_LIST *after_iscan_list;	/* sorting fields */
  SORT_LIST *orderby_list;	/* sorting fields */
  PRED_EXPR *ordbynum_pred;	/* orderby_num() predicate */
  DB_VALUE *ordbynum_val;	/* orderby_num() value result */
  REGU_VARIABLE *orderby_limit;	/* the limit to use in top K sorting. Computed from [ordby_num < X] clauses */
#if defined (SERVER_MODE) || defined (SA_MODE)
  TP_VALUE_CONVERTER orderby_limit_conv;	/* CBRD-27583: orderby_limit's converter into BIGINT, found at
						 * unpack from its domain; not serialized */
#endif				/* defined (SERVER_MODE) || defined (SA_MODE) */
  int ordbynum_flag;		/* stop or continue ordering? */
  QUERY_OPTIONS option;		/* UNIQUE option */
  /* CBRD-28839: an ORDER BY block with a row limit that keeps the output items holding a correlated subquery away
   * from its sort. outptr_list, what the scan writes and the sort reads, then holds a NULL in the place of each
   * such item and, after the block's own columns, the columns those items read. Once the sort and the limit are
   * done, each row left is read back by ordby_post_regu_list (into the slots the items and their subqueries read
   * and into those of the columns kept as they are) and ordby_post_outptr_list writes the block's list, whose
   * columns are the ones the block would have written without this (qexec_orderby_post_output ()). Both are NULL
   * for a block that evaluates all its output at the row. */
  OUTPTR_LIST *ordby_post_outptr_list;
  REGU_VARIABLE_LIST ordby_post_regu_list;

  VAL_LIST *single_tuple;	/* single tuple result */

  /* predicate-operand regu owning this uncorrelated scalar subquery (NULL otherwise);
   * gates the precompute/inject/checker-relax path. */
  REGU_VARIABLE *precomp_owner_regu;
  /* enclosing query block whose aptr_list holds precomputed subqueries shared with this split subplan
   * (e.g. HASHBUILD_PROC, MERGELIST_PROC input, derived table), set at compile time and serialized. */
  struct xasl_node *precomp_parent;

  OUTPTR_LIST *outptr_list;	/* output pointer list */
  SELUPD_LIST *selected_upd_list;	/* click counter related */
  ACCESS_SPEC_TYPE *spec_list;	/* access spec. list */
  ACCESS_SPEC_TYPE *merge_spec;	/* merge spec. node */
  VAL_LIST *val_list;		/* output-value list */
  VAL_LIST *merge_val_list;	/* value list for the merge spec */
  XASL_NODE *aptr_list;		/* CTEs and uncorrelated subquery. CTEs are guaranteed always before the subqueries */
  XASL_NODE *bptr_list;		/* OBJFETCH_PROC list */
  XASL_NODE *dptr_list;		/* corr. subquery list */
  PRED_EXPR *during_join_pred;	/* during-join predicate */
  PRED_EXPR *after_join_pred;	/* after-join predicate */
  PRED_EXPR *if_pred;		/* if predicate */
  PRED_EXPR *instnum_pred;	/* inst_num() predicate */
  DB_VALUE *instnum_val;	/* inst_num() value result */
  DB_VALUE *save_instnum_val;	/* inst_num() value kept after being substi- tuted for ordbynum_val; */
  REGU_VARIABLE *limit_offset;	/* offset of limit clause */
  REGU_VARIABLE *limit_row_count;	/* the record count from limit clause */
  /* CBRD-27583: the row count's comparison with an INT 0, decided at unpack; not serialized */
  const struct DOMAIN_COMPARE *limit_compare;
  XASL_NODE *fptr_list;		/* after OBJFETCH_PROC list */
  XASL_NODE *scan_ptr;		/* SCAN_PROC pointer */

  XASL_NODE *connect_by_ptr;	/* CONNECT BY xasl pointer */
  DB_VALUE *level_val;		/* LEVEL value result */
  REGU_VARIABLE *level_regu;	/* regu variable used for fetching level_val from tuple; not to be confused with the
				 * LEVEL expr regu var from select list or where preds! */
  DB_VALUE *isleaf_val;		/* CONNECT_BY_ISLEAF value result */
  REGU_VARIABLE *isleaf_regu;	/* CONNECT_BY_ISLEAF regu variable */
  DB_VALUE *iscycle_val;	/* CONNECT_BY_ISCYCLE value result */
  REGU_VARIABLE *iscycle_regu;	/* CONNECT_BY_ISCYCLE regu variable */

  ACCESS_SPEC_TYPE *curr_spec;	/* current spec. node */
  int instnum_flag;		/* stop or continue scan? */
  bool is_single_tuple;		/* single tuple subquery? */
  bool iscan_oid_order;
  DB_BIGINT instnum_lower_bound;	/* instnum_pred is false up to this INST_NUM () (qexec_init_instnum_val) */
  DB_BIGINT instnum_upper_bound;	/* and false after this one, DB_BIGINT_MAX if unknown (qexec_init_instnum_val) */

  SCAN_OPERATION_TYPE scan_op_type;	/* scan type */
  int upd_del_class_cnt;	/* number of classes affected by update or delete (used only in case of UPDATE or
				 * DELETE in the generated SELECT statement) */
  int mvcc_reev_extra_cls_cnt;	/* number of extra OID - CLASS_OID pairs added to the select list in case of
				 * UPDATE/DELETE in MVCC */
  int sub_host_var_count;	/* for subquery's host variable count */
  XASL_ID *sub_xasl_id;		/* for cached subquery */
  int *sub_host_var_index;	/* for subquery's host variable index */
  int sub_cache_ref_count;	/* for subquery's result-cache ref. count */

#if defined (ENABLE_COMPOSITE_LOCK)
  /* note: upon reactivation, you may face header cross reference issues */
  LK_COMPOSITE_LOCK composite_lock;	/* flag and lock block for composite locking for queries which obtain candidate
					 * rows for updates/deletes. */
#endif				/* defined (ENABLE_COMPOSITE_LOCK) */
  union
  {
    UNION_PROC_NODE union_;	/* UNION_PROC, DIFFERENCE_PROC, INTERSECTION_PROC */
    FETCH_PROC_NODE fetch;	/* OBJFETCH_PROC */
    BUILDLIST_PROC_NODE buildlist;	/* BUILDLIST_PROC */
    BUILDVALUE_PROC_NODE buildvalue;	/* BUILDVALUE_PROC */
    MERGELIST_PROC_NODE mergelist;	/* MERGELIST_PROC */
    HASHBUILD_PROC_NODE hashbuild;	/* HASHBUILD_PROC */
    UPDATE_PROC_NODE update;	/* UPDATE_PROC */
    INSERT_PROC_NODE insert;	/* INSERT_PROC */
    DELETE_PROC_NODE delete_;	/* DELETE_PROC */
    CONNECTBY_PROC_NODE connect_by;	/* CONNECTBY_PROC */
    MERGE_PROC_NODE merge;	/* MERGE_PROC */
    CTE_PROC_NODE cte;		/* CTE_PROC */
  } proc;

  /* XASL cache related information */
  OID creator_oid;		/* OID of the user who created this XASL */
  int n_oid_list;		/* size of the referenced OID list */
  int n_read_oid_list;		/* size of read_class_oid_list */
  OID *class_oid_list;		/* list of class/serial OIDs referenced in the XASL */
  int *class_locks;		/* list of locks for class_oid_list. */
  int *tcard_list;		/* list of #pages of the class OIDs */
  int stmt_flags;		/* XASL_STMT_* */
  int n_write_oid_list;		/* size of write_class_oid_list */
  OID *write_class_oid_list;	/* classes the statement writes that class_locks does not mark IX */
  OID *read_class_oid_list;	/* classes the statement reads that class_oid_list misses */
  const char *query_alias;
  int dbval_cnt;		/* number of host variables in this XASL */
  int parallelism;		/* parallelism of the query */

  SQ_CACHE *sq_cache;
  /* an NL inner's memoize key: the slots of the outer scans' columns its terms read, chosen at XASL generation;
   * NULL: not memoized, n_elements 0: reads no outer value (CBRD-27993) */
  SQ_KEY *memoize_key;

#if defined (CS_MODE) || defined (SA_MODE)
  int projected_size;		/* # of bytes per result tuple */
  double cardinality;		/* estimated cardinality of result */
  /* the cost of the plan the XASL was made from, which an outer query reads when it runs this one as its subquery
   * (qo_plan_compute_subquery_cost ()); has_plan_cost is false for an XASL made without a plan */
  bool has_plan_cost;
  double plan_cpu_cost;		/* fixed and variable CPU cost */
  double plan_io_cost;		/* fixed and variable I/O cost */
#endif

#if defined (SERVER_MODE) || defined (SA_MODE)
  ORDERBY_STATS orderby_stats;
  GROUPBY_STATS groupby_stats;
  ANALYTIC_STATS *analytic_stats;
  XASL_STATS xasl_stats;
  FUNC_STATS func_stats;
  MEMOIZE_STATS memoize_stats;	/* the parallel workers' run with the most hits (xasl_merge_stats ()) */

  TOPN_TUPLES *topn_items;	/* top-n tuples for orderby limit */

  XASL_STATUS status;		/* current status */

  bool query_in_progress;	/* flag which tells if the query is currently executing.  Used by
				 * qmgr_clear_trans_wakeup() to determine how much of the xasl tree to clean up. */
  bool next_scan_on;		/* next scan is initiated ? */
  bool next_scan_block_on;	/* next scan block is initiated ? */
  bool runs_query_per_row;	/* a row of this node may start another statement or wait for what the node does not
				 * hold (expr_xasl_node_runs_query ()): its scan keeps no page between rows. A subquery
				 * its block runs before the scans open is not counted. Decided when the block is
				 * unpacked; not serialized */
  int nl_state;			/* a scan of a batched nested-loop join: its entry goes to the row path without
				 * looking at its batch, and the outer rows left to go that way (QEXEC_NL_ROW_PATH_*,
				 * run time) */
  int max_iterations;		/* Number of maximum iterations (used during run-time for recursive CTE) */
  int executed_parallelism;	/* parallelism of the query */
  // *INDENT-OFF*
  parallel_query_execute::query_executor *px_executor;
  bool is_px_job;		/* the block above handed this node to its px_executor as a job (run time). Read only when
				 * this node has a px_executor of its own; reset when the executors are made */
  memoize::storage *memoize_storage;
  // *INDENT-ON*
  struct qexec_nl_batch *nl_batch;	/* outer rows a batched nested-loop join holds for this inner scan (run time) */
  struct qexec_sq_batch *nl_sq_batch;	/* a correlated subquery: the rows its join step holds for it (run time, not
					 * owned) */
  struct hjoin_rtf_list *rtf_list;	/* multi-stage Blocked Bloom runtime filters pushed onto this driving scan */
  struct hjoin_px_exchange *px_exchange;	/* runtime serial-to-parallel probe exchange state (when active) */
  HASH_LOOKUP_INFO *hash_lookup_info;	/* NULL unless the node is a hash lookup term's subquery or evaluates such a
					 * term */
#endif				/* defined (SERVER_MODE) || defined (SA_MODE) */
};

struct pred_expr_with_context
{
  PRED_EXPR *pred;		/* predicate expression */
  int num_attrs_pred;		/* number of atts from the predicate */
  ATTR_ID *attrids_pred;	/* array of attr ids from the pred */
  HEAP_CACHE_ATTRINFO *cache_pred;	/* cache for the pred attrs */
  XASL_UNPACK_INFO *unpack_info;	/* Buffer information. */
};
typedef struct pred_expr_with_context PRED_EXPR_WITH_CONTEXT;

/* TCARD predefined values. Set -1 for no cardinality needed or -2 to mark OID's that are not classes and actually
 * belong to serials. */
#define XASL_CLASS_NO_TCARD -1
#define XASL_SERIAL_OID_TCARD -2

/*
 * xasl_expr_share_spec () - the scan whose data filter the node's projection and aggregate operands may read the
 *			     computed values of (expr_compile.h), or NULL
 *
 * The node's single class scan with a data filter and no scan_ptr chain: a row the projection or the aggregates see
 * has then just passed that filter on the same thread.  Not a sequential scan that may run in parallel and hand its
 * rows over one by one (no MERGEABLE_LIST or BUILDVALUE_OPT, px_scan_checker.cpp): its workers run the filter, and
 * the leader that projects the rows would read slots its own filter never wrote for them.  The XASL generation, which
 * writes the programs' images (xts_save_xasl_node ()), and the server, which binds them (qexec_set_expr_share_spec ()),
 * both ask here, over flags set when the XASL was generated.
 */
static inline ACCESS_SPEC_TYPE *
xasl_expr_share_spec (const XASL_NODE * xasl)
{
  ACCESS_SPEC_TYPE *spec = xasl->spec_list;

  if (spec == NULL || spec->next != NULL || xasl->scan_ptr != NULL || spec->type != TARGET_CLASS
      || spec->where_pred == NULL)
    {
      return NULL;
    }
  if (spec->access == ACCESS_METHOD_SEQUENTIAL && !ACCESS_SPEC_IS_FLAGED (spec, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN)
      && !ACCESS_SPEC_IS_FLAGED (spec, ACCESS_SPEC_FLAG_MERGEABLE_LIST)
      && !ACCESS_SPEC_IS_FLAGED (spec, ACCESS_SPEC_FLAG_BUILDVALUE_OPT))
    {
      return NULL;
    }
  return spec;
}

#endif /* _XASL_H_ */
