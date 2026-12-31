/*
 *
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

#ident "$Id$"

#include <string.h>
#include "query_executor.h"

// dblink connection handling for distributed transaction
#include "connection_defs.h"
#include "thread_manager.hpp"
#include "query_manager.h"
#include "dblink_scan.h"
#include "log_impl.h"

#include "xasl.h"

#include "dbtype.h"
#include "object_domain.h"
#include "object_domain_convert.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "query_list.h"
#include "fetch.h"
#include "regu_var.hpp"

#ifndef DBDEF_HEADER_
#define DBDEF_HEADER_
#endif

#include "db_date.h"
#include "tz_support.h"
#include <cas_cci.h>
#include <broker_cas_protocol.h>
#include "shard_key.h"		/* the engine's LOB u_types, which cas_cci.h names otherwise or lacks */

#include <db_json.hpp>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define MAX_LEN_CONNECTION_URL    512

/* SQL buffer size estimates for building the remote INSERT statement
 * ("INSERT INTO <table> [(cols)] VALUES (?, ...)", or REPLACE INTO for the REPLACE kind)
 * in dblink_dml_build_insert_sql():
 *   HDR_OVERHEAD     - fixed statement prefix + trailing slack/NUL; covers the longer REPLACE one
 *   PER_COLUMN       - separator/parens budget per attribute name
 *   PER_PLACEHOLDER  - budget per "?," bind placeholder
 *   VALUES_OVERHEAD  - VALUES (...) wrapper + slack
 *   ODKU_OVERHEAD    - ON DUPLICATE KEY UPDATE clause head + slack
 *   PER_ASSIGN       - separator/equals budget per assignment; the column name and the printed value
 *                      are counted at their own lengths, since both are caller text of no fixed size */
#define DBLINK_INSERT_SQL_HDR_OVERHEAD      64
#define DBLINK_INSERT_SQL_PER_COLUMN        4
#define DBLINK_INSERT_SQL_PER_PLACEHOLDER   4
#define DBLINK_INSERT_SQL_VALUES_OVERHEAD   16
#define DBLINK_INSERT_SQL_ODKU_OVERHEAD     32
#define DBLINK_INSERT_SQL_PER_ASSIGN        8

/* Remote savepoint taken by each remote DML sink statement, so that a statement failure rolls back only
 * that statement's remote work. Re-set per statement under the same name: the most recently established
 * savepoint with a given name is the one a rollback returns to. */
#define DBLINK_SINK_SAVEPOINT_NAME          "cub_dblink_sink_stmt"

// *INDENT-OFF*
#define  DATETIME_DECODE(date, dt, m, d, y, hour, min, sec, msec) \
  do \
    {  \
      db_datetime_decode (&(dt), &m, &d, &y, &hour, &min, &sec, &msec); \
      date.hh = hour; \
      date.mm = min;  \
      date.ss = sec; \
      date.ms = msec;  \
      date.mon = m; \
      date.day = d; \
      date.yr = y; \
    } \
  while (0)
  	
#define TIMESTAMP_DECODE(date, dt, tm, m, d, y, hour, min, sec) \
  do \
    { \
      db_time_decode (&tm, &hour, &min, &sec); \
      db_date_decode (&dt, &m, &d, &y); \
      date.hh = hour; \
      date.mm = min; \
      date.ss = sec; \
      date.ms = 0; \
      date.mon = m; \
      date.day = d; \
      date.yr = y; \
    } \
  while (0)
// *INDENT-ON*

/*
 * dblink_scan.c - Routines to implement scanning the values
 *                 received by the cci interface
 */

/* the CCI_A_TYPE a column of this u_type is read as; by name, as the numbers are the bundled CCI's (cas_cci.h) */
static int
dblink_utype_to_a_type (int utype)
{
  switch (utype)
    {
    case CCI_U_TYPE_CHAR:
    case CCI_U_TYPE_STRING:
    case CCI_U_TYPE_NCHAR:
    case CCI_U_TYPE_VARNCHAR:
    case CCI_U_TYPE_NUMERIC:
    case CCI_U_TYPE_JSON:
      return CCI_A_TYPE_STR;
    case CCI_U_TYPE_BIT:
    case CCI_U_TYPE_VARBIT:
      return CCI_A_TYPE_BIT;
    case CCI_U_TYPE_INT:
    case CCI_U_TYPE_SHORT:
      return CCI_A_TYPE_INT;
    case CCI_U_TYPE_MONETARY:
    case CCI_U_TYPE_DOUBLE:
      return CCI_A_TYPE_DOUBLE;
    case CCI_U_TYPE_FLOAT:
      return CCI_A_TYPE_FLOAT;
    case CCI_U_TYPE_DATE:
    case CCI_U_TYPE_TIME:
    case CCI_U_TYPE_TIMESTAMP:
    case CCI_U_TYPE_DATETIME:
      return CCI_A_TYPE_DATE;
    case CCI_U_TYPE_BIGINT:
      return CCI_A_TYPE_BIGINT;
    case CCI_U_TYPE_USHORT:
    case CCI_U_TYPE_UINT:
      return CCI_A_TYPE_UINT;
    case CCI_U_TYPE_UBIGINT:
      return CCI_A_TYPE_UBIGINT;
    case CCI_U_TYPE_TIMESTAMPTZ:
    case CCI_U_TYPE_TIMESTAMPLTZ:
    case CCI_U_TYPE_DATETIMETZ:
    case CCI_U_TYPE_DATETIMELTZ:
    case CCI_U_TYPE_TIMETZ:
      return CCI_A_TYPE_DATE_TZ;
    default:
      /* not supported: the collections, OBJECT, RESULTSET, the LOBs and ENUM */
      return 0;
    }
}

#define NULL_CHECK(ind) \
	if ((ind) == -1) break

static T_CCI_U_TYPE
dblink_get_basic_utype (T_CCI_U_EXT_TYPE u_ext_type)
{
  if (CCI_IS_SET_TYPE (u_ext_type))
    {
      return CCI_U_TYPE_SET;
    }
  else if (CCI_IS_MULTISET_TYPE (u_ext_type))
    {
      return CCI_U_TYPE_MULTISET;
    }
  else if (CCI_IS_SEQUENCE_TYPE (u_ext_type))
    {
      return CCI_U_TYPE_SEQUENCE;
    }
  else
    {
      return (T_CCI_U_TYPE) CCI_GET_COLLECTION_DOMAIN (u_ext_type);
    }
}

static char *
print_utype_to_string (int type)
{
  /* the LOBs by the engine's numbers: cas_cci.h (develop's) calls 23/24 BLOB/CLOB and lacks 35/36 */
  switch (type)
    {
    case CCI_U_TYPE_BIT:
      return (char *) "bit";
    case CCI_U_TYPE_VARBIT:
      return (char *) "varbit";
    case CCI_U_TYPE_NULL:
      return (char *) "null";
    case CCI_U_TYPE_SET:
      return (char *) "set";
    case CCI_U_TYPE_MULTISET:
      return (char *) "multiset";
    case CCI_U_TYPE_SEQUENCE:
      return (char *) "sequence";
    case CCI_U_TYPE_OBJECT:
      return (char *) "object";
    case SHARD_U_TYPE_BFILE:
      return (char *) "bfile";
    case SHARD_U_TYPE_CFILE:
      return (char *) "cfile";
    case SHARD_U_TYPE_BLOB:
      return (char *) "blob";
    case SHARD_U_TYPE_CLOB:
      return (char *) "clob";
    case CCI_U_TYPE_JSON:
      return (char *) "json";
    case CCI_U_TYPE_ENUM:
      return (char *) "enum";
    default:
      return (char *) "";
    }
}

static int
dblink_make_cci_value (DB_VALUE * cci_value, T_CCI_U_TYPE utype, void *val, int prec, int len, int codeset)
{
  int error;

  switch (utype)
    {
    case CCI_U_TYPE_SHORT:
      error = db_make_short (cci_value, *(short *) val);
      break;
    case CCI_U_TYPE_BIGINT:
      error = db_make_bigint (cci_value, *(DB_BIGINT *) val);
      break;
    case CCI_U_TYPE_INT:
      error = db_make_int (cci_value, *(int *) val);
      break;
    case CCI_U_TYPE_FLOAT:
      error = db_make_float (cci_value, *(float *) val);
      break;
    case CCI_U_TYPE_DOUBLE:
      error = db_make_double (cci_value, *(double *) val);
      break;
    case CCI_U_TYPE_MONETARY:
      error = db_make_monetary (cci_value, db_get_currency_default (), *(double *) val);
      break;
    case CCI_U_TYPE_STRING:
      error =
	db_make_varchar (cci_value, prec, (DB_CONST_C_CHAR) val, len, codeset, LANG_GET_BINARY_COLLATION (codeset));
      break;
    case CCI_U_TYPE_CHAR:
      /* The remote materialized its pad in the REMOTE codeset (intl_pad_char () is codeset-specific).
       * Drop it here, where the remote metadata still says the tail is padding, so the coercion sees
       * a value shorter than its precision and re-pads with the LOCAL pad character.  It must be this
       * boundary: inside the coercion a materialized pad and a data trailing space are
       * indistinguishable, both having length == precision.  The range test is required -- CCI reports
       * CCI_CHARSET_NONE (-1) for a legacy server's columns and CCI_CHARSET_ERROR (-2) for an unknown
       * one, and intl_pad_char () asserts on those. */
      if (codeset >= INTL_CODESET_ASCII && codeset <= INTL_CODESET_LAST)
	{
	  unsigned char pad[2];
	  int pad_size = 0;

	  intl_pad_char ((INTL_CODESET) codeset, pad, &pad_size);
	  while (pad_size > 0 && len >= pad_size && memcmp ((char *) val + len - pad_size, pad, pad_size) == 0)
	    {
	      len -= pad_size;
	    }
	}
      error = db_make_char (cci_value, prec, (DB_CONST_C_CHAR) val, len, codeset, LANG_GET_BINARY_COLLATION (codeset));
      break;
    default:
      assert (false);
      error = ER_FAILED;
      break;
    }

  return error;
}

static int
dblink_make_date_time (T_CCI_U_TYPE utype, DB_VALUE * value_p, T_CCI_DATE * date_time)
{
  DB_TIME t_time;
  DB_DATE t_date;
  DB_DATETIME t_datetime;
  DB_TIMESTAMP t_timestamp;
  int error = NO_ERROR;

  db_make_null (value_p);
  switch (utype)
    {
    case CCI_U_TYPE_TIME:
      error = db_make_time (value_p, date_time->hh, date_time->mm, date_time->ss);
      break;
    case CCI_U_TYPE_DATE:
      error = db_make_date (value_p, date_time->mon, date_time->day, date_time->yr);
      break;
    case CCI_U_TYPE_DATETIME:
      error = db_datetime_encode (&t_datetime, date_time->mon, date_time->day, date_time->yr,
				  date_time->hh, date_time->mm, date_time->ss, date_time->ms);
      if (error != NO_ERROR)
	{
	  break;
	}
      error = db_make_datetime (value_p, &t_datetime);
      break;
    case CCI_U_TYPE_TIMESTAMP:
      error = db_time_encode (&t_time, date_time->hh, date_time->mm, date_time->ss);
      if (error != NO_ERROR)
	{
	  break;
	}
      error = db_date_encode (&t_date, date_time->mon, date_time->day, date_time->yr);
      if (error != NO_ERROR)
	{
	  break;
	}
      error = db_timestamp_encode (&t_timestamp, &t_date, &t_time);
      if (error != NO_ERROR)
	{
	  break;
	}
      error = db_make_timestamp (value_p, t_timestamp);
      break;
    default:
      assert (false);
      break;
    }

  return error;
}

static int
dblink_make_date_time_tz (T_CCI_U_TYPE utype, DB_VALUE * value_p, T_CCI_DATE_TZ * date_time_tz)
{
  DB_TIME t_time;
  DB_DATE t_date;
  DB_DATETIME t_datetime;
  DB_DATETIMETZ tz_datetime;
  DB_TIMESTAMPTZ tz_timestamp;
  TZ_REGION region;
  int error = NO_ERROR;

  db_make_null (value_p);
  tz_get_session_tz_region (&region);

  switch (utype)
    {
    case CCI_U_TYPE_TIMESTAMPTZ:
      error = db_time_encode (&t_time, date_time_tz->hh, date_time_tz->mm, date_time_tz->ss);
      if (error != NO_ERROR)
	{
	  break;
	}
      error = db_date_encode (&t_date, date_time_tz->mon, date_time_tz->day, date_time_tz->yr);
      if (error != NO_ERROR)
	{
	  break;
	}
      error =
	tz_create_timestamptz (&t_date, &t_time, date_time_tz->tz, strlen (date_time_tz->tz), &region, &tz_timestamp,
			       NULL);
      if (error != NO_ERROR)
	{
	  break;
	}
      error = db_make_timestamptz (value_p, &tz_timestamp);
      break;
    case CCI_U_TYPE_DATETIMETZ:
      error = db_datetime_encode (&t_datetime, date_time_tz->mon, date_time_tz->day, date_time_tz->yr,
				  date_time_tz->hh, date_time_tz->mm, date_time_tz->ss, date_time_tz->ms);
      if (error != NO_ERROR)
	{
	  break;
	}
      error =
	tz_create_datetimetz (&t_datetime, date_time_tz->tz, strlen (date_time_tz->tz), &region, &tz_datetime, NULL);
      if (error != NO_ERROR)
	{
	  break;
	}
      error = db_make_datetimetz (value_p, &tz_datetime);
      break;
    case CCI_U_TYPE_TIMESTAMPLTZ:
      error = db_time_encode (&t_time, date_time_tz->hh, date_time_tz->mm, date_time_tz->ss);
      if (error != NO_ERROR)
	{
	  break;
	}
      error = db_date_encode (&t_date, date_time_tz->mon, date_time_tz->day, date_time_tz->yr);
      if (error != NO_ERROR)
	{
	  break;
	}
      error =
	tz_create_timestamptz (&t_date, &t_time, date_time_tz->tz, strlen (date_time_tz->tz), &region, &tz_timestamp,
			       NULL);
      if (error != NO_ERROR)
	{
	  break;
	}
      error = db_make_timestampltz (value_p, tz_timestamp.timestamp);
      break;
    case CCI_U_TYPE_DATETIMELTZ:
      error = db_datetime_encode (&t_datetime, date_time_tz->mon, date_time_tz->day, date_time_tz->yr,
				  date_time_tz->hh, date_time_tz->mm, date_time_tz->ss, date_time_tz->ms);
      if (error != NO_ERROR)
	{
	  break;
	}
      error =
	tz_create_datetimetz (&t_datetime, date_time_tz->tz, strlen (date_time_tz->tz), &region, &tz_datetime, NULL);
      if (error != NO_ERROR)
	{
	  break;
	}
      error = db_make_datetimeltz (value_p, &tz_datetime.datetime);
      break;
    default:
      assert (false);
      break;
    }

  return error;
}

/*
 * dblink_remote_is_cubrid () - is this connection to a CUBRID remote rather than a vendor gateway?
 *   return: true for a CUBRID remote
 *   conn_handle(in): open connection
 *
 * Note: The handshake already stored the type, so this costs no round trip.  It gates both the codeset
 *   we declare and the values we refuse for not being in it, so the two always cover the same
 *   connections.  The remote DELETE and UPDATE sinks also restore the WHERE key's type only where this holds,
 *   since the CAST it adds is CUBRID syntax.
 */
static bool
dblink_remote_is_cubrid (int conn_handle)
{
  int dbms_type = cci_get_dbms_type (conn_handle);

  return (dbms_type == CAS_DBMS_CUBRID || dbms_type == CAS_PROXY_DBMS_CUBRID);
}

