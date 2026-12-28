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
 * db_session.h -
 */

#ifndef _DB_SESSION_H_
#define _DB_SESSION_H_

/* how the result columns of a compilation compare with the ones the PREPARE reply gave the client */
typedef enum
{
  DB_COLUMNS_NOT_CHECKED = 0,	/* not compared, or nothing to compare with */
  DB_COLUMNS_NEW_COMPILE,	/* compiled in an execution request and not compared yet */
  DB_COLUMNS_SAME,
  DB_COLUMNS_DIFFERENT
} DB_COLUMN_CHECK;

struct db_session
{
  char *stage;			/* vector of statements' stage */
  char include_oid;		/* NO_OIDS, ROW_OIDS */
  int dimension;		/* Number of statements */
  int stmt_ndx;			/* 0 <= stmt_ndx < DIM(statements) */
  /* statements[stmt_ndx] will be processed by next call to db_compile_statement.  */
  int line_offset;		/* amount to add to parsers line number */
  int column_offset;		/* amount to add to parsers column number */
  PARSER_CONTEXT *parser;	/* handle to parser context structure */
  DB_QUERY_TYPE **type_list;	/* for storing "nice" column headings */
  /* type_list[stmt_ndx] is itself an array.  */
  PT_NODE **statements;		/* statements to be processed in this session */

  bool is_subsession_for_prepared;	/* whether this session is created for running a prepared statement, as a
					 * sub-session of a "true" client session */
  DB_SESSION *next;		/* subsessions for prepared statements */

  char *kept_stmt_name;		/* set on a subsession that holds the compiled (post-transform) tree kept for the
				 * SQL-level prepared statement of this name; such a subsession hangs on the client's
				 * list of kept trees (db_vdb.c) instead of the transient `next` chain. NULL otherwise. */
  SESSION_ID kept_session_id;	/* CBRD-27583: of a kept subsession, the server session its name was
				 * prepared in; a prepared name belongs to the server session */
  DB_SESSION *signature_plans;	/* CBRD-27583: a driver session's compilations of its statement for the other bind
				 * type signatures it executed, linked through their `next`; a push makes the one
				 * of its values' signature current (db_push_values) */
  const PARSER_CONTEXT *bind_domains_from;	/* CBRD-27583: in the second compilation of a bind type
						 * signature, the first one, whose bind domains (the types the bind
						 * converts the values into) it takes when it compiles */
  void *stmt_cache_record;	/* malloc'd stmt_cache::privilege_record of a session the statement cache may keep */
  bool stmt_cache_taken;	/* handed out by the statement cache, not executed since (stmt_cache::store::take ()) */
  DB_COLUMN_CHECK column_check;	/* of this compilation, swapped with it (db_swap_compilation) */
  unsigned int compile_env_version;	/* db_compile_environment_version () when this compilation was made */
  bool compiled_before_execution;	/* db_compile_before_execution () compiled the statement for this execution */
  DB_VALUE *text_values;	/* CBRD-27763: of a text of several statements, the values the driver bound
				 * (db_push_values): the compilation of a statement may change them in the parser, and
				 * each statement after it starts from these (db_forget_host_var_positions) */
  int text_value_count;
};

#endif /* _DB_SESSION_H_ */
