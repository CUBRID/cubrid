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
 *  log_applier_sql_log.c : SQL logging module for log applier
 */

#ident "$Id$"

#include <stdio.h>
#include <assert.h>
#include <time.h>
#include <libgen.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include "log_applier_sql_log.h"
#include "system_parameter.h"
#include "object_primitive.h"
#include "object_template.h"
#include "object_print.h"
#include "error_manager.h"
#include "parser.h"
#include "work_space.h"
#include "class_object.h"
#include "environment_variable.h"
#include "set_object.h"
#include "schema_manager.h"
#include "dbtype.h"
#include "file_io.h"
#include "schema_system_catalog_constants.h"

#include "db_value_printer.hpp"
#include "mem_block.hpp"
#include "string_buffer.hpp"
#if defined (SERVER_MODE)
#include "log_applier_run.hpp"
#endif /* SERVER_MODE */

#include <vector>
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define SL_LOG_FILE_MAX_SIZE   \
  (prm_get_integer_value (PRM_ID_HA_SQL_LOG_MAX_SIZE_IN_MB) * 1024 * 1024)
#define FILE_ID_FORMAT  "%u"
#define SQL_ID_FORMAT   "%010u"
#define CATALOG_FORMAT  FILE_ID_FORMAT " | " SQL_ID_FORMAT

/* the explicit conversions a BLOB or CLOB value is written with */
#define SL_BLOB_PREFIX  "BIT_TO_BLOB(X'"
#define SL_BLOB_SUFFIX  "')"
#define SL_CLOB_PREFIX  "CHAR_TO_CLOB("
#define SL_CLOB_SUFFIX  ")"

typedef struct sl_info SL_INFO;
struct sl_info
{
  unsigned int curr_file_id;
  unsigned int last_inserted_sql_id;
};

/* where an internal LOB value goes in the text of the statement being written */
typedef struct sl_lob_mark SL_LOB_MARK;
struct sl_lob_mark
{
  size_t offset;		/* the value is written before this byte of the text */
  const SL_LOB *lob;
};

#if defined (SERVER_MODE)
/* a server runs a log applier for every HA peer: the SQL log of the applier the calling thread works for is the run's
 * (log_applier_run.hpp), shared by its coordinator and its workers */
// *INDENT-OFF*
struct sl_run_part
{
  SL_INFO sl_Info {};
  FILE *log_fp = NULL;
  FILE *catalog_fp = NULL;
  pthread_mutex_t sl_write_mutex = PTHREAD_MUTEX_INITIALIZER;
  unsigned int sql_log_max_cnt = 0;
  char sql_log_base_path[PATH_MAX] {};
  char sql_catalog_path[PATH_MAX] {};
};
static la_run_module_part<sl_run_part> sl_run_part_registrar (LA_RUN_SQL_LOG);
// *INDENT-ON*
#define SL_PART LA_RUN_PART (sl_run_part, LA_RUN_SQL_LOG)
#define sl_Info (SL_PART.sl_Info)
#define log_fp (SL_PART.log_fp)
#define catalog_fp (SL_PART.catalog_fp)
#define sl_write_mutex (SL_PART.sl_write_mutex)
#define sql_log_max_cnt (SL_PART.sql_log_max_cnt)
#define sql_log_base_path (SL_PART.sql_log_base_path)
#define sql_catalog_path (SL_PART.sql_catalog_path)
#else /* SERVER_MODE */
SL_INFO sl_Info;

static FILE *log_fp;
static FILE *catalog_fp;
/* the workers write SQL log entries concurrently; one entry, the catalog update and the file switch are done
 * under this lock so that entries do not interleave and no worker writes to a file another one has closed */
static pthread_mutex_t sl_write_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned int sql_log_max_cnt = 0;
static char sql_log_base_path[PATH_MAX];
static char sql_catalog_path[PATH_MAX];
#endif /* !SERVER_MODE */

/* the marks of the INSERT or UPDATE being printed, in text order; reserved for every LOB of the row beforehand. One
 * per thread: the apply workers print their rows in parallel and take sl_write_mutex only to write them */
/* *INDENT-OFF* */
static thread_local std::vector<SL_LOB_MARK> sl_lob_marks;
/* *INDENT-ON* */

static int sl_write_sql (string_buffer & query, string_buffer * select, const SL_LOB_MARK * lob_marks = NULL,
			 int num_lob_marks = 0);
static int sl_write_sql_locked (string_buffer & query, string_buffer * select, const SL_LOB_MARK * lob_marks,
				int num_lob_marks);