/*
 * dblink_refuse_undeclared_codeset () - refuse a value that is not in the codeset declared to the remote
 *   return: ER_DBLINK
 *   dbval(in): value about to be bound
 *
 * Note: A column may declare a codeset other than the database's, and the bind protocol carries no
 *   per-value codeset -- the remote reads every bound value in the one codeset we named when the
 *   connection opened.  The name is per connection while the codeset is per value, so a value in
 *   any other codeset cannot be described to the remote, and it is refused rather than sent to be
 *   read as something it is not.
 *
 *   Recoding the value to the declared codeset was the alternative.  It is refused instead so that
 *   what a connection carries is settled by the column declarations alone: recoding is lossless or
 *   not depending on the characters a row happens to hold, which leaves a statement failing part
 *   way through a table whose columns are all the same.
 */
static int
dblink_refuse_undeclared_codeset (DB_VALUE * dbval)
{
  char errmsg[128];

  /* The second name is the database's, not the remote's -- the remote's codeset is never looked up.
   * Saying it was declared to the remote reads as if it were the remote's, and ER_DBLINK already
   * names dblink, so the message stays with the two codesets it is about. */
  snprintf (errmsg, sizeof (errmsg), "a bound value is in %s, not the database codeset %s",
	    lang_get_codeset_name ((int) db_get_string_codeset (dbval)),
	    lang_get_codeset_name ((int) LANG_SYS_CODESET));
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);

  return ER_DBLINK;
}

static int
dblink_bind_dbval_to_param (int conn_handle, int stmt_handle, int param_index, DB_VALUE * dbval)
{
  int ret, num_size = 0, length = UNMEASURED_LENGTH;
  T_CCI_A_TYPE a_type;
  T_CCI_U_TYPE u_type;
  void *value;
  int month, day, year;
  int hh, mm, ss, ms;
  DB_TIMESTAMP *timestamp;
  DB_DATETIME *datetime;
  DB_DATETIME dt_local;
  TZ_ID *zone_id;
  DB_DATE date;
  DB_TIME time;
  T_CCI_DATE cci_date;
  T_CCI_BIT cci_bit;
  char num_str[NUMERIC_MAX_STRING_SIZE];
  char *json_body = NULL;
  const char *type_name;
  unsigned char type;

  value = &dbval->data;
  /* A typed NULL (e.g. NUMERIC/DATE domain with the null flag set) must be bound as NULL,
   * not decoded through its type branch; otherwise it yields a precision-0 error or a zero date. */
  type = dbval->domain.general_info.type;
  if (DB_IS_NULL (dbval))
    {
      type = DB_TYPE_NULL;
    }
  switch (type)
    {
    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
      a_type = CCI_A_TYPE_BIT;
      u_type = (type == DB_TYPE_BIT) ? CCI_U_TYPE_BIT : CCI_U_TYPE_VARBIT;
      value = (void *) &cci_bit;
      cci_bit.buf = (char *) db_get_bit (dbval, &num_size);
      cci_bit.size = QSTR_NUM_BYTES (num_size);
      break;
    case DB_TYPE_JSON:
      a_type = CCI_A_TYPE_STR;
      u_type = CCI_U_TYPE_JSON;
      json_body = db_get_json_raw_body (dbval);
      if (json_body == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      value = (void *) json_body;
      break;
    case DB_TYPE_SHORT:
      a_type = CCI_A_TYPE_INT;
      u_type = CCI_U_TYPE_SHORT;
      break;
    case DB_TYPE_INTEGER:
      a_type = CCI_A_TYPE_INT;
      u_type = CCI_U_TYPE_INT;
      break;
    case DB_TYPE_BIGINT:
      a_type = CCI_A_TYPE_BIGINT;
      u_type = CCI_U_TYPE_BIGINT;
      break;
    case DB_TYPE_NUMERIC:
      a_type = CCI_A_TYPE_STR;
      u_type = CCI_U_TYPE_NUMERIC;
      value = (void *) numeric_db_value_print (dbval, num_str);
      break;
    case DB_TYPE_FLOAT:
      a_type = CCI_A_TYPE_FLOAT;
      u_type = CCI_U_TYPE_FLOAT;
      break;
    case DB_TYPE_DOUBLE:
      a_type = CCI_A_TYPE_DOUBLE;
      u_type = CCI_U_TYPE_DOUBLE;
      break;
    case DB_TYPE_STRING:
    case DB_TYPE_CHAR:
      a_type = CCI_A_TYPE_STR;
      u_type = CCI_U_TYPE_STRING;
      value = (void *) db_get_string (dbval);
      /* Gated as the declaration is, so the two cover the same connections: a vendor is reached
       * through the gateway, which reads the statement and the bound values as UTF-8 whatever we
       * say. */
      if (db_get_string_codeset (dbval) != LANG_SYS_CODESET && dblink_remote_is_cubrid (conn_handle))
	{
	  return dblink_refuse_undeclared_codeset (dbval);
	}
      /* A string peeked from a temp list tuple has no NUL terminator: the next column's bytes follow
       * it. Bind it by its size, which CCI otherwise measures with strlen. */
      length = db_get_string_size (dbval);
      break;
    case DB_TYPE_DATE:
      a_type = CCI_A_TYPE_DATE;
      u_type = CCI_U_TYPE_DATE;
      db_date_decode ((DB_DATE *) value, &month, &day, &year);
      cci_date.mon = month;
      cci_date.day = day;
      cci_date.yr = year;
      value = &cci_date;
      break;
    case DB_TYPE_TIME:
      a_type = CCI_A_TYPE_DATE;
      u_type = CCI_U_TYPE_TIME;
      db_time_decode (&dbval->data.time, &hh, &mm, &ss);
      cci_date.hh = hh;
      cci_date.mm = mm;
      cci_date.ss = ss;
      cci_date.ms = 0;
      value = &cci_date;
      break;
    case DB_TYPE_DATETIME:
      a_type = CCI_A_TYPE_DATE;
      u_type = CCI_U_TYPE_DATETIME;
      DATETIME_DECODE (cci_date, dbval->data.datetime, month, day, year, hh, mm, ss, ms);
      value = &cci_date;
      break;
    case DB_TYPE_TIMESTAMP:
      a_type = CCI_A_TYPE_DATE;
      u_type = CCI_U_TYPE_TIMESTAMP;
      timestamp = &dbval->data.utime;
      db_timestamp_decode_ses (timestamp, &date, &time);
      TIMESTAMP_DECODE (cci_date, date, time, month, day, year, hh, mm, ss);
      value = &cci_date;
      break;
    case DB_TYPE_TIMESTAMPTZ:
      a_type = CCI_A_TYPE_DATE;
      u_type = CCI_U_TYPE_TIMESTAMPTZ;
      timestamp = &dbval->data.timestamptz.timestamp;
      zone_id = &dbval->data.timestamptz.tz_id;
      db_timestamp_decode_w_tz_id (timestamp, zone_id, &date, &time);
      TIMESTAMP_DECODE (cci_date, date, time, month, day, year, hh, mm, ss);
      value = &cci_date;
      break;
    case DB_TYPE_TIMESTAMPLTZ:
      a_type = CCI_A_TYPE_DATE;
      u_type = CCI_U_TYPE_TIMESTAMPLTZ;
      timestamp = &dbval->data.timestamptz.timestamp;
      db_timestamp_decode_utc (timestamp, &date, &time);
      TIMESTAMP_DECODE (cci_date, date, time, month, day, year, hh, mm, ss);
      value = &cci_date;
      break;
    case DB_TYPE_DATETIMETZ:
      a_type = CCI_A_TYPE_DATE;
      u_type = CCI_U_TYPE_DATETIMETZ;
      datetime = &dbval->data.datetimetz.datetime;
      zone_id = &dbval->data.datetimetz.tz_id;
      tz_utc_datetimetz_to_local (datetime, zone_id, &dt_local);
      DATETIME_DECODE (cci_date, dt_local, month, day, year, hh, mm, ss, ms);
      value = &cci_date;
      break;
    case DB_TYPE_DATETIMELTZ:
      a_type = CCI_A_TYPE_DATE;
      u_type = CCI_U_TYPE_DATETIMELTZ;
      datetime = &dbval->data.datetimetz.datetime;
      tz_datetimeltz_to_local (datetime, &dt_local);
      DATETIME_DECODE (cci_date, dt_local, month, day, year, hh, mm, ss, ms);
      value = &cci_date;
      break;
    case DB_TYPE_NULL:
      a_type = CCI_A_TYPE_LAST;
      value = NULL;
      u_type = CCI_U_TYPE_NULL;
      break;
    case DB_TYPE_BFILE:
    case DB_TYPE_CFILE:
    case DB_TYPE_BLOB:
    case DB_TYPE_CLOB:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK_UNSUPPORTED_TYPE, 1, pr_type_name ((DB_TYPE) type));
      return ER_DBLINK_UNSUPPORTED_TYPE;
    default:
      /* Name the type the sink refused. This branch said "unknown", so the user could not tell which type
       * was rejected -- ENUM and MONETARY sources land here, and so does anything added to DB_TYPE
       * without a case. The read direction names the types it maps (print_utype_to_string() above, whose
       * own default is ""). pr_type_name() returns NULL for an id it does not map, so the old string
       * stays as the fallback. */
      type_name = pr_type_name ((DB_TYPE) type);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK_UNSUPPORTED_TYPE, 1,
	      (type_name != NULL) ? type_name : "unknown");
      return ER_DBLINK_UNSUPPORTED_TYPE;
    }
  ret = cci_bind_param_ex (stmt_handle, param_index, a_type, value, length, u_type, 0);
  /* CCI copies the value unless the bind flag is CCI_BIND_PTR, so the JSON body can be released
   * as soon as it is bound. */
  db_private_free_and_init (NULL, json_body);
  if (ret < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK_INVALID_BIND_PARAM, 0);
      return ER_DBLINK_INVALID_BIND_PARAM;
    }
  return NO_ERROR;
}

static int
dblink_bind_param (int conn_handle, int stmt_handle, VAL_DESCR * vd, DBLINK_HOST_VARS * host_vars)
{
  int i, n, ret;

  for (n = 0; n < host_vars->count; n++)
    {
      i = host_vars->index[n];
      /* the binding reads the bound value (val_descr.dbval_ptr is const) */
      ret = dblink_bind_dbval_to_param (conn_handle, stmt_handle, n + 1, (DB_VALUE *) & vd->dbval_ptr[i]);
      if (ret != NO_ERROR)
	{
	  return ret;
	}
    }

  return NO_ERROR;
}

/*
 * dblink_free_conn_entry () - free a connection entry and its savepoint list
 *   return: void
 *   dblink(in): entry already unlinked from its list
 */
void
dblink_free_conn_entry (DBLINK_CONN_ENTRY * dblink)
{
  free (dblink->stmt_sp);
  free (dblink);
}

static bool dblink_request_failed (THREAD_ENTRY * thread_p);

/*
 * dblink_request_end_tran () - cci_end_tran () that an interrupt or a kill of the transaction can cancel
 */
static int
dblink_request_end_tran (THREAD_ENTRY * thread_p, int conn_handle, char type, T_CCI_ERROR * err_buf)
{
  dblink_request_scope request (thread_p, conn_handle);

  return cci_end_tran (conn_handle, type, err_buf);
}

/*
 * dblink_request_savepoint () - cci_savepoint () that an interrupt or a kill of the transaction can cancel
 */
static int
dblink_request_savepoint (THREAD_ENTRY * thread_p, int conn_handle, T_CCI_SAVEPOINT_CMD cmd, char *name,
			  T_CCI_ERROR * err_buf)
{
  dblink_request_scope request (thread_p, conn_handle);

  return cci_savepoint (conn_handle, cmd, name, err_buf);
}

/*
 * dblink_request_close_stmt () - cci_close_req_handle () that an interrupt or a kill of the transaction can cancel
 */
static int
dblink_request_close_stmt (THREAD_ENTRY * thread_p, int conn_handle, int stmt_handle)
{
  dblink_request_scope request (thread_p, conn_handle);

  return cci_close_req_handle (stmt_handle);
}

int
dblink_end_tran (DBLINK_CONN_ENTRY * dblink, bool is_abort)
{
  int tran_error = NO_ERROR, rc = NO_ERROR;
  T_CCI_ERROR err_buf;
  DBLINK_CONN_ENTRY *prev;

  while (dblink)
    {
      {
	/* not around the disconnect, which frees the handle for another connection */
	dblink_request_scope request (NULL, dblink->conn_info.conn_handle);

	if (is_abort && qmgr_dblink_is_remote_unresponsive (NULL))
	  {
	    /* The transaction was killed or interrupted, and gave up a connection that did not answer. Another one may
	     * lead to the same server. The remote rolls back by itself when it sees the connection closed. */
	    (void) cci_set_answer_deadline (dblink->conn_info.conn_handle, DBLINK_KILL_WAIT_MSEC);
	  }
	rc = cci_end_tran (dblink->conn_info.conn_handle, is_abort ? CCI_TRAN_ROLLBACK : CCI_TRAN_COMMIT, &err_buf);
	/* The disconnect below puts the connection into the pool of the driver when the remote broker has
	 * CCI_PCONNECT=ON, and the next session to the same server would get the limit along. The driver clears it
	 * there too; the transaction has ended here, so the rollback cci_disconnect () sends finds nothing to wait for. */
	(void) cci_set_answer_deadline (dblink->conn_info.conn_handle, 0);
      }
      if (rc < 0 && tran_error == NO_ERROR)
	{
	  is_abort = true;
	  tran_error = ER_DBLINK_TRAN;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK_TRAN, 1, err_buf.err_msg);
	}

      rc = cci_disconnect (dblink->conn_info.conn_handle, &err_buf);
      if (rc < 0 && tran_error == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
	}

      /* delete dblink_entry */
      prev = dblink;
      dblink = dblink->next;

      dblink_free_conn_entry (prev);
    }

  return (tran_error == NO_ERROR) ? rc : tran_error;
}

/*
 * dblink_end_rewind_conns () - disconnect and free every connection of a cursor rewind
 *   connection list
 *   return: void
 *   rewind_conn(in): the list
 *
 * Note: The scans on these connections only read, so nothing is left on the remote to commit.
 */
void
dblink_end_rewind_conns (DBLINK_REWIND_CONN * rewind_conn)
{
  T_CCI_ERROR err_buf;
  DBLINK_REWIND_CONN *prev;

  while (rewind_conn)
    {
      (void) cci_disconnect (rewind_conn->conn_info.conn_handle, &err_buf);

      prev = rewind_conn;
      rewind_conn = rewind_conn->next;

      free (prev);
    }
}

/*
 * dblink_declare_client_codeset () - tell a newly opened remote which codeset we send in
 *   return: NO_ERROR, or ER_DBLINK when the remote does not take the declaration
 *   thread_p(in):
 *   conn_handle(in): connection that has just been opened
 *
 * Note: A remote reads incoming character data in its own codeset unless told otherwise.  When the
 *   two differ, a pushed predicate then compares raw bytes and quietly matches nothing, and a
 *   pushed value is stored as the wrong characters.  Sending our codeset name once makes the remote
 *   convert both the literals inside the statement text and the values bound per row -- so the text
 *   needs no rewriting, and the remote's own codeset need never be looked up.
 *
 *   CUBRID remotes only.  A vendor is reached through the gateway, which converts the statement as
 *   if it arrived in UTF-8 (cgw_utf8_to_unicode ()), so a non-UTF-8 local side is already broken
 *   before the text gets there and declaring a codeset would not change that.
 *
 *   Failing here fails the connection.  Every value bound afterwards is in the codeset named here
 *   and nothing else is let through (dblink_refuse_undeclared_codeset ()), so a connection that did
 *   not take the name would read all of them in its own codeset -- the corruption this declaration
 *   exists to stop.
 */
