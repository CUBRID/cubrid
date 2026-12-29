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
 * csql_grammar.y - SQL grammar file
 */



%{/*%CODE_REQUIRES_START%*/
#include "json_table_def.h"
#include "parser.h"

#if 1
/* TODO: 
 *  PT_TYPE_NCHAR and PT_TYPE_VARNCHAR are no longer supported.
 *  However, the input syntax is maintained temporarily, 
 * and for this purpose it is replaced by PT_TYPE_CHAR and PT_TYPE_VARCHAR respectively.
 *  Even the Syntax needs to be cleaned up in the future.
*/
#define PT_TYPE_VARNCHAR   PT_TYPE_VARCHAR
#define PT_TYPE_NCHAR      PT_TYPE_CHAR
#endif

/*
 * The default YYLTYPE structure is extended so that locations can hold
 * context information
 */
typedef struct YYLTYPE
{

  int first_line;
  int first_column;
  int last_line;
  int last_column;
  int buffer_pos; /* position in the buffer being parsed */
  int start_line; /* line of the first token in the symbol, 0 if the symbol is empty */
  int buffer_pos_start; /* position in the buffer being parsed where the first token starts, buffer_pos if empty */

} YYLTYPE;
#define YYLTYPE_IS_DECLARED 1

typedef struct
{
  PT_NODE *c1;
  PT_NODE *c2;
} container_2;

typedef struct
{
  PT_NODE *c1;
  PT_NODE *c2;
  PT_NODE *c3;
} container_3;

typedef struct
{
  PT_NODE *c1;
  PT_NODE *c2;
  PT_NODE *c3;
  PT_NODE *c4;
} container_4;

typedef struct
{
  PT_NODE *c1;
  PT_NODE *c2;
  PT_NODE *c3;
  PT_NODE *c4;
  PT_NODE *c5;
  PT_NODE *c6;
  PT_NODE *c7;
  PT_NODE *c8;
  PT_NODE *c9;
  PT_NODE *c10;
} container_10;

typedef struct
{
  PT_NODE *c1;
  PT_NODE *c2;
  PT_NODE *c3;
  PT_NODE *c4;
  PT_NODE *c5;
  PT_NODE *c6;
  PT_NODE *c7;
  PT_NODE *c8;
  PT_NODE *c9;
  PT_NODE *c10;
  PT_NODE *c11;
} container_11;

void csql_yyerror_explicit (int line, int column);
void csql_yyerror (const char *s);

/* this block is copied verbatim into the generated csql_grammar.h,
 * so the TLS marker must be defined here for both copies */
#include "csql_parser_tls.h"

extern CSQL_PARSER_TLS int g_msg[CSQL_MSG_STACK_SIZE];
extern CSQL_PARSER_TLS int msg_ptr;
extern CSQL_PARSER_TLS int is_dblink_query_string;
extern CSQL_PARSER_TLS int expecting_pl_lang_spec;
extern CSQL_PARSER_TLS int expecting_pkg_plcsql_text;
extern CSQL_PARSER_TLS int expecting_trigger_plcsql_block;
extern int yylex(void);

static void pt_fill_conn_info_container(PARSER_CONTEXT *parser, int buffer_pos, container_10 *ctn, container_2 info);
static void pt_fill_sp_option_container(PARSER_CONTEXT *parser, int buffer_pos, container_3 *ctn, container_2 info);
static void pt_fill_sensitivity_label_component_container (PARSER_CONTEXT * parser, container_3 * ctn,
							   container_2 component);
/*%CODE_END%*/%}

%{
#define YYMAXDEPTH	1000000

#include "config.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <errno.h>
#include <float.h>

#include "chartype.h"
#include "parser.h"
#include "parser_message.h"
#include "language_support.h"
#include "unicode_support.h"
#include "environment_variable.h"
#include "dbtype.h"
#include "csql_grammar_scan.h"
#include "system_parameter.h"
#define JP_MAXNAME 256
#if defined(WINDOWS)
#define snprintf _sprintf_p
#endif /* WINDOWS */
#include "memory_alloc.h"
#include "db_elo.h"
#include "storage_common.h"
#include "sp_constants.hpp"
#include "db_function.hpp"

#if defined (SUPPRESS_STRLEN_WARNING)
#define strlen(s1)  ((int) strlen(s1))
#endif /* defined (SUPPRESS_STRLEN_WARNING) */

/* Bit mask to be used to check constraints of a column.
 * COLUMN_CONSTRAINT_SHARED_DEFAULT_AI is special-purpose mask
 * to identify duplication of SHARED, DEFAULT and AUTO_INCREMENT.
 */
#define COLUMN_CONSTRAINT_UNIQUE		(0x01)
#define COLUMN_CONSTRAINT_PRIMARY_KEY		(0x02)
#define COLUMN_CONSTRAINT_NULL			(0x04)
#define COLUMN_CONSTRAINT_OTHERS		(0x08)
#define COLUMN_CONSTRAINT_SHARED		(0x10)
#define COLUMN_CONSTRAINT_DEFAULT		(0x20)
#define COLUMN_CONSTRAINT_AUTO_INCREMENT	(0x40)
#define COLUMN_CONSTRAINT_SHARED_DEFAULT_AI	(0x70)
#define COLUMN_CONSTRAINT_COMMENT       (0x80)
#define COLUMN_CONSTRAINT_ON_UPDATE     (0x100)
#define COLUMN_CONSTRAINT_INVISIBLE	(0x200)
#define COLUMN_CONSTRAINT_STORAGE	(0x400)

#define STACK_SIZE	128

struct _s_passwd{
  int pwd_start_offset;
  int pwd_end_offset;
  bool parser_add_user_check;

  bool parser_call_check;
  int method_arg_idx;
  int method_password_arg_idx;
  bool pwd_comma_offset;
};
static CSQL_PARSER_TLS struct _s_passwd pwd_info = { -1, -1, false, false, 0, -1, false };
static void pt_add_password_offset (int start, int end, bool is_add_comma, EN_ADD_PWD_STRING en_add_pwd_string);

static CSQL_PARSER_TLS int parser_groupby_exception = 0;

/* xxxnum_check: 0 not allowed, no compatibility check
		 1 allowed, compatibility check (search_condition)
		 2 allowed, no compatibility check (select_list) */
static CSQL_PARSER_TLS int parser_instnum_check = 0;
static CSQL_PARSER_TLS int parser_groupbynum_check = 0;
static CSQL_PARSER_TLS int parser_orderbynum_check = 0;
static CSQL_PARSER_TLS int parser_within_join_condition = 0;

/* xxx_check: 0 not allowed
              1 allowed */
static CSQL_PARSER_TLS int parser_sysconnectbypath_check = 0;
static CSQL_PARSER_TLS int parser_prior_check = 0;
static CSQL_PARSER_TLS int parser_connectbyroot_check = 0;
static CSQL_PARSER_TLS int parser_serial_check = 1;
static CSQL_PARSER_TLS int parser_pseudocolumn_check = 1;
static CSQL_PARSER_TLS int parser_subquery_check = 1;
static CSQL_PARSER_TLS int parser_hostvar_check = 1;

/* check Oracle style outer-join operator: '(+)' */
static CSQL_PARSER_TLS bool parser_found_Oracle_outer = false;

/* check sys_date, sys_time, sys_timestamp, sys_datetime local_transaction_id */
static CSQL_PARSER_TLS bool parser_si_datetime = false;
static CSQL_PARSER_TLS bool parser_si_tran_id = false;

/* check the condition that the statment is not able to be prepared */
static CSQL_PARSER_TLS bool parser_cannot_prepare = false;
/* a statement blocked only by LOB FROM_FILE sources may still prepare as a direct-source DML */
static CSQL_PARSER_TLS bool parser_has_internal_lob_file_prepare_blocker = false;
static CSQL_PARSER_TLS bool parser_has_other_prepare_blocker = false;

/* check the condition that the result of a query is not able to be cached */
static CSQL_PARSER_TLS bool parser_cannot_cache = false;

/* check if INCR is used legally */
static CSQL_PARSER_TLS int parser_select_level = -1;

/* handle inner increment exprs in select list */
static CSQL_PARSER_TLS PT_NODE *parser_hidden_incr_list = NULL;

/* for opt_over_analytic_partition_by */
static CSQL_PARSER_TLS bool is_analytic_function = false;

static CSQL_PARSER_TLS bool is_in_sp_func_type = false;

#define PT_EMPTY INT_MAX


#define TO_NUMBER(a)			((UINTPTR)(a))
#define FROM_NUMBER(a)			((PT_NODE*)(UINTPTR)(a))

#define SET_CONTAINER_2(a, i, j)		a.c1 = i, a.c2 = j
#define SET_CONTAINER_3(a, i, j, k)		a.c1 = i, a.c2 = j, a.c3 = k
#define SET_CONTAINER_4(a, i, j, k, l)		a.c1 = i, a.c2 = j, a.c3 = k, a.c4 = l

#define CONTAINER_AT_0(a)			(a).c1
#define CONTAINER_AT_1(a)			(a).c2
#define CONTAINER_AT_2(a)			(a).c3
#define CONTAINER_AT_3(a)			(a).c4
#define CONTAINER_AT_4(a)			(a).c5
#define CONTAINER_AT_5(a)			(a).c6
#define CONTAINER_AT_6(a)			(a).c7
#define CONTAINER_AT_7(a)			(a).c8
#define CONTAINER_AT_8(a)			(a).c9
#define CONTAINER_AT_9(a)			(a).c10
#define CONTAINER_AT_10(a)			(a).c11

#define YEN_SIGN_TEXT           "(\0xa1\0xef)"
#define DOLLAR_SIGN_TEXT        "$"
#define WON_SIGN_TEXT           "\\"
#define TURKISH_LIRA_TEXT       "TL"
#define BRITISH_POUND_TEXT      "GBP"
#define CAMBODIAN_RIEL_TEXT     "KHR"
#define CHINESE_RENMINBI_TEXT   "CNY"
#define INDIAN_RUPEE_TEXT       "INR"
#define RUSSIAN_RUBLE_TEXT      "RUB"
#define AUSTRALIAN_DOLLAR_TEXT  "AUD"
#define CANADIAN_DOLLAR_TEXT    "CAD"
#define BRASILIAN_REAL_TEXT     "BRL"
#define ROMANIAN_LEU_TEXT       "RON"
#define EURO_TEXT               "EUR"
#define SWISS_FRANC_TEXT        "CHF"
#define DANISH_KRONE_TEXT       "DKK"
#define NORWEGIAN_KRONE_TEXT    "NOK"
#define BULGARIAN_LEV_TEXT      "BGN"
#define VIETNAMESE_DONG_TEXT    "VND"
#define CZECH_KORUNA_TEXT       "CZK"
#define POLISH_ZLOTY_TEXT       "PLN"
#define SWEDISH_KRONA_TEXT      "SEK"
#define CROATIAN_KUNA_TEXT      "HRK"
#define SERBIAN_DINAR_TEXT      "RSD"

#define PARSER_SAVE_ERR_CONTEXT(node, context) \
  if ((node) && (node)->buffer_pos == -1) \
    { \
     (node)->buffer_pos = context; \
    }

/* Correct a node's reported line/column to the source location of a parsed token (e.g. @1).
 * parser_new_node() stamps line_number/column_number from the YYLTYPE info (first_line/first_column) at the scanner's current position.
 *  A reduce action runs only after bison has fetched the look-ahead token,
 * so that position has already moved past the token (and across any blank lines).
 */
#define PARSER_SET_LINE_COL(node, loc) \
    { \
      assert (node);                            \
      (node)->line_number   = (loc).first_line; \
      (node)->column_number = (loc).first_column; \
      (node)->buffer_pos_start = (loc).buffer_pos_start; \
    }    

typedef enum
{
  SERIAL_START,
  SERIAL_INC,
  SERIAL_MAX,
  SERIAL_MIN,
  SERIAL_CYCLE,
  SERIAL_CACHE,
  SERIAL_CHANGE_OWNER,
} SERIAL_DEFINE;

typedef enum
{
  CONN_INFO_HOST = 0,
  CONN_INFO_PORT,
  CONN_INFO_DBNAME,
  CONN_INFO_USER,
  CONN_INFO_PASSWORD,
  CONN_INFO_PROPERTIES,
  CONN_INFO_COMMENT,
  CONN_INFO_OWNER,
} CONN_INFO_DEFINE;

typedef enum
{
  SP_OPTION_AUTHID = 0,
  SP_OPTION_DETERMINISTIC,
  SP_OPTION_PARALLEL_ENABLE,
} SP_OPTION_DEFINE;

FUNCTION_MAP *keyword_offset (const char *name);

static PT_NODE* pt_create_string_literal_node_w_charset_coll(const char* str, const int opt_str_size);

static PT_NODE *parser_make_expr_with_func (PARSER_CONTEXT * parser, FUNC_CODE func_code, PT_NODE * args_list);
static PT_NODE *parser_make_func_with_arg_count (PARSER_CONTEXT * parser, FUNC_CODE func_code, PT_NODE * args_list,
                                                 size_t min_args, size_t max_args);
static PT_NODE *parser_make_func_with_arg_count_mod2 (PARSER_CONTEXT * parser, FUNC_CODE func_code, PT_NODE * args_list,
                                                      size_t min_args, size_t max_args, size_t mod2);

static PT_NODE *parser_reverse_link (PT_NODE * list);
static PT_NODE *parser_make_link (PT_NODE * list, PT_NODE * node);
static PT_NODE *parser_make_link_or (PT_NODE * list, PT_NODE * node);

static void parser_save_and_set_cannot_cache (bool value);
static void parser_restore_cannot_cache (void);

static void parser_save_and_set_si_datetime (int value);
static void parser_restore_si_datetime (void);

static void parser_save_and_set_si_tran_id (int value);
static void parser_restore_si_tran_id (void);

static void parser_save_and_set_cannot_prepare (bool value);
static void parser_restore_cannot_prepare (void);

static void parser_save_and_set_wjc (int value);
static void parser_restore_wjc (void);

static void parser_save_and_set_ic (int value);
static void parser_restore_ic (void);

static void parser_save_and_set_gc (int value);
static void parser_restore_gc (void);

static void parser_save_and_set_oc (int value);
static void parser_restore_oc (void);

static void parser_save_and_set_sysc (int value);
static void parser_restore_sysc (void);

static void parser_save_and_set_prc (int value);
static void parser_restore_prc (void);

static void parser_save_and_set_cbrc (int value);
static void parser_restore_cbrc (void);

static void parser_save_and_set_serc (int value);
static void parser_restore_serc (void);

static void parser_save_and_set_pseudoc (int value);
static void parser_restore_pseudoc (void);

static void parser_save_and_set_sqc (int value);
static void parser_restore_sqc (void);

static void parser_save_and_set_hvar (int value);
static void parser_restore_hvar (void);

static void parser_save_found_Oracle_outer (void);
static void parser_restore_found_Oracle_outer (void);

static void parser_save_alter_node (PT_NODE * node);
static PT_NODE *parser_get_alter_node (void);

static void parser_save_attr_def_one (PT_NODE * node);
static PT_NODE *parser_get_attr_def_one (void);
static void parser_reject_non_normal_attr_storage (PARSER_CONTEXT * parser, PT_NODE * node);

static void parser_push_orderby_node (PT_NODE * node);
static PT_NODE *parser_top_orderby_node (void);
static PT_NODE *parser_pop_orderby_node (void);

static void parser_push_select_stmt_node (PT_NODE * node);
static PT_NODE *parser_top_select_stmt_node (void);
static PT_NODE *parser_pop_select_stmt_node (void);
static bool parser_is_select_stmt_node_empty (void);

static void parser_push_hint_node (PT_NODE * node);
static PT_NODE *parser_top_hint_node (void);
static PT_NODE *parser_pop_hint_node (void);
static bool parser_is_hint_node_empty (void);

static void parser_push_join_type (int v);
static int parser_top_join_type (void);
static int parser_pop_join_type (void);

static void parser_save_is_reverse (bool v);
static bool parser_get_is_reverse (void);

static void parser_initialize_parser_context (void);
static PT_NODE *parser_make_date_lang (int arg_cnt, PT_NODE * arg3);
static PT_NODE *parser_make_number_lang (const int argc);
static void parser_remove_dummy_select (PT_NODE ** node);
static int parser_count_list (PT_NODE * list);
static int parser_count_prefix_columns (PT_NODE * list, int * arg_count);

static void resolve_alias_in_expr_node (PT_NODE * node, PT_NODE * list);
static void resolve_alias_in_name_node (PT_NODE ** node, PT_NODE * list);
static char * pt_check_identifier (PARSER_CONTEXT *parser, PT_NODE *p, const char *str);
static PT_NODE * pt_create_char_string_literal (PARSER_CONTEXT *parser,
						const PT_TYPE_ENUM char_type,
						const char *str,
                                                const int opt_str_size,
						const INTL_CODESET codeset);
static PT_NODE * pt_create_date_value (PARSER_CONTEXT *parser,
				       const PT_TYPE_ENUM type,
				       const char *str);
static PT_NODE * pt_create_json_value (PARSER_CONTEXT *parser,
				       const char *str);
static void pt_jt_append_column_or_nested_node (PT_NODE * jt_node, PT_NODE * jt_col_or_nested);

#define DBLINK_CONN_PARAM_CNT   (6)
static bool pt_ct_check_fill_connection_info (char *pIn, char *pInfo[], char *perr_msg );
static bool pt_ct_check_select (char* p, char *perr_msg);

static void pt_value_set_charset_coll (PARSER_CONTEXT *parser,
				       PT_NODE *node,
				       const int codeset_id,
				       const int collation_id, bool force);
static void pt_value_set_collation_info (PARSER_CONTEXT *parser,
					 PT_NODE *node,
					 PT_NODE *coll_node);
static void pt_value_set_monetary (PARSER_CONTEXT *parser, PT_NODE *node,
                   const char *str, const char *txt, PT_CURRENCY type);
static PT_NODE * pt_create_paren_expr_list (PT_NODE * exp);
static CSQL_PARSER_TLS PT_MISC_TYPE parser_attr_type;

static CSQL_PARSER_TLS bool allow_attribute_ordering;

/* db.h declares this extern "C"; keep C linkage when this generated
 * file is compiled as C++ (SERVER_MODE build) */
#ifdef __cplusplus
extern "C" int parse_one_statement (int state);
#else
int parse_one_statement (int state);
#endif
static PT_NODE *pt_set_collation_modifier (PARSER_CONTEXT *parser,
					   PT_NODE *node, PT_NODE *coll_node);

static PT_NODE * pt_check_non_logical_expr (PARSER_CONTEXT * parser, PT_NODE * node);

/* maximum expression nesting depth accepted from user input; a generous fixed
 * constant - the regression suites chain ~5,000 ANDed predicates in one
 * statement (a shape the client process accepted), while unbounded nesting
 * overflows the C stack of the recursive tree walkers downstream of the parser */
#define PT_MAX_NESTING_DEPTH 16384

static int
pt_nesting_depth_max3 (const PT_NODE * arg1, const PT_NODE * arg2, const PT_NODE * arg3)
{
  int depth = 0;

  if (arg1 != NULL && arg1->nesting_depth > depth)
    {
      depth = arg1->nesting_depth;
    }
  if (arg2 != NULL && arg2->nesting_depth > depth)
    {
      depth = arg2->nesting_depth;
    }
  if (arg3 != NULL && arg3->nesting_depth > depth)
    {
      depth = arg3->nesting_depth;
    }

  return depth;
}

static int
pt_nesting_depth_list_max (const PT_NODE * list)
{
  int depth = 0;

  for (; list != NULL; list = list->next)
    {
      if (list->nesting_depth > depth)
	{
	  depth = list->nesting_depth;
	}
    }

  return depth;
}

/* record a node's nesting depth and demote the statement to a parse error
 * past the limit.  Every grammar path that builds a PT_EXPR outside
 * parser_make_expression () must route its depth through here; constructs
 * that desugar an argument list into a nested chain (CASE, DECODE, COALESCE,
 * LEAST/GREATEST, CONCAT) pass list-length + argument-depth, which bounds the
 * walker recursion within a small constant factor of the true node depth. */
static void
pt_set_guarded_nesting_depth (PARSER_CONTEXT * parser, PT_NODE * node, int depth)
{
  if (node == NULL)
    {
      return;
    }

  node->nesting_depth = depth;
  if (depth > PT_MAX_NESTING_DEPTH && !pt_has_error (parser))
    {
      PT_ERRORf (parser, node, "Statement is nested too deeply (the maximum nesting depth is %d).",
		 PT_MAX_NESTING_DEPTH);
    }
}

/* The error of a statement that is too deep: that of the executor (pt_report_to_ersys () reports it). */
void
pt_report_recursion_limit (PARSER_CONTEXT * parser, PT_NODE * node)
{
  const int limit = prm_get_integer_value (PRM_ID_MAX_RECURSION_SQL_DEPTH);

  if (!pt_has_error (parser))
    {
      PT_ERRORmf (parser, node, MSGCAT_SET_ERROR, -ER_MAX_RECURSION_SQL_DEPTH, limit);
      if (pt_has_error (parser))
	{
	  parser->error_msgs->info.error_msg.recursion_limit = limit;
	}
    }
}

/* a set operation lies one level below the next, and the tree walkers, the XASL
 * stream and the executor go down one frame per level; the executor refuses a
 * chain deeper than max_recursion_sql_depth, so refuse it here with the same
 * error (pt_report_to_ersys () reports it), before a walker runs out of the
 * thread's stack */
static void
pt_set_set_op_depth (PARSER_CONTEXT * parser, PT_NODE * node)
{
  node->nesting_depth = 1 + pt_nesting_depth_max3 (node->info.query.q.union_.arg1, node->info.query.q.union_.arg2,
						   NULL);
  if (node->nesting_depth > prm_get_integer_value (PRM_ID_MAX_RECURSION_SQL_DEPTH))
    {
      pt_report_recursion_limit (parser, node);
    }
}

/* The GLR parser resolves what it put off by recursion, level by level of the statement, and destroys it the same way.
 * It asserts its state on each level of the first: YYASSERT looks at the stack there, and ends the parse as if memory
 * had run out. The grammar has no %destructor and no error rule, so a parse that ends by an error has nothing to
 * destroy: the stack of the parser is empty before each jump. Nothing leaks: the nodes are the parser context's and go
 * with it, and the generated parser frees its own stack at its end. */
struct parser_glr_exit
{
  jmp_buf *jump;
  size_t *size;			/* the number of the parser's stacks */
};
static CSQL_PARSER_TLS struct parser_glr_exit parser_glr = { NULL, NULL };

static void
parser_leave_glr (int val)
{
  *parser_glr.size = 0;
  longjmp (*parser_glr.jump, val);
}

static int
parser_check_glr_stack (void)
{
  if (parser_glr.jump != NULL && !porting_stack_has_room ())
    {
      pt_report_recursion_limit (this_parser, NULL);
      parser_leave_glr (2);
    }
  return 1;
}

/* csql_yyerror () has recorded msg */
void
parser_end_glr_error (const char *msg)
{
  if (strcmp (msg, "syntax error") == 0 && parser_glr.jump != NULL)
    {
      parser_leave_glr (1);
    }
}

#define YYJMP_BUF jmp_buf
#define YYSETJMP(Env) (parser_glr.jump = &(Env), parser_glr.size = &yystack.yytops.yysize, setjmp (Env))
#define YYLONGJMP(Env, Val) (yystackp->yytops.yysize = 0, longjmp (Env, Val))
#define YYASSERT(Condition) ((void) (((Condition) || (abort (), 0)) && parser_check_glr_stack ()))

#define push_msg(a) _push_msg(a, __LINE__)

void _push_msg (int code, int line);
void pop_msg (void);

CSQL_PARSER_TLS char *g_query_string;
/* end of the IF that starts the condition of the CREATE TRIGGER being parsed */
static CSQL_PARSER_TLS int g_trigger_condition_text_start;
CSQL_PARSER_TLS int g_query_string_pos;
CSQL_PARSER_TLS int g_query_string_len;
CSQL_PARSER_TLS int g_original_buffer_len;

static int pt_set_plcsql_body_impl(PT_NODE* node, PT_NODE* body, int start, int spec_start, int spec_end, int end);
static char *pt_read_input_file(int start, int end);
static PT_NODE *pt_make_trigger_plcsql_block(PT_NODE* node, int end);
static CSQL_PARSER_TLS int g_plcsql_text_pos;

/*
 * The behavior of location propagation when a rule is matched must
 * take into account the context information. The left-side symbol in a rule
 * will have the same context information as the last symbol from its
 * right side
 *
 * An empty rule takes first_line from the symbol before it, so start_line
 * is kept separately: the start_line of the first non-empty symbol.
 */
#define YYLLOC_DEFAULT(Current, Rhs, N)				        \
    do									\
      if (N)								\
	{								\
	  (Current).first_line   = YYRHSLOC (Rhs, 1).first_line;	\
	  (Current).first_column = YYRHSLOC (Rhs, 1).first_column;	\
	  (Current).last_line    = YYRHSLOC (Rhs, N).last_line;		\
	  (Current).last_column  = YYRHSLOC (Rhs, N).last_column;	\
	  (Current).buffer_pos   = YYRHSLOC (Rhs, N).buffer_pos;	\
          (Current).start_line   = YYRHSLOC (Rhs, 1).start_line;	\
          (Current).buffer_pos_start = YYRHSLOC (Rhs, 1).buffer_pos_start; \
          if ((Current).start_line == 0)				\
          {								\
            for (int yyi_ = 2; yyi_ <= (int) (N); yyi_++)		\
            	{							\
                  if (YYRHSLOC (Rhs, yyi_).start_line > 0)		\
                    {							\
                      (Current).start_line = YYRHSLOC (Rhs, yyi_).start_line; \
                      (Current).buffer_pos_start = YYRHSLOC (Rhs, yyi_).buffer_pos_start; \
                      break;						\
                    }							\
                }							\
          }								\
	}								\
      else								\
	{								\
	  (Current).first_line   = (Current).last_line   =		\
	    YYRHSLOC (Rhs, 0).last_line;				\
	  (Current).first_column = (Current).last_column =		\
	    YYRHSLOC (Rhs, 0).last_column;				\
	  (Current).buffer_pos   = YYRHSLOC (Rhs, 0).buffer_pos;	\
	  (Current).start_line   = 0;					\
	  (Current).buffer_pos_start = (Current).buffer_pos;		\
	}								\
    while (0)

/*
 * YY_LOCATION_PRINT -- Print the location on the stream.
 * This macro was not mandated originally: define only if we know
 * we won't break user code: when these are the locations we know.
 */

#define YY_LOCATION_PRINT(File, Loc)			\
    fprintf (File, "%d.%d-%d.%d",			\
	     (Loc).first_line, (Loc).first_column,	\
	     (Loc).last_line,  (Loc).last_column)

#define SET_CPTR_2_PTNAME(rv, iv, iloc, b_p) do {       \
   (rv) = parser_new_node (this_parser, PT_NAME);       \
   if ((rv))                                            \
     {                                                  \
             (rv)->info.name.original = (iv);           \
             PARSER_SET_LINE_COL ((rv), (iloc))          \
     }                                                  \
   PARSER_SAVE_ERR_CONTEXT ((rv), (b_p))                \
} while (0)

#define MAKE_MONETARY_LITERAL(rv, iv, b_p, sign_text, currency_type) do {    \
        char *str, *txt;                                                        \
	PT_NODE *val = parser_new_node (this_parser, PT_VALUE);                 \
        str = pt_append_string (this_parser, NULL, (sign_text));                \
	txt = (iv);                                                             \
	if (val)                                                                \
	  {                                                                     \
	    pt_value_set_monetary (this_parser, val, str, txt, (currency_type));\
	  }                                                                     \
	(rv) = val;                                                             \
	PARSER_SAVE_ERR_CONTEXT ((rv), (b_p))                                   \
} while (0)

/* TODO: 
 * For now, I've set it to ignore warnings in the automatically generated code. 
 * If possible, let's remove warnings normally instead of setting it to ignore. */
#if defined(__GNUC__) || defined(__clang__)
  #define BEGIN_SUPPRESS_WARNING_BISON_FLEX             \
    _Pragma("GCC diagnostic push")                      \
    _Pragma("GCC diagnostic ignored \"-Wimplicit-fallthrough\"")

  #define END_SUPPRESS_WARNING_BISON_FLEX               \
    _Pragma("GCC diagnostic pop")
#else
  #define BEGIN_SUPPRESS_WARNING_BISON_FLEX
  #define END_SUPPRESS_WARNING_BISON_FLEX
#endif

BEGIN_SUPPRESS_WARNING_BISON_FLEX
%}

%locations
%glr-parser
%define parse.error verbose


%union
{
  int number;
  bool boolean;
  PT_NODE *node;
  char *cptr;
  container_2 c2;
  container_3 c3;
  container_4 c4;
  container_10 c10;
  container_11 c11;
  struct json_table_column_behavior jtcb;
}


/* define rule type (number) */
/*{{{*/
%type <boolean> opt_reverse
%type <boolean> opt_unique
%type <boolean> opt_cascade
%type <boolean> opt_cascade_constraints
%type <number> plcsql_text
%type <number> opt_body
%type <number> opt_pkg_body
%type <number> opt_replace
%type <number> system_object
%type <number> on_system_object
%type <number> opt_of_inner_left_right
%type <number> opt_class_type
%type <number> opt_of_attr_column_method
%type <number> opt_class
%type <number> isolation_level_name
%type <number> opt_status
%type <number> opt_login_capability
%type <number> trigger_status
%type <number> trigger_time
%type <number> opt_trigger_action_time
%type <number> event_type
%type <number> all_distinct
%type <number> of_avg_max_etc
%type <number> of_leading_trailing_both
%type <number> datetime_field
%type <boolean> opt_invisible
%type <number> opt_paren_plus
%type <number> opt_stats_options
%type <number> stats_option_list
%type <number> stats_option
%type <number> online_parallel
%type <number> opt_compact_fill_factor
%type <number> comp_op
%type <number> opt_of_all_some_any
%type <number> set_op
%type <number> char_bit_type
%type <number> opt_internal_external
%type <number> opt_identity
%type <number> set_type
%type <number> opt_of_container
%type <number> of_container
%type <number> opt_with_levels_clause
%type <number> of_class_table_type
%type <number> opt_with_grant_option
%type <number> opt_sp_in_out
%type <number> opt_in_out
%type <number> like_op
%type <number> rlike_op
%type <number> null_op
%type <number> is_op
%type <number> in_op
%type <number> between_op
%type <number> opt_varying
%type <number> nested_set
%type <number> opt_asc_or_desc
%type <number> opt_with_rollup
%type <number> opt_table_type
%type <number> opt_or_replace
%type <number> column_constraint_and_comment_def
%type <number> constraint_list_and_column_comment
%type <number> opt_constraint_list_and_opt_column_comment
%type <number> opt_full
%type <number> of_analytic
%type <number> of_analytic_first_last
%type <number> of_analytic_nth_value
%type <number> of_analytic_lead_lag
%type <number> of_percentile
%type <number> of_analytic_no_args
%type <number> of_cume_dist_percent_rank_function
%type <number> negative_prec_cast_type
%type <number> opt_nulls_first_or_last
%type <number> query_trace_spec
%type <number> opt_trace_output_format
%type <number> opt_if_not_exists
%type <number> opt_if_exists
%type <number> opt_recursive
%type <number> show_type
%type <number> show_type_of_like
%type <number> show_type_of_where
%type <number> show_type_arg1
%type <number> show_type_arg1_opt
%type <number> show_type_arg_named
%type <number> show_type_id
%type <number> show_heap_type_id
%type <number> show_type_id_dot_id
%type <number> opt_show_scan_mode
%type <number> kill_type
%type <number> procedure_or_function
%type <boolean> opt_analytic_from_last
%type <boolean> opt_analytic_ignore_nulls
%type <number> opt_encrypt_algorithm
%type <number> opt_replication_option
%type <number> opt_access_modifier
%type <number> opt_authid
%type <number> opt_pkg_authid
%type <number> opt_deterministic
%type <number> sensitivity_label_kind
%type <number> sensitivity_label_info_type_or_source
%type <c3> opt_sp_option_list
%type <c3> sp_option_list
%type <c2> sp_option_item
/*}}}*/

/* define rule type (node) */
/*{{{*/
%type <node> stmt
%type <node> stmt_
%type <node> create_stmt
%type <node> set_stmt
%type <node> get_stmt
%type <node> auth_stmt
%type <node> transaction_stmt
%type <node> alter_stmt
%type <node> alter_clause_list
%type <node> rename_stmt
%type <node> rename_class_list
%type <node> rename_class_pair
%type <node> drop_stmt
%type <node> opt_index_column_name_list
%type <node> index_column_name_list
%type <node> update_statistics_stmt
%type <node> only_class_name_list
%type <node> opt_level_spec
%type <node> char_string_literal_list
%type <node> table_spec_list
%type <node> join_table_spec
%type <node> table_spec
%type <node> original_table_spec
%type <node> join_condition
%type <node> class_spec_list
%type <node> class_spec
%type <node> class_spec_without_server_name
%type <node> only_all_class_spec_list
%type <node> meta_class_spec
%type <node> only_all_class_spec
%type <node> only_all_class_spec_with_server
%type <node> object_name
%type <node> user_specified_name_without_dot
%type <node> user_specified_name
%type <node> class_name_without_dot
%type <node> class_name
%type <node> class_name_list
%type <node> class_name_for_synonym
%type <node> trigger_name_without_dot
%type <node> trigger_name
%type <node> trigger_name_list
%type <node> serial_name_without_dot
%type <node> serial_name
%type <node> synonym_name_without_dot
%type <node> synonym_name
%type <node> package_name_without_dot
%type <node> package_name_list
%type <node> proc_or_pkg_name_list
%type <node> procedure_or_function_name_without_dot
%type <node> procedure_or_function_name
%type <node> procedure_or_function_name_list
%type <node> opt_alter_synonym
%type <node> sensitivity_label_name
%type <node> opt_sensitivity_label_level
%type <node> sensitivity_label_on_column
%type <node> opt_identifier
%type <node> normal_or_class_attr_list_with_commas
%type <node> normal_or_class_attr
%type <node> normal_column_or_class_attribute
%type <node> numeric_scale_integer
%type <node> query_number_list
%type <node> insert_or_replace_stmt
%type <node> insert_set_stmt
%type <node> replace_set_stmt
%type <node> insert_set_stmt_header
%type <node> insert_expression
%type <node> opt_attr_list
%type <node> opt_path_attr_list
%type <node> into_clause_opt
%type <node> insert_value_clause
%type <node> insert_value_clause_list
%type <node> insert_stmt_value_clause
%type <node> select_or_subquery_without_values_query_no_with_clause
%type <node> csql_query_without_values_query_no_with_clause
%type <node> select_expression_without_values_query_no_with_clause
%type <node> csql_query_without_subquery_and_with_clause
%type <node> select_expression_without_subquery
%type <node> select_or_values_query
%type <node> subquery_without_subquery_and_with_clause
%type <node> select_or_nested_values_query
%type <node> csql_query_without_values_and_single_subquery
%type <node> select_expression_without_values_and_single_subquery
%type <node> insert_expression_value_clause
%type <node> insert_value_list
%type <node> insert_value
%type <node> update_stmt
%type <node> opt_as_identifier
%type <node> update_assignment_list
%type <node> update_assignment
%type <node> paren_path_expression_set
%type <node> path_expression_list
%type <node> delete_stmt
%type <node> author_cmd_list
%type <node> authorized_cmd
%type <node> authorized_execute_proc_or_pkg_cmd
%type <node> opt_password
%type <node> opt_groups
%type <node> opt_members
%type <node> call_stmt
%type <node> opt_class_or_normal_attr_def_list
%type <node> opt_method_def_list
%type <node> opt_method_files
%type <node> opt_inherit_resolution_list
%type <node> opt_partition_clause
%type <node> opt_paren_view_attr_def_list
%type <node> opt_as_query_list
%type <node> opt_group_concat_separator
%type <node> opt_agg_order_by
%type <node> query_list
%type <node> inherit_resolution_list
%type <node> inherit_resolution
%type <node> opt_table_option_list
%type <node> table_option_list
%type <node> table_option
%type <node> opt_subtable_clause
%type <node> opt_constraint_id
%type <node> opt_constraint_opt_id
%type <node> of_unique_foreign_check
%type <node> unique_constraint
%type <node> foreign_key_constraint
%type <node> opt_paren_attr_list
%type <node> check_constraint
%type <node> method_def_list
%type <node> method_def
%type <node> opt_method_def_arg_list
%type <node> arg_type_list
%type <node> inout_data_type
%type <node> opt_function_identifier
%type <node> opt_class_attr_def_list
%type <node> class_or_normal_attr_def_list
%type <node> view_attr_def_list
%type <node> attr_def_comment_list
%type <node> attr_def_comment
%type <node> attr_def_list
%type <node> attr_def_list_with_commas
%type <node> attr_def
%type <node> attr_constraint_def
%type <node> attr_index_def
%type <node> attr_def_one
%type <node> view_attr_def
%type <node> transaction_mode_list
%type <node> transaction_mode
%type <node> timeout_spec
%type <node> evaluate_stmt
%type <node> prepare_stmt
%type <node> execute_stmt
%type <node> opt_using
%type <node> execute_using_list;
%type <c2> execute_using_queue
%type <node> opt_priority
%type <node> opt_if_trigger_condition
%type <node> event_spec
%type <node> event_target
%type <node> trigger_condition
%type <node> trigger_action
%type <node> create_trigger_action
%type <node> trigger_action_in
%type <node> trigger_spec_list
%type <node> trace_spec
%type <node> depth_spec
%type <node> serial_start
%type <node> serial_increment
%type <node> opt_sp_param_list
%type <node> sp_param_list
%type <node> sp_param_def
%type <node> esql_query_stmt
%type <node> csql_query
%type <node> csql_query_select_has_no_with_clause
%type <node> select_expression_opt_with
%type <node> select_expression
%type <node> table_op
%type <node> select_or_subquery
%type <node> select_stmt
%type <node> opt_with_clause
%type <node> opt_select_param_list
%type <node> opt_from_clause
%type <node> select_list
%type <node> alias_enabled_expression_list_top
%type <node> alias_enabled_expression_list
%type <node> alias_enabled_expression_
%type <node> expression_list
%type <node> expression_list_for_call
%type <node> to_param_list
%type <node> to_param
%type <node> from_param
%type <node> host_param_input
%type <node> host_param_output
%type <node> param_
%type <node> opt_where_clause
%type <node> startwith_clause
%type <node> connectby_clause
%type <node> connectby_clause_with_option
%type <node> opt_groupby_clause
%type <node> group_spec_list
%type <node> group_spec
%type <node> opt_having_clause
%type <node> index_name
%type <node> index_hint_name
%type <node> opt_using_index_clause
%type <node> index_hint_name_list
%type <node> opt_with_increment_clause
%type <node> opt_update_orderby_clause
%type <node> opt_orderby_clause
%type <node> sort_spec_list
%type <node> expression_
%type <node> normal_expression
%type <node> expression_strcat
%type <node> expression_add_sub
%type <node> expression_bitshift
%type <node> expression_bitand
%type <node> expression_bitor
%type <node> term
%type <node> factor
%type <node> factor_
%type <node> primary
%type <node> primary_w_collate
%type <node> boolean
%type <node> case_expr
%type <node> opt_else_expr
%type <node> simple_when_clause_list
%type <node> simple_when_clause
%type <node> searched_when_clause_list
%type <node> searched_when_clause
%type <node> extract_expr
%type <node> opt_expression_list
%type <node> opt_expression_list_for_call
%type <node> table_set_function_call
%type <node> search_condition
%type <node> boolean_term
%type <node> boolean_term_is
%type <node> boolean_term_xor
%type <node> boolean_factor
%type <node> predicate
%type <node> predicate_expression
%type <node> predicate_expr_sub
%type <node> range_list
%type <node> range_
%type <node> subquery
%type <node> path_expression
%type <node> data_type_list
%type <node> opt_prec_1
%type <node> opt_padding
%type <node> signed_literal_
%type <node> literal_
%type <node> literal_w_o_param
%type <node> constant_set
%type <node> file_path_name
%type <node> identifier_list
%type <node> opt_bracketed_identifier_list
%type <node> index_column_identifier_list
%type <node> identifier_without_dot
%type <node> identifier
%type <node> index_column_identifier
%type <node> string_literal_or_input_hv
%type <node> escape_literal
%type <node> char_string_literal
%type <node> char_string
%type <node> bit_string_literal
%type <node> bit_string
%type <node> unsigned_integer
%type <node> unsigned_int32
%type <node> unsigned_real
%type <node> monetary_literal
%type <node> date_or_time_literal
%type <node> json_literal
%type <node> partition_clause
%type <node> partition_def_list
%type <node> partition_def
%type <node> signed_literal_list
%type <c2> signed_literal_queue
%type <node> insert_name_clause
%type <node> replace_name_clause
%type <node> insert_name_clause_header
%type <node> opt_for_search_condition
%type <node> path_header
%type <node> path_id_list
%type <node> path_id
%type <node> simple_path_id
%type <node> simple_path_id_list
%type <node> generic_function
%type <node> generic_function_for_call
%type <node> routine_name_for_call
%type <node> opt_on_target
%type <node> generic_function_id
%type <node> pred_lhs
%type <node> pseudo_column
%type <node> reserved_func
%type <node> sort_spec
%type <node> trigger_priority
%type <node> class_or_normal_attr_def
%type <node> on_class_list
%type <node> from_id_list
%type <node> to_id_list
%type <node> only_class_name
%type <node> only_class_name_or_with_server_name
%type <node> grant_head
%type <node> grant_cmd
%type <node> revoke_cmd
%type <node> grant_proc_or_pkg_cmd
%type <node> revoke_proc_or_pkg_cmd
%type <node> opt_from_table_spec_list
%type <node> method_file_list
%type <node> incr_arg_name_list__inc
%type <node> incr_arg_name__inc
%type <node> incr_arg_name_list__dec
%type <node> incr_arg_name__dec
%type <node> search_condition_query
%type <node> search_condition_expression
%type <node> opt_select_limit_clause
%type <node> limit_options
%type <node> opt_upd_del_limit_clause
%type <node> truncate_stmt
%type <node> do_stmt
%type <node> on_duplicate_key_update
%type <node> opt_attr_ordering_info
%type <node> show_stmt
%type <node> session_variable;
%type <node> session_variable_assignment_list
%type <node> session_variable_assignment
%type <node> session_variable_definition
%type <node> session_variable_expression
%type <node> session_variable_list
%type <node> opt_analytic_partition_by
%type <node> opt_over_analytic_partition_by
%type <node> opt_analytic_order_by
%type <node> opt_table_spec_index_hint
%type <node> opt_table_spec_index_hint_list
%type <node> merge_stmt
%type <node> merge_update_insert_clause
%type <node> merge_update_clause
%type <node> merge_insert_clause
%type <node> opt_merge_delete_clause
%type <node> delete_name
%type <node> delete_name_list
%type <node> collation_spec
%type <node> charset_spec
%type <node> class_comment_spec
%type <node> class_encrypt_spec
%type <node> class_replication_spec
%type <node> opt_vclass_comment_spec
%type <node> comment_value
%type <node> opt_comment_spec
%type <node> opt_collation
%type <node> opt_charset
%type <node> opt_using_charset
%type <node> values_query
%type <node> values_expression
%type <node> values_expr_item
%type <node> opt_partition_spec
%type <node> opt_for_update_clause
%type <node> of_or_where
%type <node> named_arg
%type <node> named_args
%type <node> opt_arg_value
%type <node> arg_value
%type <node> arg_value_list
%type <node> kill_stmt
%type <node> vacuum_stmt
%type <node> opt_owner_clause
%type <node> cte_definition_list
%type <node> cte_definition
%type <node> cte_query_list
%type <node> limit_expr
%type <node> limit_term
%type <node> limit_factor
%type <node> json_table_rule
%type <node> json_table_node_rule
%type <node> json_table_column_rule
%type <node> json_table_column_list_rule

%type <node> dblink_server_name
%type <node> server_identifier
%type <node> dblink_expr
%type <node> dblink_conn
%type <node> dblink_conn_str
%type <node> dblink_column_definition_list
%type <node> dblink_column_definition

%type <node> pl_language_spec
%type <node> opt_sp_default_value
%type <node> table_column
%type <node> table_column_list

/*}}}*/

/* define rule type (cptr) */
/*{{{*/
%type <cptr> uint_text
%type <cptr> of_integer_real_literal
%type <cptr> integer_text
%type <cptr> json_schema
%type <cptr> plcsql_text_part
/*}}}*/

/* define rule type (container) */
/*{{{*/
%type <c11> opt_serial_option_list
%type <c11> serial_option_list
%type <c11> opt_serial_option_list_or_owner_clause
%type <c11> serial_owner_clause
%type <c10> connect_info
%type <c10> alter_server_list

%type <c4> isolation_level_spec
%type <c4> opt_constraint_attr_list
%type <c4> constraint_attr_list
%type <c4> constraint_attr

%type <c3> ref_rule_list
%type <c3> opt_ref_rule_list
%type <c3> of_serial_option
%type <c3> of_serial_owner_clause
%type <c3> delete_from_using
%type <c3> trigger_status_or_priority_or_change_owner
%type <c3> sensitivity_label_component_list

%type <c2> sp_return_type
%type <c2> extended_table_spec_list
%type <c2> opt_startwith_connectby_clause
%type <c2> opt_of_where_cursor
%type <c2> opt_data_type
%type <c2> opt_create_as_clause
%type <c2> create_as_clause
%type <c2> serial_min
%type <c2> serial_max
%type <c2> of_cached_num
%type <c2> of_cycle_nocycle
%type <c2> data_type
%type <c2> sp_param_type
%type <c2> primitive_type
%type <c2> opt_prec_2
%type <c2> in_pred_operand
%type <c2> opt_as_identifier_attr_name
%type <c2> insert_assignment_list
%type <c2> expression_queue
%type <c2> expression_queue_for_call
%type <c2> of_cast_data_type
%type <c2> dblink_identifier_col_attrs
%type <c2> connect_item
%type <c2> alter_server_item
%type <c2> opt_create_synonym
%type <c2> sensitivity_label_component
%type <c2> class_name_with_server_name
%type <number> opt_index_with_clause
%type <number> opt_index_parallel
%type <number> index_parallel_and_with
%type <number> index_with_item_list

/*}}}*/

/* define rule type (json_table_column_behavior) */
/*{{{*/
%type <jtcb> json_table_column_behavior_rule
%type <jtcb> json_table_on_error_rule_optional
%type <jtcb> json_table_on_empty_rule_optional
/*}}}*/

/* Token define */
/*{{{*/
%token ABSOLUTE_
%token ACCESS
%token ACTION
%token ADD
%token ADD_MONTHS
%token AFTER
%token ALL
%token ALLOCATE
%token ALTER
%token AND
%token ANY
%token ARE
%token AS
%token ASC
%token ASSERTION
%token ASYNC
%token AT
%token ATTACH
%token ATTRIBUTE
%token AVG
%token BEFORE
%token BEGIN_
%token BETWEEN
%token BIGINT
%token BINARY
%token BIT
%token BIT_LENGTH
%token BITSHIFT_LEFT
%token BITSHIFT_RIGHT
%token BFILE_
%token BLOB_
%token BOOLEAN_
%token BOTH_
%token BREADTH
%token BUCKETS
%token BY
%token CALL
%token CASCADE
%token CASCADED
%token CASE
%token CAST
%token CATALOG
%token CHANGE
%token CHAR_
%token CHECK
%token CLASS
%token CLASSES
%token CFILE_
%token CLOB_
%token COALESCE
%token COLLATE
%token COLUMN
%token COMMIT
%token COMP_NULLSAFE_EQ
%token CONNECT
%token CONNECT_BY_ISCYCLE
%token CONNECT_BY_ISLEAF
%token CONNECT_BY_ROOT
%token CONNECTION
%token CONSTRAINT
%token CONSTRAINTS
%token CONTINUE
%token CONVERT
%token CORRESPONDING
%token COUNT
%token CREATE
%token CROSS
%token CURRENT
%token CURRENT_DATE
%token CURRENT_DATETIME
%token CURRENT_TIME
%token CURRENT_TIMESTAMP
%token CURRENT_USER
%token CURSOR
%token CYCLE
%token DATA
%token DATABASE
%token DATA_TYPE___
%token Date
%token DATETIME
%token DATETIMETZ
%token DATETIMELTZ
%token DAY_
%token DAY_MILLISECOND
%token DAY_SECOND
%token DAY_MINUTE
%token DAY_HOUR
%token DEALLOCATE
%token DECLARE
%token DEFAULT
%token ON_UPDATE
%token DEFERRABLE
%token DEFERRED
%token DELETE_
%token DEPTH
%token DESC
%token DESCRIBE
%token DESCRIPTOR
%token DIAGNOSTICS
%token DIFFERENCE_
%token DISCONNECT
%token DISTINCT
%token DIV
%token DO
%token Domain
%token Double
%token DROP
%token DUPLICATE_
%token EACH
%token ELSE
%token ELSEIF
%token END
%token ENUM
%token EQUALS
%token ESCAPE
%token EVALUATE
%token EXCEPT
%token EXCEPTION
%token EXEC
%token EXECUTE
%token EXISTS
%token EXTERNAL
%token EXTRACT
%token False
%token FETCH
%token File
%token FIRST
%token FLOAT_
%token For
%token FOREIGN
%token FOUND
%token FROM
%token FULL
%token FUNCTION
%token GENERAL
%token GET
%token GLOBAL
%token GO
%token GOTO
%token GRANT
%token GROUP_
%token HAVING
%token HISTOGRAM
%token HOUR_
%token HOUR_MILLISECOND
%token HOUR_SECOND
%token HOUR_MINUTE
%token IDENTITY
%token IF
%token IGNORE_
%token IMMEDIATE
%token IN_
%token INDEX
%token INDICATOR
%token INHERIT
%token INITIALLY
%token INNER
%token INOUT
%token INPUT_
%token INSERT
%token INTEGER
%token INTERNAL
%token INTERSECT
%token INTERSECTION
%token INTERVAL
%token INTO
%token IS
%token ISOLATION
%token JOIN
%token JSON
%token KEY
%token LANGUAGE
%token LAST
%token LEADING_
%token LEAVE
%token LEFT
%token LESS
%token LEVEL
%token LIKE
%token LIMIT
%token LIST
%token LOCAL
%token LOCAL_TRANSACTION_ID
%token LOCALTIME
%token LOCALTIMESTAMP
%token LOOP
%token LOWER
%token MATCH
%token Max
%token MERGE
%token METHOD
%token MILLISECOND_
%token Min
%token MINUTE_
%token MINUTE_MILLISECOND
%token MINUTE_SECOND
%token MOD
%token MODIFY
%token MODULE
%token Monetary
%token MONTH_
%token MULTISET
%token MULTISET_OF
%token NA
%token NAMES
%token NATIONAL
%token NATURAL
%token NCHAR
%token NEXT
%token NO
%token NOT
%token Null
%token NULLIF
%token NUMERIC
%token OBJECT
%token OCTET_LENGTH
%token OF
%token OFF_
%token ON_
%token ONLY
%token OPTIMIZATION
%token OPTION
%token OR
%token ORDER
%token OUT_
%token OUTER
%token OUTPUT
%token OVERLAPS
%token PARAMETERS
%token PARTIAL
%token PARTITION
%token POSITION
%token PRECISION
%token PREPARE
%token PRESERVE
%token PRIMARY
%token PRIOR
%token PRIVILEGES
%token PROCEDURE
%token QUERY
%token READ
%token RECURSIVE
%token REF
%token REFERENCES
%token REFERENCING
%token RELATIVE_
%token RENAME
%token REPLACE
%token RESIGNAL
%token RESTRICT
%token RETURN
%token RETURNS
%token REVOKE
%token RIGHT
%token ROLE
%token ROLLBACK
%token ROLLUP
%token ROUTINE
%token ROW
%token ROWNUM
%token ROWS
%token SAVEPOINT
%token SCHEMA
%token SCOPE
%token SCROLL
%token SEARCH
%token SECOND_
%token SECOND_MILLISECOND
%token SECTION
%token SELECT
%token SENSITIVE
%token SEQUENCE
%token SEQUENCE_OF
%token SERIALIZABLE
%token SESSION
%token SESSION_USER
%token SET
%token SET_OF
%token SETEQ
%token SETNEQ
%token SHARED
%token SIBLINGS
%token SIGNAL
%token SIMILAR
%token SIZE_
%token SmallInt
%token SOME
%token SQL
%token SQLCODE
%token SQLERROR
%token SQLEXCEPTION
%token SQLSTATE
%token SQLWARNING
%token STATISTICS
%token String
%token SUBCLASS
%token SUBSET
%token SUBSETEQ
%token SUBSTRING_
%token SUM
%token SUPERCLASS
%token SUPERSET
%token SUPERSETEQ
%token SYS_CONNECT_BY_PATH
%token SYS_DATE
%token SYS_DATETIME
%token SYS_REFCURSOR
%token SYS_TIME_
%token SYS_TIMESTAMP
%token SYSTEM_USER
%token TABLE
%token TEMPORARY
%token THEN
%token Time
%token TIMESTAMP
%token TIMESTAMPTZ
%token TIMESTAMPLTZ
%token TIMEZONE_HOUR
%token TIMEZONE_MINUTE
%token TO
%token TRAILING_
%token TRANSACTION
%token TRANSLATE
%token TRANSLATION
%token TRIGGER
%token TRIM
%token True
%token TRUNCATE
%token UNDER
%token Union
%token UNIQUE
%token UNKNOWN
%token UNMATCHED_ENDS
%token UNTERMINATED_STRING
%token UNTERMINATED_IDENTIFIER
%token UNTERMINATED_PL_LANG_SPEC
%token UPDATE
%token UPPER
%token USAGE
%token USE
%token USER
%token USING
%token Utime
%token VACUUM
%token VALUE
%token VALUES
%token VAR_ASSIGN
%token VARCHAR
%token VARIABLE_
%token VARYING
%token VCLASS
%token VIEW
%token WHEN
%token WHENEVER
%token WHERE
%token WHILE
%token WITH
%token WITHOUT
%token WORK
%token WRITE
%token XOR
%token YEAR_
%token YEAR_MONTH
%token ZONE

%token YEN_SIGN
%token DOLLAR_SIGN
%token WON_SIGN
%token TURKISH_LIRA_SIGN
%token BRITISH_POUND_SIGN
%token CAMBODIAN_RIEL_SIGN
%token CHINESE_RENMINBI_SIGN
%token INDIAN_RUPEE_SIGN
%token RUSSIAN_RUBLE_SIGN
%token AUSTRALIAN_DOLLAR_SIGN
%token CANADIAN_DOLLAR_SIGN
%token BRASILIAN_REAL_SIGN
%token ROMANIAN_LEU_SIGN
%token EURO_SIGN
%token SWISS_FRANC_SIGN
%token DANISH_KRONE_SIGN
%token NORWEGIAN_KRONE_SIGN
%token BULGARIAN_LEV_SIGN
%token VIETNAMESE_DONG_SIGN
%token CZECH_KORUNA_SIGN
%token POLISH_ZLOTY_SIGN
%token SWEDISH_KRONA_SIGN
%token CROATIAN_KUNA_SIGN
%token SERBIAN_DINAR_SIGN

%token DOT
%token RIGHT_ARROW
%token DOUBLE_RIGHT_ARROW
%token STRCAT
%token COMP_NOT_EQ
%token COMP_GE
%token COMP_LE
%token PARAM_HEADER

/* The UNEXPECTED_EOF token should not appear in the grammar rules. 
 * It signifies that the lexer reached the EOF before completing a valid token, 
 * and its purpose is to intentionally induce a parsing error */
%token UNEXPECTED_EOF

%token <cptr> ACTIVE
%token <cptr> ADDDATE
%token <cptr> AES
%token <cptr> ANALYZE
%token <cptr> ANTI
%token <cptr> APPROX
%token <cptr> ARCHIVE
%token <cptr> ARIA
%token <cptr> AUTHID
%token <cptr> AUTO_INCREMENT
%token <cptr> BENCHMARK
%token <cptr> BIT_AND
%token <cptr> BIT_OR
%token <cptr> BIT_XOR
%token <cptr> BODY
%token <cptr> BUFFER
%token <cptr> CALLER
%token <cptr> CACHE
%token <cptr> CAPACITY
%token <cptr> CHARACTER_SET_
%token <cptr> CHARSET
%token <cptr> CHR
%token <cptr> CLOB_TO_CHAR
%token <cptr> CFILE_TO_CHAR
%token <cptr> CLOSE
%token <cptr> COLLATION
%token <cptr> COLUMNS
%token <cptr> COMMENT
%token <cptr> COMMITTED
%token <cptr> COMPACT
%token <cptr> COMPILE
%token <cptr> COST
%token <cptr> CRITICAL
%token <cptr> CUME_DIST
%token <cptr> DATE_ADD
%token <cptr> DATE_SUB
%token <cptr> DB_TIMEZONE
%token <cptr> DBLINK
%token <cptr> DBNAME
%token <cptr> DECREMENT
%token <cptr> DEFINER
%token <cptr> DENSE_RANK
%token <cptr> DETERMINISTIC
%token <cptr> DONT_REUSE_OID
%token <cptr> ELT
%token <cptr> EMPTY
%token <cptr> ENCRYPT
%token <cptr> ERROR_
%token <cptr> EXACT
%token <cptr> EXPLAIN
%token <cptr> FILL_FACTOR
%token <cptr> FIRST_VALUE
%token <cptr> FORCE
%token <cptr> FORCE_INLINE
%token <cptr> FORCE_OUTLINE
%token <cptr> FULLSCAN
%token <cptr> GE_INF_
%token <cptr> GE_LE_
%token <cptr> GE_LT_
%token <cptr> GRADE
%token <cptr> GRANTS
%token <cptr> GROUP_CONCAT
%token <cptr> GROUPS
%token <cptr> GT_INF_
%token <cptr> GT_LE_
%token <cptr> GT_LT_
%token <cptr> HASH
%token <cptr> HEADER
%token <cptr> HEAP
%token <cptr> HOST
%token <cptr> IFNULL
%token <cptr> INACTIVE
%token <cptr> INCREMENT
%token <cptr> INDEXES
%token <cptr> INDEX_PREFIX
%token <cptr> INF_LE_
%token <cptr> INF_LT_
%token <cptr> INFINITE_
%token <cptr> INFO_TYPE
%token <cptr> INSTANCES
%token <cptr> INVALIDATE
%token <cptr> INVISIBLE
%token <cptr> PREFER_INLINE
%token <cptr> PREFER_OUTLINE
%token <cptr> STORAGE
%token <cptr> ISNULL
%token <cptr> KEYS
%token <cptr> KILL
%token <cptr> JAVA
%token <cptr> JSON_ARRAYAGG
%token <cptr> JSON_ARRAY_LEX
%token <cptr> JSON_ARRAY_APPEND
%token <cptr> JSON_ARRAY_INSERT
%token <cptr> JSON_CONTAINS
%token <cptr> JSON_CONTAINS_PATH
%token <cptr> JSON_DEPTH
%token <cptr> JSON_EXTRACT
%token <cptr> JSON_GET_ALL_PATHS
%token <cptr> JSON_INSERT
%token <cptr> JSON_KEYS
%token <cptr> JSON_LENGTH
%token <cptr> JSON_MERGE
%token <cptr> JSON_MERGE_PATCH
%token <cptr> JSON_MERGE_PRESERVE
%token <cptr> JSON_OBJECTAGG
%token <cptr> JSON_OBJECT_LEX
%token <cptr> JSON_PRETTY
%token <cptr> JSON_QUOTE
%token <cptr> JSON_REMOVE
%token <cptr> JSON_REPLACE
%token <cptr> JSON_SEARCH
%token <cptr> JSON_SET
%token <cptr> JSON_TABLE
%token <cptr> JSON_TYPE
%token <cptr> JSON_UNQUOTE
%token <cptr> JSON_VALID
%token <cptr> JOB
%token <cptr> LABEL
%token <cptr> LAG
%token <cptr> LAST_VALUE
%token <cptr> LCASE
%token <cptr> LEAD
%token <cptr> LOCK_
%token <cptr> LOG
%token <cptr> LOGIN
%token <cptr> MATCHED
%token <cptr> MAXIMUM
%token <cptr> MAXVALUE
%token <cptr> MEDIAN
%token <cptr> MEMBERS
%token <cptr> MINVALUE
%token <cptr> NAME
%token <cptr> NESTED
%token <cptr> NOCYCLE
%token <cptr> NOCACHE
%token <cptr> NOLOGIN
%token <cptr> NOMAXVALUE
%token <cptr> NOMINVALUE
%token <cptr> NONE
%token <cptr> NTH_VALUE
%token <cptr> NTILE
%token <cptr> NULLS
%token <cptr> OFFSET
%token <cptr> ONLINE
%token <cptr> OOS
%token <cptr> OPEN
%token <cptr> ORDINALITY
%token <cptr> OVER
%token <cptr> PATH
%token <cptr> OWNER
%token <cptr> PACKAGE
%token <cptr> PAGE
%token <cptr> PARALLEL
%token <cptr> PARALLEL_ENABLE
%token <cptr> PARTITIONING
%token <cptr> PARTITIONS
%token <cptr> PASSWORD
%token <cptr> PERCENT_RANK
%token <cptr> PERCENTILE_CONT
%token <cptr> PERCENTILE_DISC
%token <cptr> PLCSQL
%token <cptr> PLCSQL_TEXT_SOME
%token <cptr> PORT
%token <cptr> PRINT
%token <cptr> PRIORITY
%token <cptr> PRIVATE
%token <cptr> PROMOTE
%token <cptr> PROPERTIES
%token <cptr> PUBLIC
%token <cptr> QUARTER
%token <cptr> QUEUES
%token <cptr> RANDOM_
%token <cptr> RANGE_
%token <cptr> RANK
%token <cptr> REBUILD
%token <cptr> REGEXP
%token <cptr> REGEXP_COUNT
%token <cptr> REGEXP_INSTR
%token <cptr> REGEXP_LIKE
%token <cptr> REGEXP_REPLACE
%token <cptr> REGEXP_SUBSTR
%token <cptr> REJECT_
%token <cptr> REMOVE
%token <cptr> REORGANIZE
%token <cptr> REPEATABLE
%token <cptr> RESPECT
%token <cptr> RETAIN
%token <cptr> REUSE_OID
%token <cptr> REPLICATION
%token <cptr> REVERSE
%token <cptr> RLIKE
%token <cptr> DISK_SIZE
%token <cptr> ROW_NUMBER
%token <cptr> SECTIONS
%token <cptr> SEED_
%token <cptr> SEMI
%token <cptr> SEMICOLON
%token <cptr> SENSITIVITY
%token <cptr> SEPARATOR
%token <cptr> SERIAL
%token <cptr> SERVER
%token <cptr> SESSION_TIMEZONE
%token <cptr> SHOW
%token <cptr> SLOTS
%token <cptr> SLOTTED
%token <cptr> SOURCE
%token <cptr> STABILITY
%token <cptr> START_
%token <cptr> STATEMENT
%token <cptr> STATUS
%token <cptr> STDDEV
%token <cptr> STDDEV_POP
%token <cptr> STDDEV_SAMP
%token <cptr> STR_TO_DATE
%token <cptr> SUBDATE
%token <cptr> SYNONYM
%token <cptr> SYSTEM
%token <cptr> TABLES
%token <cptr> TEXT
%token <cptr> THAN
%token <cptr> THREADS
%token <cptr> TIMEOUT
%token <cptr> TIMEZONE
%token <cptr> TIMEZONES
%token <cptr> TRACE
%token <cptr> TRAN
%token <cptr> TYPE
%token <cptr> TRIGGERS
%token <cptr> UCASE
%token <cptr> UNCOMMITTED
%token <cptr> VAR_POP
%token <cptr> VAR_SAMP
%token <cptr> VARIANCE
%token <cptr> VISIBLE
%token <cptr> VOLUME
%token <cptr> WEEK
%token <cptr> WITHIN
%token <cptr> WORKSPACE
%token <cptr> WRITESET


%token <cptr> IdName
%token <cptr> BracketDelimitedIdName
%token <cptr> BacktickDelimitedIdName
%token <cptr> DelimitedIdName
%token <cptr> UNSIGNED_INTEGER
%token <cptr> UNSIGNED_REAL
%token <cptr> CHAR_STRING
%token <cptr> NCHAR_STRING
%token <cptr> BIT_STRING
%token <cptr> HEX_STRING
%token <cptr> SQL_HINT
%token <cptr> BINARY_STRING
%token <cptr> EUCKR_STRING
%token <cptr> ISO_STRING
%token <cptr> UTF8_STRING
%token <cptr> IPV4_ADDRESS

%token <cptr> DEDUPLICATE_

/*}}}*/

%%

stmt_done
	: stmt_list
	| /* empty */
	;

stmt_list
	: stmt_list SEMICOLON %dprec 1
                {{ /* empty line*/ }}
        | stmt_list SEMICOLON stmt %dprec 2
		{{
			if ($3 != NULL)
			  {
			    if (parser_statement_OK)
			      {
			        this_parser->statement_number++;
			      }
			    else
			      {
			        parser_statement_OK = 1;
			      }

			    pt_push (this_parser, $3);
			  }
		}}
	| stmt %dprec 3
		{{
			if ($1 != NULL)
			  {
			    if (parser_statement_OK)
			      {
				this_parser->statement_number++;
			      }
			    else
			      {
			        parser_statement_OK = 1;
			      }

			    pt_push (this_parser, $1);
			  }
		}}
        | SEMICOLON
                {{ /* empty line*/ }}
	;



stmt
	:
		{{
			msg_ptr = 0;

                        pwd_info.pwd_start_offset = -1; 
                        pwd_info.pwd_end_offset = -1;
                        pwd_info.parser_add_user_check = false;
                        pwd_info.parser_call_check = false;
                        pwd_info.method_arg_idx = 0;
                        pwd_info.method_password_arg_idx = -1;
                        pwd_info.pwd_comma_offset = false;
                        
			if (this_parser->original_buffer)
			  {
			    int pos = @$.buffer_pos;
			    int stmt_n = this_parser->statement_number;

			    if (g_original_buffer_len == 0)
			      {
				g_original_buffer_len = strlen (this_parser->original_buffer);
			      }

			    /* below assert & defence code is for yybuffer_pos mismatch
			     * (like unput in lexer and do not modify yybuffer_pos)
			     */
			    assert (pos <= g_original_buffer_len);

			    if (pos > g_original_buffer_len)
			      {
				pos = g_original_buffer_len;
			      }

			    g_query_string = (char*) (this_parser->original_buffer + pos);
                            g_query_string_pos = pos;

			    while (char_isspace (*g_query_string))
			      {
			        g_query_string++;
			        g_query_string_pos++;
			      }
			  }
		}}
		{{
			parser_initialize_parser_context ();

			parser_statement_OK = 1;
			parser_instnum_check = 0;
			parser_groupbynum_check = 0;
			parser_orderbynum_check = 0;

			parser_sysconnectbypath_check = 0;
			parser_prior_check = 0;
			parser_connectbyroot_check = 0;
			parser_serial_check = 1;
			parser_subquery_check = 1;
			parser_pseudocolumn_check = 1;
			parser_hostvar_check = 1;

			parser_select_level = -1;

			parser_within_join_condition = 0;
			parser_found_Oracle_outer = false;

			parser_save_and_set_si_datetime (false);
			parser_save_and_set_si_tran_id (false);
			parser_save_and_set_cannot_prepare (false);

			parser_attr_type = PT_NORMAL;
			allow_attribute_ordering = false;
			parser_hidden_incr_list = NULL;

                        g_plcsql_text_pos = -1;
                        is_in_sp_func_type = false;
                        assert(expecting_pl_lang_spec == 0); // initialized in parser_main() or parse_one_statement()
                        assert(expecting_pkg_plcsql_text == 0); // initialized in parser_main() or parse_one_statement()
		}}
	stmt_
		{{
			if (msg_ptr > 0)
			  {
			    csql_yyerror (NULL);
			  }

			/* set query length of last statement (but do it every time)
                         * Not last statement's length will be updated later.
                         */
			if (this_parser->original_buffer)
			  {
			    int pos = @$.buffer_pos;
			    PT_NODE *node = $3;

			    if (g_original_buffer_len == 0)
			      {
				g_original_buffer_len = strlen (this_parser->original_buffer);
			      }

			    /* below assert & defence code is for yybuffer_pos mismatch
			     * (like unput in lexer and do not modify yybuffer_pos)
			     */
			    assert (pos <= g_original_buffer_len);

			    if (pos > g_original_buffer_len)
			      {
				pos = g_original_buffer_len;
			      }

			    if (node)
			      {
				const char *curr_ptr = this_parser->original_buffer + pos;
				int len = (int) (curr_ptr - g_query_string);
				node->sql_user_text_len = len;
				g_query_string_len = len;
			      }
			  }
		}}
		{{
			PT_NODE *node = $3;

			if (node)
			  {
			    node->flag.si_datetime = (parser_si_datetime == true) ? 1 : 0;
			    node->flag.si_tran_id = (parser_si_tran_id == true) ? 1 : 0;
			    node->flag.cannot_prepare = (parser_cannot_prepare == true) ? 1 : 0;
			    node->flag.cannot_prepare_only_internal_lob_file =
			      (parser_cannot_prepare && parser_has_internal_lob_file_prepare_blocker
			       && !parser_has_other_prepare_blocker) ? 1 : 0;
			  }

			parser_restore_si_datetime ();
			parser_restore_si_tran_id ();
			parser_restore_cannot_prepare ();

			if (node)
			  {
			    /* line_number may be past the start, e.g. the SELECT after WITH or the UNION node */
			    node->stmt_start_line = @3.start_line;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;
stmt_
	: create_stmt
		{ $$ = $1; }
	| alter_stmt
		{ $$ = $1; }
	| rename_stmt
		{ $$ = $1; }
	| update_statistics_stmt
		{ $$ = $1; }
	| drop_stmt
		{ $$ = $1; }
	| do_stmt
		{ $$ = $1; }
	| opt_with_clause
	  esql_query_stmt
		{{
			PT_NODE *with_clause = $1;
			PT_NODE *stmt = $2;
			if (stmt && with_clause)
			  {
			    stmt->info.query.with = with_clause;
			  }
			$$ = stmt;
		}}
	| evaluate_stmt
		{ $$ = $1; }
	| prepare_stmt
		{ $$ = $1; }
	| execute_stmt
		{ $$ = $1; }
	| insert_or_replace_stmt
		{ $$ = $1; }
	| opt_with_clause
	  update_stmt
		{{
			PT_NODE *with_clause = $1;
			PT_NODE *stmt = $2;
			if (stmt && with_clause)
			  {
			    stmt->info.update.with = with_clause;
			  }
			$$ = stmt;
		}}
	| opt_with_clause
	  delete_stmt
		{{
			PT_NODE *with_clause = $1;
			PT_NODE *stmt = $2;
			if (stmt && with_clause)
			  {
			    stmt->info.delete_.with = with_clause;
			  }
			$$ = stmt;
		}}
	| show_stmt
		{ $$ = $1; }
	| call_stmt
		{ $$ = $1; }
	| auth_stmt
		{ $$ = $1; }
	| transaction_stmt
		{ $$ = $1; }
	| truncate_stmt
		{ $$ = $1; }
	| merge_stmt
		{ $$ = $1; }
	| set_stmt
		{ $$ = $1; }
	| get_stmt
		{ $$ = $1; }
	| kill_stmt
		{ $$ = $1; }
	| DATA_TYPE___ data_type
		{{
			PT_NODE *dt, *set_dt;
			PT_TYPE_ENUM typ;

			typ = (PT_TYPE_ENUM) TO_NUMBER (CONTAINER_AT_0 ($2));
			dt = CONTAINER_AT_1 ($2);

			if (!dt)
			  {
			    dt = parser_new_node (this_parser, PT_DATA_TYPE);
			    if (dt)
			      {
				dt->type_enum = typ;
				dt->data_type = NULL;
			      }
			  }
			else
			  {
			    if ((typ == PT_TYPE_SET) ||
				(typ == PT_TYPE_MULTISET) || (typ == PT_TYPE_SEQUENCE))
			      {
				set_dt = parser_new_node (this_parser, PT_DATA_TYPE);
				if (set_dt)
				  {
				    set_dt->type_enum = typ;
				    set_dt->data_type = dt;
				    dt = set_dt;
				  }
			      }
			  }

			if (PT_HAS_COLLATION (typ))
			  {
			    dt->info.data_type.units = LANG_SYS_CODESET;
			    dt->info.data_type.collation_id = LANG_SYS_COLLATION;
			  }

			$$ = dt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ATTACH
		{ push_msg(MSGCAT_SYNTAX_INVALID_ATTACH); }
	  unsigned_integer
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_2PC_ATTACH);

			if (node)
			  {
			    node->info.attach.trans_id = $3->info.value.data_value.i;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| PREPARE
		{ push_msg(MSGCAT_SYNTAX_INVALID_PREPARE); }
	  opt_to COMMIT unsigned_integer
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_PREPARE_TO_COMMIT);

			if (node)
			  {
			    node->info.prepare_to_commit.trans_id = $5->info.value.data_value.i;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| EXECUTE
		{ push_msg(MSGCAT_SYNTAX_INVALID_EXECUTE); }
	  DEFERRED TRIGGER trigger_spec_list
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_EXECUTE_TRIGGER);

			if (node)
			  {
			    node->info.execute_trigger.trigger_spec_list = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SCOPE
		{ push_msg(MSGCAT_SYNTAX_INVALID_SCOPE); }
	  trigger_action opt_from_table_spec_list
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SCOPE);

			if (node)
			  {
			    node->info.scope.stmt = $3;
			    node->info.scope.from = $4;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| vacuum_stmt
		{ $$ = $1; }

	| SET TIMEZONE
		{ push_msg(MSGCAT_SYNTAX_INVALID_SET_TIMEZONE); }
	  char_string_literal
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SET_TIMEZONE);
			if (node)
			  {
			    node->info.set_timezone.timezone_node = $4;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SET Time ZONE
		{ push_msg(MSGCAT_SYNTAX_INVALID_SET_TIMEZONE); }
	  char_string_literal
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SET_TIMEZONE);
			if (node)
			  {
			    node->info.set_timezone.timezone_node = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


opt_from_table_spec_list
	: /* empty */
		{ $$ = NULL; }
	| FROM ON_ table_spec_list
		{ $$ = $3; }
	;


set_stmt
	: SET OPTIMIZATION
		{ push_msg(MSGCAT_SYNTAX_INVALID_SET_OPT_LEVEL); }
	  LEVEL opt_of_to_eq opt_level_spec
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SET_OPT_LVL);
			if (node)
			  {
			    node->info.set_opt_lvl.option = PT_OPT_LVL;
			    node->info.set_opt_lvl.val = $6;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SET OPTIMIZATION
		{ push_msg(MSGCAT_SYNTAX_INVALID_SET_OPT_COST); }
	  COST opt_of char_string_literal opt_of_to_eq literal_
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SET_OPT_LVL);
			if (node)
			  {
			    node->info.set_opt_lvl.option = PT_OPT_COST;
			    if ($6)
			      ($6)->next = $8;
			    node->info.set_opt_lvl.val = $6;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SET
		{ push_msg(MSGCAT_SYNTAX_INVALID_SET_SYS_PARAM); }
	  SYSTEM PARAMETERS char_string_literal_list
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SET_SYS_PARAMS);
			if (node)
			  node->info.set_sys_params.val = $5;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SET
		{ push_msg(MSGCAT_SYNTAX_INVALID_SET_TRAN); }
	  TRANSACTION transaction_mode_list
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SET_XACTION);

			if (node)
			  {
			    node->info.set_xaction.xaction_modes = $4;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SET TRIGGER
		{ push_msg(MSGCAT_SYNTAX_INVALID_SET_TRIGGER_TRACE); }
	  TRACE trace_spec
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SET_TRIGGER);

			if (node)
			  {
			    node->info.set_trigger.option = PT_TRIGGER_TRACE;
			    node->info.set_trigger.val = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SET TRIGGER
		{ push_msg(MSGCAT_SYNTAX_INVALID_SET_TRIGGER_DEPTH); }
	  opt_maximum DEPTH depth_spec
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SET_TRIGGER);

			if (node)
			  {
			    node->info.set_trigger.option = PT_TRIGGER_DEPTH;
			    node->info.set_trigger.val = $6;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SET session_variable_assignment_list
		{{
			PT_NODE *node =
				parser_new_node (this_parser, PT_SET_SESSION_VARIABLES);
			if (node)
			  {
				node->info.set_variables.assignments = $2;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SET NAMES BINARY
		{{
			PT_NODE *node = NULL;
			PT_NODE *charset_node = NULL;

			charset_node = parser_new_node (this_parser, PT_VALUE);

			if (charset_node)
			  {
			    charset_node->type_enum = PT_TYPE_CHAR;
			    charset_node->info.value.string_type = ' ';
			    charset_node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, "binary", strlen ("binary"));
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, charset_node);
			  }

			node = parser_new_node (this_parser, PT_SET_NAMES);
			if (node)
			  {
			    node->info.set_names.charset_node = charset_node;
			    node->info.set_names.collation_node = NULL;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SET
		{ push_msg(MSGCAT_SYNTAX_INVALID_SET_NAMES); }
	  NAMES char_string_literal
	  opt_collation
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SET_NAMES);
			if (node)
			  {
			    node->info.set_names.charset_node = $4;
			    node->info.set_names.collation_node = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SET
		{ push_msg(MSGCAT_SYNTAX_INVALID_SET_NAMES); }
	  NAMES IdName
	  opt_collation
		{ pop_msg(); }
		{{
			PT_NODE *node = NULL;
			PT_NODE *charset_node = NULL;

			charset_node = parser_new_node (this_parser, PT_VALUE);

			if (charset_node)
			  {
			    charset_node->type_enum = PT_TYPE_CHAR;
			    charset_node->info.value.string_type = ' ';
			    charset_node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, $4, strlen ($4));
                            PARSER_SET_LINE_COL (charset_node, @4)
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, charset_node);
			  }

			node = parser_new_node (this_parser, PT_SET_NAMES);
			if (node)
			  {
			    node->info.set_names.charset_node = charset_node;
			    node->info.set_names.collation_node = $5;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SET TRACE query_trace_spec opt_trace_output_format
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_QUERY_TRACE);

			if (node)
			  {
			    node->info.trace.on_off = $3;
			    node->info.trace.format = $4;
			  }

			$$ = node;
		}}
	;

query_trace_spec
	: ON_
		{{
			$$ = PT_TRACE_ON;
		}}
	| OFF_
		{{
			$$ = PT_TRACE_OFF;
		}}
	;

opt_trace_output_format
	: /* empty */
		{{
			$$ = PT_TRACE_FORMAT_TEXT;
		}}
	| OUTPUT TEXT
		{{
			$$ = PT_TRACE_FORMAT_TEXT;
		}}
	| OUTPUT JSON
		{{
			$$ = PT_TRACE_FORMAT_JSON;
		}}
	;

session_variable_assignment_list
	: session_variable_assignment_list ',' session_variable_assignment
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}

	| session_variable_assignment
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

session_variable_assignment
	: session_variable '=' expression_
		{{
			PT_NODE* expr =
				parser_make_expression (this_parser, PT_DEFINE_VARIABLE, $1, $3, NULL);
			expr->flag.do_not_fold = 1;
			this_parser->flag.has_session_variable = 1;
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| session_variable_definition
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

session_variable_definition
	: session_variable VAR_ASSIGN expression_
		{{
			PT_NODE* expr =
				parser_make_expression (this_parser, PT_DEFINE_VARIABLE, $1, $3, NULL);
			expr->flag.do_not_fold = 1;
			this_parser->flag.has_session_variable = 1;
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

session_variable_expression
	: session_variable
		{{
			PT_NODE *expr = NULL;
			expr = parser_make_expression (this_parser, PT_EVALUATE_VARIABLE, $1, NULL,
										   NULL);
			expr->flag.do_not_fold = 1;
			this_parser->flag.has_session_variable = 1;
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

session_variable_list
	: session_variable_list ',' session_variable
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| session_variable
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

session_variable
	: '@' identifier
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			PT_NODE *id = $2;

			if (node != NULL && id != NULL)
			  {
			    node->type_enum = PT_TYPE_CHAR;
			    node->info.value.string_type = ' ';
			    node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL,
			      				   id->info.name.original,
			      				   strlen (id->info.name.original));
			    node->info.value.text = (const char *) node->info.value.data_value.str->bytes;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

get_stmt
	: GET
		{ push_msg(MSGCAT_SYNTAX_INVALID_GET_STAT); }
	  STATISTICS char_string_literal  OF class_name into_clause_opt
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_GET_STATS);
			if (node)
			  {
			    node->info.get_stats.into_var = $7;
			    node->info.get_stats.class_ = $6;
			    node->info.get_stats.args = $4;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| GET OPTIMIZATION
		{ push_msg(MSGCAT_SYNTAX_INVALID_GET_OPT_LEVEL); }
	  LEVEL into_clause_opt
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_GET_OPT_LVL);
			if (node)
			  {
			    node->info.get_opt_lvl.into_var = $5;
			    node->info.get_opt_lvl.option = PT_OPT_LVL;
			    node->info.get_opt_lvl.args = NULL;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| GET OPTIMIZATION
		{ push_msg(MSGCAT_SYNTAX_INVALID_GET_OPT_COST); }
	  COST opt_of char_string_literal into_clause_opt
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_GET_OPT_LVL);
			if (node)
			  {
			    node->info.get_opt_lvl.into_var = $7;
			    node->info.get_opt_lvl.option = PT_OPT_COST;
			    node->info.get_opt_lvl.args = $6;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| GET TRANSACTION
		{ push_msg(MSGCAT_SYNTAX_INVALID_GET_TRAN_ISOL); }
	  ISOLATION LEVEL into_clause_opt
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_GET_XACTION);

			if (node)
			  {
			    node->info.get_xaction.into_var = $6;
			    node->info.get_xaction.option = PT_ISOLATION_LEVEL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| GET TRANSACTION
		{ push_msg(MSGCAT_SYNTAX_INVALID_GET_TRAN_LOCK); }
	  LOCK_ TIMEOUT into_clause_opt
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_GET_XACTION);

			if (node)
			  {
			    node->info.get_xaction.into_var = $6;
			    node->info.get_xaction.option = PT_LOCK_TIMEOUT;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| GET TRIGGER
		{ push_msg(MSGCAT_SYNTAX_INVALID_GET_TRIGGER_TRACE); }
	  TRACE into_clause_opt
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_GET_TRIGGER);

			if (node)
			  {
			    node->info.get_trigger.into_var = $5;
			    node->info.get_trigger.option = PT_TRIGGER_TRACE;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| GET TRIGGER
		{ push_msg(MSGCAT_SYNTAX_INVALID_GET_TRIGGER_DEPTH); }
	  opt_maximum DEPTH into_clause_opt
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_GET_TRIGGER);

			if (node)
			  {
			    node->info.get_trigger.into_var = $6;
			    node->info.get_trigger.option = PT_TRIGGER_DEPTH;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;




create_stmt
	: CREATE					/* 1 */
		{					/* 2 */
			PT_NODE* qc = parser_new_node(this_parser, PT_CREATE_ENTITY);
			parser_push_hint_node(qc);
		}
	  opt_hint_list					/* 3 */
	  of_class_table_type				/* 4 */
	  opt_if_not_exists				/* 5 */
	  class_name_without_dot			/* 6 */
	  opt_subtable_clause 				/* 7 */
	  opt_class_attr_def_list			/* 8 */
	  opt_class_or_normal_attr_def_list		/* 9 */
	  opt_table_option_list				/* 10 */
	  opt_method_def_list 				/* 11 */
	  opt_method_files 				/* 12 */
	  opt_inherit_resolution_list			/* 13 */
	  opt_partition_clause 				/* 14 */
          opt_create_as_clause				/* 15 */
		{{
			PT_NODE *qc = parser_pop_hint_node ();
			PARSER_SAVE_ERR_CONTEXT (qc, @$.buffer_pos)

			if (CONTAINER_AT_1 ($15) != NULL)
			  {
			    if ($7 != NULL		/* opt_subtable_clause */
				|| $8 != NULL		/* opt_class_attr_def_list */
				|| $11 != NULL		/* opt_method_def_list */
				|| $12 != NULL		/* opt_method_files */
				|| $13 != NULL)		/* opt_inherit_resolution_list */
			      {
				PT_ERRORf (this_parser, qc,
					   "check syntax at %s",
					   parser_print_tree (this_parser, qc));
			      }
			  }

			if (qc)
			  {
			    qc->info.create_entity.entity_type = (PT_MISC_TYPE) $4;
			    qc->info.create_entity.if_not_exists = $5;
			    qc->info.create_entity.entity_name = $6;
			    qc->info.create_entity.supclass_list = $7;
			    qc->info.create_entity.class_attr_def_list = $8;
			    qc->info.create_entity.attr_def_list = $9;
			    qc->info.create_entity.table_option_list = $10;
			    qc->info.create_entity.method_def_list = $11;
			    qc->info.create_entity.method_file_list = $12;
			    qc->info.create_entity.resolution_list = $13;
			    qc->info.create_entity.partition_info = $14;
                            if (CONTAINER_AT_1 ($15) != NULL)
			      {
				qc->info.create_entity.create_select_action = TO_NUMBER(CONTAINER_AT_0 ($15));
				qc->info.create_entity.create_select = CONTAINER_AT_1 ($15);
			      }

			    pt_gather_constraints (this_parser, qc);
			  }

			$$ = qc;
		}}
	| CREATE 					/* 1 */
	  opt_or_replace				/* 2 */
	  of_view_vclass 				/* 3 */
	  class_name_without_dot			/* 4 */
	  opt_subtable_clause 				/* 5 */
	  opt_class_attr_def_list 			/* 6 */
	  opt_paren_view_attr_def_list 			/* 7 */
	  opt_method_def_list 				/* 8 */
	  opt_method_files				/* 9 */
	  opt_inherit_resolution_list			/* 10 */
	  opt_as_query_list				/* 11 */
	  opt_with_levels_clause			/* 12 */
	  opt_vclass_comment_spec           		/* 13 */
		{{
			PT_NODE *qc = parser_new_node (this_parser, PT_CREATE_ENTITY);

			if (qc)
			  {
			    qc->info.create_entity.or_replace = $2;

			    qc->info.create_entity.entity_name = $4;
			    qc->info.create_entity.entity_type = PT_VCLASS;

			    qc->info.create_entity.supclass_list = $5;
			    qc->info.create_entity.class_attr_def_list = $6;
			    qc->info.create_entity.attr_def_list = $7;
			    qc->info.create_entity.method_def_list = $8;
			    qc->info.create_entity.method_file_list = $9;
			    qc->info.create_entity.resolution_list = $10;
			    qc->info.create_entity.as_query_list = $11;
			    qc->info.create_entity.with_check_option = $12;
			    qc->info.create_entity.vclass_comment = $13;

			    pt_gather_constraints (this_parser, qc);
			  }


			$$ = qc;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE					/* 1 */
		{					/* 2 */
			PT_NODE* node = parser_new_node (this_parser, PT_CREATE_INDEX);
			parser_push_hint_node (node);
			push_msg (MSGCAT_SYNTAX_INVALID_CREATE_INDEX);
		}
	  opt_hint_list					/* 3 */
	  opt_reverse					/* 4 */
	  opt_unique					/* 5 */
	  INDEX						/* 6 */
		{ pop_msg(); }  			/* 7 */
	  identifier					/* 8 */
	  ON_						/* 9 */
	  only_class_name				/* 10 */
	  index_column_name_list			/* 11 */
	  opt_where_clause				/* 12 */
	  index_parallel_and_with			/* 13 */
	  opt_invisible					/* 14 */
	  opt_comment_spec				/* 15 */
		{{
			PT_NODE *node = parser_pop_hint_node ();
			PT_NODE *ocs = parser_new_node(this_parser, PT_SPEC);
			PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)

		        if ($5 && $12)
			  {
			    /* Currently, not allowed unique with filter/function index.
			       However, may be introduced later, if it will be usefull.
			       Unique filter/function index code is removed from
			       grammar module only. It is kept yet in the others modules.
			       This will allow us to easily support this feature later by
			       adding in grammar only. If no need such feature,
			       filter/function code must be removed from all modules. */
			    PT_ERRORm (this_parser, node,
			               MSGCAT_SET_PARSER_SYNTAX,
			               MSGCAT_SYNTAX_INVALID_CREATE_INDEX);
			  }
			if (node && ocs)
			  {
			    PT_NODE *col, *temp;
			    int arg_count = 0, prefix_col_count = 0;

			    ocs->info.spec.entity_name = $10;
			    ocs->info.spec.only_all = PT_ONLY;
			    ocs->info.spec.meta_class = PT_CLASS;

			    PARSER_SAVE_ERR_CONTEXT (ocs, @10.buffer_pos)

			    node->info.index.indexed_class = ocs;
			    node->info.index.reverse = $4;
			    node->info.index.unique = $5;
			    node->info.index.index_name = $8;
			    if (node->info.index.index_name)
			      {
				node->info.index.index_name->info.name.meta_class = PT_INDEX_NAME;
			      }

			    col = $11;
			    if (node->info.index.unique)
			      {
			        for (temp = col; temp != NULL; temp = temp->next)
			          {
			            if (temp->info.sort_spec.expr->node_type == PT_EXPR)
			              {
			                /* Currently, not allowed unique with
			                   filter/function index. However, may be
			                   introduced later, if it will be usefull.
			                   Unique filter/function index code is removed
			                   from grammar module only. It is kept yet in
			                   the others modules. This will allow us to
			                   easily support this feature later by adding in
			                   grammar only. If no need such feature,
			                   filter/function code must be removed from all
			                   modules. */
			                PT_ERRORm (this_parser, node,
			                           MSGCAT_SET_PARSER_SYNTAX,
			                           MSGCAT_SYNTAX_INVALID_CREATE_INDEX);
			              }
			          }
			      }

			    prefix_col_count =
				parser_count_prefix_columns (col, &arg_count);

			    if (prefix_col_count > 1 ||	(prefix_col_count == 1 && arg_count > 1))
			      {
				PT_ERRORm (this_parser, node,
					   MSGCAT_SET_PARSER_SEMANTIC,
					   MSGCAT_SEMANTIC_MULTICOL_PREFIX_INDX_NOT_ALLOWED);
			      }
			    else
			      {
				if (arg_count == 1 && (prefix_col_count == 1
				    || col->info.sort_spec.expr->node_type == PT_FUNCTION))
				  {
				    PT_NODE *expr = col->info.sort_spec.expr;
				    PT_NODE *arg_list = expr->info.function.arg_list;
				    if (expr->info.function.function_type == PT_GENERIC
					&& (arg_list != NULL)
					&& (arg_list->next == NULL)
					&& (arg_list->node_type == PT_VALUE))
				      {
					if (node->info.index.reverse
					    || node->info.index.unique)
					  {
					    PT_ERRORm (this_parser, node,
						       MSGCAT_SET_PARSER_SYNTAX,
						       MSGCAT_SYNTAX_INVALID_CREATE_INDEX);
					  }
					else
					  {
					    PT_NODE *p = parser_new_node (this_parser, PT_NAME);
					    if (p)
					      {
						p->info.name.original = expr->info.function.generic_name;
                                                expr->info.function.generic_name = NULL;
					      }
					    node->info.index.prefix_length = expr->info.function.arg_list;

                                            expr->info.function.arg_list = NULL;
                                            parser_free_node (this_parser, expr);

					    col->info.sort_spec.expr = p;
					  }
				      }
				    else
				      {
                                        char buf[512], *ptr;
                                        PT_FUNCTION_INFO *function_ptr = &col->info.sort_spec.expr->info.function;                                        

                                        ptr = (char*)fcode_get_lowercase_name (function_ptr->function_type);
                                        if (function_ptr->function_type == PT_GENERIC)
                                        {
                                           snprintf(buf, sizeof(buf)-1, "%s(%s)", ptr, function_ptr->generic_name);
                                           ptr = buf;
                                        }
                                        
					PT_ERRORmf (this_parser, col->info.sort_spec.expr,
						    MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_FUNCTION_CANNOT_BE_USED_FOR_INDEX, ptr);
				      }
				  }
			      }
                       
			    node->info.index.where = $12;
			    node->info.index.column_names = col;

			    node->info.index.comment = $15;

                            int with_online_ret = $13;  // 0 for normal, 1 for online no parallel,
                                                        // thread_count + 1 for parallel,
                                                        // -n for PARALLEL n of an offline build
                            bool is_online = with_online_ret > 0;
                            bool is_invisible = $14;

                            if (is_online && is_invisible)
                              {
                                /* We do not allow invisible and online index at the same time. */
                                PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SYNTAX,
                                           MSGCAT_SYNTAX_INVALID_CREATE_INDEX);
                              }
                            node->info.index.index_status = SM_NORMAL_INDEX;
                            node->info.index.ib_threads = is_online ? 0 : -with_online_ret;  /* PARALLEL n; 0 when not given */
                            if (is_invisible)
                              {
                                /* Invisible index. */
                                node->info.index.index_status = SM_INVISIBLE_INDEX;
                              }
                            else if (is_online)
                              {
                                /* Online index. */
                                node->info.index.index_status = SM_ONLINE_INDEX_BUILDING_IN_PROGRESS;
                                node->info.index.ib_threads = with_online_ret - 1;
                              }
			  }
		      $$ = node;
		}}
	| CREATE			/* 1 */
	  USER				/* 2 */
		{
                  push_msg(MSGCAT_SYNTAX_INVALID_CREATE_USER); 
                  pwd_info.parser_add_user_check = true;
                }	                /* 3 */
	  identifier_without_dot	/* 4 */
	  opt_password			/* 5 */
	  opt_login_capability		/* 6 */
	  opt_groups			/* 7 */
	  opt_members			/* 8 */
	  opt_comment_spec		/* 9 */
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_CREATE_USER);

			if (node)
			  {
			    node->info.create_user.user_name = $4;
			    node->info.create_user.password = $5;
			    node->info.create_user.login_capability = $6;
			    node->info.create_user.groups = $7;
			    node->info.create_user.members = $8;
			    node->info.create_user.comment = $9;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE					/* 1 */
		{ push_msg(MSGCAT_SYNTAX_INVALID_CREATE_TRIGGER); }	/* 2 */
	  TRIGGER 					/* 3 */
	  trigger_name_without_dot			/* 4 */
	  opt_status					/* 5 */
	  opt_priority					/* 6 */
	  trigger_time 					/* 7 */
		{ pop_msg(); }				/* 8 */
	  event_spec 					/* 9 */
	  opt_if_trigger_condition			/* 10 */
	  EXECUTE					/* 11 */
		{ expecting_trigger_plcsql_block = 1; }	/* 12 */
	  opt_trigger_action_time 			/* 13 */
	  create_trigger_action				/* 14 */
	  opt_comment_spec				/* 15 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_CREATE_TRIGGER);

			expecting_trigger_plcsql_block = 0;

			if (node)
			  {
			    node->info.create_trigger.trigger_name = $4;
			    node->info.create_trigger.trigger_status = $5;
			    node->info.create_trigger.trigger_priority = $6;
			    node->info.create_trigger.condition_time = $7;
			    node->info.create_trigger.trigger_event = $9;
			    node->info.create_trigger.trigger_reference = NULL;
			    node->info.create_trigger.trigger_condition = $10;
			    node->info.create_trigger.action_time = $13;
			    node->info.create_trigger.trigger_action = $14;
			    node->info.create_trigger.comment = $15;
			    if ($10 != NULL)
			      {
				node->info.create_trigger.condition_text_start = g_trigger_condition_text_start;
				node->info.create_trigger.condition_text_end = @10.buffer_pos;
			      }
			    node->info.create_trigger.action_text_start = @13.buffer_pos;
			    node->info.create_trigger.action_text_end = @14.buffer_pos;
			    if (this_parser->original_buffer != NULL)
			      {
				node->info.create_trigger.text = this_parser->original_buffer;
				node->info.create_trigger.text_base = 0;
			      }
			    else if (this_parser->file != NULL)
			      {
				/* read from a file: the positions are those of the file */
				int text_base = ($10 != NULL) ? g_trigger_condition_text_start : @13.buffer_pos;

				if (text_base > 0 && @14.buffer_pos > text_base)
				  {
				    node->info.create_trigger.text = pt_read_input_file (text_base, @14.buffer_pos);
				    node->info.create_trigger.text_base = text_base;
				  }
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE					/* 1 */
		{ push_msg(MSGCAT_SYNTAX_INVALID_CREATE_SERIAL); }	/* 2 */
	  SERIAL 					/* 3 */
		{ pop_msg(); }				/* 4 */
	  serial_name_without_dot 			/* 5 */
	  opt_serial_option_list			/* 6 */
	  opt_comment_spec				/* 7 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_CREATE_SERIAL);

			if (node)
			  {
			    node->info.serial.serial_name = $5;

			    /* container order
			     * 0: start_val
			     * 1: increment_val,
			     * 2: max_val,
			     * 3: no_max,
			     * 4: min_val,
			     * 5: no_min,
			     * 6: cyclic,
			     * 7: no_cyclic,
			     * 8: cached_num_val,
			     * 9: no_cache,
			     */

			    node->info.serial.start_val = CONTAINER_AT_0($6);
			    node->info.serial.increment_val = CONTAINER_AT_1($6);
			    node->info.serial.max_val = CONTAINER_AT_2 ($6);
			    node->info.serial.no_max = (int) TO_NUMBER (CONTAINER_AT_3 ($6));
			    node->info.serial.min_val = CONTAINER_AT_4 ($6);
			    node->info.serial.no_min = (int) TO_NUMBER (CONTAINER_AT_5 ($6));
			    node->info.serial.cyclic = (int) TO_NUMBER (CONTAINER_AT_6 ($6));
			    node->info.serial.no_cyclic = (int) TO_NUMBER (CONTAINER_AT_7 ($6));
			    node->info.serial.cached_num_val = CONTAINER_AT_8 ($6);
			    node->info.serial.no_cache = (int) TO_NUMBER (CONTAINER_AT_9 ($6));
			    node->info.serial.comment = $7;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE					/* 1 */
	  opt_or_replace               		        /* 2 */
	  PACKAGE					/* 3 */
                {                                       /* 4 */
                  // This action comes before opt_body, where the parser can split on BODY, a non-reserved keyword
                  // (CREATE PACKAGE body AS ...). An action is deferred while the parser is split, and then
                  // expecting_pkg_plcsql_text would be set too late, after the lexer has read IS or AS.
		  PT_NODE *node = parser_new_node (this_parser, PT_CREATE_PACKAGE);
		  parser_push_hint_node (node);
                  expecting_pkg_plcsql_text = 1;
		  push_msg(MSGCAT_SYNTAX_INVALID_CREATE_PACKAGE);
                }
          opt_pkg_body                                  /* 5 */
	  package_name_without_dot                      /* 6 */
	  opt_pkg_authid                                /* 7 */
	  is_or_as plcsql_text                          /* 8, 9 */
	  opt_comment_spec				/* 10 */
		{{
                        pop_msg();

                        PT_NODE *node = parser_pop_hint_node ();
                        assert (node);

                        // package blocks after IS/AS have the same syntax as SP body
			PT_NODE *plcsql_block = parser_new_node (this_parser, PT_SP_BODY);
			if (plcsql_block)
			  {
			    plcsql_block->info.sp_body.lang = SP_LANG_PLCSQL;
                            if (g_query_string) {
                                plcsql_block->info.sp_body.impl = pt_create_string_literal_node_w_charset_coll(
                                        g_query_string + g_plcsql_text_pos, $9);
                            } else {
                                // loaddb -s <file> or csql -i <file> --no-single-line: no original buffer.
                                // Get the SQL user text and the block from the file, as for stored procedures.
                                assert(this_parser->original_buffer == NULL);
                                assert(this_parser->file);

                                int start = @1.buffer_pos - 6;  // 6 : length of "create"
                                int spec_start = @8.buffer_pos; // right after is_or_as
                                int spec_end = @9.buffer_pos;
                                int end = @$.buffer_pos;
                                if (pt_set_plcsql_body_impl(node, plcsql_block, start, spec_start, spec_end, end) < 0) {
                                    PT_ERROR (this_parser, node, "failed to get the user SQL from the input file");
                                }
                            }
			  }
                        node->info.pkg.block = plcsql_block;

                        node->info.pkg.or_replace = $2;
                        node->info.pkg.for_body = $5;
                        node->info.pkg.name = $6;
                        node->info.pkg.auth_id = (PT_MISC_TYPE) $7;
                        node->info.pkg.comment = $10;

                        // AUTHID is a property of the package, given in its specification as in Oracle. The PL/CSQL
                        // compiler refuses AUTHID CALLER and AUTHID CURRENT_USER, which are not supported yet.
                        if ($5 && $7 != PT_MISC_DUMMY)
                          {
                            PT_ERROR (this_parser, node, "AUTHID cannot be given for a package body");
                          }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE					/* 1 */
	  opt_or_replace               		        /* 2 */
	  PROCEDURE					/* 3 */
		{ 					/* 4 */
		  PT_NODE* node = parser_new_node (this_parser, PT_CREATE_STORED_PROCEDURE);
		  parser_push_hint_node (node);
		  push_msg(MSGCAT_SYNTAX_INVALID_CREATE_PROCEDURE);
                  expecting_pl_lang_spec = 1;
		}
	  procedure_or_function_name_without_dot        /* 5 */
	  opt_sp_param_list	                        /* 6 */
          opt_sp_option_list                            /* 7 */
	  is_or_as pl_language_spec		        /* 8, 9 */
	  opt_comment_spec				/* 10 */
		{ pop_msg(); }
		{{
                        PT_NODE *node = parser_pop_hint_node ();
			if (node)
			  {
                            PT_NODE* body = $9;
                            if (body->info.sp_body.lang == SP_LANG_PLCSQL && body->info.sp_body.impl == NULL)
                              {
                                // In particular, this happens for two cases:
                                //   . cubrid loaddb -s <file> ... (loading a schema file with loaddb utility)
                                //   . csql -i <file> --no-single-line ... (running csql with -i and --no-single-line)
                                // in which case parser->original_buffer is NULL.
                                // Without the original buffer, We need to get the SQL user text from the file.
                                assert(this_parser->original_buffer == NULL);
                                assert(this_parser->file);

                                int start = @1.buffer_pos - 6;  // 6 : length of "create"
                                int spec_start = @8.buffer_pos; // right after is_or_as
                                int spec_end = @9.buffer_pos;
                                int end = @$.buffer_pos;
                                if (pt_set_plcsql_body_impl(node, body, start, spec_start, spec_end, end) < 0) {
                                    PT_ERROR (this_parser, node, "failed to get the user SQL from the input file");
                                }
                              }

			    node->info.sp.or_replace = $2;
			    node->info.sp.name = $5;
			    node->info.sp.type = PT_SP_PROCEDURE;
			    node->info.sp.auth_id = (int) TO_NUMBER(CONTAINER_AT_0($7));
                            if (node->info.sp.auth_id == 0)
                              {
                                node->info.sp.auth_id = PT_AUTHID_OWNER;
                              }
                            if (TO_NUMBER (CONTAINER_AT_1 ($7)) != 0)
                              {
                                /* DETERMINISTIC | NOT DETERMINISTIC is allowed only for functions */
                                PT_ERROR (this_parser, node, "DETERMINISTIC can be specified only for FUNCTION");
                              }
                            if (((int) TO_NUMBER (CONTAINER_AT_2 ($7)) & (0x01 << SP_OPTION_PARALLEL_ENABLE)) != 0)
                              {
                                /* PARALLEL_ENABLE is allowed only for functions: a procedure never appears in a
                                 * query expression, so the declaration could not take effect anywhere */
                                PT_ERROR (this_parser, node, "PARALLEL_ENABLE can be specified only for FUNCTION");
                              }
                            node->info.sp.parallel_enable = 0;
			    node->info.sp.param_list = $6;
			    node->info.sp.ret_type = PT_TYPE_NONE;
			    node->info.sp.ret_data_type = NULL;
			    node->info.sp.body = $9;
			    node->info.sp.comment = $10;

			    pt_set_sp_owner_to_table_column_types (node);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE                        		/* 1 */
	  opt_or_replace                		/* 2 */
	  FUNCTION					/* 3 */
		{ 					/* 4 */
			PT_NODE* node = parser_new_node (this_parser, PT_CREATE_STORED_PROCEDURE);
			parser_push_hint_node (node);
			push_msg(MSGCAT_SYNTAX_INVALID_CREATE_FUNCTION);
                        expecting_pl_lang_spec = 1;
		}
	  procedure_or_function_name_without_dot        /* 5 */
	  opt_sp_param_list	                        /* 6 */
	  RETURN sp_return_type		                /* 7, 8 */
          opt_sp_option_list                            /* 9 */
	  is_or_as pl_language_spec		        /* 10, 11 */
	  opt_comment_spec				/* 12 */
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_pop_hint_node ();
			if (node)
			  {
                            int ret_type;
                            PT_NODE* body = $11;
                            if (body->info.sp_body.lang == SP_LANG_PLCSQL && body->info.sp_body.impl == NULL)
                              {
                                // In particular, this happens for two cases:
                                //   . cubrid loaddb -s <file> ... (loading a schema file with loaddb utility)
                                //   . csql -i <file> --no-single-line ... (running csql with -i and --no-single-line)
                                // in which case parser->original_buffer is NULL.
                                // Without the original buffer, We need to get the SQL user text from the file.
                                assert(this_parser->original_buffer == NULL);
                                assert(this_parser->file);

                                int start = @1.buffer_pos - 6;      // 6 : length of "create"
                                int spec_start = @10.buffer_pos;    // right after is_or_as
                                int spec_end = @11.buffer_pos;
                                int end = @$.buffer_pos;
                                if (pt_set_plcsql_body_impl(node, body, start, spec_start, spec_end, end) < 0) {
                                    PT_ERROR (this_parser, node, "failed to get the user SQL from the input file");
                                }
                              }

			    node->info.sp.or_replace = $2;
			    node->info.sp.name = $5;
			    node->info.sp.type = PT_SP_FUNCTION;
                            node->info.sp.auth_id = (int) TO_NUMBER(CONTAINER_AT_0($9));
                            if (node->info.sp.auth_id == 0)
                              {
                                node->info.sp.auth_id = PT_AUTHID_OWNER;
                              }
                            node->info.sp.dtrm_type = (int) TO_NUMBER(CONTAINER_AT_1($9));
                            if (node->info.sp.dtrm_type == 0)
                              {
                                node->info.sp.dtrm_type = PT_NOT_DETERMINISTIC;
                              }
                            node->info.sp.parallel_enable =
                              ((int) TO_NUMBER (CONTAINER_AT_2 ($9)) & (0x01 << SP_OPTION_PARALLEL_ENABLE)) ? 1 : 0;
			    node->info.sp.param_list = $6;

                            ret_type = (int) TO_NUMBER(CONTAINER_AT_0($8));
                            if (ret_type == PT_TYPE_SYS_REFCURSOR) {

                                // the return type is SYS_REFCURSOR

                                if (body->info.sp_body.lang != SP_LANG_PLCSQL) {
                                    PT_ERROR (this_parser, node, "SYS_REFCURSOR return type can be used only in PL/CSQL functions");
                                }
                                // In PL/CSQL, CURSOR is not a type name, and hence one cannot use it as the return type of a function.
                                // But, the return type CURSOR of JSP and the return type SYS_REFCURSOR of PL/CSQL
                                // indicate the same kind of function results, the result of a SELECT query done in the SP.
                                // So, unify them as PT_TYPE_RESULTSET to simplify later processes of semantic check and execution.
                                // PT_TYPE_SYS_REFCURSOR will not appear in any later processing logics of statements.
                                ret_type = PT_TYPE_RESULTSET;
                            } else if (ret_type == PT_TYPE_RESULTSET) {

                                // the return type is CURSOR

                                if (body->info.sp_body.lang == SP_LANG_PLCSQL) {
                                    PT_ERROR (this_parser, node, "CURSOR return type cannot be used in PL/CSQL functions");
                                }
                            }
			    node->info.sp.ret_type = ret_type;

			    node->info.sp.ret_data_type = CONTAINER_AT_1($8);
			    node->info.sp.body = $11;
			    node->info.sp.comment = $12;

			    pt_set_sp_owner_to_table_column_types (node);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE IdName
		{{
			push_msg (MSGCAT_SYNTAX_INVALID_CREATE);
			csql_yyerror_explicit (@2.first_line, @2.first_column);
                        YYABORT;
		}}
	| CREATE					/* 1 */
		{					/* 2 */
			PT_NODE* qc = parser_new_node(this_parser, PT_CREATE_ENTITY);
			parser_push_hint_node(qc);
		}
	  opt_hint_list					/* 3 */
	  of_class_table_type				/* 4 */
	  opt_if_not_exists				/* 5 */
	  class_name_without_dot			/* 6 */
	  LIKE						/* 7 */
	  class_name					/* 8 */
		{{
			PT_NODE *qc = parser_pop_hint_node ();

			if (qc)
			  {
			    qc->info.create_entity.if_not_exists = $5;
			    qc->info.create_entity.entity_name = $6;
			    qc->info.create_entity.entity_type = PT_CLASS;
			    qc->info.create_entity.create_like = $8;
			  }

			$$ = qc;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE					/* 1 */
		{					/* 2 */
			PT_NODE* qc = parser_new_node(this_parser, PT_CREATE_ENTITY);
			parser_push_hint_node(qc);
		}
	  opt_hint_list					/* 3 */
	  of_class_table_type				/* 4 */
	  opt_if_not_exists				/* 5 */
	  class_name_without_dot			/* 6 */
	  '('						/* 7 */
	  LIKE						/* 8 */
	  class_name					/* 9 */
	  ')'						/* 10 */
		{{
			PT_NODE *qc = parser_pop_hint_node ();

			if (qc)
			  {
			    qc->info.create_entity.if_not_exists = $5;
			    qc->info.create_entity.entity_name = $6;
			    qc->info.create_entity.entity_type = PT_CLASS;
			    qc->info.create_entity.create_like = $9;
			  }

			$$ = qc;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE SERVER dblink_server_name '(' connect_info ')'
		{{
                        PT_NODE *node = parser_new_node (this_parser, PT_CREATE_SERVER);
			if (node)
			  {
                                node->info.create_server.server_name = $3;
                                if ($3->next)
                                  {
                                     node->info.create_server.owner_name = $3->next;
                                     $3->next = NULL;
                                  }

                                PT_CREATE_SERVER_INFO *si = &node->info.create_server;
                                /* container order
                                * 1: HOST(IP/NAME)
                                * 2: PORT
                                * 3: DBNMAE
                                * 4: USER
                                * 5: PASSWORD
                                * 6: PROPERTIES
                                * 7: COMMENT
                                */
                                si->host = CONTAINER_AT_0($5);
                                si->port = CONTAINER_AT_1($5);
                                si->dbname = CONTAINER_AT_2($5);
                                si->user = CONTAINER_AT_3($5);
                                si->pwd = CONTAINER_AT_4($5);
                                if (si->pwd == NULL)
                                {
                                   PT_NODE *val = parser_new_node (this_parser, PT_VALUE);
                                   if (val)                    
                                     {
                                        char    cipher[512];

                                        val->type_enum = PT_TYPE_CHAR;
                                        val->info.value.string_type = ' ';

                                        if (pt_check_dblink_password(this_parser, NULL, cipher, sizeof(cipher)) == NO_ERROR)
                                        {
                                          val->info.value.data_value.str =
                                                pt_append_bytes (this_parser, NULL, cipher, strlen (cipher));
                                        }
                                        PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, val);
                                     }
                                     si->pwd = val;
                                      
                                     if (si->user)
                                     {
                                        pt_add_password_offset(si->user->buffer_pos, si->user->buffer_pos, true, en_server_password);
                                     }
                                }

                                if ( !si->host || !si->port || !si->dbname || !si->user || !si->pwd)
                                  { 
                                      PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					     MSGCAT_SEMANTIC_SERVER_MISSING_REQUIRED);
                                  }
                                si->prop = CONTAINER_AT_5($5);
                                si->comment = CONTAINER_AT_6($5);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE			/* 1 */
	  opt_create_synonym		/* 2 */
	  SYNONYM			/* 3 */
	  	{ push_msg (MSGCAT_SYNTAX_SYNONYM_INVALID_CREATE); }	/* 4 */
	  synonym_name_without_dot	/* 5 */
	  For				/* 6 */
	  class_name_for_synonym   	/* 7 */
	  opt_comment_spec		/* 8 */
	  	{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_CREATE_SYNONYM);
			PT_MISC_TYPE synonym_access_modifier;

			if (node)
			  {
			    PT_SYNONYM_OR_REPLACE (node) = TO_NUMBER (CONTAINER_AT_0 ($2));
			    PT_SYNONYM_ACCESS_MODIFIER (node) = TO_NUMBER (CONTAINER_AT_1 ($2));
			    PT_SYNONYM_NAME (node) = $5;
			    PT_SYNONYM_TARGET_NAME (node) = $7;
			    PT_SYNONYM_COMMENT (node) = $8;

			    synonym_access_modifier = PT_SYNONYM_ACCESS_MODIFIER (node);
			    if (synonym_access_modifier == PT_PUBLIC)
			      {
				PT_ERROR (this_parser, node, "PUBLIC SYNONYM is not supported.");
			      }

			    assert (PT_SYNONYM_TARGET_NAME (node) != NULL);
			    if (PT_NAME_INFO_IS_FLAGED (PT_SYNONYM_TARGET_NAME (node), PT_NAME_INFO_SERVER_SPECIFIED))
			      {
				PT_SYNONYM_IS_DBLINKED (node) = 1;
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE SENSITIVITY LABEL GRADE sensitivity_label_name LEVEL unsigned_int32 opt_comment_spec
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_CREATE_SENSITIVITY_LABEL);

			if (node)
			  {
			    node->info.sensitivity_label.kind = PT_SENSITIVITY_LABEL_GRADE;
			    node->info.sensitivity_label.name = $5;
			    node->info.sensitivity_label.level = $7;
			    node->info.sensitivity_label.comment = $8;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE SENSITIVITY LABEL sensitivity_label_info_type_or_source sensitivity_label_name opt_comment_spec
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_CREATE_SENSITIVITY_LABEL);

			if (node)
			  {
			    node->info.sensitivity_label.kind = $4;
			    node->info.sensitivity_label.name = $5;
			    node->info.sensitivity_label.comment = $6;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE SENSITIVITY LABEL sensitivity_label_on_column
		{{
			$$ = $4;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CREATE OR REPLACE SENSITIVITY LABEL sensitivity_label_on_column
		{{
			PT_NODE *node = $6;

			if (node)
			  {
			    node->info.sensitivity_label.or_replace = 1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_body
	: /* empty */
		{{
			$$ = 0;
		}}
	| BODY
		{{
			$$ = 1;
		}}
	;

opt_pkg_body
	: /* empty */
		{{
			$$ = 0;
		}}
	| BODY
		{{
			// CREATE PACKAGE pushed the message for a specification before the parser could tell the two apart
			pop_msg ();
			push_msg (MSGCAT_SYNTAX_INVALID_CREATE_PACKAGE_BODY);
			$$ = 1;
		}}
	;

class_name_for_synonym
	: class_name
		{ $$ = $1; }
	| class_name_with_server_name
		{
		  PT_NODE *cname = CONTAINER_AT_0 ($1);
		  PT_NODE *sname = CONTAINER_AT_1 ($1);

		  if (cname && sname)
		    {
		      if (cname->info.name.resolved)
			{
			  cname->info.name.original = pt_append_string (this_parser, ".", cname->info.name.original);
			  cname->info.name.original = pt_append_string (this_parser, cname->info.name.resolved, cname->info.name.original);
			  cname->info.name.resolved = NULL;
			}
		      cname->info.name.original = pt_append_string (this_parser, cname->info.name.original, "@");
		      cname->info.name.original = pt_append_string (this_parser, cname->info.name.original, sname->info.name.original);

		      if (strlen (cname->info.name.original) >= DB_MAX_IDENTIFIER_LENGTH)
			{
			  PT_ERRORf2 (this_parser, cname, "Object name [%s] not allowed. It cannot exceed %d bytes.",
				      cname->info.name.original, DB_MAX_IDENTIFIER_LENGTH - 1);
			}

		      PT_NAME_INFO_SET_FLAG (cname, PT_NAME_INFO_SERVER_SPECIFIED);

		      parser_free_tree(this_parser, sname);
		    }

		  $$ = cname;
		}
	;

opt_serial_option_list
	: /* empty */
		{{
			container_11 ctn;
			memset(&ctn, 0x00, sizeof(container_11));
			$$ = ctn;
		}}
	| serial_option_list
		{{
			$$ = $1;
		}}
	;

opt_serial_option_list_or_owner_clause
	: /* empty */
		{{
			container_11 ctn;
			memset(&ctn, 0x00, sizeof(container_11));
			$$ = ctn;
		}}
	| serial_option_list
		{{
			$$ = $1;
		}}
	| serial_owner_clause
		{{
			$$ = $1;
		}}
	;

serial_option_list
	: serial_option_list of_serial_option
		{{
			/* container order
			 * 1: start_val
			 *
			 * 2: increment_val,
			 *
			 * 3: max_val,
			 * 4: no_max,
			 *
			 * 5: min_val,
			 * 6: no_min,
			 *
			 * 7: cyclic,
			 * 8: no_cyclic,
			 *
			 * 9: cached_num_val,
			 * 10: no_cache,
			 */

			container_11 ctn = $1;

			PT_NODE* node = pt_top(this_parser);
			PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)

			switch(TO_NUMBER (CONTAINER_AT_0($2)))
			  {
			  case SERIAL_START:
				if (ctn.c1 != NULL)
				  {
				    PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
						MSGCAT_SEMANTIC_SERIAL_DUPLICATE_ATTR, "start");
				  }

				ctn.c1 = CONTAINER_AT_1($2);
				break;

			  case SERIAL_INC:
				if (ctn.c2 != NULL)
				  {
				    PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
						MSGCAT_SEMANTIC_SERIAL_DUPLICATE_ATTR, "increment");
				  }

				ctn.c2 = CONTAINER_AT_1($2);
				break;

			  case SERIAL_MAX:
				if (ctn.c3 != NULL || TO_NUMBER(ctn.c4) != 0)
				  {
				    PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
						MSGCAT_SEMANTIC_SERIAL_DUPLICATE_ATTR, "max");
				  }

				ctn.c3 = CONTAINER_AT_1($2);
				ctn.c4 = CONTAINER_AT_2($2);
				break;

			  case SERIAL_MIN:
				if (ctn.c5 != NULL || TO_NUMBER(ctn.c6) != 0)
				  {
				    PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
						MSGCAT_SEMANTIC_SERIAL_DUPLICATE_ATTR, "min");
				  }

				ctn.c5 = CONTAINER_AT_1($2);
				ctn.c6 = CONTAINER_AT_2($2);
				break;

			  case SERIAL_CYCLE:
				if (TO_NUMBER(ctn.c7) != 0 || TO_NUMBER(ctn.c8) != 0)
				  {
				    PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
						MSGCAT_SEMANTIC_SERIAL_DUPLICATE_ATTR, "cycle");
				  }

				ctn.c7 = CONTAINER_AT_1($2);
				ctn.c8 = CONTAINER_AT_2($2);
				break;

			  case SERIAL_CACHE:
				if (TO_NUMBER(ctn.c9) != 0 || TO_NUMBER(ctn.c10) != 0)
				  {
				    PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
						MSGCAT_SEMANTIC_SERIAL_DUPLICATE_ATTR, "cache");
				  }

				ctn.c9 = CONTAINER_AT_1($2);
				ctn.c10 = CONTAINER_AT_2($2);
				break;
			  }

			$$ = ctn;
		}}
	| of_serial_option
		{{
			/* container order
			 * 1: start_val
			 *
			 * 2: increment_val,
			 *
			 * 3: max_val,
			 * 4: no_max,
			 *
			 * 5: min_val,
			 * 6: no_min,
			 *
			 * 7: cyclic,
			 * 8: no_cyclic,
			 *
			 * 9: cached_num_val,
			 * 10: no_cache,
			 */

			container_11 ctn;
			memset(&ctn, 0x00, sizeof(container_11));

			switch(TO_NUMBER (CONTAINER_AT_0($1)))
			  {
			  case SERIAL_START:
				ctn.c1 = CONTAINER_AT_1($1);
				break;

			  case SERIAL_INC:
				ctn.c2 = CONTAINER_AT_1($1);
				break;

			  case SERIAL_MAX:
				ctn.c3 = CONTAINER_AT_1($1);
				ctn.c4 = CONTAINER_AT_2($1);
				break;

			  case SERIAL_MIN:
				ctn.c5 = CONTAINER_AT_1($1);
				ctn.c6 = CONTAINER_AT_2($1);
				break;

			  case SERIAL_CYCLE:
				ctn.c7 = CONTAINER_AT_1($1);
				ctn.c8 = CONTAINER_AT_2($1);
				break;

			  case SERIAL_CACHE:
				ctn.c9 = CONTAINER_AT_1($1);
				ctn.c10 = CONTAINER_AT_2($1);
				break;
			  }

			$$ = ctn;
		}}
	;

of_serial_option
	: serial_start
		{{
			container_3 ctn;
			SET_CONTAINER_3(ctn, FROM_NUMBER(SERIAL_START), $1, NULL);
			$$ = ctn;
		}}
	| serial_increment
		{{
			container_3 ctn;
			SET_CONTAINER_3(ctn, FROM_NUMBER(SERIAL_INC), $1, NULL);
			$$ = ctn;
		}}
	| serial_min
		{{
			container_3 ctn;
			SET_CONTAINER_3(ctn, FROM_NUMBER(SERIAL_MIN), CONTAINER_AT_0($1), CONTAINER_AT_1($1));
			$$ = ctn;
		}}
	| serial_max
		{{
			container_3 ctn;
			SET_CONTAINER_3(ctn, FROM_NUMBER(SERIAL_MAX), CONTAINER_AT_0($1), CONTAINER_AT_1($1));
			$$ = ctn;
		}}
	| of_cycle_nocycle
		{{
			container_3 ctn;
			SET_CONTAINER_3(ctn, FROM_NUMBER(SERIAL_CYCLE), CONTAINER_AT_0($1), CONTAINER_AT_1($1));
			$$ = ctn;
		}}
	| of_cached_num
		{{
			container_3 ctn;
			SET_CONTAINER_3(ctn, FROM_NUMBER(SERIAL_CACHE), CONTAINER_AT_0($1), CONTAINER_AT_1($1));
			$$ = ctn;
		}}
	;

serial_owner_clause
	: of_serial_owner_clause
		{{
		        /* container order
			 * 1: start_val
			 *
			 * 2: increment_val,
			 *
			 * 3: max_val,
			 * 4: no_max,
			 *
			 * 5: min_val,
			 * 6: no_min,
			 *
			 * 7: cyclic,
			 * 8: no_cyclic,
			 *
			 * 9: cached_num_val,
			 * 10: no_cache,
			 * 11: owner,
			 */

			container_11 ctn;
			memset(&ctn, 0x00, sizeof(container_11));

			switch(TO_NUMBER (CONTAINER_AT_0($1)))
			  {
			    case SERIAL_CHANGE_OWNER:
				ctn.c11 = CONTAINER_AT_1($1);
				break;
			  }

			$$ = ctn;
		}}
	;

of_serial_owner_clause
        : OWNER TO identifier
	        {{
			container_3 ctn;
			SET_CONTAINER_3(ctn, FROM_NUMBER(SERIAL_CHANGE_OWNER), $3, NULL);
			$$ = ctn;
	        }}
	;

opt_replace
	: /* empty */
		{{
			$$ = PT_CREATE_SELECT_NO_ACTION;
		}}
	| REPLACE
		{{
			$$ = PT_CREATE_SELECT_REPLACE;
		}}
	;

alter_stmt
	: ALTER						/* 1 */
		{					/* 2 */
			PT_NODE* node = parser_new_node(this_parser, PT_ALTER);
			parser_push_hint_node(node);
		}
	  opt_hint_list					/* 3 */
	  opt_class_type				/* 4 */
	  only_class_name				/* 5 */
		{{
			PT_NODE *node = parser_pop_hint_node ();
			int entity_type = ($4 == PT_EMPTY ? PT_MISC_DUMMY : $4);

			if (node)
			  {
			    node->info.alter.entity_type = entity_type;
			    node->info.alter.entity_name = $5;
			  }

			parser_save_alter_node (node);
		}}
	  alter_clause_cubrid_specific
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    pt_gather_constraints (this_parser, node);
			    pt_split_alter_add_index (this_parser, node);
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER						/* 1 */
		{					/* 2 */
			PT_NODE* node = parser_new_node(this_parser, PT_ALTER);
			parser_push_hint_node(node);
		}
	  opt_hint_list					/* 3 */
	  opt_class_type				/* 4 */
	  only_class_name				/* 5 */
	  alter_clause_list				/* 6 */		%dprec 2
		{{
			PT_NODE *node = NULL;
			int entity_type = ($4 == PT_EMPTY ? PT_MISC_DUMMY : $4);

			for (node = $6; node != NULL; node = node->next)
			  {
			    node->info.alter.entity_type = entity_type;
			    node->info.alter.entity_name = parser_copy_tree (this_parser, $5);
			    pt_gather_constraints (this_parser, node);
			    if (node->info.alter.code == PT_RENAME_ENTITY)
			      {
				node->info.alter.alter_clause.rename.element_type = entity_type;
				/* We can get the original name from info.alter.entity_name */
				node->info.alter.alter_clause.rename.old_name = NULL;
			      }
			    else
			      {
				/* skip the index clause that may be linked after node */
				node = pt_split_alter_add_index (this_parser, node);
			      }
			  }
			parser_free_tree (this_parser, $5);

			$$ = $6;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER				/* 1 */
	  USER				/* 2 */
	  identifier	        	/* 3 */
	  opt_password  	        /* 4 */
	  opt_login_capability		/* 5 */
	  opt_comment_spec              /* 6 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_USER);

			if (node)
			  {
			    node->info.alter_user.user_name = $3;
			    node->info.alter_user.password = $4;
			    node->info.alter_user.login_capability = $5;
			    node->info.alter_user.comment = $6;
			    if (node->info.alter_user.password == NULL
				&& node->info.alter_user.login_capability == PT_MISC_DUMMY
				&& node->info.alter_user.comment == NULL)
			      {
			        PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SYNTAX,
                               MSGCAT_SYNTAX_INVALID_ALTER);
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER				/* 1 */
	  USER				/* 2 */
	  identifier	        	/* 3 */
	  ADD				/* 4 */
	  MEMBERS			/* 5 */
		{ push_msg(MSGCAT_SYNTAX_INVALID_MEMBERS); }
	  identifier_list		/* 7 */
		{ pop_msg(); }
	  opt_comment_spec              /* 9 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_USER);

			if (node)
			  {
			    node->info.alter_user.user_name = $3;
			    node->info.alter_user.code = PT_ADD_MEMBERS;
			    node->info.alter_user.members = $7;
			    node->info.alter_user.comment = $9;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER				/* 1 */
	  USER				/* 2 */
	  identifier	        	/* 3 */
	  DROP  	        	/* 4 */
	  MEMBERS			/* 5 */
		{ push_msg(MSGCAT_SYNTAX_INVALID_MEMBERS); }
	  identifier_list		/* 7 */
		{ pop_msg(); }
	  opt_comment_spec              /* 9 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_USER);

			if (node)
			  {
			    node->info.alter_user.user_name = $3;
			    node->info.alter_user.code = PT_DROP_MEMBERS;
			    node->info.alter_user.members = $7;
			    node->info.alter_user.comment = $9;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER						/* 1 */
	  TRIGGER					/* 2 */
	  trigger_name_list				/* 3 */
	  trigger_status_or_priority_or_change_owner	/* 4 */
	  opt_comment_spec				/* 5 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_TRIGGER);

			PT_NODE *list = parser_new_node (this_parser, PT_TRIGGER_SPEC_LIST);
			if (list)
			  {
			    list->info.trigger_spec_list.trigger_name_list = $3;
			  }

			if (node)
			  {
			    node->info.alter_trigger.trigger_spec_list = list;
			    node->info.alter_trigger.trigger_status = TO_NUMBER (CONTAINER_AT_0 ($4));
			    node->info.alter_trigger.trigger_priority = CONTAINER_AT_1 ($4);
			    node->info.alter_trigger.trigger_owner = CONTAINER_AT_2 ($4);
			    node->info.alter_trigger.comment = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER				/* 1 */
	  TRIGGER			/* 2 */
	  trigger_name			/* 3 */
	  COMMENT comment_value		/* 4, 5 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_TRIGGER);

			PT_NODE *list = parser_new_node (this_parser, PT_TRIGGER_SPEC_LIST);
			if (list)
			  {
			    list->info.trigger_spec_list.trigger_name_list = $3;
			  }

			if (node)
			  {
			    node->info.alter_trigger.trigger_spec_list = list;
			    node->info.alter_trigger.comment = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER						/* 1 */
	  SERIAL					/* 2 */
	  serial_name					/* 3 */
	  opt_serial_option_list_or_owner_clause	/* 4 */
	  opt_comment_spec				/* 5 */
		{{
			/* container order
			 * 0: start_val
			 * 1: increment_val,
			 * 2: max_val,
			 * 3: no_max,
			 * 4: min_val,
			 * 5: no_min,
			 * 6: cyclic,
			 * 7: no_cyclic,
			 * 8: cached_num_val,
			 * 9: no_cache,
			 * 10: owner,
			 */

			PT_NODE *serial_name = $3;
			PT_NODE *start_val = CONTAINER_AT_0 ($4);
			PT_NODE *increment_val = CONTAINER_AT_1 ($4);
			PT_NODE *max_val = CONTAINER_AT_2 ($4);
			int no_max = (int) TO_NUMBER (CONTAINER_AT_3 ($4));
			PT_NODE *min_val = CONTAINER_AT_4 ($4);
			int no_min = (int) TO_NUMBER (CONTAINER_AT_5 ($4));
			int cyclic = (int) TO_NUMBER (CONTAINER_AT_6 ($4));
			int no_cyclic = (int) TO_NUMBER (CONTAINER_AT_7 ($4));
			PT_NODE *cached_num_val = CONTAINER_AT_8 ($4);
			int no_cache = (int) TO_NUMBER (CONTAINER_AT_9 ($4));
			PT_NODE *owner_name = CONTAINER_AT_10 ($4);
			PT_NODE *comment = $5;

			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_SERIAL);
			if (node)
			  {
			    node->info.serial.serial_name = serial_name;
			    node->info.serial.increment_val = increment_val;
			    node->info.serial.start_val = start_val;
			    node->info.serial.max_val = max_val;
			    node->info.serial.no_max = no_max;
			    node->info.serial.min_val = min_val;
			    node->info.serial.no_min = no_min;
			    node->info.serial.cyclic = cyclic;
			    node->info.serial.no_cyclic = no_cyclic;
			    node->info.serial.cached_num_val = cached_num_val;
			    node->info.serial.no_cache = no_cache;
			    node->info.serial.owner_name = owner_name;
			    node->info.serial.comment = comment;
			    node->info.serial.code = PT_SERIAL_OPTION;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)

			if (!start_val && !increment_val && !max_val && !min_val
			    && cyclic == 0 && no_max == 0 && no_min == 0
			    && no_cyclic == 0 && !cached_num_val && no_cache == 0)
			  {
			    if (owner_name != NULL)
			      {
			        node->info.serial.code = PT_CHANGE_OWNER;
			      }
			  }
		}}
	| ALTER						/* 1 */
		{					/* 2 */
			PT_NODE* node = parser_new_node(this_parser, PT_ALTER_INDEX);
			parser_push_hint_node(node);
		}
	  opt_hint_list					/* 3 */
	  opt_reverse					/* 4 */
	  opt_unique					/* 5 */
	  INDEX						/* 6 */
	  identifier					/* 7 */
	  ON_						/* 8 */
	  only_class_name				/* 9 */	  
	  opt_comment_spec				/* 10 */
	  REBUILD					/* 11 */
	  opt_index_parallel				/* 12 */
		{{
		  PT_NODE *node = parser_pop_hint_node ();
		  
                  if (node)
		    {
		      node->info.index.code = PT_REBUILD_INDEX;
		      node->info.index.ib_threads = $12;	/* PARALLEL n; 0 when not given */
                      node->info.index.reverse = $4;
		      node->info.index.unique = $5;
		      node->info.index.index_name = $7;
		      node->info.index.comment = $10;
		      if (node->info.index.index_name)
		        {
		          node->info.index.index_name->info.name.meta_class = PT_INDEX_NAME;
		        }

		      if ($9 != NULL)
		        {
		          PT_NODE *ocs = parser_new_node(this_parser, PT_SPEC);
		          ocs->info.spec.entity_name = $9;
		          ocs->info.spec.only_all = PT_ONLY;
		          ocs->info.spec.meta_class = PT_CLASS;

		          node->info.index.indexed_class = ocs;
		        }
		      }

		  $$ = node;
		  PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER						/* 1 */
	  INDEX						/* 2 */
	  identifier					/* 3 */
	  ON_						/* 4 */
	  only_class_name				/* 5 */
	  COMPACT					/* 6 */
	  opt_compact_fill_factor			/* 7 */
		{{
			/* CBRD-27401: ALTER INDEX idx ON tbl COMPACT [WITH FILL_FACTOR = n] */
			PT_NODE* node = parser_new_node(this_parser, PT_ALTER_INDEX);

			if (node)
			  {
			    node->info.index.code = PT_COMPACT_INDEX;
			    node->info.index.index_name = $3;
			    node->info.index.fill_factor = $7;

			    if (node->info.index.index_name)
			      {
			        node->info.index.index_name->info.name.meta_class = PT_INDEX_NAME;
			      }

			    if ($5 != NULL)
			      {
			        PT_NODE *ocs = parser_new_node(this_parser, PT_SPEC);
			        ocs->info.spec.entity_name = $5;
			        ocs->info.spec.only_all = PT_ONLY;
			        ocs->info.spec.meta_class = PT_CLASS;

			        node->info.index.indexed_class = ocs;
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER						/* 1 */
	  INDEX						/* 2 */
	  identifier					/* 3 */
	  ON_						/* 4 */
	  class_name					/* 5 */
	  COMMENT comment_value 			/* 6, 7 */
		{{
			PT_NODE* node = parser_new_node(this_parser, PT_ALTER_INDEX);

			if (node)
			  {
			    node->info.index.code = PT_CHANGE_INDEX_COMMENT;
			    node->info.index.index_name = $3;
			    node->info.index.comment = $7;

			    if (node->info.index.index_name)
			      {
			        node->info.index.index_name->info.name.meta_class = PT_INDEX_NAME;
			      }

			    if ($5 != NULL)
			      {
			        PT_NODE *ocs = parser_new_node(this_parser, PT_SPEC);
			        ocs->info.spec.entity_name = $5;
			        ocs->info.spec.only_all = PT_ONLY;
			        ocs->info.spec.meta_class = PT_CLASS;

			        node->info.index.indexed_class = ocs;
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER				/* 1 */
	  INDEX				/* 2 */
	  identifier			/* 3 */
	  ON_				/* 4 */
	  class_name			/* 5 */
	  INVISIBLE			/* 6 */
		{{
			PT_NODE* node = parser_new_node(this_parser, PT_ALTER_INDEX);

			if (node)
			  {
			    node->info.index.code = PT_CHANGE_INDEX_STATUS;
			    node->info.index.index_name = $3;
			    node->info.index.index_status = SM_INVISIBLE_INDEX;

			    if (node->info.index.index_name)
			      {
			        node->info.index.index_name->info.name.meta_class = PT_INDEX_NAME;
			      }

			    if ($5 != NULL)
			      {
			        PT_NODE *ocs = parser_new_node(this_parser, PT_SPEC);
			        ocs->info.spec.entity_name = $5;
			        ocs->info.spec.only_all = PT_ONLY;
			        ocs->info.spec.meta_class = PT_CLASS;

			        node->info.index.indexed_class = ocs;
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER				/* 1 */
	  INDEX				/* 2 */
	  identifier			/* 3 */
	  ON_				/* 4 */
	  class_name			/* 5 */
	  VISIBLE			/* 6 */
		{{
			PT_NODE* node = parser_new_node(this_parser, PT_ALTER_INDEX);

			if (node)
			  {
			    node->info.index.code = PT_CHANGE_INDEX_STATUS;
			    node->info.index.index_name = $3;
			    node->info.index.index_status = SM_NORMAL_INDEX;

			    if (node->info.index.index_name)
			      {
			        node->info.index.index_name->info.name.meta_class = PT_INDEX_NAME;
			      }

			    if ($5 != NULL)
			      {
			        PT_NODE *ocs = parser_new_node(this_parser, PT_SPEC);
			        ocs->info.spec.entity_name = $5;
			        ocs->info.spec.only_all = PT_ONLY;
			        ocs->info.spec.meta_class = PT_CLASS;

			        node->info.index.indexed_class = ocs;
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER						/* 1 */
	  view_or_vclass				/* 2 */
	  class_name					/* 3 */
	  AS						/* 4 */
	  csql_query					/* 5 */
	  opt_vclass_comment_spec			/* 6 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER);
			if (node)
			  {
			    node->info.alter.entity_type = PT_VCLASS;
			    node->info.alter.entity_name = $3;
			    node->info.alter.code = PT_RESET_QUERY;
			    node->info.alter.alter_clause.query.query = $5;
			    node->info.alter.alter_clause.query.query_no_list = NULL;
			    node->info.alter.alter_clause.query.attr_def_list = NULL;
			    node->info.alter.alter_clause.query.view_comment = $6;

			    pt_gather_constraints (this_parser, node);
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER
	  view_or_vclass
	  class_name
	  class_comment_spec		%dprec 1
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER);
			if (node)
			  {
			    node->info.alter.entity_type = PT_VCLASS;
			    node->info.alter.entity_name = $3;
			    node->info.alter.code = PT_CHANGE_TABLE_COMMENT;
			    node->info.alter.alter_clause.comment.tbl_comment = $4;

			    pt_gather_constraints (this_parser, node);
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER				/* 1 */
	  procedure_or_function		/* 2 */
	  procedure_or_function_name    /* 3 */
	  opt_owner_clause	        /* 4 */
	  opt_comment_spec		/* 5 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_STORED_PROCEDURE);

			if (node != NULL)
			  {
			    node->info.sp.name = $3;
			    node->info.sp.type = ($2 == 1) ? PT_SP_PROCEDURE : PT_SP_FUNCTION;
			    node->info.sp.ret_type = PT_TYPE_NONE;
			    node->info.sp.owner = $4;
			    node->info.sp.recompile = 0;
			    node->info.sp.comment = $5;
			    if ($4 == NULL && $5 == NULL)
			      {
			        PT_ERRORm (this_parser, node,
			                   MSGCAT_SET_PARSER_SYNTAX,
			                   MSGCAT_SYNTAX_INVALID_ALTER);
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER				/* 1 */
	  procedure_or_function		/* 2 */
	  procedure_or_function_name    /* 3 */
	  COMPILE	                /* 4 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_STORED_PROCEDURE);

			if (node != NULL)
			  {
			    node->info.sp.name = $3;
			    node->info.sp.type = ($2 == 1) ? PT_SP_PROCEDURE : PT_SP_FUNCTION;
			    node->info.sp.ret_type = PT_TYPE_NONE;
			    node->info.sp.recompile = 1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER  SERVER  dblink_server_name alter_server_list
                {{
                        PT_NODE *node = parser_new_node (this_parser, PT_ALTER_SERVER);
			if (node)
			  {
                                const char *str;  
                                bool is_not_allowed = false;  
                                int  item_bits = (int)TO_NUMBER(CONTAINER_AT_9($4));
                                PT_ALTER_SERVER_INFO *server = &node->info.alter_server;

                                node->info.alter_server.server_name = $3;
                                if ($3->next)
                                  {
                                     node->info.alter_server.current_owner_name = $3->next;
                                     $3->next = NULL;
                                  }                                
                                is_not_allowed = (bool)(item_bits == 0);

                                /* container order
                                * 1: HOST(IP/NAME)
                                * 2: PORT
                                * 3: DBNMAE
                                * 4: USER
                                * 5: PASSWORD
                                * 6: PROPERTIES
                                * 7: COMMENT
                                * 8: OWNER
                                * 9: --
                                *10: bits
                                */
                                server->host = CONTAINER_AT_0($4);
                                server->port = CONTAINER_AT_1($4);
                                server->dbname = CONTAINER_AT_2($4);
                                server->user = CONTAINER_AT_3($4);
                                server->pwd = CONTAINER_AT_4($4);
                                server->prop = CONTAINER_AT_5($4);
                                server->comment = CONTAINER_AT_6($4);
                                server->owner_name = CONTAINER_AT_7($4);

                                if (item_bits & (0x01 << CONN_INFO_HOST))
                                {
                                    server->xbits.bit_host = 1;
                                    str = (const char *) PT_VALUE_GET_BYTES (server->host);                                                                       
                                    is_not_allowed |= (!str || str[0] == '\0');
                                }
                                if (item_bits & (0x01 << CONN_INFO_PORT))
                                {
                                    server->xbits.bit_port = 1;
                                    is_not_allowed |= (!server->port);
                                }
                                if (item_bits & (0x01 << CONN_INFO_DBNAME))
                                {
                                    server->xbits.bit_dbname = 1;
                                    str = server->dbname->info.name.original;
                                    is_not_allowed |= (!str || str[0] == '\0');
                                }
                                if (item_bits & (0x01 << CONN_INFO_USER))
                                {
                                    server->xbits.bit_user = 1;
                                    str = server->user->info.name.original;
                                    is_not_allowed |= (!str || str[0] == '\0');
                                }  
                                if (item_bits & (0x01 << CONN_INFO_PASSWORD))
                                {
                                    server->xbits.bit_pwd = 1;
                                }
                                if (item_bits & (0x01 << CONN_INFO_PROPERTIES))
                                {
                                    server->xbits.bit_prop = 1;
                                }
                                if (item_bits & (0x01 << CONN_INFO_COMMENT))
                                {
                                    server->xbits.bit_comment = 1;
                                }  
                                if (item_bits & (0x01 << CONN_INFO_OWNER))
                                {
                                    server->xbits.bit_owner = 1;
                                    str = server->owner_name->info.name.original;
                                    is_not_allowed |= (!str || str[0] == '\0');
                                }

                                if (is_not_allowed)
                                  {                                       
                                        PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					     MSGCAT_SEMANTIC_SERVER_MISSING_REQUIRED);
                                  }                 
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER				/* 1 */
	  opt_access_modifier		/* 2 */
	  SYNONYM			/* 3 */
		{ push_msg (MSGCAT_SYNTAX_SYNONYM_INVALID_ALTER); }	/* 4 */
	  synonym_name			/* 5 */
	  opt_alter_synonym		/* 6 */
	  opt_comment_spec		/* 7 */
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_SYNONYM);
			PT_MISC_TYPE synonym_access_modifier;

			if (node)
			  {
			    PT_SYNONYM_ACCESS_MODIFIER (node) = $2;
			    PT_SYNONYM_NAME (node) = $5;
			    PT_SYNONYM_TARGET_NAME (node) = $6;
			    PT_SYNONYM_COMMENT (node) = $7;

			    if (PT_SYNONYM_TARGET_NAME (node) == NULL && PT_SYNONYM_COMMENT (node) == NULL)
			      {
				PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SYNTAX, MSGCAT_SYNTAX_SYNONYM_ALTER_NO_OPTION);
			      }

			    synonym_access_modifier = PT_SYNONYM_ACCESS_MODIFIER (node);
			    if (synonym_access_modifier == PT_PUBLIC)
			      {
				PT_ERROR (this_parser, node, "PUBLIC SYNONYM is not supported.");
			      }

			    if (PT_SYNONYM_TARGET_NAME (node) != NULL)
			      {
				if (PT_NAME_INFO_IS_FLAGED (PT_SYNONYM_TARGET_NAME (node), PT_NAME_INFO_SERVER_SPECIFIED))
				  {
				    PT_SYNONYM_IS_DBLINKED (node) = 1;
				  }
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)

		}}
	| ALTER PACKAGE                 /* 1, 2 */
	  package_name_without_dot      /* 3 */
	  opt_owner_clause	        /* 4 */
	  opt_comment_spec		/* 5 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_PACKAGE);

			if (node != NULL)
			  {
			    node->info.pkg.name = $3;
			    node->info.pkg.owner = $4;
			    node->info.pkg.comment = $5;
			    if ($4 == NULL && $5 == NULL)
			      {
			        PT_ERRORm (this_parser, node,
			                   MSGCAT_SET_PARSER_SYNTAX,
			                   MSGCAT_SYNTAX_INVALID_ALTER);
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER PACKAGE                 /* 1, 2 */
	  package_name_without_dot      /* 3 */
	  COMPILE	                /* 4 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_PACKAGE);

			if (node != NULL)
			  {
			    node->info.pkg.name = $3;
			    node->info.pkg.recompile = 1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER SENSITIVITY LABEL GRADE sensitivity_label_name opt_sensitivity_label_level opt_comment_spec
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_SENSITIVITY_LABEL);

			if (node)
			  {
			    node->info.sensitivity_label.kind = PT_SENSITIVITY_LABEL_GRADE;
			    node->info.sensitivity_label.name = $5;
			    node->info.sensitivity_label.level = $6;
			    node->info.sensitivity_label.comment = $7;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER SENSITIVITY LABEL sensitivity_label_info_type_or_source sensitivity_label_name opt_comment_spec
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_SENSITIVITY_LABEL);

			if (node)
			  {
			    node->info.sensitivity_label.kind = $4;
			    node->info.sensitivity_label.name = $5;
			    node->info.sensitivity_label.comment = $6;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER SENSITIVITY LABEL GRADE sensitivity_label_name RENAME AS sensitivity_label_name
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_SENSITIVITY_LABEL);

			if (node)
			  {
			    node->info.sensitivity_label.kind = PT_SENSITIVITY_LABEL_GRADE;
			    node->info.sensitivity_label.name = $5;
			    node->info.sensitivity_label.new_name = $8;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER SENSITIVITY LABEL sensitivity_label_info_type_or_source sensitivity_label_name
	  RENAME AS sensitivity_label_name
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER_SENSITIVITY_LABEL);

			if (node)
			  {
			    node->info.sensitivity_label.kind = $4;
			    node->info.sensitivity_label.name = $5;
			    node->info.sensitivity_label.new_name = $8;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

view_or_vclass
	: VIEW   { }
	| VCLASS { }
	;

alter_clause_list
	: alter_clause_list ',' prepare_alter_node alter_clause_for_alter_list
		{{
			$$ = parser_make_link ($1, parser_get_alter_node ());
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| /* The first node in the list is the one that was pushed for hints. */
		{
			PT_NODE *node = parser_pop_hint_node ();
			parser_save_alter_node (node);
		}
	 alter_clause_for_alter_list
		{{
			$$ = parser_get_alter_node ();
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

prepare_alter_node
	: /* empty */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ALTER);
			parser_save_alter_node (node);
		}}
	;

only_class_name
	: ONLY user_specified_name
		{ $$ = $2; }
	| user_specified_name
		{ $$ = $1; }
	;

only_class_name_or_with_server_name
        : only_class_name
               { $$ = $1; }
        | class_name_with_server_name
                {{
                        PT_NODE *scs = parser_new_node (this_parser, PT_SPEC);
			if (scs)
			  {
                            scs->info.spec.entity_name = CONTAINER_AT_0 ($1);
			    /* for DBLink DML */
                            scs->info.spec.remote_server_name = CONTAINER_AT_1 ($1);

			    scs->info.spec.only_all = PT_ONLY;
			    scs->info.spec.meta_class = PT_CLASS;			    
			  }
                    
                        $$ = scs;                       
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
	;

rename_stmt
	: RENAME opt_class_type rename_class_list
		{{
			PT_NODE *node = NULL;
			int entity_type = ($2 == PT_EMPTY ? PT_CLASS : $2);

			for (node = $3; node != NULL; node = node->next)
			  {
			    node->info.rename.entity_type = entity_type;
			  }

			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| RENAME TRIGGER trigger_name as_or_to trigger_name
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_RENAME_TRIGGER);

			if (node)
			  {
			    node->info.rename_trigger.old_name = $3;
			    node->info.rename_trigger.new_name = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| RENAME SERVER dblink_server_name as_or_to identifier_without_dot
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_RENAME_SERVER);
			if (node)
			  {
			    node->info.rename_server.old_name = $3;
                            node->info.rename_server.owner_name = $3->next;
                            $3->next = NULL;
                            node->info.rename_server.new_name = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| RENAME			/* 1 */
	  opt_access_modifier		/* 2 */
	  SYNONYM			/* 3 */
		{ push_msg (MSGCAT_SYNTAX_SYNONYM_INVALID_RENAME); }	/* 4 */
	  synonym_name			/* 5 */
	  as_or_to			/* 6 */
	  synonym_name_without_dot	/* 7 */
	  	{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_RENAME_SYNONYM);
			PT_MISC_TYPE synonym_access_modifier;

			if (node)
			  {
			    PT_SYNONYM_ACCESS_MODIFIER (node) = $2;
			    PT_SYNONYM_OLD_NAME (node) = $5;
			    PT_SYNONYM_NEW_NAME (node) = $7;

			    synonym_access_modifier = PT_SYNONYM_ACCESS_MODIFIER (node);
			    if (synonym_access_modifier == PT_PUBLIC)
			      {
				PT_ERROR (this_parser, node, "PUBLIC SYNONYM is not supported.");
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

rename_class_list
	: rename_class_list ',' rename_class_pair
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| rename_class_pair
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

rename_class_pair
	: only_class_name as_or_to only_class_name
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_RENAME);
			if (node)
			  {
			    node->info.rename.old_name = $1;
			    node->info.rename.new_name = $3;
			    node->info.rename.entity_type = PT_CLASS;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

procedure_or_function
	: PROCEDURE
		{{
			$$ = 1;
		}}
	| FUNCTION
		{{
			$$ = 2;
		}}
	;

opt_owner_clause
	: /* empty */
		{ $$ = NULL; }
	| OWNER TO identifier
		{ $$ = $3; }
	;

as_or_to
	: AS
	| TO
	;

truncate_stmt
	: TRUNCATE opt_table_type class_spec_without_server_name opt_cascade
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRUNCATE);
			if (node)
			  {
			    node->info.truncate.spec = $3;
			    node->info.truncate.is_cascade = $4;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

do_stmt
	: DO expression_
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DO);
			if (node)
			  {
			    PT_NODE *expr = $2, *subq = NULL;

			    if (expr && PT_IS_QUERY_NODE_TYPE (expr->node_type))
			      {
				expr->info.query.flag.single_tuple = 1;

				if ((subq = pt_get_subquery_list (expr)) && subq->next)
				{
				  /* illegal multi-column subquery */
				  PT_ERRORm (this_parser, expr, MSGCAT_SET_PARSER_SEMANTIC,
					     MSGCAT_SEMANTIC_NOT_SINGLE_COL);
				}
			      }

			    node->info.do_.expr = expr;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

drop_stmt
	: DROP opt_class_type opt_if_exists class_spec_list opt_cascade_constraints
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DROP);
			if (node)
			  {
			    node->info.drop.if_exists = ($3 == 1);
			    node->info.drop.spec_list = $4;
			    node->info.drop.is_cascade_constraints = $5;

			    if ($2 == PT_EMPTY)
			      node->info.drop.entity_type = PT_MISC_DUMMY;
			    else
			      node->info.drop.entity_type = $2;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP					/* 1 */
		{				/* 2 */
			PT_NODE* node = parser_new_node(this_parser, PT_DROP_INDEX);
			parser_push_hint_node(node);
		}
	  opt_hint_list					/* 3 */
	  opt_reverse					/* 4 */
	  opt_unique					/* 5 */
	  INDEX						/* 6 */
	  identifier					/* 7 */
	  ON_						/* 8 */
	  only_class_name				/* 9 */
	  opt_index_column_name_list			/* 10 */
		{{
			PT_NODE *node = parser_pop_hint_node ();
			PT_NODE *ocs = parser_new_node(this_parser, PT_SPEC);

			if (node && ocs)
			  {
			    PT_NODE *col, *temp;
			    node->info.index.reverse = $4;
			    node->info.index.unique = $5;
			    node->info.index.index_name = $7;
			    if (node->info.index.index_name)
			      {
				node->info.index.index_name->info.name.meta_class = PT_INDEX_NAME;
			      }

			    ocs->info.spec.entity_name = $9;
			    ocs->info.spec.only_all = PT_ONLY;
			    ocs->info.spec.meta_class = PT_CLASS;
			    PARSER_SAVE_ERR_CONTEXT (ocs, @9.buffer_pos)
			    node->info.index.indexed_class = ocs;

			    col = $10;
			    if (node->info.index.unique)
			      {
			        for (temp = col; temp != NULL; temp = temp->next)
			          {
			            if (temp->info.sort_spec.expr->node_type == PT_EXPR)
			              {
			                /* Currently, not allowed unique with
			                   filter/function index. However, may be
			                   introduced later, if it will be usefull.
			                   Unique filter/function index code is removed
			                   from grammar module only. It is kept yet in
			                   the others modules. This will allow us to
			                   easily support this feature later by adding in
			                   grammar only. If no need such feature,
			                   filter/function code must be removed from all
			                   modules. */
			                PT_ERRORm (this_parser, node,
			                           MSGCAT_SET_PARSER_SYNTAX,
			                           MSGCAT_SYNTAX_INVALID_CREATE_INDEX);
			              }
			          }
			      }
			    node->info.index.column_names = col;

			    $$ = node;
			    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			  }
		}}
	| DROP USER identifier
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DROP_USER);

			if (node)
			  {
			    node->info.drop_user.user_name = $3;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP TRIGGER trigger_name_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DROP_TRIGGER);

			PT_NODE *list = parser_new_node (this_parser, PT_TRIGGER_SPEC_LIST);
			if (list)
			  {
			    list->info.trigger_spec_list.trigger_name_list = $3;
			  }

			if (node)
			  {
			    node->info.drop_trigger.trigger_spec_list = list;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP DEFERRED TRIGGER trigger_spec_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_REMOVE_TRIGGER);

			if (node)
			  {
			    node->info.remove_trigger.trigger_spec_list = $4;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP VARIABLE_ identifier_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DROP_VARIABLE);
			if (node)
			  node->info.drop_variable.var_names = $3;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP SERIAL opt_if_exists serial_name
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DROP_SERIAL);
			if (node)
			  {
			    node->info.serial.if_exists = $3;
			    node->info.serial.serial_name = $4;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP PROCEDURE procedure_or_function_name_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DROP_STORED_PROCEDURE);

			if (node)
			  {
			    node->info.sp.name = $3;
			    node->info.sp.type = PT_SP_PROCEDURE;
			  }


			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP FUNCTION procedure_or_function_name_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DROP_STORED_PROCEDURE);

			if (node)
			  {
			    node->info.sp.name = $3;
			    node->info.sp.type = PT_SP_FUNCTION;
			  }


			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP SERVER opt_if_exists dblink_server_name
		{{
                        PT_NODE *node = parser_new_node (this_parser, PT_DROP_SERVER);

			if (node)
			  {
                            node->info.drop_server.if_exists = $3;
			    node->info.drop_server.server_name = $4;
                            if ($4->next)
                              {
                                node->info.drop_server.owner_name = $4->next;
                                $4->next = NULL;
                              }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP				/* 1 */
	  opt_access_modifier		/* 2 */
	  SYNONYM			/* 3 */
		{ push_msg (MSGCAT_SYNTAX_SYNONYM_INVALID_DROP); }	/* 4 */
	  opt_if_exists			/* 5 */
	  synonym_name			/* 6 */
	  	{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DROP_SYNONYM);
			PT_MISC_TYPE synonym_access_modifier;
			const char *synonym_owner_name = NULL;

			if (node)
			  {
			    PT_SYNONYM_ACCESS_MODIFIER (node) = $2;
			    PT_SYNONYM_IF_EXISTS (node) = $5;
			    PT_SYNONYM_NAME (node) = $6;

			    synonym_access_modifier = PT_SYNONYM_ACCESS_MODIFIER (node);
			    if (synonym_access_modifier == PT_PUBLIC)
			      {
				PT_ERROR (this_parser, node, "PUBLIC SYNONYM is not supported.");
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)

		}}
        | DROP PACKAGE opt_body opt_if_exists package_name_list
		{{

			PT_NODE *node = parser_new_node (this_parser, PT_DROP_PACKAGE);

			if (node)
			  {
			    node->info.pkg.for_body = $3;
			    node->info.pkg.if_exists = $4;
			    node->info.pkg.name = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP SENSITIVITY LABEL sensitivity_label_kind sensitivity_label_name
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DROP_SENSITIVITY_LABEL);

			if (node)
			  {
			    node->info.sensitivity_label.kind = $4;
			    node->info.sensitivity_label.name = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP SENSITIVITY LABEL ON_ COLUMN table_column_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DROP_SENSITIVITY_LABEL);

			if (node)
			  {
			    node->info.sensitivity_label.kind = PT_SENSITIVITY_LABEL_COLUMN;
			    node->info.sensitivity_label.target_list = $6;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP SENSITIVITY LABEL ON_ ALL COLUMNS IN_ TABLE class_name_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DROP_SENSITIVITY_LABEL);

			if (node)
			  {
			    node->info.sensitivity_label.kind = PT_SENSITIVITY_LABEL_TABLE;
			    node->info.sensitivity_label.target_list = $9;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP SENSITIVITY LABEL ON_ ALL COLUMNS IN_ SCHEMA identifier_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DROP_SENSITIVITY_LABEL);

			if (node)
			  {
			    node->info.sensitivity_label.kind = PT_SENSITIVITY_LABEL_SCHEMA;
			    node->info.sensitivity_label.target_list = $9;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| deallocate_or_drop PREPARE identifier
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_DEALLOCATE_PREPARE);

			if (node)
			  {
			    node->info.prepare.name = $3;
			  }


			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| deallocate_or_drop VARIABLE_ session_variable_list
		{{
			PT_NODE *node =
			  parser_new_node (this_parser, PT_DROP_SESSION_VARIABLES);
			if (node)
			  {
			    node->info.prepare.name = $3;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

deallocate_or_drop
	: DEALLOCATE
	| DROP
	;

opt_reverse
	: /* empty */
		{{
			parser_save_is_reverse (false);
			$$ = false;
		}}
	| REVERSE
		{{
			parser_save_is_reverse (true);
			$$ = true;
		}}
	;

opt_unique
	: /* empty */
		{{
			$$ = false;
		}}
	| UNIQUE
		{{
			$$ = true;
		}}
	;

opt_index_column_name_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| index_column_name_list
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

index_column_name_list
	: '(' sort_spec_list ')'
		{{
			if (parser_get_is_reverse())
			{
			  PT_NODE *node;
			  for (node = $2; node != NULL; node = node->next)
			  {
			     node->info.sort_spec.asc_or_desc = PT_DESC;
			  }
			}

		      $$ = $2;
		      PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

update_statistics_stmt
	: UPDATE STATISTICS ON_ only_class_name_list opt_stats_options
		{{
			PT_NODE *ups = parser_new_node (this_parser, PT_UPDATE_STATS);
			if (ups)
			  {
			    ups->info.update_stats.class_list = $4;
			    ups->info.update_stats.all_classes = 0;
			    ups->info.update_stats.with_fullscan = (($5 & 0x01) != 0);
			    ups->info.update_stats.random_seed = (($5 & 0x02) != 0);
			    ups->info.update_stats.no_histogram = (($5 & 0x04) != 0);
			    ups->info.update_stats.drop_histogram = (($5 & 0x08) != 0);
			    ups->info.update_stats.bucket_count = ($5 >> 8);
			    if (($5 & 0x10) != 0)
			      {
				PT_ERRORf (this_parser, ups, "%s", "Duplicated or conflicting UPDATE STATISTICS options.");
			      }
			  }
			$$ = ups;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| UPDATE STATISTICS ON_ ALL CLASSES opt_stats_options
		{{
			PT_NODE *ups = parser_new_node (this_parser, PT_UPDATE_STATS);
			if (ups)
			  {
			    ups->info.update_stats.class_list = NULL;
			    ups->info.update_stats.all_classes = 1;
			    ups->info.update_stats.with_fullscan = (($6 & 0x01) != 0);
			    ups->info.update_stats.random_seed = (($6 & 0x02) != 0);
			    ups->info.update_stats.no_histogram = (($6 & 0x04) != 0);
			    ups->info.update_stats.drop_histogram = (($6 & 0x08) != 0);
			    ups->info.update_stats.bucket_count = ($6 >> 8);
			    if (($6 & 0x10) != 0)
			      {
				PT_ERRORf (this_parser, ups, "%s", "Duplicated or conflicting UPDATE STATISTICS options.");
			      }
			  }
			$$ = ups;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| UPDATE STATISTICS ON_ CATALOG CLASSES opt_stats_options
		{{
			PT_NODE *ups = parser_new_node (this_parser, PT_UPDATE_STATS);
			if (ups)
			  {
			    ups->info.update_stats.class_list = NULL;
			    ups->info.update_stats.all_classes = -1;
			    ups->info.update_stats.with_fullscan = (($6 & 0x01) != 0);
			    ups->info.update_stats.random_seed = (($6 & 0x02) != 0);
			    ups->info.update_stats.no_histogram = (($6 & 0x04) != 0);
			    ups->info.update_stats.drop_histogram = (($6 & 0x08) != 0);
			    ups->info.update_stats.bucket_count = ($6 >> 8);
			    if (($6 & 0x10) != 0)
			      {
				PT_ERRORf (this_parser, ups, "%s", "Duplicated or conflicting UPDATE STATISTICS options.");
			      }
			  }
			$$ = ups;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


only_class_name_list
	: only_class_name_list ',' only_class_name
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| only_class_name
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_invisible
	: /* empty */
		{{
 			$$ = false;
		}}
	| VISIBLE
		{{
			$$ = false;
		}}
	| INVISIBLE
		{{
			$$ = true;
		}}
	;


opt_stats_options
        : /* empty */
                {{
                        $$ = 0;
                }}
        | WITH stats_option_list
                {{
                        $$ = $2;
                }}
        ;

stats_option_list
        : stats_option
                {{
                        $$ = $1;
                }}
        | stats_option_list ',' stats_option
                {{
                        /* stats_option value layout (see the stats_option rule below):
                         *   0x01 FULLSCAN | 0x02 RANDOM SEED | 0x04 NO HISTOGRAM | 0x08 DROP HISTOGRAM
                         *   0x10 poison flag: the combined list is invalid (set here, tested in the
                         *        UPDATE STATISTICS statement rules, where a parse node exists to
                         *        attach the error to)
                         *   bits 8.. : the BUCKETS count, shifted left by 8
                         *
                         * A repeated option kind or a contradictory pair must not OR-merge silently
                         * (WITH 3 BUCKETS, 5 BUCKETS would become 7 buckets), so poison the value when
                         *   1. ((($1 & $3) & 0x0F) != 0)   -- the same flag option appears on both
                         *      sides (e.g. WITH FULLSCAN, FULLSCAN);
                         *   2. (($1 & ~0xFF) != 0 && ($3 & ~0xFF) != 0)   -- both sides carry a
                         *      BUCKETS count (two BUCKETS clauses; their shifted counts would OR);
                         *   3. ((merged & 0x0C) == 0x0C)   -- NO HISTOGRAM and DROP HISTOGRAM are
                         *      both present, which is a contradiction (skip vs remove). */
                        int merged = $1 | $3;
                        if ((($1 & $3) & 0x0F) != 0
                            || (($1 & ~0xFF) != 0 && ($3 & ~0xFF) != 0)
                            || ((merged & 0x0C) == 0x0C))
                          {
                            merged |= 0x10;
                          }
                        $$ = merged;
                }}
        ;

stats_option
        : FULLSCAN
                {{
                        $$ = 0x01;
                }}
        | RANDOM_ SEED_
                {{
                        $$ = 0x02;
                }}
        | NO HISTOGRAM
                {{
                        $$ = 0x04;
                }}
        | DROP HISTOGRAM
                {{
                        $$ = 0x08;
                }}
        | unsigned_integer BUCKETS
                {{
                        /* the count travels shifted left by 8 in an int (stats_option_list), which bounds it at
                         * 0x7FFFFF. A literal past INTEGER is a BIGINT or a NUMERIC whose data_value.i is not its
                         * value, and a count out of range is the user's mistake: both are errors, not a quietly
                         * different number of buckets. */
                        int bcnt = 0;

                        if ($1->type_enum != PT_TYPE_INTEGER || $1->info.value.data_value.i < 1
                            || $1->info.value.data_value.i > 0x7FFFFF)
                          {
                            PT_ERRORf (this_parser, $1, "The number of BUCKETS must be between 1 and %d.", 0x7FFFFF);
                          }
                        else
                          {
                            bcnt = $1->info.value.data_value.i;
                          }
                        $$ = (bcnt << 8);
                }}
        ;


opt_of_to_eq
	: /* empty */
	| TO
	| '='
	;

opt_level_spec
	: ON_
		{{
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);
			if (val)
			  val->info.value.data_value.i = -1;
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| OFF_
		{{
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);
			if (val)
			  val->info.value.data_value.i = 0;
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| unsigned_integer
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| param_
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| host_param_input
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

char_string_literal_list
	: char_string_literal_list ',' char_string_literal
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| char_string_literal
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

table_spec_list
	: table_spec_list  ',' table_spec
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| table_spec
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

extended_table_spec_list
	: extended_table_spec_list ',' table_spec
		{{
			container_2 ctn;
			PT_NODE *n1 = CONTAINER_AT_0 ($1);
			PT_NODE *n2 = $3;
			int number = (int) TO_NUMBER (CONTAINER_AT_1 ($1));
			SET_CONTAINER_2 (ctn, parser_make_link (n1, n2), FROM_NUMBER (number));
			$$ = ctn;
		}}
	| extended_table_spec_list join_table_spec
		{{
			container_2 ctn;
			PT_NODE *n1 = CONTAINER_AT_0 ($1);
			PT_NODE *n2 = $2;
			SET_CONTAINER_2 (ctn, parser_make_link (n1, n2), FROM_NUMBER (1));
			$$ = ctn;
		}}
	| '(' extended_table_spec_list join_table_spec ')'
		{{
			container_2 ctn;
			PT_NODE *n1 = CONTAINER_AT_0 ($2);
			PT_NODE *n2 = $3;
			SET_CONTAINER_2 (ctn, parser_make_link (n1, n2), FROM_NUMBER (1));
			$$ = ctn;
		}}
	| table_spec
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, $1, FROM_NUMBER (0));
			$$ = ctn;
		}}
	;

join_table_spec
	: CROSS JOIN table_spec
		{{
			PT_NODE *sopt = $3;
			if (sopt)
			  sopt->info.spec.join_type = PT_JOIN_CROSS;
			$$ = sopt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| opt_of_inner_left_right JOIN table_spec join_condition
		{{
			PT_NODE *sopt = $3;
			bool natural = false;

			if ($4 == NULL)
			  {
				/* Not exists ON condition, if it is outer join, report error */
				if ($1 == PT_JOIN_LEFT_OUTER
				    || $1 == PT_JOIN_RIGHT_OUTER
				    || $1 == PT_JOIN_FULL_OUTER)
				  {
					PT_ERRORm(this_parser, sopt,
						  MSGCAT_SET_PARSER_SYNTAX,
						  MSGCAT_SYNTAX_OUTER_JOIN_REQUIRES_JOIN_COND);
				  }
			  }
			if (sopt)
			  {
			    sopt->info.spec.natural = natural;
			    sopt->info.spec.join_type = $1;
			    sopt->info.spec.on_cond = $4;
			  }
			$$ = sopt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_restore_pseudoc ();
		}}
	| NATURAL opt_of_inner_left_right JOIN table_spec
		{{
			PT_NODE *sopt = $4;
			bool natural = true;

			if (sopt)
			  {
			    sopt->info.spec.natural = natural;
			    sopt->info.spec.join_type = $2;
			    sopt->info.spec.on_cond = NULL;
			  }
			$$ = sopt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SEMI JOIN table_spec join_condition
		{{
			/* SEMI/ANTI JOIN: explicit Trino-style keyword. ON rule (outer-ref conjunct) enforced in semantic check. */
			PT_NODE *sopt = $3;

			if (sopt)
			  {
			    sopt->info.spec.natural = false;
			    sopt->info.spec.join_type = PT_JOIN_SEMI;
			    sopt->info.spec.on_cond = $4;
			  }
			$$ = sopt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_restore_pseudoc ();
		}}
	| ANTI JOIN table_spec join_condition
		{{
			PT_NODE *sopt = $3;

			if (sopt)
			  {
			    sopt->info.spec.natural = false;
			    sopt->info.spec.join_type = PT_JOIN_ANTI;
			    sopt->info.spec.on_cond = $4;
			  }
			$$ = sopt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_restore_pseudoc ();
		}}
	;

join_condition
	: /* empty */
		{{
			parser_save_and_set_pseudoc (0);
			$$ = NULL;   /* just return NULL */
		}}
	| ON_
		{{
			parser_save_and_set_pseudoc (0);
			parser_save_and_set_wjc (1);
			parser_save_and_set_ic (1);
		}}
	  search_condition
		{{
			PT_NODE *condition = $3;
			bool instnum_flag = false;

			parser_restore_wjc ();
			parser_restore_ic ();

			(void) parser_walk_tree (this_parser, condition,
									 pt_check_instnum_pre, NULL,
									 pt_check_instnum_post, &instnum_flag);
			if (instnum_flag)
			  {
			    PT_ERRORmf(this_parser, condition, MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_EXPR_NOT_ALLOWED_IN_JOIN_COND,
					       "INST_NUM()/ROWNUM");
			  }

			$$ = condition;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_of_inner_left_right
	: /* empty */
		{{
			$$ = PT_JOIN_INNER;
		}}
	| INNER opt_outer
		{{
			$$ = PT_JOIN_INNER;
		}}
	| LEFT opt_outer
		{{
			$$ = PT_JOIN_LEFT_OUTER;
		}}
	| RIGHT opt_outer
		{{
			$$ = PT_JOIN_RIGHT_OUTER;
		}}
	;

opt_outer
	: /* empty */
	| OUTER
	;

table_spec
	: '(' table_spec ')' %dprec 1
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| original_table_spec %dprec 2
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}

original_table_spec
	: class_spec opt_as_identifier_attr_name opt_table_spec_index_hint_list
		{{
			PT_NODE *range_var = NULL;
			PT_NODE *ent = $1;
			if (ent)
			  {
			    PT_NODE *stmt = parser_is_hint_node_empty () ? NULL : parser_pop_hint_node ();

			    if (stmt)
			      {
				if (stmt->node_type == PT_MERGE
				    && ent->info.spec.only_all != PT_ONLY)
				  {
				    PT_ERRORm (this_parser, ent,
					       MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_MERGE_HIERARCHY_NOT_ALLOWED);
				  }
			      }

			    range_var = CONTAINER_AT_0 ($2);
			    if (range_var != NULL)
			      {
					if (ent->info.spec.range_var != NULL)
					  {
						parser_free_tree (this_parser,
										  ent->info.spec.range_var);
					  }
					ent->info.spec.range_var = CONTAINER_AT_0 ($2);
			      }
			    ent->info.spec.as_attr_list = CONTAINER_AT_1 ($2);

			    if ($3)
			      {
				PT_NODE *hint = NULL, *alias = NULL;
				const char *qualifier_name = NULL;

				/* Get qualifier */
				alias = CONTAINER_AT_0 ($2);
				if (alias)
				  {
				    qualifier_name = alias->info.name.original;
				  }
				else if (ent->info.spec.entity_name != NULL)
				  {
				    qualifier_name = ent->info.spec.entity_name->info.name.original;
				  }

				/* Resolve table spec index hint names */
				hint = $3;
				while (hint && qualifier_name)
				  {
				    hint->info.name.resolved =
				      pt_append_string (this_parser, NULL, qualifier_name);

				    hint = hint->next;
				  }

				/* This is an index hint inside a table_spec. Copy index
				   name list to USING INDEX clause */
				if (stmt)
				  {
				    /* copy to using_index */
				    switch (stmt->node_type)
				      {
					case PT_SELECT:
					  stmt->info.query.q.select.using_index =
					    parser_make_link ($3, stmt->info.query.q.select.using_index);
					break;

					case PT_DELETE:
					  stmt->info.delete_.using_index =
					    parser_make_link ($3, stmt->info.delete_.using_index);
					break;

					case PT_UPDATE:
					  stmt->info.update.using_index =
					    parser_make_link ($3, stmt->info.update.using_index);
					  break;

					default:
					  /* if index hint has been specified in
					   * table_spec clause and statement is not
					   * SELECT, UPDATE or DELETE raise error
					   */
					  PT_ERRORm (this_parser, ent,
					    MSGCAT_SET_PARSER_SYNTAX,
					    MSGCAT_SYNTAX_INVALID_INDEX_HINT);
					break;
				      }
				  }
			      }

			    if (stmt)
			      {
				/* push back node */
				parser_push_hint_node (stmt);
			      }
			  }

			$$ = ent;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| meta_class_spec opt_as_identifier_attr_name
		{{
			PT_NODE *ent = $1;
			if (ent)
			  {
			    PT_NODE *stmt = parser_pop_hint_node ();
			    if (stmt && (stmt->node_type == PT_DELETE || stmt->node_type == PT_UPDATE
					 || stmt->node_type == PT_MERGE))
			      {
			        PT_NODE *sel = $1;
			        if (sel && sel->node_type == PT_SELECT)
			          {
				    PT_SELECT_INFO_CLEAR_FLAG (sel, PT_SELECT_INFO_DUMMY);
				  }
			      }
			    parser_push_hint_node (stmt);

			    ent->info.spec.range_var = CONTAINER_AT_0 ($2);
			    ent->info.spec.as_attr_list = CONTAINER_AT_1 ($2);

			    parser_remove_dummy_select (&ent);
			  }
			$$ = ent;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| subquery opt_as_identifier_attr_name
		{{
			PT_NODE *ent = parser_new_node (this_parser, PT_SPEC);
			if (ent)
			  {
			    PT_NODE *stmt = parser_pop_hint_node ();
			    if (stmt && (stmt->node_type == PT_DELETE || stmt->node_type == PT_UPDATE
					 || stmt->node_type == PT_MERGE))
			      {
			        PT_NODE *sel = $1;
				if (sel && sel->node_type == PT_SELECT)
				  {
				    PT_SELECT_INFO_CLEAR_FLAG (sel, PT_SELECT_INFO_DUMMY);
				  }
			      }
			    parser_push_hint_node (stmt);

			    ent->info.spec.derived_table = $1;
			    ent->info.spec.derived_table_type = PT_IS_SUBQUERY;

			    ent->info.spec.range_var = CONTAINER_AT_0 ($2);
			    ent->info.spec.as_attr_list = CONTAINER_AT_1 ($2);

			    parser_remove_dummy_select (&ent);
			  }
			$$ = ent;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TABLE '(' expression_ ')' opt_as_identifier_attr_name
		{{
			PT_NODE *ent = parser_new_node (this_parser, PT_SPEC);
			if (ent)
			  {
			    ent->info.spec.derived_table = $3;
			    ent->info.spec.derived_table_type = PT_IS_SET_EXPR;

			    ent->info.spec.range_var = CONTAINER_AT_0 ($5);
			    ent->info.spec.as_attr_list = CONTAINER_AT_1 ($5);

			    parser_remove_dummy_select (&ent);
			  }
			$$ = ent;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| JSON_TABLE json_table_rule opt_as identifier
		{{
			PT_NODE *ent = parser_new_node (this_parser, PT_SPEC);
			if (ent)
			  {
			    ent->info.spec.derived_table = $2;  // json_table_rule
			    ent->info.spec.derived_table_type = PT_DERIVED_JSON_TABLE;
			    ent->info.spec.range_var = $4;      // identifier
			  }
			$$ = ent;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | DBLINK  '('  dblink_expr ')'   dblink_identifier_col_attrs 
                {{
			PT_NODE *ent = parser_new_node (this_parser, PT_SPEC);
			if (ent)
			  {
			    ent->info.spec.derived_table = $3;  // dblink_expr
			    ent->info.spec.derived_table_type = PT_DERIVED_DBLINK_TABLE;                            
			    ent->info.spec.range_var = CONTAINER_AT_0 ($5); // table name                                                        
			    ent->info.spec.derived_table->info.dblink_table.cols = CONTAINER_AT_1 ($5); // def. columns 
			  }
			$$ = ent;                        
		        PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_table_spec_index_hint
	: USE index_or_key '(' identifier_list ')'
		{{
			PT_NODE *list = $4;
			while (list)
			  {
			    list->info.name.meta_class = PT_INDEX_NAME;
			    list = list->next;
			  }

			$$ = $4;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| FORCE index_or_key '(' identifier_list ')'
		{{
			PT_NODE *list = $4;
			while (list)
			  {
			    list->info.name.meta_class = PT_INDEX_NAME;
			    list->etc = (void *) PT_IDX_HINT_FORCE;
			    list = list->next;
			  }

			$$ = $4;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| IGNORE_ index_or_key '(' identifier_list ')'
		{{
			PT_NODE *list = $4;
			while (list)
			  {
			    list->info.name.meta_class = PT_INDEX_NAME;
			    list->etc = (void *) PT_IDX_HINT_IGNORE;
			    list = list->next;
			  }

			  $$ = $4;
			  PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_table_spec_index_hint_list
	: /* empty */
		{{
			$$ = 0;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| opt_table_spec_index_hint_list ',' opt_table_spec_index_hint
		{{
			$$ = parser_make_link($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos);
		}}
	| opt_table_spec_index_hint
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos);
		}}
	;

opt_as_identifier_attr_name
	: /* empty */
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, NULL, NULL);
			$$ = ctn;
		}}
	| opt_as identifier '(' identifier_list ')'
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, $2, $4);
			$$ = ctn;
		}}
	| opt_as identifier
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, $2, NULL);
			$$ = ctn;
		}}
	;

opt_as
	: /* empty */
	| AS
	;

class_spec_list
	: class_spec_list  ',' class_spec_without_server_name
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| class_spec_without_server_name
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

class_spec_without_server_name
        : only_all_class_spec
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '(' only_all_class_spec_list ')'
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

class_spec
	: only_all_class_spec
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| only_all_class_spec_with_server
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '(' only_all_class_spec_list ')'
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

only_all_class_spec_list
	: only_all_class_spec_list ',' only_all_class_spec
		{{
			PT_NODE *result = parser_make_link ($1, $3);
			PT_NODE *p = parser_new_node (this_parser, PT_SPEC);
			if (p)
			  p->info.spec.entity_name = result;
			$$ = p;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| only_all_class_spec
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

meta_class_spec
	: CLASS only_class_name
		{{
			PT_NODE *ocs = parser_new_node (this_parser, PT_SPEC);
			if (ocs)
			  {
			    ocs->info.spec.entity_name = $2;
			    ocs->info.spec.only_all = PT_ONLY;
			    ocs->info.spec.meta_class = PT_META_CLASS;
			  }

			$$ = ocs;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

only_all_class_spec_with_server
	: class_name_with_server_name
		{{
                       PT_NODE *ocs = parser_new_node (this_parser, PT_SPEC);
			if (ocs)
			  {
                            ocs->info.spec.entity_name = CONTAINER_AT_0 ($1);
			    /* for DBLink DML */
                            ocs->info.spec.remote_server_name = CONTAINER_AT_1 ($1);

			    ocs->info.spec.only_all = PT_ONLY;
			    ocs->info.spec.meta_class = PT_CLASS;
			   }

			$$ = ocs;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

only_all_class_spec
	: only_class_name opt_partition_spec
		{{
                       PT_NODE *ocs = NULL;

                       ocs = parser_new_node (this_parser, PT_SPEC);
		       if (ocs)
			 {
			   ocs->info.spec.entity_name = $1;
			   ocs->info.spec.only_all = PT_ONLY;
			   ocs->info.spec.meta_class = PT_CLASS;
			   if ($2)
			     {
			       ocs->info.spec.partition = $2;
			     }
			  }

			$$ = ocs;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALL class_name '(' EXCEPT class_spec_list ')'
		{{
			PT_NODE *acs = parser_new_node (this_parser, PT_SPEC);
			if (acs)
			  {
			    acs->info.spec.entity_name = $2;
			    acs->info.spec.only_all = PT_ALL;
			    acs->info.spec.meta_class = PT_CLASS;

			    acs->info.spec.except_list = $5;
			  }
			$$ = acs;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALL class_name
		{{
			PT_NODE *acs = parser_new_node (this_parser, PT_SPEC);
			if (acs)
			  {
			    acs->info.spec.entity_name = $2;
			    acs->info.spec.only_all = PT_ALL;
			    acs->info.spec.meta_class = PT_CLASS;
			  }

			$$ = acs;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

class_name_with_server_name
        : class_name '@' dblink_server_name
                {{
                assert($1 != NULL && $3 != NULL);
                container_2 ctn;
                // Do NOT automatically assign a user name. 
                PT_NAME_INFO_CLEAR_FLAG($1, PT_NAME_INFO_USER_SPECIFIED);
                SET_CONTAINER_2 (ctn, $1, $3);
                $$ = ctn;
                }}
        ;

object_name
	: identifier DOT identifier
		{{
			PT_NODE *qualifier = $1;
			PT_NODE *node = $3;

			if (qualifier && node)
			  {
			    node->info.name.resolved = pt_append_string (this_parser, NULL, qualifier->info.name.original);
			    parser_free_tree (this_parser, qualifier);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| identifier
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

user_specified_name_without_dot
	: identifier_without_dot DOT identifier_without_dot
		{{
			PT_NODE *user = $1;
			PT_NODE *name = $3;

			if (user && name)
			  {
			    name->info.name.resolved = pt_append_string (this_parser, NULL, user->info.name.original);
			    parser_free_tree (this_parser, user);

			    PT_NAME_INFO_SET_FLAG (name, PT_NAME_INFO_USER_SPECIFIED);
			  }

			$$ = name;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| identifier_without_dot
		{{
			PT_NODE *name = $1;

			if (name)
			  {
			    PT_NAME_INFO_SET_FLAG (name, PT_NAME_INFO_USER_SPECIFIED);
			  }

			$$ = name;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

user_specified_name
	: object_name
		{{
			PT_NODE *name = $1;

			if (name)
			  {
			    PT_NAME_INFO_SET_FLAG (name, PT_NAME_INFO_USER_SPECIFIED);
			  }

			$$ = name;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

class_name_without_dot
	: user_specified_name_without_dot
		{ $$ = $1; }
	;

class_name
	: user_specified_name
		{ $$ = $1; }
	;

class_name_list
	: class_name_list ',' class_name
		{{
			$$ = parser_make_link($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| class_name
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

index_name
	: object_name
		{{
			PT_NODE *node = $1;

			if (node)
			  {
				node->info.name.meta_class = PT_INDEX_NAME;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

trigger_name_without_dot
	: user_specified_name_without_dot
		{ $$ = $1; }
	;

trigger_name
	: user_specified_name
		{ $$ = $1; }
	;

trigger_name_list
	: trigger_name_list ',' trigger_name
		{{
			$$ = parser_make_link($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| trigger_name
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

serial_name_without_dot
	: user_specified_name_without_dot
		{ $$ = $1; }
	;

serial_name
	: user_specified_name
		{ $$ = $1; }
	;

synonym_name_without_dot
	: user_specified_name_without_dot
		{
			$$ = $1;
		}
	;

synonym_name
	: user_specified_name
		{
			$$ = $1;
		}
	;

package_name_without_dot
	: user_specified_name_without_dot
		{
			$$ = $1;
		}
	;

package_name_list
	: package_name_list ',' package_name_without_dot
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| package_name_without_dot
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

procedure_or_function_name_without_dot
	: user_specified_name_without_dot
		{
			$$ = $1;
		}
	;
	
procedure_or_function_name
	: user_specified_name
		{
			$$ = $1;
		}
	;

procedure_or_function_name_list
	: procedure_or_function_name_list ',' procedure_or_function_name_without_dot
		{{
			$$ = parser_make_link($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| procedure_or_function_name_without_dot
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

proc_or_pkg_name_list
        : proc_or_pkg_name_list ',' user_specified_name_without_dot
		{{
			$$ = parser_make_link($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | user_specified_name_without_dot
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        ;

opt_partition_spec
	: /* empty */
		{{
		    $$ = NULL;
		}}
	| PARTITION '(' identifier ')'
		{{
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_class_type
	: /* empty */
		{{
			$$ = PT_EMPTY;
		}}
	| VCLASS
		{{
			$$ = PT_VCLASS;
		}}
	| VIEW
		{{
			$$ = PT_VCLASS;
		}}
	| CLASS
		{{
			$$ = PT_CLASS;
		}}
	| TABLE
		{{
			$$ = PT_CLASS;
		}}
	;

opt_table_type
	: /* empty */
		{{
			$$ = PT_EMPTY;
		}}
	| CLASS
		{{
			$$ = PT_CLASS;
		}}
	| TABLE
		{{
			$$ = PT_CLASS;
		}}
	;

opt_cascade
	: /* empty */
		{{
			$$ = false;
		}}
	| CASCADE
		{{
			$$ = true;
		}}
	;

opt_cascade_constraints
	: /* empty */
		{{
			$$ = false;
		}}
	| CASCADE CONSTRAINTS
		{{
			$$ = true;
		}}
	;

alter_clause_for_alter_list
	: ADD       alter_add_clause_for_alter_list
	| DROP     alter_drop_clause_for_alter_list
	| DROP     alter_drop_clause_mysql_specific
	| RENAME alter_rename_clause_mysql_specific
	| RENAME alter_rename_clause_allow_multiple opt_resolution_list_for_alter
	| ALTER  alter_column_clause_mysql_specific
	|        alter_partition_clause_for_alter_list
	|        alter_auto_increment_mysql_specific
	| MODIFY alter_modify_clause_for_alter_list
	| CHANGE alter_change_clause_for_alter_list
	| OWNER TO identifier
		{{
			PT_NODE *alt = parser_get_alter_node();

			if (alt)
			  {
			    alt->info.alter.code = PT_CHANGE_OWNER;
			    alt->info.alter.alter_clause.user.user_name = $3;
			  }
		}}
	| charset_spec opt_collation
		{{
			PT_NODE *node = parser_get_alter_node();
			PT_NODE *cs_node, *coll_node;
			int charset, coll_id;

			cs_node = $1;
			coll_node = $2;

			if (node)
			  {
			    node->info.alter.alter_clause.collation.charset = -1;
			    node->info.alter.alter_clause.collation.collation_id = -1;
			  }

			if (pt_check_grammar_charset_collation (this_parser, cs_node,
								coll_node, &charset, &coll_id) == NO_ERROR)
			  {
			    if (node)
			      {
				node->info.alter.code = PT_CHANGE_COLLATION;
				node->info.alter.alter_clause.collation.charset = charset;

				if (coll_node)
				  {
				    node->info.alter.alter_clause.collation.collation_id = coll_id;
				  }
			      }
			  }
		}}
	| collation_spec
		{{
			PT_NODE *node = parser_get_alter_node();
			PT_NODE *coll_node;
			int charset, coll_id;

			coll_node = $1;

			if (node)
			  {
			    node->info.alter.alter_clause.collation.charset = -1;
			    node->info.alter.alter_clause.collation.collation_id = -1;
			  }

			if (pt_check_grammar_charset_collation (this_parser, NULL,
								coll_node, &charset, &coll_id) == NO_ERROR)
			  {
			    if (node)
			      {
				node->info.alter.code = PT_CHANGE_COLLATION;
				node->info.alter.alter_clause.collation.collation_id = coll_id;
			      }
			  }
		}}
	| class_comment_spec
		{{
			PT_NODE *alter_node = parser_get_alter_node();

			if (alter_node != NULL && alter_node->info.alter.code != PT_CHANGE_COLUMN_COMMENT)
			  {
				alter_node->info.alter.code = PT_CHANGE_TABLE_COMMENT;
				alter_node->info.alter.alter_clause.comment.tbl_comment = $1;
			  }
		}}
	| class_replication_spec
		{{
			PT_NODE *alter_node = parser_get_alter_node();

			if (alter_node != NULL && alter_node->info.alter.code != PT_CHANGE_REPLICATION)
			  {
				alter_node->info.alter.code = PT_CHANGE_REPLICATION;
				alter_node->info.alter.alter_clause.replication.tbl_replication = $1;
			  }
		}}
	;

alter_clause_cubrid_specific
	: ADD       alter_add_clause_cubrid_specific opt_resolution_list_for_alter
	| DROP     alter_drop_clause_cubrid_specific opt_resolution_list_for_alter
	| RENAME alter_rename_clause_cubrid_specific opt_resolution_list_for_alter
	| CHANGE alter_change_clause_cubrid_specific
	| ADD       alter_add_clause_for_alter_list      resolution_list_for_alter
	| DROP     alter_drop_clause_for_alter_list      resolution_list_for_alter
	| inherit_resolution_list
		{{
			PT_NODE *alt = parser_get_alter_node ();

			if (alt)
			  {
			    alt->info.alter.code = PT_RENAME_RESOLUTION;
			    alt->info.alter.super.resolution_list = $1;
			  }
		}}
	;

opt_resolution_list_for_alter
	: /* [empty] */
	| resolution_list_for_alter
	;

resolution_list_for_alter
	: inherit_resolution_list
		{{
			PT_NODE *alt = parser_get_alter_node ();

			if (alt)
			  {
			    alt->info.alter.super.resolution_list = $1;
			  }
		}}
	;

alter_rename_clause_mysql_specific
	: opt_to only_class_name
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_RENAME_ENTITY;
			    node->info.alter.alter_clause.rename.new_name = $2;
			  }
		}}
	;

alter_auto_increment_mysql_specific
	: AUTO_INCREMENT '=' UNSIGNED_INTEGER
	      {{
			PT_NODE *node = parser_get_alter_node ();
    			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			if (node)
			  {
			    if (val)
			      {
				val->info.value.data_value.str =
				  pt_append_bytes (this_parser, NULL, $3,
						   strlen ($3));
				val->type_enum = PT_TYPE_NUMERIC;
				PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, val);
			      }

			    node->info.alter.code = PT_CHANGE_AUTO_INCREMENT;
			    node->info.alter.alter_clause.auto_increment.start_value = val;
			  }
	      }}
	;

alter_rename_clause_allow_multiple
	: opt_of_attr_column_method opt_class identifier as_or_to identifier
		{{
			PT_NODE *node = parser_get_alter_node ();
			PT_MISC_TYPE etyp = $1;

			if (node)
			  {
			    node->info.alter.code = PT_RENAME_ATTR_MTHD;

			    if (etyp == PT_EMPTY)
			      etyp = PT_ATTRIBUTE;

			    node->info.alter.alter_clause.rename.element_type = etyp;
			    if ($2)
			      node->info.alter.alter_clause.rename.meta = PT_META_ATTR;
			    else
			      node->info.alter.alter_clause.rename.meta = PT_NORMAL;

			    node->info.alter.alter_clause.rename.new_name = $5;
			    node->info.alter.alter_clause.rename.old_name = $3;
			  }
		}}
	;

alter_rename_clause_cubrid_specific
	: FUNCTION opt_identifier OF opt_class identifier AS identifier
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_RENAME_ATTR_MTHD;
			    node->info.alter.alter_clause.rename.element_type = PT_FUNCTION_RENAME;
			    if ($4)
			      node->info.alter.alter_clause.rename.meta = PT_META_ATTR;
			    else
			      node->info.alter.alter_clause.rename.meta = PT_NORMAL;

			    node->info.alter.alter_clause.rename.new_name = $7;
			    node->info.alter.alter_clause.rename.mthd_name = $5;
			    node->info.alter.alter_clause.rename.old_name = $2;
			  }
		}}
	| File file_path_name AS file_path_name
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_RENAME_ATTR_MTHD;
			    node->info.alter.alter_clause.rename.element_type = PT_FILE_RENAME;
			    node->info.alter.alter_clause.rename.new_name = $4;
			    node->info.alter.alter_clause.rename.old_name = $2;
			  }
		}}
	;

opt_of_attr_column_method
	: /* empty */
		{{
			$$ = PT_EMPTY;
		}}
	| ATTRIBUTE
		{{
			$$ = PT_ATTRIBUTE;
		}}
	| COLUMN
		{{
			$$ = PT_ATTRIBUTE;
		}}
	| METHOD
		{{
			$$ = PT_METHOD;
		}}
	;

opt_class
	: /* empty */
		{{
			$$ = 0;
		}}
	| CLASS
		{{
			$$ = 1;
		}}
	;

opt_identifier
	: /* empty */
		{{
			$$ = NULL;
		}}
	| identifier
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

alter_add_clause_for_alter_list
	: PARTITION add_partition_clause
	| CLASS ATTRIBUTE
		{ parser_attr_type = PT_META_ATTR; }
	  '(' attr_def_list ')'
		{ parser_attr_type = PT_NORMAL; }
		{{
			PT_NODE *node = parser_get_alter_node ();
			if (node)
			  {
			    node->info.alter.code = PT_ADD_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.attr_def_list = $5;
			  }
		}}
	| CLASS ATTRIBUTE
		{ parser_attr_type = PT_META_ATTR; }
	  attr_def
		{ parser_attr_type = PT_NORMAL; }
		{{
			PT_NODE *node = parser_get_alter_node ();
			if (node)
			  {
			    node->info.alter.code = PT_ADD_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.attr_def_list = $4;
			  }
		}}
	| opt_of_column_attribute
	  		{ allow_attribute_ordering = true; }
	  '(' attr_def_list ')'
	  		{ allow_attribute_ordering = false; }
		{{
			PT_NODE *node = parser_get_alter_node ();
			if (node)
			  {
			    node->info.alter.code = PT_ADD_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.attr_def_list = $4;
			  }
		}}
	| opt_of_column_attribute
			{ allow_attribute_ordering = true; }
	  attr_def
	  		{ allow_attribute_ordering = false; }
		{{
			PT_NODE *node = parser_get_alter_node ();
			if (node)
			  {
			    node->info.alter.code = PT_ADD_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.attr_def_list = $3;
			  }
		}}
	;

alter_add_clause_cubrid_specific
	: File method_file_list
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_ADD_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.mthd_file_list = $2;
			  }
		}}
	| METHOD method_def_list
		{{
			PT_NODE *node = parser_get_alter_node ();
			if (node)
			  {
			    node->info.alter.code = PT_ADD_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.mthd_def_list = $2;
			  }
		}}
	| METHOD method_def_list File method_file_list
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_ADD_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.mthd_file_list = $4;
			    node->info.alter.alter_clause.attr_mthd.mthd_def_list = $2;
			  }
		}}
	| SUPERCLASS only_class_name_list
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_ADD_SUPCLASS;
			    node->info.alter.super.sup_class_list = $2;
			  }
		}}
	| QUERY csql_query opt_vclass_comment_spec
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_ADD_QUERY;
			    node->info.alter.alter_clause.query.query = $2;
			    node->info.alter.alter_clause.query.view_comment = $3;
			  }
		}}
	| CLASS ATTRIBUTE
		{ parser_attr_type = PT_META_ATTR; }
	  attr_def_list_with_commas
		{ parser_attr_type = PT_NORMAL; }
		{{
			PT_NODE *node = parser_get_alter_node ();
			if (node)
			  {
			    node->info.alter.code = PT_ADD_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.attr_def_list = $4;
			  }
		}}
	| opt_of_column_attribute attr_def_list_with_commas
		{{
			PT_NODE *node = parser_get_alter_node ();
			if (node)
			  {
			    node->info.alter.code = PT_ADD_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.attr_def_list = $2;
			  }
		}}
	;

opt_of_column_attribute
	: /* empty */
	| COLUMN
	| ATTRIBUTE
	;

add_partition_clause
	: PARTITIONS literal_w_o_param
		{{
			PT_NODE *node = parser_get_alter_node ();
			node->info.alter.code = PT_ADD_HASHPARTITION;
			node->info.alter.alter_clause.partition.size = $2;
		}}
	| '(' partition_def_list ')'
		{{
			PT_NODE *node = parser_get_alter_node ();
			node->info.alter.code = PT_ADD_PARTITION;
			node->info.alter.alter_clause.partition.parts = $2;
		}}
	;

alter_drop_clause_mysql_specific
	: opt_reverse opt_unique index_or_key identifier
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_DROP_INDEX_CLAUSE;
			    node->info.alter.alter_clause.index.reverse = $1;
			    node->info.alter.alter_clause.index.unique = $2;
			    node->info.alter.constraint_list = $4;
			  }
		}}
	| PRIMARY KEY
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_DROP_PRIMARY_CLAUSE;
			  }
		}}
	| FOREIGN KEY identifier
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_DROP_FK_CLAUSE;
			    node->info.alter.constraint_list = $3;
			  }
		}}
	;

alter_drop_clause_for_alter_list
	: opt_of_attr_column_method normal_or_class_attr
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_DROP_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.attr_mthd_name_list = $2;
			  }
		}}
	| CONSTRAINT identifier
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_DROP_CONSTRAINT;
			    node->info.alter.constraint_list = $2;
			  }
		}}
	| PARTITION identifier_list
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_DROP_PARTITION;
			    node->info.alter.alter_clause.partition.name_list = $2;
			  }
		}}
	;

alter_drop_clause_cubrid_specific
	: opt_of_attr_column_method normal_or_class_attr_list_with_commas
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_DROP_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.attr_mthd_name_list = $2;
			  }
		}}
	| File method_file_list
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_DROP_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.mthd_file_list = $2;
			  }
		}}
	| SUPERCLASS only_class_name_list
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_DROP_SUPCLASS;
			    node->info.alter.super.sup_class_list = $2;
			  }
		}}
	| QUERY query_number_list
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_DROP_QUERY;
			    node->info.alter.alter_clause.query.query_no_list = $2;
			  }
		}}
	| QUERY
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_DROP_QUERY;
			    node->info.alter.alter_clause.query.query_no_list = NULL;
			  }
		}}
	;

normal_or_class_attr_list_with_commas
	: normal_or_class_attr_list_with_commas ',' normal_or_class_attr
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| normal_or_class_attr ',' normal_or_class_attr
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

alter_modify_clause_for_alter_list
	: opt_of_column_attribute
	  { allow_attribute_ordering = true; }
	  attr_def_one
	  { allow_attribute_ordering = false; }
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_CHANGE_ATTR;
			    node->info.alter.alter_clause.attr_mthd.attr_def_list = $3;
			    /* no name change for MODIFY */
			  }
		}}
	| CLASS ATTRIBUTE
	  { allow_attribute_ordering = true; }
	  attr_def_one
	  { allow_attribute_ordering = false; }
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_CHANGE_ATTR;
			    node->info.alter.alter_clause.attr_mthd.attr_def_list = $4;
			    /* no name change for MODIFY */

			    node->info.alter.alter_clause.attr_mthd.attr_def_list->
				info.attr_def.attr_type = PT_META_ATTR;
			    parser_reject_non_normal_attr_storage
			      (this_parser, node->info.alter.alter_clause.attr_mthd.attr_def_list);
			  }
		}}
	;

alter_change_clause_for_alter_list
	: normal_column_or_class_attribute
	  { allow_attribute_ordering = true; }
	  attr_def_one
	  { allow_attribute_ordering = false; }
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    PT_NODE *att = NULL;

			    node->info.alter.code = PT_CHANGE_ATTR;
			    node->info.alter.alter_clause.attr_mthd.attr_def_list = $3;
			    node->info.alter.alter_clause.attr_mthd.attr_old_name = $1;

			    att = node->info.alter.alter_clause.attr_mthd.attr_def_list;
			    att->info.attr_def.attr_type =
			      node->info.alter.alter_clause.attr_mthd.attr_old_name->info.name.meta_class;
			    parser_reject_non_normal_attr_storage (this_parser, att);
			  }
		}}
	;

alter_change_clause_cubrid_specific
	: METHOD method_def_list
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_MODIFY_ATTR_MTHD;
			    node->info.alter.alter_clause.attr_mthd.mthd_def_list = $2;
			  }
		}}
	| QUERY unsigned_integer csql_query opt_vclass_comment_spec
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_MODIFY_QUERY;
			    node->info.alter.alter_clause.query.query = $3;
			    node->info.alter.alter_clause.query.query_no_list = $2;
			    node->info.alter.alter_clause.query.view_comment = $4;
			  }
		}}
	| QUERY csql_query opt_vclass_comment_spec
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_MODIFY_QUERY;
			    node->info.alter.alter_clause.query.query = $2;
			    node->info.alter.alter_clause.query.query_no_list = NULL;
			    node->info.alter.alter_clause.query.view_comment = $3;
			  }
		}}
	| File file_path_name AS file_path_name
		{{
			PT_NODE *node = parser_get_alter_node ();

			if (node)
			  {
			    node->info.alter.code = PT_RENAME_ATTR_MTHD;
			    node->info.alter.alter_clause.rename.element_type = PT_FILE_RENAME;
			    node->info.alter.alter_clause.rename.new_name = $4;
			    node->info.alter.alter_clause.rename.old_name = $2;
			  }
		}}
	;

normal_or_class_attr
	: opt_class identifier
		{{
			if ($1)
			  $2->info.name.meta_class = PT_META_ATTR;
			else
			  $2->info.name.meta_class = PT_NORMAL;

			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

query_number_list
	: query_number_list ',' unsigned_integer
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| unsigned_integer
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

alter_column_clause_mysql_specific
	: normal_column_or_class_attribute SET DEFAULT expression_
		{{
			PT_NODE *alter_node = parser_get_alter_node ();

			if (alter_node)
			  {
			    PT_NODE *node = pt_make_data_default_expr_node (this_parser, $4);
			    PARSER_SAVE_ERR_CONTEXT (node, @4.buffer_pos)

			    alter_node->info.alter.code = PT_ALTER_DEFAULT;
			    alter_node->info.alter.alter_clause.ch_attr_def.attr_name_list = $1;
			    alter_node->info.alter.alter_clause.ch_attr_def.data_default_list = node;
			  }
		}}
	;

normal_column_or_class_attribute
	: opt_of_column_attribute identifier
		{{
			PT_NODE * node = $2;
			if (node)
			  {
			    node->info.name.meta_class = PT_NORMAL;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CLASS ATTRIBUTE identifier
		{{
			PT_NODE * node = $3;
			if (node)
			  {
			    node->info.name.meta_class = PT_META_ATTR;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_or_replace_stmt
	: insert_name_clause insert_stmt_value_clause on_duplicate_key_update
		{{
			PT_NODE *ins = $1;

			if (ins)
			  {
			    ins->info.insert.odku_assignments = $3;
			    ins->info.insert.value_clauses = $2;
			  }

			$$ = ins;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| insert_name_clause insert_stmt_value_clause into_clause_opt
		{{
			PT_NODE *ins = $1;

			if (ins)
			  {
			    ins->info.insert.value_clauses = $2;
			    ins->info.insert.into_var = $3;
			  }

			$$ = ins;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| replace_name_clause insert_stmt_value_clause into_clause_opt
		{{
			PT_NODE *ins = $1;

			if (ins)
			  {
			    ins->info.insert.value_clauses = $2;
			    ins->info.insert.into_var = $3;
			  }

			$$ = ins;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| insert_set_stmt on_duplicate_key_update
		{{
			PT_NODE *ins = $1;
			if (ins)
			  {
			    ins->info.insert.odku_assignments = $2;
			  }

			$$ = ins;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| insert_set_stmt into_clause_opt
		{{
			PT_NODE *ins = $1;

			if (ins)
			  {
			    ins->info.insert.into_var = $2;
			  }

			$$ = ins;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| replace_set_stmt into_clause_opt
		{{
			PT_NODE *ins = $1;

			if (ins)
			  {
			    ins->info.insert.into_var = $2;
			  }

			$$ = ins;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_set_stmt
	: insert_stmt_keyword
	  insert_set_stmt_header
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

replace_set_stmt
	: replace_stmt_keyword
	  insert_set_stmt_header
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_stmt_keyword
	: INSERT
		{
			PT_NODE* ins = parser_new_node (this_parser, PT_INSERT);
			parser_push_hint_node (ins);
		}
	;

replace_stmt_keyword
	: REPLACE
		{
			PT_NODE* ins = parser_new_node (this_parser, PT_INSERT);
			if (ins)
			  {
			    ins->info.insert.do_replace = true;
			  }
			parser_push_hint_node (ins);
		}
	;

insert_set_stmt_header
	: opt_hint_list
	  opt_into
	  only_class_name_or_with_server_name
	  SET
	  insert_assignment_list
		{{
			PT_NODE *ins = parser_pop_hint_node ();
			PT_NODE *ocs = NULL;
                        PT_NODE *nls = pt_node_list (this_parser, PT_IS_VALUE, CONTAINER_AT_1 ($5));

			/* for DBLink DML */
                        if ($3 && $3->node_type == PT_SPEC)
                        {
                           ocs = $3;
                        }
                        else
                        {
                           ocs = parser_new_node (this_parser, PT_SPEC);
                           if (ocs)
			    {
			      ocs->info.spec.entity_name = $3;
			      ocs->info.spec.only_all = PT_ONLY;
			      ocs->info.spec.meta_class = PT_CLASS;
			    }
                        }

			if (ins)
			  {
			    ins->info.insert.spec = ocs;
			    ins->info.insert.attr_list = CONTAINER_AT_0 ($5);
			    ins->info.insert.value_clauses = nls;
			  }

			$$ = ins;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_assignment_list
	: insert_assignment_list ',' identifier '=' expression_
		{{
			parser_make_link (CONTAINER_AT_0 ($1), $3);
			parser_make_link (CONTAINER_AT_1 ($1), $5);

			$$ = $1;
		}}
	| insert_assignment_list ',' identifier '=' DEFAULT
		{{
			PT_NODE *arg = parser_copy_tree (this_parser, $3);

			if (arg)
			  {
			    pt_set_fill_default_in_path_expression (arg);
			  }
			parser_make_link (CONTAINER_AT_0 ($1), $3);
			parser_make_link (CONTAINER_AT_1 ($1),
					  parser_make_expression (this_parser, PT_DEFAULTF, arg, NULL, NULL));

			$$ = $1;
		}}
	| identifier '=' expression_
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, $1, $3);

			$$ = ctn;
		}}
	| identifier '=' DEFAULT
		{{
			container_2 ctn;
			PT_NODE *arg = parser_copy_tree (this_parser, $1);

			if (arg)
			  {
			    pt_set_fill_default_in_path_expression (arg);
			  }
			SET_CONTAINER_2 (ctn, $1,
			  parser_make_expression (this_parser, PT_DEFAULTF, arg, NULL, NULL));

			$$ = ctn;
		}}
	;

on_duplicate_key_update
	: ON_ DUPLICATE_ KEY UPDATE
	  update_assignment_list
		{{
			$$ = $5;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_expression
	: insert_name_clause insert_expression_value_clause
		{{
			PT_NODE *ins = $1;

			if (ins)
			  {
			    ins->info.insert.value_clauses = $2;
			  }

			$$ = ins;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '(' insert_name_clause insert_expression_value_clause into_clause_opt ')'
		{{
			PT_NODE *ins = $2;

			if (ins)
			  {
			    ins->info.insert.value_clauses = $3;
			    ins->info.insert.into_var = $4;
			  }

			$$ = ins;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_name_clause
	: insert_stmt_keyword
	  insert_name_clause_header
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

replace_name_clause
	: replace_stmt_keyword
	  insert_name_clause_header
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_name_clause_header
	: opt_hint_list
	  opt_into
	  only_class_name_or_with_server_name
	  opt_partition_spec
	  opt_attr_list
		{{
			PT_NODE *ins = parser_pop_hint_node ();
			PT_NODE *ocs = NULL;

			/* for DBLink DML */
                        if ($3 && $3->node_type == PT_SPEC)
                        {
                           ocs = $3;
                        }
                        else
                        {
                           ocs = parser_new_node (this_parser, PT_SPEC);
			   if (ocs)
			   {
			      ocs->info.spec.entity_name = $3;
			      ocs->info.spec.only_all = PT_ONLY;
			      ocs->info.spec.meta_class = PT_CLASS;
			      if ($4)
			      {
			        ocs->info.spec.partition = $4;
			      }
			   }
                        }

			if (ins)
			  {
			    ins->info.insert.spec = ocs;
			    ins->info.insert.attr_list = $5;
			    if ($5 == NULL && this_parser->flag.is_parsing_static_sql)
			      {
				/* the columns are written there in the text of a static SQL (see pt_record_static_sql_star ()) */
				pt_record_static_sql_range (this_parser, PT_SS_RANGE_INSERT_COLUMNS, ins, @5.buffer_pos_start,
							    @5.buffer_pos, -1);
			      }
			  }

			$$ = ins;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_attr_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| '(' ')'
		{{
			$$ = NULL;
		}}
	| '(' identifier_list ')'
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_path_attr_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| '(' ')'
		{{
			$$ = NULL;
		}}
	| '(' simple_path_id_list ')'
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_stmt_value_clause
	: insert_expression_value_clause
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| opt_with_clause
	  csql_query_without_values_and_single_subquery
		{{
			PT_NODE *with_clause = $1;
			PT_NODE *select_node = $2;
			select_node->info.query.with = with_clause;
			PT_NODE *nls = pt_node_list (this_parser, PT_IS_SUBQUERY, select_node);

			$$ = nls;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '(' opt_with_clause
	  csql_query_without_values_query_no_with_clause ')'
		{{
			PT_NODE *with_clause = $2;
			PT_NODE *select_node = $3;
			select_node->info.query.with = with_clause;
			PT_NODE *nls = pt_node_list (this_parser, PT_IS_SUBQUERY, select_node);

			$$ = nls;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_expression_value_clause
	: of_value_values insert_value_clause_list
		{{
			/* insert_value_clause_list prepends to avoid walking to the tail on every row,
			 * so the rows arrive back to front and are put back in the original order here. */
			$$ = parser_reverse_link ($2);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DEFAULT opt_values
		{{
			PT_NODE *nls = pt_node_list (this_parser, PT_IS_DEFAULT_VALUE, NULL);
			$$ = nls;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

of_value_values
	: VALUE
	| VALUES
	;

opt_values
	: /* [empty] */
	| VALUES
	;

opt_into
	: /* [empty] */
	| INTO
	;

into_clause_opt
	: /* empty */
		{{
			$$ = NULL;
		}}
	| INTO to_param
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TO to_param
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_value_clause_list
	: insert_value_clause_list ',' insert_value_clause
		{{
			/* parser_make_link walks to the tail on every row,
			 * which makes building a multi-row VALUES quadratic in the number of rows.
			 * Prepended instead, so the list is built back to front,
			 * and insert_expression_value_clause puts it back in the original order. */
			$3->next = $1;
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| insert_value_clause
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_value_clause
	: '(' insert_value_list ')'
		{{
			PT_NODE *nls = pt_node_list (this_parser, PT_IS_VALUE, $2);
			$$ = nls;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '('')'
		{{
			PT_NODE *nls = NULL;

			if (prm_get_integer_value (PRM_ID_COMPAT_MODE) == COMPAT_MYSQL)
			  {
			    nls = pt_node_list (this_parser, PT_IS_DEFAULT_VALUE, NULL);
			  }
			else
			  {
			    nls = pt_node_list (this_parser, PT_IS_VALUE, NULL);
			  }

			$$ = nls;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DEFAULT opt_values
		{{
			PT_NODE *nls = pt_node_list (this_parser, PT_IS_DEFAULT_VALUE, NULL);
			$$ = nls;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_value_list
	: insert_value_list ',' insert_value
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| insert_value
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

insert_value
	: select_stmt
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| normal_expression
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DEFAULT
		{{
			/* The argument will be filled in later, when the
			   corresponding column name is known.
			   See fill_in_insert_default_function_arguments(). */
			$$ = parser_make_expression (this_parser, PT_DEFAULTF, NULL, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

show_stmt
	: SHOW
	  opt_full
	  TABLES
		{{
			const bool is_full_syntax = ($2 == 1);
			const int like_where_syntax = 0;  /* neither LIKE nor WHERE */
			PT_NODE *node = NULL;

			node = pt_make_query_show_table (this_parser, is_full_syntax, like_where_syntax, NULL);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  opt_full
	  TABLES
	  LIKE
	  expression_
		{{
			const bool is_full_syntax = ($2 == 1);
			const int like_where_syntax = 1;  /* is LIKE */
			PT_NODE *node = NULL;
			PT_NODE *like_rhs = $5;

			node = pt_make_query_show_table (this_parser, is_full_syntax, like_where_syntax, like_rhs);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  opt_full
	  TABLES
	  WHERE
	  search_condition
		{{
			const bool is_full_syntax = ($2 == 1);
			const int like_where_syntax = 2;  /* is WHERE */
			PT_NODE *node = NULL;
			PT_NODE *where_cond = $5;

			node = pt_make_query_show_table (this_parser, is_full_syntax, like_where_syntax, where_cond);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  opt_full
	  COLUMNS
	  of_from_in
	  class_name
		{{
			const bool is_full_syntax = ($2 == 1);
			const int like_where_syntax = 0;  /* neither LIKE nor WHERE */
			PT_NODE *node = NULL;
			PT_NODE *original_cls_id = $5;

			node = pt_make_query_show_columns (this_parser, original_cls_id,
							   like_where_syntax, NULL, is_full_syntax);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  opt_full
	  COLUMNS
	  of_from_in
	  class_name
	  LIKE
	  expression_
		{{
			const bool is_full_syntax = ($2 == 1);
			const int like_where_syntax = 1;  /* is LIKE */
			PT_NODE *node = NULL;
			PT_NODE *original_cls_id = $5;
			PT_NODE *like_rhs = $7;

			node = pt_make_query_show_columns (this_parser, original_cls_id,
							   like_where_syntax, like_rhs, is_full_syntax);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  opt_full
	  COLUMNS
	  of_from_in
	  class_name
	  WHERE
	  search_condition
		{{
			const bool is_full_syntax = ($2 == 1);
			const int like_where_syntax = 2;  /* is WHERE */
			PT_NODE *node = NULL;
			PT_NODE *original_cls_id = $5;
			PT_NODE *where_cond = $7;

			node = pt_make_query_show_columns (this_parser, original_cls_id,
							   like_where_syntax, where_cond, is_full_syntax);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_describe_desc_explain
	  class_name
		{{
			PT_NODE *node = NULL;
			PT_NODE *original_cls_id = $2;

			node = pt_make_query_show_columns (this_parser, original_cls_id,
							   0, NULL, 0);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_describe_desc_explain
	  class_name
	  identifier
		{{
			PT_NODE *node = NULL;
			PT_NODE *original_cls_id = $2;
			PT_NODE *attr = $3;

			node = pt_make_query_describe_w_identifier (this_parser, original_cls_id, attr);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_describe_desc_explain
	  class_name
	  char_string_literal
		{{
			int like_where_syntax = 0;
			PT_NODE *node = NULL;
			PT_NODE *original_cls_id = $2;
			PT_NODE *like_rhs = $3;

			if (like_rhs != NULL)
			  {
			    like_where_syntax = 1;   /* is LIKE */
			  }
			node = pt_make_query_show_columns (this_parser, original_cls_id,
							   like_where_syntax, like_rhs, 0);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  COLLATION
		{{
			PT_NODE *node = NULL;

			node = pt_make_query_show_collation (this_parser, 0, NULL);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  COLLATION
	  LIKE
	  expression_
		{{
			const int like_where_syntax = 1;  /* is LIKE */
			PT_NODE *node = NULL;
			PT_NODE *like_rhs = $4;

			node = pt_make_query_show_collation (this_parser,
							     like_where_syntax,
							     like_rhs);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  COLLATION
	  WHERE
	  search_condition
		{{
			const int like_where_syntax = 2;  /* is WHERE */
			PT_NODE *node = NULL;
			PT_NODE *where_cond = $4;

			node = pt_make_query_show_collation (this_parser,
							     like_where_syntax,
							     where_cond);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  CREATE
	  TABLE
	  class_name
		{{
			PT_NODE *node = NULL;
			node = pt_make_query_show_create_table (this_parser, $4);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  CREATE
	  VIEW
	  class_name
		{{
			PT_NODE *node = NULL;
			PT_NODE *view_id = $4;

			node = pt_make_query_show_create_view (this_parser, view_id);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  GRANTS
	  For
	  identifier
		{{
			PT_NODE *node = NULL;
			PT_NODE *user_id = $4;

			assert (user_id != NULL);
			assert (user_id->node_type == PT_NAME);

			node = pt_make_query_show_grants (this_parser, user_id->info.name.original);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  GRANTS
	  opt_for_current_user
		{{
			PT_NODE *node = NULL;

			node = pt_make_query_show_grants_curr_usr (this_parser);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW
	  of_index_indexes_keys
	  of_from_in
	  class_name
		{{
			PT_NODE *node = NULL;
			PT_NODE *table_id = $4;

			node = pt_make_query_show_index (this_parser, table_id);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW EXEC STATISTICS ALL
		{{
			PT_NODE *node = NULL;

			node = pt_make_query_show_exec_stats_all (this_parser);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW EXEC STATISTICS
		{{
			PT_NODE *node = NULL;

			node = pt_make_query_show_exec_stats (this_parser);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW TRACE
		{{
			PT_NODE *node = NULL;

			node = pt_make_query_show_trace (this_parser);

			$$ = node;
		}}
	| SHOW show_type
		{{
			int type = $2;
			PT_NODE *node = pt_make_query_showstmt (this_parser, type, NULL, 0, NULL);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW show_type_of_like LIKE expression_
		{{
			const int like_where_syntax = 1;  /* is LIKE */
			int type = $2;
			PT_NODE *like_rhs = $4;
			PT_NODE *node = pt_make_query_showstmt (this_parser, type, NULL,
                                                                like_where_syntax, like_rhs);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW show_type_of_where WHERE search_condition
		{{
			const int like_where_syntax = 2;  /* is WHERE */
			int type = $2;
			PT_NODE *where_cond = $4;
			PT_NODE *node = pt_make_query_showstmt (this_parser, type, NULL,
                                                               like_where_syntax, where_cond);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW show_type_arg1 OF arg_value
		{{
			int type = $2;
			PT_NODE *args = $4;
			PT_NODE *node = pt_make_query_showstmt (this_parser, type, args, 0, NULL);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW show_type_arg1_opt opt_arg_value
		{{
			PT_NODE *node = NULL;
			int type = $2;
			PT_NODE *args = $3;

			node = pt_make_query_showstmt (this_parser, type, args, 0, NULL);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW show_type_arg_named of_or_where named_args
		{{
			PT_NODE *node = NULL;
			int type = $2;
			PT_NODE *args = $4;

			node = pt_make_query_showstmt (this_parser, type, args, 0, NULL);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW show_type_id OF class_name
		{{
			int type = $2;
			PT_NODE *node, *args = $4;

			node = pt_make_query_showstmt (this_parser, type, args, 0, NULL);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW show_heap_type_id OF class_name opt_show_scan_mode
		{{
			int type = $2;
			PT_NODE *node, *args = $4;
			PT_NODE *scan_mode = pt_make_integer_value (this_parser, $5);

			if (scan_mode == NULL)
			  {
			    PT_INTERNAL_ERROR (this_parser, "allocate new node");
			  }

			/* pt_check_table_in_show_heap () inserts the partition type BEFORE the scan mode,
			 * so the scan mode always stays last */
			args->next = scan_mode;

			node = pt_make_query_showstmt (this_parser, type, args, 0, NULL);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SHOW show_type_id_dot_id OF class_name DOT identifier
		{{
			int type = $2;
			PT_NODE *node, *args = $4;

			args->next = $6;
			node = pt_make_query_showstmt (this_parser, type, args, 0, NULL);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

kill_stmt
	: KILL arg_value_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_KILL_STMT);

			if (node)
			  {
			    node->info.killstmt.tran_id_list = $2;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| KILL kill_type arg_value_list
		{{
			int type = $2;
			PT_NODE *node = parser_new_node (this_parser, PT_KILL_STMT);

			if (node)
			  {
			    node->info.killstmt.tran_id_list = $3;
			    node->info.killstmt.kill_type = type;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

show_type
	: ACCESS STATUS
		{{
			$$ = SHOWSTMT_ACCESS_STATUS;
		}}
	| CRITICAL SECTIONS
		{{
			$$ = SHOWSTMT_GLOBAL_CRITICAL_SECTIONS;
		}}
	| JOB QUEUES
		{{
			$$ = SHOWSTMT_JOB_QUEUES;
		}}
	| PAGE BUFFER STATUS
		{{
			$$ = SHOWSTMT_PAGE_BUFFER_STATUS;
		}}
	| TIMEZONES
		{{
			$$ = SHOWSTMT_TIMEZONES;
		}}
	| FULL TIMEZONES
		{{
			$$ = SHOWSTMT_FULL_TIMEZONES;
		}}
	| TRANSACTION TABLES
		{{
			$$ = SHOWSTMT_TRAN_TABLES;
		}}
	| TRAN TABLES
		{{
			$$ = SHOWSTMT_TRAN_TABLES;
		}}
	| THREADS
		{{
			$$ = SHOWSTMT_THREADS;
		}}
	| WRITESET STATUS
		{{
			$$ = SHOWSTMT_WRITESET_STATUS;
		}}
	;

show_type_of_like
	: ACCESS STATUS
		{{
			$$ = SHOWSTMT_ACCESS_STATUS;
		}}
	| TIMEZONES
		{{
			$$ = SHOWSTMT_TIMEZONES;
		}}
	| FULL TIMEZONES
		{{
			$$ = SHOWSTMT_FULL_TIMEZONES;
		}}
	;

show_type_of_where
	: ACCESS STATUS
		{{
			$$ = SHOWSTMT_ACCESS_STATUS;
		}}
	| TIMEZONES
		{{
			$$ = SHOWSTMT_TIMEZONES;
		}}
	| FULL TIMEZONES
		{{
			$$ = SHOWSTMT_FULL_TIMEZONES;
		}}
	| TRANSACTION TABLES
		{{
			$$ = SHOWSTMT_TRAN_TABLES;
		}}
	| TRAN TABLES
		{{
			$$ = SHOWSTMT_TRAN_TABLES;
		}}
	| THREADS
		{{
			$$ = SHOWSTMT_THREADS;
		}}
	;

show_type_arg1
	: VOLUME HEADER
		{{
			$$ = SHOWSTMT_VOLUME_HEADER;
		}}
	| ARCHIVE LOG HEADER
		{{
			$$ = SHOWSTMT_ARCHIVE_LOG_HEADER;
		}}
	;

show_type_arg1_opt
	: LOG HEADER
		{{
			$$ = SHOWSTMT_ACTIVE_LOG_HEADER;
		}}
	;

show_type_arg_named
	: SLOTTED PAGE HEADER
		{{
			$$ = SHOWSTMT_SLOTTED_PAGE_HEADER;
		}}
	| SLOTTED PAGE SLOTS
		{{
			$$ = SHOWSTMT_SLOTTED_PAGE_SLOTS;
		}}
	;

show_heap_type_id
	: HEAP HEADER
		{{
			$$ = SHOWSTMT_HEAP_HEADER;
		}}
	| ALL HEAP HEADER
		{{
			$$ = SHOWSTMT_ALL_HEAP_HEADER;
		}}
	| HEAP CAPACITY
		{{
			$$ = SHOWSTMT_HEAP_CAPACITY;
		}}
	| ALL HEAP CAPACITY
		{{
			$$ = SHOWSTMT_ALL_HEAP_CAPACITY;
		}}
	;

show_type_id
	: HEAP OOS
		{{
			$$ = SHOWSTMT_HEAP_OOS;
		}}
	| ALL HEAP OOS
		{{
			$$ = SHOWSTMT_ALL_HEAP_OOS;
		}}
	| ALL INDEXES HEADER
		{{
			$$ = SHOWSTMT_ALL_INDEXES_HEADER;
		}}
	| ALL INDEXES CAPACITY
		{{
			$$ = SHOWSTMT_ALL_INDEXES_CAPACITY;
		}}
	;

opt_show_scan_mode
	: /* empty */
		{{
			$$ = SHOWSTMT_SCAN_EXACT;
		}}
	| EXACT
		{{
			$$ = SHOWSTMT_SCAN_EXACT;
		}}
	| APPROX
		{{
			$$ = SHOWSTMT_SCAN_APPROX;
		}}
	;

show_type_id_dot_id
	: INDEX HEADER
		{{
			$$ = SHOWSTMT_INDEX_HEADER;
		}}
	| INDEX CAPACITY
		{{
			$$ = SHOWSTMT_INDEX_CAPACITY;
		}}
	;

kill_type
	: QUERY
		{{
			$$ = KILLSTMT_QUERY;
		}}
	| TRANSACTION
		{{
			$$ = KILLSTMT_TRAN;
		}}
	;

of_or_where
	: OF
		{{
			$$ = NULL;
		}}
	| WHERE
		{{
			$$ = NULL;
		}}
	;

named_args
	: named_arg
		{{
			$$ = $1;
		}}
	| named_args AND named_arg
		{{
			$$ = parser_make_link ($1, $3);
		}}
	;

named_arg
	: identifier '=' arg_value
		{{
			PT_NODE * node = parser_new_node (this_parser, PT_NAMED_ARG);
			node->info.named_arg.name = $1;
			node->info.named_arg.value = $3;
			$$ = node;
		}}
	;

opt_arg_value
	:
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  node->type_enum = PT_TYPE_NULL;

			$$ = node;
		}}
	| OF arg_value
		{{
			$$ = $2;
		}}
	;

arg_value_list
	: arg_value_list ','  arg_value
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| arg_value
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

arg_value
	: char_string_literal
		{{
			$$ = $1;
		}}
	| unsigned_integer
		{{
			$$ = $1;
		}}
	| identifier
		{{
			$$ = $1;
		}}
	;

opt_full
	: /* empty */
		{{
			$$ = 0;
		}}
	| FULL
		{{
			$$ = 1;
		}}
	;

of_from_in
	: FROM
	| IN_
	;

opt_for_current_user
	: /* empty */
	| For CURRENT_USER
	| For CURRENT_USER '(' ')'
	;

of_describe_desc_explain
	: DESCRIBE
	| DESC
	| EXPLAIN
	;

of_index_indexes_keys
	: INDEX
	| INDEXES
	| KEYS
	;

update_head
	: UPDATE
		{
			PT_NODE* node = parser_new_node(this_parser, PT_UPDATE);
			parser_push_hint_node(node);
		}
	  opt_hint_list
	;

update_stmt
	: update_head
		{
			PT_NODE * node = parser_pop_hint_node();
			parser_push_orderby_node (node);
			parser_push_hint_node (node);
		}
	  extended_table_spec_list
	  SET
	  update_assignment_list
	  opt_of_where_cursor
	  opt_using_index_clause
	  opt_update_orderby_clause
	  opt_upd_del_limit_clause
		{{
			PT_NODE *node = parser_pop_hint_node ();

			node->info.update.spec = CONTAINER_AT_0 ($3);
			node->info.update.assignment = $5;

			if (CONTAINER_AT_0 ($6))
			  {
			    node->info.update.search_cond = CONTAINER_AT_1 ($6);
			  }
			else
			  {
			    node->info.update.cursor_name = CONTAINER_AT_1 ($6);
			  }

			node->info.update.using_index =
			  (node->info.update.using_index ?
			   parser_make_link (node->info.update.using_index, $7) : $7);

			/* set LIMIT node */
			node->info.update.limit = $9;
			node->info.update.rewrite_limit = 1;

			if (node->info.update.spec->next)
			{
			  /* Multi-table update */

			  /* Multi-table update cannot have ORDER BY or LIMIT */
			  if (node->info.update.order_by)
			    {
			      PT_ERRORmf(this_parser, node->info.update.order_by,
			  	       MSGCAT_SET_PARSER_SEMANTIC,
			  	       MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "ORDER BY");
			    }
			  else if (node->info.update.limit)
			    {
			      PT_ERRORmf(this_parser, node->info.update.limit,
			  	       MSGCAT_SET_PARSER_SEMANTIC,
			  	       MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "LIMIT");
			    }
			}
		      else
			{
			  /* Single-table update */

			  if (node->info.update.limit
			      && node->info.update.search_cond)
			    {
			      /* For UPDATE statements that have LIMIT clause don't allow
			       * inst_num in search condition
			       */
			      bool instnum_flag = false;
			      (void) parser_walk_tree (this_parser, node->info.update.search_cond,
						       pt_check_instnum_pre, NULL,
						       pt_check_instnum_post, &instnum_flag);
			      if (instnum_flag)
				{
				  PT_ERRORmf(this_parser, node->info.update.search_cond,
					     MSGCAT_SET_PARSER_SEMANTIC,
					     MSGCAT_SEMANTIC_NOT_ALLOWED_IN_LIMIT_CLAUSE, "INST_NUM()/ROWNUM");
				}
			    }
			  else if (node->info.update.limit
				   && node->info.update.cursor_name)
			    {
			      /* It makes no sense to allow LIMIT for UPDATE statements
			       * that use cursor
			       */
			      PT_ERRORmf(this_parser, node->info.update.search_cond,
					 MSGCAT_SET_PARSER_SEMANTIC,
					 MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "LIMIT");
			    }
			  else if (node->info.update.limit
				   && node->info.update.orderby_for)
			    {
			      bool ordbynum_flag = false;
			       /* check for a ORDERBY_NUM it the orderby_for tree */
			      (void) parser_walk_tree (this_parser, node->info.update.orderby_for,
						       pt_check_orderbynum_pre, NULL,
						       pt_check_orderbynum_post, &ordbynum_flag);

			      if (ordbynum_flag)
				{
				  PT_ERRORmf(this_parser, node->info.update.orderby_for,
					     MSGCAT_SET_PARSER_SEMANTIC,
					     MSGCAT_SEMANTIC_NOT_ALLOWED_IN_LIMIT_CLAUSE, "ORDERBY_NUM()");
				}
			    }
			}

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| update_head
	  OBJECT
	  from_param
	  SET
	  update_assignment_list
		{{
			PT_NODE *node = parser_pop_hint_node ();
			if (node)
			  {
			    node->info.update.object_parameter = $3;
			    node->info.update.assignment = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


opt_of_where_cursor
	: /* empty */
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, 0, NULL);
			$$ = ctn;
		}}
	| WHERE
		{
			parser_save_and_set_ic(1);
		}
	  search_condition
	  	{
			parser_restore_ic();
		}
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (1), $3);
			$$ = ctn;
		}}
	| WHERE CURRENT OF identifier
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (0), $4);
			$$ = ctn;
		}}
	;

opt_as_identifier
	: /* empty */
		{{
			$$ = NULL;
		}}
	| AS identifier
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| identifier
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

update_assignment_list
	: update_assignment_list ',' update_assignment
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| update_assignment
		{{
			$$ = $1;
		}}
	;

update_assignment
	: path_expression '=' expression_
		{{
			$$ = parser_make_expression (this_parser, PT_ASSIGN, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| simple_path_id '=' DEFAULT
		{{
			PT_NODE *node, *node_df = NULL;
			node = parser_copy_tree (this_parser, $1);
			if (node)
			  {
			    pt_set_fill_default_in_path_expression (node);
			    node_df = parser_make_expression (this_parser, PT_DEFAULTF, node, NULL, NULL);
			  }
			$$ = parser_make_expression (this_parser, PT_ASSIGN, $1, node_df, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| paren_path_expression_set '=' primary_w_collate
		{{
			PT_NODE *exp = parser_make_expression (this_parser, PT_ASSIGN, $1, NULL, NULL);
			PT_NODE *arg1, *arg2, *list, *tmp;
			PT_NODE *e1, *e2 = NULL, *e1_next, *e2_next;
			bool is_subquery = false;
			arg1 = $1;
			arg2 = $3;

						/* primary is parentheses expr set value */
			if (arg2->node_type == PT_VALUE &&
			    (arg2->type_enum == PT_TYPE_NULL || arg2->type_enum == PT_TYPE_EXPR_SET))
			  {

			    /* flatten multi-column assignment expr */
			    if (arg1->node_type == PT_EXPR)
			      {
				/* get elements and free set node */
				e1 = arg1->info.expr.arg1;
				arg1->info.expr.arg1 = NULL;	/* cut-off link */
				parser_free_node (this_parser, exp);	/* free exp, arg1 */

				if (arg2->type_enum == PT_TYPE_NULL)
				  {
				    ;			/* nop */
				  }
				else
				  {
				    e2 = arg2->info.value.data_value.set;
				    arg2->info.value.data_value.set = NULL;	/* cut-off link */
				  }
				parser_free_node (this_parser, arg2);

				list = NULL;		/* init */
				for (; e1; e1 = e1_next)
				  {
				    e1_next = e1->next;
				    e1->next = NULL;
				    if (arg2->type_enum == PT_TYPE_NULL)
				      {
					if ((e2 = parser_new_node (this_parser, PT_VALUE)) == NULL)
					  break;	/* error */
					e2->type_enum = PT_TYPE_NULL;
					e2->flag.is_added_by_parser = 1;
				      }
				    else
				      {
					if (e2 == NULL)
					  break;	/* error */
				      }
				    e2_next = e2->next;
				    e2->next = NULL;

				    tmp = parser_new_node (this_parser, PT_EXPR);
				    if (tmp)
				      {
					tmp->info.expr.op = PT_ASSIGN;
					tmp->info.expr.arg1 = e1;
					tmp->info.expr.arg2 = e2;
				      }
				    pt_set_guarded_nesting_depth (this_parser, tmp,
								  1 + pt_nesting_depth_max3 (e1, e2, NULL));
				    list = parser_make_link (tmp, list);

				    e2 = e2_next;
				  }

				PARSER_SAVE_ERR_CONTEXT (list, @$.buffer_pos)
				/* expression number check */
				if (e1 || e2)
				  {
				    PT_ERRORf (this_parser, list,
					       "check syntax at %s, different number of elements in each expression.",
					       pt_show_binopcode (PT_ASSIGN));
				  }

				$$ = list;
			      }
			    else
			      {
				/* something wrong */
				exp->info.expr.arg2 = arg2;
				$$ = exp;
				PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			      }
			  }
			else
			  {
			    if (pt_is_query (arg2))
			      {
				/* primary is subquery. go ahead */
				is_subquery = true;
			      }

			    exp->info.expr.arg1 = arg1;
			    exp->info.expr.arg2 = arg2;

			    $$ = exp;
			    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			    PICE (exp);

			    /* unknown error check */
			    if (is_subquery == false)
			      {
				PT_ERRORf (this_parser, exp, "check syntax at %s",
					   pt_show_binopcode (PT_ASSIGN));
			      }
			  }
		}}
	;

paren_path_expression_set
	: '(' path_expression_list ')'
		{{
			PT_NODE *p = parser_new_node (this_parser, PT_EXPR);

			if (p)
			  {
			    p->info.expr.op = PT_PATH_EXPR_SET;
			    p->info.expr.paren_type = 1;
			    p->info.expr.arg1 = $2;
			  }
			pt_set_guarded_nesting_depth (this_parser, p, 1 + pt_nesting_depth_list_max ($2));

			$$ = p;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

path_expression_list
	: path_expression_list ',' path_expression
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| path_expression
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

delete_name
	: identifier
		{{
			PT_NODE *node = $1;
			node->info.name.meta_class = PT_CLASS;

			$$ = node;
		}}
	| identifier DOT '*'
		{{
			PT_NODE *node = $1;
			node->info.name.meta_class = PT_CLASS;

			$$ = node;
		}}
	;

delete_name_list
	: delete_name_list ',' delete_name
		{{
			$$ = parser_make_link ($1, $3);
		}}
	| delete_name
		{{
			$$ = $1;
		}}
	;

delete_from_using
	: delete_name_list FROM extended_table_spec_list
		{{
			container_3 ctn;
			SET_CONTAINER_3(ctn, $1, CONTAINER_AT_0 ($3), CONTAINER_AT_1 ($3));

			$$ = ctn;
		}}
	| FROM delete_name_list USING extended_table_spec_list
		{{
			container_3 ctn;
			SET_CONTAINER_3(ctn, $2, CONTAINER_AT_0 ($4), CONTAINER_AT_1 ($4));

			$$ = ctn;
		}}
	| FROM table_spec
		{{
			container_3 ctn;
			SET_CONTAINER_3(ctn, NULL, $2, FROM_NUMBER(0));

			$$ = ctn;
		}}
	| table_spec
		{{
			container_3 ctn;
			SET_CONTAINER_3(ctn, NULL, $1, FROM_NUMBER(0));

			$$ = ctn;
		}}
	;

delete_stmt
	: DELETE_				/* $1 */
		{ /* $2 */
			PT_NODE* node = parser_new_node(this_parser, PT_DELETE);
			parser_push_hint_node(node);
		}
	  opt_hint_list 			/* $3 */
	  delete_from_using			/* $4 */
	  opt_of_where_cursor 			/* $5 */
	  opt_using_index_clause 		/* $6 */
	  opt_upd_del_limit_clause		/* $7 */
		{{
			PT_NODE *del = parser_pop_hint_node ();

			if (del)
			  {
			    PT_NODE *node = NULL;
			    PT_NODE *paren_spec = NULL;
			    del->info.delete_.target_classes = CONTAINER_AT_0 ($4);
			    del->info.delete_.spec = CONTAINER_AT_1 ($4);

			    pt_check_unique_names (this_parser,
						   del->info.delete_.spec);

			    if (TO_NUMBER (CONTAINER_AT_0 ($5)))
			      {
				del->info.delete_.search_cond = CONTAINER_AT_1 ($5);
			      }
			    else
			      {
				del->info.delete_.cursor_name = CONTAINER_AT_1 ($5);
			      }

			    del->info.delete_.using_index =
			      (del->info.delete_.using_index ?
			       parser_make_link (del->info.delete_.using_index, $6) : $6);

			    del->info.delete_.limit = $7;
			    del->info.delete_.rewrite_limit = 1;

			    for (paren_spec = del->info.delete_.spec; paren_spec; paren_spec = paren_spec->next)
			      {
				/* "(t1, t2)" leaves a PT_SPEC list as entity_name, which the code below takes for a PT_NAME */
				if (paren_spec->info.spec.entity_name
				    && paren_spec->info.spec.entity_name->node_type == PT_SPEC)
				  {
				    break;
				  }
			      }

			    if (paren_spec)
			      {
				PT_ERRORmf (this_parser, paren_spec, MSGCAT_SET_PARSER_SEMANTIC,
					    MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "Parenthesized table list");
			      }
			    /* In a multi-table case the LIMIT clauses is not allowed. */
			    else if (del->info.delete_.spec->next)
   			      {
   				if (del->info.delete_.limit)
   				  {
   				    PT_ERRORmf(this_parser, del->info.delete_.limit,
   					       MSGCAT_SET_PARSER_SEMANTIC,
   					       MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "LIMIT");
   				  }
			      }
			    else
			      {
				/* if the delete is single-table no need to specify
				 * the delete table. In this case add the name of supplied
				 * spec to the target_classes list. */
				if (!del->info.delete_.target_classes)
				  {
				    if (del->info.delete_.spec->info.spec.range_var)
				      {
					del->info.delete_.target_classes =
					  parser_copy_tree(this_parser, del->info.delete_.spec->info.spec.range_var);
				      }
				    else
				      {
					del->info.delete_.target_classes =
					  parser_copy_tree(this_parser, del->info.delete_.spec->info.spec.entity_name);
				      }
				  }

				/* set LIMIT node */
				if (del->info.delete_.limit && del->info.delete_.search_cond)
				  {
				    /* For DELETE statements that have LIMIT clause don't
				     * allow inst_num in search condition */
				    bool instnum_flag = false;
				    (void) parser_walk_tree (this_parser, del->info.delete_.search_cond,
							     pt_check_instnum_pre, NULL,
							     pt_check_instnum_post, &instnum_flag);
				    if (instnum_flag)
				      {
					PT_ERRORmf(this_parser, del->info.delete_.search_cond,
						   MSGCAT_SET_PARSER_SEMANTIC,
						   MSGCAT_SEMANTIC_NOT_ALLOWED_IN_LIMIT_CLAUSE, "INST_NUM()/ROWNUM");
				      }
				  }
				else if (del->info.delete_.limit && del->info.delete_.cursor_name)
				  {
				    /* It makes no sense to allow LIMIT for DELETE statements
				     * that use (Oracle style) cursor */
				    PT_ERRORmf(this_parser, del->info.delete_.search_cond,
					       MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "LIMIT");
				  }
			      }

			    node = del->info.delete_.target_classes;
			    while (node)
			      {
				PT_NAME_INFO_SET_FLAG(node, PT_NAME_ALLOW_REUSABLE_OID);
				node = node->next;
			      }
			  }
			$$ = del;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

merge_stmt
	: MERGE					/* $1 */
		{				/* $2 */
			PT_NODE *merge = parser_new_node (this_parser, PT_MERGE);
			parser_push_hint_node (merge);
		}
	  opt_hint_list				/* $3 */
	  INTO					/* $4 */
	  table_spec				/* $5 */
	  USING					/* $6 */
	  table_spec				/* $7 */
	  ON_					/* $8 */
	  search_condition			/* $9 */
	  merge_update_insert_clause		/* $10 */
		{{
			PT_NODE *merge = parser_pop_hint_node ();
			if (merge)
			  {
			    merge->info.merge.into = $5;
			    merge->info.merge.using_clause = $7;
			    merge->info.merge.search_cond = $9;
			  }

			$$ = merge;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

merge_update_insert_clause
	: merge_update_clause
		{{
		}}
	| merge_insert_clause
		{{
		}}
	| merge_update_clause
	  merge_insert_clause
		{{
		}}
	| merge_insert_clause
	  merge_update_clause
		{{
		}}
	;

merge_update_clause
	: WHEN MATCHED THEN UPDATE SET
	  update_assignment_list		/* $6 */
	  opt_where_clause			/* $7 */
	  opt_merge_delete_clause		/* $8 */
		{{
			PT_NODE *merge = parser_top_hint_node ();
			if (merge)
			  {
			    merge->info.merge.update.assignment = $6;
			    merge->info.merge.update.search_cond = $7;
			    merge->info.merge.update.del_search_cond = $8;
			    if ($8)
			      {
				merge->info.merge.update.has_delete = true;
			      }
			  }
		}}
	;

merge_insert_clause
	: WHEN NOT MATCHED THEN INSERT
	  opt_path_attr_list			/* $6 */
	  insert_expression_value_clause	/* $7 */
	  opt_where_clause			/* $8 */
		{{
			PT_NODE *merge = parser_top_hint_node ();
			if (merge)
			  {
			    merge->info.merge.insert.attr_list = $6;
			    if ($6 == NULL && this_parser->flag.is_parsing_static_sql)
			      {
				/* the columns are written there in the text of a static SQL (see pt_record_static_sql_star ()) */
				pt_record_static_sql_range (this_parser, PT_SS_RANGE_MERGE_INSERT_COLUMNS, merge,
							    @6.buffer_pos_start, @6.buffer_pos, -1);
			      }
			    merge->info.merge.insert.value_clauses = $7;
			    merge->info.merge.insert.search_cond = $8;
			  }
		}}
	;

opt_merge_delete_clause
	: /* empty */
		{{
			$$ = NULL;
		}}
	| DELETE_ WHERE search_condition
		{{
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

auth_stmt
	 : grant_head opt_with_grant_option
		{{
			PT_NODE *node = $1;
			PT_MISC_TYPE w = PT_NO_GRANT_OPTION;
			if ($2)
			  w = PT_GRANT_OPTION;

			if (node)
			  {
			    node->info.grant.grant_option = w;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| revoke_cmd on_class_list from_id_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_REVOKE);

			if (node)
			  {
			    node->info.revoke.user_list = $3;
			    node->info.revoke.spec_list = $2;
			    node->info.revoke.auth_cmd_list = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| revoke_cmd from_id_list on_class_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_REVOKE);

			if (node)
			  {
			    node->info.revoke.user_list = $2;
			    node->info.revoke.spec_list = $3;
			    node->info.revoke.auth_cmd_list = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | revoke_proc_or_pkg_cmd proc_or_pkg_name_list from_id_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_REVOKE);

			if (node)
			  {
			    node->info.revoke.user_list = $3;
			    node->info.revoke.spec_list = $2;
			    node->info.revoke.auth_cmd_list = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| revoke_cmd on_system_object from_id_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_REVOKE);

			if (node)
			  {
			    node->info.revoke.user_list = $3;
			    node->info.revoke.spec_list = NULL;
			    node->info.revoke.auth_cmd_list = $1;
			    node->info.revoke.system_object = (DB_OBJECT_TYPE) $2;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

revoke_cmd
	: REVOKE
		{ push_msg(MSGCAT_SYNTAX_MISSING_AUTH_COMMAND_LIST); }
	  author_cmd_list
		{ pop_msg(); }
		{ $$ = $3; }
	;

grant_cmd
	: GRANT
		{ push_msg(MSGCAT_SYNTAX_MISSING_AUTH_COMMAND_LIST); }
	  author_cmd_list
		{ pop_msg(); }
		{ $$ = $3; }

grant_proc_or_pkg_cmd
        : GRANT
		{ push_msg(MSGCAT_SYNTAX_MISSING_AUTH_COMMAND_LIST); }
	  authorized_execute_proc_or_pkg_cmd
		{ pop_msg(); }
		{ $$ = $3; }
	;

revoke_proc_or_pkg_cmd
        : REVOKE
		{ push_msg(MSGCAT_SYNTAX_MISSING_AUTH_COMMAND_LIST); }
	  authorized_execute_proc_or_pkg_cmd
		{ pop_msg(); }
		{ $$ = $3; }
	;

grant_head
	: grant_cmd on_class_list to_id_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_GRANT);

			if (node)
			  {
			    node->info.grant.user_list = $3;
			    node->info.grant.spec_list = $2;
			    node->info.grant.auth_cmd_list = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| grant_cmd to_id_list on_class_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_GRANT);

			if (node)
			  {
			    node->info.grant.user_list = $2;
			    node->info.grant.spec_list = $3;
			    node->info.grant.auth_cmd_list = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | grant_cmd to_id_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_GRANT);

			if (node)
			  {
			    node->info.grant.user_list = $2;
			    node->info.grant.spec_list = NULL;
			    node->info.grant.auth_cmd_list = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | grant_proc_or_pkg_cmd proc_or_pkg_name_list to_id_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_GRANT);

			if (node)
			  {
			    node->info.grant.user_list = $3;
			    node->info.grant.spec_list = $2;
			    node->info.grant.auth_cmd_list = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| grant_cmd on_system_object to_id_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_GRANT);

			if (node)
			  {
			    node->info.grant.user_list = $3;
			    node->info.grant.spec_list = NULL;
			    node->info.grant.auth_cmd_list = $1;
			    node->info.grant.system_object = (DB_OBJECT_TYPE) $2;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

system_object
	: SENSITIVITY LABEL
		{{
			$$ = DB_OBJECT_SENSITIVITY_LABEL;
		}}
	;

opt_with_grant_option
	: /* empty */
		{{
			$$ = 0;
		}}
	| WITH GRANT OPTION
		{{
			$$ = 1;
		}}
	;

on_class_list
	: on_
	  class_spec_list
		{ pop_msg(); }
		{ $$ = $2; }
	;

on_system_object
	: on_
	  system_object
		{ pop_msg(); }
		{ $$ = $2; }
	;

on_
	: ON_
		{ push_msg(MSGCAT_SYNTAX_MISSING_CLASS_SPEC_LIST); }
	;

to_id_list
	: TO
		{ push_msg(MSGCAT_SYNTAX_MISSING_IDENTIFIER_LIST); }
	  identifier_list
		{ pop_msg(); }
		{ $$ = $3; }
	;

from_id_list
	: FROM
		{ push_msg(MSGCAT_SYNTAX_MISSING_IDENTIFIER_LIST); }
	  identifier_list
		{ pop_msg(); }
		{ $$ = $3; }
	;

author_cmd_list
	: author_cmd_list ',' authorized_cmd
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| authorized_cmd
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

authorized_execute_proc_or_pkg_cmd
        : EXECUTE ON_ PROCEDURE
                {{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);
			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_EXECUTE_PROCEDURE_PRIV;
                            node->info.auth_cmd.attr_mthd_list = NULL;
			  }
                        $$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
        | EXECUTE ON_ PACKAGE
                {{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);
			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_EXECUTE_PACKAGE_PRIV;
                            node->info.auth_cmd.attr_mthd_list = NULL;
			  }
                        $$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
        ;

authorized_cmd
	: SELECT
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);
			node->info.auth_cmd.auth_cmd = PT_SELECT_PRIV;
			node->info.auth_cmd.attr_mthd_list = NULL;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| INSERT
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);

			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_INSERT_PRIV;
			    node->info.auth_cmd.attr_mthd_list = NULL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| INDEX
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);

			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_INDEX_PRIV;
			    node->info.auth_cmd.attr_mthd_list = NULL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DELETE_
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);

			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_DELETE_PRIV;
			    node->info.auth_cmd.attr_mthd_list = NULL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}

	| UPDATE '(' identifier_list ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);
			PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)
			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_UPDATE_PRIV;
			    PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SYNTAX,
					MSGCAT_SYNTAX_ATTR_IN_PRIVILEGE,
					parser_print_tree_list (this_parser, $3));

			    node->info.auth_cmd.attr_mthd_list = $3;
			  }

			$$ = node;
		}}
	| UPDATE
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);

			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_UPDATE_PRIV;
			    node->info.auth_cmd.attr_mthd_list = NULL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALTER
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);

			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_ALTER_PRIV;
			    node->info.auth_cmd.attr_mthd_list = NULL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ADD
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);

			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_ADD_PRIV;
			    node->info.auth_cmd.attr_mthd_list = NULL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DROP
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);

			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_DROP_PRIV;
			    node->info.auth_cmd.attr_mthd_list = NULL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}

	| EXECUTE
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);

			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_EXECUTE_PRIV;
			    node->info.auth_cmd.attr_mthd_list = NULL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| REFERENCES
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);

			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_REFERENCES_PRIV;
			    node->info.auth_cmd.attr_mthd_list = NULL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALL PRIVILEGES
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);

			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_ALL_PRIV;
			    node->info.auth_cmd.attr_mthd_list = NULL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALL
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_AUTH_CMD);

			if (node)
			  {
			    node->info.auth_cmd.auth_cmd = PT_ALL_PRIV;
			    node->info.auth_cmd.attr_mthd_list = NULL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_password
	: /* empty */
		{{
			$$ = NULL;                        
                        if (pwd_info.parser_add_user_check)
                        {
                           pwd_info.pwd_start_offset = (@$.buffer_pos);
                           pwd_info.pwd_end_offset = (@$.buffer_pos);
                           pt_add_password_offset(pwd_info.pwd_start_offset, pwd_info.pwd_end_offset, false, en_user_password);
                        }
		}}
	| PASSWORD
		{ push_msg(MSGCAT_SYNTAX_INVALID_PASSWORD);
                  pwd_info.pwd_start_offset = (@$.buffer_pos);
                }
	  char_string_literal
		{ pop_msg(); }
		{{
                        pwd_info.pwd_end_offset = (@$.buffer_pos);
                        pt_add_password_offset(pwd_info.pwd_start_offset, pwd_info.pwd_end_offset, false, en_none_password);
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_login_capability
	: /* empty */
		{{
			$$ = PT_MISC_DUMMY;
		}}
	| LOGIN
		{{
			$$ = PT_LOGIN;
		}}
	| NOLOGIN
		{{
			$$ = PT_NOLOGIN;
		}}
	;

opt_groups
	: /* empty */
		{{
			$$ = NULL;
		}}
	| GROUPS
		{ push_msg(MSGCAT_SYNTAX_INVALID_GROUPS); }
	  identifier_list
		{ pop_msg(); }
		{{
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_members
	: /* empty */
		{{
			$$ = NULL;
		}}
	| MEMBERS
		{ push_msg(MSGCAT_SYNTAX_INVALID_MEMBERS); }
	  identifier_list
		{ pop_msg(); }
		{{
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

call_stmt
	: CALL
                {{
                    pwd_info.pwd_comma_offset = false;
                    pwd_info.parser_call_check = true;
                    pwd_info.method_arg_idx = 0;                
                    pwd_info.method_password_arg_idx = -1;
                }}
         generic_function_for_call into_clause_opt
		{{
                        pwd_info.parser_call_check = false;
                        PT_NODE *node = $3;
			if (node)
			  {
			    if (node->node_type == PT_METHOD_CALL)
			      {
			        node->info.method_call.call_or_expr = PT_IS_CALL_STMT;
			        node->info.method_call.to_return_var = $4;
			      }
			    else
			      {
			        // assuming that node is PT_EXPR or PT_FUNCTION
			        assert (node->node_type == PT_EXPR || node->node_type == PT_FUNCTION);

			        PT_ERRORmf2 (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_A,
			          parser_print_tree (this_parser, node), pt_show_misc_type (PT_SP_PROCEDURE));
			      }
			  }

			parser_cannot_prepare = true;
			parser_has_other_prepare_blocker = true;
			parser_cannot_cache = true;

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_class_or_normal_attr_def_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| '(' class_or_normal_attr_def_list ')'
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_method_def_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| METHOD method_def_list
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_method_files
	: /* empty */
		{{
			$$ = NULL;
		}}
	| File method_file_list
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_inherit_resolution_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| inherit_resolution_list
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_table_option_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| table_option_list
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_partition_clause
	: /* empty */
		{{
			$$ = NULL;
		}}
	| partition_clause
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_create_as_clause
	: /* empty */
		{{
			container_2 ctn;
			SET_CONTAINER_2(ctn, NULL, NULL);
			$$ = ctn;
		}}
	| create_as_clause
		{{
			$$ = $1;
		}}
	;

of_class_table_type
	: CLASS
		{{
			$$ = PT_CLASS;
		}}
	| TABLE
		{{
			$$ = PT_CLASS;
		}}
	;

of_view_vclass
	: VIEW
	| VCLASS
	;

opt_or_replace
	: /*empty*/
		{{
			$$ = 0;
		}}
	| OR REPLACE
		{{
			$$ = 1;
		}}
	;

opt_if_not_exists
	: /*empty*/
		{{
			$$ = 0;
		}}
	| IF NOT EXISTS
		{{
			$$ = 1;
		}}
	;

opt_if_exists
	: /*empty*/
		{{
			$$ = 0;
		}}
	| IF EXISTS
		{{
			$$ = 1;
		}}
	;

opt_paren_view_attr_def_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| '(' view_attr_def_list ')'
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_as_query_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| AS query_list
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_with_levels_clause
	: /* empty */
		{{
			$$ = PT_EMPTY;
		}}
	| WITH LOCAL CHECK OPTION
		{{
			$$ = PT_LOCAL;
		}}
	| WITH CASCADED CHECK OPTION
		{{
			$$ = PT_CASCADED;
		}}
	| WITH CHECK OPTION
		{{
			$$ = PT_CASCADED;
		}}
	;

query_list
	: query_list ',' csql_query
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| csql_query
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

inherit_resolution_list
	: inherit_resolution_list  ',' inherit_resolution
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| INHERIT inherit_resolution
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

inherit_resolution
	: opt_class identifier OF class_name AS identifier
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_RESOLUTION);

			if (node)
			  {
			    PT_MISC_TYPE t = PT_NORMAL;

			    if ($1)
			      t = PT_META_ATTR;
			    node->info.resolution.of_sup_class_name = $4;
			    node->info.resolution.attr_mthd_name = $2;
			    node->info.resolution.attr_type = t;
			    node->info.resolution.as_attr_mthd_name = $6;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| opt_class identifier OF class_name
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_RESOLUTION);

			if (node)
			  {
			    PT_MISC_TYPE t = PT_NORMAL;

			    if ($1)
			      t = PT_META_ATTR;
			    node->info.resolution.of_sup_class_name = $4;
			    node->info.resolution.attr_mthd_name = $2;
			    node->info.resolution.attr_type = t;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

table_option_list
	: table_option_list ',' table_option
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| table_option_list table_option
		{{
			$$ = parser_make_link ($1, $2);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| table_option
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

table_option
	: REUSE_OID
		{{
			$$ = pt_table_option (this_parser, PT_TABLE_OPTION_REUSE_OID, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DONT_REUSE_OID
		{{
			$$ = pt_table_option (this_parser, PT_TABLE_OPTION_DONT_REUSE_OID, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| AUTO_INCREMENT '=' UNSIGNED_INTEGER
		{{
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);
			if (val)
			{
			  val->info.value.data_value.str =
			    pt_append_bytes (this_parser, NULL, $3,
					     strlen ($3));
			  val->type_enum = PT_TYPE_NUMERIC;
			  PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, val);
			}

			$$ = pt_table_option (this_parser, PT_TABLE_OPTION_AUTO_INCREMENT, val);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		  }}
	| class_encrypt_spec
                {{
	
                        $$ = pt_table_option (this_parser, PT_TABLE_OPTION_ENCRYPT, $1);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)

		  }}
        | class_replication_spec
                {{

                        $$ = pt_table_option (this_parser, PT_TABLE_OPTION_REPLICATION, $1);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)

                }}
	| charset_spec
		{{
			$$ = pt_table_option (this_parser, PT_TABLE_OPTION_CHARSET, $1);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		  }}
	| collation_spec
		{{
			$$ = pt_table_option (this_parser, PT_TABLE_OPTION_COLLATION, $1);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		  }}
	| class_comment_spec
		{{
			$$ = pt_table_option (this_parser, PT_TABLE_OPTION_COMMENT, $1);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_subtable_clause
	: /* empty */
		{{
			$$ = NULL;
		}}
	| UNDER only_class_name_list
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| AS SUBCLASS OF only_class_name_list
		{{
			$$ = $4;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_constraint_id
	: /* empty */
		{{
			$$ = NULL;
		}}
	| CONSTRAINT identifier
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_constraint_opt_id
	: /* empty */
		{{
			$$ = NULL;
		}}
	| CONSTRAINT opt_identifier
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

of_unique_foreign_check
	: unique_constraint
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| foreign_key_constraint
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| check_constraint
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_constraint_attr_list
	: /* empty */
		{{
			container_4 ctn;
			SET_CONTAINER_4 (ctn, FROM_NUMBER (0), FROM_NUMBER (0), FROM_NUMBER (0),
					 FROM_NUMBER (0));
			$$ = ctn;
		}}
	| constraint_attr_list
		{{
			$$ = $1;
		}}
	;

constraint_attr_list
	: constraint_attr_list ',' constraint_attr
		{{
			container_4 ctn = $1;
			container_4 ctn_new = $3;

			if (TO_NUMBER (ctn_new.c1))
			  {
			    ctn.c1 = ctn_new.c1;
			    ctn.c2 = ctn_new.c2;
			  }

			if (TO_NUMBER (ctn_new.c3))
			  {
			    ctn.c3 = ctn_new.c3;
			    ctn.c4 = ctn_new.c4;
			  }

			$$ = ctn;
		}}
	| constraint_attr
		{{
			$$ = $1;
		}}
	;

unique_constraint
	: PRIMARY KEY opt_identifier '(' index_column_identifier_list ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_CONSTRAINT);

			if (node)
			  {
			    node->info.constraint.type = PT_CONSTRAIN_PRIMARY_KEY;
			    node->info.constraint.name = $3;
			    node->info.constraint.un.unique.attrs = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| UNIQUE opt_of_index_key opt_identifier index_column_name_list
		{{
			PT_NODE *node = NULL;
			PT_NODE *sort_spec_cols = $4, *name_cols = NULL, *temp;

			for (temp = sort_spec_cols; temp != NULL; temp = temp->next)
			  {
			    if (temp->info.sort_spec.expr->node_type == PT_EXPR)
			      {
			        /* Currently, not allowed unique with filter/function
			           index. However, may be introduced later, if it will be
			           usefull. Unique filter/function index code is removed
			           from grammar module only. It is kept yet in the others
			           modules. This will allow us to easily support this
			           feature later by adding in grammar only. If no need
			           such feature, filter/function code must be removed
			           from all modules. */
			         PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SYNTAX,
			                    MSGCAT_SYNTAX_INVALID_CREATE_INDEX);
			      }
			  }
			name_cols = pt_sort_spec_list_to_name_node_list (this_parser, sort_spec_cols);
			if (name_cols)
			  {
			    /* create constraint node */
			    node = parser_new_node (this_parser, PT_CONSTRAINT);
			    PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)
			    if (node)
			      {
				node->info.constraint.type = PT_CONSTRAIN_UNIQUE;
				node->info.constraint.name = $3;
				node->info.constraint.un.unique.attrs = name_cols;
			      }
			    parser_free_tree (this_parser, sort_spec_cols);
			  }
			else
			  {
			    /* create index node */

			    if (parser_count_list (sort_spec_cols) == 1
				&& (sort_spec_cols->info.sort_spec.expr->node_type != PT_EXPR))
			      {
				/* unique index with prefix length not allowed */
				PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SYNTAX,
					   MSGCAT_SYNTAX_INVALID_CREATE_INDEX);
			      }
			    else
			      {
				node = parser_new_node (this_parser, PT_CREATE_INDEX);
				PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)
				if (node)
				  {
				    node->info.index.index_name = $3;
				    if (node->info.index.index_name)
				      {
					node->info.index.index_name->info.name.meta_class = PT_INDEX_NAME;
				      }

				    node->info.index.indexed_class = NULL;
				    node->info.index.column_names = sort_spec_cols;
				    node->info.index.unique = 1;
				    node->info.index.index_status = SM_NORMAL_INDEX;
				  }
			      }
			  }

			$$ = node;
		}}
	;

foreign_key_constraint
	: FOREIGN 					/* 1 */
	  KEY 						/* 2 */
	  opt_identifier				/* 3 */
	  '(' index_column_identifier_list ')'		/* 4, 5, 6 */
          opt_index_with_clause_no_online               /* 7 */
	  REFERENCES					/* 8 */
	  user_specified_name				/* 9 */
	  opt_paren_attr_list				/* 10 */
	  opt_ref_rule_list				/* 11 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_CONSTRAINT);

			if (node)
			  {
			    node->info.constraint.name = $3;
			    node->info.constraint.type = PT_CONSTRAIN_FOREIGN_KEY;
			    node->info.constraint.un.foreign_key.attrs = $5;

			    node->info.constraint.un.foreign_key.referenced_attrs = $10;
			    node->info.constraint.un.foreign_key.match_type = PT_MATCH_REGULAR;
			    node->info.constraint.un.foreign_key.delete_action = TO_NUMBER (CONTAINER_AT_0 ($11));	/* delete_action */
			    node->info.constraint.un.foreign_key.update_action = TO_NUMBER (CONTAINER_AT_1 ($11));	/* update_action */
			    node->info.constraint.un.foreign_key.referenced_class = $9;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

index_column_identifier_list
	: index_column_identifier_list ',' index_column_identifier
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| index_column_identifier
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

index_column_identifier
	: identifier opt_asc_or_desc
		{{
			if ($2)
			  {
			    PT_NAME_INFO_SET_FLAG ($1, PT_NAME_INFO_DESC);
			  }
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_asc_or_desc
	: /* empty */
		{{
			$$ = 0;
		}}
	| ASC
		{{
			$$ = 0;
		}}
	| DESC
		{{
			$$ = 1;
		}}
	;

opt_paren_attr_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| '(' identifier_list ')'
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_ref_rule_list
	: /* empty */
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, FROM_NUMBER (PT_RULE_RESTRICT),
					 FROM_NUMBER (PT_RULE_RESTRICT), NULL);
			$$ = ctn;
		}}
	| ref_rule_list
		{{
			container_3 ctn = $1;
			if (ctn.c1 == NULL)
			  ctn.c1 = FROM_NUMBER (PT_RULE_RESTRICT);
			if (ctn.c2 == NULL)
			  ctn.c2 = FROM_NUMBER (PT_RULE_RESTRICT);
			$$ = ctn;
		}}
	;

ref_rule_list
	: ref_rule_list ON_ DELETE_ CASCADE
		{{
			container_3 ctn = $1;
			if (ctn.c1 != NULL)
			  {
			    push_msg (MSGCAT_SYNTAX_DUPLICATED_REF_RULE);
			    csql_yyerror_explicit (@2.first_line, @2.first_column);
                            YYABORT;
			  }

			ctn.c1 = FROM_NUMBER (PT_RULE_CASCADE);
			$$ = ctn;
		}}
	| ref_rule_list ON_ DELETE_ NO ACTION
		{{
			container_3 ctn = $1;
			if (ctn.c1 != NULL)
			  {
			    push_msg (MSGCAT_SYNTAX_DUPLICATED_REF_RULE);
			    csql_yyerror_explicit (@2.first_line, @2.first_column);
                            YYABORT;
			  }

			ctn.c1 = FROM_NUMBER (PT_RULE_NO_ACTION);
			$$ = ctn;
		}}
	| ref_rule_list ON_ DELETE_ RESTRICT
		{{
			container_3 ctn = $1;
			if (ctn.c1 != NULL)
			  {
			    push_msg (MSGCAT_SYNTAX_DUPLICATED_REF_RULE);
			    csql_yyerror_explicit (@2.first_line, @2.first_column);
                            YYABORT;
			  }

			ctn.c1 = FROM_NUMBER (PT_RULE_RESTRICT);
			$$ = ctn;
		}}
	| ref_rule_list ON_ DELETE_ SET Null
		{{
			container_3 ctn = $1;
			if (ctn.c1 != NULL)
			  {
			    push_msg (MSGCAT_SYNTAX_DUPLICATED_REF_RULE);
			    csql_yyerror_explicit (@2.first_line, @2.first_column);
                            YYABORT;
			  }

			ctn.c1 = FROM_NUMBER (PT_RULE_SET_NULL);
			$$ = ctn;
		}}
	| ref_rule_list ON_ UPDATE NO ACTION
		{{
			container_3 ctn = $1;
			if (ctn.c2 != NULL)
			  {
			    push_msg (MSGCAT_SYNTAX_DUPLICATED_REF_RULE);
			    csql_yyerror_explicit (@2.first_line, @2.first_column);
                            YYABORT;
			  }

			ctn.c2 = FROM_NUMBER (PT_RULE_NO_ACTION);
			$$ = ctn;
		}}
	| ref_rule_list ON_ UPDATE RESTRICT
		{{
			container_3 ctn = $1;
			if (ctn.c2 != NULL)
			  {
			    push_msg (MSGCAT_SYNTAX_DUPLICATED_REF_RULE);
			    csql_yyerror_explicit (@2.first_line, @2.first_column);
                            YYABORT;
			  }

			ctn.c2 = FROM_NUMBER (PT_RULE_RESTRICT);
			$$ = ctn;
		}}
	| ref_rule_list ON_ UPDATE SET Null
		{{
			container_3 ctn = $1;
			if (ctn.c2 != NULL)
			  {
			    push_msg (MSGCAT_SYNTAX_DUPLICATED_REF_RULE);
			    csql_yyerror_explicit (@2.first_line, @2.first_column);
                            YYABORT;
			  }

			ctn.c2 = FROM_NUMBER (PT_RULE_SET_NULL);
			$$ = ctn;
		}}
	| ON_ DELETE_ CASCADE
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, FROM_NUMBER (PT_RULE_CASCADE), NULL, NULL);
			$$ = ctn;
		}}
	| ON_ DELETE_ NO ACTION
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, FROM_NUMBER (PT_RULE_NO_ACTION), NULL, NULL);
			$$ = ctn;
		}}
	| ON_ DELETE_ RESTRICT
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, FROM_NUMBER (PT_RULE_RESTRICT), NULL, NULL);
			$$ = ctn;
		}}
	| ON_ DELETE_ SET Null
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, FROM_NUMBER (PT_RULE_SET_NULL), NULL, NULL);
			$$ = ctn;
		}}
	| ON_ UPDATE NO ACTION
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, NULL, FROM_NUMBER (PT_RULE_NO_ACTION), NULL);
			$$ = ctn;
		}}
	| ON_ UPDATE RESTRICT
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, NULL, FROM_NUMBER (PT_RULE_RESTRICT), NULL);
			$$ = ctn;
		}}
	| ON_ UPDATE SET Null
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, NULL, FROM_NUMBER (PT_RULE_SET_NULL), NULL);
			$$ = ctn;
		}}
	;


check_constraint
	: CHECK '(' search_condition ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_CONSTRAINT);

			if (node)
			  {
			    node->info.constraint.type = PT_CONSTRAIN_CHECK;
			    node->info.constraint.un.check.expr = $3;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


/* bool_deferrable, deferrable value, bool_initially_deferred, initially_deferred value */
constraint_attr
	: NOT DEFERRABLE
		{{
			container_4 ctn;
			ctn.c1 = FROM_NUMBER (1);
			ctn.c2 = FROM_NUMBER (0);
			ctn.c3 = FROM_NUMBER (0);
			ctn.c4 = FROM_NUMBER (0);
			$$ = ctn;
		}}
	| DEFERRABLE
		{{
			container_4 ctn;
			ctn.c1 = FROM_NUMBER (1);
			ctn.c2 = FROM_NUMBER (1);
			ctn.c3 = FROM_NUMBER (0);
			ctn.c4 = FROM_NUMBER (0);
			$$ = ctn;
		}}
	| INITIALLY DEFERRED
		{{
			container_4 ctn;
			ctn.c1 = FROM_NUMBER (0);
			ctn.c2 = FROM_NUMBER (0);
			ctn.c3 = FROM_NUMBER (1);
			ctn.c4 = FROM_NUMBER (1);
			$$ = ctn;
		}}
	| INITIALLY IMMEDIATE
		{{
			container_4 ctn;
			ctn.c1 = FROM_NUMBER (0);
			ctn.c2 = FROM_NUMBER (0);
			ctn.c3 = FROM_NUMBER (1);
			ctn.c4 = FROM_NUMBER (0);
			$$ = ctn;
		}}
	;

method_def_list
	: method_def_list ',' method_def
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| method_def
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

method_def
	: opt_class
	  identifier
	  opt_method_def_arg_list
	  opt_data_type
	  opt_function_identifier
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_METHOD_DEF);
			PT_MISC_TYPE t = PT_NORMAL;
			if ($1)
			  t = PT_META_ATTR;

			if (node)
			  {
			    node->info.method_def.method_name = $2;
			    node->info.method_def.mthd_type = t;
			    node->info.method_def.method_args_list = $3;
			    node->type_enum = TO_NUMBER (CONTAINER_AT_0 ($4));
			    node->data_type = CONTAINER_AT_1 ($4);
			    node->info.method_def.function_name = $5;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_method_def_arg_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| '(' arg_type_list ')'
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '(' ')'
		{{
			$$ = NULL;
		}}
	;

arg_type_list
	: arg_type_list ',' inout_data_type
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| inout_data_type
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

inout_data_type
	: opt_in_out data_type
		{{
			PT_NODE *at = parser_new_node (this_parser, PT_DATA_TYPE);

			if (at)
			  {
			    at->type_enum = TO_NUMBER (CONTAINER_AT_0 ($2));
			    at->data_type = CONTAINER_AT_1 ($2);
			    at->info.data_type.inout = $1;
			  }

			$$ = at;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_data_type
	: /* empty */
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_NONE), NULL);
			$$ = ctn;
		}}
	| data_type
		{{
			$$ = $1;
		}}
	;

opt_function_identifier
	: /* empty */
		{{
			$$ = NULL;
		}}
	| FUNCTION identifier
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

method_file_list
	: method_file_list ',' file_path_name
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| file_path_name
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

file_path_name
	: char_string_literal
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FILE_PATH);
			if (node)
			  node->info.file_path.string = $1;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_class_attr_def_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| CLASS
	  ATTRIBUTE
		{ parser_attr_type = PT_META_ATTR; }
	 '(' attr_def_list ')'
		{ parser_attr_type = PT_NORMAL; }
		{{
			$$ = $5;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

class_or_normal_attr_def_list
	: class_or_normal_attr_def_list  ',' class_or_normal_attr_def
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| class_or_normal_attr_def
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

class_or_normal_attr_def
	: CLASS { parser_attr_type = PT_META_ATTR; } attr_def { parser_attr_type = PT_NORMAL; }
		{{
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| attr_def
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

view_attr_def_list
	: view_attr_def_list ',' view_attr_def
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| view_attr_def
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

view_attr_def
	: attr_def
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| identifier opt_comment_spec
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_ATTR_DEF);

			if (node)
			  {
			    node->data_type = NULL;
			    node->info.attr_def.attr_name = $1;
			    node->info.attr_def.comment = $2;
			    node->info.attr_def.attr_type = PT_NORMAL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

attr_def_list_with_commas
	: attr_def_list_with_commas ','  attr_def
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| attr_def ','  attr_def
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

attr_def_list
	: attr_def_list ','  attr_def
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| attr_def
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

attr_def
	: attr_constraint_def
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| attr_index_def
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| attr_def_one
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

attr_constraint_def
	: opt_constraint_opt_id
	  of_unique_foreign_check
	  opt_constraint_attr_list
	  opt_comment_spec
		{{
			PT_NODE *name = $1;
			PT_NODE *constraint = $2;

			if (constraint)
			  {
			    if (constraint->node_type == PT_CONSTRAINT)
			      {
				/* If both the constraint name and the index name are
				   given we ignore the constraint name because that is
				   what MySQL does for UNIQUE constraints. */
				if (constraint->info.constraint.name == NULL)
				  {
				    constraint->info.constraint.name = name;
				  }
				constraint->info.constraint.comment = $4;
				if (TO_NUMBER (CONTAINER_AT_0 ($3)))
				  {
				    constraint->info.constraint.deferrable = (short)TO_NUMBER (CONTAINER_AT_1 ($3));
				  }
				if (TO_NUMBER (CONTAINER_AT_2 ($3)))
				  {
				    constraint->info.constraint.initially_deferred =
				      (short)TO_NUMBER (CONTAINER_AT_3 ($3));
				  }
			      }
			    else
			      {
				/* UNIQUE - constraint->node_type = PT_CREATE_INDEX */
				if (TO_NUMBER (CONTAINER_AT_0 ($3)) || TO_NUMBER (CONTAINER_AT_2 ($3)))
				  {
				    PT_ERRORm (this_parser, constraint, MSGCAT_SET_PARSER_SYNTAX,
					       MSGCAT_SYNTAX_INVALID_CREATE_INDEX);
				  }
				else
				  {
				    constraint->info.index.comment = $4;
				    if (constraint->info.index.index_name == NULL)
				      {
					constraint->info.index.index_name = name;
					if (name == NULL)
					  {
					    PT_ERRORm (this_parser, constraint,
						       MSGCAT_SET_PARSER_SYNTAX,
					               MSGCAT_SYNTAX_INVALID_CREATE_INDEX);
					  }
				      }
				  }
			      }
			  }

			$$ = constraint;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

attr_index_def
	: index_or_key              /* 1 */
	  identifier                /* 2 */
	  index_column_name_list    /* 3 */
	  opt_where_clause          /* 4 */
          opt_index_with_clause_no_online  /* 5 */
	  opt_invisible             /* 6 */
          opt_comment_spec          /* 7 */
		{{
			int arg_count = 0, prefix_col_count = 0;
			PT_NODE* node = parser_new_node(this_parser,
							PT_CREATE_INDEX);
			PT_NODE* col = $3;

			PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)
			node->info.index.index_name = $2;
			if (node->info.index.index_name)
			  {
			    node->info.index.index_name->info.name.meta_class = PT_INDEX_NAME;
			  }
			node->info.index.indexed_class = NULL;
			node->info.index.where = $4;
			node->info.index.comment = $7;
			node->info.index.index_status = SM_NORMAL_INDEX;

			prefix_col_count = parser_count_prefix_columns (col, &arg_count);

			if (prefix_col_count > 1 || (prefix_col_count == 1 && arg_count > 1))
			  {
			    PT_ERRORm (this_parser, node,
				       MSGCAT_SET_PARSER_SEMANTIC,
				       MSGCAT_SEMANTIC_MULTICOL_PREFIX_INDX_NOT_ALLOWED);
			  }
			else
			  {
			    if (arg_count == 1 && (prefix_col_count == 1
			        || col->info.sort_spec.expr->node_type == PT_FUNCTION))
			      {
				PT_NODE *expr = col->info.sort_spec.expr;
				PT_NODE *arg_list = expr->info.function.arg_list;
				if (expr->info.function.function_type == PT_GENERIC
				    && (arg_list != NULL)
				    && (arg_list->next == NULL)
				    && (arg_list->node_type == PT_VALUE))
				  {
				    PT_NODE *p = parser_new_node (this_parser, PT_NAME);
				    if (p)
				      {
					p->info.name.original = expr->info.function.generic_name;
				      }
				    node->info.index.prefix_length = expr->info.function.arg_list;
				    col->info.sort_spec.expr = p;
				  }
				else
				  {
				    PT_ERRORm (this_parser, node,
					       MSGCAT_SET_PARSER_SYNTAX,
					       MSGCAT_SYNTAX_INVALID_CREATE_INDEX);
				  }
			      }
			  }

			node->info.index.column_names = col;
			node->info.index.index_status = SM_NORMAL_INDEX;
			if ($6)
			  {
			       node->info.index.index_status = SM_INVISIBLE_INDEX;
			  }
			$$ = node;
		}}
	;

attr_def_one
	: identifier
	  data_type
		{{
			PT_NODE *dt;
			PT_TYPE_ENUM typ;
			PT_NODE *node = parser_new_node (this_parser, PT_ATTR_DEF);

			if (node)
			  {
			    node->type_enum = typ = TO_NUMBER (CONTAINER_AT_0 ($2));
			    node->data_type = dt = CONTAINER_AT_1 ($2);
			    node->info.attr_def.attr_name = $1;
			    if (typ == PT_TYPE_CHAR && dt)
			      node->info.attr_def.size_constraint = dt->info.data_type.precision;
			    if (typ == PT_TYPE_OBJECT && dt && dt->type_enum == PT_TYPE_VARCHAR)
			      {
				node->type_enum = dt->type_enum;
				PT_NAME_INFO_SET_FLAG (node->info.attr_def.attr_name,
						       PT_NAME_INFO_EXTERNAL);
			      }
			  }

			parser_save_attr_def_one (node);
		}}
	  opt_constraint_list_and_opt_column_comment
	  opt_attr_ordering_info
		{{
			PT_NODE *node = parser_get_attr_def_one ();
			if (node != NULL)
			  {
			    if (node->info.attr_def.attr_type != PT_SHARED)
			      {
			        node->info.attr_def.attr_type = parser_attr_type;
			      }
			    node->info.attr_def.ordering_info = $5;
			    unsigned int mask = $4;
			    if ((mask & COLUMN_CONSTRAINT_INVISIBLE))
			      {
			        if ((node->info.attr_def.attr_type == PT_SHARED
				    || node->info.attr_def.attr_type == PT_META_ATTR))
			          {
			            PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
			              MSGCAT_SEMANTIC_CLASS_ATT_OR_SHARED_CANT_SET_VISIBILITY,
				      node->info.attr_def.attr_name->info.name.original);
				    node->info.attr_def.attr_invisible = PT_ATTR_INVISIBLE_UNSET;
			          }
			      }
			    else
			      {
			        node->info.attr_def.attr_invisible = PT_ATTR_INVISIBLE_UNSET;
			      }
			    if ((mask & COLUMN_CONSTRAINT_STORAGE)
				&& (node->info.attr_def.attr_type == PT_SHARED
				    || node->info.attr_def.attr_type == PT_META_ATTR))
			      {
				PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					    MSGCAT_SEMANTIC_CLASS_ATT_OR_SHARED_CANT_SET_STORAGE,
					    node->info.attr_def.attr_name->info.name.original);
				node->info.attr_def.attr_storage = PT_ATTR_STORAGE_UNSET;
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_attr_ordering_info
	: /* empty */
		{{
			$$ = NULL;
		}}
	| FIRST
		{{
			PT_NODE *ord = parser_new_node (this_parser, PT_ATTR_ORDERING);
			PARSER_SAVE_ERR_CONTEXT (ord, @$.buffer_pos)
			if (ord)
			  {
			    ord->info.attr_ordering.first = true;
			    if (!allow_attribute_ordering)
			      {
				PT_ERRORmf(this_parser, ord,
					   MSGCAT_SET_PARSER_SEMANTIC,
					   MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "FIRST");
			      }
			  }

			$$ = ord;
		}}
	| AFTER identifier
		{{
			PT_NODE *ord = parser_new_node (this_parser, PT_ATTR_ORDERING);
			PARSER_SAVE_ERR_CONTEXT (ord, @$.buffer_pos)
			if (ord)
			  {
			    ord->info.attr_ordering.after = $2;
			    if (!allow_attribute_ordering)
			      {
				PT_ERRORmf(this_parser, ord,
					   MSGCAT_SET_PARSER_SEMANTIC,
					   MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "AFTER column");
			      }
			  }

			$$ = ord;
		}}
	;

opt_constraint_list_and_opt_column_comment
	: /* empty */
		{ $$ = 0; }
	| constraint_list_and_column_comment
		{ $$ = $1; }
	;

constraint_list_and_column_comment
	: constraint_list_and_column_comment column_constraint_and_comment_def
		{{
			unsigned int mask = $1;
			unsigned int new_bit = $2;
			unsigned int merged = mask | new_bit;

			/* Check the constraints according to the following rules:
			 *   1. A constraint should be specified once.
			 *   2. Only one of SHARED, DEFAULT or AI can be specified.
			 *   3. SHARED constraint cannot be defined with UNIQUE or PK constraint.
			 */
			if (((mask & new_bit) ^ new_bit) == 0)
			  {
			    PT_ERROR (this_parser, pt_top(this_parser),
				      "Multiple definitions exist for a constraint or comment");
			  }
			else if ((new_bit & COLUMN_CONSTRAINT_SHARED_DEFAULT_AI)
				  && ((merged & COLUMN_CONSTRAINT_SHARED_DEFAULT_AI)
				       ^ (new_bit & COLUMN_CONSTRAINT_SHARED_DEFAULT_AI)) != 0)
			  {
			    PT_ERRORm (this_parser, pt_top(this_parser),
				       MSGCAT_SET_PARSER_SEMANTIC,
				       MSGCAT_SEMANTIC_INVALID_AUTO_INCREMENT_ON_DEFAULT_SHARED);
			  }
			else if ((merged & COLUMN_CONSTRAINT_SHARED)
			          && ((merged & COLUMN_CONSTRAINT_UNIQUE)
				       || (merged & COLUMN_CONSTRAINT_PRIMARY_KEY)))
			  {
			    PT_ERROR (this_parser, pt_top(this_parser),
				      "SHARED cannot be defined with PRIMARY KEY or UNIQUE constraint");
			  }

			$$ = merged;
		}}
	| column_constraint_and_comment_def
		{{
			$$ = $1;
		}}
	;

column_constraint_and_comment_def
	: column_unique_constraint_def
		{{
			$$ = COLUMN_CONSTRAINT_UNIQUE;
		}}
	| column_primary_constraint_def
		{{
			$$ = COLUMN_CONSTRAINT_PRIMARY_KEY;
		}}
	| column_null_constraint_def
		{{
			$$ = COLUMN_CONSTRAINT_NULL;
		}}
	| column_other_constraint_def
		{{
			$$ = COLUMN_CONSTRAINT_OTHERS;
		}}
	| column_shared_constraint_def
		{{
			$$ = COLUMN_CONSTRAINT_SHARED;
		}}
	| column_default_constraint_def
		{{
			$$ = COLUMN_CONSTRAINT_DEFAULT;
		}}
	| column_ai_constraint_def
		{{
			$$ = COLUMN_CONSTRAINT_AUTO_INCREMENT;
		}}
	| column_comment_def
		{{
			$$ = COLUMN_CONSTRAINT_COMMENT;
		}}
	| column_on_update_def
		{{
			$$ = COLUMN_CONSTRAINT_ON_UPDATE;
		}}
	| column_invisible_def
		{{
			$$ = COLUMN_CONSTRAINT_INVISIBLE;
		}}
	| column_storage_def
		{{
			$$ = COLUMN_CONSTRAINT_STORAGE;
		}}
	;

column_unique_constraint_def
	: opt_constraint_id UNIQUE opt_key opt_constraint_attr_list
		{{
			PT_NODE *node = parser_get_attr_def_one ();
			PT_NODE *constrant_name = $1;
			PT_NODE *constraint = parser_new_node (this_parser, PT_CONSTRAINT);

			if (constraint)
			  {
			    constraint->info.constraint.type = PT_CONSTRAIN_UNIQUE;
			    constraint->info.constraint.un.unique.attrs
			      = parser_copy_tree (this_parser, node->info.attr_def.attr_name);

			    if (node->info.attr_def.attr_type == PT_SHARED)
			      constraint->info.constraint.un.unique.attrs->info.name.meta_class
				= PT_SHARED;

			    else
			      constraint->info.constraint.un.unique.attrs->info.name.meta_class
				= parser_attr_type;

			    constraint->info.constraint.name = $1;

			    if (TO_NUMBER (CONTAINER_AT_0 ($4)))
			      {
				constraint->info.constraint.deferrable =
				  (short)TO_NUMBER (CONTAINER_AT_1 ($4));
			      }

			    if (TO_NUMBER (CONTAINER_AT_2 ($4)))
			      {
				constraint->info.constraint.initially_deferred =
				  (short)TO_NUMBER (CONTAINER_AT_3 ($4));
			      }
			  }

			parser_make_link (node, constraint);
		}}
	;

column_primary_constraint_def
	: opt_constraint_id PRIMARY KEY opt_constraint_attr_list
		{{
			PT_NODE *node = parser_get_attr_def_one ();
			PT_NODE *constrant_name = $1;
			PT_NODE *constraint = parser_new_node (this_parser, PT_CONSTRAINT);

			if (constraint)
			  {
			    constraint->info.constraint.type = PT_CONSTRAIN_PRIMARY_KEY;
			    constraint->info.constraint.un.unique.attrs
			      = parser_copy_tree (this_parser, node->info.attr_def.attr_name);

			    constraint->info.constraint.name = $1;

			    if (TO_NUMBER (CONTAINER_AT_0 ($4)))
			      {
				constraint->info.constraint.deferrable =
				  (short)TO_NUMBER (CONTAINER_AT_1 ($4));
			      }

			    if (TO_NUMBER (CONTAINER_AT_2 ($4)))
			      {
				constraint->info.constraint.initially_deferred =
				  (short)TO_NUMBER (CONTAINER_AT_3 ($4));
			      }
			  }

			parser_make_link (node, constraint);
		}}
	;

column_null_constraint_def
	: opt_constraint_id Null opt_constraint_attr_list
		{{
			PT_NODE *node = parser_get_attr_def_one ();
			PT_NODE *constrant_name = $1;
			PT_NODE *constraint = parser_new_node (this_parser, PT_CONSTRAINT);

						/* to support null in ODBC-DDL, ignore it */
			if (constraint)
			  {
			    constraint->info.constraint.type = PT_CONSTRAIN_NULL;
			    constraint->info.constraint.name = $1;

			    if (TO_NUMBER (CONTAINER_AT_0 ($3)))
			      {
				constraint->info.constraint.deferrable =
				  (short)TO_NUMBER (CONTAINER_AT_1 ($3));
			      }

			    if (TO_NUMBER (CONTAINER_AT_2 ($3)))
			      {
				constraint->info.constraint.initially_deferred =
				  (short)TO_NUMBER (CONTAINER_AT_3 ($3));
			      }
			  }

			parser_make_link (node, constraint);
		}}
	| opt_constraint_id NOT Null opt_constraint_attr_list
		{{
			PT_NODE *node = parser_get_attr_def_one ();
			PT_NODE *constrant_name = $1;
			PT_NODE *constraint = parser_new_node (this_parser, PT_CONSTRAINT);


			if (constraint)
			  {
			    constraint->info.constraint.type = PT_CONSTRAIN_NOT_NULL;
			    constraint->info.constraint.un.not_null.attr
			      = parser_copy_tree (this_parser, node->info.attr_def.attr_name);
			    /*
			     * This should probably be deferred until semantic
			     * analysis time; leave it this way for now.
			     */
			    node->info.attr_def.constrain_not_null = 1;

			    constraint->info.constraint.name = $1;

			    if (TO_NUMBER (CONTAINER_AT_0 ($4)))
			      {
				constraint->info.constraint.deferrable =
				  (short)TO_NUMBER (CONTAINER_AT_1 ($4));
			      }

			    if (TO_NUMBER (CONTAINER_AT_2 ($4)))
			      {
				constraint->info.constraint.initially_deferred =
				  (short)TO_NUMBER (CONTAINER_AT_3 ($4));
			      }
			  }

			parser_make_link (node, constraint);
		}}
	;

column_other_constraint_def
	: opt_constraint_id CHECK '(' search_condition ')' opt_constraint_attr_list
		{{
			PT_NODE *node = parser_get_attr_def_one ();
			PT_NODE *constrant_name = $1;
			PT_NODE *constraint = parser_new_node (this_parser, PT_CONSTRAINT);

			if (constraint)
			  {
			    constraint->info.constraint.type = PT_CONSTRAIN_CHECK;
			    constraint->info.constraint.un.check.expr = $4;

			    constraint->info.constraint.name = $1;

			    if (TO_NUMBER (CONTAINER_AT_0 ($6)))
			      {
				constraint->info.constraint.deferrable =
				  (short)TO_NUMBER (CONTAINER_AT_1 ($6));
			      }

			    if (TO_NUMBER (CONTAINER_AT_2 ($6)))
			      {
				constraint->info.constraint.initially_deferred =
				  (short)TO_NUMBER (CONTAINER_AT_3 ($6));
			      }
			  }

			parser_make_link (node, constraint);
		}}
	| opt_constraint_id			/* 1 */
	  opt_foreign_key			/* 2 */
          opt_index_with_clause_no_online       /* 3 */
	  REFERENCES				/* 4 */
	  class_name				/* 5 */
	  opt_paren_attr_list			/* 6 */
	  opt_ref_rule_list			/* 7 */
	  opt_constraint_attr_list		/* 8 */
		{{
			PT_NODE *node = parser_get_attr_def_one ();
			PT_NODE *constrant_name = $1;
			PT_NODE *constraint = parser_new_node (this_parser, PT_CONSTRAINT);

			if (constraint)
			  {
			    constraint->info.constraint.un.foreign_key.referenced_attrs = $6;
			    constraint->info.constraint.un.foreign_key.match_type = PT_MATCH_REGULAR;
			    constraint->info.constraint.un.foreign_key.delete_action = TO_NUMBER (CONTAINER_AT_0 ($7));	/* delete_action */
			    constraint->info.constraint.un.foreign_key.update_action = TO_NUMBER (CONTAINER_AT_1 ($7));	/* update_action */
			    constraint->info.constraint.un.foreign_key.referenced_class = $5;

			    constraint->info.constraint.type = PT_CONSTRAIN_FOREIGN_KEY;
			    constraint->info.constraint.un.foreign_key.attrs = parser_copy_tree (this_parser, node->info.attr_def.attr_name);

			    constraint->info.constraint.name = $1;

			    if (TO_NUMBER (CONTAINER_AT_0 ($8)))
			      {
				constraint->info.constraint.deferrable = (short)TO_NUMBER (CONTAINER_AT_1 ($8));
			      }

			    if (TO_NUMBER (CONTAINER_AT_2 ($8)))
			      {
				constraint->info.constraint.initially_deferred = (short)TO_NUMBER (CONTAINER_AT_3 ($8));
			      }
			  }

			parser_make_link (node, constraint);
		}}
	;

index_or_key
	: INDEX
	| KEY
	;

opt_of_index_key
	: /* empty */
	| INDEX
	| KEY
	;

opt_key
	: /* empty */
	| KEY
	;

opt_foreign_key
	: /* empty */
	| FOREIGN KEY
	;

column_ai_constraint_def
	: AUTO_INCREMENT '(' integer_text ',' integer_text ')'
		{{
			PT_NODE *node = parser_get_attr_def_one ();
			PT_NODE *start_val = parser_new_node (this_parser, PT_VALUE);
			PT_NODE *increment_val = parser_new_node (this_parser, PT_VALUE);
			PT_NODE *ai_node;

			if (start_val)
			  {
			    start_val->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, $3,
					       strlen ($3));
			    start_val->type_enum = PT_TYPE_NUMERIC;
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser,
							 start_val);
			  }

			if (increment_val)
			  {
			    increment_val->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, $5,
					       strlen ($5));
			    increment_val->type_enum = PT_TYPE_NUMERIC;
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser,
							 increment_val);
			  }

			ai_node = parser_new_node (this_parser, PT_AUTO_INCREMENT);
			ai_node->info.auto_increment.start_val = start_val;
			ai_node->info.auto_increment.increment_val = increment_val;
			node->info.attr_def.auto_increment = ai_node;

			if (parser_attr_type == PT_META_ATTR)
			  {
			    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
				       MSGCAT_SEMANTIC_CLASS_ATT_CANT_BE_AUTOINC);
			  }
		}}
	| AUTO_INCREMENT
		{{
			PT_NODE *node = parser_get_attr_def_one ();

			PT_NODE *ai_node = parser_new_node (this_parser, PT_AUTO_INCREMENT);
			ai_node->info.auto_increment.start_val = NULL;
			ai_node->info.auto_increment.increment_val = NULL;
			node->info.attr_def.auto_increment = ai_node;

			if (parser_attr_type == PT_META_ATTR)
			  {
			    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
				       MSGCAT_SEMANTIC_CLASS_ATT_CANT_BE_AUTOINC);
			  }
		}}
	;

column_shared_constraint_def
	: SHARED expression_
		{{
			PT_NODE *attr_node;
			PT_NODE *node = parser_new_node (this_parser, PT_DATA_DEFAULT);

			if (node)
			  {
			    node->info.data_default.default_value = $2;
			    node->info.data_default.shared = PT_SHARED;
			    PARSER_SAVE_ERR_CONTEXT (node, @2.buffer_pos)
			  }

			attr_node = parser_get_attr_def_one ();
			attr_node->info.attr_def.data_default = node;
			attr_node->info.attr_def.attr_type = PT_SHARED;
		}}
	;

column_on_update_def
	: ON_ UPDATE expression_
		{{
			DB_DEFAULT_EXPR_TYPE default_expr_type = DB_DEFAULT_NONE;
			PT_NODE *attr_node = parser_get_attr_def_one ();
			PT_NODE *on_update_default_value = $3;
			PARSER_SAVE_ERR_CONTEXT (attr_node, @3.buffer_pos)

			if (on_update_default_value && on_update_default_value->node_type == PT_EXPR)
			  {
			    switch (on_update_default_value->info.expr.op)
			      {
			      case PT_CURRENT_TIMESTAMP:
			        default_expr_type = DB_DEFAULT_CURRENTTIMESTAMP;
			        break;
			      case PT_CURRENT_DATE:
			        default_expr_type = DB_DEFAULT_CURRENTDATE;
			        break;
			      case PT_CURRENT_DATETIME:
			        default_expr_type = DB_DEFAULT_CURRENTDATETIME;
			        break;
			      case PT_SYS_TIMESTAMP:
			        default_expr_type = DB_DEFAULT_SYSTIMESTAMP;
			        break;
			      case PT_UNIX_TIMESTAMP:
			        default_expr_type = DB_DEFAULT_UNIX_TIMESTAMP;
			        break;
			      case PT_SYS_DATE:
			        default_expr_type = DB_DEFAULT_SYSDATE;
			        break;
			      case PT_SYS_DATETIME:
			        default_expr_type = DB_DEFAULT_SYSDATETIME;
			        break;
			      case PT_SYS_TIME:
			        default_expr_type = DB_DEFAULT_SYSTIME;
			        break;
			      default:
			        PT_ERROR (this_parser, attr_node, "invalid expression type");
			        break;
			      }
			  }
			else
			  {
			    PT_ERROR (this_parser, attr_node, "on update must be an expression");
			  }

			attr_node->info.attr_def.on_update = default_expr_type;
		}}
	;

column_default_constraint_def
	: DEFAULT expression_
		{{
			PT_NODE *attr_node;
			PT_NODE *node = pt_make_data_default_expr_node (this_parser, $2);
			PARSER_SAVE_ERR_CONTEXT (node, @2.buffer_pos)

			attr_node = parser_get_attr_def_one ();
			attr_node->info.attr_def.data_default = node;
		}}
	;

column_invisible_def
	: VISIBLE
		{{
			PT_NODE* attr_node = parser_get_attr_def_one ();
			attr_node->info.attr_def.attr_invisible = PT_ATTR_VISIBLE;
		}}
	| INVISIBLE
		{{
			PT_NODE* attr_node = parser_get_attr_def_one ();
			attr_node->info.attr_def.attr_invisible = PT_ATTR_INVISIBLE;
		}}
	;

column_storage_def
	: STORAGE PREFER_INLINE
		{{
			PT_NODE* attr_node = parser_get_attr_def_one ();
			attr_node->info.attr_def.attr_storage = PT_ATTR_STORAGE_PREFER_INLINE;
		}}
	| STORAGE FORCE_OUTLINE
		{{
			PT_NODE* attr_node = parser_get_attr_def_one ();
			attr_node->info.attr_def.attr_storage = PT_ATTR_STORAGE_FORCE_OUTLINE;
		}}
	| STORAGE FORCE_INLINE
		{{
			PT_NODE* attr_node = parser_get_attr_def_one ();
			attr_node->info.attr_def.attr_storage = PT_ATTR_STORAGE_FORCE_INLINE;
		}}
	| STORAGE DEFAULT
		{{
			PT_NODE* attr_node = parser_get_attr_def_one ();
			attr_node->info.attr_def.attr_storage = PT_ATTR_STORAGE_DEFAULT;
		}}
	| STORAGE PREFER_OUTLINE
		{{
			PT_NODE* attr_node = parser_get_attr_def_one ();
			attr_node->info.attr_def.attr_storage = PT_ATTR_STORAGE_PREFER_OUTLINE;
		}}
	;

attr_def_comment_list
	: attr_def_comment_list ',' attr_def_comment
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos);
		}}
	| attr_def_comment
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos);
		}}
	;

attr_def_comment
	: identifier opt_equalsign comment_value
		{{
			PT_NODE *attr_node = parser_new_node (this_parser, PT_ATTR_DEF);

			if (attr_node)
			  {
				attr_node->info.attr_def.attr_name = $1;
				attr_node->info.attr_def.comment = $3;
				attr_node->info.attr_def.attr_type = parser_attr_type;
			  }

			$$ = attr_node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos);
		}}
	;

column_comment_def
	: COMMENT comment_value
		{{
			PT_NODE *attr_node;
			attr_node = parser_get_attr_def_one ();
			attr_node->info.attr_def.comment = $2;
		}}
	;

transaction_mode_list
	: transaction_mode_list ',' transaction_mode			%dprec 1
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| transaction_mode						%dprec 2
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

transaction_mode
	: ISOLATION LEVEL isolation_level_spec ',' isolation_level_spec		%dprec 1
		{{
			PT_NODE *tm = parser_new_node (this_parser, PT_ISOLATION_LVL);
			PT_NODE *is = parser_new_node (this_parser, PT_ISOLATION_LVL);
			int async_ws_or_error;

			if (tm && is)
			  {
			    PARSER_SAVE_ERR_CONTEXT (tm, @$.buffer_pos)
			    async_ws_or_error = (int) TO_NUMBER (CONTAINER_AT_3 ($3));
			    if (async_ws_or_error < 0)
			      {
				PT_ERRORm(this_parser, tm, MSGCAT_SET_PARSER_SYNTAX,
					  MSGCAT_SYNTAX_READ_UNCOMMIT);
				async_ws_or_error = 0;
			      }
			    tm->info.isolation_lvl.level = CONTAINER_AT_0 ($3);
			    tm->info.isolation_lvl.schema = TO_NUMBER (CONTAINER_AT_1 ($3));
			    tm->info.isolation_lvl.instances = TO_NUMBER (CONTAINER_AT_2 ($3));
			    tm->info.isolation_lvl.async_ws = async_ws_or_error;


			    async_ws_or_error = (int) TO_NUMBER (CONTAINER_AT_3 ($5));
			    if (async_ws_or_error < 0)
			      {
				PT_ERRORm(this_parser, is, MSGCAT_SET_PARSER_SYNTAX,
					  MSGCAT_SYNTAX_READ_UNCOMMIT);
				async_ws_or_error = 0;
			      }
			    is->info.isolation_lvl.level = CONTAINER_AT_0 ($5);
			    is->info.isolation_lvl.schema = TO_NUMBER (CONTAINER_AT_1 ($5));
			    is->info.isolation_lvl.instances = TO_NUMBER (CONTAINER_AT_2 ($5));
			    is->info.isolation_lvl.async_ws = async_ws_or_error;

			    if (tm->info.isolation_lvl.async_ws)
			      {
				if (is->info.isolation_lvl.async_ws)
				  {
				    /* async_ws, async_ws */
				  }
				else
				  {
				    /* async_ws, iso_lvl */
				    tm->info.isolation_lvl.schema = is->info.isolation_lvl.schema;
				    tm->info.isolation_lvl.instances =
				      is->info.isolation_lvl.instances;
				    tm->info.isolation_lvl.level = is->info.isolation_lvl.level;
				  }
			      }
			    else
			      {
				if (is->info.isolation_lvl.async_ws)
				  {
				    /* iso_lvl, async_ws */
				    tm->info.isolation_lvl.async_ws = 1;
				  }
				else
				  {
				    /* iso_lvl, iso_lvl */
				    if (tm->info.isolation_lvl.level != NULL
					|| is->info.isolation_lvl.level != NULL)
				      PT_ERRORm (this_parser, tm, MSGCAT_SET_PARSER_SEMANTIC,
						 MSGCAT_SEMANTIC_GT_1_ISOLATION_LVL);
				    else if (tm->info.isolation_lvl.schema !=
					     is->info.isolation_lvl.schema
					     || tm->info.isolation_lvl.instances !=
					     is->info.isolation_lvl.instances)
				      PT_ERRORm (this_parser, tm, MSGCAT_SET_PARSER_SEMANTIC,
						 MSGCAT_SEMANTIC_GT_1_ISOLATION_LVL);
				  }
			      }

			    is->info.isolation_lvl.level = NULL;
			    parser_free_node (this_parser, is);
			  }

			$$ = tm;
		}}
	| ISOLATION LEVEL isolation_level_spec			%dprec 2
		{{
			PT_NODE *tm = parser_new_node (this_parser, PT_ISOLATION_LVL);
			int async_ws_or_error = (int) TO_NUMBER (CONTAINER_AT_3 ($3));

			PARSER_SAVE_ERR_CONTEXT (tm, @$.buffer_pos)

			if (async_ws_or_error < 0)
			  {
			    PT_ERRORm(this_parser, tm, MSGCAT_SET_PARSER_SYNTAX,
				      MSGCAT_SYNTAX_READ_UNCOMMIT);
			    async_ws_or_error = 0;
			  }

			if (tm)
			  {
			    tm->info.isolation_lvl.level = CONTAINER_AT_0 ($3);
			    tm->info.isolation_lvl.schema = TO_NUMBER (CONTAINER_AT_1 ($3));
			    tm->info.isolation_lvl.instances = TO_NUMBER (CONTAINER_AT_2 ($3));
			    tm->info.isolation_lvl.async_ws = async_ws_or_error;
			  }

			$$ = tm;
		}}
	| LOCK_ TIMEOUT timeout_spec
		{{
			PT_NODE *tm = parser_new_node (this_parser, PT_TIMEOUT);

			if (tm)
			  {
			    tm->info.timeout.val = $3;
			  }

			$$ = tm;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


/* container order : level, schema, instances, async_ws */
isolation_level_spec
	: expression_
		{{
			container_4 ctn;
			SET_CONTAINER_4 (ctn, $1, FROM_NUMBER (PT_NO_ISOLATION_LEVEL),
					 FROM_NUMBER (PT_NO_ISOLATION_LEVEL), FROM_NUMBER (0));
			$$ = ctn;
		}}
	| ASYNC WORKSPACE
		{{
			container_4 ctn;
			SET_CONTAINER_4 (ctn, NULL, FROM_NUMBER (PT_NO_ISOLATION_LEVEL),
					 FROM_NUMBER (PT_NO_ISOLATION_LEVEL), FROM_NUMBER (1));
			$$ = ctn;
		}}
	| SERIALIZABLE
		{{
			container_4 ctn;
			SET_CONTAINER_4 (ctn, NULL, FROM_NUMBER (PT_SERIALIZABLE),
					 FROM_NUMBER (PT_SERIALIZABLE), FROM_NUMBER (0));
			$$ = ctn;
		}}
	| CURSOR STABILITY
		{{
			container_4 ctn;
			SET_CONTAINER_4 (ctn, NULL, FROM_NUMBER (PT_NO_ISOLATION_LEVEL),
					 FROM_NUMBER (PT_READ_COMMITTED), FROM_NUMBER (0));
			$$ = ctn;
		}}
	| isolation_level_name								%dprec 1
		{{
			container_4 ctn;
			PT_MISC_TYPE schema = PT_REPEATABLE_READ;
			PT_MISC_TYPE level = 0;
			level = $1;

			SET_CONTAINER_4 (ctn, NULL, FROM_NUMBER (schema),
					 FROM_NUMBER (level), FROM_NUMBER (0));
			$$ = ctn;
		}}
	| isolation_level_name of_schema_class 						%dprec 1
		{{
			container_4 ctn;
			PT_MISC_TYPE schema = 0;
			PT_MISC_TYPE level = 0;
			int error = 0;

			schema = $1;

			level = PT_NO_ISOLATION_LEVEL;

			SET_CONTAINER_4 (ctn, NULL, FROM_NUMBER (schema), FROM_NUMBER (level),
					 FROM_NUMBER (error));
			$$ = ctn;
		}}
	| isolation_level_name INSTANCES						%dprec 1
		{{
			container_4 ctn;
			PT_MISC_TYPE schema = 0;
			PT_MISC_TYPE level = 0;

			schema = PT_NO_ISOLATION_LEVEL;
			level = $1;

			SET_CONTAINER_4 (ctn, NULL, FROM_NUMBER (schema), FROM_NUMBER (level),
					 FROM_NUMBER (0));
			$$ = ctn;
		}}
	| isolation_level_name of_schema_class ',' isolation_level_name INSTANCES	%dprec 10
		{{
			container_4 ctn;
			PT_MISC_TYPE schema = 0;
			PT_MISC_TYPE level = 0;
			int error = 0;

			level = $4;
			schema = $1;

			SET_CONTAINER_4 (ctn, NULL, FROM_NUMBER (schema), FROM_NUMBER (level),
					 FROM_NUMBER (error));
			$$ = ctn;
		}}
	| isolation_level_name INSTANCES ',' isolation_level_name of_schema_class	%dprec 10
		{{
			container_4 ctn;
			PT_MISC_TYPE schema = 0;
			PT_MISC_TYPE level = 0;
			int error = 0;

			level = $1;
			schema = $4;

			SET_CONTAINER_4 (ctn, NULL, FROM_NUMBER (schema), FROM_NUMBER (level),
					 FROM_NUMBER (error));
			$$ = ctn;
		}}
	;

of_schema_class
	: SCHEMA
	| CLASS
	;

isolation_level_name
	: REPEATABLE READ
		{{
			$$ = PT_REPEATABLE_READ;
		}}
	| READ COMMITTED
		{{
			$$ = PT_READ_COMMITTED;
		}}
	;

timeout_spec
	: INFINITE_
		{{
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			if (val)
			  {
			    val->type_enum = PT_TYPE_INTEGER;
			    val->info.value.data_value.i = -1;
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| OFF_
		{{
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			if (val)
			  {
			    val->type_enum = PT_TYPE_INTEGER;
			    val->info.value.data_value.i = 0;
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| unsigned_integer
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| unsigned_real
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| param_
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| host_param_input
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


transaction_stmt
	: COMMIT opt_work RETAIN LOCK_
		{{
			PT_NODE *comm = parser_new_node (this_parser, PT_COMMIT_WORK);

			if (comm)
			  {
			    comm->info.commit_work.retain_lock = 1;
			  }

			$$ = comm;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| COMMIT opt_work
		{{
			PT_NODE *comm = parser_new_node (this_parser, PT_COMMIT_WORK);
			$$ = comm;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ROLLBACK opt_work TO opt_savepoint expression_
		{{
			PT_NODE *roll = parser_new_node (this_parser, PT_ROLLBACK_WORK);

			if (roll)
			  {
			    roll->info.rollback_work.save_name = $5;
			  }

			$$ = roll;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ROLLBACK opt_work
		{{
			PT_NODE *roll = parser_new_node (this_parser, PT_ROLLBACK_WORK);
			$$ = roll;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SAVEPOINT expression_
		{{
			PT_NODE *svpt = parser_new_node (this_parser, PT_SAVEPOINT);

			if (svpt)
			  {
			    svpt->info.savepoint.save_name = $2;
			  }

			$$ = svpt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


opt_savepoint
	: /* empty */
	| SAVEPOINT
	;

opt_work
	: /* empty */
	| WORK
	;

opt_to
	: /* empty */
	| TO
	;

evaluate_stmt
	: EVALUATE expression_ into_clause_opt
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_EVALUATE);

			if (node)
			  {
			    node->info.evaluate.expression = $2;
			    node->info.evaluate.into_var = $3;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

prepare_stmt
	: PREPARE identifier FROM char_string
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_PREPARE_STATEMENT);

			if (node)
			  {
			    node->info.prepare.name = $2;
			    node->info.prepare.statement = $4;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

execute_stmt
	: EXECUTE identifier opt_using
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_EXECUTE_PREPARE);

			if (node)
			  {
			    node->info.execute.name = $2;
			    node->info.execute.using_list = $3;
			    node->info.execute.into_list = NULL;
			    node->info.execute.query = NULL;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_using
	: /* empty */
		{{
			$$ = NULL;
		}}
	| USING
		{ parser_save_and_set_hvar (0); }
		execute_using_list
		{ parser_restore_hvar (); }
		{{
                        int arg[2];
                        arg[0] = PT_SELECT;
                        arg[1] = 0;

			PT_NODE *node = $3;
                        (void) parser_walk_tree (this_parser, node, pt_find_node_type_pre, arg, NULL, NULL);

                        if (arg[1] == 1)
                        {
                                PT_ERRORf (this_parser, node,
				"check syntax at '%s', subqueries are not allowed in using clause.",
				pt_short_print_l (this_parser, node));
                        }

			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_status
	: /* empty */
		{{
			$$ = PT_MISC_DUMMY;
		}}
	| trigger_status
		{{
			$$ = $1;
		}}
	;

trigger_status
	: STATUS ACTIVE
		{{
			$$ = PT_ACTIVE;
		}}
	| STATUS INACTIVE
		{{
			$$ = PT_INACTIVE;
		}}
	;

opt_priority
	: /* empty */
		{{
			$$ = NULL;
		}}
	| trigger_priority
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

trigger_priority
	: PRIORITY unsigned_real
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_if_trigger_condition
	: /* empty */
		{{
			$$ = NULL;
		}}
	| IF trigger_condition
		{{
			$$ = $2;
			g_trigger_condition_text_start = @1.buffer_pos;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

trigger_time
	: BEFORE
		{{
			$$ = PT_BEFORE;
		}}
	| AFTER
		{{
			$$ = PT_AFTER;
		}}
	| DEFERRED
		{{
			$$ = PT_DEFERRED;
		}}
	;

opt_trigger_action_time
	: /* empty */
		{{
			$$ = PT_MISC_DUMMY;
		}}
	| AFTER
		{{
			$$ = PT_AFTER;
		}}
	| DEFERRED
		{{
			$$ = PT_DEFERRED;
		}}
	;

event_spec
	: event_type
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_EVENT_SPEC);

			if (node)
			  {
			    node->info.event_spec.event_type = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| event_type event_target
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_EVENT_SPEC);

			if (node)
			  {
			    node->info.event_spec.event_type = $1;
			    node->info.event_spec.event_target = $2;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

event_type
	: INSERT
		{{
			$$ = PT_EV_INSERT;
		}}
	| STATEMENT INSERT
		{{
			$$ = PT_EV_STMT_INSERT;
		}}
	| DELETE_
		{{
			$$ = PT_EV_DELETE;
		}}
	| STATEMENT DELETE_
		{{
			$$ = PT_EV_STMT_DELETE;
		}}
	| UPDATE
		{{
			$$ = PT_EV_UPDATE;
		}}
	| STATEMENT UPDATE
		{{
			$$ = PT_EV_STMT_UPDATE;
		}}
	| COMMIT
		{{
			$$ = PT_EV_COMMIT;
		}}
	| ROLLBACK
		{{
			$$ = PT_EV_ROLLBACK;
		}}
	;

event_target
	: ON_ class_name '(' identifier ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_EVENT_TARGET);

			if (node)
			  {
			    node->info.event_target.class_name = $2;
			    node->info.event_target.attribute = $4;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ON_ class_name
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_EVENT_TARGET);

			if (node)
			  {
			    node->info.event_target.class_name = $2;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

trigger_condition
	: search_condition
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| call_stmt
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

trigger_action_in
	: REJECT_
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRIGGER_ACTION);

			if (node)
			  {
			    node->info.trigger_action.action_type = PT_REJECT;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| INVALIDATE TRANSACTION
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRIGGER_ACTION);

			if (node)
			  {
			    node->info.trigger_action.action_type = PT_INVALIDATE_XACTION;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| PRINT char_string_literal
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRIGGER_ACTION);

			if (node)
			  {
			    node->info.trigger_action.action_type = PT_PRINT;
			    node->info.trigger_action.string = $2;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| evaluate_stmt
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRIGGER_ACTION);

			if (node)
			  {
			    node->info.trigger_action.action_type = PT_EXPRESSION;
			    node->info.trigger_action.expression = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| insert_or_replace_stmt
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRIGGER_ACTION);

			if (node)
			  {
			    node->info.trigger_action.action_type = PT_EXPRESSION;
			    node->info.trigger_action.expression = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| update_stmt
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRIGGER_ACTION);

			if (node)
			  {
			    node->info.trigger_action.action_type = PT_EXPRESSION;
			    node->info.trigger_action.expression = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| delete_stmt
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRIGGER_ACTION);

			if (node)
			  {
			    node->info.trigger_action.action_type = PT_EXPRESSION;
			    node->info.trigger_action.expression = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| call_stmt
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRIGGER_ACTION);

			if (node)
			  {
			    node->info.trigger_action.action_type = PT_EXPRESSION;
			    node->info.trigger_action.expression = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| merge_stmt
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRIGGER_ACTION);

			if (node)
			  {
			    node->info.trigger_action.action_type = PT_EXPRESSION;
			    node->info.trigger_action.expression = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

trigger_action
	: trigger_action_in
	    {{
		$$ = $1;
		PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
	     }}
	;

create_trigger_action
	: trigger_action
	    {{
		$$ = $1;
		PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
	     }}
	| plcsql_text
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRIGGER_ACTION);

			if (node)
			  {
			    node->info.trigger_action.action_type = PT_PLCSQL_BLOCK;
			    node->info.trigger_action.plcsql_block = pt_make_trigger_plcsql_block (node, @1.buffer_pos);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

trigger_spec_list
	: trigger_name_list
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRIGGER_SPEC_LIST);

			if (node)
			  {
			    node->info.trigger_spec_list.trigger_name_list = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ALL TRIGGERS
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_TRIGGER_SPEC_LIST);

			if (node)
			  {
			    node->info.trigger_spec_list.all_triggers = 1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

trigger_status_or_priority_or_change_owner
	: trigger_status
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, FROM_NUMBER ($1), NULL, NULL);
			$$ = ctn;
		}}
	| trigger_priority
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, FROM_NUMBER (PT_MISC_DUMMY), $1, NULL);
			$$ = ctn;
		}}
	| OWNER TO identifier
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, FROM_NUMBER (PT_MISC_DUMMY), NULL, $3);
			$$ = ctn;
		}}
	;

opt_maximum
	: /* empty */
	| MAXIMUM
	;

trace_spec
	: ON_
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);

			if (node)
			  {
			    node->info.value.data_value.i = -1;
			    node->type_enum = PT_TYPE_INTEGER;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| OFF_
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);

			if (node)
			  {
			    node->info.value.data_value.i = 0;
			    node->type_enum = PT_TYPE_INTEGER;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| unsigned_integer
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| param_
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| host_param_input
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

depth_spec
	: unsigned_integer
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| param_
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| host_param_input
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

serial_start
	: START_ WITH integer_text
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, $3,
					       strlen ($3));
			    node->type_enum = PT_TYPE_NUMERIC;
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

serial_increment
	: INCREMENT BY integer_text
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, $3,
					       strlen ($3));
			    node->type_enum = PT_TYPE_NUMERIC;
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


serial_min
	: MINVALUE integer_text
		{{
			container_2 ctn;
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, $2,
					       strlen ($2));
			    node->type_enum = PT_TYPE_NUMERIC;
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			SET_CONTAINER_2 (ctn, node, FROM_NUMBER (0));
			$$ = ctn;
		}}
	| NOMINVALUE
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, NULL, FROM_NUMBER (1));
			$$ = ctn;
		}}
	;

serial_max
	: MAXVALUE integer_text
		{{
			container_2 ctn;
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, $2,
					       strlen ($2));
			    node->type_enum = PT_TYPE_NUMERIC;
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			SET_CONTAINER_2 (ctn, node, FROM_NUMBER (0));
			$$ = ctn;
		}}
	| NOMAXVALUE
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, NULL, FROM_NUMBER (1));
			$$ = ctn;
		}}
	;

of_cycle_nocycle
	: CYCLE
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (1), FROM_NUMBER (0));
			$$ = ctn;
		}}
	| NOCYCLE
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (0), FROM_NUMBER (1));
			$$ = ctn;
		}}
	;

of_cached_num
	: CACHE unsigned_int32
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, $2, FROM_NUMBER (0));
			$$ = ctn;
		}}
	| NOCACHE
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, NULL, FROM_NUMBER (1));
			$$ = ctn;
		}}
	;

integer_text
	: opt_plus UNSIGNED_INTEGER
		{{
			$$ = $2;
		}}
	| '-' UNSIGNED_INTEGER
		{{
			$$ = pt_append_string (this_parser, (char *) "-", $2);
		}}
	;

uint_text
	: UNSIGNED_INTEGER
		{{
			$$ = $1;
		}}
	;

opt_plus
	: /* empty */
	| '+'
	;

sp_return_type
        : 
           {
                is_in_sp_func_type = true;
           }
           data_type
                {{
                        is_in_sp_func_type = false;
			$$ = $2;
                }}
        | CURSOR
                {{
			container_2 ctn;
			SET_CONTAINER_2(ctn, FROM_NUMBER(PT_TYPE_RESULTSET), NULL);
			$$ = ctn;
                }}
        | SYS_REFCURSOR
                {{
			container_2 ctn;
			SET_CONTAINER_2(ctn, FROM_NUMBER(PT_TYPE_SYS_REFCURSOR), NULL);
			$$ = ctn;
                }}
        | table_column MOD TYPE
		{{
			container_2 ctn;

			PT_NODE *dt = parser_new_node (this_parser, PT_DATA_TYPE);
			if (dt)
			  {
			    dt->type_enum = PT_TYPE_TABLE_COLUMN;
                            dt->data_type = NULL;
                            dt->info.data_type.table_column = $1;
			  }

			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_NONE), dt); // PT_TYPE_NONE: unknown yet
			$$ = ctn;
		}}
        ;

opt_authid
        : AUTHID DEFINER
                {{
                        $$ = PT_AUTHID_OWNER; 
                }}
        | AUTHID OWNER
                {{
                        $$ = PT_AUTHID_OWNER; 
                }}
        | AUTHID CALLER
                {{
                        $$ = PT_AUTHID_CALLER; 
                }}
        | AUTHID CURRENT_USER
                {{
                        $$ = PT_AUTHID_CALLER; 
                }}
        ;

opt_pkg_authid
        : /* empty */
                {{
                        $$ = PT_MISC_DUMMY;
                }}
        | opt_authid
                {{
                        $$ = $1;
                }}
        ;

opt_deterministic
        : NOT DETERMINISTIC
                {{
                        $$ = PT_NOT_DETERMINISTIC; 
                }}
        | DETERMINISTIC
                {{
                        $$ = PT_DETERMINISTIC; 
                }}
        ;

opt_sp_option_list
        : /* empty */
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, NULL, NULL, FROM_NUMBER (0));
			$$ = ctn;
		}}
        | sp_option_list
		{{
			$$ = $1;
		}}
        ;

sp_option_list
        : sp_option_list sp_option_item
          {{
                container_3 ctn = $1;

                pt_fill_sp_option_container (this_parser, @$.buffer_pos, &ctn, $2);
		$$ = ctn;
           }}
        | sp_option_item
          {{
                container_3 ctn;
                SET_CONTAINER_3 (ctn, NULL, NULL, FROM_NUMBER (0));

                pt_fill_sp_option_container (this_parser, @$.buffer_pos, &ctn, $1);
		$$ = ctn;
           }}
        ;

sp_option_item
        : opt_authid
          {{
                container_2 ctn;
                SET_CONTAINER_2 (ctn, FROM_NUMBER (SP_OPTION_AUTHID), FROM_NUMBER ($1));
                $$ = ctn;
          }}
        | opt_deterministic
          {{
                container_2 ctn;
                SET_CONTAINER_2 (ctn, FROM_NUMBER (SP_OPTION_DETERMINISTIC), FROM_NUMBER ($1));
                $$ = ctn;
          }}
        | PARALLEL_ENABLE
          {{
                container_2 ctn;
                SET_CONTAINER_2 (ctn, FROM_NUMBER (SP_OPTION_PARALLEL_ENABLE), FROM_NUMBER (1));
                $$ = ctn;
          }}
        ;

is_or_as
	: IS          
                { }
	| AS          
                { }
	;

opt_lang_plcsql
        : /* empty */          
                { }
        | LANGUAGE PLCSQL
                { }
        ;

pl_language_spec
	: opt_lang_plcsql plcsql_text
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SP_BODY);

			if (node)
			  {
			    node->info.sp_body.lang = SP_LANG_PLCSQL;
                            if (g_query_string) {
                                node->info.sp_body.impl = pt_create_string_literal_node_w_charset_coll(
                                        g_query_string + g_plcsql_text_pos, $2);
                            } else {
                                node->info.sp_body.impl = NULL; // set later
                            }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| LANGUAGE JAVA 		/* 1, 2 */
	  NAME char_string_literal	/* 3, 4 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SP_BODY);

			if (node)
			  {
			    node->info.sp_body.lang = SP_LANG_JAVA;
			    node->info.sp_body.decl = $4;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

plcsql_text
        : plcsql_text plcsql_text_part
		{{
                        // the length in the original text, not the sum of the lengths of the parts:
                        // a string with backslash escapes (no_backslash_escapes=no) is shorter than what the user wrote
                        $$ = @$.buffer_pos - g_query_string_pos - g_plcsql_text_pos;
		}}
        | plcsql_text_part
		{{
                        assert(g_plcsql_text_pos == -1);
                        $$ = strlen($1);
                        g_plcsql_text_pos = @$.buffer_pos - g_query_string_pos - $$;
		}}
        ;

plcsql_text_part
        : PLCSQL_TEXT_SOME
		{{
                    $$ = $1;
		}}
        | CHAR_STRING
		{{
                    char* val = pt_append_string(this_parser, NULL, "'");
                    val = pt_append_string(this_parser, val, $1);
                    val = pt_append_string(this_parser, val, "'");
                    $$ = val;
		}}
        | DelimitedIdName
		{{
                    char* val = pt_append_string(this_parser, NULL, "\"");
                    val = pt_append_string(this_parser, val, $1);
                    val = pt_append_string(this_parser, val, "\"");
                    $$ = val;
		}}
        | BracketDelimitedIdName
		{{
                    char* val = pt_append_string(this_parser, NULL, "[");
                    val = pt_append_string(this_parser, val, $1);
                    val = pt_append_string(this_parser, val, "]");
                    $$ = val;
		}}
        | BacktickDelimitedIdName
		{{
                    char* val = pt_append_string(this_parser, NULL, "`");
                    val = pt_append_string(this_parser, val, $1);
                    val = pt_append_string(this_parser, val, "`");
                    $$ = val;
		}}
        | UNMATCHED_ENDS
		{{
                    push_msg (MSGCAT_SYNTAX_PLCSQL_UNMATCHED_END);
                    csql_yyerror_explicit (@1.first_line, @1.first_column);
                    YYABORT;
		}}
        ;

opt_sp_param_list
	: /* empty */
		{{
			$$ = NULL;
		}}
        | '(' ')'
		{{
			$$ = NULL;  // same as the empty case
		}}
	| '(' sp_param_list ')'
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

sp_param_list
	: sp_param_list ',' sp_param_def
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| sp_param_def
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

sp_param_def
	: identifier
	  opt_sp_in_out
	  sp_param_type
          opt_sp_default_value
	  opt_comment_spec
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SP_PARAMETERS);

			if (node)
			  {
			    node->type_enum = TO_NUMBER (CONTAINER_AT_0 ($3));
			    node->data_type = CONTAINER_AT_1 ($3);
			    node->info.sp_param.name = $1;
			    node->info.sp_param.mode = $2;
                            node->info.sp_param.default_value = $4;
			    node->info.sp_param.comment = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

sp_param_type
        :
          {
              is_in_sp_func_type = true;
          }
         data_type
		{{
                        is_in_sp_func_type = false;
                        $$ = $2;
		}}
        | CURSOR
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_RESULTSET), NULL);
			$$ = ctn;
		}}
        | table_column MOD TYPE
		{{
			container_2 ctn;

			PT_NODE *dt = parser_new_node (this_parser, PT_DATA_TYPE);
			if (dt)
			  {
			    dt->type_enum = PT_TYPE_TABLE_COLUMN;
                            dt->data_type = NULL;
                            dt->info.data_type.table_column = $1;
			  }

			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_NONE), dt); // PT_TYPE_NONE: unknown yet
			$$ = ctn;
		}}
        ;

table_column
        : class_name DOT identifier
		{{
			PT_NODE *dot = parser_new_node (this_parser, PT_DOT_);
			if (dot)
			  {
			    dot->info.dot.arg1 = $1;
			    dot->info.dot.arg2 = $3;
			  }

                        $$ = dot;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        ;

table_column_list
	: table_column_list ',' table_column
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| table_column
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_sp_in_out
	: opt_in_out
		{{
			$$ = $1;
		}}
	| IN_ OUT_
		{{
			$$ = PT_INPUTOUTPUT;
		}}
	;

opt_sp_default_value
        : /* empty */
		{{
			$$ = NULL;
		}}
	| DEFAULT
          expression_
		{{
                        PT_NODE *node = pt_make_data_default_expr_node (this_parser, $2);
                        PARSER_SAVE_ERR_CONTEXT (node, @2.buffer_pos)
			$$ = node;
		}}
	| VAR_ASSIGN
          expression_
		{{
                        PT_NODE *node = pt_make_data_default_expr_node (this_parser, $2);
                        PARSER_SAVE_ERR_CONTEXT (node, @2.buffer_pos)
			$$ = node;
		}}

esql_query_stmt
	: 	{ parser_select_level++; }
	  csql_query_select_has_no_with_clause
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_select_level--;
		}}
	;

csql_query
	:
		{{
			parser_save_and_set_cannot_cache (false);
			parser_save_and_set_ic (0);
			parser_save_and_set_gc (0);
			parser_save_and_set_oc (0);
			parser_save_and_set_wjc (0);
			parser_save_and_set_sysc (0);
			parser_save_and_set_prc (0);
			parser_save_and_set_cbrc (0);
			parser_save_and_set_serc (1);
			parser_save_and_set_sqc (1);
			parser_save_and_set_pseudoc (1);
		}}
	  select_expression_opt_with
		{{
			PT_NODE *node = $2;
			parser_push_orderby_node (node);
		}}
	  opt_orderby_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();

			if (node && parser_cannot_cache)
			  {
			    node->info.query.flag.reexecute = 1;
			    node->info.query.flag.do_cache = 0;
			    node->info.query.flag.do_not_cache = 1;
			  }

			parser_restore_cannot_cache ();
			parser_restore_ic ();
			parser_restore_gc ();
			parser_restore_oc ();
			parser_restore_wjc ();
			parser_restore_sysc ();
			parser_restore_prc ();
			parser_restore_cbrc ();
			parser_restore_serc ();
			parser_restore_sqc ();
			parser_restore_pseudoc ();

			if (parser_subquery_check == 0)
			    PT_ERRORmf(this_parser, pt_top(this_parser),
				MSGCAT_SET_PARSER_SEMANTIC,
				MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "Subquery");

			if (node)
			  {
			    /* handle ORDER BY NULL */
			    PT_NODE *order = node->info.query.order_by;
			    if (order && order->info.sort_spec.expr
				&& order->info.sort_spec.expr->node_type == PT_VALUE
				&& order->info.sort_spec.expr->type_enum == PT_TYPE_NULL)
			      {
				if (!node->info.query.q.select.group_by)
				  {
				    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_ORDERBYNULL_REQUIRES_GROUPBY);
				  }
				else
				  {
				    parser_free_tree (this_parser, node->info.query.order_by);
				    node->info.query.order_by = NULL;
				  }
			      }
			  }

			parser_push_orderby_node (node);
		}}
	opt_select_limit_clause
	opt_for_update_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

csql_query_select_has_no_with_clause
	:
		{{
			parser_save_and_set_cannot_cache (false);
			parser_save_and_set_ic (0);
			parser_save_and_set_gc (0);
			parser_save_and_set_oc (0);
			parser_save_and_set_wjc (0);
			parser_save_and_set_sysc (0);
			parser_save_and_set_prc (0);
			parser_save_and_set_cbrc (0);
			parser_save_and_set_serc (1);
			parser_save_and_set_sqc (1);
			parser_save_and_set_pseudoc (1);
		}}
	  select_expression
		{{
			PT_NODE *node = $2;
			parser_push_orderby_node (node);
		}}
	  opt_orderby_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();

			if (node && parser_cannot_cache)
			  {
			    node->info.query.flag.reexecute = 1;
			    node->info.query.flag.do_cache = 0;
			    node->info.query.flag.do_not_cache = 1;
			  }

			parser_restore_cannot_cache ();
			parser_restore_ic ();
			parser_restore_gc ();
			parser_restore_oc ();
			parser_restore_wjc ();
			parser_restore_sysc ();
			parser_restore_prc ();
			parser_restore_cbrc ();
			parser_restore_serc ();
			parser_restore_sqc ();
			parser_restore_pseudoc ();

			if (parser_subquery_check == 0)
			    PT_ERRORmf(this_parser, pt_top(this_parser),
				MSGCAT_SET_PARSER_SEMANTIC,
				MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "Subquery");

			if (node)
			  {
			    /* handle ORDER BY NULL */
			    PT_NODE *order = node->info.query.order_by;
			    if (order && order->info.sort_spec.expr
				&& order->info.sort_spec.expr->node_type == PT_VALUE
				&& order->info.sort_spec.expr->type_enum == PT_TYPE_NULL)
			      {
				if (!node->info.query.q.select.group_by)
				  {
				    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_ORDERBYNULL_REQUIRES_GROUPBY);
				  }
				else
				  {
				    parser_free_tree (this_parser, node->info.query.order_by);
				    node->info.query.order_by = NULL;
				  }
			      }
			  }

			parser_push_orderby_node (node);
		}}
	opt_select_limit_clause
	opt_for_update_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

csql_query_without_subquery_and_with_clause
	:
		{{
			parser_save_and_set_cannot_cache (false);
			parser_save_and_set_ic (0);
			parser_save_and_set_gc (0);
			parser_save_and_set_oc (0);
			parser_save_and_set_wjc (0);
			parser_save_and_set_sysc (0);
			parser_save_and_set_prc (0);
			parser_save_and_set_cbrc (0);
			parser_save_and_set_serc (1);
			parser_save_and_set_sqc (1);
			parser_save_and_set_pseudoc (1);
		}}
	  select_expression_without_subquery
		{{
			PT_NODE *node = $2;
			parser_push_orderby_node (node);
		}}
	  opt_orderby_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();

			if (node && parser_cannot_cache)
			  {
			    node->info.query.flag.reexecute = 1;
			    node->info.query.flag.do_cache = 0;
			    node->info.query.flag.do_not_cache = 1;
			  }

			parser_restore_cannot_cache ();
			parser_restore_ic ();
			parser_restore_gc ();
			parser_restore_oc ();
			parser_restore_wjc ();
			parser_restore_sysc ();
			parser_restore_prc ();
			parser_restore_cbrc ();
			parser_restore_serc ();
			parser_restore_sqc ();
			parser_restore_pseudoc ();

			if (parser_subquery_check == 0)
			    PT_ERRORmf(this_parser, pt_top(this_parser),
				MSGCAT_SET_PARSER_SEMANTIC,
				MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "Subquery");

			if (node)
			  {
			    /* handle ORDER BY NULL */
			    PT_NODE *order = node->info.query.order_by;
			    if (order && order->info.sort_spec.expr
				&& order->info.sort_spec.expr->node_type == PT_VALUE
				&& order->info.sort_spec.expr->type_enum == PT_TYPE_NULL)
			      {
				if (!node->info.query.q.select.group_by)
				  {
				    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_ORDERBYNULL_REQUIRES_GROUPBY);
				  }
				else
				  {
				    parser_free_tree (this_parser, node->info.query.order_by);
				    node->info.query.order_by = NULL;
				  }
			      }
			  }

			parser_push_orderby_node (node);
		}}
	opt_select_limit_clause
	opt_for_update_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

csql_query_without_values_query_no_with_clause
	:
		{{
			parser_save_and_set_cannot_cache (false);
			parser_save_and_set_ic (0);
			parser_save_and_set_gc (0);
			parser_save_and_set_oc (0);
			parser_save_and_set_wjc (0);
			parser_save_and_set_sysc (0);
			parser_save_and_set_prc (0);
			parser_save_and_set_cbrc (0);
			parser_save_and_set_serc (1);
			parser_save_and_set_sqc (1);
			parser_save_and_set_pseudoc (1);
		}}
	  select_expression_without_values_query_no_with_clause
		{{
			PT_NODE *node = $2;
			parser_push_orderby_node (node);
		}}
	  opt_orderby_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();

			if (node && parser_cannot_cache)
			  {
			    node->info.query.flag.reexecute = 1;
			    node->info.query.flag.do_cache = 0;
			    node->info.query.flag.do_not_cache = 1;
			  }

			parser_restore_cannot_cache ();
			parser_restore_ic ();
			parser_restore_gc ();
			parser_restore_oc ();
			parser_restore_wjc ();
			parser_restore_sysc ();
			parser_restore_prc ();
			parser_restore_cbrc ();
			parser_restore_serc ();
			parser_restore_sqc ();
			parser_restore_pseudoc ();

			if (parser_subquery_check == 0)
			    PT_ERRORmf(this_parser, pt_top(this_parser),
				MSGCAT_SET_PARSER_SEMANTIC,
				MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "Subquery");

			if (node)
			  {
			    /* handle ORDER BY NULL */
			    PT_NODE *order = node->info.query.order_by;
			    if (order && order->info.sort_spec.expr
				&& order->info.sort_spec.expr->node_type == PT_VALUE
				&& order->info.sort_spec.expr->type_enum == PT_TYPE_NULL)
			      {
				if (!node->info.query.q.select.group_by)
				  {
				    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_ORDERBYNULL_REQUIRES_GROUPBY);
				  }
				else
				  {
				    parser_free_tree (this_parser, node->info.query.order_by);
				    node->info.query.order_by = NULL;
				  }
			      }
			  }

			parser_push_orderby_node (node);
		}}
	  opt_select_limit_clause
	  opt_for_update_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

csql_query_without_values_and_single_subquery
	:
		{{
			parser_save_and_set_cannot_cache (false);
			parser_save_and_set_ic (0);
			parser_save_and_set_gc (0);
			parser_save_and_set_oc (0);
			parser_save_and_set_wjc (0);
			parser_save_and_set_sysc (0);
			parser_save_and_set_prc (0);
			parser_save_and_set_cbrc (0);
			parser_save_and_set_serc (1);
			parser_save_and_set_sqc (1);
			parser_save_and_set_pseudoc (1);
		}}
	  select_expression_without_values_and_single_subquery
		{{
			PT_NODE *node = $2;
			parser_push_orderby_node (node);
		}}
	  opt_orderby_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();

			if (node && parser_cannot_cache)
			  {
			    node->info.query.flag.reexecute = 1;
			    node->info.query.flag.do_cache = 0;
			    node->info.query.flag.do_not_cache = 1;
			  }

			parser_restore_cannot_cache ();
			parser_restore_ic ();
			parser_restore_gc ();
			parser_restore_oc ();
			parser_restore_wjc ();
			parser_restore_sysc ();
			parser_restore_prc ();
			parser_restore_cbrc ();
			parser_restore_serc ();
			parser_restore_sqc ();
			parser_restore_pseudoc ();

			if (parser_subquery_check == 0)
			    PT_ERRORmf (this_parser, pt_top(this_parser), MSGCAT_SET_PARSER_SEMANTIC,
				        MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "Subquery");

			if (node)
			  {
			    /* handle ORDER BY NULL */
			    PT_NODE *order = node->info.query.order_by;
			    if (order && order->info.sort_spec.expr
				&& order->info.sort_spec.expr->node_type == PT_VALUE
				&& order->info.sort_spec.expr->type_enum == PT_TYPE_NULL)
			      {
				if (!node->info.query.q.select.group_by)
				  {
				    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_ORDERBYNULL_REQUIRES_GROUPBY);
				  }
				else
				  {
				    parser_free_tree (this_parser, node->info.query.order_by);
				    node->info.query.order_by = NULL;
				  }
			      }
			  }

			parser_push_orderby_node (node);
		}}
	  opt_select_limit_clause
	  opt_for_update_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


select_expression_opt_with
	: opt_with_clause
	  select_expression
		{{
			PT_NODE *with_clause = $1;
			PT_NODE *stmt = $2;
			if (stmt && with_clause)
			  {
			    stmt->info.query.with = with_clause;
			  }

			$$ = stmt;
		}}
	;

select_expression_without_subquery
	: select_expression_without_subquery
		{{
        		PT_NODE *node = $1;
			parser_push_orderby_node (node);
	        }}

	  opt_orderby_clause
	        {{
			PT_NODE *node = parser_pop_orderby_node ();

			if (node && parser_cannot_cache)
			  {
			    node->info.query.flag.reexecute = 1;
			    node->info.query.flag.do_cache = 0;
			    node->info.query.flag.do_not_cache = 1;
			  }


			if (parser_subquery_check == 0)
			  PT_ERRORmf (this_parser, pt_top(this_parser), MSGCAT_SET_PARSER_SEMANTIC,
				      MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "Subquery");

			if (node)
			  {
			    PT_NODE *order = node->info.query.order_by;
			    if (order && order->info.sort_spec.expr
				&& order->info.sort_spec.expr->node_type == PT_VALUE
				&& order->info.sort_spec.expr->type_enum == PT_TYPE_NULL)
			      {
				if (!node->info.query.q.select.group_by)
				  {
				    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_ORDERBYNULL_REQUIRES_GROUPBY);
				  }
				else
				  {
				    parser_free_tree (this_parser, node->info.query.order_by);
				    node->info.query.order_by = NULL;
				  }
			     }
			  }

			parser_push_orderby_node (node);
		}}

          opt_select_limit_clause
          opt_for_update_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();
			$<node>$ = node;
			PARSER_SAVE_ERR_CONTEXT ($<node>$, @$.buffer_pos)
                }}

          table_op select_or_values_query
                {{
			PT_NODE *stmt = $8;
			PT_NODE *arg1 = $1;

			if (stmt)
			  {
			    stmt->info.query.id = (UINTPTR) stmt;
			    stmt->info.query.q.union_.arg1 = $1;
			    stmt->info.query.q.union_.arg2 = $9;
			    pt_set_set_op_depth (this_parser, stmt);
                            stmt->flag.recompile = $1->flag.recompile | $9->flag.recompile;
                            stmt->flag.is_click_counter = $1->flag.is_click_counter | $9->flag.is_click_counter;

			    if (arg1 != NULL
			        && arg1->info.query.is_subquery != PT_IS_SUBQUERY
			        && arg1->info.query.order_by != NULL)
			      {
			        PT_ERRORm (this_parser, stmt,
			               MSGCAT_SET_PARSER_SYNTAX,
			               MSGCAT_SYNTAX_INVALID_UNION_ORDERBY);
			      }
			  }


			$$ = stmt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| select_or_values_query
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

select_expression
	: select_expression
		{{
			PT_NODE *node = $1;
			parser_push_orderby_node (node);
		}}
	  opt_orderby_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();

			if (node && parser_cannot_cache)
			  {
			    node->info.query.flag.reexecute = 1;
			    node->info.query.flag.do_cache = 0;
			    node->info.query.flag.do_not_cache = 1;
			  }


			if (parser_subquery_check == 0)
			  PT_ERRORmf (this_parser, pt_top(this_parser), MSGCAT_SET_PARSER_SEMANTIC,
				      MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "Subquery");

			if (node)
			  {

			    PT_NODE *order = node->info.query.order_by;
			    if (order && order->info.sort_spec.expr
				&& order->info.sort_spec.expr->node_type == PT_VALUE
				&& order->info.sort_spec.expr->type_enum == PT_TYPE_NULL)
			      {
				if (!node->info.query.q.select.group_by)
				  {
				    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_ORDERBYNULL_REQUIRES_GROUPBY);
				  }
				else
				  {
				    parser_free_tree (this_parser, node->info.query.order_by);
				    node->info.query.order_by = NULL;
				  }
			      }
			  }

			parser_push_orderby_node (node);
		}}
	  opt_select_limit_clause
	  opt_for_update_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();
			$<node>$ = node;
			PARSER_SAVE_ERR_CONTEXT ($<node>$, @$.buffer_pos)
		}}
	  table_op select_or_subquery
		{{
			PT_NODE *stmt = $8;
			PT_NODE *arg1 = $1;

			if (stmt)
			  {
			    stmt->info.query.id = (UINTPTR) stmt;
			    stmt->info.query.q.union_.arg1 = $1;
			    stmt->info.query.q.union_.arg2 = $9;
			    pt_set_set_op_depth (this_parser, stmt);
                            stmt->flag.recompile = $1->flag.recompile | $9->flag.recompile;
                            stmt->flag.is_click_counter = $1->flag.is_click_counter | $9->flag.is_click_counter;

			    if (arg1 != NULL
			        && arg1->info.query.is_subquery != PT_IS_SUBQUERY
			        && arg1->info.query.order_by != NULL)
			      {
			        PT_ERRORm (this_parser, stmt, MSGCAT_SET_PARSER_SYNTAX,
			                   MSGCAT_SYNTAX_INVALID_UNION_ORDERBY);
			      }
			  }


			$$ = stmt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| select_or_subquery
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

select_expression_without_values_query_no_with_clause
	: select_expression_without_values_query_no_with_clause
		{{
			PT_NODE *node = $1;
			parser_push_orderby_node (node);
		}}
	  opt_orderby_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();

			if (node && parser_cannot_cache)
			  {
			    node->info.query.flag.reexecute = 1;
			    node->info.query.flag.do_cache = 0;
			    node->info.query.flag.do_not_cache = 1;
			  }

			if (parser_subquery_check == 0)
			  PT_ERRORmf (this_parser, pt_top(this_parser), MSGCAT_SET_PARSER_SEMANTIC,
				      MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "Subquery");

			if (node)
			  {

			    PT_NODE *order = node->info.query.order_by;
			    if (order && order->info.sort_spec.expr
				&& order->info.sort_spec.expr->node_type == PT_VALUE
				&& order->info.sort_spec.expr->type_enum == PT_TYPE_NULL)
			      {
				if (!node->info.query.q.select.group_by)
				  {
				    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_ORDERBYNULL_REQUIRES_GROUPBY);
				  }
				else
				  {
				    parser_free_tree (this_parser, node->info.query.order_by);
				    node->info.query.order_by = NULL;
				  }
			      }
			  }

			parser_push_orderby_node (node);
		}}
	  opt_select_limit_clause
	  opt_for_update_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();
			$<node>$ = node;
			PARSER_SAVE_ERR_CONTEXT ($<node>$, @$.buffer_pos)
		}}
	  table_op select_or_subquery_without_values_query_no_with_clause
		{{
			PT_NODE *stmt = $8;
			PT_NODE *arg1 = $1;

			if (stmt)
			  {
			    stmt->info.query.id = (UINTPTR) stmt;
			    stmt->info.query.q.union_.arg1 = $1;
			    stmt->info.query.q.union_.arg2 = $9;
			    pt_set_set_op_depth (this_parser, stmt);
                            stmt->flag.recompile = $1->flag.recompile | $9->flag.recompile;
                            stmt->flag.is_click_counter = $1->flag.is_click_counter | $9->flag.is_click_counter;

			    if (arg1 != NULL
			        && arg1->info.query.is_subquery != PT_IS_SUBQUERY
			        && arg1->info.query.order_by != NULL)
			      {
			        PT_ERRORm (this_parser, stmt, MSGCAT_SET_PARSER_SYNTAX,
			                   MSGCAT_SYNTAX_INVALID_UNION_ORDERBY);
			      }
			  }


			$$ = stmt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| select_or_subquery_without_values_query_no_with_clause
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

select_expression_without_values_and_single_subquery
	: select_expression_without_values_query_no_with_clause
		{{
			PT_NODE *node = $1;
			parser_push_orderby_node (node);
		}}
	  opt_orderby_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();

			if (node && parser_cannot_cache)
			  {
			    node->info.query.flag.reexecute = 1;
			    node->info.query.flag.do_cache = 0;
			    node->info.query.flag.do_not_cache = 1;
			  }


			if (parser_subquery_check == 0)
			  PT_ERRORmf (this_parser, pt_top(this_parser), MSGCAT_SET_PARSER_SEMANTIC,
				      MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "Subquery");

			if (node)
			  {

			    PT_NODE *order = node->info.query.order_by;
			    if (order && order->info.sort_spec.expr
				&& order->info.sort_spec.expr->node_type == PT_VALUE
				&& order->info.sort_spec.expr->type_enum == PT_TYPE_NULL)
			      {
				if (!node->info.query.q.select.group_by)
				  {
				    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_ORDERBYNULL_REQUIRES_GROUPBY);
				  }
				else
				  {
				    parser_free_tree (this_parser, node->info.query.order_by);
				    node->info.query.order_by = NULL;
				  }
			      }
			  }

			parser_push_orderby_node (node);
		}}
	  opt_select_limit_clause
	  opt_for_update_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();
			$<node>$ = node;
			PARSER_SAVE_ERR_CONTEXT ($<node>$, @$.buffer_pos)
		}}
	  table_op select_or_subquery_without_values_query_no_with_clause
		{{
			PT_NODE *stmt = $8;
			PT_NODE *arg1 = $1;

			if (stmt)
			  {
			     stmt->info.query.id = (UINTPTR) stmt;
			     stmt->info.query.q.union_.arg1 = $1;
			     stmt->info.query.q.union_.arg2 = $9;
			     pt_set_set_op_depth (this_parser, stmt);
                             stmt->flag.recompile = $1->flag.recompile | $9->flag.recompile;
                             stmt->flag.is_click_counter = $1->flag.is_click_counter | $9->flag.is_click_counter;

			     if (arg1 != NULL
				 && arg1->info.query.is_subquery != PT_IS_SUBQUERY
				 && arg1->info.query.order_by != NULL)
			       {
				 PT_ERRORm (this_parser, stmt, MSGCAT_SET_PARSER_SYNTAX,
					    MSGCAT_SYNTAX_INVALID_UNION_ORDERBY);
			       }
			  }


			$$ = stmt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| select_or_nested_values_query
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

table_op
	: Union all_distinct
		{{
			PT_MISC_TYPE isAll = $2;
			PT_NODE *node = parser_new_node (this_parser, PT_UNION);
			if (node)
			  {
			    if (isAll == PT_EMPTY)
			      isAll = PT_DISTINCT;
			    node->info.query.all_distinct = isAll;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DIFFERENCE_ all_distinct
		{{
			PT_MISC_TYPE isAll = $2;
			PT_NODE *node = parser_new_node (this_parser, PT_DIFFERENCE);
			if (node)
			  {
			    if (isAll == PT_EMPTY)
			      isAll = PT_DISTINCT;
			    node->info.query.all_distinct = isAll;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| EXCEPT all_distinct
		{{
			PT_MISC_TYPE isAll = $2;
			PT_NODE *node = parser_new_node (this_parser, PT_DIFFERENCE);
			if (node)
			  {
			    if (isAll == PT_EMPTY)
			      isAll = PT_DISTINCT;
			    node->info.query.all_distinct = isAll;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| INTERSECTION all_distinct
		{{
			PT_MISC_TYPE isAll = $2;
			PT_NODE *node = parser_new_node (this_parser, PT_INTERSECTION);
			if (node)
			  {
			    if (isAll == PT_EMPTY)
			      isAll = PT_DISTINCT;
			    node->info.query.all_distinct = isAll;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| INTERSECT all_distinct
		{{
			PT_MISC_TYPE isAll = $2;
			PT_NODE *node = parser_new_node (this_parser, PT_INTERSECTION);
			if (node)
			  {
			    if (isAll == PT_EMPTY)
			      isAll = PT_DISTINCT;
			    node->info.query.all_distinct = isAll;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

select_or_subquery
	: select_stmt
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| subquery
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| values_query
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

select_or_values_query
	: values_query
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| select_stmt
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

select_or_subquery_without_values_query_no_with_clause
	: select_stmt
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| subquery_without_subquery_and_with_clause
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

select_or_nested_values_query
	: select_stmt
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '(' values_query ')'
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

values_query
	: of_value_values
		{{
			PT_NODE *node;
			parser_save_found_Oracle_outer ();
			if (parser_select_level >= 0)
			  parser_select_level++;
			parser_hidden_incr_list = NULL;

			node = parser_new_node (this_parser, PT_SELECT);

			if (node)
			  {
			    PT_SET_VALUE_QUERY(node); /* generated by "values" */
			    node->info.query.q.select.flavor = PT_USER_SELECT;
			    node->info.query.q.select.hint = PT_HINT_NONE;
			  }

			  parser_push_select_stmt_node (node);
			  parser_push_hint_node (node);
		}}
		values_expression
			{{
				/* $3 node of type PT_NODE_LIST */
				PT_NODE *n;
				PT_NODE *node = parser_pop_select_stmt_node ();
				parser_found_Oracle_outer = false;
				parser_pop_hint_node ();

				if (node)
				  {
				    n = $3;
				    node->info.query.q.select.list = n;
				    node->info.query.into_list = NULL;
				    node->info.query.id = (UINTPTR)node;
				    node->info.query.all_distinct = PT_ALL;
				  }

				/* We don't want to allow subqueries for VALUES query */
				if (PT_IS_VALUE_QUERY (node))
				  {
				    PT_NODE *node_list, *attrs;

				    for (node_list = node->info.query.q.select.list; node_list;
					 node_list = node_list->next)
				      {
					/* node_list->node_type should be PT_NODE_LIST */
					for (attrs = node_list->info.node_list.list; attrs; attrs = attrs->next)
					  {
					    if (PT_IS_QUERY (attrs))
					      {
						PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
							    MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "Subquery");
						break;
					      }
					  }
				      }
				  }

				parser_restore_found_Oracle_outer ();
				if (parser_select_level >= 0)
				  parser_select_level--;

				$$ = node;
			}}
	;

values_expression
	: values_expression ',' values_expr_item
		{{
			PT_NODE *node1 = $1;
			PT_NODE *node2 = $3;
			parser_make_link (node1, node2);

			$$ = node1;
		}}
	| values_expr_item
		{{
			$$ = $1;
		}}
	;

values_expr_item
	: '(' alias_enabled_expression_list_top ')'
		{{
			PT_NODE *node_value = $2;
			PT_NODE *node_tmp = $2;
			PT_NODE *node = NULL;

			while (node_tmp)
			  {
			    PT_SET_VALUE_QUERY(node_tmp);
			    node_tmp = node_tmp->next;
			  }

			node = pt_node_list(this_parser, PT_IS_VALUE, node_value);
			PT_SET_VALUE_QUERY(node);

			$$ = node;
		}}
	;

select_stmt
	:
	SELECT			/* $1 */
		{{
				/* $2 */
			PT_NODE *node;
			parser_save_found_Oracle_outer ();
			if (parser_select_level >= 0)
			  parser_select_level++;
			parser_hidden_incr_list = NULL;

			node = parser_new_node (this_parser, PT_SELECT);

			if (node)
			  {
			    node->info.query.q.select.flavor = PT_USER_SELECT;
			    node->info.query.q.select.hint = PT_HINT_NONE;
			  }

			parser_push_select_stmt_node (node);
			parser_push_hint_node (node);
		}}
	opt_hint_list 		/* $3 */
	all_distinct            /* $4 */
	select_list 		/* $5 */
	opt_select_param_list	/* $6 */
		{{
				/* $7 */
			PT_MISC_TYPE isAll = $4;
			PT_NODE *node = parser_top_select_stmt_node ();
			if (node)
			  {
			    if (isAll == PT_EMPTY)
			      isAll = PT_ALL;
			    node->info.query.all_distinct = isAll;
			    node->info.query.q.select.list = $5;
			    node->info.query.into_list = $6;
			    if ($6 != NULL && this_parser->flag.is_parsing_static_sql)
			      {
				/* the INTO clause is removed from the text of a static SQL */
				pt_record_static_sql_range (this_parser, PT_SS_RANGE_INTO, node, @6.buffer_pos_start,
							    @6.buffer_pos, -1);
			      }
			    if (parser_hidden_incr_list)
			      {
				(void) parser_append_node (parser_hidden_incr_list,
							   node->info.query.q.select.list);
				parser_hidden_incr_list = NULL;
			      }
			  }
		}}
	opt_from_clause  	/* $8 */
		{{
			$$ = $8;
		}}
	;

opt_with_clause
	: /* empty */
		{{
			$$ = NULL;
		}}
	| WITH            /* $1 */
	  opt_recursive   /* $2 */
	  cte_definition_list   /* $3 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_WITH_CLAUSE);
			if (node)
			  {
			    PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)
			    node->info.with_clause.recursive = $2;
			    if ($3)
			      {
			        node->info.with_clause.cte_definition_list = $3;
			      }
			  }

			$$ = node;
		}}
	;

opt_recursive
	: /* empty */
		{{
			$$ = 0;
		}}
	| RECURSIVE
		{{
			$$ = 1;
		}}
	;

cte_definition_list
	: cte_definition_list ',' cte_definition
		{{
			$$ = parser_make_link($1, $3);
			PARSER_SAVE_ERR_CONTEXT($$, @$.buffer_pos)
		}}
	| cte_definition
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT($$, @$.buffer_pos)
		}}
  	;

cte_definition
	: identifier   /* $1 */
	opt_bracketed_identifier_list  /* $2 */
	AS               /* $3 */
	cte_query_list	/* $4 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_CTE);
			if (node)
			  {
			    PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)
			    node->info.cte.name = $1;
			    if ($2)
			      {
			        node->info.cte.as_attr_list = $2;
			      }
			    node->info.cte.non_recursive_part = $4;
			    node->info.cte.recursive_part = NULL;
			  }

			$$ = node;
		}}
  	;

cte_query_list
	: cte_query_list
	table_op
	select_or_subquery
		{{
			PT_NODE *stmt = $2;
			PT_NODE *arg1 = $1, *arg2 = $3;
			if (stmt)
			  {
			    stmt->info.query.id = (UINTPTR) stmt;
			    stmt->info.query.q.union_.arg1 = arg1;
		            stmt->info.query.q.union_.arg2 = arg2;
		            pt_set_set_op_depth (this_parser, stmt);
                            stmt->flag.recompile = arg1->flag.recompile | arg2->flag.recompile;
                            stmt->flag.is_click_counter = arg1->flag.is_click_counter | arg2->flag.is_click_counter;
			  }

			$$ = stmt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| select_or_subquery
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT($$, @$.buffer_pos);
		}}
	;

opt_from_clause
	: /* empty */
		{{
			PT_NODE *n;
			PT_NODE *node = parser_pop_select_stmt_node ();
			parser_found_Oracle_outer = false;
			parser_pop_hint_node ();

			if (node)
			  {
			    PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)
			    n = node->info.query.q.select.list;
			    if (n && n->type_enum == PT_TYPE_STAR)
			      {
				/* "select *" is not valid, raise an error */
				PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					   MSGCAT_SEMANTIC_NO_TABLES_USED);
			      }

			    node->info.query.id = (UINTPTR) node;
			    node->info.query.all_distinct = PT_ALL;
			  }

			if (parser_hidden_incr_list)
			  {
			    /* if not handle hidden expressions, raise an error */
			    PT_ERRORf (this_parser, node,
				       "%s can be used at select or with increment clause only.",
				       pt_short_print (this_parser, parser_hidden_incr_list));
			  }

			parser_restore_found_Oracle_outer ();	/* restore */
			if (parser_select_level >= 0)
			  parser_select_level--;

			$$ = node;
		}}
	| FROM				/* $1 */
	  extended_table_spec_list	/* $2 */
		{{			/* $3 */

			parser_found_Oracle_outer = false;
		}}
	  opt_where_clause		/* $4 */
	  opt_startwith_connectby_clause/* $5 */
	  opt_groupby_clause		/* $6 */
	  opt_with_rollup		/* $7 */
	  opt_having_clause 		/* $8 */
	  opt_using_index_clause	/* $9 */
	  opt_with_increment_clause	/* $10 */
		{{
			PT_NODE *n;
			bool is_dummy_select;
			PT_NODE *node = parser_pop_select_stmt_node ();
			int with_rollup = $7;
			parser_pop_hint_node ();

			is_dummy_select = false;

			if (node)
			  {
			    PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)
			    n = node->info.query.q.select.list;
			    if (n && n->next == NULL && n->node_type == PT_VALUE
			        && n->type_enum == PT_TYPE_STAR)
			      {
				/* select * from ... */
				is_dummy_select = true;	/* Here, guess as TRUE */
			      }
			    else if (n && n->next == NULL && n->node_type == PT_NAME
				     && n->type_enum == PT_TYPE_STAR)
			      {
				/* select A.* from */
				is_dummy_select = true;	/* Here, guess as TRUE */
			      }
			    else
			      {
				is_dummy_select = false;	/* not dummy */
			      }

			    if (node->info.query.into_list)
			      {
				is_dummy_select = false;	/* not dummy */
			      }

			    node->info.query.q.select.from = n = CONTAINER_AT_0 ($2);
			    if (n && n->next)
			      is_dummy_select = false;	/* not dummy */
			    if (TO_NUMBER (CONTAINER_AT_1 ($2)) == 1)
			      {
				PT_SELECT_INFO_SET_FLAG (node, PT_SELECT_INFO_ANSI_JOIN);
			      }

			    node->info.query.q.select.where = n = $4;
			    if (n)
			      is_dummy_select = false;	/* not dummy */
			    if (parser_found_Oracle_outer == true)
			      PT_SELECT_INFO_SET_FLAG (node, PT_SELECT_INFO_ORACLE_OUTER);

			    node->info.query.q.select.start_with = n = CONTAINER_AT_0 ($5);
			    if (n)
			      is_dummy_select = false;	/* not dummy */

			    node->info.query.q.select.connect_by = n = CONTAINER_AT_1 ($5);
			    if (n)
			      is_dummy_select = false;	/* not dummy */

			    node->info.query.q.select.group_by = n = $6;
			    if (n)
			      is_dummy_select = false;	/* not dummy */

			    if (with_rollup)
			      {
				if (!node->info.query.q.select.group_by)
				  {
				    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_WITHROLLUP_REQUIRES_GROUPBY);
				  }
				else
				  {
				    node->info.query.q.select.group_by->flag.with_rollup = 1;
				  }
			      }

			    node->info.query.q.select.having = n = $8;
			    if (n)
			      is_dummy_select = false;	/* not dummy */

			    node->info.query.q.select.using_index =
			      (node->info.query.q.select.using_index ?
			       parser_make_link (node->info.query.q.select.using_index, $9) : $9);

			    if ($10 != NULL && parser_select_level != 1)
			      {
				PT_ERRORf (this_parser, $10, "%s can be used at top select statement only.",
					   ($10->info.expr.op == PT_DECR) ? "WITH DECREMENT FOR" : "WITH INCREMENT FOR");
			      }
			    node->info.query.q.select.with_increment = $10;
			    node->info.query.id = (UINTPTR) node;

			    if (node->info.query.all_distinct != PT_ALL)
			      is_dummy_select = false;	/* not dummy */
			  }

			if (is_dummy_select == true)
			  {
			    /* mark as dummy */
			    PT_SELECT_INFO_SET_FLAG (node, PT_SELECT_INFO_DUMMY);
			  }

			if (parser_hidden_incr_list)
			  {
			    /* if not handle hidden expressions, raise an error */
			    PT_ERRORf (this_parser, node,
				       "%s can be used at select or with increment clause only.",
				       pt_short_print (this_parser, parser_hidden_incr_list));
			  }

			parser_restore_found_Oracle_outer ();	/* restore */
			if (parser_select_level >= 0)
			  parser_select_level--;

			$$ = node;
		}}
	;

opt_select_param_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| INTO to_param_list
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TO to_param_list
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_hint_list
	: /* empty */
		{ }
	| hint_list
		{ }
	;

hint_list
	: hint_list SQL_HINT
		{{
			PT_NODE *node = parser_top_hint_node ();
			char *hint_comment = $2;
			(void) pt_get_hint (hint_comment, pt_hint_table (), node);
		}}
	| SQL_HINT
		{{
			PT_NODE *node = parser_top_hint_node ();
			char *hint_comment = $1;
			(void) pt_get_hint (hint_comment, pt_hint_table (), node);
		}}
	;

all_distinct
	: /* empty */
		{{
			$$ = PT_EMPTY;
		}}
	| ALL
		{{
			$$ = PT_ALL;
		}}
	| DISTINCT
		{{
			$$ = PT_DISTINCT;
		}}
	| UNIQUE
		{{
			$$ = PT_DISTINCT;
		}}
	;

select_list
	: '*'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->type_enum = PT_TYPE_STAR;
			    node->buffer_pos_start = @1.buffer_pos_start;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}

	| '*' ',' alias_enabled_expression_list_top
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->type_enum = PT_TYPE_STAR;
			    node->buffer_pos_start = @1.buffer_pos_start;
			  }

			/* "*" itself (see pt_record_static_sql_star ()) */
			PARSER_SAVE_ERR_CONTEXT (node, @1.buffer_pos)
			$$ = parser_make_link (node, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}

	| alias_enabled_expression_list_top
		{{
			 $$ = $1;
			 PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

alias_enabled_expression_list_top
	:
		{{
			parser_save_and_set_ic (2);
			parser_save_and_set_gc (2);
			parser_save_and_set_oc (2);
			parser_save_and_set_sysc (1);
			parser_save_and_set_prc (1);
			parser_save_and_set_cbrc (1);
		}}
	  alias_enabled_expression_list
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_restore_ic ();
			parser_restore_gc ();
			parser_restore_oc ();
			parser_restore_sysc ();
			parser_restore_prc ();
			parser_restore_cbrc ();
		}}
	;

alias_enabled_expression_list
	: alias_enabled_expression_list  ',' alias_enabled_expression_
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| alias_enabled_expression_
		{{
			PT_NODE *node = $1;
			if (node != NULL)
			  {
			    node->flag.is_alias_enabled_expr = 1;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

alias_enabled_expression_
	: normal_expression opt_as_identifier %dprec 2
		{{
			PT_NODE *subq, *id;
			PT_NODE *node = $1;
			if (node->node_type == PT_VALUE && node->type_enum == PT_TYPE_EXPR_SET)
			  {
			    node->type_enum = PT_TYPE_SEQUENCE;	/* for print out */
			    PT_ERRORf (this_parser, node,
				       "check syntax at %s, illegal parentheses set expression.",
				       pt_short_print (this_parser, node));
			  }
			else if (PT_IS_QUERY_NODE_TYPE (node->node_type))
			  {
			    /* mark as single tuple query */
			    node->info.query.flag.single_tuple = 1;

			    if ((subq = pt_get_subquery_list (node)) && subq->next)
			      {
				/* illegal multi-column subquery */
				PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					   MSGCAT_SEMANTIC_NOT_SINGLE_COL);
			      }
			  }


			id = $2;
			if (id && id->node_type == PT_NAME)
			  {
			    if (node->type_enum == PT_TYPE_STAR)
			      {
				PT_ERROR (this_parser, id,
					  "please check syntax after '*', expecting ',' or FROM in select statement.");
			      }
			    else
			      {
				node->alias_print = pt_makename (id->info.name.original);
				parser_free_node (this_parser, id);
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| predicate_expression opt_as_identifier %dprec 1
		{{
			PT_NODE *id;
			PT_NODE *node = $1;

			id = $2;
			if (id && id->node_type == PT_NAME)
			  {
			    node->alias_print = pt_makename (id->info.name.original);
			    parser_free_node (this_parser, id);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

expression_list
	: expression_queue
		{{
			$$ = CONTAINER_AT_0($1);
		}}
	;

expression_queue
	: expression_queue  ',' expression_
		{{
			container_2 new_q;

			PT_NODE* q_head = CONTAINER_AT_0($1);
			PT_NODE* q_tail = CONTAINER_AT_1($1);
			q_tail->next = $3;

			SET_CONTAINER_2(new_q, q_head, $3);
			$$ = new_q;
			PARSER_SAVE_ERR_CONTEXT (q_head, @$.buffer_pos)
		}}
	| expression_
		{{
			container_2 new_q;

			SET_CONTAINER_2(new_q, $1, $1);
			$$ = new_q;
			PARSER_SAVE_ERR_CONTEXT ($1, @$.buffer_pos)
		}}
	;        

expression_list_for_call
       	: expression_queue_for_call
		{{
			$$ = CONTAINER_AT_0($1);
		}}
	;

expression_queue_for_call
	: expression_queue_for_call  ','
            {{
                if (pwd_info.parser_call_check)
                  {                           
                     if (++pwd_info.method_arg_idx == pwd_info.method_password_arg_idx)
                       {
                         pwd_info.pwd_start_offset = (@$.buffer_pos);
                       }
                  }
            }}
          expression_
		{{
			container_2 new_q;

                        if (pwd_info.parser_call_check && (pwd_info.method_arg_idx == pwd_info.method_password_arg_idx))
                           {
                              pwd_info.pwd_end_offset = (@$.buffer_pos);
                           }

			PT_NODE* q_head = CONTAINER_AT_0($1);
			PT_NODE* q_tail = CONTAINER_AT_1($1);
			q_tail->next = $4;

			SET_CONTAINER_2(new_q, q_head, $4);
			$$ = new_q;
			PARSER_SAVE_ERR_CONTEXT (q_head, @$.buffer_pos)
		}}
	| 
           {{ 
                if (pwd_info.parser_call_check)
                  {     
                     if (++pwd_info.method_arg_idx == pwd_info.method_password_arg_idx)
                       {
                          pwd_info.pwd_start_offset = (@$.buffer_pos);
                       }
                  }
           }}
           expression_
		{{
			container_2 new_q;

                        if (pwd_info.parser_call_check && (pwd_info.method_arg_idx == pwd_info.method_password_arg_idx))
                           {
                              pwd_info.pwd_end_offset = (@$.buffer_pos);
                           }

			SET_CONTAINER_2(new_q, $2, $2);
			$$ = new_q;
			PARSER_SAVE_ERR_CONTEXT ($2, @$.buffer_pos)
		}}
	;

to_param_list
	: to_param_list ',' to_param
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| to_param
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

to_param
	: host_param_output
		{{
			$1->info.host_var.var_type = PT_HOST_OUT;
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| param_
		{{
			PT_NODE *val = $1;

			if (val)
			  {
			    val->info.name.meta_class = PT_PARAMETER;
			    val->info.name.spec_id = (UINTPTR) val;
			    val->info.name.resolved = pt_makename ("out parameter");
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | identifier DOT identifier
		{{
			PT_NODE *val = $1;
                        
                         if (this_parser->flag.is_parsing_static_sql)
                          {
                             if (val && $3)
                              {
                                val->info.name.original = pt_append_string (this_parser, val->info.name.original, ".");
                                val->info.name.original = 
                                     pt_append_string (this_parser, val->info.name.original, $3->info.name.original);
                                parser_free_tree (this_parser, $3);
                              }                              
                                                          
                             if (val)
                              {
                                val->info.name.meta_class = PT_PARAMETER;
                                val->info.name.spec_id = (UINTPTR) val;
                                val->info.name.resolved = pt_makename ("out parameter");
                              }
                          }
                        else
                          {                               
                             PT_ERRORmf (this_parser, val, MSGCAT_SET_PARSER_SEMANTIC, 
                                        MSGCAT_SEMANTIC_SP_INTO_FIELD_EXPR_IN_NON_STATIC_SQL, val->info.name.original);
                          }
                                                 
                        $$ = val;  
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}

	| identifier
		{{
			PT_NODE *val = $1;

			if (val)
			  {
			    val->info.name.meta_class = PT_PARAMETER;
			    val->info.name.spec_id = (UINTPTR) val;
			    val->info.name.resolved = pt_makename ("out parameter");
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

from_param
	: host_param_input
		{{
			PT_NODE *val = $1;

			if (val)
			  {
			    val->info.name.meta_class = PT_PARAMETER;
			    val->data_type = parser_new_node (this_parser, PT_DATA_TYPE);
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| param_
		{{
			PT_NODE *val = $1;

			if (val)
			  {
			    val->info.name.meta_class = PT_PARAMETER;
			    val->data_type = parser_new_node (this_parser, PT_DATA_TYPE);
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	/*
	 * It must be changed to "CLASS class_name" by User Schema support.
	 * However, it is difficult to change to "CLASS class_name"
	 * because it is a syntax not supported by AS-IS.
	 * Even on AS-IS, PT_INTERNAL_ERROR (parser, "resolution") occurs on pt_resolve_object.
	 */
	| CLASS identifier
		{{
			PT_NODE *val = $2;

			if (val)
			  {
			    val->info.name.meta_class = PT_META_CLASS;
			    val->data_type = parser_new_node (this_parser, PT_DATA_TYPE);
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| identifier
		{{
			PT_NODE *val = $1;

			if (val)
			  {
			    val->info.name.meta_class = PT_PARAMETER;
			    val->data_type = parser_new_node (this_parser, PT_DATA_TYPE);
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


host_param_input
	: '?'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_HOST_VAR);

			if (node)
			  {
				PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)
			    node->info.host_var.var_type = PT_HOST_IN;
			    node->info.host_var.str = pt_makename ("?");
			    node->info.host_var.index = parser_input_host_index++;
			  }
			if (parser_hostvar_check == 0)
			  {
			    PT_ERRORmf(this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
				       MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "host variable");
			  }

			$$ = node;
		}}
	| PARAM_HEADER uint_text
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_HOST_VAR);

			if (node)
			  {
				PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)
			    node->info.host_var.var_type = PT_HOST_IN;
			    node->info.host_var.str = pt_makename ("?");
			    node->info.host_var.index = atol ($2);
			    if (node->info.host_var.index >= parser_input_host_index)
			      {
				parser_input_host_index = node->info.host_var.index + 1;
			      }
			  }
			if (parser_hostvar_check == 0)
			  {
			    PT_ERRORmf(this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
				       MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "host variable");
			  }

			$$ = node;
		}}
	;

host_param_output
	: '?'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_HOST_VAR);

			if (node)
			  {
			    node->info.host_var.var_type = PT_HOST_IN;
			    node->info.host_var.str = pt_makename ("?");
			    node->info.host_var.index = parser_output_host_index++;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| PARAM_HEADER uint_text
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_HOST_VAR);

			if (parent_parser == NULL)
			  {
			    /* This syntax is only permitted at internal statement parsing */
			    PT_ERRORf (this_parser, node, "check syntax at %s",
				       parser_print_tree (this_parser, node));
			  }
			else if (node)
			  {
				PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)
			    node->info.host_var.var_type = PT_HOST_IN;
			    node->info.host_var.str = pt_makename ("?");
			    node->info.host_var.index = atol ($2);
			    if (node->info.host_var.index >= parser_output_host_index)
			      {
				parser_output_host_index = node->info.host_var.index + 1;
			      }
			  }

			$$ = node;
		}}
	;

param_
	: ':' identifier
		{{
			$2->info.name.meta_class = PT_PARAMETER;
			this_parser->flag.has_interpreter_parameter = 1;
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_where_clause
	: /* empty */
		{{
			$$ = NULL;
		}}
	|	{
			parser_save_and_set_ic (1);
			assert (parser_prior_check == 0);
			assert (parser_connectbyroot_check == 0);
			parser_save_and_set_sysc (1);
			parser_save_and_set_prc (1);
			parser_save_and_set_cbrc (1);
		}
	  WHERE search_condition
		{{
			parser_restore_ic ();
			parser_restore_sysc ();
			parser_restore_prc ();
			parser_restore_cbrc ();
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_startwith_connectby_clause
	: /* empty */
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, NULL, NULL);
			$$ = ctn;
		}}
	| startwith_clause connectby_clause
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, $1, $2);
			$$ = ctn;
		}}
	| connectby_clause startwith_clause
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, $2, $1);
			$$ = ctn;
		}}
	| connectby_clause
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, NULL, $1);
			$$ = ctn;
		}}

startwith_clause
	:	{
			parser_save_and_set_pseudoc (0);
		}
	  START_ WITH search_condition
		{{
			parser_restore_pseudoc ();
			$$ = $4;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

connectby_clause
	:	{
			parser_save_and_set_prc (1);
			parser_save_and_set_serc (0);
			parser_save_and_set_pseudoc (1);
			parser_save_and_set_sqc (0);
		}
	  connectby_clause_with_option
		{{
			parser_restore_prc ();
			parser_restore_serc ();
			parser_restore_pseudoc ();
			parser_restore_sqc ();
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

connectby_clause_with_option
       : CONNECT BY NOCYCLE search_condition %dprec 2
        {{
                PT_NODE *node = parser_top_select_stmt_node ();
		if (node)
		  {
		    node->info.query.q.select.check_cycles =
		      CONNECT_BY_CYCLES_NONE;
		  }

                $$=$4;
		}}

        | CONNECT BY search_condition %dprec 1
        {{
                $$=$3;
		}}
        ;

opt_groupby_clause
	: /* empty */
		{{
			$$ = NULL;
		}}
	| GROUP_ BY group_spec_list
		{{
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_with_rollup
	: /*empty*/
		{{
			$$ = 0;
		}}
	| WITH ROLLUP
		{{
			$$ = 1;
		}}
	;

group_spec_list
	: group_spec_list ',' group_spec
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| group_spec
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


// SR +3
group_spec
	:
		{
			parser_groupby_exception = 0;
		}
	  expression_
	  opt_asc_or_desc 	  /* $3 */
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SORT_SPEC);

			PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)

			switch (parser_groupby_exception)
			  {
			  case PT_COUNT:
			  case PT_OID_ATTR:
			  case PT_INST_NUM:
			  case PT_ORDERBY_NUM:
			  case PT_ROWNUM:
			    PT_ERROR (this_parser, node,
				      "expression is not allowed as group by spec");
			    break;

			  case PT_IS_SUBINSERT:
			    PT_ERROR (this_parser, node,
				      "insert expression is not allowed as group by spec");
			    break;

			  case PT_IS_SUBQUERY:
			    PT_ERROR (this_parser, node,
				      "subquery is not allowed to group as spec");
			    break;

			  case PT_EXPR:
			    PT_ERROR (this_parser, node,
				      "search condition is not allowed as group by spec");
			    break;
			  }

			if (node)
			  {
			    node->info.sort_spec.asc_or_desc = PT_ASC;
			    node->info.sort_spec.expr = $2;
			    if ($3)
			      {
				node->info.sort_spec.asc_or_desc = PT_DESC;
			      }
			  }

			$$ = node;
		}}
	;


opt_having_clause
	: /* empty */
		{{
			$$ = NULL;
		}}
	|	{ parser_save_and_set_gc(1); }
	  HAVING search_condition
		{{
			parser_restore_gc ();
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_using_index_clause
	: /* empty */
		{{
			$$ = NULL;
		}}
	| USING INDEX index_hint_name_list
		{{
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| USING INDEX NONE
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_NAME);

			if (node)
			  {
			    node->info.name.original = NULL;
			    node->info.name.resolved = NULL;
			    node->info.name.meta_class = PT_INDEX_NAME;
			    node->etc = (void *) PT_IDX_HINT_NONE;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| USING INDEX ALL EXCEPT index_hint_name_list
		{{
			PT_NODE *curr;
			PT_NODE *node = parser_new_node (this_parser, PT_NAME);

			if (node)
			  {
			    node->info.name.original = NULL;
			    node->info.name.resolved = "*";
			    node->info.name.meta_class = PT_INDEX_NAME;
			    node->etc = (void *) PT_IDX_HINT_ALL_EXCEPT;
			  }

			node->next = $5;
			curr = node;
			for (curr = node; curr; curr = curr->next)
			  {
			    if (curr->etc == (void *) PT_IDX_HINT_FORCE)
			      {
				PT_ERRORmf(this_parser, curr, MSGCAT_SET_PARSER_SEMANTIC,
					   MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "(+)");
				break;
			      }
			    else if (curr->etc == (void *) PT_IDX_HINT_IGNORE)
			      {
				PT_ERRORmf(this_parser, curr, MSGCAT_SET_PARSER_SEMANTIC,
					   MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "(-)");
				break;
			      }
			    curr->etc = (void *) PT_IDX_HINT_ALL_EXCEPT;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

index_hint_name_list
	: index_hint_name_list ',' index_hint_name
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| index_hint_name
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

index_hint_name
	: index_name paren_plus
		{{
			PT_NODE *node = $1;
			node->etc = (void *) PT_IDX_HINT_FORCE;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| index_name paren_minus
		{{
			PT_NODE *node = $1;
			node->etc = (void *) PT_IDX_HINT_IGNORE;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| index_name
		{{
			PT_NODE *node = $1;
			node->etc = (void *) PT_IDX_HINT_USE;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| identifier DOT NONE
		{{
			PT_NODE *node = $1;
			node->info.name.meta_class = PT_INDEX_NAME;
			node->info.name.resolved = node->info.name.original;
			node->info.name.original = NULL;
			node->etc = (void *) PT_IDX_HINT_CLASS_NONE;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_with_increment_clause
	: /* empty */
		{{
			$$ = NULL;
		}}
	| WITH INCREMENT For incr_arg_name_list__inc
		{{
			$$ = $4;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| WITH DECREMENT For incr_arg_name_list__dec
		{{
			$$ = $4;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_for_update_clause
	: /* empty */ { }
	| For UPDATE
		{{
			PT_NODE *node = parser_top_orderby_node ();

			if (node != NULL && node->node_type == PT_SELECT)
			  {
			    PT_SELECT_INFO_SET_FLAG(node, PT_SELECT_INFO_FOR_UPDATE);
			  }
			else
			  {
			    PT_ERRORm (this_parser, node,
				       MSGCAT_SET_PARSER_SEMANTIC,
				       MSGCAT_SEMANTIC_INVALID_USE_FOR_UPDATE_CLAUSE);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| For UPDATE OF class_name_list
		{{
			PT_NODE *node = parser_top_orderby_node ();
			PT_NODE *names_list = $4;
			PT_NODE *node1 = names_list, *node2 = NULL;

			if (node != NULL && node->node_type == PT_SELECT)
			  {
			    PT_SELECT_INFO_SET_FLAG(node, PT_SELECT_INFO_FOR_UPDATE);
			    node->info.query.q.select.for_update = names_list;
			    for (; node1 != NULL && node2 == NULL;  node1 = node1->next)
			      {
				for (node2 = node1->next; node2 != NULL; node2 = node2->next)
				  {
				    /* check if search is duplicate of table */
				    if (!pt_str_compare (node1->info.name.original,
					 node2->info.name.original, CASE_INSENSITIVE))
				      {
					/* same class found twice in table list */
					PT_ERRORmf (this_parser, node2,
						    MSGCAT_SET_PARSER_SEMANTIC,
						    MSGCAT_SEMANTIC_DUPLICATE_CLASS_OR_ALIAS,
						    node2->info.name.original);
						    break;
				      }
				  }
				  PT_NAME_INFO_SET_FLAG(node1, PT_NAME_FOR_UPDATE);
			      }
			  }
			else
			  {
			    PT_ERRORm (this_parser, node,
					MSGCAT_SET_PARSER_SEMANTIC,
					MSGCAT_SEMANTIC_INVALID_USE_FOR_UPDATE_CLAUSE);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

incr_arg_name_list__inc
	: incr_arg_name_list__inc ',' incr_arg_name__inc
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| incr_arg_name__inc
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

incr_arg_name__inc
	: path_expression
		{{
			PT_NODE *node = $1;

			if (node->node_type == PT_EXPR && node->info.expr.op == PT_INCR)
			  {
			    /* do nothing */
			  }
			else if (node->node_type == PT_EXPR && node->info.expr.op == PT_DECR)
			  {
			    PT_ERRORf2 (this_parser, node, "%s can be used at 'with %s for'.",
					pt_short_print (this_parser, node), "increment");
			  }
			else
			  {
			    node = parser_make_expression (this_parser, PT_INCR, $1, NULL, NULL);
                            node->flag.is_hidden_column = 1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

incr_arg_name_list__dec
	: incr_arg_name_list__dec ',' incr_arg_name__dec
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| incr_arg_name__dec
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

incr_arg_name__dec
	: path_expression
		{{
			PT_NODE *node = $1;

			if (node->node_type == PT_EXPR && node->info.expr.op == PT_INCR)
			  {
			    PT_ERRORf2 (this_parser, node, "%s can be used at 'with %s for'.",
					pt_short_print (this_parser, node), "increment");
			  }
			else if (node->node_type == PT_EXPR && node->info.expr.op == PT_DECR)
			  {
			    /* do nothing */
			  }
			else
			  {
			    node = parser_make_expression (this_parser, PT_DECR, $1, NULL, NULL);
                            node->flag.is_hidden_column = 1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_update_orderby_clause
	: /* empty */
		{
                  $$ = NULL; }
	| ORDER BY
	  sort_spec_list
		{  parser_save_and_set_oc (1); }
	  opt_for_search_condition
		{{
			PT_NODE *stmt = parser_pop_orderby_node ();

			parser_restore_oc ();

			stmt->info.update.order_by = $3;
			stmt->info.update.orderby_for = $5;

			$$ = stmt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_orderby_clause
	: /* empty */
		{  $$ = NULL; }
	| ORDER
	  opt_siblings
	  BY
		{{
			PT_NODE *stmt = parser_top_orderby_node ();

			if (!stmt->info.query.flag.order_siblings)
			  {
				parser_save_and_set_sysc (1);
				parser_save_and_set_prc (1);
				parser_save_and_set_cbrc (1);
				parser_save_and_set_pseudoc (1);
			  }
			else
			  {
				parser_save_and_set_sysc (0);
				parser_save_and_set_prc (0);
				parser_save_and_set_cbrc (0);
				parser_save_and_set_pseudoc (0);
			  }

			if (stmt && stmt->node_type == PT_SELECT && !stmt->info.query.q.select.from)
			    PT_ERRORmf(this_parser, pt_top(this_parser),
				MSGCAT_SET_PARSER_SEMANTIC,
				MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "ORDER BY");
		}}
	  sort_spec_list
		{{
			PT_NODE *stmt = parser_top_orderby_node ();

			parser_restore_sysc ();
			parser_restore_prc ();
			parser_restore_cbrc ();
			parser_restore_pseudoc ();
			parser_save_and_set_oc (1);
		}}
	  opt_for_search_condition
		{{
			PT_NODE *col, *order, *n, *temp, *list = NULL;
			PT_NODE *stmt = parser_top_orderby_node ();
			bool found_star;
			int index_of_col;
			char *n_str, *n_expr_str, *c_str;
			bool is_col, is_alias;
			unsigned int save_custom;
			int *n_names, n_name_count;
			PT_NODE *matched_col;

			parser_restore_oc ();
			if (stmt)
			  {
			    stmt->info.query.orderby_for = $7;
			    /* support for alias in FOR */
			    n = stmt->info.query.orderby_for;
			    while (n)
			      {
				resolve_alias_in_expr_node (n, stmt->info.query.q.select.list);
				n = n->next;
			      }
			  }

			if (stmt)
			  {
			    stmt->info.query.order_by = order = $5;
			    if (order)
			      {				/* not dummy */
				PT_SELECT_INFO_CLEAR_FLAG (stmt, PT_SELECT_INFO_DUMMY);
				if (pt_is_query (stmt))
				  {
				    /* UNION, INTERSECT, DIFFERENCE, SELECT */
				    temp = stmt;
				    while (temp)
				      {
					switch (temp->node_type)
					  {
					  case PT_SELECT:
					    goto start_check;
					    break;
					  case PT_UNION:
					  case PT_INTERSECTION:
					  case PT_DIFFERENCE:
					    temp = temp->info.query.q.union_.arg1;
					    break;
					  default:
					    temp = NULL;
					    break;
					  }
				      }

				  start_check:
				    if (temp)
				      {
				        list = temp->info.query.q.select.list;
				      }
				    found_star = false;

				    if (list && list->node_type == PT_VALUE
					&& list->type_enum == PT_TYPE_STAR)
				      {
					/* found "*" */
					found_star = true;
				      }
				    else
				      {
					for (col = list; col; col = col->next)
					  {
					    if (col->node_type == PT_NAME
						&& col->type_enum == PT_TYPE_STAR)
					      {
						/* found "classname.*" */
						found_star = true;
						break;
					      }
					  }
				      }

				    for (; order; order = order->next)
				      {
					is_alias = false;
					is_col = false;

					n = order->info.sort_spec.expr;
					if (n == NULL)
					  {
					    break;
					  }

					if (n->node_type == PT_VALUE)
					  {
					    continue;
					  }

					save_custom = this_parser->custom_print;
					this_parser->custom_print |= PT_SUPPRESS_QUOTES;
					n_str = parser_print_tree (this_parser, n);
					this_parser->custom_print = save_custom;
					if (n_str == NULL)
					  {
					    continue;
					  }

					/* names keep their brackets here so that a quote in a name is not taken for a literal */
					n_expr_str = parser_print_tree (this_parser, n);
					if (n_expr_str == NULL)
					  {
					    continue;
					  }

					/* the names in the expression, which is freed when it is replaced: a PL/CSQL variable among
					 * them is replaced in the text of a static SQL as the one in the select list item */
					n_names = NULL;
					n_name_count = 0;
					matched_col = NULL;
					if (this_parser->flag.is_parsing_static_sql)
					  {
					    n_name_count = pt_static_sql_name_ranges (this_parser, n, &n_names);
					  }

					for (col = list, index_of_col = 1; col;
					     col = col->next, index_of_col++)
					  {
					    c_str = parser_print_tree (this_parser, col);
					    if (c_str == NULL)
					      {
					        continue;
					      }

					    if ((col->alias_print
						 && intl_identifier_casecmp (n_str, col->alias_print) == 0
						 && (is_alias = true))
						|| (pt_str_compare_print (n_expr_str, c_str) == 0
						    && (is_col = true)))
					      {
						if (is_col)
						  {
						    matched_col = col;
						  }
						if (found_star)
						  {
						    temp = parser_copy_tree (this_parser, col);
						    temp->next = NULL;
						  }
						else
						  {
						    temp = parser_new_node (this_parser, PT_VALUE);
						    if (temp == NULL)
						      {
						        break;
						      }

						    temp->type_enum = PT_TYPE_INTEGER;
						    temp->info.value.data_value.i = index_of_col;
						  }

						parser_free_node (this_parser, order->info.sort_spec.expr);
						order->info.sort_spec.expr = temp;

						if (is_col == true && is_alias == true)
						  {
						    /* alias/col name ambiguity, raise error */
						    PT_ERRORmf (this_parser, order, MSGCAT_SET_PARSER_SEMANTIC,
								MSGCAT_SEMANTIC_AMBIGUOUS_COLUMN_IN_ORDERING,
								n_str);
						    break;
						  }
					      }
					  }

					if (n_names != NULL && is_col && !is_alias && matched_col != NULL)
					  {
					    /* the text keeps the expression, which the grammar replaces again when it is parsed at
					     * runtime: the last item it matches is the one that replaces it */
					    pt_record_static_sql_order_by_names (this_parser, n_names, n_name_count, matched_col);
					  }
				      }
				  }
			      }
			  }

			$$ = stmt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_siblings
	: /* empty */
	| SIBLINGS
		{{
			PT_NODE *stmt = parser_top_orderby_node ();

			stmt->info.query.flag.order_siblings = true;
			if (stmt->info.query.q.select.connect_by == NULL)
			    {
				PT_ERRORmf(this_parser, stmt,
				    MSGCAT_SET_PARSER_SEMANTIC,
				    MSGCAT_SEMANTIC_NOT_HIERACHICAL_QUERY,
				    "SIBLINGS");
			    }
		}}
	;

limit_expr
        : limit_expr '+' limit_term
                {{
                        $$ = parser_make_expression (this_parser, PT_PLUS, $1, $3, NULL);
                        PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
        | limit_expr '-' limit_term
                {{
                        $$ = parser_make_expression (this_parser, PT_MINUS, $1, $3, NULL);
                        PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
        | limit_term
                {{
                        $$ = $1;
                        PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
        ;

limit_term
        : limit_term '*' limit_factor
                {{
                        $$ = parser_make_expression (this_parser, PT_TIMES, $1, $3, NULL);
                        PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
        | limit_term '/' limit_factor
                {{
                        $$ = parser_make_expression (this_parser, PT_DIV, $1, $3, NULL);
                        PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
        | limit_factor
                {{
                        $$ = $1;
                        PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
          ;

limit_factor
        : host_param_input
                {{
                        $$ = $1;
                        PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
        | unsigned_integer
                {{
                        $$ = $1;
                        PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
        | identifier_without_dot    /* for PL/CSQL Static SQL only */
                {{
                        if (this_parser->flag.is_parsing_static_sql) {

                            // interpret the identifier only as a PL/CSQL host variable
                            PT_NODE *node = parser_new_node (this_parser, PT_HOST_VAR);
                            if (node)
                              {
                                node->info.host_var.var_type = PT_HOST_IN;
                                node->info.host_var.str = pt_makename("?");
                                node->info.host_var.label = $1->info.name.original;
                                node->info.host_var.index = parser_input_host_index++;
                                node->type_enum = PT_TYPE_NONE;

                                PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)

                                /* the text edits replace it with "?:N" (see pt_collect_static_sql_edits ()) */
                                if (pt_record_static_sql_host_var (this_parser, node->info.host_var.index,
                                                                   $1->buffer_pos_start, $1->buffer_pos,
                                                                   node->info.host_var.label)
                                    != NO_ERROR)
                                  {
                                    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
                                               MSGCAT_SEMANTIC_OUT_OF_MEMORY);
                                  }
                              }

                            parser_free_node(this_parser, $1);
                            $$ = node;

                        } else {
			    PT_ERRORm(this_parser, $1,
			        MSGCAT_SET_PARSER_SEMANTIC,
			        MSGCAT_SEMANTIC_IDENTIFIER_IN_LIMIT_CLAUSE);
                            $$ = NULL;
                        }
                }}
        | '(' limit_expr ')'
                {{
			PT_NODE *exp = $2;

			if (exp && exp->node_type == PT_EXPR)
			  {
			    exp->info.expr.paren_type = 1;
			  }

                        $$ = exp;
                        PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
        ;

opt_select_limit_clause
	: /* empty */
                {{
                        $$ = NULL; 
                }}
	| LIMIT limit_options
	        {{
			PT_NODE *node = $2;
			if (node)
			  {
			    if (node->node_type == PT_SELECT)
			      {
				if (!node->info.query.q.select.from)
				  {
				    PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
				    	   MSGCAT_SEMANTIC_NO_TABLES_USED);
				  }

				/* not dummy */
				PT_SELECT_INFO_CLEAR_FLAG (node, PT_SELECT_INFO_DUMMY);

				/* For queries that have LIMIT clause don't allow
				 * inst_num, groupby_num, orderby_num in where, having, for
				 * respectively.
				 */
				if (node->info.query.q.select.having)
				  {
				    bool grbynum_flag = false;
				    (void) parser_walk_tree (this_parser, node->info.query.q.select.having,
				    			 pt_check_groupbynum_pre, NULL,
				    			 pt_check_groupbynum_post, &grbynum_flag);
				    if (grbynum_flag)
				      {
				        PT_ERRORmf(this_parser, node->info.query.q.select.having,
				    	       MSGCAT_SET_PARSER_SEMANTIC,
				    	       MSGCAT_SEMANTIC_NOT_ALLOWED_IN_LIMIT_CLAUSE, "GROUPBY_NUM()");
				      }
				  }
				if (node->info.query.q.select.where)
				  {
				    bool instnum_flag = false;
				    (void) parser_walk_tree (this_parser, node->info.query.q.select.where,
				    			 pt_check_instnum_pre, NULL,
				    			 pt_check_instnum_post, &instnum_flag);
				    if (instnum_flag)
				      {
				        PT_ERRORmf(this_parser, node->info.query.q.select.where,
				    	       MSGCAT_SET_PARSER_SEMANTIC,
				    	       MSGCAT_SEMANTIC_NOT_ALLOWED_IN_LIMIT_CLAUSE, "INST_NUM()/ROWNUM");
				      }
				  }
			      }

			    if (node->info.query.orderby_for)
			      {
				bool ordbynum_flag = false;
				(void) parser_walk_tree (this_parser, node->info.query.orderby_for,
							 pt_check_orderbynum_pre, NULL,
							 pt_check_orderbynum_post, &ordbynum_flag);
				if (ordbynum_flag)
				  {
				    PT_ERRORmf(this_parser, node->info.query.orderby_for,
					       MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_NOT_ALLOWED_IN_LIMIT_CLAUSE, "ORDERBY_NUM()");
				  }
			      }
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

limit_options
	: limit_expr
		{{
			PT_NODE *node = parser_top_orderby_node ();
			if (node)
			  {
			    node->info.query.limit = $1;
			    node->info.query.flag.rewrite_limit = 1;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| limit_expr ',' limit_expr
		{{
			PT_NODE *node = parser_top_orderby_node ();
			if (node)
			  {
			    PT_NODE *limit1 = $1;
			    PT_NODE *limit2 = $3;
			    if (limit1)
			      {
				limit1->next = limit2;
			      }
			    node->info.query.limit = limit1;
			    node->info.query.flag.rewrite_limit = 1;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| limit_expr OFFSET limit_expr
		{{
			PT_NODE *node = parser_top_orderby_node ();
			if (node)
			  {
			    PT_NODE *limit1 = $3;
			    PT_NODE *limit2 = $1;
			    if (limit1)
			      {
				limit1->next = limit2;
			      }
			    node->info.query.limit = limit1;
			    node->info.query.flag.rewrite_limit = 1;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_upd_del_limit_clause
	: /* empty */
		{ $$ = NULL; }
	| LIMIT limit_expr
		{{
			  $$ = $2;
			  PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_for_search_condition
	: /* empty */
		{ $$ = NULL; }
	| For search_condition
		{{
			PT_NODE *node = $2;
			bool subquery_flag = false;
			if (node)
			  {
			    (void) parser_walk_tree (this_parser, node,
						     pt_check_subquery_pre, NULL,
						     pt_check_subquery_post,
						     &subquery_flag);
			    if (subquery_flag)
			      {
				PT_ERRORm(this_parser, node,
					  MSGCAT_SET_PARSER_SEMANTIC,
					  MSGCAT_SEMANTIC_SUBQUERY_NOT_ALLOWED_IN_ORDERBY_FOR_CLAUSE);
			     }
			  }
			$$ = $2;
		}}
	;

sort_spec_list
	: sort_spec_list ',' sort_spec
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| sort_spec
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

sort_spec
	: expression_ ASC opt_nulls_first_or_last
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SORT_SPEC);

			if (node)
			  {
			    node->info.sort_spec.asc_or_desc = PT_ASC;
			    node->info.sort_spec.expr = $1;
			    node->info.sort_spec.nulls_first_or_last = $3;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_ DESC opt_nulls_first_or_last
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SORT_SPEC);

			if (node)
			  {
			    node->info.sort_spec.asc_or_desc = PT_DESC;
			    node->info.sort_spec.expr = $1;
			    node->info.sort_spec.nulls_first_or_last = $3;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_ opt_nulls_first_or_last
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_SORT_SPEC);

			if (node)
			  {
			    node->info.sort_spec.asc_or_desc = PT_ASC;
			    node->info.sort_spec.expr = $1;
			    node->info.sort_spec.nulls_first_or_last = $2;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_nulls_first_or_last
	: /* empty */
		{{
			$$ = PT_NULLS_DEFAULT;
		}}
	| NULLS FIRST
		{{
			$$ = PT_NULLS_FIRST;
		}}
	| NULLS LAST
		{{
			$$ = PT_NULLS_LAST;
		}}
	;

expression_
	: normal_expression
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| predicate_expression
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


normal_expression
	: session_variable_definition
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_strcat
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

expression_strcat
	: expression_strcat STRCAT expression_bitor
		{{
			$$ = parser_make_expression (this_parser, PT_STRCAT, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_bitor
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

expression_bitor
	: expression_bitor '|' expression_bitand
		{{
			$$ = parser_make_expression (this_parser, PT_BIT_OR, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_bitand
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

expression_bitand
	: expression_bitand '&' expression_bitshift
		{{
			$$ = parser_make_expression (this_parser, PT_BIT_AND, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_bitshift
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

expression_bitshift
	: expression_bitshift BITSHIFT_LEFT expression_add_sub
		{{
			$$ = parser_make_expression (this_parser, PT_BITSHIFT_LEFT, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_bitshift BITSHIFT_RIGHT expression_add_sub
		{{
			$$ = parser_make_expression (this_parser, PT_BITSHIFT_RIGHT, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_add_sub
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

expression_add_sub
	: expression_add_sub '+' term
		{{
			$$ = parser_make_expression (this_parser, PT_PLUS, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_add_sub '-' term
		{{
			$$ = parser_make_expression (this_parser, PT_MINUS, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| term
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

term
	: term '*' factor
		{{
			$$ = parser_make_expression (this_parser, PT_TIMES, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| term '/' factor
		{{
			$$ = parser_make_expression (this_parser, PT_DIVIDE, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| term DIV factor
		{{
			$$ = parser_make_expression (this_parser, PT_DIV, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| term MOD factor
		{{
			$$ = parser_make_expression (this_parser, PT_MOD, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| factor
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

factor
	: factor '^' factor_
		{{
			$$ = parser_make_expression (this_parser, PT_BIT_XOR, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| factor_
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

factor_
	: primary_w_collate
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '-' factor_
		{{
			$$ = parser_make_expression (this_parser, PT_UNARY_MINUS, $2, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '+' factor_
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '~' primary
		{{
			$$ = parser_make_expression (this_parser, PT_BIT_NOT, $2, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| PRIOR
		{{
			parser_save_and_set_sysc (0);
			parser_save_and_set_prc (0);
			parser_save_and_set_cbrc (0);
			parser_save_and_set_pseudoc (0);
		}}
	  primary_w_collate
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_PRIOR, $3, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)

			parser_restore_sysc ();
			parser_restore_prc ();
			parser_restore_cbrc ();
			parser_restore_pseudoc ();

			if (parser_prior_check == 0)
			  {
				PT_ERRORmf(this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
				  MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "PRIOR");
			  }

			$$ = node;
		}}
	| CONNECT_BY_ROOT
		{{
			parser_save_and_set_sysc (0);
			parser_save_and_set_prc (0);
			parser_save_and_set_cbrc (0);
			parser_save_and_set_pseudoc (0);
		}}
	  primary_w_collate
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_CONNECT_BY_ROOT, $3, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)

			parser_restore_sysc ();
			parser_restore_prc ();
			parser_restore_cbrc ();
			parser_restore_pseudoc ();

			if (parser_connectbyroot_check == 0)
			  {
				PT_ERRORmf(this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
				  MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "CONNECT_BY_ROOT");
			  }

			$$ = node;
		}}
	;

primary_w_collate
	: primary opt_collation
		{{
			PT_NODE *node = $1;
			PT_NODE *coll_node = $2;

  			if (node != NULL && coll_node != NULL)
  			  {
  			    node = pt_set_collation_modifier (this_parser, node, coll_node);
  			  }

			if (node->node_type == PT_VALUE)
  			  {
  			    node->info.value.is_collate_allowed = true;
  			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}

primary
	: pseudo_column		%dprec 11
		{{
			if (parser_pseudocolumn_check == 0)
			  PT_ERRORmf (this_parser, $1, MSGCAT_SET_PARSER_SEMANTIC,
				MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "Pseudo-column");

			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| reserved_func		%dprec 10
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| case_expr		%dprec 9
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| extract_expr		%dprec 8
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| literal_w_o_param	%dprec 7
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| insert_expression	%dprec 6
		{{
			$1->info.insert.is_subinsert = PT_IS_SUBINSERT;
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_groupby_exception = PT_IS_SUBINSERT;
		}}
	| path_expression	%dprec 5
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '(' expression_list ')' %dprec 4
		{{
			PT_NODE *exp = $2;
			exp = pt_create_paren_expr_list (exp);
			$$ = exp;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ROW '(' expression_list ')' %dprec 4
		{{
			PT_NODE *exp = $3;
			exp = pt_create_paren_expr_list (exp);
			$$ = exp;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '(' search_condition_query ')' %dprec 2
		{{
			PT_NODE *exp = $2;

			if (exp && exp->node_type == PT_EXPR)
			  {
			    exp->info.expr.paren_type = 1;
			  }

			$$ = exp;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_groupby_exception = PT_EXPR;
		}}
	| subquery    %dprec 1
		{{
			parser_groupby_exception = PT_IS_SUBQUERY;
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| session_variable_expression
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

search_condition_query
	: search_condition_expression
		{{
			PT_NODE *node = $1;
			parser_push_orderby_node (node);
		}}
	  opt_orderby_clause
		{{
			PT_NODE *node = parser_pop_orderby_node ();
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

search_condition_expression
	: search_condition
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

pseudo_column
	: CONNECT_BY_ISCYCLE
		{{
			$$ = parser_make_expression (this_parser, PT_CONNECT_BY_ISCYCLE, NULL, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CONNECT_BY_ISLEAF
		{{
			$$ = parser_make_expression (this_parser, PT_CONNECT_BY_ISLEAF, NULL, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| LEVEL
		{{
			$$ = parser_make_expression (this_parser, PT_LEVEL, NULL, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


reserved_func
        : COUNT '(' '*' ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.arg_list = NULL;
			    node->info.function.function_type = PT_COUNT_STAR;
			  }


			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_groupby_exception = PT_COUNT;
		}}
	| COUNT '(' '*' ')' OVER '(' opt_analytic_partition_by opt_analytic_order_by ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.function_type = PT_COUNT_STAR;
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.arg_list = NULL;
			    node->info.function.analytic.is_analytic = true;
			    node->info.function.analytic.partition_by = $7;
			    node->info.function.analytic.order_by = $8;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| COUNT '(' of_distinct_unique expression_ ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.all_or_distinct = PT_DISTINCT;
			    node->info.function.function_type = PT_COUNT;
			    node->info.function.arg_list = $4;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_groupby_exception = PT_COUNT;
		}}
	| COUNT '(' of_distinct_unique expression_ ')' OVER '(' opt_analytic_partition_by opt_analytic_order_by ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.all_or_distinct = PT_DISTINCT;
			    node->info.function.function_type = PT_COUNT;
			    node->info.function.arg_list = $4;
			    node->info.function.analytic.is_analytic = true;
			    node->info.function.analytic.partition_by = $8;
			    node->info.function.analytic.order_by = $9;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| COUNT '(' opt_all expression_ ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.function_type = PT_COUNT;
			    node->info.function.arg_list = $4;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_groupby_exception = PT_COUNT;
		}}
	| COUNT '(' opt_all expression_ ')' OVER '(' opt_analytic_partition_by opt_analytic_order_by ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.function_type = PT_COUNT;
			    node->info.function.arg_list = $4;
			    node->info.function.analytic.is_analytic = true;
			    node->info.function.analytic.partition_by = $8;
			    node->info.function.analytic.order_by = $9;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_avg_max_etc '(' of_distinct_unique expression_ ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node != NULL)
			  {
			    node->info.function.function_type = $1;

			    if ($1 == PT_MAX || $1 == PT_MIN)
			      node->info.function.all_or_distinct = PT_ALL;
			    else
			      node->info.function.all_or_distinct = PT_DISTINCT;

			    node->info.function.arg_list = $4;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_groupby_exception = PT_COUNT;
		}}
	| of_avg_max_etc '(' opt_all expression_ ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node != NULL)
			  {
			    node->info.function.function_type = $1;
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.arg_list = $4;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_groupby_exception = PT_COUNT;
		}}
	| of_analytic '(' of_distinct_unique expression_ ')' OVER '(' opt_analytic_partition_by opt_analytic_order_by ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.function_type = $1;
			    if ($1 == PT_MAX || $1 == PT_MIN)
			      node->info.function.all_or_distinct = PT_ALL;
			    else
			      node->info.function.all_or_distinct = PT_DISTINCT;
			    node->info.function.arg_list = $4;
			    node->info.function.analytic.is_analytic = true;
			    node->info.function.analytic.partition_by = $8;
			    node->info.function.analytic.order_by = $9;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_analytic '(' opt_all expression_ ')' OVER '(' opt_analytic_partition_by opt_analytic_order_by ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.function_type = $1;
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.arg_list = $4;
			    node->info.function.analytic.is_analytic = true;
			    node->info.function.analytic.partition_by = $8;
			    node->info.function.analytic.order_by = $9;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_analytic_first_last '(' expression_ ')' opt_analytic_ignore_nulls OVER '(' opt_analytic_partition_by opt_analytic_order_by ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.function_type = $1;
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.arg_list = $3;

			    node->info.function.analytic.ignore_nulls = $5;

			    node->info.function.analytic.is_analytic = true;
			    node->info.function.analytic.partition_by = $8;
			    node->info.function.analytic.order_by = $9;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_analytic_nth_value '(' expression_ ',' expression_ ')' opt_analytic_from_last opt_analytic_ignore_nulls OVER '(' opt_analytic_partition_by opt_analytic_order_by ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.function_type = $1;
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.arg_list = $3;

			    node->info.function.analytic.offset = $5;

			    node->info.function.analytic.default_value = parser_new_node (this_parser, PT_VALUE);
			    if (node->info.function.analytic.default_value != NULL)
			      {
				    node->info.function.analytic.default_value->type_enum = PT_TYPE_NULL;
			      }

			    node->info.function.analytic.from_last = $7;
			    node->info.function.analytic.ignore_nulls = $8;

			    node->info.function.analytic.is_analytic = true;
			    node->info.function.analytic.partition_by = $11;
			    node->info.function.analytic.order_by = $12;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_analytic_lead_lag '(' expression_ ')' OVER '(' opt_analytic_partition_by opt_analytic_order_by ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.function_type = $1;
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.arg_list = $3;

			    node->info.function.analytic.offset = parser_new_node (this_parser, PT_VALUE);
			    if (node->info.function.analytic.offset != NULL)
			      {
				node->info.function.analytic.offset->type_enum = PT_TYPE_INTEGER;
				node->info.function.analytic.offset->info.value.data_value.i = 1;
			      }

			    node->info.function.analytic.default_value = parser_new_node (this_parser, PT_VALUE);
			    if (node->info.function.analytic.default_value != NULL)
			      {
				node->info.function.analytic.default_value->type_enum = PT_TYPE_NULL;
			      }

			    node->info.function.analytic.partition_by = $7;
			    node->info.function.analytic.order_by = $8;
			    node->info.function.analytic.is_analytic = true;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_analytic_lead_lag '(' expression_ ',' expression_ ')' OVER '(' opt_analytic_partition_by opt_analytic_order_by ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.function_type = $1;
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.arg_list = $3;
			    node->info.function.analytic.offset = $5;

			    node->info.function.analytic.default_value = parser_new_node (this_parser, PT_VALUE);
			    if (node->info.function.analytic.default_value != NULL)
			      {
				node->info.function.analytic.default_value->type_enum = PT_TYPE_NULL;
			      }

			    node->info.function.analytic.partition_by = $9;
			    node->info.function.analytic.order_by = $10;
			    node->info.function.analytic.is_analytic = true;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_analytic_lead_lag '(' expression_ ',' expression_ ',' expression_ ')' OVER '(' opt_analytic_partition_by opt_analytic_order_by ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.function_type = $1;
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.arg_list = $3;
			    node->info.function.analytic.offset = $5;
			    node->info.function.analytic.default_value = $7;
			    node->info.function.analytic.partition_by = $11;
			    node->info.function.analytic.order_by = $12;
			    node->info.function.analytic.is_analytic = true;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_analytic_no_args '(' ')' OVER '(' opt_analytic_partition_by opt_analytic_order_by ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.function_type = $1;
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.arg_list = NULL;
			    node->info.function.analytic.is_analytic = true;
			    node->info.function.analytic.partition_by = $6;
			    node->info.function.analytic.order_by = $7;
				if ($7 == NULL)
				  {
					if ($1 == PT_CUME_DIST || $1 == PT_PERCENT_RANK)
					  {
						PT_ERRORmf (this_parser, node,
									MSGCAT_SET_PARSER_SEMANTIC,
									MSGCAT_SEMANTIC_NULL_ORDER_BY,
									fcode_get_lowercase_name ($1));
					  }
				  }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| GROUP_CONCAT
		{ push_msg(MSGCAT_SYNTAX_INVALID_GROUP_CONCAT); }
		'(' of_distinct_unique expression_ opt_agg_order_by opt_group_concat_separator ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.function_type = PT_GROUP_CONCAT;
			    node->info.function.all_or_distinct = PT_DISTINCT;
			    node->info.function.arg_list = parser_make_link ($5, $7);
			    node->info.function.order_by = $6;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| GROUP_CONCAT '(' opt_all opt_expression_list opt_agg_order_by opt_group_concat_separator ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			PT_NODE *args_list = $4;

			if (parser_count_list(args_list) != 1)
		    {
			  PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SYNTAX,
					      MSGCAT_SYNTAX_INVALID_GROUP_CONCAT);
		    }

			if (node)
			  {
			    node->info.function.function_type = PT_GROUP_CONCAT;
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.arg_list = parser_make_link ($4, $6);
			    node->info.function.order_by = $5;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| JSON_ARRAYAGG '(' expression_ ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node)
			  {
			    node->info.function.function_type = PT_JSON_ARRAYAGG;
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.arg_list = parser_make_link ($3, NULL);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| JSON_OBJECTAGG '(' expression_list ')'
		{{
 			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);
			PT_NODE *args_list = $3;

			if (parser_count_list(args_list) != 2)
		    {
			  PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SYNTAX,
					      MSGCAT_SYNTAX_INVALID_JSON_OBJECTAGG);
		    }

 			if (node)
			  {
			    node->info.function.function_type = PT_JSON_OBJECTAGG;
			    node->info.function.all_or_distinct = PT_ALL;
			    node->info.function.arg_list = args_list;
			  }

 			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
 		}}
	| of_percentile '(' expression_ ')' WITHIN GROUP_ '(' ORDER BY sort_spec ')' opt_over_analytic_partition_by
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);

			if (node != NULL)
			  {
			    node->info.function.function_type = $1;
			    node->info.function.all_or_distinct = PT_ALL;

			    if ($3 != NULL)
			      {
			        node->info.function.percentile =
			          pt_wrap_with_cast_op (this_parser, $3,
			                                PT_TYPE_DOUBLE, 0, 0, NULL);
			      }

			    if ($10 != NULL)
			      {
			      	if (pt_is_const ($10->info.sort_spec.expr))
			      	  {
			      	    node->info.function.arg_list = $10->info.sort_spec.expr;
			      	  }
			      	else
			      	  {
			      	    if (is_analytic_function)
			      	      {
			      	        node->info.function.analytic.order_by = $10;
			      	      }
			      	    else
			      	      {
			      	        node->info.function.order_by = $10;
			      	      }

				        node->info.function.arg_list = parser_copy_tree (this_parser, $10->info.sort_spec.expr);
			          }
			      }

			    if (is_analytic_function)
			      {
			        node->info.function.analytic.is_analytic = is_analytic_function;
			        node->info.function.analytic.partition_by = $12;
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos);
		}}
	| INSERT
	  { push_msg(MSGCAT_SYNTAX_INVALID_INSERT_SUBSTRING); }
	  '(' expression_list ')'
	  { pop_msg(); }
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_INSERT_SUBSTRING, $4, 4, 4);
                    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ELT '(' opt_expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_ELT, $3, 1, 0);
                    this_parser->flag.has_str_to_date_or_elt = 1;
                    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| POSITION '(' expression_ IN_ expression_ ')'
		{{
			$$ = parser_make_expression (this_parser, PT_POSITION, $3, $5, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SUBSTRING_
		{ push_msg(MSGCAT_SYNTAX_INVALID_SUBSTRING); }
	  '(' expression_ FROM expression_ For expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_SUBSTRING, $4, $6, $8);
			node->info.expr.qualifier = PT_SUBSTR_ORG;
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SUBSTRING_
		{ push_msg(MSGCAT_SYNTAX_INVALID_SUBSTRING); }
	  '(' expression_ FROM expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_SUBSTRING, $4, $6, NULL);
			node->info.expr.qualifier = PT_SUBSTR_ORG;
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SUBSTRING_
		{ push_msg(MSGCAT_SYNTAX_INVALID_SUBSTRING); }
	  '(' expression_ ',' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_SUBSTRING, $4, $6, $8);
			node->info.expr.qualifier = PT_SUBSTR_ORG;
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SUBSTRING_
		{ push_msg(MSGCAT_SYNTAX_INVALID_SUBSTRING); }
	  '(' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_SUBSTRING, $4, $6, NULL);
			node->info.expr.qualifier = PT_SUBSTR_ORG;
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| Date
		{ push_msg(MSGCAT_SYNTAX_INVALID_DATE); }
	  '(' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_DATEF, $4, NULL, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| Time
		{ push_msg(MSGCAT_SYNTAX_INVALID_TIME); }
	  '(' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_TIMEF, $4, NULL, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ADDDATE
		{ push_msg(MSGCAT_SYNTAX_INVALID_ADDDATE); }
	  '(' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_ADDDATE, $4, $6, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| adddate_name
		{ push_msg(MSGCAT_SYNTAX_INVALID_DATE_ADD); }
	  '(' expression_ ',' INTERVAL expression_ datetime_field ')'
		{ pop_msg(); }
		{{
			PT_NODE *node;
			PT_NODE *node_unit = parser_new_node (this_parser, PT_VALUE);

			if (node_unit)
			  {
			    /* the unit is the value of an INTEGER constant */
			    node_unit->info.value.data_value.i = $8;
			    node_unit->type_enum = PT_TYPE_INTEGER;
			  }

			node = parser_make_expression (this_parser, PT_DATE_ADD, $4, $7, node_unit);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SUBDATE
		{ push_msg(MSGCAT_SYNTAX_INVALID_SUBDATE); }
	  '(' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_SUBDATE, $4, $6, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| subdate_name
		{ push_msg(MSGCAT_SYNTAX_INVALID_DATE_SUB); }
	  '(' expression_ ',' INTERVAL expression_ datetime_field ')'
		{ pop_msg(); }
		{{
			PT_NODE *node;
			PT_NODE *node_unit = parser_new_node (this_parser, PT_VALUE);

			if (node_unit)
			  {
			    /* the unit is the value of an INTEGER constant */
			    node_unit->info.value.data_value.i = $8;
			    node_unit->type_enum = PT_TYPE_INTEGER;
			  }

			node = parser_make_expression (this_parser, PT_DATE_SUB, $4, $7, node_unit);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TIMESTAMP
		{ push_msg(MSGCAT_SYNTAX_INVALID_TIMESTAMP); }
		'(' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *arg2 = NULL;
			PT_NODE *node = NULL;
			arg2 = parser_new_node(this_parser, PT_VALUE);
			if (arg2)
			  {
			    db_make_int(&arg2->info.value.db_value, 0);
			    arg2->type_enum = PT_TYPE_INTEGER;
			  }
			node = parser_make_expression (this_parser, PT_TIMESTAMP, $4, arg2, NULL); /* will call timestamp(arg1, 0) */
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TIMESTAMP
		{ push_msg(MSGCAT_SYNTAX_INVALID_TIMESTAMP); }
		'(' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_TIMESTAMP, $4, $6, NULL); /* 2 parameters */
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| YEAR_
		{ push_msg(MSGCAT_SYNTAX_INVALID_YEAR); }
		'(' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_YEARF, $4, NULL, NULL); /* 1 parameter */
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| MONTH_
		{ push_msg(MSGCAT_SYNTAX_INVALID_MONTH); }
		'(' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_MONTHF, $4, NULL, NULL); /* 1 parameter */
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DAY_
		{ push_msg(MSGCAT_SYNTAX_INVALID_DAY); }
		'(' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_DAYF, $4, NULL, NULL); /* 1 parameter */
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| HOUR_
		{ push_msg(MSGCAT_SYNTAX_INVALID_HOUR); }
		'(' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_HOURF, $4, NULL, NULL); /* 1 parameter */
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| MINUTE_
		{ push_msg(MSGCAT_SYNTAX_INVALID_MINUTE); }
		'(' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_MINUTEF, $4, NULL, NULL); /* 1 parameter */
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SECOND_
		{ push_msg(MSGCAT_SYNTAX_INVALID_SECOND); }
		'(' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_SECONDF, $4, NULL, NULL); /* 1 parameter */
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DATABASE
		{ push_msg(MSGCAT_SYNTAX_INVALID_DATABASE); }
	  '(' ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_DATABASE, NULL, NULL, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SCHEMA
		{ push_msg(MSGCAT_SYNTAX_INVALID_SCHEMA); }
	  '(' ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_SCHEMA, NULL, NULL, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TRIM
		{ push_msg(MSGCAT_SYNTAX_INVALID_TRIM); }
	  '(' of_leading_trailing_both expression_ FROM expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_TRIM, $7, $5, NULL);
			node->info.expr.qualifier = $4;
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TRIM
		{ push_msg(MSGCAT_SYNTAX_INVALID_TRIM); }
	  '(' of_leading_trailing_both FROM expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_TRIM, $6, NULL, NULL);
			node->info.expr.qualifier = $4;
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TRIM
		{ push_msg(MSGCAT_SYNTAX_INVALID_TRIM); }
	  '(' expression_ FROM  expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_TRIM, $6, $4, NULL);
			node->info.expr.qualifier = PT_BOTH;
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TRIM
		{ push_msg(MSGCAT_SYNTAX_INVALID_TRIM); }
	  '(' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_TRIM, $4, NULL, NULL);
			node->info.expr.qualifier = PT_BOTH;
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CHR
		{ push_msg(MSGCAT_SYNTAX_INVALID_CHR); }
	  '(' expression_ opt_using_charset ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_CHR, $4, $5, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CLOB_TO_CHAR
		{ push_msg(MSGCAT_SYNTAX_INVALID_CLOB_TO_CHAR); }
	  '(' expression_ opt_using_charset ')'
		{ pop_msg(); }
		{{
			PT_OP_TYPE op = PT_CLOB_TO_CHAR;
			if (this_parser->flag.read_blob_clob_as_external)
			  {
			    this_parser->flag.has_blob_clob_as_external = 1;
			    op = PT_CFILE_TO_CHAR;
			  }
			PT_NODE *node = parser_make_expression (this_parser, op, $4, $5, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CFILE_TO_CHAR
		{ push_msg(MSGCAT_SYNTAX_INVALID_CFILE_TO_CHAR); }
	  '(' expression_ opt_using_charset ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_CFILE_TO_CHAR, $4, $5, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CAST
		{ push_msg(MSGCAT_SYNTAX_INVALID_CAST); }
	  '(' expression_ AS of_cast_data_type ')'
		{ pop_msg(); }
		{{
			PT_NODE *expr = parser_make_expression (this_parser, PT_CAST, $4, NULL, NULL);
			PT_TYPE_ENUM typ = TO_NUMBER (CONTAINER_AT_0 ($6));
			PT_NODE *dt = CONTAINER_AT_1 ($6);
			PT_NODE *set_dt;

			if (!dt)
			  {
			    dt = parser_new_node (this_parser, PT_DATA_TYPE);
			    dt->type_enum = TO_NUMBER (CONTAINER_AT_0 ($6));
			    dt->data_type = NULL;
			  }
			else if (typ == PT_TYPE_SET || typ == PT_TYPE_MULTISET
				 || typ == PT_TYPE_SEQUENCE)
			  {
			    set_dt = parser_new_node (this_parser, PT_DATA_TYPE);
			    set_dt->type_enum = typ;
			    set_dt->data_type = dt;
			    dt = set_dt;
			  }
			if (dt->type_enum == PT_TYPE_ENUMERATION)
			  {
			    (void) pt_check_enum_data_type(this_parser, dt);
			  }

			expr->info.expr.cast_type = dt;
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CLASS '(' identifier ')'
		{{
			$3->info.name.meta_class = PT_OID_ATTR;
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_groupby_exception = PT_OID_ATTR;
		}}
	| SYS_DATE
		{{
			PT_NODE *expr = parser_make_expression (this_parser, PT_SYS_DATE, NULL, NULL, NULL);
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_current_date
		{{
			PT_NODE *expr = parser_make_expression (this_parser, PT_CURRENT_DATE, NULL, NULL, NULL);
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SYS_TIME_
		{{
			PT_NODE *expr = parser_make_expression (this_parser, PT_SYS_TIME, NULL, NULL, NULL);
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_current_time
		{{
			PT_NODE *expr = parser_make_expression (this_parser, PT_CURRENT_TIME, NULL, NULL, NULL);
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_db_timezone_
		{{
			PT_NODE *expr = parser_make_expression (this_parser, PT_DBTIMEZONE, NULL, NULL, NULL);
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_session_timezone_
		{{
			PT_NODE *expr = parser_make_expression (this_parser, PT_SESSIONTIMEZONE, NULL, NULL, NULL);
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SYS_TIMESTAMP
		{{
			PT_NODE *expr = parser_make_expression (this_parser, PT_SYS_TIMESTAMP, NULL, NULL, NULL);
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_current_timestamps
		{{
			PT_NODE *expr = parser_make_expression (this_parser, PT_CURRENT_TIMESTAMP, NULL, NULL, NULL);
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SYS_DATETIME
		{{
			PT_NODE *expr = parser_make_expression (this_parser, PT_SYS_DATETIME, NULL, NULL, NULL);
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_current_datetime
		{{
			PT_NODE *expr = parser_make_expression (this_parser, PT_CURRENT_DATETIME, NULL, NULL, NULL);
			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_users
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_EXPR);
			if (node)
			  node->info.expr.op = PT_CURRENT_USER;

			parser_cannot_cache = true;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_users
		{ push_msg(MSGCAT_SYNTAX_INVALID_SYSTEM_USER); }
	  '(' ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_USER, NULL, NULL, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DEFAULT '('
		{ push_msg(MSGCAT_SYNTAX_INVALID_DEFAULT); }
	  simple_path_id ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = NULL;
			PT_NODE *path = $4;

			if (path != NULL)
			  {
			    pt_set_fill_default_in_path_expression (path);
			    node = parser_make_expression (this_parser, PT_DEFAULTF, path, NULL, NULL);
			    PICE (node);
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| LOCAL_TRANSACTION_ID
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_EXPR);
			if (node)
			  node->info.expr.op = PT_LOCAL_TRANSACTION_ID;

			parser_si_tran_id = true;
			parser_cannot_cache = true;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ROWNUM
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_EXPR);

			if (node)
			  {
			    node->info.expr.op = PT_ROWNUM;
			    PT_EXPR_INFO_SET_FLAG (node, PT_EXPR_INFO_INSTNUM_C);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
			parser_groupby_exception = PT_ROWNUM;

			if (parser_instnum_check == 0)
			  PT_ERRORmf2 (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
				       MSGCAT_SEMANTIC_INSTNUM_COMPATIBILITY_ERR,
				       "INST_NUM() or ROWNUM", "INST_NUM() or ROWNUM");
		}}
	| ADD_MONTHS
		{ push_msg(MSGCAT_SYNTAX_INVALID_ADD_MONTHS); }
	  '(' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_ADD_MONTHS, $4, $6, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| OCTET_LENGTH
		{ push_msg(MSGCAT_SYNTAX_INVALID_OCTET_LENGTH); }
	  '(' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_OCTET_LENGTH, $4, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| BIT_LENGTH
		{ push_msg(MSGCAT_SYNTAX_INVALID_BIT_LENGTH); }
	  '(' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_BIT_LENGTH, $4, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| LOWER
		{ push_msg(MSGCAT_SYNTAX_INVALID_LOWER); }
	  '(' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_LOWER, $4, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| LCASE
		{ push_msg(MSGCAT_SYNTAX_INVALID_LOWER); }
	  '(' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_LOWER, $4, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| UPPER
		{ push_msg(MSGCAT_SYNTAX_INVALID_UPPER); }
	  '(' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_UPPER, $4, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| UCASE
		{ push_msg(MSGCAT_SYNTAX_INVALID_UPPER); }
	  '(' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_UPPER, $4, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SYS_CONNECT_BY_PATH
		{{
			push_msg(MSGCAT_SYNTAX_INVALID_SYS_CONNECT_BY_PATH);

			parser_save_and_set_sysc (0);
			parser_save_and_set_prc (0);
			parser_save_and_set_cbrc (0);
			parser_save_and_set_pseudoc (0);
		}}
	  '(' expression_ ',' char_string_literal ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_SYS_CONNECT_BY_PATH, $4, $6, NULL);
			PT_NODE *char_string_node = $6;

			pt_value_set_collation_info (this_parser, char_string_node, NULL);

			PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)

			parser_restore_sysc ();
			parser_restore_prc ();
			parser_restore_cbrc ();
			parser_restore_pseudoc ();
			if (parser_sysconnectbypath_check == 0)
			  {
				PT_ERRORmf(this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
				  MSGCAT_SEMANTIC_NOT_ALLOWED_HERE, "SYS_CONNECT_BY_PATH");
			  }
			$$ = node;
		}}
	| IF
		{ push_msg (MSGCAT_SYNTAX_INVALID_IF); }
	  '(' search_condition ',' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_IF, $4, $6, $8);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| IFNULL
		{ push_msg (MSGCAT_SYNTAX_INVALID_IFNULL); }
	  '(' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_IFNULL, $4, $6, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ISNULL
		{ push_msg (MSGCAT_SYNTAX_INVALID_ISNULL); }
	  '(' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_ISNULL, $4, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| LEFT
		{ push_msg(MSGCAT_SYNTAX_INVALID_LEFT); }
	  '(' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node =
			  parser_make_expression (this_parser, PT_LEFT, $4, $6, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| RIGHT
		{ push_msg(MSGCAT_SYNTAX_INVALID_RIGHT); }
	  '(' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node =
			  parser_make_expression (this_parser, PT_RIGHT, $4, $6, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| MOD
		{ push_msg(MSGCAT_SYNTAX_INVALID_MODULUS); }
	  '(' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node =
			  parser_make_expression (this_parser, PT_MODULUS, $4, $6, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TRUNCATE
		{ push_msg(MSGCAT_SYNTAX_INVALID_TRUNCATE); }
	  '(' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_TRUNC, $4, $6, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TRANSLATE
		{ push_msg(MSGCAT_SYNTAX_INVALID_TRANSLATE); }
	  '(' expression_  ',' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_TRANSLATE, $4, $6, $8);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| REPLACE
		{ push_msg(MSGCAT_SYNTAX_INVALID_TRANSLATE); }
	  '(' expression_  ',' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_REPLACE, $4, $6, $8);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| REPLACE
		{ push_msg(MSGCAT_SYNTAX_INVALID_REPLACE); }
	  '(' expression_  ',' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_REPLACE, $4, $6, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| STR_TO_DATE
		{ push_msg(MSGCAT_SYNTAX_INVALID_STRTODATE); }
	  '(' expression_  ',' string_literal_or_input_hv ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_STR_TO_DATE, $4, $6, parser_make_date_lang (2, NULL));
			this_parser->flag.has_str_to_date_or_elt = 1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| STR_TO_DATE
		{ push_msg(MSGCAT_SYNTAX_INVALID_STRTODATE); }
	  '(' expression_  ',' Null ')'
		{ pop_msg(); }
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->type_enum = PT_TYPE_NULL;
			    node->flag.is_added_by_parser = 1;
			  }

			$$ = parser_make_expression (this_parser, PT_STR_TO_DATE, $4, node, parser_make_date_lang (2, NULL));
			this_parser->flag.has_str_to_date_or_elt = 1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CHARSET
		{ push_msg(MSGCAT_SYNTAX_INVALID_CHARSET); }
	  '(' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node =
			  parser_make_expression (this_parser, PT_CHARSET, $4, NULL, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| COLLATION
		{ push_msg(MSGCAT_SYNTAX_INVALID_COLLATION); }
	  '(' expression_ ')'
		{ pop_msg(); }
		{{
			PT_NODE *node =
			  parser_make_expression (this_parser, PT_COLLATION, $4, NULL, NULL);
			PICE (node);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| of_cume_dist_percent_rank_function '(' expression_list ')' WITHIN GROUP_ '('ORDER BY sort_spec_list')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_FUNCTION);
			if (node)
			  {
				node->info.function.function_type = $1;
				node->info.function.all_or_distinct = PT_ALL;
				node->info.function.arg_list = $3;
				node->info.function.analytic.is_analytic = false;
				node->info.function.order_by = $10;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
        }}
	| INDEX_PREFIX
		{ push_msg(MSGCAT_SYNTAX_INVALID_INDEX_PREFIX); }
	  '(' expression_  ',' expression_ ',' expression_ ')'
		{ pop_msg(); }
		{{
			$$ = parser_make_expression (this_parser, PT_INDEX_PREFIX, $4, $6, $8);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_ARRAY_APPEND '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count_mod2 (this_parser, F_JSON_ARRAY_APPEND, $3, 3, 0, 1);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_ARRAY_INSERT '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count_mod2 (this_parser, F_JSON_ARRAY_INSERT, $3, 3, 0, 1);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_ARRAY_LEX '(' opt_expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_ARRAY, $3, 0, 0);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| JSON_CONTAINS '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_CONTAINS, $3, 2, 3);
                    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
	      }}
	| JSON_CONTAINS_PATH '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_CONTAINS_PATH, $3, 3, 0);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_DEPTH '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_DEPTH, $3, 1, 1);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_EXTRACT '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_EXTRACT, $3, 2, 0);
                    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_GET_ALL_PATHS '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_GET_ALL_PATHS, $3, 1, 1);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_INSERT '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count_mod2 (this_parser, F_JSON_INSERT, $3, 3, 0, 1);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_KEYS '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_KEYS, $3, 0, 2);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_LENGTH '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_LENGTH, $3, 1, 2);
                    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_MERGE '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_MERGE, $3, 2, 0);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_MERGE_PATCH '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_MERGE_PATCH, $3, 2, 0);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_MERGE_PRESERVE '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_MERGE, $3, 2, 0);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_OBJECT_LEX '(' opt_expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count_mod2 (this_parser, F_JSON_OBJECT, $3, 0, 0, 0);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_PRETTY '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_PRETTY, $3, 1, 1);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_QUOTE '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_QUOTE, $3, 1, 1);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_REMOVE '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_REMOVE, $3, 2, 0);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_REPLACE '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count_mod2 (this_parser, F_JSON_REPLACE, $3, 3, 0, 1);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_SET '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count_mod2 (this_parser, F_JSON_SET, $3, 3, 0, 1);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_SEARCH '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_SEARCH, $3, 3, 0);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_TYPE '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_TYPE, $3, 1, 1);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_UNQUOTE '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_UNQUOTE, $3, 1, 1);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | JSON_VALID '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_JSON_VALID, $3, 1, 1);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | simple_path_id RIGHT_ARROW CHAR_STRING
		{{
		    PT_NODE *matcher = parser_new_node (this_parser, PT_VALUE);
                    if (matcher != NULL)
                      {
                        matcher->type_enum = PT_TYPE_CHAR;
                        matcher->info.value.string_type = ' ';
                        matcher->info.value.data_value.str = pt_append_bytes (this_parser, NULL, $3, strlen ($3));
                        PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, matcher);
                      }
                    PT_NODE *first_arg = $1;
                    first_arg->next = matcher;
		    $$ = parser_make_expr_with_func (this_parser, F_JSON_EXTRACT, first_arg);
                    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
        | simple_path_id DOUBLE_RIGHT_ARROW CHAR_STRING
		{{
                    PT_NODE *matcher = parser_new_node (this_parser, PT_VALUE);
                    if (matcher != NULL)
                      {
                        matcher->type_enum = PT_TYPE_CHAR;
                        matcher->info.value.string_type = ' ';
                        matcher->info.value.data_value.str = pt_append_bytes (this_parser, NULL, $3, strlen ($3));
                        PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, matcher);
                      }
                    PT_NODE *first_arg = $1;
                    first_arg->next = matcher;
		    PT_NODE *extract_expr = parser_make_expr_with_func (this_parser, F_JSON_EXTRACT, first_arg);
		    $$ = parser_make_expr_with_func (this_parser, F_JSON_UNQUOTE, extract_expr);
                    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        | BENCHMARK '(' expression_list ')'
		{{
                    $$ = parser_make_func_with_arg_count (this_parser, F_BENCHMARK, $3, 2, 2);
		    PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| REGEXP_COUNT '(' expression_list ')'
		{{
			$$ = parser_make_func_with_arg_count (this_parser, F_REGEXP_COUNT, $3, 2, 4);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| REGEXP_INSTR '(' expression_list ')'
		{{
			$$ = parser_make_func_with_arg_count (this_parser, F_REGEXP_INSTR, $3, 2, 6);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| REGEXP_LIKE '(' expression_list ')'
		{{
			$$ = parser_make_func_with_arg_count (this_parser, F_REGEXP_LIKE, $3, 2, 3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| REGEXP_REPLACE '(' expression_list ')'
		{{
			$$ = parser_make_func_with_arg_count (this_parser, F_REGEXP_REPLACE, $3, 3, 6);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| REGEXP_SUBSTR '(' expression_list ')'
		{{
			$$ = parser_make_func_with_arg_count (this_parser, F_REGEXP_SUBSTR, $3, 2, 5);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

of_cume_dist_percent_rank_function
	: CUME_DIST
		{{
			$$ = PT_CUME_DIST;
		}}

	| PERCENT_RANK
		{{
			$$ = PT_PERCENT_RANK;
		}}
    ;

of_current_date
	: CURRENT_DATE
	| CURRENT_DATE
		{ push_msg(MSGCAT_SYNTAX_INVALID_CURRENT_DATE); }
	  '(' ')'
		{ pop_msg(); }
	;

of_current_time
	: CURRENT_TIME
	| CURRENT_TIME
		{ push_msg(MSGCAT_SYNTAX_INVALID_CURRENT_TIME); }
	  '(' ')'
		{ pop_msg(); }
	;

of_db_timezone_
	: DB_TIMEZONE
	| DB_TIMEZONE
	      { push_msg(MSGCAT_SYNTAX_INVALID_DB_TIMEZONE); }
	  '(' ')'
	      { pop_msg(); }
	;

of_session_timezone_
	: SESSION_TIMEZONE
	| SESSION_TIMEZONE
	      { push_msg(MSGCAT_SYNTAX_INVALID_SESSION_TIMEZONE); }
	  '('')'
	      { pop_msg(); }
	;

of_current_timestamps
	: CURRENT_TIMESTAMP
	| CURRENT_TIMESTAMP
		{ push_msg(MSGCAT_SYNTAX_INVALID_CURRENT_TIMESTAMP); }
	  '(' ')'
		{ pop_msg(); }
	| LOCALTIMESTAMP
	| LOCALTIMESTAMP
		{ push_msg(MSGCAT_SYNTAX_INVALID_LOCALTIMESTAMP); }
	  '(' ')'
		{ pop_msg(); }
	| LOCALTIME
	| LOCALTIME
		{ push_msg(MSGCAT_SYNTAX_INVALID_LOCALTIME); }
	  '(' ')'
		{ pop_msg(); }
	;

of_current_datetime
	: CURRENT_DATETIME
	| CURRENT_DATETIME
		{ push_msg(MSGCAT_SYNTAX_INVALID_CURRENT_DATETIME); }
	  '(' ')'
		{ pop_msg(); }
	;
of_users
	: CURRENT_USER
	| SYSTEM_USER
	| USER
	;

of_avg_max_etc
	: AVG
		{{
			$$ = PT_AVG;
		}}
	| Max
		{{
			$$ = PT_MAX;
		}}
	| Min
		{{
			$$ = PT_MIN;
		}}
	| SUM
		{{
			$$ = PT_SUM;
		}}
	| STDDEV
		{{
			$$ = PT_STDDEV;
		}}
	| STDDEV_POP
		{{
			$$ = PT_STDDEV_POP;
		}}
	| STDDEV_SAMP
		{{
			$$ = PT_STDDEV_SAMP;
		}}
	| VAR_POP
		{{
			$$ = PT_VAR_POP;
		}}
	| VAR_SAMP
		{{
			$$ = PT_VAR_SAMP;
		}}
	| VARIANCE
		{{
			$$ = PT_VARIANCE;
		}}
	| BIT_AND
		{{
			$$ = PT_AGG_BIT_AND;
		}}
	| BIT_OR
		{{
			$$ = PT_AGG_BIT_OR;
		}}
	| BIT_XOR
		{{
			$$ = PT_AGG_BIT_XOR;
		}}
	| MEDIAN
		{{
			$$ = PT_MEDIAN;
		}}
	;

of_analytic
	: AVG
		{{
			$$ = PT_AVG;
		}}
	| Max
		{{
			$$ = PT_MAX;
		}}
	| Min
		{{
			$$ = PT_MIN;
		}}
	| SUM
		{{
			$$ = PT_SUM;
		}}
	| STDDEV
		{{
			$$ = PT_STDDEV;
		}}
	| STDDEV_POP
		{{
			$$ = PT_STDDEV_POP;
		}}
	| STDDEV_SAMP
		{{
			$$ = PT_STDDEV_SAMP;
		}}
	| VAR_POP
		{{
			$$ = PT_VAR_POP;
		}}
	| VAR_SAMP
		{{
			$$ = PT_VAR_SAMP;
		}}
	| VARIANCE
		{{
			$$ = PT_VARIANCE;
		}}
	| NTILE
		{{
			$$ = PT_NTILE;
		}}
	| MEDIAN
		{{
			$$ = PT_MEDIAN;
		}}
	/* add other analytic functions here */
	;

of_analytic_first_last
	: FIRST_VALUE
		{{
			$$ = PT_FIRST_VALUE;
		}}
	| LAST_VALUE
		{{
			$$ = PT_LAST_VALUE;
		}}
	;

of_analytic_nth_value
	: NTH_VALUE
		{{
			$$ = PT_NTH_VALUE;
		}}
	;

of_analytic_lead_lag
	: LEAD
		{{
			$$ = PT_LEAD;
		}}
	| LAG
		{{
			$$ = PT_LAG;
		}}
	/* functions that use other row values */
	;

of_percentile
	: PERCENTILE_CONT
		{{
			$$ = PT_PERCENTILE_CONT;
		}}
	| PERCENTILE_DISC
		{{
			$$ = PT_PERCENTILE_DISC;
		}}
	;

of_analytic_no_args
	: ROW_NUMBER
		{{
			$$ = PT_ROW_NUMBER;
		}}
	| RANK
		{{
			$$ = PT_RANK;
		}}
	| DENSE_RANK
		{{
			$$ = PT_DENSE_RANK;
		}}
	| CUME_DIST
		{{
			$$ = PT_CUME_DIST;
		}}
	| PERCENT_RANK
		{{
			$$ = PT_PERCENT_RANK;
		}}
	/* add other analytic functions here */
	;

of_distinct_unique
	: DISTINCT
	| UNIQUE
	;

opt_group_concat_separator
	: /* empty */
		{{
			$$ = NULL;
		}}
	| SEPARATOR char_string
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SEPARATOR bit_string_literal
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_agg_order_by
	: /* empty */
		{{
			$$ = NULL;
		}}
	| ORDER BY sort_spec
		{{
			$$ = $3;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_analytic_from_last
	: /* empty */
		{{
			$$ = false;
		}}
	| FROM FIRST
		{{
			$$ = false;
		}}
	| FROM LAST
		{{
			$$ = true;
		}}
	;

opt_analytic_ignore_nulls
	: /* empty */
		{{
			$$ = false;
		}}
	| RESPECT NULLS
		{{
			$$ = false;
		}}
	| IGNORE_ NULLS
		{{
			$$ = true;
		}}
	;

opt_analytic_partition_by
	: /* empty */
		{{
			$$ = NULL;
		}}
	| PARTITION BY sort_spec_list
		{{
			PT_NODE *list;
			$$ = $3;

			for (list = $3; list != NULL; list = list->next)
			  {
			    if (list->info.sort_spec.expr != NULL)
			      {
				list->info.sort_spec.expr->flag.do_not_fold = true;
			      }
			  }

			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_over_analytic_partition_by
	: /* empty */
		{{
			is_analytic_function = false;
			$$ = NULL;
		}}
	| OVER '(' opt_analytic_partition_by ')'
		{{
			is_analytic_function = true;
			$$= $3;
		}}
	;

opt_analytic_order_by
	: /* empty */
		{{
			$$ = NULL;
		}}
	| ORDER BY sort_spec_list
		{{
			PT_NODE *list;
			$$ = $3;

			for (list = $3; list != NULL; list = list->next)
			  {
			    if (list->info.sort_spec.expr != NULL)
			      {
				list->info.sort_spec.expr->flag.do_not_fold = true;
			      }
			  }
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

of_leading_trailing_both
	: LEADING_
		{{
			$$ = PT_LEADING;
		}}
	| TRAILING_
		{{
			$$ = PT_TRAILING;
		}}
	| BOTH_
		{{
			$$ = PT_BOTH;
		}}
	;

case_expr
	: NULLIF '(' expression_ ',' expression_ ')'
		{{
			$$ = parser_make_expression (this_parser, PT_NULLIF, $3, $5, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| COALESCE '(' expression_list ')'
		{{
			PT_NODE *prev, *expr, *arg, *tmp;
			int count = parser_count_list ($3);
			int args_max = pt_nesting_depth_list_max ($3);
			int i;
			arg = $3;

			expr = parser_new_node (this_parser, PT_EXPR);
			if (expr)
			  {
			    expr->info.expr.op = PT_COALESCE;
			    expr->info.expr.arg1 = arg;
			    expr->info.expr.arg2 = NULL;
			    expr->info.expr.arg3 = NULL;
			    expr->info.expr.continued_case = 1;
			  }

			PICE (expr);
			prev = expr;

			if (count > 1)
			  {
			    tmp = arg;
			    arg = arg->next;
			    tmp->next = NULL;
			    if (prev)
			      prev->info.expr.arg2 = arg;
			    PICE (prev);
			  }
			for (i = 3; i <= count; i++)
			  {
			    tmp = arg;
			    arg = arg->next;
			    tmp->next = NULL;

			    expr = parser_new_node (this_parser, PT_EXPR);
			    if (expr)
			      {
				expr->info.expr.op = PT_COALESCE;
				expr->info.expr.arg1 = prev;
				expr->info.expr.arg2 = arg;
				expr->info.expr.arg3 = NULL;
				expr->info.expr.continued_case = 1;
			      }
			    if (prev && prev->info.expr.continued_case >= 1)
			      prev->info.expr.continued_case++;
			    PICE (expr);
			    prev = expr;
			  }

			if (expr->info.expr.arg2 == NULL)
			  {
			    expr->info.expr.arg2 = parser_new_node (this_parser, PT_VALUE);

			    if (expr->info.expr.arg2)
			      {
				    expr->info.expr.arg2->type_enum = PT_TYPE_NULL;
				    expr->info.expr.arg2->flag.is_hidden_column = 1;
				    expr->info.expr.arg2->flag.is_added_by_parser = 1;
			      }
			  }

			/* the argument list desugared into a count-deep chain */
			pt_set_guarded_nesting_depth (this_parser, expr, count + args_max);

			$$ = expr;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CASE expression_ simple_when_clause_list opt_else_expr END
		{{
			int i;
			PT_NODE *case_oper = $2;
			PT_NODE *node, *prev, *tmp, *curr, *p;

			int count = parser_count_list ($3);
			int when_max = pt_nesting_depth_list_max ($3);
			int oper_depth = ($2 != NULL) ? $2->nesting_depth : 0;
			node = prev = $3;
			if (node)
			  node->info.expr.continued_case = 0;

			tmp = $3;
			do
			  {
			    (tmp->info.expr.arg3)->info.expr.arg1 =
			      parser_copy_tree_list (this_parser, case_oper);
			  }
			while ((tmp = tmp->next))
			  ;

			curr = node;
			for (i = 2; i <= count; i++)
			  {
			    curr = curr->next;
			    if (curr)
			      curr->info.expr.continued_case = 1;
			    if (prev)
			      prev->info.expr.arg2 = curr;	/* else res */
			    PICE (prev);
			    prev->next = NULL;
			    prev = curr;
			  }

			p = $4;
			if (prev)
			  prev->info.expr.arg2 = p;
			PICE (prev);

			if (prev && !prev->info.expr.arg2)
			  {
			    p = parser_new_node (this_parser, PT_VALUE);
			    if (p)
			      {
				    p->type_enum = PT_TYPE_NULL;
				    p->flag.is_added_by_parser = 1;
			      }
			    prev->info.expr.arg2 = p;
			    PICE (prev);
			  }

			if (case_oper)
			  parser_free_node (this_parser, case_oper);

			/* when-list desugared into a count-deep chain, with a copy of the
			 * case operand under each when */
			pt_set_guarded_nesting_depth (this_parser, node, count + when_max + oper_depth);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CASE searched_when_clause_list opt_else_expr END
		{{
			int i;
			PT_NODE *node, *prev, *curr, *p;

			int count = parser_count_list ($2);
			int when_max = pt_nesting_depth_list_max ($2);
			node = prev = $2;
			if (node)
			  node->info.expr.continued_case = 0;

			curr = node;
			for (i = 2; i <= count; i++)
			  {
			    curr = curr->next;
			    if (curr)
			      curr->info.expr.continued_case = 1;
			    if (prev)
			      prev->info.expr.arg2 = curr;	/* else res */
			    PICE (prev);
			    prev->next = NULL;
			    prev = curr;
			  }

			p = $3;
			if (prev)
			  prev->info.expr.arg2 = p;
			PICE (prev);

			if (prev && !prev->info.expr.arg2)
			  {
			    p = parser_new_node (this_parser, PT_VALUE);
			    if (p)
			      {
				    p->type_enum = PT_TYPE_NULL;
				    p->flag.is_added_by_parser = 1;
			      }
			    prev->info.expr.arg2 = p;
			    PICE (prev);
			  }

			/* when-list desugared into a count-deep chain */
			pt_set_guarded_nesting_depth (this_parser, node, count + when_max);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_else_expr
	: /* empty */
		{{
			$$ = NULL;
		}}
	| ELSE expression_
		{{
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

simple_when_clause_list
	: simple_when_clause_list simple_when_clause
		{{
			$$ = parser_make_link ($1, $2);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| simple_when_clause
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

simple_when_clause
	: WHEN expression_ THEN expression_
		{{
			PT_NODE *node, *p, *q;
			p = $2;
			node = parser_new_node (this_parser, PT_EXPR);
			if (node)
			  {
			    node->info.expr.op = PT_CASE;
			    node->info.expr.qualifier = PT_SIMPLE_CASE;
			    q = parser_new_node (this_parser, PT_EXPR);
			    if (q)
			      {
				q->info.expr.op = PT_EQ;
				q->info.expr.arg2 = p;
				node->info.expr.arg3 = q;
				PICE (q);
			      }
			    pt_set_guarded_nesting_depth (this_parser, q,
							  1 + pt_nesting_depth_max3 ($2, NULL, NULL));
			  }

			p = $4;
			if (node)
			  node->info.expr.arg1 = p;
			PICE (node);
			pt_set_guarded_nesting_depth (this_parser, node,
						      2 + pt_nesting_depth_max3 ($2, $4, NULL));

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

searched_when_clause_list
	: searched_when_clause_list searched_when_clause
		{{
			$$ = parser_make_link ($1, $2);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| searched_when_clause
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

searched_when_clause
	: WHEN search_condition THEN expression_
		{{
			PT_NODE *node, *p;
			node = parser_new_node (this_parser, PT_EXPR);
			if (node)
			  {
			    node->info.expr.op = PT_CASE;
			    node->info.expr.qualifier = PT_SEARCHED_CASE;
			  }

			p = $2;
			if (node)
			  node->info.expr.arg3 = p;
			PICE (node);

			p = $4;
			if (node)
			  node->info.expr.arg1 = p;
			PICE (node);
			pt_set_guarded_nesting_depth (this_parser, node,
						      1 + pt_nesting_depth_max3 ($2, $4, NULL));

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


extract_expr
	: EXTRACT '(' datetime_field FROM expression_ ')'
		{{
			PT_NODE *tmp;
			tmp = parser_make_expression (this_parser, PT_EXTRACT, $5, NULL, NULL);
			if (tmp)
			  tmp->info.expr.qualifier = $3;
			$$ = tmp;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

adddate_name
	: DATE_ADD
	| ADDDATE
	;

subdate_name
	: DATE_SUB
	| SUBDATE
	;

datetime_field
	: YEAR_
		{{
			$$ = PT_YEAR;
		}}
	| MONTH_
		{{
			$$ = PT_MONTH;
		}}
	| DAY_
		{{
			$$ = PT_DAY;
		}}
	| HOUR_
		{{
			$$ = PT_HOUR;
		}}
	| MINUTE_
		{{
			$$ = PT_MINUTE;
		}}
	| SECOND_
		{{
			$$ = PT_SECOND;
		}}
	| MILLISECOND_
		{{
			$$ = PT_MILLISECOND;
		}}
	| WEEK
		{{
			$$ = PT_WEEK;
		}}
	| QUARTER
		{{
			$$ = PT_QUARTER;
    		}}
        | SECOND_MILLISECOND
		{{
			$$ = PT_SECOND_MILLISECOND;
    		}}
	| MINUTE_MILLISECOND
		{{
			$$ = PT_MINUTE_MILLISECOND;
    		}}
	| MINUTE_SECOND
		{{
			$$ = PT_MINUTE_SECOND;
    		}}
	| HOUR_MILLISECOND
		{{
			$$ = PT_HOUR_MILLISECOND;
    		}}
	| HOUR_SECOND
		{{
			$$ = PT_HOUR_SECOND;
    		}}
	| HOUR_MINUTE
		{{
			$$ = PT_HOUR_MINUTE;
    		}}
	| DAY_MILLISECOND
		{{
			$$ = PT_DAY_MILLISECOND;
    		}}
	| DAY_SECOND
		{{
			$$ = PT_DAY_SECOND;
    		}}
	| DAY_MINUTE
		{{
			$$ = PT_DAY_MINUTE;
    		}}
	| DAY_HOUR
		{{
			$$ = PT_DAY_HOUR;
    		}}
	| YEAR_MONTH
		{{
			$$ = PT_YEAR_MONTH;
    		}}
	;

opt_on_target
	: /* empty */
		{{
			$$ = NULL;
		}}
	| ON_ primary
		{{
                        if( $2 == NULL ||  ($2->node_type == PT_VALUE && PT_IS_NULL_NODE($2)))
                          {
                            PT_ERRORm (this_parser, NULL, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_METH_TARGET_NOT_OBJ);
                          }
			$$ = $2;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

generic_function
	: identifier '(' opt_expression_list ')' opt_on_target
		{{
			PT_NODE *node = NULL;

			if ($5 == NULL)
			  {
			    node = parser_keyword_func ($1->info.name.original, $3);
			  }

			if (node == NULL)
			  {
			    node = parser_new_node (this_parser, PT_METHOD_CALL);

			    if (node)
			      {
				node->info.method_call.method_name = $1;
				node->info.method_call.arg_list = $3;
				node->info.method_call.on_call_target = $5;
				node->info.method_call.call_or_expr = PT_IS_MTHD_EXPR;
			      }

                              if ($5 != NULL && pwd_info.parser_call_check && pwd_info.method_password_arg_idx != 0)
                              {
                                 pt_add_password_offset(pwd_info.pwd_start_offset, pwd_info.pwd_end_offset, pwd_info.pwd_comma_offset, en_none_password);
                              }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

routine_name_for_call
	: procedure_or_function_name
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| identifier DOT identifier DOT identifier
		{{
			/* <user>.<package>.<routine>, held whole as the unique name of a package routine is */
			PT_NODE *user = $1;
			PT_NODE *pkg = $3;
			PT_NODE *name = $5;

			if (user && pkg && name)
			  {
			    char *full_name = pt_append_string (this_parser, user->info.name.original, ".");
			    full_name = pt_append_string (this_parser, full_name, pkg->info.name.original);
			    full_name = pt_append_string (this_parser, full_name, ".");
			    full_name = pt_append_string (this_parser, full_name, name->info.name.original);
			    name->info.name.original = full_name;
			    parser_free_tree (this_parser, user);
			    parser_free_tree (this_parser, pkg);
			  }

			$$ = name;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

generic_function_for_call        
	: routine_name_for_call
        {
            if (pwd_info.parser_call_check)
            {
                if (strcasecmp($1->info.name.original, "set_password")==0)
                    pwd_info.method_password_arg_idx = 1;
                else if (strcasecmp($1->info.name.original, "add_user")==0)    
                   pwd_info.method_password_arg_idx = 2;
                else if (strcasecmp($1->info.name.original, "login")==0)    
                    pwd_info.method_password_arg_idx = 2;
                else
                    pwd_info.method_password_arg_idx = 0;
            }
        }
        '(' opt_expression_list_for_call ')' opt_on_target
		{{
			PT_NODE *node = NULL;

			if ($6 == NULL)
			  {
			    node = parser_keyword_func ($1->info.name.original, $4);
			  }

			if (node == NULL)
			  {
			    node = parser_new_node (this_parser, PT_METHOD_CALL);

			    if (node)
			      {
				node->info.method_call.method_name = $1;
				node->info.method_call.arg_list = $4;
				node->info.method_call.on_call_target = $6;
                                if (node->info.method_call.on_call_target != NULL)
				  {
				    PT_NAME_INFO_CLEAR_FLAG (node->info.method_call.method_name, PT_NAME_INFO_USER_SPECIFIED);
				  }
				else
				  {
				    if (node->info.method_call.arg_list != NULL && node->info.method_call.arg_list->node_type == PT_NAME && node->info.method_call.arg_list->info.name.meta_class == PT_META_CLASS)
				      {
					PT_NAME_INFO_CLEAR_FLAG (node->info.method_call.method_name, PT_NAME_INFO_USER_SPECIFIED);
				      }
				  }
				node->info.method_call.call_or_expr = PT_IS_MTHD_EXPR;
			      }

                              if ($6 != NULL && pwd_info.parser_call_check && pwd_info.method_password_arg_idx != 0)
                              {
                                 pt_add_password_offset(pwd_info.pwd_start_offset, pwd_info.pwd_end_offset, pwd_info.pwd_comma_offset, en_none_password);
                              }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

generic_function_id
	: generic_function
		{{
			PT_NODE *node = $1;

			if (node && node->node_type == PT_METHOD_CALL)
			  {
			    if (!node->info.method_call.on_call_target)
			      {
				const char *callee;
				PT_NODE *name = node->info.method_call.method_name;
				PT_NODE *func_node = NULL;

				/* create new PT_FUNCTION node */
				func_node = parser_new_node (this_parser, PT_FUNCTION);
				if (func_node)
				  {
				    func_node->info.function.arg_list = node->info.method_call.arg_list;
				    func_node->info.function.function_type = PT_GENERIC;
				    callee = (name ? name->info.name.original : "");
				    func_node->info.function.generic_name = callee;

				    /* free previous PT_METHOD_CALL node */
				    node->info.method_call.arg_list = NULL;
				    node->info.method_call.method_name = NULL;
				    parser_free_node (this_parser, node);

				    node = func_node;
				  }
			      }

			    parser_cannot_prepare = true;
			    parser_has_other_prepare_blocker = true;
			    parser_cannot_cache = true;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_expression_list
	: /* empty */
		{{
			$$ = NULL;
		}}
	| expression_list
		{{
                        
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_expression_list_for_call
       : /* empty */
		{{
			$$ = NULL;
		}}
	| expression_list_for_call
		{{
                        
                         if ((pwd_info.method_password_arg_idx == 2) && (pwd_info.pwd_start_offset == -1 && pwd_info.pwd_end_offset == -1))
                         {
                            pwd_info.pwd_start_offset = @$.buffer_pos;
                            pwd_info.pwd_end_offset = pwd_info.pwd_start_offset;
                            pwd_info.pwd_comma_offset = true;
                         }

			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

table_set_function_call
	: SET subquery
		{{
			PT_NODE *func_node;
			func_node = parser_new_node (this_parser, PT_FUNCTION);
			if (func_node)
			  {
			    func_node->info.function.arg_list = $2;
			    func_node->info.function.function_type = F_TABLE_SET;
			  }
			$$ = func_node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| SEQUENCE subquery
		{{
			PT_NODE *func_node;
			func_node = parser_new_node (this_parser, PT_FUNCTION);
			if (func_node)
			  {
			    func_node->info.function.arg_list = $2;
			    func_node->info.function.function_type = F_TABLE_SEQUENCE;
			  }
			$$ = func_node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| LIST subquery
		{{
			PT_NODE *func_node;
			func_node = parser_new_node (this_parser, PT_FUNCTION);
			if (func_node)
			  {
			    func_node->info.function.arg_list = $2;
			    func_node->info.function.function_type = F_TABLE_SEQUENCE;
			  }
			$$ = func_node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| MULTISET subquery
		{{
			PT_NODE *func_node;
			func_node = parser_new_node (this_parser, PT_FUNCTION);
			if (func_node)
			  {
			    func_node->info.function.arg_list = $2;
			    func_node->info.function.function_type = F_TABLE_MULTISET;
			  }
			$$ = func_node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

search_condition
	: search_condition OR boolean_term_xor
		{{
			PT_NODE *arg1 = pt_check_non_logical_expr(this_parser, $1);
			PT_NODE *arg2 = pt_check_non_logical_expr(this_parser, $3);
			$$ = parser_make_expression (this_parser, PT_OR, arg1, arg2, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| boolean_term_xor
		{{
			$$ = pt_check_non_logical_expr(this_parser, $1);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

boolean_term_xor
	: boolean_term_xor XOR boolean_term_is
		{{
			PT_NODE *arg1 = pt_check_non_logical_expr(this_parser, $1);
			PT_NODE *arg2 = pt_check_non_logical_expr(this_parser, $3);
			$$ = parser_make_expression (this_parser, PT_XOR, arg1, arg2, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| boolean_term_is
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

boolean_term_is
	: boolean_term_is is_op boolean
		{{
	                PT_NODE *arg = pt_check_non_logical_expr(this_parser, $1);
			$$ = parser_make_expression (this_parser, $2, arg, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| boolean_term
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

is_op
	: IS NOT
		{{
			$$ = PT_IS_NOT;
		}}
	| IS
		{{
			$$ = PT_IS;
		}}
	;

boolean_term
	: boolean_term AND boolean_factor
		{{
			PT_NODE *arg1 = pt_check_non_logical_expr(this_parser, $1);
			PT_NODE *arg2 = pt_check_non_logical_expr(this_parser, $3);
			$$ = parser_make_expression (this_parser, PT_AND, arg1, arg2, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| boolean_factor
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

boolean_factor
	: NOT predicate
		{{
			PT_NODE *arg = pt_check_non_logical_expr(this_parser, $2);
			$$ = parser_make_expression (this_parser, PT_NOT, arg, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '!' predicate
		{{
			PT_NODE *arg = pt_check_non_logical_expr(this_parser, $2);
			$$ = parser_make_expression (this_parser, PT_NOT, arg, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| predicate
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

predicate
	: EXISTS expression_
		{{
			$$ = parser_make_expression (this_parser, PT_EXISTS, $2, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

predicate_expression
	: predicate_expr_sub
		{{
			PT_JOIN_TYPE join_type = parser_top_join_type ();
			if (join_type == PT_JOIN_RIGHT_OUTER)
			  parser_restore_wjc ();
		}}
	  opt_paren_plus
		{{
			PT_JOIN_TYPE join_type = parser_pop_join_type ();
			PT_NODE *e, *attr;

			if ($3)
			  {
			    if (join_type == PT_JOIN_RIGHT_OUTER)
			      join_type = PT_JOIN_FULL_OUTER;
			    else
			      join_type = PT_JOIN_LEFT_OUTER;
			  }

			/*
			 * marking Oracle style left/right outer join operator
			 *
			 * Oracle style outer join support: convert to ANSI standard style
			 * only permit the following predicate
			 *
			 * 'single_column(+) op expression_'
			 * 'expression_   op single_column(+)'
			 */

			e = $1;

			if (join_type != PT_JOIN_NONE)
			  {
			    if (e && e->node_type == PT_EXPR)
			      {
				switch (join_type)
				  {
				  case PT_JOIN_LEFT_OUTER:
				    attr = e->info.expr.arg2;
				    break;
				  case PT_JOIN_RIGHT_OUTER:
				    attr = e->info.expr.arg1;
				    break;
				  case PT_JOIN_FULL_OUTER:
				    PT_ERROR (this_parser, e,
					      "a predicate may reference only one outer-joined table");
				    attr = NULL;
				    break;
				  default:
				    PT_ERROR (this_parser, e, "check syntax at '(+)'");
				    attr = NULL;
				    break;
				  }

				if (attr)
				  {
				    while (attr->node_type == PT_DOT_)
				      attr = attr->info.dot.arg2;

				    if (attr->node_type == PT_NAME)
				      {
					switch (join_type)
					  {
					  case PT_JOIN_LEFT_OUTER:
					    PT_EXPR_INFO_SET_FLAG (e, PT_EXPR_INFO_LEFT_OUTER);
					    parser_found_Oracle_outer = true;
					    break;
					  case PT_JOIN_RIGHT_OUTER:
					    PT_EXPR_INFO_SET_FLAG (e, PT_EXPR_INFO_RIGHT_OUTER);
					    parser_found_Oracle_outer = true;
					    break;
					  default:
					    break;
					  }
				      }
				    else
				      {
					PT_ERROR (this_parser, e,
						  "'(+)' operator can be applied only to a column, not to an arbitary expression");
				      }
				  }
			      }
			  }				/* if (join_type != PT_JOIN_INNER) */

			$$ = e;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


predicate_expr_sub
	: pred_lhs comp_op normal_expression
		{{
			PT_NODE *e, *opd1, *opd2, *subq, *t;
			PT_OP_TYPE op;
			bool found_paren_set_expr = false;
			int lhs_cnt, rhs_cnt = 0;
			bool found_match = false;

			opd2 = $3;
			e = parser_make_expression (this_parser, $2, $1, NULL, NULL);

			if (e && !pt_has_error (this_parser))
			  {

			    e->info.expr.arg2 = opd2;
			    opd1 = e->info.expr.arg1;
			    op = e->info.expr.op;

			    /* convert parentheses set expr value into sequence */
			    if (opd1)
			      {
				if (opd1->node_type == PT_VALUE &&
				    opd1->type_enum == PT_TYPE_EXPR_SET)
				  {
				    opd1->type_enum = PT_TYPE_SEQUENCE;
				    found_paren_set_expr = true;
				  }
				else if (PT_IS_QUERY_NODE_TYPE (opd1->node_type))
				  {
				    if ((subq = pt_get_subquery_list (opd1)) && subq->next == NULL)
				      {
					/* single-column subquery */
				      }
				    else
				      {
					if (subq)
					  {
					    /* If not PT_TYPE_STAR */
					    pt_select_list_to_one_col (this_parser, opd1, true);
					  }
					found_paren_set_expr = true;
				      }
				  }
			      }
			    if (opd2)
			      {
				if (opd2->node_type == PT_VALUE &&
				    opd2->type_enum == PT_TYPE_EXPR_SET)
				  {
				    opd2->type_enum = PT_TYPE_SEQUENCE;
				    found_paren_set_expr = true;
				  }
				else if (PT_IS_QUERY_NODE_TYPE (opd2->node_type))
				  {
				    if ((subq = pt_get_subquery_list (opd2)) && subq->next == NULL)
				      {
					/* single-column subquery */
				      }
				    else
				      {
					if (subq)
					  {
					    /* If not PT_TYPE_STAR */
					    pt_select_list_to_one_col (this_parser, opd2, true);
					  }
					found_paren_set_expr = true;
				      }
				  }
			      }
                              if (found_paren_set_expr == true)
                              {
                                /* expression number check */
                                if ((lhs_cnt = pt_get_expression_count (opd1)) < 0)
                                  {
                                    found_match = true;
                                  }
                                else
                                  {
                                    for (t = opd2; t; t = t->next)
                                      {
                                        rhs_cnt = pt_get_expression_count (t);
                                        if ((rhs_cnt < 0) || (lhs_cnt == rhs_cnt))
                                          {
                                            /* can not check negative rhs_cnt. go ahead */
                                            found_match = true;
                                            break;
                                          }
                                      }
                                  }

                                if (found_match == false)
                                  {
                                    PT_ERRORmf2 (this_parser, e, MSGCAT_SET_PARSER_SEMANTIC,
                                                 MSGCAT_SEMANTIC_ATT_CNT_COL_CNT_NE,
                                                 lhs_cnt, rhs_cnt);
                                  }
                              }
			    if (op == PT_EQ || op == PT_NE || op == PT_GT || op == PT_GE || op == PT_LT || op == PT_LE)
			      {
				/* expression number check */
				if (found_paren_set_expr == true &&
				    pt_check_set_count_set (this_parser, opd1, opd2))
				  {
				    /* rewrite parentheses set expr equi-comparions predicate
				     * as equi-comparison predicates tree of each elements.
				     * for example, (a, b) = (x, y) -> a = x and b = y
				     */
				    if (op == PT_EQ && pt_is_set_type (opd1) && pt_is_set_type (opd2))
				      {
					e = pt_rewrite_set_eq_set (this_parser, e);
				      }
				  }
				/* mark as single tuple list */
				if (PT_IS_QUERY_NODE_TYPE (opd1->node_type))
				  {
				    opd1->info.query.flag.single_tuple = 1;
				  }
				if (PT_IS_QUERY_NODE_TYPE (opd2->node_type))
				  {
				    opd2->info.query.flag.single_tuple = 1;
				  }
			      }
			    else
			      {
				if (found_paren_set_expr == true)
				  {			/* operator check */
				    PT_ERRORf (this_parser, e,
					       "check syntax at %s, illegal operator.",
					       pt_show_binopcode (op));
				  }
			      }
			  }				/* if (e) */
			PICE (e);

			$$ = e;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| pred_lhs like_op normal_expression ESCAPE escape_literal
		{{
			PT_NODE *esc = parser_make_expression (this_parser, PT_LIKE_ESCAPE, $3, $5, NULL);
			PT_NODE *node = parser_make_expression (this_parser, $2, $1, esc, NULL);
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| pred_lhs like_op normal_expression
		{{
 			if (prm_get_bool_value (PRM_ID_REQUIRE_LIKE_ESCAPE_CHARACTER)
 			    && prm_get_bool_value (PRM_ID_NO_BACKSLASH_ESCAPES))
 			  {
 			    PT_ERRORmf2 (this_parser, $1, MSGCAT_SET_PARSER_SEMANTIC,
 			                 MSGCAT_SEMANTIC_ESCAPE_CHAR_REQUIRED,
 			                 prm_get_name (PRM_ID_REQUIRE_LIKE_ESCAPE_CHARACTER),
 			                 prm_get_name (PRM_ID_NO_BACKSLASH_ESCAPES));
 			  }
			$$ = parser_make_expression (this_parser, $2, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| pred_lhs rlike_op normal_expression
		{{
			/* case sensitivity flag */
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->type_enum = PT_TYPE_INTEGER;
			    node->info.value.data_value.i =
			      ($2 == PT_RLIKE_BINARY || $2 == PT_NOT_RLIKE_BINARY ? 1 : 0);

			    $$ = parser_make_expression (this_parser, $2, $1, $3, node);
			  }
			else
			  {
			    $$ = NULL;
			  }
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| pred_lhs null_op
		{{
			$$ = parser_make_expression (this_parser, $2, $1, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| pred_lhs set_op normal_expression
		{{
			$$ = parser_make_expression (this_parser, $2, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| pred_lhs between_op normal_expression AND normal_expression
		{{
			PT_NODE *node = parser_make_expression (this_parser, PT_BETWEEN_AND, $3, $5, NULL);
			$$ = parser_make_expression (this_parser, $2, $1, node, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| pred_lhs in_op in_pred_operand
		{{
			PT_NODE *node = parser_make_expression (this_parser, $2, $1, NULL, NULL);
			PT_NODE *t = CONTAINER_AT_1 ($3);
			bool is_paren = (bool)TO_NUMBER (CONTAINER_AT_0 ($3));
			int lhs_cnt, rhs_cnt = 0;
			PT_NODE *v, *lhs, *rhs, *subq;
			bool found_match = false;
			bool lhs_found_paren_set_expr = false;
			bool rhs_found_paren_set_expr = false;

			PARSER_SAVE_ERR_CONTEXT (node, @$.buffer_pos)
			if (node)
			  {
			    lhs = node->info.expr.arg1;
			    /* convert lhs parentheses set expr value into
			     * sequence value */
			    if (lhs)
			      {
				if (lhs->node_type == PT_VALUE && lhs->type_enum == PT_TYPE_EXPR_SET)
				  {
				    lhs->type_enum = PT_TYPE_SEQUENCE;
				    lhs_found_paren_set_expr = true;
				  }
				else if (PT_IS_QUERY_NODE_TYPE (lhs->node_type))
				  {
				    if ((subq = pt_get_subquery_list (lhs)) && subq->next == NULL)
				      {
					/* single column subquery */
				      }
				    else
				      {
					if (subq)
                                          {
                                            /* If not PT_TYPE_STAR */
                                            pt_select_list_to_one_col (this_parser, lhs, true);     
                                          }                                        
                                        lhs_found_paren_set_expr = true;
				      }
				  }
			      }

			    if (is_paren == true)
			      {				/* convert to multi-set */
				v = parser_new_node (this_parser, PT_VALUE);
				if (v)
				  {
				    v->info.value.data_value.set = t;
				    v->type_enum = PT_TYPE_MULTISET;
				  }			/* if (v) */
				node->info.expr.arg2 = v;
				rhs_found_paren_set_expr = true;
			      }
			    else
			      {
				/* convert subquery-starting parentheses set expr
				 * ( i.e., {subquery, x, y, ...} ) into multi-set */
				if (t->node_type == PT_VALUE && t->type_enum == PT_TYPE_EXPR_SET)
				  {
				    is_paren = true;	/* mark as parentheses set expr */
				    t->type_enum = PT_TYPE_MULTISET;
				    rhs_found_paren_set_expr = true;
				  }
				node->info.expr.arg2 = t;
			      }

			    rhs = node->info.expr.arg2;
			    if (is_paren == true)
			      {
				rhs = rhs->info.value.data_value.set;
			      }
			    else if (rhs->node_type == PT_VALUE
				     && !(PT_IS_COLLECTION_TYPE (rhs->type_enum)
					  || rhs->type_enum == PT_TYPE_EXPR_SET))
			      {
				PT_ERRORmf2 (this_parser, rhs, MSGCAT_SET_PARSER_SYNTAX,
					     MSGCAT_SYNTAX_ERROR_MSG1,
					     pt_show_binopcode ($2),
					     "SELECT or '('");
			      }

			    /* for each rhs elements, convert parentheses
			     * set expr value into sequence value */
			    for (t = rhs; t; t = t->next)
			      {
				if (t->node_type == PT_VALUE && t->type_enum == PT_TYPE_EXPR_SET)
				  {
				    t->type_enum = PT_TYPE_SEQUENCE;
				    rhs_found_paren_set_expr = true;
				  }
				else if (PT_IS_QUERY_NODE_TYPE (t->node_type))
				  {
				    if ((subq = pt_get_subquery_list (t)) && subq->next == NULL)
				      {
					/* single column subquery */
				      }
				    else
				      {
                                        if (subq)
                                          {
                                            /* If not PT_TYPE_STAR */
                                            pt_select_list_to_one_col (this_parser, t, true);
                                          }
					rhs_found_paren_set_expr = true;
				      }
				  }
			      }
			    if (rhs_found_paren_set_expr && lhs_found_paren_set_expr)
			      {
				/* expression number check */
				if ((lhs_cnt = pt_get_expression_count (lhs)) < 0)
				  {
				    found_match = true;
				  }
				else
				  {
				    for (t = rhs; t; t = t->next)
				      {
					if (!PT_IS_QUERY_NODE_TYPE (t->node_type))
					  {
					    if (pt_is_set_type (t))
					      {
						if (pt_is_set_type (t->info.value.data_value.set))
						  {
						    /* syntax error case : (a,b) in ((1,1),((2,2),(3,3)) */
						    found_match = false;
						    rhs_cnt = 0;
						    break;
						  }
					      }
					    else
					      {
						/* syntax error case : (a,b) in ((1,1),2) */
						found_match = false;
						rhs_cnt = 0;
						break;
					      }
					  }
					rhs_cnt = pt_get_expression_count (t);
					if (rhs_cnt < 0)
					  {
					    /* can not check negative rhs_cnt. go ahead */
					    found_match = true;
					    break;
					  }
					else if (lhs_cnt != rhs_cnt)
					  {
					    found_match = false;
					    break;
					  }
					else
					  {
					    found_match = true;
					  }
				      }
				  }

				if (found_match)
				  {
				    lhs->flag.is_paren = true;
				  }
				else
				  {
				    PT_ERRORmf2 (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
						 MSGCAT_SEMANTIC_ATT_CNT_COL_CNT_NE,
						 lhs_cnt, rhs_cnt);
				  }
			      }
			  }
			rhs = node->info.expr.arg2;
			if (PT_IS_COLLECTION_TYPE (rhs->type_enum) && rhs->info.value.data_value.set
			    && rhs->info.value.data_value.set->next == NULL)
			  {
			    /* only one element in set. convert expr as EQ/NE expr. */
			    PT_NODE *new_arg2;

			    new_arg2 = rhs->info.value.data_value.set;

			    /* free arg2 */
			    rhs->info.value.data_value.set = NULL;
			    parser_free_tree (this_parser, node->info.expr.arg2);

			    /* rewrite arg2 */
			    node->info.expr.arg2 = new_arg2;
			    node->info.expr.op = (node->info.expr.op == PT_IS_IN) ? PT_EQ : PT_NE;
			    if (node->info.expr.op == PT_EQ)
			      {
				node = pt_rewrite_set_eq_set (this_parser, node);
			      }
			  }

			$$ = node;
		}}
	;
	| pred_lhs RANGE_ '(' range_list ')'
		{{
			$$ = parser_make_expression (this_parser, PT_RANGE, $1, $4, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| pred_lhs IdName
		{{
			PT_ERRORm (this_parser, $1, MSGCAT_SET_PARSER_SYNTAX,
				    MSGCAT_SYNTAX_INVALID_RELATIONAL_OP);
		}}
	;

pred_lhs
	: normal_expression opt_paren_plus
		{{
			PT_JOIN_TYPE join_type = PT_JOIN_NONE;

			if ($2)
			  {
			    join_type = PT_JOIN_RIGHT_OUTER;
			    parser_save_and_set_wjc (1);
			  }
			parser_push_join_type (join_type);

			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_paren_plus
	: /* empty */
		{{
			$$ = 0;
		}}
	| paren_plus
		{{
			$$ = 1;
		}}
	;

comp_op
	:  '=' opt_of_all_some_any
		{{
			switch ($2)
			  {
			  case 0:
			    $$ = PT_EQ;
			    break;
			  case 1:
			    $$ = PT_EQ_ALL;
			    break;
			  case 2:
			    $$ = PT_EQ_SOME;
			    break;
			  case 3:
			    $$ = PT_EQ_SOME;
			    break;
			  }
		}}
	| COMP_NOT_EQ opt_of_all_some_any
		{{
			switch ($2)
			  {
			  case 0:
			    $$ = PT_NE;
			    break;
			  case 1:
			    $$ = PT_NE_ALL;
			    break;
			  case 2:
			    $$ = PT_NE_SOME;
			    break;
			  case 3:
			    $$ = PT_NE_SOME;
			    break;
			  }
		}}
	| '>' opt_of_all_some_any
		{{
			switch ($2)
			  {
			  case 0:
			    $$ = PT_GT;
			    break;
			  case 1:
			    $$ = PT_GT_ALL;
			    break;
			  case 2:
			    $$ = PT_GT_SOME;
			    break;
			  case 3:
			    $$ = PT_GT_SOME;
			    break;
			  }
		}}
	| COMP_GE opt_of_all_some_any
		{{
			switch ($2)
			  {
			  case 0:
			    $$ = PT_GE;
			    break;
			  case 1:
			    $$ = PT_GE_ALL;
			    break;
			  case 2:
			    $$ = PT_GE_SOME;
			    break;
			  case 3:
			    $$ = PT_GE_SOME;
			    break;
			  }
		}}
	| '<'  opt_of_all_some_any
		{{
			switch ($2)
			  {
			  case 0:
			    $$ = PT_LT;
			    break;
			  case 1:
			    $$ = PT_LT_ALL;
			    break;
			  case 2:
			    $$ = PT_LT_SOME;
			    break;
			  case 3:
			    $$ = PT_LT_SOME;
			    break;
			  }
		}}
	| COMP_LE opt_of_all_some_any
		{{
			switch ($2)
			  {
			  case 0:
			    $$ = PT_LE;
			    break;
			  case 1:
			    $$ = PT_LE_ALL;
			    break;
			  case 2:
			    $$ = PT_LE_SOME;
			    break;
			  case 3:
			    $$ = PT_LE_SOME;
			    break;
			  }
		}}
	| '=''=' opt_of_all_some_any
		{{
			push_msg (MSGCAT_SYNTAX_INVALID_EQUAL_OP);
			csql_yyerror_explicit (@1.first_line, @1.first_column);
                        YYABORT;
		}}
	| '!''=' opt_of_all_some_any
		{{
			push_msg (MSGCAT_SYNTAX_INVALID_NOT_EQUAL);
			csql_yyerror_explicit (@1.first_line, @1.first_column);
                        YYABORT;
		}}
	| COMP_NULLSAFE_EQ opt_of_all_some_any
		{{
			$$ = PT_NULLSAFE_EQ;
		}}
	;

opt_of_all_some_any
	: /* empty */
		{{
			$$ = 0;
		}}
	| ALL
		{{
			$$ = 1;
		}}
	| SOME
		{{
			$$ = 2;
		}}
	| ANY
		{{
			$$ = 3;
		}}
	;

like_op
	: NOT LIKE
		{{
			$$ = PT_NOT_LIKE;
		}}
	| LIKE
		{{
			$$ = PT_LIKE;
		}}
	;

rlike_op
	: rlike_or_regexp
		{{
			$$ = PT_RLIKE;
		}}
	| NOT rlike_or_regexp
		{{
			$$ = PT_NOT_RLIKE;
		}}
	| rlike_or_regexp BINARY
		{{
			$$ = PT_RLIKE_BINARY;
		}}
	| NOT rlike_or_regexp BINARY
		{{
			$$ = PT_NOT_RLIKE_BINARY;
		}}
	;

rlike_or_regexp
	: RLIKE
	| REGEXP
	;

null_op
	: IS NOT Null
		{{
			$$ = PT_IS_NOT_NULL;
		}}
	| IS Null
		{{
			$$ = PT_IS_NULL;
		}}
	;


between_op
	: NOT BETWEEN
		{{
			$$ = PT_NOT_BETWEEN;
		}}
	| BETWEEN
		{{
			$$ = PT_BETWEEN;
		}}
	;

in_op
	: IN_
		{{
			$$ = PT_IS_IN;
		}}
	| NOT IN_
		{{
			$$ = PT_IS_NOT_IN;
		}}
	;

in_pred_operand
	: expression_
		{{
			container_2 ctn;
			PT_NODE *exp = $1;
			if (exp && exp->flag.is_paren == 0)
			  {
			    SET_CONTAINER_2 (ctn, FROM_NUMBER (0), exp);
			  }
			else
			  {
			    SET_CONTAINER_2 (ctn, FROM_NUMBER (1), exp);
			  }

			$$ = ctn;
		}}
	;

range_list
	: range_list OR range_
		{{
			$$ = parser_make_link_or ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| range_
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

range_
	: expression_ GE_LE_ expression_
		{{
			$$ = parser_make_expression (this_parser, PT_BETWEEN_GE_LE, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_ GE_LT_ expression_
		{{
			$$ = parser_make_expression (this_parser, PT_BETWEEN_GE_LT, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_ GT_LE_ expression_
		{{
			$$ = parser_make_expression (this_parser, PT_BETWEEN_GT_LE, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_ GT_LT_ expression_
		{{
			$$ = parser_make_expression (this_parser, PT_BETWEEN_GT_LT, $1, $3, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_ '='
		{{
			$$ = parser_make_expression (this_parser, PT_BETWEEN_EQ_NA, $1, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_ GE_INF_ Max
		{{
			$$ = parser_make_expression (this_parser, PT_BETWEEN_GE_INF, $1, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| expression_ GT_INF_ Max
		{{
			$$ = parser_make_expression (this_parser, PT_BETWEEN_GT_INF, $1, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| Min INF_LE_ expression_
		{{
			$$ = parser_make_expression (this_parser, PT_BETWEEN_INF_LE, $3, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| Min INF_LT_ expression_
		{{
			$$ = parser_make_expression (this_parser, PT_BETWEEN_INF_LT, $3, NULL, NULL);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

set_op
	: SETEQ
		{{
			$$ = PT_SETEQ;
		}}
	| SETNEQ
		{{
			$$ = PT_SETNEQ;
		}}
	| SUBSET
		{{
			$$ = PT_SUBSET;
		}}
	| SUBSETEQ
		{{
			$$ = PT_SUBSETEQ;
		}}
	| SUPERSETEQ
		{{
			$$ = PT_SUPERSETEQ;
		}}
	| SUPERSET
		{{
			$$ = PT_SUPERSET;
		}}
	;

subquery
	: '(' csql_query ')'
		{{
			PT_NODE *stmt = $2;

			if (parser_within_join_condition)
			  {
			    PT_ERRORm (this_parser, stmt, MSGCAT_SET_PARSER_SYNTAX,
				       MSGCAT_SYNTAX_JOIN_COND_SUBQ);
			  }

			if (stmt)
			  stmt->info.query.is_subquery = PT_IS_SUBQUERY;
			$$ = stmt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

subquery_without_subquery_and_with_clause
	: '(' csql_query_without_subquery_and_with_clause ')'
		{{
			PT_NODE *stmt = $2;

			if (parser_within_join_condition)
			  {
			    PT_ERRORm (this_parser, stmt, MSGCAT_SET_PARSER_SYNTAX,
				       MSGCAT_SYNTAX_JOIN_COND_SUBQ);
			  }

			if (stmt)
			  stmt->info.query.is_subquery = PT_IS_SUBQUERY;
			$$ = stmt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


path_expression
	: path_header path_dot NONE		%dprec 6
		{{
			PT_NODE *p = parser_new_node (this_parser, PT_NAME);
			if (p)
			  {
			    p->info.name.original = $3;
			  }
			$$ = p;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| path_header path_dot IDENTITY		%dprec 5
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| path_header path_dot OBJECT		%dprec 4
		{{
			PT_NODE *node = $1;
			if (node && node->node_type == PT_NAME)
			  {
			    PT_NAME_INFO_SET_FLAG (node, PT_NAME_INFO_EXTERNAL);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| path_header DOT '*'			%dprec 3
		{{
			PT_NODE *node = $1;
			if (node && node->node_type == PT_NAME &&
			    node->info.name.meta_class == PT_META_CLASS)
			  {
			    /* don't allow "class class_variable.*" */
			    PT_ERROR (this_parser, node, "check syntax at '*'");
			  }
			else
			  {
			    if (node)
			      {
				node->type_enum = PT_TYPE_STAR;
				if (this_parser->flag.is_parsing_static_sql)
				  {
				    /* the columns are written in place of "*" (see pt_record_static_sql_star ()) */
				    pt_record_static_sql_range (this_parser, PT_SS_RANGE_STAR, node, @3.buffer_pos_start,
								@3.buffer_pos, -1);
				  }
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| path_id_list				%dprec 2
		{{
			PT_NODE *dot;
			PT_NODE *serial_value = NULL;

			dot = $1;
			if (dot
			    && dot->node_type == PT_DOT_
			    && dot->info.dot.arg2 && dot->info.dot.arg2->node_type == PT_NAME)
			  {
			    PT_NODE *name = dot->info.dot.arg2;

			    if (intl_identifier_casecmp (name->info.name.original, "current_value") == 0 ||
				intl_identifier_casecmp (name->info.name.original, "currval") == 0)
			      {
				serial_value = parser_new_node (this_parser, PT_EXPR);
				serial_value->info.expr.op = PT_CURRENT_VALUE;
				serial_value->info.expr.arg1
				  = dot->info.dot.arg1;
				dot->info.dot.arg1 = NULL; /* cut */

				serial_value->info.expr.arg2 = NULL;

				PICE (serial_value);
				if (parser_serial_check == 0)
				    PT_ERRORmf(this_parser, serial_value,
					MSGCAT_SET_PARSER_SEMANTIC,
					MSGCAT_SEMANTIC_NOT_ALLOWED_HERE,
					"serial");

				parser_free_node (this_parser, dot);
				dot = serial_value;

				parser_cannot_cache = true;
			      }
			    else
			      if (intl_identifier_casecmp (name->info.name.original, "next_value") == 0 ||
				  intl_identifier_casecmp (name->info.name.original, "nextval") == 0)
			      {
				serial_value = parser_new_node (this_parser, PT_EXPR);
				serial_value->info.expr.op = PT_NEXT_VALUE;

				serial_value->info.expr.arg1
				  = dot->info.dot.arg1;
				dot->info.dot.arg1 = NULL; /* cut */

				serial_value->info.expr.arg2
				  = parser_new_node (this_parser, PT_VALUE);
				if (serial_value->info.expr.arg2)
				  {
				    PT_NODE *arg2;

				    arg2 = serial_value->info.expr.arg2;
				    arg2->type_enum = PT_TYPE_INTEGER;
				    arg2->info.value.data_value.i = 1;
				  }

				PICE (serial_value);
				if (parser_serial_check == 0)
				    PT_ERRORmf(this_parser, serial_value,
					MSGCAT_SET_PARSER_SEMANTIC,
					MSGCAT_SEMANTIC_NOT_ALLOWED_HERE,
					"serial");

				parser_free_node (this_parser, dot);
				dot = serial_value;

				parser_cannot_cache = true;
			      }
			  }

			$$ = dot;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

path_id_list
	: path_id_list path_dot path_id			%dprec 1
		{{
			PT_NODE *dot = parser_new_node (this_parser, PT_DOT_);
			if (dot)
			  {
			    dot->info.dot.arg1 = $1;
			    dot->info.dot.arg2 = $3;
			    /* name resolution may replace arg1 with a name that is not in the text */
			    dot->buffer_pos_start = @$.buffer_pos_start;
			  }

			$$ = dot;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| path_header					%dprec 2
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

path_header
	: param_
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| CLASS path_id
		{{
			PT_NODE *node = $2;
			if (node && node->node_type == PT_NAME)
			  node->info.name.meta_class = PT_META_CLASS;
			$$ = node;
		}}
	| path_id
		{{
			PT_NODE *node = $1;
			if (node && node->node_type == PT_NAME)
			  node->info.name.meta_class = PT_NORMAL;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

path_dot
	: DOT          { }
	| RIGHT_ARROW  { }
	;

path_id
	: identifier '{' identifier '}'
		{{
			PT_NODE *corr = $3;
			PT_NODE *name = $1;

			if (name)
			  name->info.name.path_correlation = corr;
			$$ = name;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| identifier
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| generic_function_id
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| table_set_function_call
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

simple_path_id
	: identifier DOT identifier
		{{
			PT_NODE *dot = parser_new_node (this_parser, PT_DOT_);
			if (dot)
			  {
			    dot->info.dot.arg1 = $1;
			    dot->info.dot.arg2 = $3;
			    /* name resolution may replace arg1 with a name that is not in the text */
			    dot->buffer_pos_start = @$.buffer_pos_start;
			  }

			$$ = dot;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| identifier
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_in_out
	: /* empty */
		{{
			$$ = PT_NOPUT;
		}}
	| IN_
		{{
			$$ = PT_INPUT;
		}}
	| OUT_
		{{
			$$ = PT_OUTPUT;
		}}
	| INOUT
		{{
			$$ = PT_INPUTOUTPUT;
		}}
	;

negative_prec_cast_type
	: CHAR_
		{{
			$$ = PT_TYPE_CHAR;
		}}
	| NATIONAL CHAR_
		{{
			$$ = PT_TYPE_NCHAR;
		}}
	| NCHAR
		{{
			$$ = PT_TYPE_NCHAR;
		}}
	;

of_cast_data_type
	: data_type
		{{
			$$ = $1;
		}}
	| negative_prec_cast_type '(' '-' unsigned_integer ')' opt_charset opt_collation
		{{
			container_2 ctn;
			PT_TYPE_ENUM typ = $1;
			PT_NODE *len = NULL, *dt = NULL;
			int l = 0;
			PT_NODE *charset_node = NULL;
			PT_NODE *coll_node = NULL;

			len = $4;
			charset_node = $6;
			coll_node = $7;

			if (len && len->type_enum == PT_TYPE_INTEGER)
			  {
			    l = -len->info.value.data_value.i;
			  }

			if (l != -1)
			  {
                            PT_ERRORmf3 (this_parser, len, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INV_PREC,
					 l, -1, DB_MAX_CHAR_PRECISION);
			  }

			dt = parser_new_node (this_parser, PT_DATA_TYPE);
			if (dt)
			  {
			    int coll_id, charset;

			    dt->type_enum = typ;
			    dt->info.data_type.precision = l;

                            if (typ == PT_TYPE_CHAR)
                            {
			      if (pt_check_grammar_charset_collation
			          (this_parser, charset_node, coll_node, &charset, &coll_id) == NO_ERROR)
			       {
			          dt->info.data_type.units = charset;
			          dt->info.data_type.collation_id = coll_id;
			       }
			      else
			       {
			          dt->info.data_type.units = -1;
			          dt->info.data_type.collation_id = -1;
			       }			
			     }
			  }

			SET_CONTAINER_2 (ctn, FROM_NUMBER (typ), dt);
			$$ = ctn;
			if (len)
			  {
			    parser_free_node (this_parser, len);
			  }

			if (charset_node)
			  {
			    parser_free_node (this_parser, charset_node);
                          }

			if (coll_node)
			  {
			    parser_free_node (this_parser, coll_node);
			  }
		}}
	;

data_type
	: nested_set primitive_type
		{{
			container_2 ctn;
			PT_TYPE_ENUM typ, e;
			PT_NODE *dt;

			typ = $1;
			e = TO_NUMBER (CONTAINER_AT_0 ($2));
			dt = CONTAINER_AT_1 ($2);

			if (!dt)
			  {
			    dt = parser_new_node (this_parser, PT_DATA_TYPE);
			    if (dt)
			      {
				dt->type_enum = e;
				dt->data_type = NULL;
			      }
			  }

			SET_CONTAINER_2 (ctn, FROM_NUMBER (typ), dt);
			$$ = ctn;
		}}
	| nested_set '(' data_type_list ')'
		{{
			container_2 ctn;
			PT_TYPE_ENUM typ;
			PT_NODE *dt;

			typ = $1;
			dt = $3;

			SET_CONTAINER_2 (ctn, FROM_NUMBER (typ), dt);
			$$ = ctn;
		}}
	| nested_set '(' ')'
		{{
			container_2 ctn;
			PT_TYPE_ENUM typ;

			typ = $1;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (typ), NULL);
			$$ = ctn;
		}}
	| nested_set set_type
		{{
			container_2 ctn;
			PT_TYPE_ENUM typ;
			PT_NODE *dt;

			typ = $1;
			dt = parser_new_node (this_parser, PT_DATA_TYPE);
			if (dt)
			  {
			    dt->type_enum = $2;
			    dt->data_type = NULL;
			  }

			SET_CONTAINER_2 (ctn, FROM_NUMBER (typ), dt);
			$$ = ctn;
		}}
	| set_type
		{{
			container_2 ctn;
			PT_TYPE_ENUM typ;
			typ = $1;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (typ), NULL);
			$$ = ctn;
		}}
	| primitive_type
		{{
			$$ = $1;
		}}
	;

nested_set
	: nested_set set_type
		{{
			$$ = $1;
		}}
	| set_type
		{{
			$$ = $1;
		}}
	;

data_type_list
	: data_type_list ',' data_type
		{{
			PT_NODE *dt;
			PT_TYPE_ENUM e;

			e = TO_NUMBER (CONTAINER_AT_0 ($3));
			dt = CONTAINER_AT_1 ($3);

			if (dt)
			  {
			    if (e == PT_TYPE_SET ||
				e == PT_TYPE_MULTISET ||
				e == PT_TYPE_SEQUENCE)
			      {
				csql_yyerror("nested data type definition");
			      }
			  }

			if (!dt)
			  {
			    dt = parser_new_node (this_parser, PT_DATA_TYPE);
			    if (dt)
			      {
				dt->type_enum = e;
				dt->data_type = NULL;
			      }
			  }

			$$ = parser_make_link ($1, dt);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| data_type
		{{
			PT_NODE *dt;
			PT_TYPE_ENUM e;

			e = TO_NUMBER (CONTAINER_AT_0 ($1));
			dt = CONTAINER_AT_1 ($1);

			if (dt)
			  {
			    if (e == PT_TYPE_SET ||
				e == PT_TYPE_MULTISET ||
				e == PT_TYPE_SEQUENCE)
			      {
				csql_yyerror("nested data type definition");
			      }
			  }

			if (!dt)
			  {
			    dt = parser_new_node (this_parser, PT_DATA_TYPE);
			    if (dt)
			      {
				dt->type_enum = e;
				dt->data_type = NULL;
			      }
			  }

			$$ = dt;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

char_bit_type
	: CHAR_ opt_varying
		{{
			if ($2)
			  $$ = PT_TYPE_VARCHAR;
			else
			  $$ = PT_TYPE_CHAR;
		}}
	| VARCHAR
		{{
			$$ = PT_TYPE_VARCHAR;
		}}
	| NATIONAL CHAR_ opt_varying
		{{
			if ($3)
			  $$ = PT_TYPE_VARNCHAR;
			else
			  $$ = PT_TYPE_NCHAR;
		}}
	| NCHAR	opt_varying
		{{
			if ($2)
			  $$ = PT_TYPE_VARNCHAR;
			else
			  $$ = PT_TYPE_NCHAR;
		}}
	| BIT opt_varying
		{{
			if ($2)
			  $$ = PT_TYPE_VARBIT;
			else
			  $$ = PT_TYPE_BIT;
		}}
	;

opt_varying
	: /* empty */
		{{
			$$ = 0;
		}}
	| VARYING
		{{
			$$ = 1;
		}}
	;

json_schema
		: /* empty */
			{{
				$$ = 0;
			}}
		| '(' CHAR_STRING ')'
			{{
				$$ = $2;
			}}
		;

primitive_type
	: INTEGER opt_padding
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_INTEGER), NULL);
			$$ = ctn;
		}}
	| SmallInt
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_SMALLINT), NULL);
			$$ = ctn;
		}}
	| BIGINT
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_BIGINT), NULL);
			$$ = ctn;
		}}
	| Double PRECISION
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_DOUBLE), NULL);
			$$ = ctn;
		}}
	| Double
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_DOUBLE), NULL);
			$$ = ctn;
		}}
	| Date
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_DATE), NULL);
			$$ = ctn;
		}}
	| Time
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_TIME), NULL);
			$$ = ctn;
		}}
	| Utime
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_TIMESTAMP), NULL);
			$$ = ctn;
		}}
	| TIMESTAMP
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_TIMESTAMP), NULL);
			$$ = ctn;
		}}
	| TIMESTAMP WITH Time ZONE
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_TIMESTAMPTZ), NULL);
			$$ = ctn;
		}}
	| TIMESTAMPTZ
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_TIMESTAMPTZ), NULL);
			$$ = ctn;
		}}
	| TIMESTAMP WITH LOCAL Time ZONE
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_TIMESTAMPLTZ), NULL);
			$$ = ctn;
		}}
	| TIMESTAMPLTZ
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_TIMESTAMPLTZ), NULL);
			$$ = ctn;
		}}
	| DATETIME
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_DATETIME), NULL);
			$$ = ctn;
		}}
	| DATETIME WITH Time ZONE
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_DATETIMETZ), NULL);
			$$ = ctn;
		}}
	| DATETIMETZ
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_DATETIMETZ), NULL);
			$$ = ctn;
		}}
	| DATETIME WITH LOCAL Time ZONE
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_DATETIMELTZ), NULL);
			$$ = ctn;
		}}
	| DATETIMELTZ
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_DATETIMELTZ), NULL);
			$$ = ctn;
		}}
	| Monetary
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_MONETARY), NULL);
			$$ = ctn;
		}}
	| JSON json_schema
	    {{
			const char * json_schema_str = $2;
			container_2 ctn;
			PT_TYPE_ENUM type = PT_TYPE_JSON;
			PT_NODE * dt = parser_new_node (this_parser, PT_DATA_TYPE);

			if (dt && json_schema_str)
				{
					dt->type_enum = type;
					dt->info.data_type.json_schema = pt_append_bytes (this_parser,
                                                                                          NULL,
                                                                                          json_schema_str,
                                                                                          strlen (json_schema_str));
					SET_CONTAINER_2 (ctn, FROM_NUMBER (type), dt);
				}
			else
				{
					SET_CONTAINER_2 (ctn, FROM_NUMBER (type), NULL);
				}

			$$ = ctn;
		}}
	| OBJECT
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_OBJECT), NULL);
			$$ = ctn;
		}}
	| String
	  opt_charset
	  opt_collation
		{{
			container_2 ctn;
			PT_TYPE_ENUM typ = PT_TYPE_VARCHAR;
			PT_NODE *dt = parser_new_node (this_parser, PT_DATA_TYPE);
			PT_NODE *charset_node = $2;
			PT_NODE *coll_node = $3;
			if (dt)
			  {
			    int coll_id, charset;

			    dt->type_enum = typ;
			    dt->info.data_type.precision = DB_MAX_VARCHAR_PRECISION;

			    if (pt_check_grammar_charset_collation
				  (this_parser, charset_node,
				   coll_node, &charset, &coll_id) == NO_ERROR)
			      {
				dt->info.data_type.units = charset;
				dt->info.data_type.collation_id = coll_id;
			      }
			    else
			      {
				dt->info.data_type.units = -1;
				dt->info.data_type.collation_id = -1;
			      }

			    if (charset_node)
			      {
				dt->info.data_type.has_cs_spec = true;
			      }
			    else
			      {
				dt->info.data_type.has_cs_spec = false;
			      }

			    if (coll_node)
			      {
				dt->info.data_type.has_coll_spec = true;
			      }
			    else
			      {
			        dt->info.data_type.has_coll_spec = false;
			      }
			  }
			SET_CONTAINER_2 (ctn, FROM_NUMBER (typ), dt);
			$$ = ctn;

			if (charset_node)
			  {
			    parser_free_node (this_parser, charset_node);
			  }

			if (coll_node)
			  {
			    parser_free_node (this_parser, coll_node);
			  }
		}}
	| BFILE_ opt_internal_external
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_BFILE), NULL);
			$$ = ctn;
		}}
	| CFILE_ opt_internal_external
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_CFILE), NULL);
			$$ = ctn;
		}}
	| BLOB_
		{{
			/* BLOB: precision is the literal cap (DB_MAX_LOB_PRECISION bits); a stored value goes up to
			 * DB_MAX_INTERNAL_LOB_LENGTH through BLOB_FROM_FILE/BFILE_TO_BLOB or a driver stream.
			 * codeset / collation slots are not used — mirrors BFILE/CFILE.
			 * Server uses LANG_SYS_CODESET (createdb codeset) at runtime. */
			container_2 ctn;
			if (this_parser->flag.read_blob_clob_as_external)
			  {
			    this_parser->flag.has_blob_clob_as_external = 1;
			    SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_BFILE), NULL);
			  }
			else
			  {
			    PT_NODE *dt = parser_new_node (this_parser, PT_DATA_TYPE);
			    if (dt)
			      {
				dt->type_enum = PT_TYPE_BLOB;
				dt->info.data_type.precision = DB_MAX_LOB_PRECISION;
			      }
			    SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_BLOB), dt);
			  }
			$$ = ctn;
		}}
	| CLOB_
		{{
			/* CLOB: precision is the literal cap (DB_MAX_LOB_PRECISION bytes); a stored value goes up to
			 * DB_MAX_INTERNAL_LOB_LENGTH through CLOB_FROM_FILE/CFILE_TO_CLOB or a driver stream.
			 * codeset / collation slots are not used — mirrors BFILE/CFILE.
			 * Server uses LANG_SYS_CODESET (createdb codeset) at runtime. */
			container_2 ctn;
			if (this_parser->flag.read_blob_clob_as_external)
			  {
			    this_parser->flag.has_blob_clob_as_external = 1;
			    SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_CFILE), NULL);
			  }
			else
			  {
			    PT_NODE *dt = parser_new_node (this_parser, PT_DATA_TYPE);
			    if (dt)
			      {
				dt->type_enum = PT_TYPE_CLOB;
				dt->info.data_type.precision = DB_MAX_LOB_PRECISION;
			      }
			    SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_CLOB), dt);
			  }
			$$ = ctn;
		}}
	| class_name opt_identity
		{{
			container_2 ctn;
			PT_TYPE_ENUM typ = PT_TYPE_OBJECT;
			PT_NODE *dt = parser_new_node (this_parser, PT_DATA_TYPE);

			if (dt)
			  {
			    dt->type_enum = typ;
			    dt->info.data_type.entity = $1;
			    dt->info.data_type.units = $2;

			    PARSER_SAVE_ERR_CONTEXT (dt, @$.buffer_pos)
			  }

			SET_CONTAINER_2 (ctn, FROM_NUMBER (typ), dt);
			$$ = ctn;
		}}
	| char_bit_type
	  opt_prec_1
	  opt_charset
	  opt_collation
		{{
                        container_2 ctn;
                        PT_TYPE_ENUM typ = $1;
                        PT_NODE *len = NULL, *dt = NULL;
                        int l = 1;
                        PT_NODE *charset_node = NULL;
                        PT_NODE *coll_node = NULL;

                        len = $2;
                        charset_node = $3;
                        coll_node = $4;

                        if (is_in_sp_func_type && len)
                          {                                
                                PT_ERRORm (this_parser, dt, MSGCAT_SET_PARSER_SYNTAX, MSGCAT_SYNTAX_NO_PRECISION_IN_SP_FUNCTION);
                          }
                        else
                          {
                                if (len)
                                {
                                int maxlen = DB_MAX_VARCHAR_PRECISION;
                                l = len->info.value.data_value.i;

                                switch (typ)
                                {
                                case PT_TYPE_CHAR:
                                        maxlen = DB_MAX_CHAR_PRECISION;
                                        break;

                                case PT_TYPE_VARCHAR:
                                        maxlen = DB_MAX_VARCHAR_PRECISION;
                                        break;

                                case PT_TYPE_BIT:
                                        maxlen = DB_MAX_BIT_PRECISION;
                                        break;

                                case PT_TYPE_VARBIT:
                                        maxlen = DB_MAX_VARBIT_PRECISION;
                                        break;

                                default:
                                        break;
                                }                           

                                if ((l > maxlen) || (len->type_enum != PT_TYPE_INTEGER))
                                {
                                        if (typ == PT_TYPE_BIT || typ == PT_TYPE_VARBIT)
                                        {
                                        PT_ERRORmf (this_parser, len, MSGCAT_SET_PARSER_SYNTAX,
                                                        MSGCAT_SYNTAX_MAX_BITLEN, maxlen);
                                        }
                                        else
                                        {
                                        PT_ERRORmf (this_parser, len, MSGCAT_SET_PARSER_SYNTAX,
                                                        MSGCAT_SYNTAX_MAX_BYTELEN, maxlen);
                                        }
                                }

                                l = (l > maxlen ? maxlen : l);
                                }
                                else
                                {
                                switch (typ)
                                {
                                case PT_TYPE_CHAR:
                                case PT_TYPE_BIT:
                                        l = 1;
                                        break;

                                case PT_TYPE_VARCHAR:
                                        l = DB_MAX_VARCHAR_PRECISION;
                                        break;

                                case PT_TYPE_VARBIT:
                                        l = DB_MAX_VARBIT_PRECISION;
                                        break;

                                default:
                                        break;
                                }
                                }

                                dt = parser_new_node (this_parser, PT_DATA_TYPE);
                                if (dt)
                                {
                                int coll_id, charset;

                                dt->type_enum = typ;
                                dt->info.data_type.precision = l;
                                switch (typ)
                                {
                                case PT_TYPE_CHAR:
                                case PT_TYPE_VARCHAR:
                                        if (pt_check_grammar_charset_collation
                                        (this_parser, charset_node,
                                        coll_node, &charset, &coll_id) == NO_ERROR)
                                        {
                                        dt->info.data_type.units = charset;
                                        dt->info.data_type.collation_id = coll_id;
                                        }
                                        else
                                        {
                                        dt->info.data_type.units = -1;
                                        dt->info.data_type.collation_id = -1;
                                        }

                                        if (charset_node)
                                        {
                                        dt->info.data_type.has_cs_spec = true;
                                        }
                                        else
                                        {
                                        dt->info.data_type.has_cs_spec = false;
                                        }

                                        if (coll_node)
                                        {
                                        dt->info.data_type.has_coll_spec = true;
                                        }
                                        else
                                        {
                                        dt->info.data_type.has_coll_spec = false;
                                        }

                                        break;

                                case PT_TYPE_BIT:
                                case PT_TYPE_VARBIT:
                                        dt->info.data_type.units = INTL_CODESET_RAW_BITS;
                                        break;

                                default:
                                        break;
                                }
                                }
                          }

			SET_CONTAINER_2 (ctn, FROM_NUMBER (typ), dt);
			$$ = ctn;
			if (len)
			  parser_free_node (this_parser, len);

			if (charset_node)
			  {
			    parser_free_node (this_parser, charset_node);
                          }

			if (coll_node)
			  {
			    parser_free_node (this_parser, coll_node);
			  }
		}}
	| NUMERIC opt_prec_2
		{{
			container_2 ctn;
			PT_TYPE_ENUM typ;
			PT_NODE *prec, *scale, *dt;
			prec = CONTAINER_AT_0 ($2);
			scale = CONTAINER_AT_1 ($2);

			dt = parser_new_node (this_parser, PT_DATA_TYPE);
			typ = PT_TYPE_NUMERIC;

			if (dt)
			  {
			    dt->type_enum = typ;
			    dt->info.data_type.precision = prec ? prec->info.value.data_value.i : DB_DEFAULT_NUMERIC_PRECISION;
			    dt->info.data_type.dec_precision =
			      scale ? scale->info.value.data_value.i : DB_DEFAULT_NUMERIC_SCALE;

                            if (is_in_sp_func_type && prec)
                            {                                
                                PT_ERRORm (this_parser, dt, MSGCAT_SET_PARSER_SYNTAX, MSGCAT_SYNTAX_NO_PRECISION_IN_SP_FUNCTION);
                              }
                            else
                              {
                                if (prec)
                                  {
                                    if (prec->info.value.data_value.i > DB_MAX_FIXED_NUMERIC_PRECISION)
                                      {
                                        PT_ERRORmf2 (this_parser, dt,
                                                MSGCAT_SET_PARSER_SEMANTIC,
                                                MSGCAT_SEMANTIC_PREC_TOO_BIG,
                                                prec->info.value.data_value.i,
                                                DB_MAX_FIXED_NUMERIC_PRECISION);
                                      }
                                  }
				if (scale)
                                  {
                                    if (scale->info.value.data_value.i > DB_MAX_FIXED_NUMERIC_SCALE || scale->info.value.data_value.i < DB_MIN_FIXED_NUMERIC_SCALE)
                                      {
                                        PT_ERRORm (this_parser, dt,
                                                MSGCAT_SET_PARSER_SEMANTIC,
                                                MSGCAT_SEMANTIC_SCALE_OUT_OF_RANGE);
                                      }
                                  }
                              }
			  }

			SET_CONTAINER_2 (ctn, FROM_NUMBER (typ), dt);
			$$ = ctn;

			if (prec)
			  parser_free_node (this_parser, prec);
			if (scale)
			  parser_free_node (this_parser, scale);
		}}
   	| FLOAT_ opt_prec_1
		{{
			container_2 ctn;
			PT_TYPE_ENUM typ = PT_TYPE_FLOAT;
			PT_NODE *prec, *dt = NULL;
			prec = $2;

                        if (is_in_sp_func_type && prec)
                          {                                
                            PT_ERRORm (this_parser, dt, MSGCAT_SET_PARSER_SYNTAX, MSGCAT_SYNTAX_NO_PRECISION_IN_SP_FUNCTION);
                          }
                        else if (prec &&
			    prec->info.value.data_value.i >= 8 &&
			    prec->info.value.data_value.i <= DB_MAX_FIXED_NUMERIC_PRECISION)
			  {
			    typ = PT_TYPE_DOUBLE;
			  }
			else
			  {
			    dt = parser_new_node (this_parser, PT_DATA_TYPE);
			    typ = PT_TYPE_FLOAT;

			    if (dt)
			      {
				dt->type_enum = typ;
				dt->info.data_type.precision =
				  prec ? prec->info.value.data_value.i : 7;
				dt->info.data_type.dec_precision = 0;

				if (prec)
				  if (prec->info.value.data_value.i > DB_MAX_FIXED_NUMERIC_PRECISION)
				    {
				      PT_ERRORmf2 (this_parser, dt,
						   MSGCAT_SET_PARSER_SEMANTIC,
						   MSGCAT_SEMANTIC_PREC_TOO_BIG,
						   prec->info.value.data_value.i,
						   DB_MAX_FIXED_NUMERIC_PRECISION);
				    }
			      }

			  }

			SET_CONTAINER_2 (ctn, FROM_NUMBER (typ), dt);
			$$ = ctn;

			if (prec)
			  parser_free_node (this_parser, prec);
		}}
	| ENUM '(' char_string_literal_list ')' opt_charset opt_collation
	  {{
			container_2 ctn;
			int charset = -1;
			int coll_id = -1;

			int elem_cs = -1;
			int list_cs = -1;
			int has_error = 0;

			PT_NODE *charset_node = $5;
			PT_NODE *coll_node = $6;
			PT_NODE *elem_list = $3;
			PT_NODE *dt, *elem;

			elem = elem_list;
			while (elem != NULL)
			  {
			    if (elem->data_type == NULL)
			      {
				elem = elem->next;
				continue;
			      }

			    assert (elem->node_type == PT_VALUE);
			    elem->info.value.print_charset = false;

			    elem_cs = elem->data_type->info.data_type.units;
			    if (elem->info.value.has_cs_introducer)
			      {
				if (list_cs == -1)
				  {
				    list_cs = elem_cs;
				  }
				else if (list_cs != elem_cs)
				  {
				    PT_ERRORm (this_parser, elem,
					       MSGCAT_SET_PARSER_SEMANTIC,
					       MSGCAT_SEMANTIC_INCOMPATIBLE_CS_COLL);
				    has_error = 1;
				    break;
				  }
			      }
			    elem = elem->next;
			  } /* END while */

			dt = parser_new_node (this_parser, PT_DATA_TYPE);

			if (!has_error && dt != NULL)
			  {
			    dt->type_enum = PT_TYPE_ENUMERATION;
			    dt->info.data_type.enumeration = elem_list;

			    if (charset_node == NULL && coll_node == NULL)
			      {
				if (list_cs == -1)
				  {
				    charset = LANG_SYS_CODESET;
				  }
				else
				  {
				    charset = list_cs;
				  }
				coll_id = LANG_GET_BINARY_COLLATION (charset);
				dt->info.data_type.has_cs_spec = false;
				dt->info.data_type.has_coll_spec = false;
			      }
			    else if (pt_check_grammar_charset_collation (
					this_parser, charset_node,
					coll_node, &charset,
					&coll_id) == NO_ERROR)
			      {
				if (charset_node)
				  {
				    dt->info.data_type.has_cs_spec = true;
				  }
				else
				  {
				    dt->info.data_type.has_cs_spec = false;
				  }
				if (coll_node)
				  {
				    dt->info.data_type.has_coll_spec = true;
				  }
				else
				  {
				    dt->info.data_type.has_coll_spec = false;
				  }
			      }
			    else
			      {
				has_error = 1;
				dt->info.data_type.units = -1;
				dt->info.data_type.collation_id = -1;
			      }

			    if (!has_error)
			      {
				dt->info.data_type.units = charset;
				dt->info.data_type.collation_id = coll_id;
			      }
			  }

			PARSER_SAVE_ERR_CONTEXT (dt, @3.buffer_pos)

			SET_CONTAINER_2 (ctn, FROM_NUMBER (PT_TYPE_ENUMERATION), dt);

			$$ = ctn;
	  }}
	;

opt_internal_external
	: /* empty */
		{{
			$$ = 0;
		}}
	| INTERNAL
		{{
			$$ = PT_LOB_INTERNAL;
		}}
	| EXTERNAL
		{{
			$$ = PT_LOB_EXTERNAL;
		}}
	;

opt_identity
	: /* empty */
		{{
			$$ = 0;
		}}
	| IDENTITY
		{{
			$$ = 1;
		}}
	;

opt_prec_1
	: /* empty */
		{{
			$$ = NULL;
		}}
	| '(' unsigned_integer ')'
		{{
			$$ = $2;
		}}
	;

opt_padding
	: /* empty */
		{{
			$$ = NULL;
		}}
	| '(' unsigned_integer ')'
		{{
			$$ = NULL;
		}}
	;

opt_prec_2
	: /* empty */
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, NULL, NULL);
			$$ = ctn;
		}}
	| '(' unsigned_integer ')'
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, $2, NULL);
			$$ = ctn;
		}}
	| '(' unsigned_integer ',' numeric_scale_integer ')'
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, $2, $4);
			$$ = ctn;
		}}
	;

of_charset
	: CHARACTER_SET_
	| CHARSET
	;

opt_collation
	: /* empty */
		{{
			$$ = NULL;
		}}
	| collation_spec
		{{
			$$=$1;
		}}
	;

collation_spec
	: COLLATE char_string_literal
		{{
			$$ = $2;
		}}
	| COLLATE BINARY
		{{
			PT_NODE *node;

			node = parser_new_node (this_parser, PT_VALUE);

			if (node)
			  {
			    node->type_enum = PT_TYPE_CHAR;
			    node->info.value.string_type = ' ';
			    node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, "binary", strlen ("binary"));
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
		}}
	| COLLATE IdName
		{{
			PT_NODE *node;

			node = parser_new_node (this_parser, PT_VALUE);

			if (node)
			  {
                            node->type_enum = PT_TYPE_CHAR;
			    node->info.value.string_type = ' ';
			    node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, $2, strlen ($2));
                            PARSER_SET_LINE_COL (node, @2)
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
		}}
	;

class_encrypt_spec
  : ENCRYPT opt_equalsign opt_encrypt_algorithm
		{{
			PT_NODE *node = NULL;

      node = parser_new_node (this_parser, PT_VALUE);

			if (node)
			  {
			    node->type_enum = PT_TYPE_INTEGER;
          node->info.value.data_value.i = $3;
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
		}}
	;

class_replication_spec
  : REPLICATION opt_equalsign opt_replication_option
		{{
			PT_NODE *node = NULL;

      node = parser_new_node (this_parser, PT_VALUE);

			if (node)
			  {
			    node->type_enum = PT_TYPE_INTEGER;
          node->info.value.data_value.i = $3;
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
		}}
	;

class_comment_spec
	: COMMENT opt_equalsign char_string_literal
		{{
			PT_NODE *node = $3;

			if (node)
			  {
			    node->type_enum = PT_TYPE_VARCHAR;

			    if (node->info.value.data_value.str->length >
			        SM_MAX_CLASS_COMMENT_LENGTH)
			      {
			        PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SYNTAX,
                                MSGCAT_SYNTAX_MAX_CLASS_COMMENT_LEN,
                                SM_MAX_CLASS_COMMENT_LENGTH);
			      }
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
		}}
	| COMMENT					/* 1 */
	  ON_						/* 2 */
	  opt_of_column_attribute			/* 3 */
		{
                  parser_attr_type = PT_NORMAL; }	/* 4 */
	  attr_def_comment_list				/* 5 */
		{{
			PT_NODE *alter_node = parser_get_alter_node();

			if (alter_node != NULL)
			  {
				alter_node->info.alter.code = PT_CHANGE_COLUMN_COMMENT;
				alter_node->info.alter.alter_clause.attr_mthd.attr_def_list = $5;
			  }
		}}
	| COMMENT					/* 1 */
	  ON_						/* 2 */
	  CLASS ATTRIBUTE				/* 3, 4 */
		{
                   parser_attr_type = PT_META_ATTR; }	/* 5 */
	  attr_def_comment_list 			/* 6 */
		{{
			PT_NODE *alter_node = parser_get_alter_node();

			if (alter_node != NULL)
			  {
				alter_node->info.alter.code = PT_CHANGE_COLUMN_COMMENT;
				alter_node->info.alter.alter_clause.attr_mthd.attr_def_list = $6;
			  }
		}}
	;

opt_vclass_comment_spec
	: /* empty */
		{
                  $$ = NULL; }
	| class_comment_spec
		{
                  $$ = $1; }
	;

opt_equalsign
	: /* empty */
	| '='
	;

opt_encrypt_algorithm
  : /* empty */
    {
      $$ = -1; }  /* default algorithm from the system parameter */
  | AES
    {
      $$ = 1; }   /* TDE_ALGORITHM_AES */ 
  | ARIA
    {
      $$ = 2; }   /* TDE_ALGORITHM_ARIA */
  ;

opt_replication_option
  : /* empty */
    {
      $$ = 1; }   /* default: REPLICATION = ON */
  | ON_
    {
      $$ = 1; }   /* REPLICATION = ON */
  | OFF_
    {
      $$ = 0; }   /* REPLICATION = OFF */
  ;

opt_index_with_clause_no_online
        : /* empty */
          { }
        | WITH deduplicate_key_mod_level
          { }
        ;

opt_index_with_clause
        : /* empty */
          {
            $$ = 0; }
        | WITH index_with_item_list
          {
             $$ = $2;
          }
        ;

index_with_item_list
        : online_parallel
          {
		$$ = $1;
          }
        | online_parallel ',' deduplicate_key_mod_level
          {
		$$ = $1;
          }
        | deduplicate_key_mod_level
          {
		$$ = 0;
          }
        | deduplicate_key_mod_level ',' online_parallel
          {
		$$ = $3;
          }
        ;

/* PARALLEL n of CREATE INDEX and of ALTER INDEX ... REBUILD: the workers of an offline index build, 1 for a serial
 * build. 0 when the clause is absent: the build then takes index_build_parallelism. The number is required, since
 * a build is parallel without the clause too. */
opt_index_parallel
	: /* empty */
	   {{
		$$ = 0;
	   }}
	| PARALLEL unsigned_integer
	   {{
		/* as in opt_compact_fill_factor: anything but an int literal is out of range by definition */
		int degree = ($2->type_enum == PT_TYPE_INTEGER) ? (int) $2->info.value.data_value.i : PRM_MAX_PARALLELISM + 1;
		if (degree < 1 || degree > PRM_MAX_PARALLELISM)
		  {
		    pt_cat_error (this_parser, NULL, MSGCAT_SET_PARSER_SYNTAX, MSGCAT_SYNTAX_INVALID_PARALLEL_ARGUMENT, 1,
				  PRM_MAX_PARALLELISM);
		    degree = 0;
		  }
		$$ = degree;
	   }}
	;

/* One symbol for the two clauses of CREATE INDEX: the longest rule of the grammar sets YYMAXRHS, the size of an array
 * that each call of the recursive functions of the GLR parser takes on the stack. A longer rule makes a deeply nested
 * expression overflow it. */
index_parallel_and_with
	: opt_index_parallel opt_index_with_clause
	   {{
		if ($1 > 0 && $2 > 0)
		  {
		    pt_cat_error (this_parser, NULL, MSGCAT_SET_PARSER_SYNTAX, MSGCAT_SYNTAX_PARALLEL_WITH_ONLINE);
		  }
		$$ = ($2 > 0) ? $2 : -$1;
	   }}
	;

opt_compact_fill_factor
	: /* empty */
	   {{
		$$ = BTREE_COMPACT_DEFAULT_FILL_FACTOR;
	   }}
	| WITH FILL_FACTOR opt_equalsign unsigned_integer
	   {{
		/* unsigned_integer keeps a literal that does not fit an int in the bigint member of the value union,
		 * so reading the int member would silently truncate it: FILL_FACTOR = 4294967386 would pass as 90.
		 * Anything but an int literal is out of range by definition. */
		int fill_factor =
		  ($4->type_enum == PT_TYPE_INTEGER) ? (int) $4->info.value.data_value.i : BTREE_COMPACT_MAX_FILL_FACTOR + 1;
		if (fill_factor < BTREE_COMPACT_MIN_FILL_FACTOR || fill_factor > BTREE_COMPACT_MAX_FILL_FACTOR)
		  {
		    pt_cat_error (this_parser, NULL, MSGCAT_SET_PARSER_SYNTAX,
				  MSGCAT_SYNTAX_INVALID_FILL_FACTOR_ARGUMENT, BTREE_COMPACT_MIN_FILL_FACTOR,
				  BTREE_COMPACT_MAX_FILL_FACTOR);
		    fill_factor = BTREE_COMPACT_DEFAULT_FILL_FACTOR;
		  }
		$$ = fill_factor;
	   }}
	;

online_parallel
	: ONLINE
	   {{
               $$ = 1;  // thread count is 0
           }}
	| ONLINE PARALLEL opt_equalsign unsigned_integer
	   {{
               const int MIN_COUNT = 1;
               const int MAX_COUNT = 16;
               int thread_count = $4->info.value.data_value.i;
               if (thread_count < MIN_COUNT || thread_count > MAX_COUNT)
                  {
                    // todo - might be better to have a node here
                    pt_cat_error (this_parser, NULL, MSGCAT_SET_PARSER_SYNTAX,
                                  MSGCAT_SYNTAX_INVALID_PARALLEL_ARGUMENT, MIN_COUNT, MAX_COUNT);
                  }
		$$ = thread_count + 1;
	   }}
	;

/* The DEDUPLICATE index feature was removed; the clause is accepted for backward compatibility and ignored. */
deduplicate_key_mod_level
        : DEDUPLICATE_ '=' unsigned_integer
          { }
        ;

opt_comment_spec
	: /* empty */
		{
                  $$ = NULL; }
	| COMMENT comment_value
		{
                  $$ = $2; }
	;

comment_value
	: char_string_literal
		{{
			PT_NODE *node = $1;

			if (node)
			  {
			    node->type_enum = PT_TYPE_VARCHAR;

			    if (node->info.value.data_value.str->length >
			        SM_MAX_COMMENT_LENGTH)
			      {
			        PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SYNTAX,
                                MSGCAT_SYNTAX_MAX_COMMENT_LEN,
                                SM_MAX_COMMENT_LENGTH);
			      }
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
		}}
	;

opt_charset
	: /* empty */
		{{
			$$ = NULL;
		}}
	| charset_spec
		{{
			$$ = $1;
		}}
	;

charset_spec
	: of_charset char_string_literal
		{{
			$$ = $2;
		}}
	| of_charset BINARY
		{{
			PT_NODE *node;

			node = parser_new_node (this_parser, PT_VALUE);

			if (node)
			  {
			    node->type_enum = PT_TYPE_CHAR;
			    node->info.value.string_type = ' ';
			    node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, "binary", strlen ("binary"));
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
		}}
	| of_charset IdName
		{{
			PT_NODE *node;

			node = parser_new_node (this_parser, PT_VALUE);

			if (node)
			  {
			    node->type_enum = PT_TYPE_CHAR;
			    node->info.value.string_type = ' ';
			    node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, $2, strlen ($2));
                            PARSER_SET_LINE_COL (node, @2)
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
		}}
	;

opt_using_charset
	: /* empty */
		{{
			int charset = lang_get_client_charset ();
			PT_NODE *node;

			node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->type_enum = PT_TYPE_INTEGER;
			    node->info.value.data_value.i = charset;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| USING char_string_literal
		{{
			PT_NODE *charset_node = $2;
			int dummy;
			int charset = lang_get_client_charset ();
			PT_NODE *node;

			if (charset_node)
			{
			  if (pt_check_grammar_charset_collation
			      (this_parser, charset_node, NULL, &charset, &dummy) == 0)
			    {
			      parser_free_node (this_parser, charset_node);
			    }
			}
			node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->type_enum = PT_TYPE_INTEGER;
			    node->info.value.data_value.i = charset;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| USING IdName
		{{
			PT_NODE *temp_node = NULL;
			int dummy;
			int charset = lang_charset ();
			PT_NODE *node;

			temp_node = parser_new_node (this_parser, PT_VALUE);

			if (temp_node)
			  {
			    temp_node->type_enum = PT_TYPE_CHAR;
			    temp_node->info.value.string_type = ' ';
			    temp_node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, $2, strlen ($2));
                            PARSER_SET_LINE_COL (temp_node, @2)
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, temp_node);
			    if (pt_check_grammar_charset_collation
				(this_parser, temp_node, NULL, &charset, &dummy) == 0)
			      {
				parser_free_node (this_parser, temp_node);
			      }
			  }

			node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->type_enum = PT_TYPE_INTEGER;
			    node->info.value.data_value.i = charset;
                            PARSER_SET_LINE_COL (node, @2)
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| USING BINARY
		{{
			PT_NODE *node;

			node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->type_enum = PT_TYPE_INTEGER;
			    node->info.value.data_value.i = INTL_CODESET_BINARY;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

set_type
	: SET_OF
		{{
			$$ = PT_TYPE_SET;
		}}
	| MULTISET_OF
		{{
			$$ = PT_TYPE_MULTISET;
		}}
	| SEQUENCE_OF
		{{
			$$ = PT_TYPE_SEQUENCE;
		}}
	| of_container opt_of
		{{
			$$ = $1;
		}}
	;

opt_of
	: /* empty */
	| OF
	;

signed_literal_
	: literal_
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '-' unsigned_integer
		{{
			PT_NODE *node = $2;
			if (node != NULL)
			{
			  if (node->type_enum == PT_TYPE_BIGINT)
			    {
			      node->info.value.data_value.bigint
			        = -node->info.value.data_value.bigint;
			    }
			  else if (node->type_enum == PT_TYPE_NUMERIC)
			    {
			      const char *min_big_int = "9223372036854775808";
			      if (node->info.value.data_value.str->length == 19
				  && (strcmp ((const char *) node->info.value.data_value.str->bytes,
				  	      min_big_int) == 0))
			        {
				  node->info.value.data_value.bigint = DB_BIGINT_MIN;
				  node->type_enum = PT_TYPE_BIGINT;
			        }
			      else
			        {
				  /*add minus:*/
				  char *minus_sign;
				  PARSER_VARCHAR *buf = 0;
				  minus_sign = pt_append_string (this_parser, NULL, "-");
				  buf = pt_append_nulstring (this_parser, buf,
							     minus_sign);
				  buf = pt_append_nulstring (this_parser, buf,
							     (const char *) node->info.value.data_value.str->bytes);
				  node->info.value.data_value.str = buf;
			        }
			    }
			  else
			    {
			      node->info.value.data_value.i = -node->info.value.data_value.i;
			    }

			  node->info.value.text = NULL;
			  PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			}

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '-' unsigned_real
		{{
						/* not allowed partition type */
						/* this will cause semantic error */
			PT_NODE *node = $2;
			if (node != NULL)
			{
			  if (node->type_enum == PT_TYPE_FLOAT)
			    {
			      node->info.value.data_value.f = -node->info.value.data_value.f;
			    }
			  else if (node->type_enum == PT_TYPE_DOUBLE)
			    {
			      node->info.value.data_value.d = -node->info.value.data_value.d;
			  }
			  else
			    {
			      char *minus_sign;
			      PARSER_VARCHAR *buf = 0;

			      assert (node->type_enum == PT_TYPE_NUMERIC);
			      minus_sign = pt_append_string (this_parser, NULL, "-");
			      /*add minus:*/
			      buf = pt_append_nulstring (this_parser, buf,
						       minus_sign);
			      buf = pt_append_nulstring (this_parser, buf,
						         (const char *) node->info.value.data_value.str->bytes);
			      node->info.value.data_value.str = buf;
			    }

			  node->info.value.text = NULL;
			  PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			}

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| '-' monetary_literal
		{{
						/* not allowed partition type */
						/* this will cause semantic error */

			PT_NODE *node = $2;

			if (node != NULL)
			{
			  assert (node->type_enum == PT_TYPE_MONETARY);
			  node->info.value.data_value.money.amount =
			    - node->info.value.data_value.money.amount;
			  node->info.value.text = NULL;
			  PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			}

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

literal_
	: literal_w_o_param
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| param_
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

literal_w_o_param
	: unsigned_integer
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| unsigned_real
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| monetary_literal
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| char_string_literal
		{{
			PT_NODE *node = $1;

			pt_value_set_collation_info (this_parser, node, NULL);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| bit_string_literal
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| host_param_input
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| Null
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  node->type_enum = PT_TYPE_NULL;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| constant_set
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| NA
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  node->type_enum = PT_TYPE_NA;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| date_or_time_literal
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| boolean
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| json_literal
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

boolean
	: True
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->info.value.text = "true";
			    node->info.value.data_value.i = 1;
			    node->type_enum = PT_TYPE_LOGICAL;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| False
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  {
			    node->info.value.text = "false";
			    node->info.value.data_value.i = 0;
			    node->type_enum = PT_TYPE_LOGICAL;
			  }
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| UNKNOWN
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  node->type_enum = PT_TYPE_NULL;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

constant_set
	: opt_of_container '{' expression_list '}'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			PT_NODE *e;

			if (node)
			  {
			    node->info.value.data_value.set = $3;
			    node->type_enum = $1;

			    for (e = node->info.value.data_value.set; e; e = e->next)
			      {
				if (e->type_enum == PT_TYPE_STAR)
				  {
				    PT_ERRORf (this_parser, e,
					       "check syntax at %s, illegal '*' expression.",
					       pt_short_print (this_parser, e));

				    break;
				  }
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| opt_of_container '{' '}'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);

			if (node)
			  {
			    node->info.value.data_value.set = 0;
			    node->type_enum = $1;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_of_container
	: /* empty */
		{{
			$$ = PT_TYPE_SEQUENCE;
		}}
	| of_container
		{{
			$$ = $1;
		}}
	;

of_container
	: SET
		{{
			$$ = PT_TYPE_SET;
		}}
	| MULTISET
		{{
			$$ = PT_TYPE_MULTISET;
		}}
	| SEQUENCE
		{{
			$$ = PT_TYPE_SEQUENCE;
		}}
	| LIST
		{{
			$$ = PT_TYPE_SEQUENCE;
		}}
	;

identifier_list
	: identifier_list ',' identifier
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| identifier
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_bracketed_identifier_list
	:	/* EMPTY */
		{{
			$$ = NULL;
		}}
	| '(' identifier_list ')'
		{{
			$$ = $2;
		}}
	;

simple_path_id_list
	: simple_path_id_list ',' simple_path_id
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| simple_path_id
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

identifier_without_dot
	: identifier
		{{
			PT_NODE *p = $1;

			if (p)
			  {
			    const char *name = p->info.name.original;

			    if (name && strchr (name, '.'))
			      {
				PT_ERRORf (this_parser, p,
					   "Identifier name [%s] not allowed. It cannot contain dot(.).",
					   name);

				p = NULL;
			      }
			  }

			$$ = p;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

identifier
	: IdName
		{{
			PT_NODE *p = parser_new_node (this_parser, PT_NAME);
			if (p)
			  {
			    char *str_name = $1;

			    PARSER_SAVE_ERR_CONTEXT (p, @$.buffer_pos)
                            PARSER_SET_LINE_COL (p, @1)
			    str_name = pt_check_identifier (this_parser, p, str_name);
			    p->info.name.original = str_name;
			  }
			$$ = p;
		}}
	| BracketDelimitedIdName
		{{
			PT_NODE *p = parser_new_node (this_parser, PT_NAME);
			if (p)
			  {
			    char *str_name = $1;

			    PARSER_SAVE_ERR_CONTEXT (p, @$.buffer_pos)
                            PARSER_SET_LINE_COL (p, @1)
			    str_name = pt_check_identifier (this_parser, p, str_name);
			    p->info.name.original = str_name;
			  }
			$$ = p;
		}}
	| BacktickDelimitedIdName
		{{
			PT_NODE *p = parser_new_node (this_parser, PT_NAME);
			if (p)
			  {
			    char *str_name = $1;

			    PARSER_SAVE_ERR_CONTEXT (p, @$.buffer_pos)
                            PARSER_SET_LINE_COL (p, @1)
			    str_name = pt_check_identifier (this_parser, p, str_name);
			    p->info.name.original = str_name;
			  }
			$$ = p;
		}}
	| DelimitedIdName
		{{
			PT_NODE *p = parser_new_node (this_parser, PT_NAME);
			if (p)
			  {
			    char *str_name = $1;

			    PARSER_SAVE_ERR_CONTEXT (p, @$.buffer_pos)
                            PARSER_SET_LINE_COL (p, @1)
			    str_name = pt_check_identifier (this_parser, p, str_name);
			    p->info.name.original = str_name;
			  }
			$$ = p;
		}}
/*{{{*/
	| ACTIVE                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| ADDDATE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| AES                    {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| ANALYZE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| APPROX                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| ARCHIVE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| ARIA                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| AUTHID                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| AUTO_INCREMENT         {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
        | BENCHMARK              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| BIT_AND                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| BIT_OR                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| BIT_XOR                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| BODY                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| BUFFER                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| CALLER                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| CACHE                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| CAPACITY               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| CHARACTER_SET_         {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| CHARSET                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| CHR                    {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| CLOB_TO_CHAR           {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| CFILE_TO_CHAR          {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| CLOSE                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| COLLATION              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| COLUMNS                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| COMMENT                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| COMMITTED              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| COMPACT                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| COMPILE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| COST                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| CRITICAL               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| CUME_DIST              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| DATE_ADD               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| DATE_SUB               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| DB_TIMEZONE            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| DBLINK                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| DBNAME                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| DECREMENT              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }} 
	| DEFINER                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }} 
       	| DEDUPLICATE_           {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }} 	
        | DENSE_RANK             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
        | DETERMINISTIC          {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| DISK_SIZE              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| DONT_REUSE_OID         {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| ELT                    {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| EMPTY                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| ENCRYPT                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| ERROR_                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| EXACT                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| EXPLAIN                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| FILL_FACTOR            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| FIRST_VALUE            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| FORCE_INLINE           {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| FORCE_OUTLINE          {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| FULLSCAN               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| GE_INF_                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| GE_LE_                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| GE_LT_                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| GRADE                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| GRANTS                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| GROUPS                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| GROUP_CONCAT           {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| GT_INF_                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| GT_LE_                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| GT_LT_                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| HASH                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| HEADER                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| HEAP                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}        
	| HOST                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| IFNULL                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| INACTIVE               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| INCREMENT              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| INDEXES                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| INDEX_PREFIX           {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| INFINITE_              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| INFO_TYPE              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| INF_LE_                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| INF_LT_                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| INSTANCES              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| INVALIDATE             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| INVISIBLE              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| ISNULL                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JAVA                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JOB                    {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_ARRAYAGG          {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_ARRAY_APPEND      {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_ARRAY_INSERT      {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_ARRAY_LEX         {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_CONTAINS          {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_CONTAINS_PATH     {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_DEPTH             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_EXTRACT           {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_GET_ALL_PATHS     {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_INSERT            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_KEYS              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_LENGTH            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_MERGE             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_MERGE_PATCH       {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_MERGE_PRESERVE    {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_OBJECTAGG         {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_OBJECT_LEX        {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_PRETTY            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_QUOTE             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_REMOVE            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_REPLACE           {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_SEARCH            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_SET               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_TABLE             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_TYPE              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_UNQUOTE           {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| JSON_VALID             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| KEYS                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| KILL                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| LABEL                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| LAG                    {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| LAST_VALUE             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| LCASE                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| LEAD                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| LOCK_                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| LOG                    {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}        
	| LOGIN                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| MATCHED                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| MAXIMUM                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| MAXVALUE               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| MEDIAN                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}	
	| MEMBERS                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| MINVALUE               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| NAME                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| NESTED                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| NOCACHE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| NOCYCLE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| NOLOGIN                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| NOMAXVALUE             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| NOMINVALUE             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| NTH_VALUE              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| NTILE                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| NULLS                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| OFFSET                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| ONLINE                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| OOS                    {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| OPEN                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| ORDINALITY             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| OVER                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| OWNER                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PACKAGE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PAGE                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PARALLEL               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PARALLEL_ENABLE        {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PARTITIONING           {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PARTITIONS             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PASSWORD               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PATH                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PERCENTILE_CONT        {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PERCENTILE_DISC        {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PERCENT_RANK           {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PLCSQL                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PORT                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PREFER_INLINE          {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PREFER_OUTLINE         {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PRINT                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PRIORITY               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PRIVATE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PROMOTE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PROPERTIES             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| PUBLIC                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| QUARTER                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| QUEUES                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| RANDOM_                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| RANGE_                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| RANK                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REBUILD                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REGEXP                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REGEXP_COUNT           {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REGEXP_INSTR           {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REGEXP_LIKE            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REGEXP_REPLACE         {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REGEXP_SUBSTR          {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REJECT_                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REMOVE                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REORGANIZE             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REPEATABLE             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REPLICATION            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| RESPECT                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| RETAIN                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REUSE_OID              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| REVERSE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| ROW_NUMBER             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SECTIONS               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SEED_                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SENSITIVITY            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SEPARATOR              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SERIAL                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SERVER                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SESSION_TIMEZONE       {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SHOW                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SLOTS                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SLOTTED                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SOURCE                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| STABILITY              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| START_                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| STATEMENT              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| STATUS                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| STDDEV                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| STDDEV_POP             {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| STDDEV_SAMP            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| STORAGE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| STR_TO_DATE            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SUBDATE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SYNONYM                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| SYSTEM                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| TABLES                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| TEXT                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| THAN                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| THREADS                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| TIMEOUT                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| TIMEZONE               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| TIMEZONES              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| TRACE                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| TRAN                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| TRIGGERS               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| TYPE                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| UCASE                  {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| UNCOMMITTED            {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| VARIANCE               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| VAR_POP                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| VAR_SAMP               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| VISIBLE                {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| VOLUME                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| WEEK                   {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| WITHIN                 {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
	| WORKSPACE              {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }} 
	| WRITESET               {{ SET_CPTR_2_PTNAME($$, $1, @1, @$.buffer_pos);  }}
/*}}}*/
	;

escape_literal
	: string_literal_or_input_hv
		{{
			PT_NODE *node = $1;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| Null
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);
			if (node)
			  node->type_enum = PT_TYPE_NULL;
			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

string_literal_or_input_hv
	: char_string_literal
		{{
			PT_NODE *node = $1;

			pt_value_set_collation_info (this_parser, node, NULL);

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| host_param_input
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
        ;


char_string_literal
	: char_string_literal CHAR_STRING
		{{
			PT_NODE *str = $1;
			if (str)
			  {
			    str->info.value.data_value.str =
			      pt_append_bytes (this_parser, str->info.value.data_value.str, $2,
					       strlen ($2));
			    str->info.value.text = NULL;
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, str);
			  }

			$$ = str;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| char_string
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

char_string
	: CHAR_STRING
		{{
			$$ = pt_create_string_literal_node_w_charset_coll($1, -1);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| NCHAR_STRING
		{{
			PT_NODE *node = NULL;
			INTL_CODESET charset;
			int collation_id;
			bool force;

			if (lang_get_parser_use_client_charset ())
			  {
			    charset = lang_get_client_charset ();
			    collation_id = lang_get_client_collation ();
			    force = false;
			  }
			else
			  {
			    charset = LANG_SYS_CODESET;
			    collation_id = LANG_SYS_COLLATION;
			    force = true;
			  }

			node = pt_create_char_string_literal (this_parser,
							      PT_TYPE_NCHAR,
							      $1, -1, charset);

			if (node && lang_get_parser_use_client_charset ())
			  {
			    pt_value_set_charset_coll (this_parser, node,
						       charset, collation_id,
						       force);
			    node->info.value.has_cs_introducer = force;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| BINARY_STRING
		{{
			PT_NODE *node = NULL;

			node = pt_create_char_string_literal (this_parser, PT_TYPE_CHAR,
							      $1, -1, INTL_CODESET_RAW_BYTES);

			if (node)
			  {
			    pt_value_set_charset_coll (this_parser, node,
						       INTL_CODESET_RAW_BYTES,
						       LANG_COLL_BINARY,
						       true);
			    node->info.value.has_cs_introducer = true;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| EUCKR_STRING
		{{
			PT_NODE *node = NULL;

			node = pt_create_char_string_literal (this_parser, PT_TYPE_CHAR,
							      $1, -1, INTL_CODESET_KSC5601_EUC);

			if (node)
			  {
			    pt_value_set_charset_coll (this_parser, node,
						       INTL_CODESET_KSC5601_EUC,
						       LANG_COLL_EUCKR_BINARY,
						       true);
			    node->info.value.has_cs_introducer = true;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| ISO_STRING
		{{
			PT_NODE *node = NULL;

			node = pt_create_char_string_literal (this_parser, PT_TYPE_CHAR,
							      $1, -1, INTL_CODESET_ISO88591);

			if (node)
			  {
			    pt_value_set_charset_coll (this_parser, node,
						       INTL_CODESET_ISO88591,
						       LANG_COLL_ISO_BINARY,
						       true);
			    node->info.value.has_cs_introducer = true;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| UTF8_STRING
		{{
			PT_NODE *node = NULL;

			node = pt_create_char_string_literal (this_parser, PT_TYPE_CHAR,
							      $1, -1, INTL_CODESET_UTF8);

			if (node)
			  {
			    pt_value_set_charset_coll (this_parser, node,
						       INTL_CODESET_UTF8,
						       LANG_COLL_UTF8_BINARY,
						       true);
			    node->info.value.has_cs_introducer = true;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;


bit_string_literal
	: bit_string_literal CHAR_STRING
		{{
			PT_NODE *str = $1;
			if (str)
			  {
			    str->info.value.data_value.str =
			      pt_append_bytes (this_parser, str->info.value.data_value.str, $2,
					       strlen ($2));
			    str->info.value.text = NULL;
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, str);
			  }

			$$ = str;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| bit_string
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

bit_string
	: BIT_STRING
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);

			if (node)
			  {
			    node->type_enum = PT_TYPE_BIT;
			    node->info.value.string_type = 'B';
			    node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, $1, strlen ($1));
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| HEX_STRING
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_VALUE);

			if (node)
			  {
			    node->type_enum = PT_TYPE_BIT;
			    node->info.value.string_type = 'X';
			    node->info.value.data_value.str =
			      pt_append_bytes (this_parser, NULL, $1, strlen ($1));
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

unsigned_integer
	: UNSIGNED_INTEGER
		{{
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);
			if (val)
			  {
			    val->info.value.text = $1;

			    if ((strlen (val->info.value.text) <= 9) ||
				(strlen (val->info.value.text) == 10 &&
				 (val->info.value.text[0] == '0' || val->info.value.text[0] == '1')))
			      {
				val->info.value.data_value.i = atol ($1);
				val->type_enum = PT_TYPE_INTEGER;
			      }
			    else if ((strlen (val->info.value.text) <= 18) ||
				     (strlen (val->info.value.text) == 19 &&
				      (val->info.value.text[0] >= '0' &&
				       val->info.value.text[0] <= '8')))
			      {
				val->info.value.data_value.bigint = atoll ($1);
				val->type_enum = PT_TYPE_BIGINT;
			      }
			    else
			      {
				const char *max_big_int = "9223372036854775807";

				if ((strlen (val->info.value.text) == 19) &&
				    (strcmp (val->info.value.text, max_big_int) <= 0))
				  {
				    val->info.value.data_value.bigint = atoll ($1);
				    val->type_enum = PT_TYPE_BIGINT;
				  }
				else
				  {
				    val->type_enum = PT_TYPE_NUMERIC;
				    val->info.value.data_value.str =
				      pt_append_bytes (this_parser, NULL,
						       val->info.value.text,
						       strlen (val->info.
							       value.text));
				  }
			      }
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

numeric_scale_integer
	: unsigned_integer
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)

		}}
	| '-' unsigned_integer
		{{
		        PT_NODE *val = $2;
			if (val)
			  {
			    if (val->type_enum == PT_TYPE_INTEGER)
			      {
			        val->info.value.data_value.i = -(val->info.value.data_value.i);
			      }

			    if (val->type_enum == PT_TYPE_BIGINT)
			      {
			        val->info.value.data_value.bigint = -(val->info.value.data_value.bigint);
			      }

			    if (val->type_enum == PT_TYPE_NUMERIC)
			      {
			        val->info.value.text = pt_append_string (this_parser, (char *) "-", val->info.value.text);
			        val->info.value.data_value.str =
				      pt_append_bytes (this_parser, NULL, val->info.value.text, strlen (val->info.value.text));
			      }
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

unsigned_int32
	: UNSIGNED_INTEGER
		{{
			PT_NODE *val;
			int result = 0;
			int int_val;

			val = parser_new_node (this_parser, PT_VALUE);
			if (val)
			  {
			    result = parse_int (&int_val, $1, 10);
			    if (result != 0)
			      {
				PT_ERRORmf (this_parser, val, MSGCAT_SET_PARSER_SYNTAX,
				            MSGCAT_SYNTAX_INVALID_UNSIGNED_INT32, $1);
			      }

			    val->info.value.data_value.i = int_val;
			    val->type_enum = PT_TYPE_INTEGER;
			  }
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

unsigned_real
	: UNSIGNED_REAL
		{{
			double dval;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);
			if (val)
			  {

			    if (strchr ($1, 'E') != NULL || strchr ($1, 'e') != NULL)
			      {

				errno = 0;
				dval = strtod ($1, NULL);
				if (errno == ERANGE)
				  {
				    PT_ERRORmf2 (this_parser, val, MSGCAT_SET_PARSER_SYNTAX,
				                 MSGCAT_SYNTAX_FLT_DBL_OVERFLOW, $1, pt_show_type_enum (PT_TYPE_DOUBLE));
				  }
				val->info.value.text = $1;
				val->type_enum = PT_TYPE_DOUBLE;
				val->info.value.data_value.d = dval;
			      }
			    else if (strchr ($1, 'F') != NULL || strchr ($1, 'f') != NULL)
			      {

				errno = 0;
				dval = strtod ($1, NULL);
				if (errno == ERANGE || (dval > FLT_MAX || dval < FLT_MIN))
				  {
				    PT_ERRORmf2 (this_parser, val, MSGCAT_SET_PARSER_SYNTAX,
				                 MSGCAT_SYNTAX_FLT_DBL_OVERFLOW, $1, pt_show_type_enum (PT_TYPE_FLOAT));
				  }
				val->info.value.text = $1;
				val->type_enum = PT_TYPE_FLOAT;
				val->info.value.data_value.f = (float) dval;
			      }
			    else
			      {
				val->info.value.text = $1;
				val->type_enum = PT_TYPE_NUMERIC;
				val->info.value.data_value.str =
				  pt_append_bytes (this_parser, NULL,
						   val->info.value.text,
						   strlen (val->info.value.
							   text));
			      }
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

monetary_literal
	: YEN_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, YEN_SIGN_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_YEN);
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DOLLAR_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, DOLLAR_SIGN_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_DOLLAR);
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| WON_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, WON_SIGN_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_WON);
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TURKISH_LIRA_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, TURKISH_LIRA_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_TL);
			  }

			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| BRITISH_POUND_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, BRITISH_POUND_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_BRITISH_POUND);
			  }

			$$ = val;
		}}
	| CAMBODIAN_RIEL_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, CAMBODIAN_RIEL_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_CAMBODIAN_RIEL);
			  }

			$$ = val;
		}}
	| CHINESE_RENMINBI_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, CHINESE_RENMINBI_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_CHINESE_RENMINBI);
			  }

			$$ = val;
		}}
	| INDIAN_RUPEE_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, INDIAN_RUPEE_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_INDIAN_RUPEE);
			  }

			$$ = val;
		}}
	| RUSSIAN_RUBLE_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, RUSSIAN_RUBLE_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_RUSSIAN_RUBLE);
			  }

			$$ = val;
		}}
	| AUSTRALIAN_DOLLAR_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, AUSTRALIAN_DOLLAR_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_AUSTRALIAN_DOLLAR);
			  }

			$$ = val;
		}}
	| CANADIAN_DOLLAR_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, CANADIAN_DOLLAR_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_CANADIAN_DOLLAR);
			  }

			$$ = val;
		}}
	| BRASILIAN_REAL_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, BRASILIAN_REAL_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_BRASILIAN_REAL);
			  }

			$$ = val;
		}}
	| ROMANIAN_LEU_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, ROMANIAN_LEU_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_ROMANIAN_LEU);
			  }

			$$ = val;
		}}
	| EURO_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, EURO_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_EURO);
			  }

			$$ = val;
		}}
	| SWISS_FRANC_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, SWISS_FRANC_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_SWISS_FRANC);
			  }

			$$ = val;
		}}
	| DANISH_KRONE_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, DANISH_KRONE_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_DANISH_KRONE);
			  }

			$$ = val;
		}}
	| NORWEGIAN_KRONE_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, NORWEGIAN_KRONE_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_NORWEGIAN_KRONE);
			  }

			$$ = val;
		}}
	| BULGARIAN_LEV_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, BULGARIAN_LEV_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_BULGARIAN_LEV);
			  }

			$$ = val;
		}}
	| VIETNAMESE_DONG_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, VIETNAMESE_DONG_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_VIETNAMESE_DONG);
			  }

			$$ = val;
		}}
	| CZECH_KORUNA_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, CZECH_KORUNA_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_CZECH_KORUNA);
			  }

			$$ = val;
		}}
	| POLISH_ZLOTY_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, POLISH_ZLOTY_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_POLISH_ZLOTY);
			  }

			$$ = val;
		}}
	| SWEDISH_KRONA_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, SWEDISH_KRONA_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_SWEDISH_KRONA);
			  }

			$$ = val;
		}}
	| CROATIAN_KUNA_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, CROATIAN_KUNA_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_CROATIAN_KUNA);
			  }

			$$ = val;
		}}
	| SERBIAN_DINAR_SIGN of_integer_real_literal
		{{
			char *str, *txt;
			PT_NODE *val = parser_new_node (this_parser, PT_VALUE);

			str = pt_append_string (this_parser, NULL, SERBIAN_DINAR_TEXT);
			txt = $2;

			if (val)
			  {
			    pt_value_set_monetary (this_parser, val, str, txt, PT_CURRENCY_SERBIAN_DINAR);
			  }

			$$ = val;
		}}
	;

of_integer_real_literal
	: integer_text
		{{
			$$ = $1;
		}}
	| opt_plus UNSIGNED_REAL
		{{
			$$ = $2;
		}}
	| '-' UNSIGNED_REAL
		{{
			$$ = pt_append_string (this_parser, (char *) "-", $2);
		}}
	;

date_or_time_literal
	: Date CHAR_STRING
		{{
			PT_NODE *val;
			val = pt_create_date_value (this_parser, PT_TYPE_DATE, $2);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| Time CHAR_STRING
		{{
			PT_NODE *val;
			val = pt_create_date_value (this_parser, PT_TYPE_TIME, $2);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TIMESTAMP CHAR_STRING
		{{
			PT_NODE *val;
			val = pt_create_date_value (this_parser, PT_TYPE_TIMESTAMP, $2);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TIMESTAMP WITH Time ZONE CHAR_STRING
		{{
			PT_NODE *val;
			val = pt_create_date_value (this_parser, PT_TYPE_TIMESTAMPTZ, $5);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TIMESTAMPTZ CHAR_STRING
		{{
			PT_NODE *val;
			val = pt_create_date_value (this_parser, PT_TYPE_TIMESTAMPTZ, $2);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TIMESTAMPLTZ CHAR_STRING
		{{
			PT_NODE *val;
			val = pt_create_date_value (this_parser, PT_TYPE_TIMESTAMPLTZ, $2);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| TIMESTAMP WITH LOCAL Time ZONE CHAR_STRING
		{{
			PT_NODE *val;
			val = pt_create_date_value (this_parser, PT_TYPE_TIMESTAMPLTZ, $6);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DATETIME CHAR_STRING
		{{
			PT_NODE *val;
			val = pt_create_date_value (this_parser, PT_TYPE_DATETIME, $2);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DATETIME WITH Time ZONE CHAR_STRING
		{{
			PT_NODE *val;
			val = pt_create_date_value (this_parser, PT_TYPE_DATETIMETZ, $5);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DATETIMETZ CHAR_STRING
		{{
			PT_NODE *val;
			val = pt_create_date_value (this_parser, PT_TYPE_DATETIMETZ, $2);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DATETIMELTZ CHAR_STRING
		{{
			PT_NODE *val;
			val = pt_create_date_value (this_parser, PT_TYPE_DATETIMELTZ, $2);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| DATETIME WITH LOCAL Time ZONE CHAR_STRING
		{{
			PT_NODE *val;
			val = pt_create_date_value (this_parser, PT_TYPE_DATETIMELTZ, $6);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

json_literal
        : JSON CHAR_STRING
                {{
                	PT_NODE *val;
			val = pt_create_json_value (this_parser, $2);
			$$ = val;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}

create_as_clause
	: opt_replace AS csql_query
		{{
			container_2 ctn;
			SET_CONTAINER_2(ctn, FROM_NUMBER ($1), $3);
			$$ = ctn;
		}}
	;

partition_clause
	: PARTITION opt_by HASH '(' expression_ ')' PARTITIONS literal_w_o_param
		{{
			PT_NODE *qc = parser_new_node (this_parser, PT_PARTITION);
			if (qc)
			  {
			    qc->info.partition.expr = $5;
			    qc->info.partition.type = PT_PARTITION_HASH;
			    qc->info.partition.hashsize = $8;
			  }

			$$ = qc;
		}}
	| PARTITION opt_by RANGE_ '(' expression_ ')' '(' partition_def_list ')'
		{{
			PT_NODE *qc = parser_new_node (this_parser, PT_PARTITION);
			if (qc)
			  {
			    qc->info.partition.expr = $5;
			    qc->info.partition.type = PT_PARTITION_RANGE;
			    qc->info.partition.parts = $8;
			    qc->info.partition.hashsize = NULL;
			  }

			$$ = qc;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| PARTITION opt_by LIST '(' expression_ ')' '(' partition_def_list ')'
		{{
			PT_NODE *qc = parser_new_node (this_parser, PT_PARTITION);
			if (qc)
			  {
			    qc->info.partition.expr = $5;
			    qc->info.partition.type = PT_PARTITION_LIST;
			    qc->info.partition.parts = $8;
			    qc->info.partition.hashsize = NULL;
			  }

			$$ = qc;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

opt_by
	: /* empty */
	| BY
	;

partition_def_list
	: partition_def_list ',' partition_def
		{{
			$$ = parser_make_link ($1, $3);
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| partition_def
		{{
			$$ = $1;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

partition_def
	: PARTITION identifier VALUES LESS THAN MAXVALUE opt_comment_spec
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_PARTS);
			if (node)
			  {
			    node->info.parts.name = $2;
			    node->info.parts.type = PT_PARTITION_RANGE;
			    node->info.parts.values = NULL;
			    node->info.parts.comment = $7;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| PARTITION identifier VALUES LESS THAN '(' signed_literal_ ')' opt_comment_spec
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_PARTS);
			if (node)
			  {
			    node->info.parts.name = $2;
			    node->info.parts.type = PT_PARTITION_RANGE;
			    node->info.parts.values = $7;
			    node->info.parts.comment = $9;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	| PARTITION identifier VALUES IN_ '(' signed_literal_list ')' opt_comment_spec
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_PARTS);
			if (node)
			  {
			    node->info.parts.name = $2;
			    node->info.parts.type = PT_PARTITION_LIST;
			    node->info.parts.values = $6;
			    node->info.parts.comment = $8;
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

alter_partition_clause_for_alter_list
	: partition_clause
		{{
			PT_NODE *alt = parser_get_alter_node ();

			if (alt)
			  {
			    alt->info.alter.code = PT_APPLY_PARTITION;
			    alt->info.alter.alter_clause.partition.info = $1;
			  }
		}}
	| REMOVE PARTITIONING
		{{
			PT_NODE *alt = parser_get_alter_node ();

			if (alt)
			  alt->info.alter.code = PT_REMOVE_PARTITION;
		}}
	| REORGANIZE PARTITION identifier_list INTO '(' partition_def_list ')'
		{{
			PT_NODE *alt = parser_get_alter_node ();

			if (alt)
			  {
			    alt->info.alter.code = PT_REORG_PARTITION;
			    alt->info.alter.alter_clause.partition.name_list = $3;
			    alt->info.alter.alter_clause.partition.parts = $6;
			  }
		}}
	| ANALYZE PARTITION opt_all
		{{
			PT_NODE *alt = parser_get_alter_node ();

			if (alt)
			  {
			    alt->info.alter.code = PT_ANALYZE_PARTITION;
			    alt->info.alter.alter_clause.partition.name_list = NULL;
			  }
		}}
	| ANALYZE PARTITION identifier_list
		{{
			PT_NODE *alt = parser_get_alter_node ();

			if (alt)
			  {
			    alt->info.alter.code = PT_ANALYZE_PARTITION;
			    alt->info.alter.alter_clause.partition.name_list = $3;
			  }
		}}
	| COALESCE PARTITION literal_w_o_param
		{{
			PT_NODE *alt = parser_get_alter_node ();

			if (alt)
			  {
			    alt->info.alter.code = PT_COALESCE_PARTITION;
			    alt->info.alter.alter_clause.partition.size = $3;
			  }
		}}
	 | PROMOTE PARTITION identifier_list
		{{
			PT_NODE *alt = parser_get_alter_node ();

			if (alt)
			  {
			    alt->info.alter.code = PT_PROMOTE_PARTITION;
			    alt->info.alter.alter_clause.partition.name_list = $3;
			  }
		}}
	;

opt_all
	: /* empty */
	| ALL
	;

execute_using_list
	: execute_using_queue
		{{
			$$ = CONTAINER_AT_0 ($1);
		}}
	;

/* the head and the tail of the list, as expression_queue keeps them: parser_make_link () walked the list to its
 * tail for every value, N^2 / 2 nodes for the thousands of values of an EXECUTE ... USING (CBRD-28751) */
execute_using_queue
	: execute_using_queue ',' session_variable_expression
		{{
			container_2 new_q;

			CONTAINER_AT_1 ($1)->next = $3;
			SET_CONTAINER_2 (new_q, CONTAINER_AT_0 ($1), $3);
			$$ = new_q;
			PARSER_SAVE_ERR_CONTEXT (CONTAINER_AT_0 ($1), @$.buffer_pos)
		}}
	| execute_using_queue ',' signed_literal_
		{{
			container_2 new_q;

			CONTAINER_AT_1 ($1)->next = $3;
			SET_CONTAINER_2 (new_q, CONTAINER_AT_0 ($1), $3);
			$$ = new_q;
			PARSER_SAVE_ERR_CONTEXT (CONTAINER_AT_0 ($1), @$.buffer_pos)
		}}
	| session_variable_expression
		{{
			container_2 new_q;

			SET_CONTAINER_2 (new_q, $1, $1);
			$$ = new_q;
			PARSER_SAVE_ERR_CONTEXT ($1, @$.buffer_pos)
		}}
	| signed_literal_
		{{
			container_2 new_q;

			SET_CONTAINER_2 (new_q, $1, $1);
			$$ = new_q;
			PARSER_SAVE_ERR_CONTEXT ($1, @$.buffer_pos)
		}}
	;

signed_literal_list
	: signed_literal_queue
		{{
			$$ = CONTAINER_AT_0 ($1);
		}}
	;

/* as execute_using_queue: the values of a LIST partition */
signed_literal_queue
	: signed_literal_queue ',' signed_literal_
		{{
			container_2 new_q;

			CONTAINER_AT_1 ($1)->next = $3;
			SET_CONTAINER_2 (new_q, CONTAINER_AT_0 ($1), $3);
			$$ = new_q;
			PARSER_SAVE_ERR_CONTEXT (CONTAINER_AT_0 ($1), @$.buffer_pos)
		}}
	| signed_literal_
		{{
			container_2 new_q;

			SET_CONTAINER_2 (new_q, $1, $1);
			$$ = new_q;
			PARSER_SAVE_ERR_CONTEXT ($1, @$.buffer_pos)
		}}
	;

paren_plus
	: '(' '+' ')'
	;

paren_minus
	: '(' '-' ')'
	;

vacuum_stmt
	: VACUUM
		{{
			PT_NODE *node =
			  parser_new_node (this_parser, PT_VACUUM);
			if (node == NULL)
			  {
			    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
				    ER_OUT_OF_VIRTUAL_MEMORY, 1,
				    sizeof (PT_NODE));
			  }
			$$ = node;
		}}
	;

json_table_column_behavior_rule
    : Null
      {{
        $$.m_behavior = JSON_TABLE_RETURN_NULL;
        $$.m_default_value = NULL;
      }}
    | ERROR_
      {{
        $$.m_behavior = JSON_TABLE_THROW_ERROR;
        $$.m_default_value = NULL;
      }}
    | DEFAULT expression_
      {{
        PT_NODE * default_value = $2;
        if (default_value->node_type != PT_VALUE)
          {
            PT_ERROR (this_parser, default_value, "invalid JSON_TABLE default");
          }
        DB_VALUE * temp = pt_value_to_db (this_parser, default_value);
        $$.m_behavior = JSON_TABLE_DEFAULT_VALUE;
        $$.m_default_value = db_value_copy (temp);
        if ($$.m_default_value == NULL && !pt_has_error (this_parser))
          {
            PT_ERRORc (this_parser, default_value, er_msg ());
          }

        parser_free_node(this_parser, default_value);
      }}
    ;

json_table_on_error_rule_optional
    : /* empty */
      {{
        $$.m_behavior = JSON_TABLE_RETURN_NULL;
        $$.m_default_value = NULL;
      }}
    | json_table_column_behavior_rule ON_ ERROR_
      {{
        $$ = $1;
      }}
    ;

json_table_on_empty_rule_optional
    : /* empty */
      {{
        $$.m_behavior = JSON_TABLE_RETURN_NULL;
        $$.m_default_value = NULL;
      }}
    | json_table_column_behavior_rule ON_ EMPTY
      {{
        $$ = $1;
      }}
    ;

json_table_column_rule
    : identifier For ORDINALITY
      {{
        PT_NODE *pt_col = parser_new_node (this_parser, PT_JSON_TABLE_COLUMN);
        pt_col->info.json_table_column_info.name = $1;
        pt_col->info.json_table_column_info.func = JSON_TABLE_ORDINALITY;
        pt_col->type_enum = PT_TYPE_INTEGER;
        $$ = pt_col;
      }}
    | identifier data_type PATH CHAR_STRING json_table_on_empty_rule_optional json_table_on_error_rule_optional
    //        $1        $2   $3          $4                                $5                                $6
      {{
        PT_NODE *pt_col = parser_new_node (this_parser, PT_JSON_TABLE_COLUMN);
        pt_col->info.json_table_column_info.name = $1;
        pt_col->type_enum = TO_NUMBER (CONTAINER_AT_0 ($2));
        pt_col->data_type = CONTAINER_AT_1 ($2);
        pt_col->info.json_table_column_info.path=$4;
        pt_col->info.json_table_column_info.func = JSON_TABLE_EXTRACT;
        pt_col->info.json_table_column_info.on_empty = $5;
        pt_col->info.json_table_column_info.on_error = $6;
        $$ = pt_col;
      }}
    | identifier data_type EXISTS PATH CHAR_STRING
      {{
        PT_NODE *pt_col = parser_new_node (this_parser, PT_JSON_TABLE_COLUMN);
        pt_col->info.json_table_column_info.name = $1;
        pt_col->type_enum = TO_NUMBER (CONTAINER_AT_0 ($2));
        pt_col->data_type = CONTAINER_AT_1 ($2);
        pt_col->info.json_table_column_info.path=$5;
        pt_col->info.json_table_column_info.func = JSON_TABLE_EXISTS;
        $$ = pt_col;
      }}
    | NESTED json_table_node_rule
      {{
        $$ = $2;
      }}
    | NESTED PATH json_table_node_rule
      {{
        $$ = $3;
      }}
    ;

json_table_column_list_rule
    : json_table_column_list_rule ',' json_table_column_rule
      {{
        pt_jt_append_column_or_nested_node ($1, $3);
        $$ = $1;
      }}
    | json_table_column_rule
      {{
        PT_NODE *pt_jt_node = parser_new_node (this_parser, PT_JSON_TABLE_NODE);
        pt_jt_append_column_or_nested_node (pt_jt_node, $1);
        $$ = pt_jt_node;
      }}
    ;

json_table_node_rule
    : CHAR_STRING COLUMNS '(' json_table_column_list_rule ')'
      {{
        PT_NODE *jt_node = $4;
        assert (jt_node != NULL);
        assert (jt_node->node_type == PT_JSON_TABLE_NODE);

        jt_node->info.json_table_node_info.path = $1;

        $$ = jt_node;
      }}
    ;

json_table_rule
    : {{
            json_table_column_count = 0;
      }}
      '(' expression_ ',' json_table_node_rule ')'
      {{
        PT_NODE *jt = parser_new_node (this_parser, PT_JSON_TABLE);
        jt->info.json_table_info.expr = $3;
        jt->info.json_table_info.tree = $5;
        json_table_column_count = 0;  // reset for next json table, if I am nested

        $$ = jt;
      }}
    ;

connect_info
        : connect_info ',' connect_item
          {{
               container_10 ctn = $1;

               pt_fill_conn_info_container(this_parser, @$.buffer_pos, &ctn, $3);
	        $$ = ctn;
           }}
        | connect_item
          {{
                container_10 ctn;
                memset(&ctn, 0x00, sizeof(container_10));

                pt_fill_conn_info_container(this_parser, @$.buffer_pos, &ctn, $1);    
	        $$ = ctn;                
           }}
        ;

connect_item    
        :  HOST '=' CHAR_STRING 
          {{
                container_2 ctn;
                PT_NODE *val = parser_new_node (this_parser, PT_VALUE);
                if (val)
                  {
                     val->info.value.data_value.str =
                               pt_append_bytes (this_parser, NULL, $3, strlen ($3));
                     val->type_enum = PT_TYPE_CHAR;
                     if (!pt_check_ipv4($3) && !pt_check_hostname($3))
                     { 
                        PT_ERROR (this_parser, val, "Incorrect hostname format");
                     }
                     PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, val);
                  }
                SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_HOST), val);
                $$ = ctn;
            }}
        | PORT '=' UNSIGNED_INTEGER 
          {{
                container_2 ctn;
                PT_NODE *val = parser_new_node (this_parser, PT_VALUE);
                if (val)
                  {
                        val->info.value.data_value.i = atoi($3);
                        val->type_enum = PT_TYPE_INTEGER;
                        if ( val->info.value.data_value.i < 0 || val->info.value.data_value.i > 65535 )
                          {                                
                            PT_ERROR (this_parser, val, "Invalid PORT number.");
                          }
                        PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, val);
                  }

                SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_PORT), val);
                $$ = ctn;
           }}
         | DBNAME '=' char_string_literal 
          {{
               container_2 ctn;
               PT_NODE *val = $3;
               val->type_enum = PT_TYPE_VARCHAR;
               if (val->info.value.data_value.str->length >= DB_MAX_IDENTIFIER_LENGTH)
		 {
		    PT_ERRORmf (this_parser, val, MSGCAT_SET_PARSER_SYNTAX, MSGCAT_SYNTAX_MAX_SERVER_DBNAME_LEN, (DB_MAX_IDENTIFIER_LENGTH - 1));
		 }
		 PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, val);                
                SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_DBNAME), val);
                $$ = ctn;
           }}            
        | DBNAME '=' identifier 
          {{
                container_2 ctn;
                SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_DBNAME), $3);
                $$ = ctn;
           }}
        | USER '=' char_string_literal 
          {{
               container_2 ctn;
               PT_NODE *val = $3;
               val->type_enum = PT_TYPE_VARCHAR;
               if (val->info.value.data_value.str->length >= DB_MAX_IDENTIFIER_LENGTH)
		 {
		    PT_ERRORmf (this_parser, val, MSGCAT_SET_PARSER_SYNTAX, MSGCAT_SYNTAX_MAX_SERVER_USER_LEN, (DB_MAX_IDENTIFIER_LENGTH - 1));
		 }
	       PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, val);                
               SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_USER), val);
               $$ = ctn;
               PARSER_SAVE_ERR_CONTEXT ($3, @$.buffer_pos)
           }}            
        | USER '=' identifier
          {{
                container_2 ctn;
                SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_USER), $3);
                $$ = ctn;
                PARSER_SAVE_ERR_CONTEXT ($3, @$.buffer_pos)
            }}
        | PASSWORD '=' 
          {{
               container_2 ctn;

               pwd_info.pwd_start_offset = (@$.buffer_pos);
               pwd_info.pwd_end_offset = (@$.buffer_pos);
               pt_add_password_offset(pwd_info.pwd_start_offset, pwd_info.pwd_end_offset, false, en_none_password);

                PT_NODE *val = parser_new_node (this_parser, PT_VALUE);
	        if (val)                    
		  {
                        char    cipher[512];

                        val->type_enum = PT_TYPE_CHAR;
                        val->info.value.string_type = ' ';

                        if (pt_check_dblink_password(this_parser, NULL, cipher, sizeof(cipher)) == NO_ERROR)
                          {
                             val->info.value.data_value.str =
                                pt_append_bytes (this_parser, NULL, cipher, strlen (cipher));
                          }
                        PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, val);
		   }

                SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_PASSWORD), val);
                 $$ = ctn;
           }}
        | PASSWORD '=' 
          {
                pwd_info.pwd_start_offset = (@$.buffer_pos);
          }
          CHAR_STRING
          {{
                container_2 ctn;
                
                pwd_info.pwd_end_offset = (@$.buffer_pos);
                pt_add_password_offset(pwd_info.pwd_start_offset, pwd_info.pwd_end_offset, false, en_none_password);
                PT_NODE *val = parser_new_node (this_parser, PT_VALUE);
	        if (val)                    
		  {
                        char    cipher[512];

                        val->type_enum = PT_TYPE_CHAR;
                        val->info.value.string_type = ' ';

                        if (pt_check_dblink_password(this_parser, $4, cipher, sizeof(cipher)) == NO_ERROR)
                          {                             
                             val->info.value.data_value.str =
                                pt_append_bytes (this_parser, NULL, cipher, strlen (cipher));
                          }
                        PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, val);
		   }

                SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_PASSWORD), val);
                $$ = ctn;
           }}
        | PROPERTIES '=' 
          {{
                container_2 ctn;
                SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_PROPERTIES), NULL);
                $$ = ctn;
           }}
        | PROPERTIES '=' CHAR_STRING 
          {{
                container_2 ctn;
                PT_NODE *val = parser_new_node (this_parser, PT_VALUE);
	        if (val)                    
		  {
                        if ( $3 && $3[0] &&  $3[0] != '?' )
                        {                           
                           PT_ERROR (this_parser, val, "Invalid properties of connection information for dblink");
                        }
                        val->type_enum = PT_TYPE_CHAR;
                        val->info.value.string_type = ' ';
                        val->info.value.data_value.str =
                                pt_append_bytes (this_parser, NULL, $3, strlen ($3));
                        
                        PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, val);
		   }

                SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_PROPERTIES), val);
                $$ = ctn;
           }}
        | COMMENT '='
          {{
                container_2 ctn;
                SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_COMMENT), NULL);
                $$ = ctn;
           }}
        | COMMENT '=' char_string_literal
          {{
                container_2 ctn;
                PT_NODE *val = $3;
                $3->type_enum = PT_TYPE_VARCHAR;
                if (val->info.value.data_value.str->length > SM_MAX_COMMENT_LENGTH)
		  {
		       PT_ERRORmf (this_parser, val, MSGCAT_SET_PARSER_SYNTAX, MSGCAT_SYNTAX_MAX_COMMENT_LEN, SM_MAX_COMMENT_LENGTH);
		  }
	        PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, val);                
                SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_COMMENT), val);
                $$ = ctn;
           }}
        ;

alter_server_list
        : alter_server_list ',' alter_server_item
          {{
               container_10 ctn = $1;

               pt_fill_conn_info_container(this_parser, @$.buffer_pos, &ctn, $3);
	        $$ = ctn;
           }}
        | alter_server_item
          {{
                container_10 ctn;
                memset(&ctn, 0x00, sizeof(container_10));

                pt_fill_conn_info_container(this_parser, @$.buffer_pos, &ctn, $1);
	        $$ = ctn;
           }}
        ;

alter_server_item
        : OWNER TO identifier
          {{
                container_2 ctn;                 

                SET_CONTAINER_2(ctn, FROM_NUMBER(CONN_INFO_OWNER), $3);
                $$ = ctn;
          }}
        | CHANGE connect_item
          {{
	        $$ = $2;
           }}
        ;

dblink_server_name
	: identifier DOT server_identifier
          {{
             if ($3)
               {
                  $3->next = $1;                  
               }
             else if ($1)
               {
                  parser_free_node (this_parser, $1);
               }  
              $$ = $3;
              PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
          }}
        | server_identifier
          {{
              $$ = $1;
          }}
        ;

server_identifier
        : identifier
            {{
                if ($1)
                  {                
                     if (strchr($1->info.name.original, '.')) 
                       {                 
                          PT_ERRORm (this_parser, $1, MSGCAT_SET_PARSER_SYNTAX, MSGCAT_SYNTAX_INVALID_SERVER_NAME);
                       }
                  }
                $$ = $1;
                PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
                }}
         ;
dblink_expr
        :   dblink_conn  ',' 
            {
                is_dblink_query_string = 1;
            }
         CHAR_STRING  
            {{
             is_dblink_query_string = 0;
             PT_NODE *ct = parser_new_node(this_parser, PT_DBLINK_TABLE) ;           
             if (ct)
             {
                PT_NODE *val = parser_new_node (this_parser, PT_VALUE);
	        if (val)                    
		  {                  
                        char err_msg[256]; 
                        
                        if (pt_ct_check_select($4, err_msg) == false)
                        {
                             PT_ERROR (this_parser, val, err_msg);                                
                        }                        

                        val->type_enum = PT_TYPE_CHAR;
                        val->info.value.string_type = ' ';
                        val->info.value.data_value.str =
                                pt_append_bytes (this_parser, NULL, $4, strlen ($4));
                        
                        PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, val);
		   }

                if ( $1 )
                {
                        if ( $1->node_type == PT_NAME )
                        {
                                ct->info.dblink_table.is_name = true;
                                ct->info.dblink_table.conn = $1;
                                if ($1->next)
                                  {
                                    ct->info.dblink_table.owner_name = $1->next;
                                    $1->next = NULL;
                                  }
                        }
                        else // ( $1->node_type == PT_VALUE )
                        {
                                ct->info.dblink_table.is_name = false;
                                // in the order url, user, password
                                ct->info.dblink_table.conn = 0x00;
                                ct->info.dblink_table.url = $1;
                                ct->info.dblink_table.user = $1->next;
                                ct->info.dblink_table.pwd = $1->next->next;
                                $1->next->next = 0x00;
                                $1->next = 0x00;
                        }
                }
                ct->info.dblink_table.qstr = val;
             }

             $$ = ct;   
             }}    
        ;

dblink_conn:
        dblink_server_name      
        {{
                $$ = $1;                
                }}
        | dblink_conn_str
        {{
                $$ = $1;
		}}
        ;   

dblink_conn_str:
        CHAR_STRING
        {{
                char *zInfo[DBLINK_CONN_PARAM_CNT];     
                char err_msg[512]; 
                PT_NODE *node_list = NULL;

                memset(zInfo, 0x00, sizeof(zInfo));
                if ( pt_ct_check_fill_connection_info($1, zInfo, err_msg) == false )
                 {
                       node_list = parser_new_node (this_parser, PT_VALUE);
                       PT_ERROR (this_parser, node_list, err_msg);
                       if (node_list)
                         {
                                 parser_free_node (this_parser, node_list);
                                 node_list = NULL;
                         }
                 }
                 else
                 {
                        PT_NODE *node;
                        int  i;
                        char dblink_url[4096];
                        static const char* dblink_url_fmt = "cci:CUBRID:%s:%s:%s:::%s" ;
                        // cci:CUBRID:<host>:<port>:<db_name>:<db_user>:<db_password>:[?<properties>]

                        sprintf(dblink_url, dblink_url_fmt, 
                                zInfo[0], zInfo[1],zInfo[2], zInfo[DBLINK_CONN_PARAM_CNT-1]);
                        zInfo[2] = dblink_url;

                        for( i = DBLINK_CONN_PARAM_CNT - 2; i >= 2; i--)
                        {                       
                                node = parser_new_node (this_parser, PT_VALUE);
                                if ( node == NULL )
                                {
                                        while (node_list)
                                        {
                                                node = node_list;
                                                node_list = node->next;
                                                parser_free_node (this_parser, node);
                                        }                            

                                        break;
                                }
                                                        
                                node->type_enum = PT_TYPE_CHAR;
                                node->info.value.string_type = ' ';
                                node->info.value.data_value.str =
                                        pt_append_bytes (this_parser, NULL, zInfo[i], strlen (zInfo[i]));
                                PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);

                                node->next = node_list;
                                node_list = node;
                        } 
                 }

                $$ = node_list;
		}}
        ;             

dblink_identifier_col_attrs  
        :  opt_as identifier '('  dblink_column_definition_list ')' 
        {{
             container_2 ctn;
             
	     SET_CONTAINER_2 (ctn, $2, $4);
             $$ = ctn;              
             }}
        ;

dblink_column_definition_list
        :  dblink_column_definition_list ','  dblink_column_definition
           {{
                $$ = parser_make_link($1, $3);
	        PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos);
                }}
        | dblink_column_definition
           {{
               $$ = $1;
               PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
             }}
        ;

dblink_column_definition
        : identifier primitive_type
        {{
                PT_NODE *node;              

                node = parser_new_node (this_parser, PT_ATTR_DEF);
                if (node)                            
                {                    
                        PT_NODE *dt;
                        PT_TYPE_ENUM typ;

                        node->type_enum = typ = TO_NUMBER (CONTAINER_AT_0 ($2));
                        node->data_type = dt = CONTAINER_AT_1 ($2);
                        node->info.attr_def.attr_name = $1;

                        if (typ == PT_TYPE_BFILE || typ == PT_TYPE_CFILE
                            || typ == PT_TYPE_BLOB || typ == PT_TYPE_CLOB
                            || typ == PT_TYPE_OBJECT || typ == PT_TYPE_ENUMERATION)
                          {
                                PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					     MSGCAT_SEMANTIC_DBLINK_NOT_SUPPORTED_TYPE, pt_show_type_enum (typ));
                          }

                        if (typ == PT_TYPE_CHAR && dt)
                        {
                                node->info.attr_def.size_constraint = dt->info.data_type.precision;
                        }
                }

                $$ = node;
		PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
        }}
        ;

opt_access_modifier
    : /*empty*/
      {{
	$$ = PT_PRIVATE;
      }}
    | PRIVATE
      {{
	$$ = PT_PRIVATE;
      }}
    | PUBLIC
      {{
	$$ = PT_PUBLIC;
      }}
    ;

/*
 * In order not to output the error message of AS-IS,
 * opt_or_replace and opt_access_modifier are used in combination with opt_create_synonym.
 * 
 * Query: CREATE PARTITION TABLE;
 * - AS-IS: Syntax error: unexpected 'partition', expecting SYNONYM
 * - TO-BE: Syntax error: unexpected 'partition', expecting CLASS or TABLE
 *
 */
opt_create_synonym
	: /*empty*/
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (0), FROM_NUMBER (PT_PRIVATE));
			$$ = ctn;
		}}
	| PRIVATE
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (0), FROM_NUMBER (PT_PRIVATE));
			$$ = ctn;
		}}
	| PUBLIC
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (0), FROM_NUMBER (PT_PUBLIC));
			$$ = ctn;
		}}
	| OR REPLACE
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (1), FROM_NUMBER (PT_PRIVATE));
			$$ = ctn;
		}}
	| OR REPLACE PRIVATE
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (1), FROM_NUMBER (PT_PRIVATE));
			$$ = ctn;
		}}
	| OR REPLACE PUBLIC
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER (1), FROM_NUMBER (PT_PUBLIC));
			$$ = ctn;
		}}
	;

opt_alter_synonym
	: /*empty*/
		{{
			$$ = NULL;
		}}
	| For class_name_for_synonym
		{{
			$$ = $2;
		}}
	;

sensitivity_label_kind
	: GRADE
		{{
			$$ = PT_SENSITIVITY_LABEL_GRADE;
		}}
	| sensitivity_label_info_type_or_source
		{{
			$$ = $1;
		}}
	;

sensitivity_label_info_type_or_source
	: INFO_TYPE
		{{
			$$ = PT_SENSITIVITY_LABEL_INFO_TYPE;
		}}
	| SOURCE
		{{
			$$ = PT_SENSITIVITY_LABEL_SOURCE;
		}}
	;

sensitivity_label_name
	: char_string_literal
		{{
			PT_NODE *node = $1;

			if (node)
			  {
			    node->type_enum = PT_TYPE_VARCHAR;

			    if (node->info.value.data_value.str->length == 0
				|| node->info.value.data_value.str->length >= DB_MAX_IDENTIFIER_LENGTH)
			      {
				PT_ERRORmf (this_parser, node, MSGCAT_SET_PARSER_SYNTAX,
					    MSGCAT_SYNTAX_INVALID_SENSITIVITY_LABEL_NAME_LEN, DB_MAX_IDENTIFIER_LENGTH - 1);
			      }
			    else
			      {
				(void) pt_check_identifier (this_parser, node,
							    (const char *) node->info.value.data_value.str->bytes);
			      }
			    PT_NODE_PRINT_VALUE_TO_TEXT (this_parser, node);
			  }

			$$ = node;
		}}
	;

opt_sensitivity_label_level
	: /* empty */
		{{
			$$ = NULL;
		}}
	| LEVEL unsigned_int32
		{{
			$$ = $2;
		}}
	;

sensitivity_label_on_column
	: ON_ COLUMN table_column_list '(' sensitivity_label_component_list ')'
		{{
			PT_NODE *node = parser_new_node (this_parser, PT_CREATE_SENSITIVITY_LABEL);

			if (node)
			  {
			    node->info.sensitivity_label.kind = PT_SENSITIVITY_LABEL_COLUMN;
			    node->info.sensitivity_label.target_list = $3;
			    node->info.sensitivity_label.grade = CONTAINER_AT_0 ($5);
			    node->info.sensitivity_label.info_type = CONTAINER_AT_1 ($5);
			    node->info.sensitivity_label.source = CONTAINER_AT_2 ($5);

			    if (node->info.sensitivity_label.grade == NULL)
			      {
				PT_ERRORm (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
					   MSGCAT_SEMANTIC_SENSITIVITY_LABEL_GRADE_REQUIRED);
			      }
			  }

			$$ = node;
			PARSER_SAVE_ERR_CONTEXT ($$, @$.buffer_pos)
		}}
	;

sensitivity_label_component_list
	: sensitivity_label_component_list ',' sensitivity_label_component
		{{
			container_3 ctn = $1;

			pt_fill_sensitivity_label_component_container (this_parser, &ctn, $3);
			$$ = ctn;
		}}
	| sensitivity_label_component
		{{
			container_3 ctn;
			SET_CONTAINER_3 (ctn, NULL, NULL, NULL);

			pt_fill_sensitivity_label_component_container (this_parser, &ctn, $1);
			$$ = ctn;
		}}
	;

sensitivity_label_component
	: sensitivity_label_kind '=' sensitivity_label_name
		{{
			container_2 ctn;
			SET_CONTAINER_2 (ctn, FROM_NUMBER ($1), $3);
			$$ = ctn;
		}}
	;

%%

END_SUPPRESS_WARNING_BISON_FLEX


extern FILE *yyin;

void
_push_msg (int code, int line)
{
  /* line comes from the push_msg() macro and is only there to make the call site
   * identifiable in a debugger. */
  (void) line;
  /* a message past the last slot is only counted, so that each pop_msg () meets its push */
  if (msg_ptr < CSQL_MSG_STACK_SIZE)
    {
      g_msg[msg_ptr] = code;
    }
  msg_ptr++;
}

void
pop_msg ()
{
  if (msg_ptr > 0)
    {
      msg_ptr--;
    }
}

CSQL_PARSER_TLS int parser_function_code = PT_EMPTY;
CSQL_PARSER_TLS size_t json_table_column_count = 0;

static PT_NODE *
parser_make_expr_with_func (PARSER_CONTEXT * parser, FUNC_CODE func_code,
			    PT_NODE * args_list)
{
  PT_NODE *node = NULL;
  PT_NODE *node_function = parser_new_node (parser, PT_FUNCTION);

  if (node_function != NULL)
    {
      node_function->info.function.function_type = func_code;
      node_function->info.function.arg_list = args_list;
      /* nesting through a function call runs arg -> PT_FUNCTION -> holder
       * PT_EXPR; carry the argument depth so the holder's guard sees it */
      node_function->nesting_depth = 1 + pt_nesting_depth_list_max (args_list);

      node =
	parser_make_expression (parser, PT_FUNCTION_HOLDER, node_function, NULL,
				NULL);
    }

  return node;
}

static PT_NODE *
parser_make_func_with_arg_count (PARSER_CONTEXT * parser, FUNC_CODE func_code, PT_NODE * args_list,
                                 size_t min_args, size_t max_args)
{
  size_t count = (size_t) parser_count_list (args_list);
  if (min_args > count || (max_args != 0 && max_args < count))
    {
      // todo - a more clear message
      PT_ERRORmf (parser, args_list, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_INTERNAL_FUNCTION,
                  fcode_get_lowercase_name (func_code));
      // todo - return null?
    }
  return parser_make_expr_with_func (parser, func_code, args_list);
}

static PT_NODE *
parser_make_func_with_arg_count_mod2 (PARSER_CONTEXT * parser, FUNC_CODE func_code, PT_NODE * args_list,
                                      size_t min_args, size_t max_args, size_t mod2)
{
  size_t count = (size_t) parser_count_list (args_list);
  assert (mod2 == 0 || mod2 == 1);
  if (min_args > count || (max_args != 0 && max_args < count) || (count % 2 != mod2))
    {
      // todo - a more clear message
      PT_ERRORmf (parser, args_list, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_INTERNAL_FUNCTION,
                  fcode_get_lowercase_name (func_code));
      // todo - return null?
    }
  return parser_make_expr_with_func (parser, func_code, args_list);
}

PT_NODE *
parser_make_expression (PARSER_CONTEXT * parser, PT_OP_TYPE OP, PT_NODE * arg1, PT_NODE * arg2,
			PT_NODE * arg3)
{
  PT_NODE *expr;
  expr = parser_new_node (parser, PT_EXPR);
  if (expr)
    {
      expr->info.expr.op = OP;
      if (pt_is_operator_logical (expr->info.expr.op))
	{
	  expr->type_enum = PT_TYPE_LOGICAL;
	}

      expr->info.expr.arg1 = arg1;
      expr->info.expr.arg2 = arg2;
      expr->info.expr.arg3 = arg3;

      /* the recursive tree walkers (pt_apply/pt_print/semantic passes) descend
       * one C stack frame per nesting level, so user input must not build an
       * arbitrarily deep tree; demote it to a statement error here instead */
      pt_set_guarded_nesting_depth (parser, expr, 1 + pt_nesting_depth_max3 (arg1, arg2, arg3));

      if (parser_instnum_check == 1 && !pt_instnum_compatibility (expr))
	{
	  PT_ERRORmf2 (parser, expr, MSGCAT_SET_PARSER_SEMANTIC,
		       MSGCAT_SEMANTIC_INSTNUM_COMPATIBILITY_ERR,
		       "INST_NUM() or ROWNUM", "INST_NUM() or ROWNUM");
	}

      if (parser_groupbynum_check == 1 && !pt_groupbynum_compatibility (expr))
	{
	  PT_ERRORmf2 (parser, expr, MSGCAT_SET_PARSER_SEMANTIC,
		       MSGCAT_SEMANTIC_INSTNUM_COMPATIBILITY_ERR,
		       "GROUPBY_NUM()", "GROUPBY_NUM()");
	}

      if (parser_orderbynum_check == 1 && !pt_orderbynum_compatibility (expr))
	{
	  PT_ERRORmf2 (parser, expr, MSGCAT_SET_PARSER_SEMANTIC,
		       MSGCAT_SEMANTIC_INSTNUM_COMPATIBILITY_ERR,
		       "ORDERBY_NUM()", "ORDERBY_NUM()");
	}

      if (PT_IS_SERIAL(OP) || OP == PT_CURRENT_VALUE_BY_OID)
	{
	  parser_cannot_cache = true;
	}

      /* the arguments are not evaluated yet, so the conservative answer is taken: UUID(4) needs no clock but
       * its version is only known at evaluation */
      if (pt_op_reads_statement_clock (OP, NULL) || OP == PT_UUID)
	{
	  parser_si_datetime = true;
	  parser_cannot_cache = true;
	}
    }

  return expr;
}

static PT_NODE *
parser_reverse_link (PT_NODE * list)
{
  PT_NODE *prev = NULL, *curr = list, *next;

  while (curr != NULL)
    {
      next = curr->next;
      curr->next = prev;
      prev = curr;
      curr = next;
    }

  return prev;
}

static PT_NODE *
parser_make_link (PT_NODE * list, PT_NODE * node)
{
  parser_append_node (node, list);
  return list;
}

static PT_NODE *
parser_make_link_or (PT_NODE * list, PT_NODE * node)
{
  parser_append_node_or (node, list);
  return list;
}

static CSQL_PARSER_TLS bool parser_cannot_cache_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS bool *parser_cannot_cache_stack = parser_cannot_cache_stack_default;
static CSQL_PARSER_TLS int parser_cannot_cache_sp = 0;
static CSQL_PARSER_TLS int parser_cannot_cache_limit = STACK_SIZE;

static void
parser_save_and_set_cannot_cache (bool value)
{
  if (parser_cannot_cache_sp >= parser_cannot_cache_limit)
    {
      size_t new_size = parser_cannot_cache_limit * 2 * sizeof (bool);
      bool *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_cannot_cache_stack, parser_cannot_cache_limit * sizeof (bool));
      if (parser_cannot_cache_stack != parser_cannot_cache_stack_default)
	free (parser_cannot_cache_stack);

      parser_cannot_cache_stack = new_p;
      parser_cannot_cache_limit *= 2;
    }

  assert (parser_cannot_cache_sp >= 0);
  parser_cannot_cache_stack[parser_cannot_cache_sp++] = parser_cannot_cache;
  parser_cannot_cache = value;
}

static void
parser_restore_cannot_cache ()
{
  assert (parser_cannot_cache_sp >= 1);
  parser_cannot_cache = parser_cannot_cache_stack[--parser_cannot_cache_sp];
}

static CSQL_PARSER_TLS int parser_si_datetime_saved;

static void
parser_save_and_set_si_datetime (int value)
{
  parser_si_datetime_saved = parser_si_datetime;
  parser_si_datetime = value;
}

static void
parser_restore_si_datetime ()
{
  parser_si_datetime = parser_si_datetime_saved;
}

static CSQL_PARSER_TLS int parser_si_tran_id_saved;

static void
parser_save_and_set_si_tran_id (int value)
{
  parser_si_tran_id_saved = parser_si_tran_id;
  parser_si_tran_id = value;
}

static void
parser_restore_si_tran_id ()
{
  parser_si_tran_id = parser_si_tran_id_saved;
}

static CSQL_PARSER_TLS int parser_cannot_prepare_saved;
static CSQL_PARSER_TLS int parser_has_internal_lob_file_prepare_blocker_saved;
static CSQL_PARSER_TLS int parser_has_other_prepare_blocker_saved;

static void
parser_save_and_set_cannot_prepare (bool value)
{
  parser_cannot_prepare_saved = parser_cannot_prepare;
  parser_has_internal_lob_file_prepare_blocker_saved = parser_has_internal_lob_file_prepare_blocker;
  parser_has_other_prepare_blocker_saved = parser_has_other_prepare_blocker;
  parser_cannot_prepare = value;
  parser_has_internal_lob_file_prepare_blocker = false;
  parser_has_other_prepare_blocker = value;
}

static void
parser_restore_cannot_prepare ()
{
  parser_cannot_prepare = parser_cannot_prepare_saved;
  parser_has_internal_lob_file_prepare_blocker = parser_has_internal_lob_file_prepare_blocker_saved;
  parser_has_other_prepare_blocker = parser_has_other_prepare_blocker_saved;
}

static CSQL_PARSER_TLS int parser_wjc_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_wjc_stack = parser_wjc_stack_default;
static CSQL_PARSER_TLS int parser_wjc_sp = 0;
static CSQL_PARSER_TLS int parser_wjc_limit = STACK_SIZE;

static void
parser_save_and_set_wjc (int value)
{
  if (parser_wjc_sp >= parser_wjc_limit)
    {
      size_t new_size = parser_wjc_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_wjc_stack, parser_wjc_limit * sizeof (int));
      if (parser_wjc_stack != parser_wjc_stack_default)
	free (parser_wjc_stack);

      parser_wjc_stack = new_p;
      parser_wjc_limit *= 2;
    }

  assert (parser_wjc_sp >= 0);
  parser_wjc_stack[parser_wjc_sp++] = parser_within_join_condition;
  parser_within_join_condition = value;
}

static void
parser_restore_wjc ()
{
  assert (parser_wjc_sp >= 1);
  parser_within_join_condition = parser_wjc_stack[--parser_wjc_sp];
}

static CSQL_PARSER_TLS int parser_instnum_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_instnum_stack = parser_instnum_stack_default;
static CSQL_PARSER_TLS int parser_instnum_sp = 0;
static CSQL_PARSER_TLS int parser_instnum_limit = STACK_SIZE;

static void
parser_save_and_set_ic (int value)
{
  if (parser_instnum_sp >= parser_instnum_limit)
    {
      size_t new_size = parser_instnum_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_instnum_stack, parser_instnum_limit * sizeof (int));
      if (parser_instnum_stack != parser_instnum_stack_default)
	free (parser_instnum_stack);

      parser_instnum_stack = new_p;
      parser_instnum_limit *= 2;
    }

  assert (parser_instnum_sp >= 0);
  parser_instnum_stack[parser_instnum_sp++] = parser_instnum_check;
  parser_instnum_check = value;
}

static void
parser_restore_ic ()
{
  assert (parser_instnum_sp >= 1);
  parser_instnum_check = parser_instnum_stack[--parser_instnum_sp];
}

static CSQL_PARSER_TLS int parser_groupbynum_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_groupbynum_stack = parser_groupbynum_stack_default;
static CSQL_PARSER_TLS int parser_groupbynum_sp = 0;
static CSQL_PARSER_TLS int parser_groupbynum_limit = STACK_SIZE;

static void
parser_save_and_set_gc (int value)
{
  if (parser_groupbynum_sp >= parser_groupbynum_limit)
    {
      size_t new_size = parser_groupbynum_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_groupbynum_stack, parser_groupbynum_limit * sizeof (int));
      if (parser_groupbynum_stack != parser_groupbynum_stack_default)
	free (parser_groupbynum_stack);

      parser_groupbynum_stack = new_p;
      parser_groupbynum_limit *= 2;
    }

  assert (parser_groupbynum_sp >= 0);
  parser_groupbynum_stack[parser_groupbynum_sp++] = parser_groupbynum_check;
  parser_groupbynum_check = value;
}

static void
parser_restore_gc ()
{
  assert (parser_groupbynum_sp >= 1);
  parser_groupbynum_check = parser_groupbynum_stack[--parser_groupbynum_sp];
}

static CSQL_PARSER_TLS int parser_orderbynum_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_orderbynum_stack = parser_orderbynum_stack_default;
static CSQL_PARSER_TLS int parser_orderbynum_sp = 0;
static CSQL_PARSER_TLS int parser_orderbynum_limit = STACK_SIZE;

static void
parser_save_and_set_oc (int value)
{
  if (parser_orderbynum_sp >= parser_orderbynum_limit)
    {
      size_t new_size = parser_orderbynum_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_orderbynum_stack, parser_orderbynum_limit * sizeof (int));
      if (parser_orderbynum_stack != parser_orderbynum_stack_default)
	free (parser_orderbynum_stack);

      parser_orderbynum_stack = new_p;
      parser_orderbynum_limit *= 2;
    }

  assert (parser_orderbynum_sp >= 0);
  parser_orderbynum_stack[parser_orderbynum_sp++] = parser_orderbynum_check;
  parser_orderbynum_check = value;
}

static void
parser_restore_oc ()
{
  assert (parser_orderbynum_sp >= 1);
  parser_orderbynum_check = parser_orderbynum_stack[--parser_orderbynum_sp];
}

static CSQL_PARSER_TLS int parser_sysc_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_sysc_stack = parser_sysc_stack_default;
static CSQL_PARSER_TLS int parser_sysc_sp = 0;
static CSQL_PARSER_TLS int parser_sysc_limit = STACK_SIZE;

static void
parser_save_and_set_sysc (int value)
{
  if (parser_sysc_sp >= parser_sysc_limit)
    {
      size_t new_size = parser_sysc_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_sysc_stack, parser_sysc_limit * sizeof (int));
      if (parser_sysc_stack != parser_sysc_stack_default)
	free (parser_sysc_stack);

      parser_sysc_stack = new_p;
      parser_sysc_limit *= 2;
    }

  assert (parser_sysc_sp >= 0);
  parser_sysc_stack[parser_sysc_sp++] = parser_sysconnectbypath_check;
  parser_sysconnectbypath_check = value;
}

static void
parser_restore_sysc ()
{
  assert (parser_sysc_sp >= 1);
  parser_sysconnectbypath_check = parser_sysc_stack[--parser_sysc_sp];
}

static CSQL_PARSER_TLS int parser_prc_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_prc_stack = parser_prc_stack_default;
static CSQL_PARSER_TLS int parser_prc_sp = 0;
static CSQL_PARSER_TLS int parser_prc_limit = STACK_SIZE;

static void
parser_save_and_set_prc (int value)
{
  if (parser_prc_sp >= parser_prc_limit)
    {
      size_t new_size = parser_prc_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_prc_stack, parser_prc_limit * sizeof (int));
      if (parser_prc_stack != parser_prc_stack_default)
	free (parser_prc_stack);

      parser_prc_stack = new_p;
      parser_prc_limit *= 2;
    }

  assert (parser_prc_sp >= 0);
  parser_prc_stack[parser_prc_sp++] = parser_prior_check;
  parser_prior_check = value;
}

static void
parser_restore_prc ()
{
  assert (parser_prc_sp >= 1);
  parser_prior_check = parser_prc_stack[--parser_prc_sp];
}

static CSQL_PARSER_TLS int parser_cbrc_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_cbrc_stack = parser_cbrc_stack_default;
static CSQL_PARSER_TLS int parser_cbrc_sp = 0;
static CSQL_PARSER_TLS int parser_cbrc_limit = STACK_SIZE;

static void
parser_save_and_set_cbrc (int value)
{
  if (parser_cbrc_sp >= parser_cbrc_limit)
    {
      size_t new_size = parser_cbrc_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_cbrc_stack, parser_cbrc_limit * sizeof (int));
      if (parser_cbrc_stack != parser_cbrc_stack_default)
	free (parser_cbrc_stack);

      parser_cbrc_stack = new_p;
      parser_cbrc_limit *= 2;
    }

  assert (parser_cbrc_sp >= 0);
  parser_cbrc_stack[parser_cbrc_sp++] = parser_connectbyroot_check;
  parser_connectbyroot_check = value;
}

static void
parser_restore_cbrc ()
{
  assert (parser_cbrc_sp >= 1);
  parser_connectbyroot_check = parser_cbrc_stack[--parser_cbrc_sp];
}

static CSQL_PARSER_TLS int parser_serc_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_serc_stack = parser_serc_stack_default;
static CSQL_PARSER_TLS int parser_serc_sp = 0;
static CSQL_PARSER_TLS int parser_serc_limit = STACK_SIZE;

static void
parser_save_and_set_serc (int value)
{
  if (parser_serc_sp >= parser_serc_limit)
    {
      size_t new_size = parser_serc_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_serc_stack, parser_serc_limit * sizeof (int));
      if (parser_serc_stack != parser_serc_stack_default)
	free (parser_serc_stack);

      parser_serc_stack = new_p;
      parser_serc_limit *= 2;
    }

  assert (parser_serc_sp >= 0);
  parser_serc_stack[parser_serc_sp++] = parser_serial_check;
  parser_serial_check = value;
}

static void
parser_restore_serc ()
{
  assert (parser_serc_sp >= 1);
  parser_serial_check = parser_serc_stack[--parser_serc_sp];
}

static CSQL_PARSER_TLS int parser_pseudoc_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_pseudoc_stack = parser_pseudoc_stack_default;
static CSQL_PARSER_TLS int parser_pseudoc_sp = 0;
static CSQL_PARSER_TLS int parser_pseudoc_limit = STACK_SIZE;

static void
parser_save_and_set_pseudoc (int value)
{
  if (parser_pseudoc_sp >= parser_pseudoc_limit)
    {
      size_t new_size = parser_pseudoc_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_pseudoc_stack, parser_pseudoc_limit * sizeof (int));
      if (parser_pseudoc_stack != parser_pseudoc_stack_default)
	free (parser_pseudoc_stack);

      parser_pseudoc_stack = new_p;
      parser_pseudoc_limit *= 2;
    }

  assert (parser_pseudoc_sp >= 0);
  parser_pseudoc_stack[parser_pseudoc_sp++] = parser_pseudocolumn_check;
  parser_pseudocolumn_check = value;
}

static void
parser_restore_pseudoc ()
{
  assert (parser_pseudoc_sp >= 1);
  parser_pseudocolumn_check = parser_pseudoc_stack[--parser_pseudoc_sp];
}

static CSQL_PARSER_TLS int parser_sqc_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_sqc_stack = parser_sqc_stack_default;
static CSQL_PARSER_TLS int parser_sqc_sp = 0;
static CSQL_PARSER_TLS int parser_sqc_limit = STACK_SIZE;

static void
parser_save_and_set_sqc (int value)
{
  if (parser_sqc_sp >= parser_sqc_limit)
    {
      size_t new_size = parser_sqc_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_sqc_stack, parser_sqc_limit * sizeof (int));
      if (parser_sqc_stack != parser_sqc_stack_default)
	free (parser_sqc_stack);

      parser_sqc_stack = new_p;
      parser_sqc_limit *= 2;
    }

  assert (parser_sqc_sp >= 0);
  parser_sqc_stack[parser_sqc_sp++] = parser_subquery_check;
  parser_subquery_check = value;
}

static void
parser_restore_sqc ()
{
  assert (parser_sqc_sp >= 1);
  parser_subquery_check = parser_sqc_stack[--parser_sqc_sp];
}

static CSQL_PARSER_TLS int parser_hvar_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_hvar_stack = parser_hvar_stack_default;
static CSQL_PARSER_TLS int parser_hvar_sp = 0;
static CSQL_PARSER_TLS int parser_hvar_limit = STACK_SIZE;

static void
parser_save_and_set_hvar (int value)
{
  if (parser_hvar_sp >= parser_hvar_limit)
    {
      size_t new_size = parser_hvar_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_hvar_stack, parser_hvar_limit * sizeof (int));
      if (parser_hvar_stack != parser_hvar_stack_default)
	free (parser_hvar_stack);

      parser_hvar_stack = new_p;
      parser_hvar_limit *= 2;
    }

  assert (parser_hvar_sp >= 0);
  parser_hvar_stack[parser_hvar_sp++] = parser_hostvar_check;
  parser_hostvar_check = value;
}

static void
parser_restore_hvar ()
{
  assert (parser_hvar_sp >= 1);
  parser_hostvar_check = parser_hvar_stack[--parser_hvar_sp];
}

static CSQL_PARSER_TLS int parser_oracle_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_oracle_stack = parser_oracle_stack_default;
static CSQL_PARSER_TLS int parser_oracle_sp = 0;
static CSQL_PARSER_TLS int parser_oracle_limit = STACK_SIZE;

static void
parser_save_found_Oracle_outer ()
{
  if (parser_oracle_sp >= parser_oracle_limit)
    {
      size_t new_size = parser_oracle_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_oracle_stack, parser_oracle_limit * sizeof (int));
      if (parser_oracle_stack != parser_oracle_stack_default)
	free (parser_oracle_stack);

      parser_oracle_stack = new_p;
      parser_oracle_limit *= 2;
    }

  assert (parser_oracle_sp >= 0);
  parser_oracle_stack[parser_oracle_sp++] = parser_found_Oracle_outer;
}

static void
parser_restore_found_Oracle_outer ()
{
  assert (parser_oracle_sp >= 1);
  parser_found_Oracle_outer = parser_oracle_stack[--parser_oracle_sp];
}

static CSQL_PARSER_TLS PT_NODE *parser_alter_node_saved;

static void
parser_save_alter_node (PT_NODE * node)
{
  parser_alter_node_saved = node;
}

static PT_NODE *
parser_get_alter_node ()
{
  return parser_alter_node_saved;
}

static CSQL_PARSER_TLS PT_NODE *parser_attr_def_one_saved;

static void
parser_save_attr_def_one (PT_NODE * node)
{
  parser_attr_def_one_saved = node;
}

static PT_NODE *
parser_get_attr_def_one ()
{
  return parser_attr_def_one_saved;
}

static void
parser_reject_non_normal_attr_storage (PARSER_CONTEXT * parser, PT_NODE * node)
{
  if (node == NULL || node->info.attr_def.attr_storage == PT_ATTR_STORAGE_UNSET
      || (node->info.attr_def.attr_type != PT_SHARED && node->info.attr_def.attr_type != PT_META_ATTR))
    {
      return;
    }

  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_ATT_OR_SHARED_CANT_SET_STORAGE,
	      node->info.attr_def.attr_name->info.name.original);
  node->info.attr_def.attr_storage = PT_ATTR_STORAGE_UNSET;
}

static CSQL_PARSER_TLS PT_NODE *parser_orderby_node_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS PT_NODE **parser_orderby_node_stack = parser_orderby_node_stack_default;
static CSQL_PARSER_TLS int parser_orderby_node_sp = 0;
static CSQL_PARSER_TLS int parser_orderby_node_limit = STACK_SIZE;

static void
parser_push_orderby_node (PT_NODE * node)
{
  if (parser_orderby_node_sp >= parser_orderby_node_limit)
    {
      size_t new_size = parser_orderby_node_limit * 2 * sizeof (PT_NODE **);
      PT_NODE **new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_orderby_node_stack, parser_orderby_node_limit * sizeof (PT_NODE *));
      if (parser_orderby_node_stack != parser_orderby_node_stack_default)
	free (parser_orderby_node_stack);

      parser_orderby_node_stack = new_p;
      parser_orderby_node_limit *= 2;
    }

  assert (parser_orderby_node_sp >= 0);
  parser_orderby_node_stack[parser_orderby_node_sp++] = node;
}

static PT_NODE *
parser_top_orderby_node ()
{
  assert (parser_orderby_node_sp >= 1);
  return parser_orderby_node_stack[parser_orderby_node_sp - 1];
}

static PT_NODE *
parser_pop_orderby_node ()
{
  assert (parser_orderby_node_sp >= 1);
  return parser_orderby_node_stack[--parser_orderby_node_sp];
}

static CSQL_PARSER_TLS PT_NODE *parser_select_node_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS PT_NODE **parser_select_node_stack = parser_select_node_stack_default;
static CSQL_PARSER_TLS int parser_select_node_sp = 0;
static CSQL_PARSER_TLS int parser_select_node_limit = STACK_SIZE;

static void
parser_push_select_stmt_node (PT_NODE * node)
{
  if (parser_select_node_sp >= parser_select_node_limit)
    {
      size_t new_size = parser_select_node_limit * 2 * sizeof (PT_NODE **);
      PT_NODE **new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_select_node_stack, parser_select_node_limit * sizeof (PT_NODE *));
      if (parser_select_node_stack != parser_select_node_stack_default)
	free (parser_select_node_stack);

      parser_select_node_stack = new_p;
      parser_select_node_limit *= 2;
    }

  assert (parser_select_node_sp >= 0);
  parser_select_node_stack[parser_select_node_sp++] = node;
}

static PT_NODE *
parser_top_select_stmt_node ()
{
  assert (parser_select_node_sp >= 1);
  return parser_select_node_stack[parser_select_node_sp - 1];
}

static PT_NODE *
parser_pop_select_stmt_node ()
{
  assert (parser_select_node_sp >= 1);
  return parser_select_node_stack[--parser_select_node_sp];
}

static bool
parser_is_select_stmt_node_empty ()
{
  return parser_select_node_sp < 1;
}

static CSQL_PARSER_TLS PT_NODE *parser_hint_node_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS PT_NODE **parser_hint_node_stack = parser_hint_node_stack_default;
static CSQL_PARSER_TLS int parser_hint_node_sp = 0;
static CSQL_PARSER_TLS int parser_hint_node_limit = STACK_SIZE;

static void
parser_push_hint_node (PT_NODE * node)
{
  if (parser_hint_node_sp >= parser_hint_node_limit)
    {
      size_t new_size = parser_hint_node_limit * 2 * sizeof (PT_NODE **);
      PT_NODE **new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_hint_node_stack, parser_hint_node_limit * sizeof (PT_NODE *));
      if (parser_hint_node_stack != parser_hint_node_stack_default)
	free (parser_hint_node_stack);

      parser_hint_node_stack = new_p;
      parser_hint_node_limit *= 2;
    }

  assert (parser_hint_node_sp >= 0);
  parser_hint_node_stack[parser_hint_node_sp++] = node;
}

static PT_NODE *
parser_top_hint_node ()
{
  assert (parser_hint_node_sp >= 1);
  return parser_hint_node_stack[parser_hint_node_sp - 1];
}

static PT_NODE *
parser_pop_hint_node ()
{
  assert (parser_hint_node_sp >= 1);
  return parser_hint_node_stack[--parser_hint_node_sp];
}

static bool
parser_is_hint_node_empty ()
{
  return parser_hint_node_sp < 1;
}

static CSQL_PARSER_TLS int parser_join_type_stack_default[STACK_SIZE];
static CSQL_PARSER_TLS int *parser_join_type_stack = parser_join_type_stack_default;
static CSQL_PARSER_TLS int parser_join_type_sp = 0;
static CSQL_PARSER_TLS int parser_join_type_limit = STACK_SIZE;

static void
parser_push_join_type (int v)
{
  if (parser_join_type_sp >= parser_join_type_limit)
    {
      size_t new_size = parser_join_type_limit * 2 * sizeof (int);
      int *new_p = malloc (new_size);
      if (new_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
		  ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return;
	}

      memcpy (new_p, parser_join_type_stack, parser_join_type_limit * sizeof (int));
      if (parser_join_type_stack != parser_join_type_stack_default)
	free (parser_join_type_stack);

      parser_join_type_stack = new_p;
      parser_join_type_limit *= 2;
    }

  assert (parser_join_type_sp >= 0);
  parser_join_type_stack[parser_join_type_sp++] = v;
}

static int
parser_top_join_type ()
{
  assert (parser_join_type_sp >= 1);
  return parser_join_type_stack[parser_join_type_sp - 1];
}

static int
parser_pop_join_type ()
{
  assert (parser_join_type_sp >= 1);
  return parser_join_type_stack[--parser_join_type_sp];
}

static CSQL_PARSER_TLS bool parser_is_reverse_saved;

static void
parser_save_is_reverse (bool v)
{
  parser_is_reverse_saved = v;
}

static bool
parser_get_is_reverse ()
{
  return parser_is_reverse_saved;
}

static int
parser_count_list (PT_NODE * list)
{
  int i = 0;
  PT_NODE *p = list;

  while (p)
    {
      p = p->next;
      i++;
    }

  return i;
}

static int
parser_count_prefix_columns (PT_NODE * list, int * arg_count)
{
  int i = 0;
  PT_NODE *p = list;

  *arg_count = 0;

  while (p)
    {
      if (p->node_type == PT_SORT_SPEC)
	{
	  if (p->info.sort_spec.expr->node_type == PT_FUNCTION)
	    {
	      PT_NODE *expr = p->info.sort_spec.expr;
	      PT_NODE *arg_list = expr->info.function.arg_list;
	      if (expr->info.function.function_type == PT_GENERIC && (arg_list != NULL) && (arg_list->next == NULL)
		  && (arg_list->node_type == PT_VALUE))
		{
		  /* it might be a prefixed column */
		  i++;
		}
	    }
	}

      /* count all arguments */
      *arg_count = (*arg_count) + 1;
      p = p->next;
    }

  return i;
}

static void
parser_initialize_parser_context (void)
{
  parser_select_node_sp = 0;
  parser_orderby_node_sp = 0;
  parser_oracle_sp = 0;
  parser_orderbynum_sp = 0;
  parser_groupbynum_sp = 0;
  parser_instnum_sp = 0;
  parser_wjc_sp = 0;
  parser_cannot_cache_sp = 0;
  parser_hint_node_sp = 0;

  parser_save_is_reverse (false);
}

#if defined (SERVER_MODE)
/* a save/restore stack that outgrew STACK_SIZE is malloc'ed per thread; release it when the thread exits */
void
parser_free_grown_stacks (void)
{
#define PARSER_FREE_GROWN_STACK(name) \
  do \
    { \
      if (name##_stack != name##_stack_default) \
	{ \
	  free (name##_stack); \
	  name##_stack = name##_stack_default; \
	  name##_limit = STACK_SIZE; \
	} \
    } \
  while (0)

  PARSER_FREE_GROWN_STACK (parser_cannot_cache);
  PARSER_FREE_GROWN_STACK (parser_wjc);
  PARSER_FREE_GROWN_STACK (parser_instnum);
  PARSER_FREE_GROWN_STACK (parser_groupbynum);
  PARSER_FREE_GROWN_STACK (parser_orderbynum);
  PARSER_FREE_GROWN_STACK (parser_sysc);
  PARSER_FREE_GROWN_STACK (parser_prc);
  PARSER_FREE_GROWN_STACK (parser_cbrc);
  PARSER_FREE_GROWN_STACK (parser_serc);
  PARSER_FREE_GROWN_STACK (parser_pseudoc);
  PARSER_FREE_GROWN_STACK (parser_sqc);
  PARSER_FREE_GROWN_STACK (parser_hvar);
  PARSER_FREE_GROWN_STACK (parser_oracle);
  PARSER_FREE_GROWN_STACK (parser_orderby_node);
  PARSER_FREE_GROWN_STACK (parser_select_node);
  PARSER_FREE_GROWN_STACK (parser_hint_node);
  PARSER_FREE_GROWN_STACK (parser_join_type);
#undef PARSER_FREE_GROWN_STACK
}
#endif /* SERVER_MODE */


static void
parser_remove_dummy_select (PT_NODE ** ent_inout)
{
  PT_NODE *ent = *ent_inout;

  if (ent
      && ent->info.spec.derived_table_type == PT_IS_SUBQUERY
      && ent->info.spec.as_attr_list == NULL /* no attr_list */ )
    {

      PT_NODE *subq, *new_ent;

      /* remove dummy select from FROM clause
       *
       * for example:
       * case 1 (simple spec):
       *              FROM (SELECT * FROM x) AS s
       * -> FROM x AS s
       * case 2 (nested spec):
       *              FROM (SELECT * FROM (SELECT a, b FROM bas) y(p, q)) x
       * -> FROM (SELECT a, b FROM bas) x(p, q)
       *
       * Note: Subqueries with CTEs are not removed
       */
      if ((subq = ent->info.spec.derived_table)
	        && subq->node_type == PT_SELECT
	        && PT_SELECT_INFO_IS_FLAGED (subq, PT_SELECT_INFO_DUMMY))
        {
          if (subq->info.query.q.select.from && subq->info.query.with == NULL)
      	   {
          	  if (PT_SELECT_INFO_IS_FLAGED (subq, PT_SELECT_INFO_FOR_UPDATE))
            	    {
            	      /* the FOR UPDATE clause cannot be used in subqueries */
            	      PT_ERRORm (this_parser, subq, MSGCAT_SET_PARSER_SEMANTIC,
          			 MSGCAT_SEMANTIC_INVALID_USE_FOR_UPDATE_CLAUSE);
          	      }
          	  else
          	      {
          	        new_ent = subq->info.query.q.select.from;
          	        subq->info.query.q.select.from = NULL;

          	        /* free, reset new_spec's range_var, as_attr_list */
          	        if (new_ent->info.spec.range_var)
              		    {
              		    parser_free_node (this_parser, new_ent->info.spec.range_var);
              		    new_ent->info.spec.range_var = NULL;
              		    }

                      new_ent->info.spec.flag = (PT_SPEC_FLAG) (new_ent->info.spec.flag | PT_SPEC_FLAG_DUMMY_REMOVED);
            	      new_ent->info.spec.range_var = ent->info.spec.range_var;
            	      ent->info.spec.range_var = NULL;

            	      /* free old ent, reset to new_ent */
            	      parser_free_node (this_parser, ent);
            	      *ent_inout = new_ent;
            	    }
	          }
          else
            {
              /* not dummy */
              PT_SELECT_INFO_CLEAR_FLAG (subq, PT_SELECT_INFO_DUMMY);
            }
        }
    }
}


static PT_NODE *
parser_make_date_lang (int arg_cnt, PT_NODE * arg3)
{
  PT_NODE *date_lang = NULL;
  if (arg3 && arg_cnt == 3)
    {
      char *lang_str;
      if (arg3->node_type == PT_VALUE)
	{
	  if (arg3->type_enum == PT_TYPE_CHAR && arg3->info.value.data_value.str != NULL)
	    {
	      date_lang = parser_new_node (this_parser, PT_VALUE);
	      if (!date_lang)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (PT_NODE));
		  return NULL;
		}
	      int flag = 0;
	      lang_str = (char *) arg3->info.value.data_value.str->bytes;
	      if (lang_set_flag_from_lang (lang_str, 1, 1, &flag))
		{
		  //PT_ERROR (this_parser, arg3, "check syntax at 'date_lang'");
                  PT_ERRORmf (this_parser, arg3, MSGCAT_SET_ERROR, -(ER_LOCALE_LANG_NOT_AVAILABLE), lang_str);
		}
	      date_lang->info.value.data_value.i = (long) flag;
	      date_lang->type_enum = PT_TYPE_INTEGER;
	      parser_free_node (this_parser, arg3);
	    }
	}
      else if (arg3->node_type == PT_HOST_VAR)
	{
	  date_lang = arg3;
	} 
      else if (this_parser->flag.is_parsing_static_sql)
        {
           if (arg3->node_type == PT_EXPR && arg3->info.expr.op == PT_CAST)
             {
                PT_NODE * node = arg3->info.expr.cast_type; 
                if (node->node_type == PT_DATA_TYPE && PT_IS_SIMPLE_CHAR_STRING_TYPE(node->type_enum))
                  {  
                    date_lang = arg3;
                  }
             }
        }

      if (date_lang == NULL)
	{ 	  
          PT_ERRORm (this_parser, arg3, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_SUPPORT_TYPE_TO_DATE_LANG);

	  date_lang = arg3;
	}
    }
  else
    {
      date_lang = parser_new_node (this_parser, PT_VALUE);
      if (date_lang)
	{
	  const char *lang_str;
	  int flag = 0;

	  date_lang->type_enum = PT_TYPE_INTEGER;
	  lang_str = prm_get_string_value (PRM_ID_INTL_DATE_LANG);

	  lang_set_flag_from_lang (lang_str, (arg_cnt == 1) ? 0 : 1, 0, &flag);

	  date_lang->info.value.data_value.i = (long) flag;
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (PT_NODE));
	  return NULL;
	}

    }
  return date_lang;
}

static PT_NODE *
parser_make_number_lang (const int argc)
{
  PT_NODE *number_lang = parser_new_node (this_parser, PT_VALUE);

  if (number_lang)
    {
      const char *lang_str;
      int flag = 0;

      number_lang->type_enum = PT_TYPE_INTEGER;
      lang_str = prm_get_string_value (PRM_ID_INTL_NUMBER_LANG);

      lang_set_flag_from_lang (lang_str, (argc >= 2) ? 1 : 0, (argc == 3) ? 1 : 0, &flag);

      number_lang->info.value.data_value.i = (long) flag;
    }

  return number_lang;
}

#if YYDEBUG
static void
parser_init_yydebug (void)
{
  static int initialized = 0;
  if (!initialized)
    {
      const char *env = getenv ("CUBRID_PARSER_DEBUG");
      if (env && env[0] == '1')
        {
          yydebug = 1;
        }
      initialized = 1;
    }
}
#endif

PT_NODE **
parser_main (PARSER_CONTEXT * parser)
{
  long desc_index = 0;
  long i, top;
  int rv, yybuffer_pos_save, yyline_start_pos_save, yylineno_prev_save, yylineno_save; 
  int yytoken_start_line_save, yytoken_start_column_save;
  YYLTYPE yylloc_save;

  PARSER_CONTEXT *this_parser_saved;

  if (!parser)
    return 0;

  parser_output_host_index = parser_input_host_index = desc_index = 0;

  this_parser_saved = this_parser;

  this_parser = parser;

  dbcs_start_input ();
   
  yybuffer_pos_save = yybuffer_pos;
  yyline_start_pos_save = yyline_start_pos; 
  yylineno_prev_save = yylineno_prev;
  yylineno_save = csql_yyget_lineno();
  yybuffer_pos=0;
  yylloc_save = csql_yylloc; 
  yytoken_start_line_save = yytoken_start_line;
  yytoken_start_column_save = yytoken_start_column;

  is_dblink_query_string = 0;
  expecting_pl_lang_spec = 0;
  expecting_pkg_plcsql_text = 0;
  expecting_trigger_plcsql_block = 0;
  csql_yylloc.buffer_pos=0;

  g_query_string = NULL;
  g_query_string_pos = 0;
  g_query_string_len = 0;
  g_original_buffer_len = 0;

  pt_initialize_hint(parser, pt_hint_table ()); 
#if YYDEBUG
  parser_init_yydebug ();
#endif
  struct parser_glr_exit glr_saved = parser_glr;
  rv = yyparse ();
  parser_glr = glr_saved;

  // parser_main can be reentered while executing statements loaded by loaddb -s.
  // During the loaddb -s, the yybuffer_pos must not be currupted.
  yybuffer_pos = yybuffer_pos_save;
  yyline_start_pos = yyline_start_pos_save;
  yylineno_prev = yylineno_prev_save;
  csql_yyset_lineno(yylineno_save);
  csql_yylloc = yylloc_save;
  yytoken_start_line = yytoken_start_line_save;
  yytoken_start_column = yytoken_start_column_save;

  pt_cleanup_hint (parser, pt_hint_table ());

  if (pt_has_error (parser) || parser->stack_top <= 0 || !parser->node_stack)
    {
      parser->statements = NULL;
    }
  else
    {
      /* create array of result statements */
      parser->statements = (PT_NODE **) parser_alloc (parser,
						      (1 +
						       parser->stack_top) *
						      sizeof (PT_NODE *));
      if (parser->statements)
	{
	  for (i = 0, top = parser->stack_top; i < top; i++)
	    {
	      parser->statements[i] = parser->node_stack[i];
	    }
	  parser->statements[top] = NULL;
	}
      /* record parser_input_host_index into parser->host_var_count for later use;
	 e.g. parser_set_host_variables(), auto-parameterized query */
      parser->host_var_count = parser_input_host_index;
      if (parser->static_sql_host_vars != NULL && parser->host_var_count > 0
          && pt_record_static_sql_host_var (parser, parser->host_var_count - 1, -1, -1, NULL) != NO_ERROR)
        {
          PT_ERRORm (parser, NULL, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
        }
      if (parser->host_var_count > 0)
	{
	  /* allocate place holder for host variables */
	  parser->host_variables = (DB_VALUE *)
	      malloc (parser->host_var_count * sizeof (DB_VALUE));
	  if (parser->host_variables)
	    {
	      memset (parser->host_variables, 0,
    			  parser->host_var_count * sizeof (DB_VALUE));
	    }
	  else
	    {
	      parser->statements = NULL;
	      goto end;
	    }

	  parser->host_var_expected_domains = (TP_DOMAIN **)
	      malloc (parser->host_var_count * sizeof (TP_DOMAIN *));
	  if (parser->host_var_expected_domains)
	    {
	      for (i = 0; i < parser->host_var_count; i++)
		{
		  parser->host_var_expected_domains[i] =
		      tp_domain_resolve_default (DB_TYPE_UNKNOWN);
		}
	    }
	  else
	    {
	      free_and_init (parser->host_variables);
	      parser->statements = NULL;
	    }
	  for (i = 0; i < parser->host_var_count; i++)
	    {
	      db_make_null (&parser->host_variables[i]);
	    }
	}
    }

end:
  this_parser = this_parser_saved;
  return parser->statements;
}





extern CSQL_PARSER_TLS int parser_yyinput_single_mode;
int
parse_one_statement (int state)
{
  int rv;

  if (state == 0)
    {
      // a new session starts. reset line and column number.
      csql_yyset_lineno (1);

      // and forget where the input of the previous file ended
      parser_yyinput_init_single_mode ();
      
      // init only for the first time in order to make csql_yylloc.buffer_pos identical to the file pos
      yybuffer_pos=0;

      return 0;
    }

  this_parser->statement_number = 0;

  parser_yyinput_single_mode = 1;

  is_dblink_query_string = 0;
  expecting_pl_lang_spec = 0;
  expecting_pkg_plcsql_text = 0;
  expecting_trigger_plcsql_block = 0;
  csql_yylloc.buffer_pos=0;

  g_query_string = NULL;
  g_query_string_pos = 0;
  g_query_string_len = 0;
  g_original_buffer_len = 0;

  pt_initialize_hint(this_parser, pt_hint_table ());
  struct parser_glr_exit glr_saved = parser_glr;
  rv = yyparse ();
  parser_glr = glr_saved;
  pt_cleanup_hint (this_parser, pt_hint_table ());

  if (parser_statement_OK)
    this_parser->statement_number = 1;
  else
    parser_statement_OK = 1;

  parser_yyinput_single_mode = 0;

  return 0;
}

/* NOTICE:
  parser_hint_table.tokens must be written in uppercase.
  It must start with an English capital letter.
*/
#define INIT_PT_HINT(key, type) {key, NULL, type, 0, false}
static CSQL_PARSER_TLS PT_HINT parser_hint_table[] = {
  INIT_PT_HINT("ORDERED", PT_HINT_ORDERED),
  INIT_PT_HINT("LEADING", PT_HINT_LEADING),
  INIT_PT_HINT("NO_INDEX_SS", PT_HINT_NO_INDEX_SS),
  INIT_PT_HINT("INDEX_SS", PT_HINT_INDEX_SS),
  INIT_PT_HINT("USE_NL", PT_HINT_USE_NL),
  INIT_PT_HINT("USE_IDX", PT_HINT_USE_IDX),
  INIT_PT_HINT("USE_MERGE", PT_HINT_USE_MERGE),
  INIT_PT_HINT("RECOMPILE", PT_HINT_RECOMPILE),
  INIT_PT_HINT("LOCK_TIMEOUT", PT_HINT_LK_TIMEOUT),
  INIT_PT_HINT("NO_LOGGING", PT_HINT_NO_LOGGING),
  INIT_PT_HINT("QUERY_CACHE", PT_HINT_QUERY_CACHE),
  INIT_PT_HINT("SQL_CACHE", PT_HINT_QUERY_CACHE),
  INIT_PT_HINT("QUERY_NO_CACHE", PT_HINT_QUERY_NO_CACHE),
  INIT_PT_HINT("SQL_NO_CACHE", PT_HINT_QUERY_NO_CACHE),
  INIT_PT_HINT("REEXECUTE", PT_HINT_REEXECUTE),
  INIT_PT_HINT("JDBC_CACHE", PT_HINT_JDBC_CACHE),
  INIT_PT_HINT("USE_DESC_IDX", PT_HINT_USE_IDX_DESC),
  INIT_PT_HINT("NO_COVERING_IDX", PT_HINT_NO_COVERING_IDX),
  INIT_PT_HINT("INSERT_EXECUTION_MODE", PT_HINT_INSERT_MODE),
  INIT_PT_HINT("NO_DESC_IDX", PT_HINT_NO_IDX_DESC),
  INIT_PT_HINT("NO_MULTI_RANGE_OPT", PT_HINT_NO_MULTI_RANGE_OPT),
  INIT_PT_HINT("USE_UPDATE_IDX", PT_HINT_USE_UPDATE_IDX),
  INIT_PT_HINT("USE_INSERT_IDX", PT_HINT_USE_INSERT_IDX),
  INIT_PT_HINT("NO_SORT_LIMIT", PT_HINT_NO_SORT_LIMIT),
  INIT_PT_HINT("NO_HASH_AGGREGATE", PT_HINT_NO_HASH_AGGREGATE),
  INIT_PT_HINT("NO_HASH_LIST_SCAN", PT_HINT_NO_HASH_LIST_SCAN),
  INIT_PT_HINT("NO_PUSH_PRED", PT_HINT_NO_PUSH_PRED),
  INIT_PT_HINT("NO_MERGE", PT_HINT_NO_MERGE),
  INIT_PT_HINT("NO_UNNEST", PT_HINT_NO_UNNEST),
  INIT_PT_HINT("NO_PUSH_GROUP_BY", PT_HINT_NO_PUSH_GROUP_BY),
  INIT_PT_HINT("NO_SUBQUERY_CACHE", PT_HINT_NO_SUBQUERY_CACHE),
  INIT_PT_HINT("NO_PARALLEL_SCAN", PT_HINT_NO_PARALLEL_SCAN),
  INIT_PT_HINT("NO_PARALLEL_SUBQUERY", PT_HINT_NO_PARALLEL_SUBQUERY),
  INIT_PT_HINT("NO_PARALLEL_HASH_JOIN", PT_HINT_NO_PARALLEL_HASH_JOIN),
  INIT_PT_HINT("PARALLEL", PT_HINT_PARALLEL),
  INIT_PT_HINT("DBLINK_NO_PUSH_DOWN_SUBQ", PT_HINT_DBLINK_NO_PUSH_DOWN_SUBQ),
  INIT_PT_HINT("ROW_SNAPSHOT", PT_HINT_ROW_SNAPSHOT),
  INIT_PT_HINT("NO_ROW_SNAPSHOT", PT_HINT_NO_ROW_SNAPSHOT),
  INIT_PT_HINT("NO_ELIMINATE_JOIN", PT_HINT_NO_ELIMINATE_JOIN),
  INIT_PT_HINT("SKIP_UPDATE_NULL", PT_HINT_SKIP_UPDATE_NULL),
  INIT_PT_HINT("NO_INDEX_LS", PT_HINT_NO_INDEX_LS),
  INIT_PT_HINT("INDEX_LS", PT_HINT_INDEX_LS),
  INIT_PT_HINT("SELECT_RECORD_INFO", PT_HINT_SELECT_RECORD_INFO),
  INIT_PT_HINT("SELECT_PAGE_INFO", PT_HINT_SELECT_PAGE_INFO),
  INIT_PT_HINT("SELECT_KEY_INFO", PT_HINT_SELECT_KEY_INFO),
  INIT_PT_HINT("SELECT_BTREE_NODE_INFO", PT_HINT_SELECT_BTREE_NODE_INFO),
  INIT_PT_HINT("USE_SBR", PT_HINT_USE_SBR),
  INIT_PT_HINT("NO_SUPPLEMENTAL_LOG", PT_HINT_NO_SUPPLEMENTAL_LOG),
  INIT_PT_HINT("USE_HASH", PT_HINT_USE_HASH),
  INIT_PT_HINT("NO_USE_HASH", PT_HINT_NO_USE_HASH),
  INIT_PT_HINT("INLINE", PT_HINT_INLINE_CTE),
  INIT_PT_HINT("MATERIALIZE", PT_HINT_MATERIALIZE_CTE),
  INIT_PT_HINT("BIND_SENSITIVE", PT_HINT_BIND_SENSITIVE),
  {NULL, NULL, -1, 0, false}		/* mark as end */
};

/* cross-TU access to the thread_local hint table.  An extern
 * declaration of an unsized thread_local array is unusable (gcc cannot
 * form the TLS wrapper's reference type), so consumers call this instead. */
PT_HINT *
pt_hint_table (void)
{
  return parser_hint_table;
}



PT_NODE *
parser_keyword_func (const char *name, PT_NODE * args)
{
  PT_NODE *node;
  PT_NODE *top_node;
  PT_NODE *a1, *a2, *a3;
  FUNCTION_MAP *key;
  int c;
  PT_NODE *val, *between_ge_lt, *between;


  parser_function_code = PT_EMPTY;
  c = parser_count_list (args);
  if (this_parser->flag.read_blob_clob_as_external)
    {
      const char *external_name = pt_external_lob_function_name (name, (int) strlen (name));
      if (external_name != NULL)
	{
	  this_parser->flag.has_blob_clob_as_external = 1;
	  name = external_name;
	}
    }
  key = pt_find_function_name (name);
  if (key == NULL)
    return NULL;

  parser_function_code = key->op;
  if (key->op == PT_STR_TO_DATE)
    {
      this_parser->flag.has_str_to_date_or_elt = 1;
    }

  a1 = a2 = a3 = NULL;
  switch (key->op)
    {
      /* arg 0 */
    case PT_PI:
    case PT_SYS_TIME:
    case PT_SYS_DATE:
    case PT_SYS_DATETIME:
    case PT_SYS_TIMESTAMP:
    case PT_CURRENT_TIME:
    case PT_CURRENT_DATE:
    case PT_CURRENT_DATETIME:
    case PT_CURRENT_TIMESTAMP:
    case PT_UTC_TIME:
    case PT_UTC_DATE:
    case PT_VERSION:
    case PT_UTC_TIMESTAMP:
    case PT_SCHEMA:
      if (c != 0)
	{
	  return NULL;
	}
      return parser_make_expression (this_parser, key->op, NULL, NULL, NULL);

    case PT_ROW_COUNT:
    case PT_LAST_INSERT_ID:
    case PT_TRACE_STATS:
      if (c != 0)
	{
	  return NULL;
	}
      parser_cannot_cache = true;
      parser_cannot_prepare = true;
      parser_has_other_prepare_blocker = true;
      return parser_make_expression (this_parser, key->op, NULL, NULL, NULL);

    case PT_SYS_GUID:
      {
        PT_NODE *expr;
        if (c != 0)
          {
            return NULL;
          }
        parser_cannot_cache = true;

        expr = parser_make_expression (this_parser, key->op, NULL, NULL, NULL);
        expr->flag.do_not_fold = 1;

        return expr;
      }

      /* arg 0 or 1 */
    case PT_RAND:
    case PT_RANDOM:
    case PT_DRAND:
    case PT_DRANDOM:
    case PT_UUID:
      {
	PT_NODE *expr;
	parser_cannot_cache = true;

	if (c < 0 || c > 1)
	  {
	    return NULL;
	  }

	if (c == 1)
	  {
	    a1 = args;
	  }
	expr = parser_make_expression (this_parser, key->op, a1, NULL, NULL);
	expr->flag.do_not_fold = 1;
	return expr;
      }

      /* arg 1 */
    case PT_ABS:
    case PT_BIN:
    case PT_CEIL:
    case PT_CHAR_LENGTH:	/* char_length, length, lengthb */
    case PT_EXP:
    case PT_FLOOR:
    case PT_LAST_DAY:
    case PT_SIGN:
    case PT_SQRT:
    case PT_ACOS:
    case PT_ASIN:
    case PT_COS:
    case PT_SIN:
    case PT_TAN:
    case PT_COT:
    case PT_DEGREES:
    case PT_RADIANS:
    case PT_LN:
    case PT_LOG2:
    case PT_LOG10:
    case PT_TYPEOF:
    case PT_MD5:
    case PT_SPACE:
    case PT_DAYOFMONTH:
    case PT_WEEKDAY:
    case PT_DAYOFWEEK:
    case PT_DAYOFYEAR:
    case PT_TODAYS:
    case PT_FROMDAYS:
    case PT_TIMETOSEC:
    case PT_SECTOTIME:
    case PT_QUARTERF:
    case PT_EXEC_STATS:
    case PT_CURRENT_VALUE:
    case PT_CURRENT_VALUE_BY_OID:
    case PT_HEX:
    case PT_ASCII:
    case PT_INET_ATON:
    case PT_INET_NTOA:
    case PT_COERCIBILITY:
    case PT_SHA_ONE:
    case PT_TO_BASE64:
    case PT_FROM_BASE64:
    case PT_CRC32:
    case PT_SCHEMA_DEF:
    case PT_DISK_SIZE:
    case PT_UUID_FORMAT:
    case PT_ESTIMATED_TABLE_ROWS:
    case PT_ESTIMATED_AVG_ROW_LENGTH:
    case PT_ESTIMATED_DATA_LENGTH:
    case PT_ESTIMATED_DATA_FREE:
    case PT_CLASS_LAST_ANALYZED_BY_OID:
    case PT_CLASS_STATS_STRATEGY_BY_OID:
    case PT_COLLECTION_TO_STRING:
    case PT_SENSITIVITY_LABEL_GRADE_LEVEL:
      {
	PT_NODE *expr;
	if (c != 1)
	  {
	    return NULL;
	  }
	if (key->op == PT_SENSITIVITY_LABEL_GRADE_LEVEL)
	  {
	    /* a change of a grade does not clear a cached result of the query: the query does not name the grades */
	    parser_cannot_cache = true;
	  }
	a1 = args;
	if (key->op == PT_COERCIBILITY && a1)
	  {
	    a1->flag.do_not_fold = 1;
	  }

	expr = parser_make_expression (this_parser, key->op, a1, NULL, NULL);
	if (key->op == PT_SCHEMA_DEF && a1)
	  {
	    if (!PT_IS_VALUE_NODE (a1)
		|| (a1->type_enum != PT_TYPE_NULL
		    && !PT_IS_STRING_TYPE(a1->type_enum)))
	      {
		PT_ERRORf (this_parser, a1, "%s argument must be "
		    "a string literal", pt_short_print (this_parser, expr));
		return NULL;
	      }
	  }

	return expr;
      }

    case PT_UNIX_TIMESTAMP:
      if (c > 1)
	{
	  return NULL;
	}
      if (c == 1)
	{
	  a1 = args;
	  return parser_make_expression (this_parser, key->op, a1, NULL, NULL);
	}
      else /* no arguments */
	{
	  return parser_make_expression (this_parser, key->op, NULL, NULL, NULL);
	}

      /* arg 2 */
    case PT_DATE_FORMAT:
    case PT_TIME_FORMAT:
    case PT_FORMAT:
    case PT_STR_TO_DATE:
      if (c != 2)
	return NULL;
      a1 = args;
      a2 = a1->next;
      a1->next = NULL;
      return parser_make_expression (this_parser, key->op, a1, a2, parser_make_date_lang (2, NULL));

    case PT_LOG:
    case PT_MONTHS_BETWEEN:
    case PT_NVL:
    case PT_POWER:
    case PT_ATAN2:
    case PT_DATEDIFF:
    case PT_TIMEDIFF:
    case PT_REPEAT:
    case PT_MAKEDATE:
    case PT_ADDTIME:
    case PT_FINDINSET:
    case PT_AES_ENCRYPT:
    case PT_AES_DECRYPT:
    case PT_SHA_TWO:
    case PT_FROM_TZ:
      if (c != 2)
	return NULL;
      a1 = args;
      a2 = a1->next;
      a1->next = NULL;
      return parser_make_expression (this_parser, key->op, a1, a2, NULL);

    case PT_NEXT_VALUE:
      if (c == 1)
	{
	  a1 = args;

	  /* default value for the second argument is 1. */
	  a2 = parser_new_node (this_parser, PT_VALUE);
	  if (a2)
	    {
	      a2->type_enum = PT_TYPE_INTEGER;
	      a2->info.value.data_value.i = 1;
	    }

	  return parser_make_expression (this_parser, key->op, a1, a2, NULL);
	}
      else if (c == 2)
	{
	  a1 = args;
	  a2 = a1->next;
	  a1->next = NULL;

	  return parser_make_expression (this_parser, key->op, a1, a2, NULL);
	}
      else
	{
	  return NULL;
	}

    case PT_ATAN:
      if (c == 1)
	{
	  a1 = args;
	  return parser_make_expression (this_parser, key->op, a1, NULL, NULL);
	}
      else if (c == 2)
	{
	  a1 = args;
	  a2 = a1->next;
	  a1->next = NULL;
	  return parser_make_expression (this_parser, PT_ATAN2, a1, a2, NULL);
	}
      else
	{
	  return NULL;
	}

      /* arg 3 */
    case PT_SUBSTRING_INDEX:
    case PT_NVL2:
    case PT_MAKETIME:
    case PT_INDEX_CARDINALITY:
    case PT_CONV:
    case PT_NEW_TIME:
      if (c != 3)
	return NULL;
      a1 = args;
      a2 = a1->next;
      a3 = a2->next;
      a1->next = a2->next = NULL;
      return parser_make_expression (this_parser, key->op, a1, a2, a3);

      /* arg 4 */
    case PT_WIDTH_BUCKET:
      if (c != 4)
        {
          return NULL;
        }

      a1 = args;
      a2 = a1->next;  /* a2 is the lower bound, a2->next is the upper bound */
      a3 = a2->next->next;
      a1->next = a2->next->next = a3->next = NULL;

      val = parser_new_node (this_parser, PT_VALUE);
      if (val == NULL)
        {
          return NULL;
        }
      val->type_enum = PT_TYPE_NULL;
      val->flag.is_added_by_parser = 1;

      between_ge_lt = parser_make_expression (this_parser, PT_BETWEEN_GE_LT, a2, a2->next, NULL);
      if (between_ge_lt == NULL)
        {
          return NULL;
        }
      a2->next = NULL;

      between = parser_make_expression (this_parser, PT_BETWEEN, val, between_ge_lt, NULL);
      if (between == NULL)
        {
          return NULL;
        }

      between->flag.do_not_fold = 1;

      return parser_make_expression (this_parser, key->op, a1, between, a3);

      /* arg 1 + default */
    case PT_ROUND:
      if (c == 1)
    {
      a1 = args;
      a2 = parser_new_node (this_parser, PT_VALUE);
      if (a2)
        {
          /* default fmt value */
          if (a1->node_type == PT_VALUE
             && PT_IS_DATE_TIME_TYPE(a1->type_enum))
            {
              a2->type_enum = PT_TYPE_CHAR;
              a2->info.value.data_value.str =
                pt_append_bytes(this_parser, NULL, "dd", 2);
            }
          else if (a1->node_type == PT_VALUE
                  && PT_IS_NUMERIC_TYPE(a1->type_enum))
            {
              a2->type_enum = PT_TYPE_INTEGER;
              a2->info.value.data_value.i = 0;
            }
          else
            {
              a2->type_enum = PT_TYPE_CHAR;
              a2->info.value.data_value.str =
                pt_append_bytes(this_parser, NULL, "default", 7);
            }
        }

      return parser_make_expression (this_parser, key->op, a1, a2, NULL);
    }

      if (c != 2)
    return NULL;
      a1 = args;
      a2 = a1->next;
      a1->next = NULL;

      return parser_make_expression (this_parser, key->op, a1, a2, NULL);

    case PT_TRUNC:
      if (c == 1)
    {
      a1 = args;
      a2 = parser_new_node (this_parser, PT_VALUE);
      if (a2)
	    {
	      /* default fmt value */
	      if (a1->node_type == PT_VALUE
	          && PT_IS_NUMERIC_TYPE (a1->type_enum))
	        {
	          a2->type_enum = PT_TYPE_INTEGER;
	          a2->info.value.data_value.i = 0;
	        }
	      else
	        {
	          a2->type_enum = PT_TYPE_CHAR;
	          a2->info.value.data_value.str =
	            pt_append_bytes (this_parser, NULL, "default", 7);
	        }
	    }

	  return parser_make_expression (this_parser, key->op, a1, a2, NULL);
	}

      if (c != 2)
	return NULL;
      a1 = args;
      a2 = a1->next;
      a1->next = NULL;

      return parser_make_expression (this_parser, key->op, a1, a2, NULL);

      /* arg 2 + default */
    case PT_INSTR:		/* instr, instrb */
      if (c == 2)
	{
	  a3 = parser_new_node (this_parser, PT_VALUE);
	  if (a3)
	    {
	      a3->type_enum = PT_TYPE_INTEGER;
	      a3->info.value.data_value.i = 1;
	    }

	  a1 = args;
	  a2 = a1->next;
	  a1->next = NULL;

	  return parser_make_expression (this_parser, key->op, a1, a2, a3);
	}

      if (c != 3)
	return NULL;
      a1 = args;
      a2 = a1->next;
      a3 = a2->next;
      a1->next = a2->next = NULL;
      return parser_make_expression (this_parser, key->op, a1, a2, a3);

      /* arg 1 or 2 */
    case PT_WEEKF:
      if (c < 1 || c > 2)
   	return NULL;
      if (c == 1)
	{
	  a1 = args;
	  a2 = parser_new_node (this_parser, PT_VALUE);
	  if (a2)
	   {
	     a2->info.value.data_value.i =
	      prm_get_integer_value (PRM_ID_DEFAULT_WEEK_FORMAT);
	     a2->type_enum = PT_TYPE_INTEGER;
	   }
	  return parser_make_expression (this_parser, key->op, a1, a2, NULL);
	}
      else
	{
	  a1 = args;
	  a2 = a1->next;
	  a1->next = NULL;
	  return parser_make_expression (this_parser, key->op, a1, a2, NULL);
	}

    case PT_LTRIM:
    case PT_RTRIM:
    case PT_LIKE_LOWER_BOUND:
    case PT_LIKE_UPPER_BOUND:
      if (c < 1 || c > 2)
	return NULL;
      a1 = args;
      if (a1)
	a2 = a1->next;
      a1->next = NULL;
      return parser_make_expression (this_parser, key->op, a1, a2, a3);

    case PT_FROM_UNIXTIME:
      if (c < 1 || c > 2)
	return NULL;
      a1 = args;
      if (a1)
	a2 = a1->next;
      a1->next = NULL;
      a3 = parser_make_date_lang (2, NULL);
      return parser_make_expression (this_parser, key->op, a1, a2, a3);

      /* arg 1 or 2 */
    case PT_TO_NUMBER:
      if (c < 1 || c > 2)
	{
	  push_msg (MSGCAT_SYNTAX_INVALID_TO_NUMBER);
	  /* no parse-tree location available here; keep the scanner's current position 
           * (the previous behavior when the arguments were ignored). */
	  csql_yyerror_explicit (csql_yyget_lineno (), (c < 1) ? csql_yylloc.first_column : args->next->next->column_number);
	  return NULL;
	}

      a1 = args;
      if (a1)
	a2 = a1->next;
      a1->next = NULL;
      return parser_make_expression (this_parser, key->op, a1, a2, parser_make_number_lang (c));

      /* arg 2 or 3 */
    case PT_LPAD:
    case PT_RPAD:
    case PT_SUBSTRING:		/* substr, substrb */

      if (c < 2 || c > 3)
	return NULL;

      a1 = args;
      a2 = a1->next;
      if (a2)
	{
	  a3 = a2->next;
	  a2->next = NULL;
	}

      a1->next = NULL;

      node = parser_make_expression (this_parser, key->op, a1, a2, a3);
      if (key->op == PT_SUBSTRING)
	{
	  node->info.expr.qualifier = PT_SUBSTR;
	  PICE (node);
	}

      return node;

    case PT_ORDERBY_NUM:
      if (c != 0)
	return NULL;

      node = parser_new_node (this_parser, PT_EXPR);
      if (node)
	{
	  node->info.expr.op = PT_ORDERBY_NUM;
	  PT_EXPR_INFO_SET_FLAG (node, PT_EXPR_INFO_ORDERBYNUM_C);
	}

      if (parser_orderbynum_check == 0)
	PT_ERRORmf2 (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
		     MSGCAT_SEMANTIC_INSTNUM_COMPATIBILITY_ERR,
		     "ORDERBY_NUM()", "ORDERBY_NUM()");

      parser_groupby_exception = PT_ORDERBY_NUM;
      return node;

    case PT_INST_NUM:
      if (c != 0)
	return NULL;

      node = parser_new_node (this_parser, PT_EXPR);

      if (node)
	{
	  node->info.expr.op = PT_INST_NUM;
	  PT_EXPR_INFO_SET_FLAG (node, PT_EXPR_INFO_INSTNUM_C);
	}

      if (parser_instnum_check == 0)
	PT_ERRORmf2 (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
		     MSGCAT_SEMANTIC_INSTNUM_COMPATIBILITY_ERR,
		     "INST_NUM() or ROWNUM", "INST_NUM() or ROWNUM");

      parser_groupby_exception = PT_INST_NUM;
      return node;

    case PT_INCR:
    case PT_DECR:
      if (c != 1)
	return NULL;
      node = parser_make_expression (this_parser, key->op, args, NULL, NULL);

      if ((args->node_type != PT_NAME && args->node_type != PT_DOT_) ||
	  (args->node_type == PT_NAME && args->info.name.tag_click_counter) ||
	  (args->node_type == PT_DOT_ && args->info.dot.tag_click_counter))
	{
	  PT_ERRORf (this_parser, node,
		     "%s argument must be identifier or dotted identifier(path expression)",
		     pt_short_print (this_parser, node));
	}

      if (parser_select_level != 1)
	{
	  PT_ERRORf (this_parser, node,
		     "%s can be used at top select statement only.",
		     pt_short_print (this_parser, node));
	}
      node->flag.is_hidden_column = 1;
      parser_hidden_incr_list =
	parser_append_node (node, parser_hidden_incr_list);
      if ((a1 = parser_copy_tree (this_parser, node->info.expr.arg1)) == NULL)
	{
	  return NULL;
	}

      parser_cannot_cache = true;

      if (a1->node_type == PT_NAME)
	a1->info.name.tag_click_counter = 1;
      else if (a1->node_type == PT_DOT_)
	a1->info.dot.tag_click_counter = 1;

      top_node = parser_is_select_stmt_node_empty () ? NULL : parser_top_select_stmt_node ();
      if (top_node)
      {
	  top_node->flag.is_click_counter = 1;
      }

      return a1;

    case PT_TO_CHAR:
    case PT_TO_DATE:
    case PT_TO_TIME:
    case PT_TO_TIMESTAMP:
    case PT_TO_DATETIME:
    case PT_TO_DATETIME_TZ:
    case PT_TO_TIMESTAMP_TZ:
      if (c < 1 || c > 3)
	return NULL;
      a1 = args;
      a2 = a1->next;
      a1->next = NULL;

      if (a2)
	{
	  a3 = a2->next;
	}

      if (a2)
	{
	  a2->next = NULL;
	}

      if (c == 1)
	{
	  a2 = parser_new_node (this_parser, PT_VALUE);

	  if (a2)
	    {
	      a2->type_enum = PT_TYPE_NULL;
	      a2->flag.is_added_by_parser = 1;
	    }
	}

      return parser_make_expression (this_parser, key->op, a1, a2,
				     parser_make_date_lang (c, a3));

    case PT_BIT_TO_BFILE:
    case PT_BIT_TO_BLOB:
    case PT_CHAR_TO_BFILE:
    case PT_CHAR_TO_CFILE:
    case PT_CHAR_TO_BLOB:
    case PT_CHAR_TO_CLOB:
    case PT_BFILE_LENGTH:
    case PT_CFILE_LENGTH:
    case PT_BLOB_LENGTH:
    case PT_CLOB_LENGTH:
    case PT_BFILE_TO_BLOB:
    case PT_BLOB_TO_BFILE:
    case PT_CFILE_TO_CLOB:
    case PT_CLOB_TO_CFILE:
      if (c != 1)
	{
	  return NULL;
	}

      a1 = args;
      /*
         a2 = parser_new_node (this_parser, PT_VALUE);
         if (a2)
         {
         if (key->op == PT_BIT_TO_BFILE ||
         key->op == PT_CHAR_TO_BFILE)
         {
         a2->type_enum = PT_TYPE_BFILE;
         }
         else if (key->op == PT_CHAR_TO_CFILE)
         {
         a2->type_enum = PT_TYPE_CFILE;
         }
         else if (key->op == PT_BFILE_LENGTH ||
         key->op == PT_CFILE_LENGTH)
         {
         a2->type_enum = PT_TYPE_BIGINT;
         }
         }
       */
      return parser_make_expression (this_parser, key->op, a1, NULL, NULL);

    case PT_BFILE_TO_BIT:
    case PT_BLOB_TO_BIT:
      if (c != 1)
	{
	  return NULL;
	}

      a1 = args;
      return parser_make_expression (this_parser, key->op, a1, NULL, NULL);

    case PT_BFILE_FROM_FILE:
    case PT_CFILE_FROM_FILE:
    case PT_BLOB_FROM_FILE:
    case PT_CLOB_FROM_FILE:
      if (c != 1)
	{
	  return NULL;
	}
      else
	{
	  PT_NODE *node;

	  a1 = args;
	  a2 = parser_new_node (this_parser, PT_VALUE);
	  if (a2)
	    {
	      if (key->op == PT_BFILE_FROM_FILE)
		{
		  a2->type_enum = PT_TYPE_BFILE;
		}
	      else if (key->op == PT_CFILE_FROM_FILE)
		{
		  a2->type_enum = PT_TYPE_CFILE;
		}
              else if (key->op == PT_BLOB_FROM_FILE)
                {
                  a2->type_enum = PT_TYPE_BLOB;
                }
              else if (key->op == PT_CLOB_FROM_FILE)
                {
                  a2->type_enum = PT_TYPE_CLOB;
                }
	    }

	  /* File sources remain compile-time expressions unless semantic analysis proves that every source is the direct
	   * value of an Internal LOB DML target. */
	  parser_cannot_cache = true;
	  parser_cannot_prepare = true;
	  parser_has_internal_lob_file_prepare_blocker = true;
	  node = parser_make_expression (this_parser, key->op, a1, a2, NULL);

	  if (a1->node_type != PT_VALUE || a1->type_enum != PT_TYPE_CHAR)
	    {
	      PT_ERRORf (this_parser, node,
			 "%s argument must be a string liternal",
			 pt_short_print (this_parser, node));
	      return NULL;
	    }
	  return node;
	}

    case PT_DECODE:
      {
	int i;
	PT_NODE *case_oper, *p, *q, *r, *nodep, *node, *curr, *prev;
	int count;
	int args_max = pt_nesting_depth_list_max (args);

	if (c < 3)
	  return NULL;

	case_oper = args;
	p = args->next;
	args->next = NULL;
	curr = p->next;
	p->next = NULL;

	node = parser_new_node (this_parser, PT_EXPR);
	if (node)
	  {
	    node->info.expr.op = PT_DECODE;
	    q = parser_new_node (this_parser, PT_EXPR);
	    if (q)
	      {
		q->info.expr.op = PT_EQ;
		q->info.expr.qualifier = PT_EQ_TORDER;
		q->info.expr.arg1 =
		  parser_copy_tree_list (this_parser, case_oper);
		q->info.expr.arg2 = p;
		node->info.expr.arg3 = q;
		PICE (q);
	      }

	    p = curr->next;
	    curr->next = NULL;
	    node->info.expr.arg1 = curr;
	    PICE (node);
	  }

	prev = node;
	count = parser_count_list (p);
	for (i = 1; i <= count; i++)
	  {
	    if (i % 2 == 0)
	      {
		r = p->next;
		p->next = NULL;
		nodep = parser_new_node (this_parser, PT_EXPR);
		if (nodep)
		  {
		    nodep->info.expr.op = PT_DECODE;
		    q = parser_new_node (this_parser, PT_EXPR);
		    if (q)
		      {
			q->info.expr.op = PT_EQ;
			q->info.expr.qualifier = PT_EQ_TORDER;
			q->info.expr.arg1 =
			  parser_copy_tree_list (this_parser, case_oper);
			q->info.expr.arg2 = p;
			nodep->info.expr.arg3 = q;
			PICE (nodep);
		      }
		    nodep->info.expr.arg1 = r;
		    nodep->info.expr.continued_case = 1;
		  }
		PICE (nodep);

		if (prev)
		  prev->info.expr.arg2 = nodep;
		PICE (prev);
		prev = nodep;

		p = r->next;
		r->next = NULL;
	      }
	  }

	/* default value */
	if (i % 2 == 0)
	  {
	    if (prev)
	      prev->info.expr.arg2 = p;
	    PICE (prev);
	  }
	else if (prev && prev->info.expr.arg2 == NULL)
	  {
	    p = parser_new_node (this_parser, PT_VALUE);
	    if (p)
	      {
		    p->type_enum = PT_TYPE_NULL;
		    p->flag.is_added_by_parser = 1;
	      }
	    prev->info.expr.arg2 = p;
	    PICE (prev);
	  }

	if (case_oper)
	  parser_free_node (this_parser, case_oper);

	/* pair list desugared into a chain with an EQ layer per pair */
	pt_set_guarded_nesting_depth (this_parser, node, c + 1 + args_max);

	return node;
      }

    case PT_LEAST:
    case PT_GREATEST:
      {
	PT_NODE *prev, *expr, *arg, *tmp;
	int i;
	int args_max = pt_nesting_depth_list_max (args);
	arg = args;

	if (c < 1)
	  return NULL;

	expr = parser_new_node (this_parser, PT_EXPR);
	if (expr)
	  {
	    expr->info.expr.op = key->op;
	    expr->info.expr.arg1 = arg;
	    expr->info.expr.arg2 = NULL;
	    expr->info.expr.arg3 = NULL;
	    expr->info.expr.continued_case = 1;
	  }

	PICE (expr);
	prev = expr;

	if (c > 1)
	  {
	    tmp = arg;
	    arg = arg->next;
	    tmp->next = NULL;

	    if (prev)
	      prev->info.expr.arg2 = arg;
	    PICE (prev);
	  }
	for (i = 3; i <= c; i++)
	  {
	    tmp = arg;
	    arg = arg->next;
	    tmp->next = NULL;

	    expr = parser_new_node (this_parser, PT_EXPR);
	    if (expr)
	      {
		expr->info.expr.op = key->op;
		expr->info.expr.arg1 = prev;
		expr->info.expr.arg2 = arg;
		expr->info.expr.arg3 = NULL;
		expr->info.expr.continued_case = 1;
	      }

	    if (prev && prev->info.expr.continued_case >= 1)
	      prev->info.expr.continued_case++;
	    PICE (expr);
	    prev = expr;
	  }

	if (expr && expr->info.expr.arg2 == NULL)
	  {
	    expr->info.expr.arg2 =
	      parser_copy_tree_list (this_parser, expr->info.expr.arg1);
	    expr->info.expr.arg2->flag.is_hidden_column = 1;
	  }

	/* argument list desugared into a c-deep chain */
	pt_set_guarded_nesting_depth (this_parser, expr, c + args_max);

	return expr;
      }

    case PT_CONCAT:
    case PT_CONCAT_WS:
    case PT_FIELD:
      {
	PT_NODE *prev, *expr, *arg, *tmp, *sep, *val;
	int i, ws;
	int args_max = pt_nesting_depth_list_max (args);
	arg = args;

	ws = (key->op != PT_CONCAT) ? 1 : 0;
	if (c < 1 + ws)
	  return NULL;

	if (key->op != PT_CONCAT)
	  {
	    sep = arg;
	    arg = arg->next;
	  }
	else
	  {
	    sep = NULL;
	  }

	expr = parser_new_node (this_parser, PT_EXPR);
	if (expr)
	  {
	    expr->info.expr.op = key->op;
	    expr->info.expr.arg1 = arg;
	    expr->info.expr.arg2 = NULL;
	    if (key->op == PT_FIELD && sep)
	      {
		val = parser_new_node (this_parser, PT_VALUE);
		if (val)
		  {
		    val->type_enum = PT_TYPE_INTEGER;
		    val->info.value.data_value.i = 1;
		    val->flag.is_hidden_column = 1;
		  }
		expr->info.expr.arg3 = parser_copy_tree (this_parser, sep);
		expr->info.expr.arg3->next = val;
	      }
	    else
	      {
		expr->info.expr.arg3 = sep;
	      }
	    expr->info.expr.continued_case = 1;
	  }

	PICE (expr);
	prev = expr;

	if (c > 1 + ws)
	  {
	    tmp = arg;
	    arg = arg->next;
	    tmp->next = NULL;

	    if (prev)
	      prev->info.expr.arg2 = arg;
	    PICE (prev);
	  }
	for (i = 3 + ws; i <= c; i++)
	  {
	    tmp = arg;
	    arg = arg->next;
	    tmp->next = NULL;

	    expr = parser_new_node (this_parser, PT_EXPR);
	    if (expr)
	      {
		expr->info.expr.op = key->op;
		expr->info.expr.arg1 = prev;
		expr->info.expr.arg2 = arg;
		if (sep)
		  {
		    expr->info.expr.arg3 =
		      parser_copy_tree (this_parser, sep);
		    if (key->op == PT_FIELD)
		      {
			val = parser_new_node (this_parser, PT_VALUE);
			if (val)
			  {
			    val->type_enum = PT_TYPE_INTEGER;
			    val->info.value.data_value.i = i - ws;
			    val->flag.is_hidden_column = 1;
			  }
			expr->info.expr.arg3->next = val;
		      }
		  }
		else
		  {
		    expr->info.expr.arg3 = NULL;
		  }
		expr->info.expr.continued_case = 1;
	      }

	    if (prev && prev->info.expr.continued_case >= 1)
	      prev->info.expr.continued_case++;
	    PICE (expr);
	    prev = expr;
	  }

	if (key->op == PT_FIELD && expr && expr->info.expr.arg2 == NULL)
	  {
	    val = parser_new_node (this_parser, PT_VALUE);
	    if (val)
	      {
		    val->type_enum = PT_TYPE_NULL;
		    val->flag.is_hidden_column = 1;
		    val->flag.is_added_by_parser = 1;
	      }
	    expr->info.expr.arg2 = val;
	  }

	/* argument list desugared into a c-deep chain */
	pt_set_guarded_nesting_depth (this_parser, expr, c + args_max);

	return expr;
      }

    case PT_LOCATE:
      if (c < 2 || c > 3)
	return NULL;

      a1 = args;
      a2 = a1->next;
      if (a2)
	{
	  a3 = a2->next;
	  a2->next = NULL;
	}
      a1->next = NULL;

      node = parser_make_expression (this_parser, key->op, a1, a2, a3);
      return node;

    case PT_MID:
      if (c != 3)
	return NULL;

      a1 = args;
      a2 = a1->next;
      a3 = a2->next;
      a1->next = NULL;
      a2->next = NULL;
      a3->next = NULL;

      node = parser_make_expression (this_parser, key->op, a1, a2, a3);
      return node;

    case PT_STRCMP:
      if (c != 2)
	return NULL;

      a1 = args;
      a2 = a1->next;
      a1->next = NULL;

      node = parser_make_expression (this_parser, key->op, a1, a2, a3);
      return node;

    case PT_REVERSE:
    case PT_TZ_OFFSET:
    case PT_CONV_TZ:
      if (c != 1)
	return NULL;

      a1 = args;
      node = parser_make_expression (this_parser, key->op, a1, NULL, NULL);
      return node;

    case PT_BIT_COUNT:
      if (c != 1)
	return NULL;

      a1 = args;
      node = parser_make_expression (this_parser, key->op, a1, NULL, NULL);
      return node;

    case PT_GROUPBY_NUM:
      if (c != 0)
	return NULL;

      node = parser_new_node (this_parser, PT_FUNCTION);

      if (node)
	{
	  node->info.function.function_type = PT_GROUPBY_NUM;
	  node->info.function.arg_list = NULL;
	  node->info.function.all_or_distinct = PT_ALL;
	}

      if (parser_groupbynum_check == 0)
	PT_ERRORmf2 (this_parser, node, MSGCAT_SET_PARSER_SEMANTIC,
		     MSGCAT_SEMANTIC_INSTNUM_COMPATIBILITY_ERR,
		     "GROUPBY_NUM()", "GROUPBY_NUM()");
      return node;

    case PT_LIST_DBS:
      if (c != 0)
	return NULL;
      node = parser_make_expression (this_parser, key->op, NULL, NULL, NULL);
      return node;

    case PT_SLEEP:
      if (c != 1)
        {
      	  return NULL;
        }

      a1 = args;
      node = parser_make_expression (this_parser, key->op, a1, NULL, NULL);
      if (node != NULL)
        {
          node->flag.do_not_fold = 1;
        }

      return node;

    default:
      return NULL;
    }

  return NULL;
}


static void
resolve_alias_in_expr_node (PT_NODE * node, PT_NODE * list)
{
  if (!node)
    {
      return;
    }

  switch (node->node_type)
    {
    case PT_SORT_SPEC:
      if (node->info.sort_spec.expr
	  && node->info.sort_spec.expr->node_type == PT_NAME)
	{
	  resolve_alias_in_name_node (&node->info.sort_spec.expr, list);
	}
      else
	{
	  resolve_alias_in_expr_node (node->info.sort_spec.expr, list);
	}
      break;

    case PT_EXPR:
      if (node->info.expr.arg1 && node->info.expr.arg1->node_type == PT_NAME)
	{
	  resolve_alias_in_name_node (&node->info.expr.arg1, list);
	}
      else
	{
	  resolve_alias_in_expr_node (node->info.expr.arg1, list);
	}
      if (node->info.expr.arg2 && node->info.expr.arg2->node_type == PT_NAME)
	{
	  resolve_alias_in_name_node (&node->info.expr.arg2, list);
	}
      else
	{
	  resolve_alias_in_expr_node (node->info.expr.arg2, list);
	}
      if (node->info.expr.arg3 && node->info.expr.arg3->node_type == PT_NAME)
	{
	  resolve_alias_in_name_node (&node->info.expr.arg3, list);
	}
      else
	{
	  resolve_alias_in_expr_node (node->info.expr.arg3, list);
	}
      break;

    default:;
    }
}


static void
resolve_alias_in_name_node (PT_NODE ** node, PT_NODE * list)
{
  PT_NODE *col;
  char *n_str, *c_str;
  bool resolved = false;

  n_str = parser_print_tree (this_parser, *node);

  for (col = list; col; col = col->next)
    {
      if (col->node_type == PT_NAME)
	{
	  c_str = parser_print_tree (this_parser, col);
	  if (c_str == NULL)
	    {
	      continue;
	    }

	  if (intl_identifier_casecmp (n_str, c_str) == 0)
	    {
	      resolved = true;
	      break;
	    }
	}
    }

  if (resolved != true)
    {
      for (col = list; col; col = col->next)
	{
	  if (col->alias_print
	      && intl_identifier_casecmp (n_str, col->alias_print) == 0)
	    {
	      parser_free_node (this_parser, *node);
	      *node = parser_copy_tree (this_parser, col);
	      (*node)->next = NULL;
	      break;
	    }
	}
    }
}

static char *
pt_check_identifier (PARSER_CONTEXT *parser, PT_NODE *p, const char *str)
{
  char *invalid_pos = NULL;
  int composed_size;
  const int str_size = strlen (str);
  static const int check_base_size = ((DB_MAX_IDENTIFIER_LENGTH / 3) * 2);

  if (strchr (str, '[') || strchr (str, ']'))
    {
      PT_ERRORf (this_parser, p,
		 "Identifier name \"%s\" not allowed. It cannot contain '[' or ']'.",
		 str);
      return (char*) "";
    }

  if(str_size >= DB_MAX_IDENTIFIER_LENGTH)
    {
      intl_identifier_fix ((char *) str, -1, true);
      PT_ERRORf2 (this_parser, p,
                 "Identifier name \"%s\" is too long. Maximum length is %d.",
                 str, DB_MAX_IDENTIFIER_LENGTH - 1);
      return (char*) "";
    }

  if (intl_check_string ((char *) str, str_size, &invalid_pos, LANG_SYS_CODESET) == INTL_UTF8_INVALID)
    {
      PT_ERRORmf (parser, NULL, MSGCAT_SET_ERROR, -(ER_INVALID_CHAR),
		  (invalid_pos != NULL) ? invalid_pos - str : 0);
      return (char*) "";
    }

  /*
   * The byte size may increase when changing the case.
   * Usernames must be converted to uppercase, while all other cases should be converted to lowercase.
   * Since the maximum length of a username is smaller than DB_MAX_IDENTIFIER_LENGTH, it does not need to be checked here.
   * Therefore, we only check for cases where text is converted to lowercase
   */
  if (str_size >= check_base_size)
    {
      int lower_length = intl_identifier_lower_string_size (str);
      if (lower_length >= DB_MAX_IDENTIFIER_LENGTH)
	{
	  PT_ERRORf4 (this_parser, p,
		      "Identifier name \"%s\" is too long. Maximum length is %d.\n"
                      "The current length is %d, but it becomes %d when converted to lowercase.",
                      str, DB_MAX_IDENTIFIER_LENGTH - 1, str_size, lower_length);
	  return (char *) "";
	}
    }

  if (LANG_SYS_CODESET == INTL_CODESET_UTF8
      && unicode_string_need_compose (str, str_size, &composed_size,
				      lang_get_generic_unicode_norm ()))
    {
      char *composed = NULL;
      bool is_composed = false;

      composed = parser_allocate_string_buffer (parser, composed_size + 1,
					        sizeof (char));
      if (composed == NULL)
	{
	  PT_ERRORf (parser, p, "cannot alloc %d bytes", composed_size + 1);
	  return (char*) "";
	}

      unicode_compose_string (str, str_size, composed, &composed_size,
			      &is_composed, lang_get_generic_unicode_norm ());
      composed[composed_size] = '\0';
      assert (composed_size <= str_size);

      if (is_composed)
	{
	  return composed;
	}
    }

  return (char *)str;
}

static PT_NODE *
pt_create_char_string_literal (PARSER_CONTEXT *parser, const PT_TYPE_ENUM char_type,
			       const char *str, const int opt_str_size, const INTL_CODESET codeset)
{
  int str_size = opt_str_size < 0 ? strlen (str) : opt_str_size;
  PT_NODE *node = NULL;
  char *invalid_pos = NULL;
  int composed_size;

  if (intl_check_string (str, str_size, &invalid_pos, codeset) != INTL_UTF8_VALID)
    {
      PT_ERRORmf (parser, NULL,
		  MSGCAT_SET_ERROR, -(ER_INVALID_CHAR),
		  (invalid_pos != NULL) ? invalid_pos - str : 0);
    }

  if (codeset == INTL_CODESET_UTF8
      && unicode_string_need_compose (str, str_size, &composed_size,
				      lang_get_generic_unicode_norm ()))
    {
      char *composed = NULL;
      bool is_composed = false;

      composed = parser_allocate_string_buffer (parser, composed_size + 1,
					        sizeof (char));

      if (composed != NULL)
	{
	  unicode_compose_string (str, str_size, composed, &composed_size,
				  &is_composed, lang_get_generic_unicode_norm ());
	  composed[composed_size] = '\0';

	  assert (composed_size <= str_size);

	  if (is_composed)
	    {
	      str = composed;
	      str_size = composed_size;
	    }
	}
      else
	{
	  str = NULL;
	  PT_ERRORf (parser, NULL, "cannot alloc %d bytes", composed_size + 1);
	}
    }

    node = parser_new_node (parser, PT_VALUE);
    if (node)
      {
        unsigned char *string;
        int length;

        node->info.value.data_value.str = pt_append_bytes (parser, NULL, str, str_size);
        string = node->info.value.data_value.str->bytes;
        length = node->info.value.data_value.str->length;

        node->type_enum = char_type;
        node->info.value.string_type = ' ';

	/* A fresh plain literal prints as the quoted string and nothing else:
	 * everything that could change the printed form is still unset here.
	 * Set info.value.text here instead of running the tree printer per literal.
	 * The char_type test guards a future caller; this file defines NCHAR as CHAR. */
	if (char_type == PT_TYPE_CHAR && parser->custom_print == 0 && parser->flag.dont_prt_long_string == 0)
	  {
	    node->info.value.text = pt_print_quoted_value_text (parser, (const char *) string, length);
	  }
	else
	  {
	    PT_NODE_PRINT_VALUE_TO_TEXT (parser, node);
	  }
      }

  return node;
}

static PT_NODE *
pt_create_date_value (PARSER_CONTEXT *parser, const PT_TYPE_ENUM type,
		      const char *str)
{
  PT_NODE *node = NULL;

  node = parser_new_node (parser, PT_VALUE);

  if (node)
    {
      node->type_enum = type;

      node->info.value.data_value.str = pt_append_bytes (parser, NULL, str, strlen (str));
      PT_NODE_PRINT_VALUE_TO_TEXT (parser, node);
    }

  return node;
}

static void
pt_value_set_charset_coll (PARSER_CONTEXT *parser, PT_NODE *node,
			   const int codeset_id, const int collation_id,
			   bool force)
{
  PT_NODE *dt = NULL;

  assert (node->node_type == PT_VALUE);
  assert (PT_HAS_COLLATION (node->type_enum));
  assert (node->data_type == NULL);

  if (!force && codeset_id == LANG_SYS_CODESET
      && collation_id == LANG_SYS_COLLATION)
    {
      /* not necessary to add a new node, by default constants get the
       * coercible (system) charset and collation */
      return;
    }

  dt = parser_new_node (parser, PT_DATA_TYPE);
  if (dt)
    {
      dt->type_enum = node->type_enum;
      dt->info.data_type.precision = TP_FLOATING_PRECISION_VALUE;
      dt->info.data_type.units = codeset_id;
      dt->info.data_type.collation_id = collation_id;

      node->data_type = dt;
      if (collation_id != LANG_GET_BINARY_COLLATION (codeset_id))
	{
	  assert (collation_id != LANG_SYS_COLLATION);
	  node->info.value.print_collation = true;
	}
    }
}

static void
pt_value_set_collation_info (PARSER_CONTEXT *parser, PT_NODE *node,
			     PT_NODE *coll_node)
{
  LANG_COLLATION *lang_coll = NULL;

  if (node == NULL)
    {
      return;
    }

  assert (node->node_type == PT_VALUE);

  if (node->data_type != NULL
      && node->data_type->info.data_type.units != LANG_SYS_CODESET)
    {
      assert (node->node_type == PT_VALUE);
      assert (PT_HAS_COLLATION (node->type_enum));

      node->info.value.print_charset = true;
    }

  /* coll_node is the optional collation specified by user with COLLATE */
  if (coll_node == NULL)
    {
      int client_collation = lang_get_client_collation ();

      if (client_collation == LANG_SYS_COLLATION)
	{
	  /* no need for collation info */
	  return;
	}
      else
	{
	  lang_coll = lang_get_collation (client_collation);
	  assert (lang_coll != NULL);
	}
    }
  else
    {
      assert (coll_node->node_type == PT_VALUE);

      assert (coll_node->info.value.data_value.str != NULL);
      lang_coll = lang_get_collation_by_name ((const char *) coll_node->info.value.data_value.str->bytes);
    }

  if (lang_coll != NULL)
    {
      if (node->data_type != NULL)
	{
    	  /* check charset-collation compatibility */
    	  if (lang_coll->codeset != node->data_type->info.data_type.units)
    	    {
    	      /* set an error only when charset and collation given by user
    	         are not compatible */
    	      if (coll_node != NULL)
    		{
    		  if (!node->info.value.has_cs_introducer)
    		    {
    		      node->data_type->info.data_type.units =
    			lang_coll->codeset;
    		      node->data_type->info.data_type.collation_id =
    			lang_coll->coll.coll_id;
    		    }
    		  else
    		    {
    		      PT_ERRORm (parser, coll_node, MSGCAT_SET_PARSER_SEMANTIC,
				 MSGCAT_SEMANTIC_INCOMPATIBLE_CS_COLL);
		      return;
		    }
		}
	      else
		{
		  /* COLLATE was not specified: leave the default collation of
		     charset set by charset introducer */
		  assert (node->info.value.print_collation == false);

		  return;
		}
    	    }
    	  else
    	    {
    	      node->data_type->info.data_type.collation_id = lang_coll->coll.coll_id;

    	      if (LANG_GET_BINARY_COLLATION (node->data_type->info.data_type.units)
    		  == lang_coll->coll.coll_id)
    		{
    		  /* do not print collation */
    		  return;
    		}
    	    }
  	}
      else
	{
  	  pt_value_set_charset_coll (parser, node, lang_coll->codeset,
  				     lang_coll->coll.coll_id, false);
  	}
    }
  else
    {
      PT_ERRORmf (parser, coll_node, MSGCAT_SET_PARSER_SEMANTIC,
		  MSGCAT_SEMANTIC_UNKNOWN_COLL,
		  coll_node->info.value.data_value.str->bytes);
      return;
    }

  node->info.value.print_collation = true;
}

static void
pt_value_set_monetary (PARSER_CONTEXT *parser, PT_NODE *node,
                   const char *currency_str, const char *value, PT_CURRENCY type)
{
  double dval;

  assert (node != NULL);
  assert (node->node_type == PT_VALUE);
  assert (value != NULL);

  errno = 0;
  dval = strtod (value, NULL);
  if (errno == ERANGE)
    {
      PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SYNTAX,
                   MSGCAT_SYNTAX_FLT_DBL_OVERFLOW, value, pt_show_type_enum (PT_TYPE_MONETARY));
    }

  node->info.value.data_value.money.type = type;
  node->info.value.text = pt_append_string (parser, currency_str, value);
  node->type_enum = PT_TYPE_MONETARY;
  node->info.value.data_value.money.amount = dval;

  return;
}

static PT_NODE *
pt_set_collation_modifier (PARSER_CONTEXT *parser, PT_NODE *node,
			   PT_NODE *coll_node)
{
  LANG_COLLATION *lang_coll = NULL;
  bool do_wrap_with_cast = false;

  assert (coll_node != NULL);
  assert (coll_node->node_type == PT_VALUE);

  assert (coll_node->info.value.data_value.str != NULL);
  lang_coll = lang_get_collation_by_name ((const char *) coll_node->info.value.data_value.str->bytes);

  if (lang_coll == NULL)
    {
      PT_ERRORmf (parser, coll_node, MSGCAT_SET_PARSER_SEMANTIC,
		  MSGCAT_SEMANTIC_UNKNOWN_COLL, coll_node->info.value.data_value.str->bytes);
      return node;
    }

  if (node->node_type == PT_VALUE)
    {
      if (!(PT_HAS_COLLATION (node->type_enum)))
	{
	  PT_ERRORm (parser, coll_node, MSGCAT_SET_PARSER_SEMANTIC,
		     MSGCAT_SEMANTIC_COLLATE_NOT_ALLOWED);
	  return node;
	}
      PT_SET_NODE_COLL_MODIFIER (node, lang_coll->coll.coll_id);
      pt_value_set_collation_info (parser, node, coll_node);
    }
  else if (node->node_type == PT_EXPR)
    {
      if (node->info.expr.op == PT_EVALUATE_VARIABLE || node->info.expr.op == PT_DEFINE_VARIABLE)
	{
	  PT_ERRORm (parser, coll_node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_COLLATE_NOT_ALLOWED);
	  return node;
	}
      else if (node->info.expr.op == PT_CAST
	       && PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_CAST_COLL_MODIFIER))
	{
	  LANG_COLLATION *lc_node = lang_get_collation (PT_GET_COLLATION_MODIFIER (node));
	  if (lc_node->codeset != lang_coll->codeset)
	    {
	      PT_ERRORmf2 (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CS_MATCH_COLLATE,
			   lang_get_codeset_name (lc_node->codeset),
			   lang_get_codeset_name (lang_coll->codeset));
	      return node;
	    }
	}
      PT_SET_NODE_COLL_MODIFIER (node, lang_coll->coll.coll_id);
      if (!pt_is_comp_op (node->info.expr.op))
	{
	  do_wrap_with_cast = true;
	}
    }
  else if (node->node_type == PT_NAME || node->node_type == PT_DOT_ || node->node_type == PT_FUNCTION)
    {
      PT_SET_NODE_COLL_MODIFIER (node, lang_coll->coll.coll_id);
      do_wrap_with_cast = true;
    }
  else
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_COLLATE_NOT_ALLOWED);
      assert (do_wrap_with_cast == false);
    }

  if (do_wrap_with_cast)
    {
      PT_NODE *cast_expr = parser_make_expression (parser, PT_CAST, node, NULL, NULL);
      if (cast_expr != NULL)
	{
	  cast_expr->info.expr.cast_type = NULL;
	  PT_EXPR_INFO_SET_FLAG (cast_expr, PT_EXPR_INFO_CAST_COLL_MODIFIER);
	  node = cast_expr;
	  PT_SET_NODE_COLL_MODIFIER (cast_expr, lang_coll->coll.coll_id);
	}
    }

  return node;
}

static PT_NODE *
pt_create_json_value (PARSER_CONTEXT *parser, const char *str)
{
  PT_NODE *node = NULL;

  node = parser_new_node (parser, PT_VALUE);
  if (node)
    {
      node->type_enum = PT_TYPE_JSON;

      node->info.value.data_value.str = pt_append_bytes (parser, NULL, str, strlen (str));
      PT_NODE_PRINT_VALUE_TO_TEXT (parser, node);
    }

  return node;
}

static void
pt_jt_append_column_or_nested_node (PT_NODE * jt_node, PT_NODE * jt_col_or_nested)
{
  assert (jt_node != NULL && jt_node->node_type == PT_JSON_TABLE_NODE);
  assert (jt_col_or_nested != NULL);

  if (jt_col_or_nested->node_type == PT_JSON_TABLE_COLUMN)
    {
      jt_col_or_nested->info.json_table_column_info.index = json_table_column_count++;
      jt_node->info.json_table_node_info.columns =
        parser_append_node (jt_col_or_nested, jt_node->info.json_table_node_info.columns);
    }
  else
    {
      assert (jt_col_or_nested->node_type == PT_JSON_TABLE_NODE);
      jt_node->info.json_table_node_info.nested_paths =
        parser_append_node (jt_col_or_nested, jt_node->info.json_table_node_info.nested_paths);
    }
}

static bool 
pt_ct_check_fill_connection_info (char* p, char *pInfo[], char *perr_msg)
{   
   //  <host>:<port>:<db_name>:<db_user>:<db_password>:[?<properties>]     
   int   nCnt, i;
   char* s;
 
   perr_msg[0] = 0x00;
   if ( *p == ':' )
     {
         sprintf(perr_msg, "Incorrect format of connection information for dblink");
         return false;    
     }
     
   nCnt = 0;
   for (s = p; *p; p++ )
     {
        if (*p == '\\')
        {
           if ( p[1] == ':' || p[1] == '\\' || p[1] == '\'' ) 
             {
                p++;
             }            
        }
        else if (*p == ':')
        {
           pInfo[nCnt++] = s;
           *p = 0x00;
           s = p + 1;
           if (nCnt == (DBLINK_CONN_PARAM_CNT-1))
             {
                pInfo[nCnt] = s;                 
                break;
             }
        }
     }  

   // Check essential items
   for( i = 0; i < (DBLINK_CONN_PARAM_CNT-1); i++ ) 
     {
          if ( !pInfo[i] )
            {
                sprintf(perr_msg, "Incorrect format of connection information for dblink");
                return false;
            }
     }

   //
   if ( pt_check_ipv4(pInfo[0]) == false )
   {
          if ( pt_check_hostname(pInfo[0]) == false )
          {
                sprintf(perr_msg, "Incorrect host(IP) format of connection information for dblink");
                return false;
          }
   }

   int port = atoi(pInfo[1]);
   if ( port < 0 || port > 65535 )
   {
           sprintf(perr_msg, "Invalid PORT of connection information for dblink");
           return false;
   }

   if ( pInfo[DBLINK_CONN_PARAM_CNT-1][0] &&  pInfo[DBLINK_CONN_PARAM_CNT-1][0] != '?' )
     {
           sprintf(perr_msg, "Invalid properties of connection information for dblink");
           return false;
     }

   return true;
}

static PT_NODE *
pt_create_paren_expr_list (PT_NODE * exp)
{
  PT_NODE *val, *tmp;

  if (exp && exp->next == NULL)
    {
      if (exp->node_type == PT_EXPR)
	{
	  exp->info.expr.paren_type = 1;
	}
      exp->flag.is_paren = 1;
    }
  else
    {
      val = parser_new_node (this_parser, PT_VALUE);
      if (val)
	{
	  for (tmp = exp; tmp; tmp = tmp->next)
	    {
	      if (tmp->node_type == PT_VALUE && tmp->type_enum == PT_TYPE_EXPR_SET)
		{
		  tmp->type_enum = PT_TYPE_SEQUENCE;
		}
	    }

	  val->info.value.data_value.set = exp;
	  val->type_enum = PT_TYPE_EXPR_SET;
	}
      exp = val;
      parser_groupby_exception = PT_EXPR;
    }
  return exp;
}


static PT_NODE *
pt_check_non_logical_expr (PARSER_CONTEXT * parser, PT_NODE * node)
{
   if (node)
     {
        /* a NULL is UNKNOWN; type checking keeps a NULL operand of AND, OR, ... outside a search condition, and a
         * stored definition (view, trigger condition, filter index) prints it so */
        if (node->type_enum != PT_TYPE_LOGICAL
            && !(node->node_type == PT_VALUE && node->type_enum == PT_TYPE_NULL))
          {
             PT_ERROR (parser, node, "operand must be logical expression.");
          }
     }

     return node;
}

static void
pt_fill_conn_info_container(PARSER_CONTEXT *parser,  int buffer_pos, container_10 *ctn, container_2 info)
{
  /* container order
  * 1: HOST(IP/NAME)
  * 2: PORT
  * 3: DBNMAE
  * 4: USER
  * 5: PASSWORD
  * 6: PROPERTIES
  * 7: COMMENT
  */                 
   PT_NODE* node = pt_top(parser);
   PARSER_SAVE_ERR_CONTEXT (node, buffer_pos)

   switch(TO_NUMBER (CONTAINER_AT_0(info)))
     {
        case CONN_INFO_HOST:
                if (ctn->c1 != NULL)
                {
                        PT_ERROR (parser, node, "HOST information was duplicated.");
                }
                ctn->c1 = CONTAINER_AT_1(info);
                break;
        case CONN_INFO_PORT:
                if ( ctn->c2 != NULL )
                {
                    PT_ERROR (parser, node, "PORT information was duplicated.");
                }
                ctn->c2 = CONTAINER_AT_1(info);
                break;
        case CONN_INFO_DBNAME:
                if ( ctn->c3 != NULL )
                {
                    PT_ERROR (parser, node, "DBNAME information was duplicated.");
                }
                ctn->c3 = CONTAINER_AT_1(info);
                break;                
        case CONN_INFO_USER:
                if ( ctn->c4 != NULL )
                {
                    PT_ERROR (parser, node, "USER information was duplicated.");
                }
                ctn->c4 = CONTAINER_AT_1(info);
                break;                
        case CONN_INFO_PASSWORD:
                if ( ctn->c5 != NULL )
                {
                    PT_ERROR (parser, node, "PASSWORD information was duplicated.");
                }
                ctn->c5 = CONTAINER_AT_1(info);
                break;
        case CONN_INFO_PROPERTIES:
                if ( ctn->c6 != NULL )
                {
                    PT_ERROR (parser, node, "PROPERTIES information was duplicated.");
                }
                ctn->c6 = CONTAINER_AT_1(info);
                break;                
        case CONN_INFO_COMMENT:
                if ( ctn->c7 != NULL )
                {
                    PT_ERROR (parser, node, "COMMENT information was duplicated.");
                }
                ctn->c7 = CONTAINER_AT_1(info);        
                break;

        case CONN_INFO_OWNER:
                if ( ctn->c8 != NULL )
                {
                    PT_ERROR (parser, node, "OWNER information was duplicated.");
                }
                ctn->c8 = CONTAINER_AT_1(info);
                break;

        default:
                assert(0);
                break;
    }

    unsigned int set_bits = (unsigned int)TO_NUMBER(CONTAINER_AT_9(*ctn));
    set_bits |= (0x01 << TO_NUMBER (CONTAINER_AT_0(info)));
    ctn->c10 = FROM_NUMBER(set_bits);
}

static void
pt_fill_sp_option_container(PARSER_CONTEXT *parser,  int buffer_pos, container_3 *ctn, container_2 info)
{
  /* container order
  * 1: AUTHID
  * 2: DETERMINISTIC
  * 3: bits
  */
   PT_NODE* node = pt_top(parser);
   PARSER_SAVE_ERR_CONTEXT (node, buffer_pos)

   unsigned int set_bits = (unsigned int)TO_NUMBER(CONTAINER_AT_2(*ctn));

   switch(TO_NUMBER (CONTAINER_AT_0(info)))
     {
        case SP_OPTION_AUTHID:
                if (set_bits & (0x01 << SP_OPTION_AUTHID))
                {
                    PT_ERROR (parser, node, "AUTHID option was duplicated.");
                }
                ctn->c1 = CONTAINER_AT_1(info);
                break;
        case SP_OPTION_DETERMINISTIC:
                if (set_bits & (0x01 << SP_OPTION_DETERMINISTIC))
                {
                    PT_ERROR (parser, node, "DETERMINISTIC option was duplicated.");
                }
                ctn->c2 = CONTAINER_AT_1(info);
                break;
        case SP_OPTION_PARALLEL_ENABLE:
                if (set_bits & (0x01 << SP_OPTION_PARALLEL_ENABLE))
                {
                    PT_ERROR (parser, node, "PARALLEL_ENABLE option was duplicated.");
                }
                break;
        default:
                assert(0);
                break;
    }

    set_bits |= (0x01 << TO_NUMBER (CONTAINER_AT_0(info)));
    ctn->c3 = FROM_NUMBER(set_bits);
}

static void
pt_fill_sensitivity_label_component_container (PARSER_CONTEXT * parser, container_3 * ctn, container_2 component)
{
  /* container order
   * 1: GRADE
   * 2: INFO_TYPE
   * 3: SOURCE
   */
  PT_NODE *name = CONTAINER_AT_1 (component);

  switch (TO_NUMBER (CONTAINER_AT_0 (component)))
    {
    case PT_SENSITIVITY_LABEL_GRADE:
      if (ctn->c1 != NULL)
	{
	  PT_ERRORmf (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SENSITIVITY_LABEL_DUPLICATE_COMPONENT,
		      "GRADE");
	}
      ctn->c1 = name;
      break;
    case PT_SENSITIVITY_LABEL_INFO_TYPE:
      if (ctn->c2 != NULL)
	{
	  PT_ERRORmf (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SENSITIVITY_LABEL_DUPLICATE_COMPONENT,
		      "INFO_TYPE");
	}
      ctn->c2 = name;
      break;
    case PT_SENSITIVITY_LABEL_SOURCE:
      if (ctn->c3 != NULL)
	{
	  PT_ERRORmf (parser, name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_SENSITIVITY_LABEL_DUPLICATE_COMPONENT,
		      "SOURCE");
	}
      ctn->c3 = name;
      break;
    default:
      assert (0);
      break;
    }
}

static bool
pt_check_one_stmt(char* p)
{
    char end;
    char* t = strchr(p, ';');
    if (!t)
     {
        return true;
     }

    t++;
    while (char_isspace2(*t))
     {
        t++;
     }
    if (*t == '\0')
       return true;

    while(*p)
    {
        if ( *p == '[' || *p == '"' || *p == '`' || *p == '\'')
          {
                end = (*p == '[') ? ']' : *p;
                for(p++; *p ; p++)
                {
                    if (*p == end)
                    {
                       p++;
                       break;
                    }
                }
          }
        else if ((p[0] == '-' && p[1] == '-') || (p[0] == '/' && p[1] == '/'))
        {
                for(p += 2; *p ; p++)
                {
                    if (*p == '\n')
                    {
                       p++;
                       break;
                    }
                }
        }
        else if (p[0] == '/' && p[1] == '*')
        {
                for(p += 2; *p ; p++)
                {
                    if (p[0] == '*' && p[1] == '/')
                    {
                       p += 2;
                       break;
                    }
                }
        }
        else if (*p == ';')
          {
             p++;

             /* Notice;
             **   Forces not to have multiple statements.
             **   Because of this processing, this function will in fact always return true.
             **   When multiple statements come,
             **   it is a policy that forces only the first statement to be executed without error handling.
             **   For this, a single line of code is added below: "*p = '\0'".
             */
             *p = '\0';

             break;
          }
        else
          {
            p++;
          }
    }

    while (char_isspace2(*p))
     {
        p++;
     }

    return (*p == '\0');
}

static bool 
pt_ct_check_select (char* p, char *perr_msg)
{  
   perr_msg[0] = 0x00;
   while (char_isspace2(*p) || *p == '(')
     {
        p++;
     }

   if (*p)
   {
        if ( strncasecmp(p, "SELECT", 6) == 0 )
        {
            if ( char_isspace2(p[6]))
              {    
                 if (pt_check_one_stmt(p + 6))
                   {
                     return true;
                   }
                  /* sprintf(perr_msg, "Only one statement is allowed."); */
                  return false;
              }
        }
   }

   sprintf(perr_msg, "Only SELECT statements are supported.");
   return false;
}

static PT_NODE*
pt_create_string_literal_node_w_charset_coll(const char* str, const int opt_str_size)
{
    PT_NODE *node = NULL;
    INTL_CODESET charset;
    int collation_id;
    bool force;

    if (lang_get_parser_use_client_charset ())
      {
        charset = lang_get_client_charset ();
        collation_id = lang_get_client_collation ();
        force = false;
      }
    else
      {
        charset = LANG_SYS_CODESET;
        collation_id = LANG_SYS_COLLATION;
        force = true;
      }

    node = pt_create_char_string_literal (this_parser,
                                          PT_TYPE_CHAR,
                                          str, opt_str_size, charset);

    if (node)
      {
        pt_value_set_charset_coll (this_parser, node,
                                   charset, collation_id,
                                   force);
        node->info.value.has_cs_introducer = force;
      }

    return node;
}

void
pt_add_password_offset (int start, int end, bool is_add_comma, EN_ADD_PWD_STRING en_add_pwd_string)
{
  if (this_parser->original_buffer == NULL)
    {
      // In the case of coming through the following three functions, original_buffer is null.
      // db_open_file_name(), db_open_file(), db_make_session_for_one_statement_execution()
      return;
    }

  if (start < 0 || end < 0)
    {
      return;
    }

  password_add_offset (&this_parser->hide_pwd_info, start, end, is_add_comma, en_add_pwd_string);
}

static int
pt_set_plcsql_body_impl(PT_NODE* node, PT_NODE* body, int start, int spec_start, int spec_end, int end)
{
    // In (at least) following two cases, the control reaches here.
    //  . csql -i <file> --no-single-line ...
    //  . cubrid loaddb -s <file> ...

    // In these cases, parser->original_buffer is null and
    // node->sql_user_text must be got from this_parser->file.
    // The arguments start, spec_start, spec_end, and end are got from the tokens' buffer_pos
    // but they are also actual positions in the file in these two cases.

    int read_sz = end - start;   // texts from pos start to pos (end - 1)
    char* buff = pt_read_input_file(start, end);
    if (buff == NULL) {
        return -1;
    }

    if (strncasecmp("create", buff, 6) != 0) {
        return -1;
    }

    char* impl = buff + (spec_start - start);

    if (this_parser->flag.read_blob_clob_as_external) {
        // the block is compiled from its text, by parsers that do not have the flag
        char* text = pt_text_with_external_lob_names(this_parser, buff);

        impl[spec_end - spec_start] = '\0';
        impl = pt_text_with_external_lob_names(this_parser, impl);
        if (text == NULL || impl == NULL) {
            return -1;
        }

        node->sql_user_text = text;
        node->sql_user_text_len = (int) strlen(text);
        body->info.sp_body.impl = pt_create_string_literal_node_w_charset_coll(impl, (int) strlen(impl));

        return 0;
    }

    node->sql_user_text = buff;
    node->sql_user_text_len = read_sz;

    body->info.sp_body.impl = pt_create_string_literal_node_w_charset_coll(impl, (spec_end - spec_start));

    return 0;
}

// Read the text from pos start to pos (end - 1) of this_parser->file, which has no original buffer.
// Returns NULL on failure.
static char *
pt_read_input_file(int start, int end)
{
    int r, read_sz = end - start;
    char* buff = (char*) parser_alloc(this_parser, read_sz + 1);

    int file_pos = ftell(this_parser->file);

    // the buffer positions start where the parser started to read the file, which loaddb does after the lines it skips
    if (this_parser->file_base < 0) {
        return NULL;
    }
    r = fseek(this_parser->file, this_parser->file_base + start, SEEK_SET);
    if (r != 0) {
        return NULL;
    }

    r = (int) fread(buff, 1, read_sz, this_parser->file);

    // restore it to the original position, also when the read fails
    if (fseek(this_parser->file, file_pos, SEEK_SET) != 0 || r != read_sz) {
        return NULL;
    }

    buff[read_sz] = '\0';

    return buff;
}

// Make the string node holding a PL/CSQL block of a trigger action.
// The block starts at g_plcsql_text_pos and ends right before end, a buffer position of the parser.
// The positions, not the lengths of the tokens, give the range, so the text is exactly what the user wrote.
static PT_NODE *
pt_make_trigger_plcsql_block(PT_NODE* node, int end)
{
    const char* text;
    int len;

    assert(g_plcsql_text_pos >= 0);

    end -= g_query_string_pos;
    len = end - g_plcsql_text_pos;

    if (g_query_string) {
        text = g_query_string + g_plcsql_text_pos;
    } else {
        // csql -i <file> --no-single-line, or cubrid loaddb, has no original buffer.
        // The positions are those in the input file then.
        assert(this_parser->original_buffer == NULL);
        assert(this_parser->file);

        text = pt_read_input_file(g_plcsql_text_pos, end);
        if (text == NULL) {
            PT_ERROR (this_parser, node, "failed to get the user SQL from the input file");
            return NULL;
        }
    }

    // END of the block takes the blanks after it
    while (len > 0 && char_isspace(text[len - 1])) {
        len--;
    }

    return pt_create_string_literal_node_w_charset_coll(text, len);
}