static int sl_reserve_lob_marks (int num_lobs);
static const SL_LOB *sl_find_lob (const SL_LOB * lobs, int num_lobs, int att_order);
static void sl_mark_lob (string_buffer & strbuf, const SL_LOB * lob);
static size_t sl_lob_sql_length (const SL_LOB * lob);
static void sl_write_lob (FILE * fp, const SL_LOB * lob);
static void sl_print_insert_att_names (string_buffer & strbuf, OBJ_TEMPASSIGN ** assignments, int num_assignments,
				       const SL_LOB * lobs, int num_lobs);
static void sl_print_insert_att_values (string_buffer & strbuf, OBJ_TEMPASSIGN ** assignments, int num_assignments,
					const SL_LOB * lobs, int num_lobs);
static int sl_print_repl_key (string_buffer & strbuf, SM_CLASS * sm_class, DB_VALUE * key);
static void sl_print_midxkey (string_buffer & strbuf, SM_ATTRIBUTE ** attributes, const DB_MIDXKEY * midxkey);
static void sl_print_update_att_set (string_buffer & strbuf, OBJ_TEMPASSIGN ** assignments, int num_assignments,
				     const SL_LOB * lobs, int num_lobs);
static void sl_print_att_value (string_buffer & strbuf, const char *att_name, OBJ_TEMPASSIGN ** assignments,
				int num_assignments);
static DB_VALUE *sl_find_att_value (const char *att_name, OBJ_TEMPASSIGN ** assignments, int num_assignments);

static FILE *sl_open_next_file (FILE * old_fp);
static FILE *sl_log_open (void);
static void sl_delete_oldest_file_if_needed (void);
static int sl_read_catalog (void);
static int sl_write_catalog (void);
static int sl_create_sql_log_dir (const char *repl_log_path, char *path_buf, int path_buf_size);

static char *
trim_single_quote (char *str, size_t len)
{
  if (len < 2 || str[0] != '\'' || str[len - 1] != '\'')
    {
      return str;
    }
  str[len - 1] = '\0';
  return str + 1;
}

static int
sl_print_select (string_buffer & strbuf, SM_CLASS * sm_class, DB_VALUE * key)
{
  strbuf ("SELECT * FROM [%s] WHERE ", sm_ch_name ((MOBJ) sm_class));

  if (sl_print_repl_key (strbuf, sm_class, key) != NO_ERROR)
    {
      return ER_FAILED;
    }

  strbuf (";");

  return NO_ERROR;
}

static int
sl_write_catalog (void)
{
  if (catalog_fp == NULL)
    {
      if ((catalog_fp = fopen (sql_catalog_path, "r+")) == NULL)
	{
	  catalog_fp = fopen (sql_catalog_path, "w");
	}
    }

  if (catalog_fp == NULL)
    {
      er_log_debug (ARG_FILE_LINE, "Cannot open SQL catalog file: %s", strerror (errno));
      return ER_FAILED;
    }

  fseek (catalog_fp, 0, SEEK_SET);
  fprintf (catalog_fp, CATALOG_FORMAT, sl_Info.curr_file_id, sl_Info.last_inserted_sql_id);

  fflush (catalog_fp);
  fsync (fileno (catalog_fp));

  return NO_ERROR;
}

static int
sl_read_catalog (void)
{
  FILE *read_catalog_fp;
  char info[LINE_MAX];

  read_catalog_fp = fopen (sql_catalog_path, "r");

  if (read_catalog_fp == NULL)
    {
      return sl_write_catalog ();
    }

  if (fgets (info, LINE_MAX, read_catalog_fp) == NULL)
    {
      if (read_catalog_fp != NULL)
	{
	  fclose (read_catalog_fp);
	}
      return ER_FAILED;
    }

  if (sscanf (info, CATALOG_FORMAT, &sl_Info.curr_file_id, &sl_Info.last_inserted_sql_id) != 2)
    {
      fclose (read_catalog_fp);
      return ER_FAILED;
    }

  fclose (read_catalog_fp);
  return NO_ERROR;
}

#if defined (SERVER_MODE)
/*
 * sl_final () - the applier of the run ends: close its SQL log files, which the end of the process closed
 */
void
sl_final (void)
{
  if (log_fp != NULL)
    {
      fclose (log_fp);
      log_fp = NULL;
    }
  if (catalog_fp != NULL)
    {
      fclose (catalog_fp);
      catalog_fp = NULL;
    }
}
#endif /* SERVER_MODE */