static int
dblink_declare_client_codeset (THREAD_ENTRY * thread_p, int conn_handle)
{
  T_CCI_ERROR err_buf;
  char sql[64];
  /* sized to hold the statement and the remote's whole message, so nothing is cut */
  char errmsg[sizeof (sql) + sizeof (err_buf.err_msg) + 16];
  int req_handle;

  if (!dblink_remote_is_cubrid (conn_handle))
    {
      return NO_ERROR;
    }

  snprintf (sql, sizeof (sql), "SET NAMES %s", lang_get_codeset_name ((int) LANG_SYS_CODESET));

  /* One round trip; prepare then execute would be two. */
  {
    dblink_request_scope request (thread_p, conn_handle);
    req_handle = cci_prepare_and_execute (conn_handle, sql, 0, NULL, &err_buf);
  }
  if (req_handle < 0)
    {
      /* Name the statement: what comes back is the remote's own wording, which on its own does not
       * say which statement failed. */
      snprintf (errmsg, sizeof (errmsg), "%s failed: %s", sql,
		err_buf.err_msg[0] != '\0' ? err_buf.err_msg : "no message from the remote");
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);
      (void) dblink_request_failed (thread_p);
      return ER_DBLINK;
    }

  (void) dblink_request_close_stmt (thread_p, conn_handle, req_handle);

  return NO_ERROR;
}

/* The kinds of remote connection dblink_acquire_pooled_conn () hands out. A pooled connection always
 * has autocommit off, because it commits with the local transaction. */
typedef enum
{
  DBLINK_CONN_POOLED,		/* autocommit off, pooled: commits with the local transaction (2PC) */
  DBLINK_CONN_AUTOCOMMIT,	/* autocommit on, not pooled: each statement commits on the remote */
  DBLINK_CONN_STMT_TRAN,	/* autocommit off, not pooled: the caller commits at statement end */
  DBLINK_CONN_REWIND		/* autocommit off, not pooled: the caller shares it among the
				 * cursor rewind scans of a query (dblink_acquire_rewind_conn) */
} DBLINK_CONN_KIND;

/*
 * dblink_acquire_pooled_conn () - shared helper: build the gateway connection URL, reuse a pooled
 *   remote connection within the local transaction or open a fresh one, and set its autocommit
 *   mode from kind.  Unifies the connection acquisition duplicated across
 *   dblink_execute_query / dblink_connect_and_prepare / dblink_dml_open.
 *
 *   kind            : the kind of connection (DBLINK_CONN_KIND). Only DBLINK_CONN_POOLED is pooled
 *                     (qmgr) and committed/rolled back with the local transaction. The other kinds
 *                     return a fresh connection that the caller is responsible for disconnecting.
 *   is_dml          : passed as set_participant to qmgr_dblink_{find,add}_conn_handle so DML
 *                     connections join 2PC (committed/rolled back with the local transaction).
 *   errctx          : short operation context (e.g. "remote INSERT SELECT", "remote DELETE",
 *                     "dblink scan") prefixed to helper-generated error messages so the call
 *                     site is identifiable.
 *   conn_handle_out : set to the acquired CCI connection handle on success, -1 on failure.
 *
 * Note: the caller still performs cci_prepare and col_cnt population.
 */
static int
dblink_acquire_pooled_conn (THREAD_ENTRY * thread_p, const char *url, const char *user, const char *pwd,
			    DBLINK_CONN_KIND kind, bool is_dml, const char *errctx, int *conn_handle_out)
{
  CCI_AUTOCOMMIT_MODE autocommit_mode = (kind == DBLINK_CONN_AUTOCOMMIT) ? CCI_AUTOCOMMIT_TRUE : CCI_AUTOCOMMIT_FALSE;
  int ret, conn_handle = -1;
  T_CCI_ERROR err_buf;
  char conn_url[MAX_LEN_CONNECTION_URL] = { 0, };
  char errmsg[256];
  const char *find;

  *conn_handle_out = -1;

  /* build connection URL with gateway flag. checked snprintf: a truncated URL would connect to
   * the wrong target, so fail explicitly instead. */
  find = strstr (url, ":?");
  ret = snprintf (conn_url, MAX_LEN_CONNECTION_URL, "%s%s", url, find ? "&__gateway=true" : "?__gateway=true");
  if (ret < 0 || ret >= MAX_LEN_CONNECTION_URL)
    {
      snprintf (errmsg, sizeof (errmsg), "%s: connection URL too long (truncated)", errctx);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);
      return ER_DBLINK;
    }

  /* reuse a pooled connection only when it lives across statements */
  if (kind == DBLINK_CONN_POOLED)
    {
      conn_handle = qmgr_dblink_find_conn_handle (thread_p, (char *) url, (char *) user, (char *) pwd, is_dml);
    }

  if (conn_handle < 0)
    {
      /* Not limited by a kill or an interrupt: there is no handle to set a deadline on before the connect returns.
       * It waits for loginTimeout (30 s by default) when the remote server does not answer, and killtran may fail
       * meanwhile. */
      conn_handle = cci_connect_with_url_ex (conn_url, (char *) user, (char *) pwd, &err_buf);
      if (conn_handle < 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
	  return ER_DBLINK;
	}

      ret = cci_set_autocommit (conn_handle, autocommit_mode);
      if (ret < 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "set autocommit error");
	  (void) cci_disconnect (conn_handle, &err_buf);
	  return ER_DBLINK;
	}

      /* Only for a connection just created; a pooled one was told when it was opened. */
      if (dblink_declare_client_codeset (thread_p, conn_handle) != NO_ERROR)
	{
	  (void) cci_disconnect (conn_handle, &err_buf);
	  return ER_DBLINK;
	}

      if (kind == DBLINK_CONN_POOLED)
	{
	  ret = qmgr_dblink_add_conn_handle (thread_p, conn_handle, (char *) url, (char *) user, (char *) pwd, is_dml);
	  if (ret < 0)
	    {
	      (void) cci_disconnect (conn_handle, &err_buf);
	      return ER_DBLINK;
	    }
	}
    }

  *conn_handle_out = conn_handle;
  return NO_ERROR;
}

/*
 * dblink_stmt_sp_name () - name of the remote savepoint that mirrors the local savepoint at lsa
 *   return: void
 *   lsa(in): LSA of the local savepoint
 *   buf(out):
 *   size(in): size of buf
 */
static void
dblink_stmt_sp_name (const LOG_LSA * lsa, char *buf, size_t size)
{
  snprintf (buf, size, "cub_dblink_lsa_%lld_%d", (long long) lsa->pageid, (int) lsa->offset);
}

/*
 * dblink_set_unmirrored () - record that the remote DML run after a local savepoint has no remote savepoint
 *   return: void
 *   dblink(in/out): connection entry
 *   savept_lsa(in): LSA of the local savepoint
 *   err_buf(in): the remote's error from the failed savepoint request, or NULL when the savepoint list
 *                could not grow
 *
 * Note: A gateway answers a savepoint request with CAS_ER_NOT_IMPLEMENTED. Its message names no
 *       savepoint, so a fixed sentence says why instead.
 */
static void
dblink_set_unmirrored (DBLINK_CONN_ENTRY * dblink, const LOG_LSA * savept_lsa, const T_CCI_ERROR * err_buf)
{
  LSA_COPY (&dblink->unmirrored_lsa, savept_lsa);
  if (err_buf == NULL)
    {
      strncpy_bufsize (dblink->unmirrored_cause, "out of memory for the remote savepoint list");
    }
  else if (err_buf->err_code == CAS_ER_NOT_IMPLEMENTED)
    {
      strncpy_bufsize (dblink->unmirrored_cause, "the remote does not support savepoints");
    }
  else
    {
      const char *prefix = "remote error: ";
      /* cut a long remote message to what is left of the buffer */
      snprintf (dblink->unmirrored_cause, sizeof (dblink->unmirrored_cause), "%s%.*s", prefix,
		(int) (sizeof (dblink->unmirrored_cause) - strlen (prefix) - 1),
		err_buf->err_msg[0] != '\0' ? err_buf->err_msg : "no message from the remote");
    }
  er_log_debug (ARG_FILE_LINE, "dblink: remote DML after a savepoint cannot be undone (remote: %s, %s)\n",
		dblink->conn_info.conn_url, err_buf != NULL ? err_buf->err_msg : dblink->unmirrored_cause);
}

/*
 * dblink_take_stmt_savepoint () - mirror the latest local savepoint on the remote before a remote DML
 *   return: NO_ERROR, or ER_INTERRUPTED when the transaction was interrupted meanwhile: the DML must not run
 *   thread_p(in):
 *   conn_handle(in): connection the DML is about to run on
 *
 * Note: A partial abort always goes back to a local savepoint. So one remote savepoint per local
 *       savepoint is enough, and none is needed while the transaction has no savepoint.
 *       Another failure is not an error. The DML runs without the savepoint, and unmirrored_lsa keeps the
 *       local one. No more are then taken until a partial abort rolls the remote back, so the DML
 *       without a savepoint always comes after every savepoint in the list.
 */
static int
dblink_take_stmt_savepoint (THREAD_ENTRY * thread_p, int conn_handle)
{
  bool is_autocommit;
  DBLINK_CONN_ENTRY *dblink = qmgr_dblink_get_conn_entry (thread_p, &is_autocommit);
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  T_CCI_ERROR err_buf;
  char name[64];

  while (dblink != NULL && dblink->conn_info.conn_handle != conn_handle)
    {
      dblink = dblink->next;
    }
  if (dblink == NULL || tdes == NULL || LSA_ISNULL (&tdes->savept_lsa))
    {
      return NO_ERROR;
    }
  if (!LSA_ISNULL (&dblink->unmirrored_lsa))
    {
      LSA_COPY (&dblink->unmirrored_lsa, &tdes->savept_lsa);
      return NO_ERROR;
    }
  if (dblink->stmt_sp_count > 0 && LSA_EQ (&dblink->stmt_sp[dblink->stmt_sp_count - 1].lsa, &tdes->savept_lsa))
    {
      return NO_ERROR;
    }

  if (dblink->stmt_sp_count == dblink->stmt_sp_capacity)
    {
      int capacity = (dblink->stmt_sp_capacity == 0) ? 16 : dblink->stmt_sp_capacity * 2;
      DBLINK_STMT_SP *stmt_sp = (DBLINK_STMT_SP *) realloc (dblink->stmt_sp, capacity * sizeof (DBLINK_STMT_SP));

      if (stmt_sp == NULL)
	{
	  dblink_set_unmirrored (dblink, &tdes->savept_lsa, NULL);
	  return NO_ERROR;
	}
      dblink->stmt_sp = stmt_sp;
      dblink->stmt_sp_capacity = capacity;
    }

  dblink_stmt_sp_name (&tdes->savept_lsa, name, sizeof (name));
  if (dblink_request_savepoint (thread_p, conn_handle, CCI_SP_SET, name, &err_buf) < 0)
    {
      dblink_set_unmirrored (dblink, &tdes->savept_lsa, &err_buf);
      return dblink_request_failed (thread_p) ? ER_INTERRUPTED : NO_ERROR;
    }
  LSA_COPY (&dblink->stmt_sp[dblink->stmt_sp_count].lsa, &tdes->savept_lsa);
  dblink->stmt_sp[dblink->stmt_sp_count].had_dml = dblink->has_uncommitted_dml;
  dblink->stmt_sp_count++;

  return NO_ERROR;
}

/*
 * dblink_rollback_to_stmt_savepoint () - undo the remote DML run after a local savepoint
 *   return: void
 *   dblink(in/out): connection entry. is_partial_abort_kept is set when the DML cannot be undone
 *   savept_lsa(in): LSA of the savepoint the local transaction went back to
 *
 * Note: The local savepoint is not mirrored when no remote DML followed it directly. The first
 *       remote savepoint after it then bounds the same remote work.
 *       A rollback to any savepoint in the list also undoes the DML run without one, and the DML an
 *       earlier partial abort could not undo.
 */
void
dblink_rollback_to_stmt_savepoint (DBLINK_CONN_ENTRY * dblink, const LOG_LSA * savept_lsa)
{
  T_CCI_ERROR err_buf;
  char name[64];
  int i;

  for (i = 0; i < dblink->stmt_sp_count; i++)
    {
      if (LSA_GE (&dblink->stmt_sp[i].lsa, savept_lsa))
	{
	  break;
	}
    }
  if (i < dblink->stmt_sp_count)
    {
      dblink->stmt_sp_count = i;
      dblink_stmt_sp_name (&dblink->stmt_sp[i].lsa, name, sizeof (name));
      if (dblink_request_savepoint (NULL, dblink->conn_info.conn_handle, CCI_SP_ROLLBACK, name, &err_buf) >= 0)
	{
	  /* Only the DML before the savepoint is left on the connection. */
	  dblink->has_uncommitted_dml = dblink->stmt_sp[i].had_dml;
	  LSA_SET_NULL (&dblink->unmirrored_lsa);
	  dblink->unmirrored_cause[0] = '\0';
	  dblink->is_partial_abort_kept = false;
	  return;
	}
      /* The DML is left on the connection, and from now on has no remote savepoint. */
      dblink_set_unmirrored (dblink, savept_lsa, &err_buf);
    }

  if (!LSA_ISNULL (&dblink->unmirrored_lsa) && LSA_GE (&dblink->unmirrored_lsa, savept_lsa))
    {
      dblink->is_partial_abort_kept = true;
    }
}

/*
 * dblink_limit_request () - give up the connection when its request gets no answer in time
 *   return: void
 *   conn_handle(in):
 *   wait_msec(in): how long the request may wait
 *
 * Note: dblink_end_cancelled_request () takes the limit back.
 */
void
dblink_limit_request (int conn_handle, int wait_msec)
{
  (void) cci_set_answer_deadline (conn_handle, wait_msec);
}

/*
 * dblink_cancel_request () - ask the remote to stop the request that the connection waits on
 *   return: void
 *   conn_handle(in):
 *   wait_msec(in): how long the request may still wait for its answer
 *
 * Note: Runs on the thread that interrupts the transaction, while the waiting thread is inside the driver:
 *       cci_cancel () sends the cancel to the broker over a connection of its own.
 *       The remote CAS cannot act on it while it waits for a cub_server that does not answer. The request then fails
 *       at the deadline and its connection is closed. The deadline goes first, as the cancel takes time too.
 */
void
dblink_cancel_request (int conn_handle, int wait_msec)
{
  int error;

  dblink_limit_request (conn_handle, wait_msec);

  error = cci_cancel (conn_handle);
  if (error < 0)
    {
      er_log_debug (ARG_FILE_LINE, "dblink: cancel of the request on connection %d failed: %d\n", conn_handle, error);
    }
}

/*
 * dblink_end_cancelled_request () - take back the deadline dblink_cancel_request () set, as the request has returned
 *   return: false when the connection was given up at the deadline
 *   conn_handle(in):
 */
bool
dblink_end_cancelled_request (int conn_handle)
{
  return cci_set_answer_deadline (conn_handle, 0) == CCI_ER_NO_ERROR;
}

// *INDENT-OFF*
dblink_request_scope::dblink_request_scope (THREAD_ENTRY * thread_p, int conn_handle)
  : m_thread_p (thread_p != NULL ? thread_p : thread_get_thread_entry_info ())
{
  qmgr_dblink_set_request_conn (m_thread_p, conn_handle);
}

dblink_request_scope::~dblink_request_scope ()
{
  qmgr_dblink_set_request_conn (m_thread_p, -1);
}
// *INDENT-ON*

