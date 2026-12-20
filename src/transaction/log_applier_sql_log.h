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
 * log_applier_sql_log.h - Definitions for log applier's SQL logging module
 */

#ifndef LOG_APPLIER_SQL_LOG_H_
#define LOG_APPLIER_SQL_LOG_H_

#ident "$Id$"

#include "dbtype_def.h"
#include "intl_support.h"
#include "work_space.h"

#define CA_MARK_TRAN_START      "/* TRAN START */"
#define CA_MARK_TRAN_END        "/* TRAN END */"

/* returns the next bytes of the value, which start at *chunk, and moves *chunk past the chunks they are stored in, or
 * NULL after the last ones */
typedef const char *(*SL_LOB_READ_FUNC) (const void **chunk, int *length);

/* An internal LOB column of the row being logged. The row's template does not hold it: the SQL log writes it from
 * the applier's chunks one unit (internal_lob_unit.hpp) at a time, so neither the value nor its SQL text is ever held
 * whole. */
typedef struct sl_lob SL_LOB;
struct sl_lob
{
  const char *att_name;
  int att_order;		/* index of the attribute in the template's assignments */
  DB_TYPE type;			/* DB_TYPE_BLOB or DB_TYPE_CLOB */
  INTL_CODESET codeset;		/* of a CLOB */
  DB_BIGINT length;		/* bits for BLOB, bytes for CLOB */
  const void *head;		/* the first chunk, NULL for an empty value */
  SL_LOB_READ_FUNC read;
};

extern int sl_write_statement_sql (char *class_name, char *db_user, int item_type, const char *ddl, char *ha_sys_prm);
extern int sl_write_insert_sql (DB_OTMPL * inst_tp, DB_VALUE * key, const SL_LOB * lobs, int num_lobs);
extern int sl_write_update_sql (DB_OTMPL * inst_tp, DB_VALUE * key, const SL_LOB * lobs, int num_lobs);
extern int sl_write_delete_sql (char *class_name, MOBJ mclass, DB_VALUE * key);
extern int sl_init (const char *db_name, const char *repl_log_path);
#if defined (SERVER_MODE)
extern void sl_final (void);
#endif /* SERVER_MODE */

#endif /* LOG_APPLIER_SQL_LOG_H_ */