int
sl_init (const char *db_name, const char *repl_log_path)
{
  char sql_log_path[PATH_MAX];

  if (sl_create_sql_log_dir (repl_log_path, sql_log_path, sizeof (sql_log_path)) != NO_ERROR)
    {
      return ER_FAILED;
    }

  if (snprintf (sql_log_base_path, PATH_MAX, "%s/%s.sql.log", sql_log_path, basename ((char *) repl_log_path)) >=
      PATH_MAX)
    {
      assert_release (false);
      sql_log_base_path[PATH_MAX - 1] = '\0';
    }

  snprintf (sql_catalog_path, PATH_MAX, "%s/%s_applylogdb.sql.info", dirname (sql_log_path), db_name);

  memset (&sl_Info, 0, sizeof (sl_Info));

  sl_Info.curr_file_id = 0;
  sl_Info.last_inserted_sql_id = 0;

  if (log_fp != NULL)
    {
      fclose (log_fp);
      log_fp = NULL;
    }

  if (catalog_fp != NULL)
    {
      fclose (catalog_fp);
      catalog_fp = NULL;
    }

  if (sl_read_catalog () != NO_ERROR)
    {
      return ER_FAILED;
    }

  assert (prm_get_integer_value (PRM_ID_HA_SQL_LOG_MAX_COUNT) >= 0);
  sql_log_max_cnt = (unsigned int) prm_get_integer_value (PRM_ID_HA_SQL_LOG_MAX_COUNT);

  return NO_ERROR;
}

static int
sl_print_repl_key (string_buffer & strbuf, SM_CLASS * sm_class, DB_VALUE * key)
{
  DB_MIDXKEY *midxkey;
  SM_ATTRIBUTE *key_att;
  SM_CLASS_CONSTRAINT *key_cons = classobj_find_cons_replication_key (sm_class->constraints);

  if (key_cons == NULL || key_cons->attributes == NULL || key_cons->attributes[0] == NULL)
    {
      return ER_FAILED;
    }

  if (DB_VALUE_TYPE (key) == DB_TYPE_MIDXKEY)
    {
      midxkey = db_get_midxkey (key);
      sl_print_midxkey (strbuf, key_cons->attributes, midxkey);
    }
  else
    {
      key_att = key_cons->attributes[0];
      strbuf ("\"%s\"=", key_att->header.name);
      db_value_printer printer (strbuf);
      printer.describe_value (key);
    }

  return NO_ERROR;
}

/*
 * sl_find_lob - the internal LOB of the row for the attribute that is not assigned in the template, if it is one
 */
static const SL_LOB *
sl_find_lob (const SL_LOB * lobs, int num_lobs, int att_order)
{
  for (int i = 0; i < num_lobs; i++)
    {
      if (lobs[i].att_order == att_order)
	{
	  return &lobs[i];
	}
    }

  return NULL;
}

static int
sl_reserve_lob_marks (int num_lobs)
{
  sl_lob_marks.clear ();

  /* *INDENT-OFF* */
  try
    {
      /* sl_mark_lob () then never allocates */
      sl_lob_marks.reserve (num_lobs);
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, num_lobs * sizeof (SL_LOB_MARK));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  /* *INDENT-ON* */

  return NO_ERROR;
}

/*
 * sl_mark_lob - mark where sl_write_sql () writes an internal LOB value into the text being printed
 */
static void
sl_mark_lob (string_buffer & strbuf, const SL_LOB * lob)
{
  SL_LOB_MARK mark = { strbuf.len (), lob };

  assert (sl_lob_marks.size () < sl_lob_marks.capacity ());
  sl_lob_marks.push_back (mark);
}

/*
 * sl_lob_introducer - the charset introducer describe_value () gives a CLOB of the same codeset
 */
static const char *
sl_lob_introducer (const SL_LOB * lob)
{
  const char *introducer = NULL;

  if (lob->codeset != LANG_SYS_CODESET)
    {
      introducer = lang_charset_introducer (lob->codeset);
    }

  return (introducer != NULL) ? introducer : "";
}

/*
 * sl_lob_sql_length - the length of the text sl_write_lob () writes for an internal LOB value
 */
static size_t
sl_lob_sql_length (const SL_LOB * lob)
{
  const void *chunk = lob->head;
  const char *data, *quote;
  int length;
  size_t sql_length;

  if (lob->type == DB_TYPE_BLOB)
    {
      /* a hex digit for every 4 bits */
      return strlen (SL_BLOB_PREFIX) + (size_t) ((lob->length + 3) / 4) + strlen (SL_BLOB_SUFFIX);
    }

  /* the bytes in quotes, every quote in them doubled */
  sql_length = strlen (SL_CLOB_PREFIX) + strlen (sl_lob_introducer (lob)) + 2 + (size_t) lob->length
    + strlen (SL_CLOB_SUFFIX);
  while ((data = lob->read (&chunk, &length)) != NULL)
    {
      for (quote = (const char *) memchr (data, '\'', length); quote != NULL;
	   quote = (const char *) memchr (quote + 1, '\'', data + length - (quote + 1)))
	{
	  sql_length++;
	}
    }

  return sql_length;
}

/*
 * sl_write_lob - write an internal LOB value as sl_print_value () prints it, one chunk at a time
 */