/*
 * dblink_request_failed () - answer the interrupt of the transaction after a remote request failed
 *   return: true when the transaction was interrupted, with ER_INTERRUPTED set
 *   thread_p(in):
 *
 * Note: An interrupt of the transaction cancels the remote request it waits on (qmgr_dblink_cancel_request ()),
 *       and the request returns with the remote's error, which ends the statement. Clear the interrupt then, as a
 *       lock wait does when it gives up for one, or the next statement of the transaction fails with it too.
 *       Report the cancel itself (ER_INTERRUPTED) in place of the remote's error, as a local lock wait does: the
 *       client stops the rest of a batch (ux_execute_batch (), ux_execute_array ()) only for that error.
 *       A query timeout, which logtb_is_interrupted () reports as well, sets no interrupt and keeps the remote's
 *       error.
 */
static bool
dblink_request_failed (THREAD_ENTRY * thread_p)
{
  bool continue_checking = true;
  LOG_TDES *tdes;

  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }

  tdes = LOG_FIND_CURRENT_TDES (thread_p);
  if (tdes != NULL && tdes->interrupt && logtb_is_interrupted (thread_p, true, &continue_checking))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
      return true;
    }

  return false;
}

/*
 * dblink_check_remote_tran_lost () - after a remote request failed, refuse the commit if the failure took the
 *				       transaction's remote work with it
 *   return: void
 *   thread_p(in):
 *   conn_handle(in): connection the request failed on
 *   err_code(in): the driver's error code of the failure
 *
 * Note: A client-side query timeout (CCI_ER_QUERY_TIMEOUT: the driver closes the connection when the server
 *       has disconnectOnQueryTimeout=true, since otherwise the server times the query out itself) and a broken
 *       connection (CCI_ER_COMMUNICATION) end the remote session, and the remote rolls its transaction back.
 *       The driver reconnects silently at the next request on the same handle, so the XA prepare of the commit
 *       would then prepare an empty branch and the commit would succeed without the remote DML that ran before.
 *       The remote server also ends the transaction itself when it picks it as a deadlock victim or aborts it
 *       unilaterally for another reason. The driver then reports the server's error code (ER_LK_UNILATERALLY_ABORTED
 *       or ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED), and the connection goes on with a new, empty transaction.
 *       Only a connection of the transaction (pooled, autocommit off) that carries uncommitted DML loses work;
 *       qmgr_dblink_conn_has_dml () is false for any other.
 */
static void
dblink_check_remote_tran_lost (THREAD_ENTRY * thread_p, int conn_handle, int err_code)
{
  switch (err_code)
    {
    case CCI_ER_QUERY_TIMEOUT:
    case CCI_ER_COMMUNICATION:
    case ER_LK_UNILATERALLY_ABORTED:
    case ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED:
      break;
    default:
      return;
    }

  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }

  if (qmgr_dblink_conn_has_dml (thread_p, conn_handle))
    {
      qmgr_dblink_set_sink_aborted (thread_p);
    }
}

int
dblink_execute_query (THREAD_ENTRY * thread_p, struct access_spec_node *spec, VAL_DESCR * vd,
		      DBLINK_HOST_VARS * host_vars)
{
  static bool dblink_auto_commit = prm_get_bool_value (PRM_ID_DBLINK_AUTO_COMMIT);
  int ret = NO_ERROR, result, conn_handle, stmt_handle;
  T_CCI_ERROR err_buf;
  char *user_name = spec->s.dblink_node.conn_user;
  char *password = spec->s.dblink_node.conn_password;
  char *sql_text = spec->s.dblink_node.conn_sql;

  /* acquire a remote connection (honors DBLINK_AUTO_COMMIT; DML = 2PC participant when pooled) */
  ret = dblink_acquire_pooled_conn (thread_p, spec->s.dblink_node.conn_url, user_name, password,
				    dblink_auto_commit ? DBLINK_CONN_AUTOCOMMIT : DBLINK_CONN_POOLED, true,
				    "dblink query", &conn_handle);
  if (ret != NO_ERROR)
    {
      return ret;
    }

  {
    dblink_request_scope request (thread_p, conn_handle);
    stmt_handle = cci_prepare (conn_handle, sql_text, 0, &err_buf);
  }
  if (stmt_handle < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
      dblink_check_remote_tran_lost (thread_p, conn_handle, err_buf.err_code);
      (void) dblink_request_failed (thread_p);
      goto error_exit;
    }

  if (host_vars->count > 0)
    {
      if ((ret = dblink_bind_param (conn_handle, stmt_handle, vd, host_vars)) < 0)
	{
	  goto error_exit;
	}
    }

  if (!dblink_auto_commit)
    {
      if (dblink_take_stmt_savepoint (thread_p, conn_handle) != NO_ERROR)
	{
	  goto error_exit;
	}
    }

  {
    dblink_request_scope request (thread_p, conn_handle);
    result = cci_execute (stmt_handle, 0, 0, &err_buf);
  }
  if (result < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
      dblink_check_remote_tran_lost (thread_p, conn_handle, err_buf.err_code);
      (void) dblink_request_failed (thread_p);
      goto error_exit;
    }

  if (!dblink_auto_commit && result > 0)
    {
      /* the rows this statement changed stay uncommitted on the pooled connection until the local
       * transaction ends, so a later sink failure that rolls this connection back would lose them.
       * A statement that changed nothing leaves nothing to lose, so it must not raise the mark -
       * doing so would refuse the transaction's commit over a rollback that discarded no work. */
      qmgr_dblink_set_conn_dml (thread_p, conn_handle, true);
    }

  if (dblink_auto_commit)
    {
      ret = cci_disconnect (conn_handle, &err_buf);
      if (ret < 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
	  return ER_DBLINK;
	}
    }

  return result;

error_exit:
  if (dblink_auto_commit)
    {
      (void) cci_disconnect (conn_handle, &err_buf);
    }

  return ER_DBLINK;
}


/*
 * dblink_acquire_rewind_conn () - get the connection a cursor rewind scan shares with the other
 *   cursor rewind scans of the transaction that go to the same URL with the same user and password
 *   return: NO_ERROR or an error code
 *   spec(in): the scan's access spec
 *   scan_info(out): conn_handle and shares_rewind_conn are set on success
 *
 * Note: A cursor rewind scan keeps its result across outer rows, so it holds its connection until
 *   the query ends. A connection of its own would hold one remote CAS per scan, and a remote broker
 *   with fewer CASes would make the later scans wait until the login timeout. Autocommit is off on
 *   the shared connection, so running one scan does not close the results of the others.
 */
static int
dblink_acquire_rewind_conn (THREAD_ENTRY * thread_p, ACCESS_SPEC_TYPE * spec, DBLINK_SCAN_INFO * scan_info)
{
  const char *url = spec->s.dblink_node.conn_url;
  const char *user_name = spec->s.dblink_node.conn_user;
  const char *password = spec->s.dblink_node.conn_password;
  int ret, conn_handle;
  T_CCI_ERROR err_buf;

  assert (!scan_info->shares_rewind_conn);

  conn_handle = qmgr_dblink_find_rewind_conn (thread_p, url, user_name, password);
  if (conn_handle < 0)
    {
      ret = dblink_acquire_pooled_conn (thread_p, url, user_name, password, DBLINK_CONN_REWIND, false, "dblink scan",
					&conn_handle);
      if (ret != NO_ERROR)
	{
	  return ret;
	}

      ret = qmgr_dblink_add_rewind_conn (thread_p, conn_handle, url, user_name, password);
      if (ret != NO_ERROR)
	{
	  (void) cci_disconnect (conn_handle, &err_buf);
	  return ret;
	}
    }

  scan_info->conn_handle = conn_handle;
  scan_info->shares_rewind_conn = true;

  return NO_ERROR;
}

/*
 * dblink_release_scan_conn () - give up the connection of a scan on its error path when autocommit
 *   is on
 *   return: void
 *   scan_info(in/out): conn_handle is set to -1
 *
 * Note: A shared connection is disconnected only when this scan held the last reference on it.
 *   The other cursor rewind scans of the query may still be using it.
 */
static void
dblink_release_scan_conn (THREAD_ENTRY * thread_p, DBLINK_SCAN_INFO * scan_info)
{
  T_CCI_ERROR err_buf;
  bool is_last = true;

  if (scan_info->shares_rewind_conn)
    {
      scan_info->shares_rewind_conn = false;
      is_last = qmgr_dblink_release_rewind_conn (thread_p, scan_info->conn_handle);
    }

  if (is_last)
    {
      (void) cci_disconnect (scan_info->conn_handle, &err_buf);
    }
  scan_info->conn_handle = -1;
}

/*
 * dblink_connect_and_prepare () - shared helper: acquire conn_handle, cci_prepare, and populate
 *   col_cnt.
 *   A cursor rewind scan shares its connection (dblink_acquire_rewind_conn) when autocommit is on.
 *   On error every resource acquired here is released.
 *
 * The columns' info stays with CCI. A later cci_execute can free it by preparing again, on a reconnect
 * or when the remote dropped the plan. So only the count is kept here. dblink_plan_columns copies what the rows read.
 */
static int
dblink_connect_and_prepare (THREAD_ENTRY * thread_p, ACCESS_SPEC_TYPE * spec, DBLINK_SCAN_INFO * scan_info)
{
  static bool dblink_auto_commit = prm_get_bool_value (PRM_ID_DBLINK_AUTO_COMMIT);
  int ret;
  T_CCI_ERROR err_buf;
  char *user_name = spec->s.dblink_node.conn_user;
  char *password = spec->s.dblink_node.conn_password;
  char *sql_text = spec->s.dblink_node.conn_sql;
  T_CCI_CUBRID_STMT stmt_type;

  if (dblink_auto_commit && scan_info->cursor_rewind)
    {
      ret = dblink_acquire_rewind_conn (thread_p, spec, scan_info);
    }
  else
    {
      /* acquire a remote connection (honors DBLINK_AUTO_COMMIT; scan = not a 2PC participant) */
      ret = dblink_acquire_pooled_conn (thread_p, spec->s.dblink_node.conn_url, user_name, password,
					dblink_auto_commit ? DBLINK_CONN_AUTOCOMMIT : DBLINK_CONN_POOLED, false,
					"dblink scan", &scan_info->conn_handle);
    }
  if (ret != NO_ERROR)
    {
      return ret;
    }

  {
    dblink_request_scope request (thread_p, scan_info->conn_handle);
    scan_info->stmt_handle = cci_prepare (scan_info->conn_handle, sql_text, 0, &err_buf);
  }
  if (scan_info->stmt_handle < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
      dblink_check_remote_tran_lost (thread_p, scan_info->conn_handle, err_buf.err_code);
      (void) dblink_request_failed (thread_p);
      if (dblink_auto_commit)
	{
	  dblink_release_scan_conn (thread_p, scan_info);
	}
      return ER_DBLINK;
    }

  /* not kept. A later cci_execute can free it. */
  if (cci_get_result_info (scan_info->stmt_handle, &stmt_type, &scan_info->col_cnt) == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "unknown error");
      (void) dblink_request_close_stmt (thread_p, scan_info->conn_handle, scan_info->stmt_handle);
      scan_info->stmt_handle = -1;
      if (dblink_auto_commit)
	{
	  dblink_release_scan_conn (thread_p, scan_info);
	}
      return ER_DBLINK;
    }

  return NO_ERROR;
}

/*
 * dblink_corr_prepare () - one-time connect + cci_prepare for correlated equality push-down.
 *   Per-outer-row bind + cci_execute is handled by dblink_corr_execute ().
 */
int
dblink_corr_prepare (THREAD_ENTRY * thread_p, ACCESS_SPEC_TYPE * spec, DBLINK_SCAN_INFO * scan_info)
{
  if (scan_info->stmt_handle > 0)
    {
      return NO_ERROR;
    }

  scan_info->corr_key_count = spec->s.dblink_node.corr_key_count;
  scan_info->corr_key_regu_list = spec->s.dblink_node.corr_key_regu_list;

  return dblink_connect_and_prepare (thread_p, spec, scan_info);
}

/*
 * dblink_corr_execute () - per outer row: bind corr keys + cci_execute + result metadata.
 *   NULL corr key — skip cci_execute and set corr_skip_result_fetch; dblink_scan_next returns S_END (scalar NULL).
 */
int
dblink_corr_execute (THREAD_ENTRY * thread_p, DBLINK_SCAN_INFO * scan_info, VAL_DESCR * vd)
{
  T_CCI_ERROR err_buf;
  REGU_VARIABLE_LIST r;
  int i, ret;
  DB_VALUE *peek_val;

  assert (scan_info->stmt_handle > 0);

  scan_info->corr_skip_result_fetch = false;

  if (scan_info->corr_key_regu_list == NULL || scan_info->corr_key_count <= 0)
    {
      return NO_ERROR;
    }

  for (r = scan_info->corr_key_regu_list, i = 0; r != NULL; r = r->next, i++)
    {
      ret = fetch_peek_dbval (thread_p, &r->value, vd, NULL, NULL, NULL, &peek_val);
      if (ret != NO_ERROR)
	{
	  return ret;
	}
      if (DB_IS_NULL (peek_val))
	{
	  /* corr key is NULL: skip remote round-trip; corr_skip_result_fetch prevents reading a stale result set. */
	  scan_info->corr_skip_result_fetch = true;
	  return NO_ERROR;
	}
      ret = dblink_bind_dbval_to_param (scan_info->conn_handle, scan_info->stmt_handle, i + 1, peek_val);
      if (ret != NO_ERROR)
	{
	  return ret;
	}
    }

  {
    dblink_request_scope request (thread_p, scan_info->conn_handle);
    ret = cci_execute (scan_info->stmt_handle, 0, 0, &err_buf);
  }
  if (ret < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
      dblink_check_remote_tran_lost (thread_p, scan_info->conn_handle, err_buf.err_code);
      (void) dblink_request_failed (thread_p);
      return ER_DBLINK;
    }
  scan_info->cursor = CCI_CURSOR_FIRST;

  return NO_ERROR;
}

/*
 * dblink_open_scan () - open the scan for dblink
 *   return: int
 *   scan_info(out)      : dblink information
 *   conn_url(in)        : connection URL for dblink
 *   user_name(in)	 : user name for dblink
 *   password(in)	 : password for dblink
 *   sql_text(in)	 : SQL text for dblink
 */
int
dblink_open_scan (THREAD_ENTRY * thread_p, DBLINK_SCAN_INFO * scan_info, struct access_spec_node *spec,
		  VAL_DESCR * vd, DBLINK_HOST_VARS * host_vars)
{
  int ret;
  T_CCI_ERROR err_buf;

  /* Correlated push-down path: dblink_corr_prepare/execute already ran; skip re-prepare/re-execute. */
  if (spec->s.dblink_node.corr_key_count > 0 && scan_info->stmt_handle > 0)
    {
      return NO_ERROR;
    }

  scan_info->corr_key_count = spec->s.dblink_node.corr_key_count;
  scan_info->corr_key_regu_list = spec->s.dblink_node.corr_key_regu_list;

  /* A non-reuse open must arrive without an active stmt_handle.
   * CCI handles are positive integers; 0 = zero-initialized (never opened), -1 = sentinel
   * set by dblink_close_scan after successful close.  Both mean "no active statement".
   * conn_handle is intentionally excluded: when dblink_auto_commit=false the connection is
   * pool-managed (qmgr_dblink_*) and conn_handle legitimately remains >= 0 after close. */
  assert (scan_info->cursor_rewind || scan_info->stmt_handle <= 0);

  /* correlated reuse mode: CCI connection/stmt already open; reposition remote cursor to first row.
   * Check > 0: CCI handles are positive integers; 0 is the uninitialized/zero-init value. */
  if (scan_info->cursor_rewind && scan_info->conn_handle > 0 && scan_info->stmt_handle > 0)
    {
      {
	dblink_request_scope request (thread_p, scan_info->conn_handle);
	ret = cci_cursor (scan_info->stmt_handle, 1, CCI_CURSOR_FIRST, &err_buf);
      }
      /* Success (CCI_ER_NO_ERROR) or 0-row remote result (CCI_ER_NO_MORE_DATA, expected). */
      if (ret == CCI_ER_NO_ERROR || ret == CCI_ER_NO_MORE_DATA)
	{
	  scan_info->cursor = CCI_CURSOR_FIRST;
	  return NO_ERROR;
	}
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
      dblink_check_remote_tran_lost (thread_p, scan_info->conn_handle, err_buf.err_code);
      (void) dblink_request_failed (thread_p);
      return ER_DBLINK;
    }

  if (dblink_connect_and_prepare (thread_p, spec, scan_info) != NO_ERROR)
    {
      return ER_DBLINK;
    }

  if (host_vars->count > 0)
    {
      if ((ret = dblink_bind_param (scan_info->conn_handle, scan_info->stmt_handle, vd, host_vars)) < 0)
	{
	  return ER_DBLINK;
	}
    }

  {
    dblink_request_scope request (thread_p, scan_info->conn_handle);
    ret = cci_execute (scan_info->stmt_handle, 0, 0, &err_buf);
  }
  if (ret < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
      dblink_check_remote_tran_lost (thread_p, scan_info->conn_handle, err_buf.err_code);
      (void) dblink_request_failed (thread_p);
      return ER_DBLINK;
    }
  scan_info->cursor = CCI_CURSOR_FIRST;

  return NO_ERROR;
}

/* CBRD-27583: a remote column's conversion into its declared column, decided once at the scan's open */
typedef struct dblink_column_plan DBLINK_COLUMN_PLAN;
struct dblink_column_plan
{
  T_CCI_U_TYPE utype;		/* the column's basic driver type (dblink_get_basic_utype) */
  int precision;		/* the column's precision, as the driver gave it */
  int charset;			/* the column's codeset at the remote, as the driver gave it */
  DB_TYPE src_type;		/* the type of the value the row builds from the driver's (DB_TYPE_NULL: none) */
  TP_DOMAIN *domain;		/* the declared column's domain */
  TP_VALUE_CONVERTER conv;	/* src_type into domain (ASSIGN); NULL: nothing to convert */
};

/*
 * dblink_value_type () - the type of the value dblink_scan_next builds for a column of a driver type
 *   return: the type; DB_TYPE_NULL for a NULL column or a type the row refuses (ER_DBLINK_UNSUPPORTED_TYPE)
 *   utype(in): the column's basic driver type (dblink_get_basic_utype)
 */
static DB_TYPE
dblink_value_type (T_CCI_U_TYPE utype)
{
  switch (utype)
    {
    case CCI_U_TYPE_SHORT:
      return DB_TYPE_SHORT;
    case CCI_U_TYPE_INT:
      return DB_TYPE_INTEGER;
    case CCI_U_TYPE_BIGINT:
      return DB_TYPE_BIGINT;
    case CCI_U_TYPE_FLOAT:
      return DB_TYPE_FLOAT;
    case CCI_U_TYPE_DOUBLE:
      return DB_TYPE_DOUBLE;
    case CCI_U_TYPE_MONETARY:
      return DB_TYPE_MONETARY;
    case CCI_U_TYPE_NUMERIC:
      return DB_TYPE_NUMERIC;
    case CCI_U_TYPE_STRING:
      return DB_TYPE_VARCHAR;
    case CCI_U_TYPE_CHAR:
      return DB_TYPE_CHAR;
    case CCI_U_TYPE_JSON:
      return DB_TYPE_JSON;
    case CCI_U_TYPE_BIT:
      return DB_TYPE_BIT;
    case CCI_U_TYPE_VARBIT:
      return DB_TYPE_VARBIT;
    case CCI_U_TYPE_DATE:
      return DB_TYPE_DATE;
    case CCI_U_TYPE_TIME:
      return DB_TYPE_TIME;
    case CCI_U_TYPE_TIMESTAMP:
      return DB_TYPE_TIMESTAMP;
    case CCI_U_TYPE_DATETIME:
      return DB_TYPE_DATETIME;
    case CCI_U_TYPE_TIMESTAMPTZ:
      return DB_TYPE_TIMESTAMPTZ;
    case CCI_U_TYPE_DATETIMETZ:
      return DB_TYPE_DATETIMETZ;
    case CCI_U_TYPE_TIMESTAMPLTZ:
      return DB_TYPE_TIMESTAMPLTZ;
    case CCI_U_TYPE_DATETIMELTZ:
      return DB_TYPE_DATETIMELTZ;
    default:
      return DB_TYPE_NULL;
    }
}

/*
 * dblink_plan_columns () - CBRD-27583: each column's conversion of the remote value into the declared column,
 *   from the column's driver type (read from CCI here) and the output value's domain, which the rows
 *   read every time before: the rows convert with it and look nothing up
 *   The rows read the column's driver type, precision and charset from the plan too, not from CCI's info.
 *   CCI can free that info at a cci_execute that prepares again, so it is read here and copied.
 *   return: NO_ERROR or an error code
 *   scan_info(in/out): an opened scan's; planned already (a cursor rewind or a correlated reopen) is kept
 *   val_list(in): the scan's output values; a count other than the columns' is the row's error, so no plan
 */
int
dblink_plan_columns (DBLINK_SCAN_INFO * scan_info, val_list_node * val_list)
{
  T_CCI_CUBRID_STMT stmt_type;
  T_CCI_COL_INFO *col_info;
  QPROC_DB_VALUE_LIST valptrp;
  int col_no, error;

  if (scan_info->col_plan != NULL || val_list == NULL || val_list->val_cnt != scan_info->col_cnt)
    {
      return NO_ERROR;
    }

  /* read here, not at the prepare. The first cci_execute may have freed that one. */
  col_info = cci_get_result_info (scan_info->stmt_handle, &stmt_type, &scan_info->col_cnt);
  if (col_info == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "unknown error");
      return ER_DBLINK;
    }
  if (val_list->val_cnt != scan_info->col_cnt)
    {
      return NO_ERROR;
    }

  /* malloc, not the private heap: the plan lives as long as the statement, which the XASL clear may close */
  scan_info->col_plan = (DBLINK_COLUMN_PLAN *) malloc (sizeof (DBLINK_COLUMN_PLAN) * scan_info->col_cnt);
  if (scan_info->col_plan == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      sizeof (DBLINK_COLUMN_PLAN) * scan_info->col_cnt);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  for (valptrp = val_list->valp, col_no = 0; col_no < scan_info->col_cnt; col_no++, valptrp = valptrp->next)
    {
      DBLINK_COLUMN_PLAN *plan = &scan_info->col_plan[col_no];
      const DB_TYPE declared = (DB_TYPE) db_value_domain_type (valptrp->val);

      plan->utype = dblink_get_basic_utype (CCI_GET_RESULT_INFO_TYPE (col_info, col_no + 1));
      plan->precision = col_info[col_no].precision;
      plan->charset = col_info[col_no].charset;
      plan->src_type = dblink_value_type (plan->utype);
      /* the declared column: the output value's type, precision, scale and collation, as the rows read them */
      plan->domain =
	tp_domain_resolve (declared, NULL, db_value_precision (valptrp->val), db_value_scale (valptrp->val), NULL,
			   TP_IS_CHAR_TYPE (declared) ? db_get_string_collation (valptrp->val) : 0);
      if (plan->domain == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
      plan->conv = plan->src_type == DB_TYPE_NULL ? NULL
	: tp_value_find_converter (plan->src_type, plan->domain, DOMAIN_CONVERT_ASSIGN);
    }

  return NO_ERROR;
}

/*
 * dblink_close_scan () -
 *   return: int
 *   thread_p(in)        : releases a shared connection on the transaction's cursor rewind list
 *   scan_info(in)       : information for dblink
 *   is_final(in)        : true  = final teardown (XASL clear path); always close CCI handles.
 *                         false = per-iteration close; skip if cursor_rewind is set so that
 *                                 the next outer row can rewind the CCI cursor without re-executing.
 *
 * Note: stmt_handle and conn_handle are set to -1 after successful close so that repeated calls
 * (e.g. via scan_close_scan after an explicit is_final=true call) are safe no-ops.
 */
int
dblink_close_scan (THREAD_ENTRY * thread_p, DBLINK_SCAN_INFO * scan_info, bool is_final)
{
  int error;
  T_CCI_ERROR err_buf;

  static bool dblink_auto_commit = prm_get_bool_value (PRM_ID_DBLINK_AUTO_COMMIT);

  /*  note: return NO_ERROR even though the connection or stmt handle is not valid */

  /* correlated reuse mode: keep CCI resources open for the next outer-row cursor rewind.
   * On is_final=true (called from qexec_clear_xasl spec-list walk) clear the flag and
   * fall through to the real teardown below. */
  if (scan_info->cursor_rewind)
    {
      if (!is_final)
	{
	  return NO_ERROR;
	}
      scan_info->cursor_rewind = false;
    }

  /* Keep CCI stmt/conn across outer-row iterations (per-row execute is in dblink_corr_execute). */
  if (!is_final && scan_info->corr_key_count > 0)
    {
      return NO_ERROR;
    }

  /* the columns' plan goes with the statement: closed below (whether that fails or not) or already gone */
  free_and_init (scan_info->col_plan);

  /* sentinel: already closed (set below on success) */
  if (scan_info->stmt_handle <= 0)
    {
      /* a shared connection is held only together with a prepared statement */
      assert (!scan_info->shares_rewind_conn);
      return NO_ERROR;
    }

  if ((error = dblink_request_close_stmt (NULL, scan_info->conn_handle, scan_info->stmt_handle)) < 0)
    {
      cci_get_err_msg (error, err_buf.err_msg, sizeof (err_buf.err_msg));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
      scan_info->stmt_handle = -1;
      if (dblink_auto_commit)
	{
	  dblink_release_scan_conn (thread_p, scan_info);
	}
      return S_ERROR;
    }
  scan_info->stmt_handle = -1;

  if (scan_info->shares_rewind_conn)
    {
      /* the other cursor rewind scans of the query may still be using the connection */
      scan_info->shares_rewind_conn = false;
      if (!qmgr_dblink_release_rewind_conn (thread_p, scan_info->conn_handle))
	{
	  scan_info->conn_handle = -1;
	  return NO_ERROR;
	}
    }

  if (scan_info->conn_handle >= 0 && dblink_auto_commit)
    {
      if ((error = cci_disconnect (scan_info->conn_handle, &err_buf)) < 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
	  scan_info->conn_handle = -1;
	  return S_ERROR;
	}
      scan_info->conn_handle = -1;
    }

  return NO_ERROR;
}

/*
 * dblink_scan_next () - get next tuple for dblink
 *   return: SCAN_CODE
 *   scan_info(in)      : information for dblink
 *   val_list(in)       : value list for derived dblink table
 */
SCAN_CODE
dblink_scan_next (DBLINK_SCAN_INFO * scan_info, val_list_node * val_list)
{
  T_CCI_ERROR err_buf;
  int col_no, col_cnt, ind, error = NO_ERROR;
  T_CCI_U_TYPE utype;
  T_CCI_BIT bit_val;		/* for bit or varbit type */
  T_CCI_DATE date_time;		/* for date or time type */
  T_CCI_DATE_TZ date_time_tz;	/* for date or time with zone */
  void *value;			/* for any other type */
  DB_VALUE cci_value = { };	/* from cci interface */
  QPROC_DB_VALUE_LIST valptrp;
  const DBLINK_COLUMN_PLAN *plan;

  int codeset;

  col_cnt = scan_info->col_cnt;

  assert (scan_info->stmt_handle >= 0);

  if (scan_info->corr_key_count > 0 && scan_info->corr_skip_result_fetch)
    {
      return S_END;
    }

  {
    /* the driver asks the remote for the next rows once those it holds are read */
    dblink_request_scope request (NULL, scan_info->conn_handle);

    error = cci_cursor (scan_info->stmt_handle, 1, (T_CCI_CURSOR_POS) scan_info->cursor, &err_buf);
    if (error == CCI_ER_NO_MORE_DATA)
      {
	return S_END;
      }
    if (error >= 0)
      {
	/* for next scan, set cursor posioning */
	scan_info->cursor = CCI_CURSOR_CURRENT;
	error = cci_fetch (scan_info->stmt_handle, &err_buf);
      }
  }
  if (error < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
      dblink_check_remote_tran_lost (NULL, scan_info->conn_handle, err_buf.err_code);
      (void) dblink_request_failed (NULL);
      goto close_exit;
    }

  assert (val_list->valp);

  if (val_list->val_cnt != col_cnt)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK_INVALID_COLUMNS_SPECIFIED, 0);
      goto close_exit;
    }

  /* CBRD-27583: the columns' plan made at the open (dblink_plan_columns) */
  assert (scan_info->col_plan != NULL);

  for (valptrp = val_list->valp, col_no = 1; col_no <= col_cnt; col_no++, valptrp = valptrp->next)
    {
      DB_DATA cci_data;
      int prec;

      plan = &scan_info->col_plan[col_no - 1];
      prec = plan->precision;

      pr_clear_value (valptrp->val);

      valptrp->val->domain.general_info.is_null = 0;
      utype = plan->utype;
      value = &cci_data;

      codeset = plan->charset;

      switch (utype)
	{
	case CCI_U_TYPE_NULL:
	  ind = -1;
	  break;
	case CCI_U_TYPE_BIGINT:
	case CCI_U_TYPE_INT:
	case CCI_U_TYPE_SHORT:
	case CCI_U_TYPE_FLOAT:
	case CCI_U_TYPE_DOUBLE:
	case CCI_U_TYPE_MONETARY:
	  if ((error = cci_get_data (scan_info->stmt_handle, col_no, dblink_utype_to_a_type (utype), value, &ind)) < 0)
	    {
	      goto error_exit;
	    }
	  NULL_CHECK (ind);
	  (void) dblink_make_cci_value (&cci_value, utype, value, prec, ind, codeset);
	  break;

	case CCI_U_TYPE_NUMERIC:
	  if ((error = cci_get_data (scan_info->stmt_handle, col_no, dblink_utype_to_a_type (utype), &value, &ind)) < 0)
	    {
	      goto error_exit;
	    }
	  NULL_CHECK (ind);
	  error = numeric_coerce_string_to_num ((char *) value, ind, (INTL_CODESET) codeset, &cci_value);
	  break;

	case CCI_U_TYPE_STRING:
	case CCI_U_TYPE_CHAR:
	case CCI_U_TYPE_JSON:
	  if ((error = cci_get_data (scan_info->stmt_handle, col_no, dblink_utype_to_a_type (utype), &value, &ind)) < 0)
	    {
	      goto error_exit;
	    }
	  NULL_CHECK (ind);
	  if (utype == CCI_U_TYPE_JSON)
	    {
	      JSON_DOC *json_doc = NULL;

	      error = db_json_get_json_from_str ((char *) value, json_doc, ind);
	      if (error != NO_ERROR)
		{
		  goto close_exit;
		}

	      (void) db_make_json (&cci_value, json_doc, true);
	    }
	  else
	    {
	      (void) dblink_make_cci_value (&cci_value, utype, value, prec, ind, codeset);
	    }
	  break;

	case CCI_U_TYPE_BIT:
	case CCI_U_TYPE_VARBIT:
	  if ((error =
	       cci_get_data (scan_info->stmt_handle, col_no, dblink_utype_to_a_type (utype), &bit_val, &ind)) < 0)
	    {
	      goto error_exit;
	    }
	  NULL_CHECK (ind);
	  if (utype == CCI_U_TYPE_BIT)
	    {
	      /* bit_val.size * 8 : bit length for the value */
	      (void) db_make_bit (&cci_value, prec, bit_val.buf, bit_val.size * 8);
	    }
	  else
	    {
	      /* bit_val.size * 8 : bit length for the value */
	      (void) db_make_varbit (&cci_value, prec, bit_val.buf, bit_val.size * 8);
	    }
	  break;

	case CCI_U_TYPE_DATE:
	case CCI_U_TYPE_TIME:
	case CCI_U_TYPE_TIMESTAMP:
	case CCI_U_TYPE_DATETIME:
	  if ((error =
	       cci_get_data (scan_info->stmt_handle, col_no, dblink_utype_to_a_type (utype), &date_time, &ind)) < 0)
	    {
	      goto error_exit;
	    }
	  NULL_CHECK (ind);
	  error = dblink_make_date_time (utype, &cci_value, &date_time);
	  break;

	case CCI_U_TYPE_DATETIMETZ:
	case CCI_U_TYPE_DATETIMELTZ:
	case CCI_U_TYPE_TIMESTAMPTZ:
	case CCI_U_TYPE_TIMESTAMPLTZ:
	  if ((error =
	       cci_get_data (scan_info->stmt_handle, col_no, dblink_utype_to_a_type (utype), &date_time_tz, &ind)) < 0)
	    {
	      goto error_exit;
	    }
	  NULL_CHECK (ind);
	  error = dblink_make_date_time_tz (utype, &cci_value, &date_time_tz);
	  break;
	default:
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK_UNSUPPORTED_TYPE, 1, print_utype_to_string (utype));
	  goto close_exit;
	}

      if (error < 0)
	{
	  break;
	}

      /* a NULL the row built (an empty string under oracle_style_empty_string) keeps the declared type like ind -1 */
      if (ind == -1 || DB_IS_NULL (&cci_value))
	{
	  valptrp->val->domain.general_info.is_null = 1;
	}
      else
	{
	  /* DBLINK CODESET CONVERSION (remote -> local):
	   * cci_value holds the value in the REMOTE codeset (it was built with
	   * the plan's charset above). The cast below coerces it into the output
	   * slot's domain, which carries the LOCAL DB codeset -- so the run-time
	   * value's codeset is CHANGED here from remote to local.
	   * INVARIANT: the parse-tree column type (pt_dblink_table_fill_attr_def in
	   * name_resolution.c) must be declared with this SAME local codeset/collation,
	   * or compile-time type/collation checks diverge from this run-time value. */
	  TP_DOMAIN_STATUS status;

	  /* CBRD-27583: the column's conversion planned at the open (dblink_plan_columns) */
	  status = tp_value_cast_with_converter (&cci_value, valptrp->val, plan->domain, false, plan->src_type,
						 plan->conv);
	  if (status != DOMAIN_COMPATIBLE)
	    {
	      (void) tp_domain_status_er_set (status, ARG_FILE_LINE, &cci_value, plan->domain);
	      /* the output keeps the declared column: the next open plans from it (dblink_plan_columns) */
	      db_value_domain_init (valptrp->val, TP_DOMAIN_TYPE (plan->domain), plan->domain->precision,
				    plan->domain->scale);
	      if (TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (plan->domain)))
		{
		  db_string_put_cs_and_collation (valptrp->val, plan->domain->codeset, plan->domain->collation_id);
		}
	      db_value_put_null (valptrp->val);
	      goto close_exit;
	    }
	}

      if (cci_value.need_clear)
	{
	  pr_clear_value (&cci_value);
	}

    }

  if (error != NO_ERROR)
    {
      goto close_exit;
    }

  return S_SUCCESS;