static void
sl_write_lob (FILE * fp, const SL_LOB * lob)
{
  static const char hex_digits[] = "0123456789abcdef";
  const void *chunk = lob->head;
  const char *data, *start, *quote;
  int length, hex_length;
  char hex[4096];
  DB_BIGINT nibbles;

  if (lob->type == DB_TYPE_BLOB)
    {
      fputs (SL_BLOB_PREFIX, fp);
      /* a hex digit for every 4 bits; the last one holds the high half of a byte when the length ends inside it */
      nibbles = (lob->length + 3) / 4;
      hex_length = 0;
      while (nibbles > 0 && (data = lob->read (&chunk, &length)) != NULL)
	{
	  for (int i = 0; i < length && nibbles > 0; i++)
	    {
	      hex[hex_length++] = hex_digits[((unsigned char) data[i]) >> 4];
	      if (--nibbles > 0)
		{
		  hex[hex_length++] = hex_digits[((unsigned char) data[i]) & 0x0f];
		  nibbles--;
		}
	      if (hex_length > (int) sizeof (hex) - 2)
		{
		  fwrite (hex, sizeof (char), hex_length, fp);
		  hex_length = 0;
		}
	    }
	}
      fwrite (hex, sizeof (char), hex_length, fp);
      fputs (SL_BLOB_SUFFIX, fp);
      return;
    }

  fputs (SL_CLOB_PREFIX, fp);
  fputs (sl_lob_introducer (lob), fp);
  fputc ('\'', fp);
  while ((data = lob->read (&chunk, &length)) != NULL)
    {
      /* double every quote, as describe_data () does */
      start = data;
      while ((quote = (const char *) memchr (start, '\'', data + length - start)) != NULL)
	{
	  fwrite (start, sizeof (char), quote - start + 1, fp);
	  fputc ('\'', fp);
	  start = quote + 1;
	}
      fwrite (start, sizeof (char), data + length - start, fp);
    }
  fputc ('\'', fp);
  fputs (SL_CLOB_SUFFIX, fp);
}

static void
sl_print_insert_att_names (string_buffer & strbuf, OBJ_TEMPASSIGN ** assignments, int num_assignments,
			   const SL_LOB * lobs, int num_lobs)
{
  const SL_LOB *lob;
  bool is_first = true;

  for (int i = 0; i < num_assignments; i++)
    {
      lob = NULL;
      if (assignments[i] == NULL && (lob = sl_find_lob (lobs, num_lobs, i)) == NULL)
	{
	  continue;
	}
      if (!is_first)
	{
	  strbuf (", ");
	}
      is_first = false;
      strbuf ("\"%s\"", (lob != NULL) ? lob->att_name : assignments[i]->att->header.name);
    }
}

/*
 * sl_print_value - print a value as SQL that assigns it to its column when the SQL log is replayed
 *
 * Note: a BLOB or CLOB value is printed as an explicit conversion, BIT_TO_BLOB (X'..') or CHAR_TO_CLOB ('..'):
 *       describe_value () prints a BLOB as BLOB'..', which the parser does not accept, and a CLOB as a bare string.
 */
static void
sl_print_value (string_buffer & strbuf, db_value_printer & printer, const DB_VALUE * value)
{
  switch (DB_VALUE_TYPE (value))
    {
    case DB_TYPE_BLOB:
      strbuf (SL_BLOB_PREFIX);
      printer.describe_data (value);
      strbuf (SL_BLOB_SUFFIX);
      break;

    case DB_TYPE_CLOB:
      strbuf (SL_CLOB_PREFIX);
      printer.describe_value (value);
      strbuf (SL_CLOB_SUFFIX);
      break;

    default:
      printer.describe_value (value);
      break;
    }
}

static void
sl_print_insert_att_values (string_buffer & strbuf, OBJ_TEMPASSIGN ** assignments, int num_assignments,
			    const SL_LOB * lobs, int num_lobs)
{
  db_value_printer printer (strbuf);
  const SL_LOB *lob;
  bool is_first = true;

  for (int i = 0; i < num_assignments; i++)
    {
      lob = NULL;
      if (assignments[i] == NULL && (lob = sl_find_lob (lobs, num_lobs, i)) == NULL)
	{
	  continue;
	}
      if (!is_first)
	{
	  strbuf += ',';
	}
      is_first = false;
      if (lob != NULL)
	{
	  sl_mark_lob (strbuf, lob);
	}
      else
	{
	  sl_print_value (strbuf, printer, assignments[i]->variable);
	}
    }
}

/*
 * sl_print_sql_midxkey - print midxkey in the following format.
 *    key1=value1 AND key2=value2 AND ...
 *
 * Note: a NULL key value is printed as "key IS NULL", since "key=NULL" matches no row. An RK of a UNIQUE index needs
 *       only one NOT NULL key column, so its other key columns can be NULL.
 */