error_exit:
  cci_get_err_msg (error, err_buf.err_msg, sizeof (err_buf.err_msg));
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);

close_exit:
  if (cci_value.need_clear)
    {
      pr_clear_value (&cci_value);
    }

  return S_ERROR;
}

/*
 * dblink_scan_reset () - reset the cursor
 *   return: SCAN_CODE
 *   scan_info(in)      : information for dblink
 */
SCAN_CODE
dblink_scan_reset (DBLINK_SCAN_INFO * scan_info)
{
  assert (scan_info->conn_handle >= 0 && scan_info->stmt_handle >= 0);

  if (!(scan_info->corr_key_count > 0 && scan_info->corr_skip_result_fetch))
    {
      scan_info->cursor = CCI_CURSOR_FIRST;
    }

  return S_SUCCESS;
}

/*
 * dblink_dml_build_insert_sql () - Build "INSERT INTO <table> [(c1, c2, ...)] VALUES (?, ?, ...)",
 *   optionally followed by "ON DUPLICATE KEY UPDATE c = <value>, ...". A value is printed text, or "?" when
 *   the caller binds it after the INSERT values. A REPLACE is the same statement under a different prefix --
 *   the column list, the placeholders and the values the caller binds are what an INSERT sends -- and never
 *   carries the clause: the grammar makes the two exclusive.
 *   return: NO_ERROR on success (sql_out set to a db_private_alloc'd string, caller frees with
 *           db_private_free), error code on failure.
 *   thread_p(in)   : thread entry
 *   table_name(in) : remote table name
 *   attr_names(in) : explicit column names (NULL for positional INSERT)
 *   num_attrs(in)  : length of attr_names (0 when positional)
 *   num_bind(in)   : number of ? placeholders in VALUES (= INSERT column count)
 *   do_replace(in) : true to head the statement with REPLACE INTO instead of INSERT INTO
 *   odku(in)       : ON DUPLICATE KEY UPDATE assignments; NULL or a zero count means no clause
 *   sql_out(out)   : set to the built SQL text on success
 */
static int
dblink_dml_build_insert_sql (THREAD_ENTRY * thread_p, const char *table_name, char **attr_names, int num_attrs,
			     int num_bind, bool do_replace, const DBLINK_ODKU_ASSIGNS * odku, char **sql_out)
{
  int i, remaining;
  char *sql = NULL;
  size_t sql_len, table_name_len;
  int *attr_name_lens = NULL;
  char *p;
  const char *errctx = do_replace ? "remote REPLACE SELECT" : "remote INSERT SELECT";
  char errmsg[128];
  int num_odku = (odku != NULL) ? odku->num_assigns : 0;

  *sql_out = NULL;

  /* guard: must have at least one column to insert */
  if (num_bind <= 0)
    {
      snprintf (errmsg, sizeof (errmsg), "%s: no columns to insert", errctx);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);
      return ER_DBLINK;
    }

  /* guard: attr_names must be valid if num_attrs > 0 */
  if (num_attrs > 0 && attr_names == NULL)
    {
      snprintf (errmsg, sizeof (errmsg), "%s: attr_names is NULL", errctx);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);
      return ER_DBLINK;
    }

  /* guard: a negative count would drop the clause and send a plain INSERT instead of failing */
  if (odku != NULL && odku->num_assigns < 0)
    {
      snprintf (errmsg, sizeof (errmsg), "%s: odku assignment count is negative", errctx);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);
      return ER_DBLINK;
    }

  if (num_odku > 0)
    {
      /* guard: the grammar admits either REPLACE or the clause, never both -- carrying both means the
       * plan was built wrong */
      if (do_replace)
	{
	  snprintf (errmsg, sizeof (errmsg), "%s: REPLACE cannot carry odku assignments", errctx);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);
	  return ER_DBLINK;
	}

      /* guard: a column with no name would go out as " = 'x'", and an empty value as "c = ". Either is a
       * different statement, not an error. A NULL exprs[i] is a bound value and goes out as "?". */
      if (odku->cols == NULL || odku->exprs == NULL)
	{
	  snprintf (errmsg, sizeof (errmsg), "%s: odku assignment array is NULL", errctx);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);
	  return ER_DBLINK;
	}
      for (i = 0; i < num_odku; i++)
	{
	  if (odku->cols[i] == NULL || odku->cols[i][0] == '\0')
	    {
	      snprintf (errmsg, sizeof (errmsg), "%s: odku assignment %d has no column name", errctx, i);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);
	      return ER_DBLINK;
	    }
	  if (odku->exprs[i] != NULL && odku->exprs[i][0] == '\0')
	    {
	      snprintf (errmsg, sizeof (errmsg), "%s: odku assignment %d has an empty value", errctx, i);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);
	      return ER_DBLINK;
	    }
	}
    }

  table_name_len = strlen (table_name);
  sql_len = table_name_len + DBLINK_INSERT_SQL_HDR_OVERHEAD;
  if (num_attrs > 0)
    {
      attr_name_lens = (int *) db_private_alloc (thread_p, (size_t) num_attrs * sizeof (int));
      if (attr_name_lens == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) num_attrs * sizeof (int));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      for (i = 0; i < num_attrs; i++)
	{
	  attr_name_lens[i] = (int) strlen (attr_names[i]);
	  sql_len += (size_t) attr_name_lens[i] + DBLINK_INSERT_SQL_PER_COLUMN;
	}
    }
  sql_len += (size_t) num_bind *DBLINK_INSERT_SQL_PER_PLACEHOLDER + DBLINK_INSERT_SQL_VALUES_OVERHEAD;
  if (num_odku > 0)
    {
      sql_len += DBLINK_INSERT_SQL_ODKU_OVERHEAD;
      for (i = 0; i < num_odku; i++)
	{
	  sql_len += strlen (odku->cols[i]) + (odku->exprs[i] != NULL ? strlen (odku->exprs[i]) : 1)
	    + DBLINK_INSERT_SQL_PER_ASSIGN;
	}
    }

  sql = (char *) db_private_alloc (thread_p, sql_len);
  if (sql == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sql_len);
      if (attr_name_lens != NULL)
	{
	  db_private_free_and_init (thread_p, attr_name_lens);
	}
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  p = sql;
  remaining = (int) sql_len;

  /* Bounds-checked buffer append: memcpy for known-length strings, direct byte-store for single
   * chars. Every length here is already known (literal sizeof, table_name_len, attr_name_lens[]
   * computed above, or a strlen of the caller's assignment text). Each write is checked against
   * `remaining` before copying, so a length mismatch (never expected: sql_len is an over-allocated
   * upper bound; see DBLINK_INSERT_SQL_* estimates) fails safely via sql_build_error instead of
   * overrunning the buffer. */
// *INDENT-OFF*
#define DBLINK_INSERT_SQL_APPEND_N(src, len) \
  do \
    { \
      size_t _len = (size_t) (len); \
      if (_len >= (size_t) remaining) \
        { \
          goto sql_build_error; \
        } \
      memcpy (p, (src), _len); \
      p += _len; \
      remaining -= (int) _len; \
    } \
  while (0)
#define DBLINK_INSERT_SQL_APPEND_LIT(lit) DBLINK_INSERT_SQL_APPEND_N (lit, sizeof (lit) - 1)
#define DBLINK_INSERT_SQL_APPEND_CHAR(c) \
  do \
    { \
      if (remaining <= 1) \
        { \
          goto sql_build_error; \
        } \
      *p++ = (c); \
      remaining--; \
    } \
  while (0)
// *INDENT-ON*

  /* The leading comment is not a label: a CUBRID gateway reads the word after DBLINK and maps it to a
   * statement type (get_stmt_type ()), refusing the statement when the word is not one it knows. That
   * vocabulary has no REPLACE -- CUBRID parses a REPLACE into the same node an INSERT gets -- so both
   * kinds carry INSERT here and the statement itself says which one it is. */
  DBLINK_INSERT_SQL_APPEND_LIT ("/* DBLINK INSERT */ ");
  if (do_replace)
    {
      DBLINK_INSERT_SQL_APPEND_LIT ("REPLACE INTO ");
    }
  else
    {
      DBLINK_INSERT_SQL_APPEND_LIT ("INSERT INTO ");
    }
  DBLINK_INSERT_SQL_APPEND_N (table_name, table_name_len);

  if (num_attrs > 0)
    {
      DBLINK_INSERT_SQL_APPEND_CHAR (' ');
      DBLINK_INSERT_SQL_APPEND_CHAR ('(');
      for (i = 0; i < num_attrs; i++)
	{
	  DBLINK_INSERT_SQL_APPEND_N (attr_names[i], attr_name_lens[i]);
	  if (i < num_attrs - 1)
	    {
	      DBLINK_INSERT_SQL_APPEND_LIT (", ");
	    }
	}
      DBLINK_INSERT_SQL_APPEND_CHAR (')');
      db_private_free_and_init (thread_p, attr_name_lens);
    }

  DBLINK_INSERT_SQL_APPEND_LIT (" VALUES (");
  for (i = 0; i < num_bind; i++)
    {
      DBLINK_INSERT_SQL_APPEND_CHAR ('?');
      if (i < num_bind - 1)
	{
	  DBLINK_INSERT_SQL_APPEND_LIT (", ");
	}
    }
  DBLINK_INSERT_SQL_APPEND_CHAR (')');

  /* A constant goes out as text. A value from the source row is a placeholder, bound after the INSERT values. */
  if (num_odku > 0)
    {
      DBLINK_INSERT_SQL_APPEND_LIT (" ON DUPLICATE KEY UPDATE ");
      for (i = 0; i < num_odku; i++)
	{
	  DBLINK_INSERT_SQL_APPEND_N (odku->cols[i], strlen (odku->cols[i]));
	  DBLINK_INSERT_SQL_APPEND_LIT (" = ");
	  if (odku->exprs[i] != NULL)
	    {
	      DBLINK_INSERT_SQL_APPEND_N (odku->exprs[i], strlen (odku->exprs[i]));
	    }
	  else
	    {
	      DBLINK_INSERT_SQL_APPEND_CHAR ('?');
	    }
	  if (i < num_odku - 1)
	    {
	      DBLINK_INSERT_SQL_APPEND_LIT (", ");
	    }
	}
    }

  if (remaining <= 0)
    {
      goto sql_build_error;
    }
  *p = '\0';

#undef DBLINK_INSERT_SQL_APPEND_N
#undef DBLINK_INSERT_SQL_APPEND_LIT
#undef DBLINK_INSERT_SQL_APPEND_CHAR

  *sql_out = sql;
  return NO_ERROR;

sql_build_error:
  snprintf (errmsg, sizeof (errmsg), "%s: SQL assembly truncated", errctx);
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);
  if (attr_name_lens != NULL)
    {
      db_private_free_and_init (thread_p, attr_name_lens);
    }
  db_private_free (thread_p, sql);
  return ER_DBLINK;
}

/*
 * dblink_dml_key_bind_expr () - The text the WHERE key's placeholder goes out as: a bare "?", or the
 *   placeholder wrapped in a CAST that restores the source type.
 *   return: NO_ERROR, or ER_DBLINK when the cast text does not fit buf
 *   errctx(in)    : statement name the message starts with ("remote DELETE")
 *   cast_type(in) : type name from the plan, or NULL for the bare placeholder
 *   buf(out)      : caller-provided buffer for the text
 *   buflen(in)    : size of buf
 */
static int
dblink_dml_key_bind_expr (const char *errctx, const char *cast_type, char *buf, size_t buflen)
{
  char errmsg[96];
  int ret;

  if (cast_type == NULL || cast_type[0] == '\0')
    {
      ret = snprintf (buf, buflen, "?");
    }
  else
    {
      ret = snprintf (buf, buflen, "CAST(? AS %s)", cast_type);
    }

  if (ret < 0 || (size_t) ret >= buflen)
    {
      snprintf (errmsg, sizeof (errmsg), "%s: cast type name too long", errctx);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);
      return ER_DBLINK;
    }

  return NO_ERROR;
}

/*
 * dblink_dml_build_delete_sql () - Build "DELETE FROM <table> WHERE <key_col> <op> <placeholder>" (one
 *   placeholder, bare "?" or wrapped in a CAST -- see cast_type).
 *   return: NO_ERROR on success (sql_out set to a db_private_alloc'd string, caller frees with
 *           db_private_free), error code on failure.
 *   thread_p(in)   : thread entry
 *   table_name(in) : remote table name
 *   key_col(in)    : remote WHERE column (left-hand side, e.g. rc1)
 *   op(in)         : comparison operator SQL text ("=", "<>", "<", ">", "<=", ">=")
 *   cast_type(in)  : CUBRID type name to restore on the pushed value ("... <op> CAST(? AS <cast_type>)"), or
 *                    NULL to push the bare placeholder. Decided when the plan is built.
 *   using_index(in): the statement's USING INDEX clause as written, NULL when there is none
 *   sql_out(out)   : set to the built SQL text on success
 *
 * TODO: key_col is appended unquoted, matching the parser-side
 *       push-down paths (pt_copypush_terms, and mq_dblink_append_corr_pred_sql -- see the TODO there).  A
 *       reserved-word or space-bearing column therefore fails the remote prepare instead of deleting the
 *       wrong rows.  One thing differs here: this text is assembled at execution time, where
 *       cci_get_dbms_type() identifies the remote, so vendor-aware quoting is feasible in this path even
 *       though it is not at XASL generation.  Deferred until the quoting semantics are settled per vendor
 *       (quoting makes identifiers case-sensitive on Oracle, and MySQL's default quote is the backtick).
 */
static int
dblink_dml_build_delete_sql (THREAD_ENTRY * thread_p, const char *table_name, const char *key_col, const char *op,
			     const char *cast_type, const char *using_index, char **sql_out)
{
  int ret, remaining;
  char *sql;
  size_t sql_len;
  char bind_expr[64];

  *sql_out = NULL;

  /* the clause already carries its leading space, or is empty when the statement has no hint */
  if (using_index == NULL)
    {
      using_index = "";
    }

  if (key_col == NULL || key_col[0] == '\0' || op == NULL || op[0] == '\0')
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "remote DELETE: key_col/op is NULL or empty");
      return ER_DBLINK;
    }

  ret = dblink_dml_key_bind_expr ("remote DELETE", cast_type, bind_expr, sizeof (bind_expr));
  if (ret != NO_ERROR)
    {
      return ret;
    }

  sql_len = strlen (table_name) + strlen (key_col) + strlen (op) + strlen (bind_expr) + strlen (using_index) + 64;
  sql = (char *) db_private_alloc (thread_p, sql_len);
  if (sql == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sql_len);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  remaining = (int) sql_len;
  ret = snprintf (sql, remaining, "/* DBLINK DELETE */ DELETE FROM %s WHERE %s %s %s%s", table_name, key_col, op,
		  bind_expr, using_index);
  if (ret < 0 || ret >= remaining)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "remote DELETE: SQL assembly truncated");
      db_private_free (thread_p, sql);
      return ER_DBLINK;
    }

  *sql_out = sql;
  return NO_ERROR;
}

/*
 * dblink_dml_build_update_sql () - Build "UPDATE <table> SET <set_text>" plus
 *   " WHERE <key_col> <op> <placeholder>" when the statement has a WHERE (bare "?" or wrapped in a CAST --
 *   see cast_type). set_text already carries one placeholder per bound SET value, so the statement's
 *   placeholders read SET first and then the key -- the order the caller binds in.
 *   return: NO_ERROR on success, error code on failure
 *   thread_p(in)   : thread entry
 *   table_name(in) : remote table name
 *   set_text(in)   : SET clause built at XASL generation ("c1 = ?, c2 = c2 + 1")
 *   key_col(in)    : remote WHERE column, NULL when the statement updates every remote row
 *   op(in)         : comparison operator SQL text, NULL together with key_col
 *   cast_type(in)  : as for the DELETE builder, applied to the WHERE key's placeholder only
 *   using_index(in): the statement's USING INDEX clause as written, NULL when there is none
 *   sql_out(out)   : set to the built SQL text on success
 *
 * The identifiers are appended unquoted, as the DELETE builder appends its key column; see the TODO there.
 */
static int
dblink_dml_build_update_sql (THREAD_ENTRY * thread_p, const char *table_name, const char *set_text,
			     const char *key_col, const char *op, const char *cast_type, const char *using_index,
			     char **sql_out)
{
  int ret, remaining;
  char *sql;
  size_t sql_len;
  bool has_where;
  char bind_expr[64] = "";

  *sql_out = NULL;

  /* the clause already carries its leading space, or is empty when the statement has no hint */
  if (using_index == NULL)
    {
      using_index = "";
    }

  if (set_text == NULL || set_text[0] == '\0')
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "remote UPDATE: SET text is NULL or empty");
      return ER_DBLINK;
    }

  /* key_col and op arrive together: the statement either sends a WHERE or updates every remote row */
  has_where = (key_col != NULL && key_col[0] != '\0');
  if (has_where != (op != NULL && op[0] != '\0'))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "remote UPDATE: key_col and op disagree");
      return ER_DBLINK;
    }

  if (has_where)
    {
      ret = dblink_dml_key_bind_expr ("remote UPDATE", cast_type, bind_expr, sizeof (bind_expr));
      if (ret != NO_ERROR)
	{
	  return ret;
	}
    }

  sql_len = (strlen (table_name) + strlen (set_text)
	     + (has_where ? strlen (key_col) + strlen (op) + strlen (bind_expr) : 0) + strlen (using_index) + 64);
  sql = (char *) db_private_alloc (thread_p, sql_len);
  if (sql == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sql_len);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  remaining = (int) sql_len;
  if (has_where)
    {
      ret = snprintf (sql, remaining, "/* DBLINK UPDATE */ UPDATE %s SET %s WHERE %s %s %s%s", table_name,
		      set_text, key_col, op, bind_expr, using_index);
    }
  else
    {
      ret = snprintf (sql, remaining, "/* DBLINK UPDATE */ UPDATE %s SET %s%s", table_name, set_text, using_index);
    }
  if (ret < 0 || ret >= remaining)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "remote UPDATE: SQL assembly truncated");
      db_private_free (thread_p, sql);
      return ER_DBLINK;
    }

  *sql_out = sql;
  return NO_ERROR;
}

/*
 * dblink_dml_forget_conn () - Let go of the connection of a sink statement that sent nothing.
 *   state(in/out) : conn_handle is set to -1
 *
 * Note: A pooled connection stays in the pool for the transaction's other statements.
 *   A connection of the statement's own (commit_at_stmt_end) is closed, since nothing else will.
 */
static void
dblink_dml_forget_conn (DBLINK_DML_STATE * state)
{
  T_CCI_ERROR err_buf;

  if (state->commit_at_stmt_end && state->conn_handle >= 0)
    {
      (void) cci_disconnect (state->conn_handle, &err_buf);
    }
  state->conn_handle = -1;
}

/*
 * dblink_dml_build_merge_sql () - Build the MERGE the sink sends once per source row:
 *     MERGE INTO <table> <target alias> USING (SELECT <p1> AS c1, ...) <source alias> <clauses>
 *   return: NO_ERROR on success (sql_out set to a db_private_alloc'd string, caller frees with
 *           db_private_free), error code on failure.
 *   thread_p(in)  : thread entry
 *   table_name(in): remote table name
 *   merge(in)     : the plan's MERGE fields -- aliases, the clause text, and a cast per column
 *   is_cubrid(in) : the remote is CUBRID, not a vendor gateway
 *   sql_out(out)  : set to the built SQL text on success
 *
 * Each placeholder is cast so the remote reads the value as the source declared it. A CUBRID
 * remote casts to the source column's type. A gateway remote casts only a CHAR, to its length,
 * as its bind already carries the other types. A gateway one-row SELECT also needs FROM dual,
 * which Oracle requires. The identifiers are appended unquoted, as the DELETE builder appends
 * its key column. See the TODO there.
 */
static int
dblink_dml_build_merge_sql (THREAD_ENTRY * thread_p, const char *table_name, const MERGE_PROC_NODE * merge,
			    bool is_cubrid, char **sql_out)
{
  char *sql, *p;
  size_t sql_len;
  int i, ret, remaining;

  *sql_out = NULL;

  if (merge == NULL || merge->remote_target_alias == NULL || merge->remote_source_alias == NULL
      || merge->remote_clause_text == NULL || merge->remote_num_binds <= 0 || merge->remote_bind_cast == NULL
      || merge->remote_bind_char_len == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "remote MERGE: the plan carries no statement");
      return ER_DBLINK;
    }

  sql_len = (strlen (table_name) + strlen (merge->remote_target_alias) + strlen (merge->remote_source_alias)
	     + strlen (merge->remote_clause_text) + 128);
  for (i = 0; i < merge->remote_num_binds; i++)
    {
      /* "CAST(? AS <type>) AS c<n>, ". 64 covers the fixed text, the numbers
       * and a gateway CHAR(n). */
      sql_len += 64 + (merge->remote_bind_cast[i] != NULL ? strlen (merge->remote_bind_cast[i]) : 0);
    }

  sql = (char *) db_private_alloc (thread_p, sql_len);
  if (sql == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sql_len);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  p = sql;
  remaining = (int) sql_len;

// *INDENT-OFF*
#define DBLINK_MERGE_SQL_APPEND(...) \
  do \
    { \
      ret = snprintf (p, remaining, __VA_ARGS__); \
      if (ret < 0 || ret >= remaining) \
        { \
          goto sql_build_error; \
        } \
      p += ret; \
      remaining -= ret; \
    } \
  while (0)
// *INDENT-ON*

  /* the clause text writes the source columns as <source alias>.c<n>, as MERGE_PROC_NODE states */
  DBLINK_MERGE_SQL_APPEND ("/* DBLINK MERGE */ MERGE INTO %s %s USING (SELECT ", table_name,
			   merge->remote_target_alias);
  for (i = 0; i < merge->remote_num_binds; i++)
    {
      if (i > 0)
	{
	  DBLINK_MERGE_SQL_APPEND (", ");
	}

      if (is_cubrid && merge->remote_bind_cast[i] != NULL)
	{
	  DBLINK_MERGE_SQL_APPEND ("CAST(? AS %s) AS c%d", merge->remote_bind_cast[i], i + 1);
	}
      else if (!is_cubrid && merge->remote_bind_char_len[i] > 0)
	{
	  DBLINK_MERGE_SQL_APPEND ("CAST(? AS CHAR(%d)) AS c%d", merge->remote_bind_char_len[i], i + 1);
	}
      else
	{
	  DBLINK_MERGE_SQL_APPEND ("? AS c%d", i + 1);
	}
    }
  DBLINK_MERGE_SQL_APPEND ("%s) %s %s", is_cubrid ? "" : " FROM dual", merge->remote_source_alias,
			   merge->remote_clause_text);

#undef DBLINK_MERGE_SQL_APPEND

  *sql_out = sql;
  return NO_ERROR;

sql_build_error:
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "remote MERGE: SQL assembly truncated");
  db_private_free (thread_p, sql);
  return ER_DBLINK;
}

/*
 * dblink_dml_open () - Connect to remote server and prepare the statement the DBLink remote push-sink
 *   sends (INSERT or REPLACE ... SELECT ... FROM local, DELETE or UPDATE with a local subquery,
 *   MERGE with a local source).
 *   return: NO_ERROR on success, error code on failure.
 *   thread_p(in)    : thread entry
 *   kind(in)        : DBLINK_DML_INSERT, DBLINK_DML_REPLACE, DBLINK_DML_DELETE, DBLINK_DML_UPDATE
 *                     or DBLINK_DML_MERGE
 *   sink(in)        : the plan's sink fields -- connection, target table, and the remote WHERE column and
 *                     operator when the statement sends a WHERE
 *   attr_names(in)  : INSERT and REPLACE only -- explicit column names (NULL for positional INSERT)
 *   num_attrs(in)   : INSERT and REPLACE only -- length of attr_names (0 when positional)
 *   num_bind(in)    : INSERT and REPLACE only -- number of ? placeholders in VALUES (= INSERT column count)
 *   set_text(in)    : UPDATE only -- the SET clause, with a placeholder per bound value
 *   num_set(in)     : UPDATE only -- number of placeholders in set_text. The WHERE key's placeholder comes
 *                     after them
 *   odku(in)        : INSERT only -- ON DUPLICATE KEY UPDATE assignments; NULL or a zero count means
 *                     no clause. REPLACE is refused when it carries any
 *   merge(in)       : MERGE only. The plan's MERGE fields the statement is built from.
 *   state(out)      : filled with conn_handle and stmt_handle on success
 *
 * Note: When DBLINK_AUTO_COMMIT is off, to prevent partial writes, every kind:
 *   1. Set CCI_AUTOCOMMIT_FALSE on the remote CCI connection
 *   2. Register the connection in the per-local-transaction dblink pool
 *      (qmgr_dblink_add_conn_handle)
 *
 *   dblink_dml_close() releases only the stmt handle, not the connection.
 *   Remote COMMIT/ROLLBACK + disconnect happen in qmgr_check_dblink_trans()
 *   when the local transaction commits or aborts (explicit COMMIT/ROLLBACK,
 *   session AUTOCOMMIT, or EXECUTE_QUERY_WITH_COMMIT).
 *
 *   When the remote supports savepoints, the statement also takes one (state->savepoint_set) so that
 *   dblink_dml_stmt_abort() can roll back just this statement's remote work. A remote without
 *   savepoint support (gateway) still opens successfully, with savepoint_set left false; a failure
 *   there rolls the whole remote transaction back, which only loses something if the connection was
 *   already carrying uncommitted work of this transaction (the connection's has_uncommitted_dml mark,
 *   which this statement does not set until it succeeds).
 *
 *   Every failure return past the point where the connection is acquired clears state->conn_handle:
 *   the statement has written nothing on the remote yet, so its error path must not roll back or tear
 *   down the connection that earlier statements of the same transaction are still using. The
 *   connection stays in the pool either way.
 *
 *   When DBLINK_AUTO_COMMIT is on, the statement commits on the remote when it succeeds, like
 *   every other remote statement. It uses a connection of its own, outside the pool and 2PC
 *   (state->commit_at_stmt_end). Autocommit stays off while rows are sent, so a failure part
 *   way leaves no rows. The remote transaction holds this statement's rows only, so no
 *   savepoint is taken.
 */