static void
sl_print_midxkey (string_buffer & strbuf, SM_ATTRIBUTE ** attributes, const DB_MIDXKEY * midxkey)
{
  int prev_i_index = 0;
  char *prev_i_ptr = NULL;
  DB_VALUE value;

  for (int i = 0; i < midxkey->ncolumns && attributes[i] != NULL; i++)
    {
      if (i > 0)
	{
	  strbuf (" AND ");
	}

      pr_midxkey_get_element_nocopy (midxkey, i, &value, &prev_i_index, &prev_i_ptr);
      if (DB_IS_NULL (&value))
	{
	  strbuf ("\"%s\" IS NULL", attributes[i]->header.name);
	  continue;
	}

      strbuf ("\"%s\"=", attributes[i]->header.name);
      db_value_printer printer (strbuf);

      printer.describe_value (&value);
    }
}

static DB_VALUE *
sl_find_att_value (const char *att_name, OBJ_TEMPASSIGN ** assignments, int num_assignments)
{
  for (int i = 0; i < num_assignments; i++)
    {
      if (!strcmp (att_name, assignments[i]->att->header.name))
	{
	  return assignments[i]->variable;
	}
    }

  return NULL;
}

static void
sl_print_att_value (string_buffer & strbuf, const char *att_name, OBJ_TEMPASSIGN ** assignments, int num_assignments)
{
  DB_VALUE *val = sl_find_att_value (att_name, assignments, num_assignments);

  if (val != NULL)
    {
      db_value_printer printer (strbuf);
      printer.describe_value (val);
    }
}

static void
sl_print_update_att_set (string_buffer & strbuf, OBJ_TEMPASSIGN ** assignments, int num_assignments,
			 const SL_LOB * lobs, int num_lobs)
{
  db_value_printer printer (strbuf);
  const SL_LOB *lob;
  bool is_first = true;

  for (int i = 0; i < num_assignments; i++)
    {
      /* a column the master's UPDATE reused (CBRD-27230) is not assigned, nor is an internal LOB, which is in lobs */
      lob = NULL;
      if (assignments[i] == NULL && (lob = sl_find_lob (lobs, num_lobs, i)) == NULL)
	{
	  continue;
	}
      if (!is_first)
	{
	  strbuf (", ");
	}
      is_first = false;
      if (lob != NULL)
	{
	  strbuf ("\"%s\"=", lob->att_name);
	  sl_mark_lob (strbuf, lob);
	}
      else
	{
	  strbuf ("\"%s\"=", assignments[i]->att->header.name);
	  sl_print_value (strbuf, printer, assignments[i]->variable);
	}
    }
}

/*
 * sl_write_insert_sql - write the INSERT of a row
 *   inst_tp(in): the row, but its internal LOBs
 *   key(in): the row's replication key
 *   lobs(in): the row's internal LOBs, written from the applier's chunks
 *   num_lobs(in):
 */