int
dblink_dml_open (THREAD_ENTRY * thread_p, DBLINK_DML_KIND kind, const REMOTE_DML_SINK * sink, char **attr_names,
		 int num_attrs, int num_bind, const char *set_text, int num_set, const DBLINK_ODKU_ASSIGNS * odku,
		 const MERGE_PROC_NODE * merge, DBLINK_DML_STATE * state)
{
  static bool dblink_auto_commit = prm_get_bool_value (PRM_ID_DBLINK_AUTO_COMMIT);
  int ret;
  T_CCI_ERROR err_buf;
  char *sql = NULL;
  const char *errctx;
  const char *cast_type = NULL;
  char errmsg[sizeof (err_buf.err_msg) + 160];

  state->conn_handle = -1;
  state->stmt_handle = -1;
  state->savepoint_set = false;
  state->rows_sent = false;
  state->commit_at_stmt_end = false;

  if (sink == NULL || sink->table_name == NULL || sink->table_name[0] == '\0')
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "remote DML sink: table_name is NULL or empty");
      return ER_DBLINK;
    }
  if (sink->url == NULL || sink->user == NULL || sink->pwd == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "remote DML sink: url/user/pwd is NULL");
      return ER_DBLINK;
    }

  /* switch (not if/kind==INSERT-else) + default so a kind added later that forgets a case here fails with
   * a clear error instead of silently taking the wrong branch. */
  switch (kind)
    {
    case DBLINK_DML_INSERT:
      errctx = "remote INSERT SELECT";
      break;
    case DBLINK_DML_REPLACE:
      errctx = "remote REPLACE SELECT";
      break;
    case DBLINK_DML_DELETE:
      errctx = "remote DELETE";
      break;
    case DBLINK_DML_UPDATE:
      errctx = "remote UPDATE";
      break;
    case DBLINK_DML_MERGE:
      errctx = "remote MERGE";
      break;
    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "remote DML sink: unknown kind");
      return ER_DBLINK;
    }

  if (dblink_auto_commit)
    {
      /* Not pooled, with autocommit off, so the rows commit together when the statement succeeds,
       * not one by one. */
      ret = dblink_acquire_pooled_conn (thread_p, sink->url, sink->user, sink->pwd, DBLINK_CONN_STMT_TRAN, true,
					errctx, &state->conn_handle);
      if (ret != NO_ERROR)
	{
	  return ret;
	}
      state->commit_at_stmt_end = true;
    }
  else
    {
      /* Acquire pooled remote connection: autocommit off + DML 2PC participant,
       * for all-or-nothing. Shared with the scan/push paths via dblink_acquire_pooled_conn.
       * The connection is committed/rolled back + disconnected by qmgr_check_dblink_trans()
       * at local txn end. */
      ret = dblink_acquire_pooled_conn (thread_p, sink->url, sink->user, sink->pwd, DBLINK_CONN_POOLED, true,
					errctx, &state->conn_handle);
      if (ret != NO_ERROR)
	{
	  /* er_set done in helper; a partially opened conn (if any) is cleaned up by the helper */
	  return ret;
	}
    }

  switch (kind)
    {
    case DBLINK_DML_INSERT:
    case DBLINK_DML_REPLACE:
      ret = dblink_dml_build_insert_sql (thread_p, sink->table_name, attr_names, num_attrs, num_bind,
					 kind == DBLINK_DML_REPLACE, odku, &sql);
      break;
    case DBLINK_DML_DELETE:
    case DBLINK_DML_UPDATE:
      /* The plan says what type the WHERE key's value is compared in. The cast is CUBRID syntax, so
       * a gateway remote gets the bare "?". */
      if (sink->remote_key_col != NULL && sink->remote_key_cast_type != NULL
	  && dblink_remote_is_cubrid (state->conn_handle))
	{
	  cast_type = sink->remote_key_cast_type;
	}
      if (kind == DBLINK_DML_DELETE)
	{
	  ret = dblink_dml_build_delete_sql (thread_p, sink->table_name, sink->remote_key_col, sink->remote_op,
					     cast_type, sink->remote_using_index, &sql);
	}
      else
	{
	  ret = dblink_dml_build_update_sql (thread_p, sink->table_name, set_text, sink->remote_key_col,
					     sink->remote_op, cast_type, sink->remote_using_index, &sql);
	}
      break;
    case DBLINK_DML_MERGE:
      ret = dblink_dml_build_merge_sql (thread_p, sink->table_name, merge, dblink_remote_is_cubrid (state->conn_handle),
					&sql);
      break;
    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "remote DML sink: unknown kind");
      /* A pooled conn stays for the local txn end. The statement's own conn is closed now. */
      dblink_dml_forget_conn (state);	/* nothing ran remotely; see Note above */
      return ER_DBLINK;
    }
  if (ret != NO_ERROR)
    {
      /* A pooled conn stays for the local txn end. The statement's own conn is closed now. */
      dblink_dml_forget_conn (state);	/* nothing ran remotely; see Note above */
      return ret;
    }

  /* prepare statement */
  {
    dblink_request_scope request (thread_p, state->conn_handle);
    state->stmt_handle = cci_prepare (state->conn_handle, sql, 0, &err_buf);
  }
  db_private_free (thread_p, sql);

  if (state->stmt_handle < 0)
    {
      if (cast_type != NULL)
	{
	  /* The remote's message may be about a CAST the user did not write, so name the CAST. Any
	   * other failure of the prepare carries the same words. */
	  snprintf (errmsg, sizeof (errmsg), "%s (WHERE value sent as CAST(? AS %s)): %s", errctx,
		    cast_type, err_buf.err_msg[0] != '\0' ? err_buf.err_msg : "no message from the remote");
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, errmsg);
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
	}
      /* This statement sent nothing, but the failure may have ended the remote transaction that holds the
       * earlier statements' work. dblink_dml_stmt_abort () will not see the connection after the line below. */
      dblink_check_remote_tran_lost (thread_p, state->conn_handle, err_buf.err_code);
      (void) dblink_request_failed (thread_p);
      /* A pooled conn stays for the local txn end. The statement's own conn is closed now. */
      dblink_dml_forget_conn (state);	/* nothing ran remotely; see Note above */
      return ER_DBLINK;
    }

  if (state->commit_at_stmt_end)
    {
      return NO_ERROR;
    }

  /* Before the statement's own savepoint. When the statement fails, the rollback to its own savepoint
   * would discard one taken after it. */
  if (dblink_take_stmt_savepoint (thread_p, state->conn_handle) != NO_ERROR)
    {
      dblink_dml_close (state);
      dblink_dml_forget_conn (state);	/* nothing ran remotely; see Note above */
      return ER_DBLINK;
    }

  /* Take this statement's remote savepoint. Everything that can fail before the first row is behind
   * us, so the savepoint covers exactly this statement's remote work. A remote that does not support
   * savepoints (gateway) fails here; that is not an error - the statement runs without one, and if it
   * does fail, dblink_dml_stmt_abort() falls back to rolling back the whole remote transaction,
   * refusing the local transaction's commit when that rollback loses earlier work. */
  if (dblink_request_savepoint (thread_p, state->conn_handle, CCI_SP_SET, (char *) DBLINK_SINK_SAVEPOINT_NAME,
				&err_buf) >= 0)
    {
      state->savepoint_set = true;
    }
  else if (dblink_request_failed (thread_p))
    {
      dblink_dml_close (state);
      dblink_dml_forget_conn (state);	/* nothing ran remotely; see Note above */
      return ER_DBLINK;
    }

  return NO_ERROR;
}

/*
 * dblink_dml_execute_row () - Bind values and execute one row of the remote statement this sink sends
 *   (INSERT, REPLACE, DELETE, UPDATE or MERGE).
 *   return: NO_ERROR on success, error code on failure.
 *   thread_p(in)      : thread entry
 *   state(in)         : open DML sink state (conn_handle, stmt_handle)
 *   vals(in)          : array of DB_VALUE*, one per "?" -- for an INSERT, the INSERT values and then the bound
 *                       ON DUPLICATE KEY UPDATE values
 *   num_vals(in)      : length of vals
 *   affected_rows(out): remote-reported affected row count for this execute (cci_execute's return
 *                        value); NULL when the caller does not use the count.
 *
 * Remote transaction behavior (distinct from local session AUTOCOMMIT and DBLINK_AUTO_COMMIT):
 *   dblink_dml_open always sets CCI_AUTOCOMMIT_FALSE on the remote connection.
 *   All-or-nothing semantics:
 *     - On error: dblink_dml_stmt_abort() undoes this statement's remote rows, back to the savepoint
 *       where one was taken, or by rolling back the whole remote transaction otherwise.
 *     - On success: qmgr_check_dblink_trans() commits the remote txn when the
 *       local transaction commits.
 *   With DBLINK_AUTO_COMMIT on, dblink_dml_stmt_done() commits it instead,
 *   when the statement succeeds.
 */
int
dblink_dml_execute_row (THREAD_ENTRY * thread_p, DBLINK_DML_STATE * state, DB_VALUE ** vals, int num_vals,
			int *affected_rows)
{
  int k, result, err;
  T_CCI_ERROR err_buf;

  (void) thread_p;

  /* bind each column value */
  for (k = 0; k < num_vals; k++)
    {
      if (vals[k] == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, "remote DML sink: NULL bind value");
	  return ER_DBLINK;
	}

      err = dblink_bind_dbval_to_param (state->conn_handle, state->stmt_handle, k + 1, vals[k]);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  {
    dblink_request_scope request (thread_p, state->conn_handle);
    result = cci_execute (state->stmt_handle, 0, 0, &err_buf);
  }
  if (result < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK, 1, err_buf.err_msg);
      /* the savepoint dblink_dml_stmt_abort () rolls back to went with a remote transaction that ended */
      dblink_check_remote_tran_lost (thread_p, state->conn_handle, err_buf.err_code);
      (void) dblink_request_failed (thread_p);
      return ER_DBLINK;
    }

  if (affected_rows != NULL)
    {
      *affected_rows = result;
    }

  /* This statement's rows are recorded on the connection only once the whole statement succeeds
   * (dblink_dml_stmt_done); a statement that fails is undone by dblink_dml_stmt_abort(), so its own
   * rows must not count as work the transaction expects to commit. */
  state->rows_sent = true;

  return NO_ERROR;
}

/*
 * dblink_dml_stmt_done () - Finish a remote DML statement that succeeded. It records the rows
 *   on the connection, or commits them and closes the connection when DBLINK_AUTO_COMMIT is on.
 *   return: NO_ERROR, or ER_DBLINK_TRAN when the remote commit fails
 *   thread_p(in) : thread entry
 *   state(in)    : statement state
 *
 * Note: Called from the success path of qexec_execute_remote_dml_sink().  From here on the connection
 *   carries uncommitted work of this transaction, so a later statement that has to roll the whole
 *   remote transaction back knows it is discarding work the transaction still expects to commit.
 *
 *   With DBLINK_AUTO_COMMIT on (commit_at_stmt_end), it commits the statement on the remote
 *   instead, and closes the stmt and the connection. A failed commit returns an error,
 *   so that the statement fails. The connection is then left for dblink_dml_stmt_abort().
 *   If only the reply to the commit is lost, the remote may have committed the rows
 *   while the statement still fails. Other remote DML in autocommit mode has the same limit.
 */
int
dblink_dml_stmt_done (THREAD_ENTRY * thread_p, DBLINK_DML_STATE * state)
{
  T_CCI_ERROR err_buf;

  if (state->conn_handle < 0)
    {
      return NO_ERROR;
    }

  if (!state->commit_at_stmt_end)
    {
      if (state->rows_sent)
	{
	  qmgr_dblink_set_conn_dml (thread_p, state->conn_handle, true);
	}
      return NO_ERROR;
    }

  /* Close the stmt before the connection, the same order as dblink_dml_stmt_abort's callers. */
  dblink_dml_close (state);

  if (dblink_request_end_tran (thread_p, state->conn_handle, CCI_TRAN_COMMIT, &err_buf) < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DBLINK_TRAN, 1, err_buf.err_msg);
      (void) dblink_request_failed (thread_p);
      return ER_DBLINK_TRAN;
    }

  /* The rows are committed, so the statement succeeded even if the disconnect fails.
   * Failing it now would make a retry send the same rows again. */
  (void) cci_disconnect (state->conn_handle, &err_buf);
  state->conn_handle = -1;

  return NO_ERROR;
}

/*
 * dblink_dml_stmt_abort () - Undo the failed statement's remote work.
 *   thread_p(in)  : thread entry
 *   state(in/out) : statement state; conn_handle is cleared if the connection is torn down
 *
 * Note: Called from the error path of qexec_execute_remote_dml_sink(), after the stmt handle has been
 *   released - stmt close must precede a connection teardown, same order as the scan-side cleanup in
 *   dblink_close_scan(). The remote connection is shared by every sink statement of the local
 *   transaction, so the undo stops at this statement: the savepoint dblink_dml_open() took bounds it,
 *   and the earlier statements' work is still committed by the normal end-of-transaction path.
 *
 *   Without a usable savepoint (gateway, or a rollback that failed on a dead connection) the whole
 *   remote transaction goes back, and the connection is disconnected and unregistered so that
 *   transaction end and 2PC prepare do not reach it again (mirrors the cleanup
 *   dblink_2pc_send_prepare does once a connection's fate is decided outside the normal
 *   end-of-transaction flow). That loses work only if the connection already carries this
 *   transaction's uncommitted DML - the mark goes up when a statement succeeds, so this statement
 *   has not raised it and it speaks for the transaction's earlier statements alone - and only then
 *   is the transaction marked sink-aborted, so that its commit is refused.
 *
 *   With DBLINK_AUTO_COMMIT on, none of the above applies. The connection is the statement's own
 *   and holds its rows only. So the whole remote transaction goes back, and the connection is
 *   closed.
 */
void
dblink_dml_stmt_abort (THREAD_ENTRY * thread_p, DBLINK_DML_STATE * state)
{
  T_CCI_ERROR err_buf;
  bool conn_had_dml;

  if (state->conn_handle < 0)
    {
      return;
    }

  if (state->commit_at_stmt_end)
    {
      /* The remote transaction holds this statement's rows only. */
      (void) dblink_request_end_tran (thread_p, state->conn_handle, CCI_TRAN_ROLLBACK, &err_buf);
      (void) cci_disconnect (state->conn_handle, &err_buf);
      state->conn_handle = -1;
      return;
    }

  if (state->savepoint_set
      && dblink_request_savepoint (thread_p, state->conn_handle, CCI_SP_ROLLBACK,
				   (char *) DBLINK_SINK_SAVEPOINT_NAME, &err_buf) >= 0)
    {
      return;
    }

  /* Read the mark while the entry is still there: the removal below frees it. */
  conn_had_dml = qmgr_dblink_conn_has_dml (thread_p, state->conn_handle);

  (void) dblink_request_end_tran (thread_p, state->conn_handle, CCI_TRAN_ROLLBACK, &err_buf);
  (void) cci_disconnect (state->conn_handle, &err_buf);
  (void) qmgr_dblink_remove_conn_entry (thread_p, state->conn_handle);
  state->conn_handle = -1;

  if (conn_had_dml)
    {
      qmgr_dblink_set_sink_aborted (thread_p);
    }
}

/*
 * dblink_dml_close () - Release CCI statement handle only.
 *   state(in/out) : stmt_handle is set to -1 after release
 *
 * Note: This function only closes the remote stmt handle, NOT the remote connection.
 *   dblink_dml_open registered the connection in the per-local-transaction dblink pool;
 *   qmgr_check_dblink_trans() runs when the local transaction ends:
 *     - COMMIT path: xtran_server_commit -> qmgr_check_dblink_trans(false)
 *       -> remote COMMIT + disconnect
 *     - ABORT path:  xtran_server_abort  -> qmgr_check_dblink_trans(true)
 *       -> remote ROLLBACK + disconnect
 *
 *   This asymmetric open/close design prevents partial writes on remote:
 *   with DBLINK_AUTO_COMMIT off, the DML sink uses CCI_AUTOCOMMIT_FALSE and
 *   ties remote commit/rollback to the local transaction:
 *     - On error: local txn abort -> remote ROLLBACK -> no partial data on remote
 *     - On success: local txn commit -> remote COMMIT -> all-or-nothing semantics
 *
 *   Error path (row-level sink failure, not local txn abort): the caller closes this stmt handle
 *   first, then calls dblink_dml_stmt_abort(), which rolls this statement back to its savepoint, or
 *   tears the connection down when no savepoint is available.
 *
 *   All of the above holds when DBLINK_AUTO_COMMIT is off. When it is on, the connection is the
 *   statement's own. dblink_dml_stmt_done() closes it after the commit, and dblink_dml_stmt_abort()
 *   after the rollback.
 */
void
dblink_dml_close (DBLINK_DML_STATE * state)
{
  if (state->stmt_handle >= 0)
    {
      (void) dblink_request_close_stmt (NULL, state->conn_handle, state->stmt_handle);
      state->stmt_handle = -1;
    }

  /* Remote connection is NOT closed here.
   * It remains in the dblink pool until the local transaction ends;
   * qmgr_check_dblink_trans() then remote COMMIT/ROLLBACK + disconnect.
   * With DBLINK_AUTO_COMMIT on, see the Note above. */
}