int
sl_write_insert_sql (DB_OTMPL * inst_tp, DB_VALUE * key, const SL_LOB * lobs, int num_lobs)
{
  string_buffer insert_strbuf;

  if (sl_reserve_lob_marks (num_lobs) != NO_ERROR)
    {
      return ER_FAILED;
    }

  insert_strbuf ("INSERT INTO [%s](", sm_ch_name ((MOBJ) (inst_tp->class_)));
  sl_print_insert_att_names (insert_strbuf, inst_tp->assignments, inst_tp->nassigns, lobs, num_lobs);
  insert_strbuf (") VALUES (");
  sl_print_insert_att_values (insert_strbuf, inst_tp->assignments, inst_tp->nassigns, lobs, num_lobs);
  insert_strbuf (");");

  string_buffer select_strbuf;

  if (sl_print_select (select_strbuf, inst_tp->class_, key) != NO_ERROR)
    {
      return ER_FAILED;
    }

  if (sl_write_sql (insert_strbuf, &select_strbuf, sl_lob_marks.data (), (int) sl_lob_marks.size ()) != NO_ERROR)
    {
      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * sl_write_update_sql - write the UPDATE of a row
 *   inst_tp(in): the row, but its internal LOBs
 *   key(in): the row's replication key
 *   lobs(in): the row's internal LOBs, written from the applier's chunks
 *   num_lobs(in):
 */
int
sl_write_update_sql (DB_OTMPL * inst_tp, DB_VALUE * key, const SL_LOB * lobs, int num_lobs)
{
  int result;

  if (strcmp (sm_ch_name ((MOBJ) (inst_tp->class_)), CT_SERIAL_NAME) != 0)
    {
      /* ordinary tables */
      string_buffer update_strbuf;

      if (sl_reserve_lob_marks (num_lobs) != NO_ERROR)
	{
	  return ER_FAILED;
	}

      update_strbuf ("UPDATE [%s] SET ", sm_ch_name ((MOBJ) (inst_tp->class_)));
      sl_print_update_att_set (update_strbuf, inst_tp->assignments, inst_tp->nassigns, lobs, num_lobs);
      update_strbuf (" WHERE ");
      if (sl_print_repl_key (update_strbuf, inst_tp->class_, key) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      update_strbuf (";");

      string_buffer select_strbuf;

      if (sl_print_select (select_strbuf, inst_tp->class_, key) != NO_ERROR)
	{
	  return ER_FAILED;
	}

      return sl_write_sql (update_strbuf, &select_strbuf, sl_lob_marks.data (), (int) sl_lob_marks.size ());
    }
  else
    {
      /* _db_serial */
      DB_VALUE *cur_value = sl_find_att_value ("current_val", inst_tp->assignments, inst_tp->nassigns);
      DB_VALUE *incr_value = sl_find_att_value ("increment_val", inst_tp->assignments, inst_tp->nassigns);

      if (cur_value == NULL || incr_value == NULL)
	{
	  return ER_FAILED;
	}

      DB_VALUE next_value;

      result = numeric_db_value_add (cur_value, incr_value, &next_value);
      if (result != NO_ERROR)
	{
	  return ER_FAILED;
	}

      string_buffer serial_name_strbuf;

      sl_print_att_value (serial_name_strbuf, SERIAL_ATTR_UNIQUE_NAME, inst_tp->assignments, inst_tp->nassigns);
      char *serial_name = trim_single_quote ((char *) serial_name_strbuf.get_buffer (), serial_name_strbuf.len ());

      string_buffer alter_strbuf;
      char str_next_value[NUMERIC_MAX_STRING_SIZE];

      alter_strbuf ("ALTER SERIAL [%s] START WITH %s;", serial_name,
		    numeric_db_value_print (&next_value, str_next_value));

      return sl_write_sql (alter_strbuf, NULL);
    }
}

int
sl_write_delete_sql (char *class_name, MOBJ mclass, DB_VALUE * key)
{
  string_buffer delete_strbuf;

  delete_strbuf ("DELETE FROM [%s] WHERE ", class_name);
  if (sl_print_repl_key (delete_strbuf, (SM_CLASS *) mclass, key) != NO_ERROR)
    {
      return ER_FAILED;
    }
  delete_strbuf (";");

  string_buffer select_strbuf;

  if (sl_print_select (select_strbuf, (SM_CLASS *) mclass, key) != NO_ERROR)
    {
      return ER_FAILED;
    }

  return sl_write_sql (delete_strbuf, &select_strbuf);
}

int
sl_write_statement_sql (char *class_name, char *db_user, int item_type, const char *stmt_text, char *ha_sys_prm)
{
  int error = NO_ERROR;
  char default_ha_prm[LINE_MAX];
  SYSPRM_ERR rc;

  string_buffer statement_strbuf;
  statement_strbuf ("%s;", stmt_text);

  if (ha_sys_prm != NULL)
    {
      rc = sysprm_make_default_values (ha_sys_prm, default_ha_prm, sizeof (default_ha_prm));
      if (rc != PRM_ERR_NO_ERROR)
	{
	  return sysprm_set_error (rc, ha_sys_prm);
	}

      string_buffer setprm_strbuf;

      setprm_strbuf ("%s SET SYSTEM PARAMETERS '%s';", CA_MARK_TRAN_START, ha_sys_prm);	//set param
      if (sl_write_sql (setprm_strbuf, NULL) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      if (sl_write_sql (statement_strbuf, NULL) != NO_ERROR)
	{
	  sl_write_sql (setprm_strbuf, NULL);
	  return ER_FAILED;
	}

      setprm_strbuf.clear ();
      setprm_strbuf ("%s SET SYSTEM PARAMETERS '%s';", CA_MARK_TRAN_END, default_ha_prm);	//restore param
      if (sl_write_sql (setprm_strbuf, NULL) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
  else
    {
      if (sl_write_sql (statement_strbuf, NULL) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }

  if (item_type == CUBRID_STMT_CREATE_CLASS)
    {
      if (db_user != NULL && strlen (db_user) > 0)
	{
	  statement_strbuf.clear ();
	  statement_strbuf ("GRANT ALL PRIVILEGES ON %s TO %s;", class_name, db_user);
	  if (sl_write_sql (statement_strbuf, NULL) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
    }

  return NO_ERROR;
}

/*
 * sl_write_sql - write one applied change as SQL text to the SQL log file (only with ha_enable_sql_logging)
 *   query(in): the text of the statement
 *   select(in): the SELECT that verifies its row, or NULL
 *   lob_marks(in): the internal LOB values written into the text, in text order
 *   num_lob_marks(in):
 */
static int
sl_write_sql (string_buffer & query, string_buffer * select, const SL_LOB_MARK * lob_marks, int num_lob_marks)
{
  int error;

  pthread_mutex_lock (&sl_write_mutex);
  error = sl_write_sql_locked (query, select, lob_marks, num_lob_marks);
  pthread_mutex_unlock (&sl_write_mutex);

  return error;
}

/*
 * sl_write_sql_locked() - sl_write_sql with sl_write_mutex held
 *
 * Note:
 *   The lock is needed because the apply workers run in parallel and may write entries at the same time.
 */
static int
sl_write_sql_locked (string_buffer & query, string_buffer * select, const SL_LOB_MARK * lob_marks, int num_lob_marks)
{
  time_t curr_time;
  struct tm curr_tm;
  char time_buf[20];
  size_t query_length, offset;

  assert (query.get_buffer () != NULL);

  if (log_fp == NULL)
    {
      if ((log_fp = sl_log_open ()) == NULL)
	{
	  return ER_FAILED;
	}
    }

  /* localtime_r: the apply workers and the coordinator run in parallel, and localtime's static result is shared by
   * every caller in the process, not only by the writers that hold sl_write_mutex */
  curr_time = time (NULL);
  localtime_r (&curr_time, &curr_tm);
  strftime (time_buf, sizeof (time_buf), "%Y-%m-%d %H:%M:%S", &curr_tm);

  query_length = query.len ();
  for (int i = 0; i < num_lob_marks; i++)
    {
      query_length += sl_lob_sql_length (lob_marks[i].lob);
    }

  /* -- datetime | sql_id | is_ddl | select length | query length */
  fprintf (log_fp, "-- %s | %u | %zu | %zu\n", time_buf, ++sl_Info.last_inserted_sql_id,
	   (select == NULL) ? 0 : select->len (), query_length);

  /* print select for verifying data consistency */
  if (select != NULL)
    {
      /* -- select_length select * from tbl_name */
      fprintf (log_fp, "-- ");
      fwrite (select->get_buffer (), sizeof (char), select->len (), log_fp);
      fputc ('\n', log_fp);
    }

  /* print SQL query, with every internal LOB value at its mark */
  offset = 0;
  for (int i = 0; i < num_lob_marks; i++)
    {
      assert (offset <= lob_marks[i].offset && lob_marks[i].offset <= query.len ());
      fwrite (query.get_buffer () + offset, sizeof (char), lob_marks[i].offset - offset, log_fp);
      sl_write_lob (log_fp, lob_marks[i].lob);
      offset = lob_marks[i].offset;
    }
  fwrite (query.get_buffer () + offset, sizeof (char), query.len () - offset, log_fp);
  fputc ('\n', log_fp);

  fflush (log_fp);

  sl_write_catalog ();

  fseek (log_fp, 0, SEEK_END);
  if (ftell (log_fp) >= SL_LOG_FILE_MAX_SIZE)
    {
      log_fp = sl_open_next_file (log_fp);

      sl_delete_oldest_file_if_needed ();
    }

  return NO_ERROR;
}

static FILE *
sl_log_open (void)
{
  char cur_sql_log_path[PATH_MAX];
  FILE *fp;

  if (snprintf (cur_sql_log_path, PATH_MAX - 1, "%s.%u", sql_log_base_path, sl_Info.curr_file_id) < 0)
    {
      assert (false);
      return NULL;
    }

  fp = fopen (cur_sql_log_path, "r+");
  if (fp != NULL)
    {
      fseek (fp, 0, SEEK_END);
      if (ftell (fp) >= SL_LOG_FILE_MAX_SIZE)
	{
	  fp = sl_open_next_file (fp);
	}
    }
  else
    {
      fp = fopen (cur_sql_log_path, "w");
    }

  if (fp == NULL)
    {
      er_log_debug (ARG_FILE_LINE, "Failed to open SQL log file (%s): %s", cur_sql_log_path, strerror (errno));
    }

  return fp;
}

static FILE *
sl_open_next_file (FILE * old_fp)
{
  FILE *new_fp;
  char new_file_path[PATH_MAX];

  sl_Info.curr_file_id++;
  sl_Info.last_inserted_sql_id = 0;

  if (snprintf (new_file_path, PATH_MAX - 1, "%s.%u", sql_log_base_path, sl_Info.curr_file_id) < 0)
    {
      assert (false);
      return NULL;
    }

  fclose (old_fp);
  new_fp = fopen (new_file_path, "w");

  if (sl_write_catalog () != NO_ERROR)
    {
      /* fopen above may have failed as well */
      if (new_fp != NULL)
	{
	  fclose (new_fp);
	}
      return NULL;
    }

  return new_fp;
}

/*
 * sl_delete_oldest_file_if_needed() - Delete the oldest file only if the number of SQL log files exceeds the 'sql_log_max_cnt' value.
 *
 * Note:
 *   This function is related to the ha_sql_log_max_count system parameter.
 *   This system parameter can be set from 2 to 5 and only that number of sql log files are kept.
 */
static void
sl_delete_oldest_file_if_needed (void)
{
  unsigned int oldest_file_id;
  char oldest_file_path[PATH_MAX];

  // step(1) : guess oldest file
  if (sl_Info.curr_file_id < sql_log_max_cnt)
    {
      /*
       * Cases : 
       * 1. 'curr_file_id' has never exceeded the maximum value of UINT_MAX, which means there is no oldest file to delete.
       * 2. 'curr_file_id' exceeds UINT_MAX and wraps around to 0, which means there is oldest file (e.g. oldest file id == UINT_MAX) to delete.
       *  
       * Instead of using a complicated process to decide between the two cases, always assume it’s case 2.
       */
      oldest_file_id = UINT_MAX - sql_log_max_cnt + sl_Info.curr_file_id + 1;
    }
  else
    {
      oldest_file_id = sl_Info.curr_file_id - sql_log_max_cnt;
    }

  if (snprintf (oldest_file_path, PATH_MAX, "%s.%u", sql_log_base_path, oldest_file_id) >= PATH_MAX)
    {
      assert_release (false);
      oldest_file_path[PATH_MAX - 1] = '\0';
    }

  // step(2) : delete the oldest file if it exists
  unlink (oldest_file_path);
  /*
   * if (errno == EACCES), then this corresponds to case1 mentioned above.
   * There isn't actually a file to delete, but it will attempt to delete the guessed 'oldest_file_path'.
   * However, this situation is expected, and the unlink() function does not attempt to delete a file that does not exist,
   * so even if the 'oldest_file_path' is guessed incorrectly, the issue is mitigated.
   */
}

/*
 * sl_create_sql_log_dir() - verify and create the SQL log path
 *   return: NO_ERROR or ER_FAILED
 *     repl_log_path(in): log volume path for apply (default path)
 *     path_buf(out): SQL log path buffer
 *     path_buf_size(in): buffer size
 *
 * Note:
 *   This function is related to the ha_sql_log_path system parameter. The SQL log path can be changed by setting this.
 */
static int
sl_create_sql_log_dir (const char *repl_log_path, char *path_buf, int path_buf_size)
{
  const char *log_path = NULL, *path_base_name = "sql_log";
  char *p = NULL;
  char tmp_log_path[PATH_MAX], er_msg[PATH_MAX + 60];

  assert (repl_log_path != NULL && path_buf != NULL && path_buf_size >= PATH_MAX);

  log_path = prm_get_string_value (PRM_ID_HA_SQL_LOG_PATH);
  if (log_path != NULL && *log_path != '\0')
    {
      if (!IS_ABS_PATH (log_path))
	{
	  snprintf (tmp_log_path, sizeof (tmp_log_path), "%s%s%s", repl_log_path, FILEIO_PATH_SEPARATOR (repl_log_path),
		    log_path);

	  log_path = tmp_log_path;
	}
    }
  else
    {
      log_path = repl_log_path;
    }

  int n = snprintf (path_buf, path_buf_size, "%s%s%s", log_path, FILEIO_PATH_SEPARATOR (log_path), path_base_name);
  if (n >= path_buf_size)
    {
      snprintf (er_msg, sizeof (er_msg), "Too long the SQL log path \'%s\'", log_path);

      er_stack_push ();
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, er_msg);
      er_stack_pop ();

      return ER_FAILED;
    }

  p = path_buf;
  if (*p == PATH_SEPARATOR)
    {
      p++;
    }

  while (p != NULL)
    {
      p = strchr (p, PATH_SEPARATOR);
      if (p != NULL)
	{
	  *p = '\0';
	}

      if (strcmp (basename (path_buf), ".") && strcmp (basename (path_buf), ".."))
	{
	  if (access (path_buf, F_OK) < 0)
	    {
	      if (mkdir (path_buf, 0777) < 0)
		{
		  snprintf (er_msg, sizeof (er_msg), "Failed to create SQL log directory \'%s\'", path_buf);

		  er_stack_push ();
		  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, er_msg);
		  er_stack_pop ();

		  return ER_FAILED;
		}
	    }
	}

      if (p != NULL)
	{
	  *p = PATH_SEPARATOR;
	  p++;
	}
    }

  return NO_ERROR;
}
