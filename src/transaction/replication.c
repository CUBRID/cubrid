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
 * replication.c -
 */

#ident "$Id$"

#include "replication.h"
#include "replication_key.h"
#include "object_representation_sr.h"
#include "object_domain.h"

#include "dbtype.h"
#include "heap_file.h"
#include "log_lsa.hpp"
#include "log_manager.h"
#include "log_prior_inflight.hpp"
#include "object_primitive.h"
#include "object_representation.h"
#include "schema_system_catalog_constants.h"
#include "writeset.hpp"
#include "writeset_order.hpp"
#include "writeset_trace.hpp"

#include <assert.h>
#include <stdio.h>
#include "memory_segment.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/*
 * EXTERN TO ALL SERVER RECOVERY FUNCTION CODED SOMEWHERE ELSE
 */

#define 	REPL_LOG_IS_NOT_EXISTS(tran_index)                            \
               (log_Gl.trantable.all_tdes[(tran_index)]->num_repl_records == 0)
#define 	REPL_LOG_IS_FULL(tran_index)                                  \
               (log_Gl.trantable.all_tdes[(tran_index)]->num_repl_records     \
                 == log_Gl.trantable.all_tdes[(tran_index)]->cur_repl_record+1)

static const int REPL_LOG_INFO_ALLOC_SIZE = 100;

#if defined(SERVER_MODE) || defined(SA_MODE)
static int repl_log_info_alloc (LOG_TDES * tdes, bool never_refused);
static char *repl_alloc_data (LOG_TDES * tdes, LOG_REPL_RECORD * repl_rec, bool never_refused);
static void repl_free_data (LOG_REPL_RECORD * repl_rec);
static bool repl_is_oos_item (LOG_RCVINDEX rcvindex);
static void repl_oos_items_follow_row (LOG_TDES * tdes, int row_idx);
static void repl_remove_oos_items_without_row (LOG_TDES * tdes, int from);
#endif /* SERVER_MODE || SA_MODE */

#if defined(SERVER_MODE) || defined(SA_MODE)

/*
 * repl_data_insert_log_dump - dump the "DATA INSERT" replication log
 *
 * return:
 *
 *   length(in): length of the data
 *   data(in): log data
 *
 * NOTE:
 */
void
repl_data_insert_log_dump (FILE * fp, int length, void *data)
{
  const char *class_name, *key_bytes, *metadata;
  int key_length, metadata_length;
  DB_VALUE key;
  char description[64];
  if (!repl_key_unpack_log ((const char *) data, length, &class_name, &key_bytes, &key_length,
			    &metadata, &metadata_length))
    {
      fprintf (fp, "Invalid replication-key metadata log\n");
      return;
    }
  or_unpack_mem_value ((char *) key_bytes, &key);
  if (metadata == NULL)
    {
      snprintf (description, sizeof (description), "(no digest: written before the RK digest was logged)");
    }
  else
    {
      repl_key_describe_digest (metadata, REPL_KEY_DIGEST_SIZE, description, sizeof (description));
    }
  fprintf (fp, "      class_name: %s\n      RK: %s\n", class_name, description);
  const char *layout_digest = REPL_METADATA_LAYOUT_DIGEST (metadata, metadata_length);
  if (layout_digest != NULL)
    {
      repl_key_describe_digest (layout_digest, REPL_LAYOUT_DIGEST_SIZE, description, sizeof (description));
      fprintf (fp, "      layout: %s\n", description);
    }
  fprintf (fp, "      key_value: ");
  db_value_print (&key);
  pr_clear_value (&key);
  fprintf (fp, "\n");
  fflush (fp);
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * repl_data_udpate_log_dump - dump the "DATA UPDATE" replication log
 *
 * return:
 *
 *   length(in): length of the data
 *   data(in): log data
 *
 * NOTE:
 */
void
repl_data_udpate_log_dump (FILE * fp, int length, void *data)
{
  /* currently same logic as insert case, but I can't gaurantee it's true after this... */
  repl_data_insert_log_dump (fp, length, data);
}

/*
 * repl_data_delete_log_dump - dump the "DATA DELETE" replication log
 *
 * return:
 *
 *   length(in): length of the data
 *   data(in): log data
 *
 * NOTE:
 */
void
repl_data_delete_log_dump (FILE * fp, int length, void *data)
{
  /* currently same logic as insert case, but I can't gaurantee it's true after this... */
  repl_data_insert_log_dump (fp, length, data);
}

#endif

/*
 * repl_schema_log_dump -
 *
 * return:
 *
 *   length(in):
 *   data(in):
 *
 * NOTE:
 */
void
repl_schema_log_dump (FILE * fp, int length, void *data)
{
  int type;
  char *class_name, *ddl;
  char *ptr;

  ptr = or_unpack_int ((char *) data, &type);
  ptr = or_unpack_string_nocopy (ptr, &class_name);
  ptr = or_unpack_string_nocopy (ptr, &ddl);
  fprintf (fp, "      type: %d\n", type);
  fprintf (fp, "      class_name: %s\n", class_name);
  fprintf (fp, "      DDL: %s\n", ddl);
  fflush (fp);
}

/*
 * repl_log_info_alloc - make room for more replication records
 *
 * return: Error Code
 *
 *   tdes(in): transaction descriptor
 *   never_refused(in): see repl_alloc_data ()
 *
 * NOTE: Called when the transaction logs its first change and whenever the array is full. It grows by half, so that a
 *	 long transaction does not copy it for every hundred rows.
 */
static int
repl_log_info_alloc (LOG_TDES * tdes, bool never_refused)
{
  int size = tdes->num_repl_records + MAX (REPL_LOG_INFO_ALLOC_SIZE, tdes->num_repl_records / 2);
  size_t bytes = (size_t) size * DB_SIZEOF (LOG_REPL_RECORD);
  LOG_REPL_RECORD *records;

  records = (LOG_REPL_RECORD *) (never_refused ? shmem_alloc_never_refused (SHMEM_ID_TRAN_TABLE, bytes)
				 : shmem_alloc_unlimited (SHMEM_ID_TRAN_TABLE, bytes));
  if (records == NULL)
    {
      shmem_set_alloc_error (ARG_FILE_LINE, bytes);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  if (tdes->num_repl_records > 0)
    {
      memcpy (records, tdes->repl_records, tdes->num_repl_records * sizeof (LOG_REPL_RECORD));
      shmem_free_and_init (tdes->repl_records);
    }
  for (int i = tdes->num_repl_records; i < size; i++)
    {
      records[i].repl_data = NULL;
      records[i].is_in_chunk = false;
    }
  tdes->repl_records = records;
  tdes->num_repl_records = size;

  return NO_ERROR;
}

/*
 * repl_alloc_data - memory for the content of the replication record that is logged now
 *
 * return: NULL with an error set when there is none
 *
 *   never_refused(in): shared_memory_limit does not refuse it. For the record of a serial, whose new value is logged
 *		      redo-only and goes out whatever the caller does, and of a statement, which has run: without the
 *		      record the change would be missing on the slave. The record of a row is refused: its statement
 *		      fails and is rolled back.
 *
 * NOTE: The first records of a transaction have blocks of their own. A transaction with more cuts them from chunks,
 *	 which leave no holes behind: tens of MB would stay with the server after a large one.
 */
static char *
repl_alloc_data (LOG_TDES * tdes, LOG_REPL_RECORD * repl_rec, bool never_refused)
{
  repl_rec->is_in_chunk = tdes->cur_repl_record >= REPL_LOG_INFO_ALLOC_SIZE;
  if (repl_rec->is_in_chunk)
    {
      repl_rec->repl_data = log_prior_chunk_list_alloc (tdes->repl_chunks, repl_rec->length, never_refused);
    }
  else
    {
      repl_rec->repl_data = (char *) (never_refused ? shmem_alloc_never_refused (SHMEM_ID_TRAN_TABLE, repl_rec->length)
				      : shmem_alloc_unlimited (SHMEM_ID_TRAN_TABLE, repl_rec->length));
      if (repl_rec->repl_data == NULL)
	{
	  shmem_set_alloc_error (ARG_FILE_LINE, repl_rec->length);
	}
    }
  /* in a flush mark the log record is written at the end of the system operation, where nothing can fail */
  if (repl_rec->repl_data != NULL && tdes->fl_mark_repl_recidx != -1
      && log_prior_reserve_record (NULL, repl_rec->length, never_refused) != NO_ERROR)
    {
      repl_free_data (repl_rec);
    }
  return repl_rec->repl_data;
}

static void
repl_free_data (LOG_REPL_RECORD * repl_rec)
{
  if (repl_rec->repl_data != NULL && !repl_rec->is_in_chunk)
    {
      shmem_free (repl_rec->repl_data);
    }
  repl_rec->repl_data = NULL;
}

/*
 * repl_clear_records - drop the replication records of a transaction that ends
 */
void
repl_clear_records (LOG_TDES * tdes)
{
  for (int i = 0; i < tdes->cur_repl_record; i++)
    {
      repl_free_data (&tdes->repl_records[i]);
    }
  tdes->cur_repl_record = 0;
  log_prior_chunk_list_free (tdes->repl_chunks);

  if (tdes->num_repl_records > 10 * REPL_LOG_INFO_ALLOC_SIZE)
    {
      shmem_free_and_init (tdes->repl_records);
      tdes->num_repl_records = 0;
    }
}

/*
 * repl_add_update_lsa - update the LSA of the target transaction lo
 *
 * return: NO_ERROR or error code
 *
 *   inst_oid(in): OID of the instance
 *
 * NOTE: The replication record of an updated row is logged while its indexes are updated
 *	 (locator_update_index ()), where the primary key value is at hand, with a null target LSA. The heap update
 *	 keeps the LSA of its log record in tdes->repl_update_lsa, and locator_update_force () calls this function to
 *	 copy it into the record when the whole update has succeeded. An update that fails after logging the record
 *	 drops it instead (repl_cancel_unfilled_update ()).
 */
int
repl_add_update_lsa (THREAD_ENTRY * thread_p, const OID * inst_oid)
{
  int tran_index;
  LOG_TDES *tdes;
  LOG_REPL_RECORD *repl_rec;
  int i;
  bool find = false;
  int error = NO_ERROR;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      return ER_FAILED;
    }

  /* If suppress_replication flag is set, do not write replication log. */
  if (tdes->suppress_replication != 0)
    {
      return NO_ERROR;
    }

  for (i = tdes->cur_repl_record - 1; i >= 0; i--)
    {
      repl_rec = (LOG_REPL_RECORD *) (&tdes->repl_records[i]);
      if (OID_EQ (&repl_rec->inst_oid, inst_oid) && !LSA_ISNULL (&tdes->repl_update_lsa))
	{
	  assert (repl_rec->rcvindex == RVREPL_DATA_UPDATE || repl_rec->rcvindex == RVREPL_DATA_UPDATE_START
		  || repl_rec->rcvindex == RVREPL_DATA_UPDATE_END);
	  if (repl_rec->rcvindex == RVREPL_DATA_UPDATE || repl_rec->rcvindex == RVREPL_DATA_UPDATE_START
	      || repl_rec->rcvindex == RVREPL_DATA_UPDATE_END)
	    {
	      LSA_COPY (&repl_rec->lsa, &tdes->repl_update_lsa);
	      LSA_SET_NULL (&tdes->repl_update_lsa);
	      LSA_SET_NULL (&tdes->repl_insert_lsa);
	      find = true;
	      break;
	    }
	}
    }

  if (find == false && prm_get_bool_value (PRM_ID_DEBUG_REPLICATION_DATA))
    {
      _er_log_debug (ARG_FILE_LINE, "can't find out the UPDATE LSA");
    }

  return error;
}

/*
 * repl_pack_key_metadata() - serialize the cached RK used for the logged key value
 *   return: NO_ERROR or an error code
 *   index(in): selected RK index
 *   data(out): allocated descriptor owned by the caller
 *   length(out): descriptor length in bytes
 */
static int
repl_pack_key_metadata (const OR_INDEX * index, char **data, int *length)
{
  *data = NULL;
  *length = 0;

  if (index == NULL || !or_is_replication_candidate_key (index) || index->n_atts <= 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "Cannot describe the selected replication key.");
      return ER_HA_GENERIC_ERROR;
    }

  REPL_KEY_COLUMN *columns =
    (REPL_KEY_COLUMN *) shmem_calloc_unlimited (SHMEM_ID_TRAN_TABLE, index->n_atts, sizeof (*columns));
  if (columns == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, index->n_atts * sizeof (*columns));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  int error = NO_ERROR;
  for (int i = 0; i < index->n_atts; i++)
    {
      OR_ATTRIBUTE *a = index->atts[i];

      if (a == NULL || a->domain == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
		  "Missing replication key attribute domain.");
	  error = ER_HA_GENERIC_ERROR;
	  goto end;
	}

      columns[i].id = a->id;
      columns[i].name = a->name;
      columns[i].domain = a->domain;
      columns[i].descending = index->asc_desc ? index->asc_desc[i] : 0;
      columns[i].not_null = a->is_notnull;
    }

  error = repl_key_pack (index->btname, index->type, index->n_atts, columns, data, length);
end:
  shmem_free_and_init (columns);
  return error;
}

// *INDENT-OFF*
/*
 * repl_cached_digest_get() - copy a digest cached in a representation word
 *   return: true if the digest was computed before; the word is 0 until then
 *   cache(in): word in OR_INDEX or OR_CLASSREP, zeroed when the representation is built
 *   digest(out): 8 bytes
 */
static bool
repl_cached_digest_get (const std::atomic<UINT64> &cache, char *digest)
{
  static_assert (REPL_KEY_DIGEST_SIZE == sizeof (UINT64) && REPL_LAYOUT_DIGEST_SIZE == sizeof (UINT64),
		 "a digest must fit in the cached word");

  UINT64 cached = cache.load ();
  if (cached == 0)
    {
      return false;
    }

  memcpy (digest, &cached, sizeof (cached));
  return true;
}

/*
 * repl_cached_digest_set() - cache a digest in a representation word
 *   cache(in/out): word in OR_INDEX or OR_CLASSREP
 *   digest(in): 8 bytes
 */
static void
repl_cached_digest_set (std::atomic<UINT64> &cache, const char *digest)
{
  UINT64 cached;

  /* threads that race here compute the same value, so the last store wins harmlessly */
  memcpy (&cached, digest, sizeof (cached));
  cache.store (cached);
}
// *INDENT-ON*

/*
 * repl_get_key_digest() - digest of an RK, computed once per class representation
 *   return: NO_ERROR or an error code
 *   index(in): RK index of a class representation
 *   digest(out): REPL_KEY_DIGEST_SIZE bytes
 *
 * Note: the descriptor is made only of the class's own definition (index, key columns, their domains), so it is the
 *	 same for every row of one representation. A DDL on the class builds a new representation, which starts
 *	 without a digest, and a rolled back DDL drops the representation it built, so the cached digest never
 *	 outlives the definition it describes.
 */
int
repl_get_key_digest (const OR_INDEX * index, char *digest)
{
  if (repl_cached_digest_get (index->repl_key_digest, digest))
    {
      return NO_ERROR;
    }

  char *data = NULL;
  int length = 0;
  int error = repl_pack_key_metadata (index, &data, &length);
  if (error != NO_ERROR)
    {
      return error;
    }

  repl_key_digest (data, length, digest);
  shmem_free_and_init (data);

  repl_cached_digest_set (index->repl_key_digest, digest);

  return NO_ERROR;
}

/*
 * repl_get_layout_digest() - digest of the column layout of a class representation, computed once per representation
 *   return: NO_ERROR or an error code
 *   rep(in): representation a row image is written in
 *   digest(out): REPL_LAYOUT_DIGEST_SIZE bytes
 *
 * Note: the slave stamps a replicated row image with its own latest representation id and reads it in that layout,
 *	 so it applies the image only if its layout digest is this one (CBRD-28300).
 */
int
repl_get_layout_digest (const OR_CLASSREP * rep, char *digest)
{
  if (repl_cached_digest_get (rep->repl_layout_digest, digest))
    {
      return NO_ERROR;
    }

  REPL_LAYOUT_COLUMN *columns = NULL;
  if (rep->n_attributes > 0)
    {
      columns = (REPL_LAYOUT_COLUMN *) shmem_calloc_unlimited (SHMEM_ID_CDC, rep->n_attributes, sizeof (*columns));
      if (columns == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  (size_t) rep->n_attributes * sizeof (*columns));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  for (int i = 0; i < rep->n_attributes; i++)
    {
      const OR_ATTRIBUTE *a = &rep->attributes[i];
      columns[i].name = a->name;
      columns[i].domain = a->domain;
      columns[i].is_fixed = a->is_fixed;
      columns[i].location = a->location;
    }

  char *data = NULL;
  int length = 0;
  int error = repl_layout_pack (rep->fixed_length, rep->n_variable, rep->n_attributes, columns, &data, &length);
  if (columns != NULL)
    {
      shmem_free_and_init (columns);
    }
  if (error != NO_ERROR)
    {
      return error;
    }

  repl_key_digest (data, length, digest);
  shmem_free_and_init (data);

  repl_cached_digest_set (rep->repl_layout_digest, digest);

  return NO_ERROR;
}

/*
 * repl_log_insert_internal - insert a replication info to the transaction descriptor
 *
 * return: NO_ERROR or error code
 *
 *   class_oid(in): OID of the class
 *   inst_oid(in): OID of the instance
 *   log_type(in): log type (DATA or SCHEMA)
 *   rcvindex(in): recovery index (INSERT or DELETE or UPDATE)
 *   key_dbvalue(in): Primary Key value
 *   index(in): RK index whose digest is logged after the key value
 *   prior_dbvalue(in): NULL, or the value packed after the key (see LOG_REPL_SERIAL_PRIOR_VALUE_MAGIC)
 *   serial_issue(in): mark a _db_serial write that issues values (see LOG_REPL_SERIAL_ISSUE_MAGIC)
 *   oos_attrid(in): NULL_ATTRID, or the target attribute packed after the key of an OOS record
 *                   (see REPL_OOS_METADATA_MAGIC)
 *
 * NOTE:insert a replication log info to the transaction descriptor (tdes)
 */
static int
repl_log_insert_internal (THREAD_ENTRY * thread_p, const OID * class_oid, const OID * inst_oid, LOG_RECTYPE log_type,
			  LOG_RCVINDEX rcvindex, DB_VALUE * key_dbvalue, const OR_INDEX * index,
			  const OR_CLASSREP * image_rep, REPL_INFO_TYPE repl_info, DB_VALUE * prior_dbvalue,
			  bool serial_issue, int oos_attrid)
{
  int tran_index;
  LOG_TDES *tdes;
  LOG_REPL_RECORD *repl_rec;
  TDE_ALGORITHM tde_algo = TDE_ALGORITHM_NONE;
  char *class_name = NULL;
  char *ptr;
  int error = NO_ERROR, strlen;
  bool is_oos_repl = REPL_IS_OOS_RCVINDEX (rcvindex);
  bool is_serial = serial_issue || prior_dbvalue != NULL;

  assert (!is_oos_repl || oos_attrid != NULL_ATTRID);
  assert (!is_oos_repl || (prior_dbvalue == NULL && !serial_issue));

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      return ER_FAILED;
    }

  /* If suppress_replication flag is set, do not write replication log. */
  if (tdes->suppress_replication != 0)
    {
      /* clear repl lsa in tdes since no replication log will be written */
      LSA_SET_NULL (&tdes->repl_insert_lsa);
      LSA_SET_NULL (&tdes->repl_update_lsa);

      return NO_ERROR;
    }

  if (thread_p->no_logging && tdes->fl_mark_repl_recidx == -1)
    {
      return NO_ERROR;
    }

  /* check the replication log array status, if we need to alloc? */
  if ((REPL_LOG_IS_NOT_EXISTS (tran_index) || REPL_LOG_IS_FULL (tran_index))
      && (error = repl_log_info_alloc (tdes, is_serial)) != NO_ERROR)
    {
      return error;
    }

  repl_rec = (LOG_REPL_RECORD *) (&tdes->repl_records[tdes->cur_repl_record]);
  repl_rec->repl_type = log_type;
  repl_rec->tde_encrypted = false;

  repl_rec->rcvindex = rcvindex;
  if (rcvindex == RVREPL_DATA_UPDATE)
    {
      switch (repl_info)
	{
	case REPL_INFO_TYPE_RBR_START:
	  repl_rec->rcvindex = RVREPL_DATA_UPDATE_START;
	  break;
	case REPL_INFO_TYPE_RBR_END:
	  repl_rec->rcvindex = RVREPL_DATA_UPDATE_END;
	  break;
	case REPL_INFO_TYPE_RBR_NORMAL:
	default:
	  break;
	}

    }
  COPY_OID (&repl_rec->inst_oid, inst_oid);

  /* make the common info for the data replication */
  if (log_type == LOG_REPLICATION_DATA)
    {
      char *ptr_to_packed_key_value_size = NULL;
      int packed_key_len = 0;
      /* every INSERT or UPDATE row log carries the layout digest of its image; only a _db_serial log goes without */
      assert (image_rep != NULL || (rcvindex != RVREPL_DATA_INSERT && rcvindex != RVREPL_DATA_UPDATE)
	      || prior_dbvalue != NULL || serial_issue);
      int metadata_length = image_rep != NULL ? REPL_ROW_METADATA_SIZE : REPL_KEY_DIGEST_SIZE;
      char metadata[REPL_ROW_METADATA_SIZE];
      char *ptr_to_packed_prior_value_size = NULL;
      int packed_prior_len = 0;

      if (heap_get_class_name (thread_p, class_oid, &class_name) != NO_ERROR || class_name == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  if (error == NO_ERROR)
	    {
	      error = ER_REPL_ERROR;
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_REPL_ERROR, 1, "can't get class_name");
	    }
	  return error;
	}

      if (heap_get_class_tde_algorithm (thread_p, class_oid, &tde_algo) != NO_ERROR)
	{
	  ASSERT_ERROR_AND_SET (error);
	  if (error == NO_ERROR)
	    {
	      error = ER_REPL_ERROR;
	    }
	  shmem_free_and_init (class_name);
	  return error;
	}

      /* the row log carries the digest of the descriptor, not the descriptor: the slave only needs to know
       * whether its own descriptor is the same one */
      error = repl_get_key_digest (index, metadata);
      if (error == NO_ERROR && image_rep != NULL)
	{
	  /* digested now, while the caller still holds the representation: the record waits for the commit */
	  error = repl_get_layout_digest (image_rep, metadata + REPL_KEY_DIGEST_SIZE);
	}
      if (error != NO_ERROR)
	{
	  shmem_free_and_init (class_name);
	  return error;
	}

      repl_rec->tde_encrypted = tde_algo != TDE_ALGORITHM_NONE;

      repl_rec->length = OR_INT_SIZE;	/* packed_key_value_size */
      repl_rec->length += or_packed_string_length (class_name, &strlen);
      repl_rec->length += OR_VALUE_ALIGNED_SIZE (key_dbvalue);
      repl_rec->length += metadata_length + OR_INT_SIZE + MAX_ALIGNMENT;
      if (prior_dbvalue != NULL)
	{
	  /* int-alignment slack, marker, packed_prior_value_size, value */
	  repl_rec->length += INT_ALIGNMENT + OR_INT_SIZE + OR_INT_SIZE + OR_VALUE_ALIGNED_SIZE (prior_dbvalue);
	}
      else if (serial_issue)
	{
	  repl_rec->length += INT_ALIGNMENT + OR_INT_SIZE + OR_INT_SIZE;
	}
      if (is_oos_repl)
	{
	  repl_rec->length += 2 * OR_INT_SIZE;	/* metadata magic and target attrid */
	}

      ptr = repl_alloc_data (tdes, repl_rec, is_serial);
      if (ptr == NULL)
	{
	  shmem_free_and_init (class_name);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      /* the alignment slack is read by an applier looking for the marker after a _db_serial key */
      memset (ptr, 0, repl_rec->length);

      /* first 4 bytes are for packed_key_len which will be filled after packing the value. */
      ptr_to_packed_key_value_size = ptr;
      ptr += OR_INT_SIZE;

      ptr = or_pack_string_with_length (ptr, class_name, strlen);
      ptr = or_pack_mem_value (ptr, key_dbvalue, &packed_key_len);
      ptr = or_pack_int (ptr, metadata_length);
      memcpy (ptr, metadata, metadata_length);
      ptr += metadata_length;
      if (is_oos_repl)
	{
	  /* after the RK digest; appliers without typed OOS ignore it */
	  ptr = or_pack_int (ptr, REPL_OOS_METADATA_MAGIC);
	  ptr = or_pack_int (ptr, oos_attrid);
	}

      /* fill the length of disk image of pk */
      or_pack_int (ptr_to_packed_key_value_size, packed_key_len);

      if (prior_dbvalue != NULL)
	{
	  ptr = PTR_ALIGN (ptr, INT_ALIGNMENT);
	  ptr = or_pack_int (ptr, LOG_REPL_SERIAL_PRIOR_VALUE_MAGIC);
	  ptr_to_packed_prior_value_size = ptr;
	  ptr += OR_INT_SIZE;
	  ptr = or_pack_mem_value (ptr, prior_dbvalue, &packed_prior_len);
	  or_pack_int (ptr_to_packed_prior_value_size, packed_prior_len);
	}
      else if (serial_issue)
	{
	  ptr = PTR_ALIGN (ptr, INT_ALIGNMENT);
	  ptr = or_pack_int (ptr, LOG_REPL_SERIAL_ISSUE_MAGIC);
	  ptr = or_pack_int (ptr, 0);
	}
      repl_rec->length = CAST_BUFLEN (ptr - repl_rec->repl_data);
    }
  else
    {
      repl_rec->repl_data = NULL;
      repl_rec->length = 0;
    }
  repl_rec->must_flush = LOG_REPL_COMMIT_NEED_FLUSH;

  switch (rcvindex)
    {
    case RVREPL_DATA_INSERT:
      if (!LSA_ISNULL (&tdes->repl_insert_lsa))
	{
	  LSA_COPY (&repl_rec->lsa, &tdes->repl_insert_lsa);
	  LSA_SET_NULL (&tdes->repl_insert_lsa);
	  LSA_SET_NULL (&tdes->repl_update_lsa);
	}
      break;
    case RVREPL_DATA_UPDATE:
      /*
       * for the update case, the target LSA is not known yet; it is filled
       * when the whole update has succeeded (see repl_add_update_lsa ()).
       */
      LSA_SET_NULL (&repl_rec->lsa);
      break;
    case RVREPL_DATA_DELETE:
      /*
       * for the delete case, we don't need to find out the target
       * LSA. Delete is operation is possible without "After Image"
       */
      if (LSA_ISNULL (&tdes->tail_lsa))
	{
	  repl_rec->lsa = log_Gl.prior_info.prior_lsa;
	}
      else
	{
	  LSA_COPY (&repl_rec->lsa, &tdes->tail_lsa);
	}
      break;
    case RVREPL_OOS_INSERT:
    case RVREPL_INTERNAL_LOB_INSERT:
    case RVREPL_DUMMY_OOS_RECORD:
      if (!tdes->oos_insert_lsa_queue.is_empty ())
	{
	  LOG_LSA oos_lsa = tdes->oos_insert_lsa_queue.pop ();
	  LSA_COPY (&repl_rec->lsa, &oos_lsa);
	}
      else
	{
	  /* every OOS insert pushes its LSA before its replication record is added; without one this record would
	   * keep the LSA of an earlier use of the slot, and the applier would read another log record as the chunk */
	  assert (false);
	  repl_free_data (repl_rec);
	  repl_rec->length = 0;
	  if (class_name != NULL)
	    {
	      shmem_free_and_init (class_name);
	    }
	  error = ER_REPL_ERROR;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_REPL_ERROR, 1, "no OOS insert LSA to replicate");
	  return error;
	}
      break;
    case RVREPL_OOS_REUSE:
      /* a reused chain has no OOS insert to point at */
      LSA_SET_NULL (&repl_rec->lsa);
      break;
    default:
      break;
    }
  tdes->cur_repl_record++;

  /* if flush marking is started, mark "must_flush" at current log except the log conflicts with previous logs due to
   * same instance update. An OOS item takes the decision of its row instead (see repl_oos_items_follow_row ()). */
  if (tdes->fl_mark_repl_recidx != -1 && !repl_is_oos_item (rcvindex))
    {
      LOG_REPL_RECORD *recsp = tdes->repl_records;
      int i;

      if (strcmp (class_name, CT_SERIAL_NAME) != 0)
	{
	  for (i = 0; i < tdes->fl_mark_repl_recidx; i++)
	    {
	      if (recsp[i].must_flush == LOG_REPL_COMMIT_NEED_FLUSH && OID_EQ (&recsp[i].inst_oid, &repl_rec->inst_oid))
		{
		  break;
		}
	    }

	  if (i >= tdes->fl_mark_repl_recidx)
	    {
	      repl_rec->must_flush = LOG_REPL_NEED_FLUSH;
	    }
	}
      else
	{
	  repl_rec->must_flush = LOG_REPL_NEED_FLUSH;
	}
    }

  if (!repl_is_oos_item (rcvindex))
    {
      repl_oos_items_follow_row (tdes, tdes->cur_repl_record - 1);
    }
#if !defined (NDEBUG)
  repl_assert_oos_items_follow_row (tdes, tdes->cur_repl_record - 1, true);
#endif

  if (class_name != NULL)
    {
      shmem_free_and_init (class_name);
    }

  return error;
}

int
repl_log_insert_oos (THREAD_ENTRY * thread_p, const OID * class_oid, const OID * inst_oid,
		     LOG_RCVINDEX rcvindex, DB_VALUE * key_dbvalue, const OR_INDEX * index, REPL_INFO_TYPE repl_info,
		     int attrid)
{
  assert (REPL_IS_OOS_RCVINDEX (rcvindex));

  if (!REPL_IS_OOS_RCVINDEX (rcvindex) || attrid == NULL_ATTRID)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_REPL_ERROR, 1, "invalid typed OOS replication metadata");
      return ER_REPL_ERROR;
    }

  return repl_log_insert_internal (thread_p, class_oid, inst_oid, LOG_REPLICATION_DATA, rcvindex, key_dbvalue,
				   index, NULL, repl_info, NULL, false, attrid);
}

/*
 * repl_log_insert - insert a replication info to the transaction descriptor
 *
 * return: NO_ERROR or error code
 *
 *   class_oid(in): OID of the class
 *   inst_oid(in): OID of the instance
 *   log_type(in): log type (DATA or SCHEMA)
 *   rcvindex(in): recovery index (INSERT or DELETE or UPDATE)
 *   key_dbvalue(in): Primary Key value
 *   index(in): RK index whose digest is logged after the key value
 *   image_rep(in): representation of the row image the slave applies, whose layout digest is logged after the RK
 *		    digest; NULL for a DELETE or an OOS item, whose OOS record does not depend on the column layout
 */
int
repl_log_insert (THREAD_ENTRY * thread_p, const OID * class_oid, const OID * inst_oid, LOG_RECTYPE log_type,
		 LOG_RCVINDEX rcvindex, DB_VALUE * key_dbvalue, const OR_INDEX * index, const OR_CLASSREP * image_rep,
		 REPL_INFO_TYPE repl_info)
{
  return repl_log_insert_internal (thread_p, class_oid, inst_oid, log_type, rcvindex, key_dbvalue, index, image_rep,
				   repl_info, NULL, false, NULL_ATTRID);
}

/*
 * repl_log_insert_serial_write_back - insert the replication info of a _db_serial write-back
 *
 * return: NO_ERROR or error code
 *
 *   serial_oidp(in): OID of the serial
 *   key_dbvalue(in): name of the serial
 *   index(in): RK index of _db_serial, whose digest is logged after the key value
 *   prior_dbvalue(in): the cur_val the write-back replaces (see LOG_REPL_SERIAL_PRIOR_VALUE_MAGIC)
 *
 * NOTE: logged even while a DDL suppresses row replication: the DDL replicates as its statement, and the
 *       peer replaying it has no cache to write the tail back from.
 */
int
repl_log_insert_serial_write_back (THREAD_ENTRY * thread_p, const OID * serial_oidp, DB_VALUE * key_dbvalue,
				   const OR_INDEX * index, DB_VALUE * prior_dbvalue)
{
  LOG_TDES *tdes = LOG_FIND_TDES (LOG_FIND_THREAD_TRAN_INDEX (thread_p));
  int save_suppress, error;

  if (tdes == NULL)
    {
      return ER_FAILED;
    }

  save_suppress = tdes->suppress_replication;
  tdes->suppress_replication = 0;

  error = repl_log_insert_internal (thread_p, oid_Serial_class_oid, serial_oidp, LOG_REPLICATION_DATA,
				    RVREPL_DATA_UPDATE, key_dbvalue, index, NULL, REPL_INFO_TYPE_RBR_NORMAL,
				    prior_dbvalue, false, NULL_ATTRID);
  if (error == NO_ERROR)
    {
      error = repl_add_update_lsa (thread_p, serial_oidp);
    }

  tdes->suppress_replication = save_suppress;

  return error;
}

/*
 * repl_log_insert_serial_issue - insert the replication info of a _db_serial write that issues values
 *
 * return: NO_ERROR or error code
 *
 *   serial_class_oidp(in): OID of _db_serial
 *   serial_oidp(in): OID of the serial
 *   key_dbvalue(in): name of the serial
 *   index(in): RK index of _db_serial, whose digest is logged after the key value
 *
 * NOTE: the mark tells the peer to take only current_val and started from the row (see LOG_REPL_SERIAL_ISSUE_MAGIC)
 */
int
repl_log_insert_serial_issue (THREAD_ENTRY * thread_p, const OID * serial_class_oidp, const OID * serial_oidp,
			      DB_VALUE * key_dbvalue, const OR_INDEX * index)
{
  int error;

  error = repl_log_insert_internal (thread_p, serial_class_oidp, serial_oidp, LOG_REPLICATION_DATA,
				    RVREPL_DATA_UPDATE, key_dbvalue, index, NULL, REPL_INFO_TYPE_RBR_NORMAL, NULL,
				    true, NULL_ATTRID);
  if (error == NO_ERROR)
    {
      error = repl_add_update_lsa (thread_p, serial_oidp);
    }
  return error;
}

/*
 * repl_log_insert_schema - insert a replication info(schema) to the
 *                          transaction descriptor
 *
 * return: NO_ERROR or error code
 *
 *   repl_schema(in):
 *
 * NOTE:insert a replication log info(schema) to the transaction
 *      descriptor (tdes)
 */
int
repl_log_insert_statement (THREAD_ENTRY * thread_p, REPL_INFO_SBR * repl_info)
{
  int tran_index;
  LOG_TDES *tdes;
  LOG_REPL_RECORD *repl_rec;
  char *ptr;
  int error = NO_ERROR, strlen1, strlen2, strlen3, strlen4;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      return ER_FAILED;
    }

  /* If suppress_replication flag is set, do not write replication log. */
  if (tdes->suppress_replication != 0)
    {
      return NO_ERROR;
    }

  /* Statement replication has no row image for building writeset keys.
   * Fall back to commit order to preserve ordering across the statement. */
  wset_switch_to_commit_order (tdes, WSET_FALLBACK_STATEMENT_REPLICATION);

  /* check the replication log array status, if we need to alloc? */
  if ((REPL_LOG_IS_NOT_EXISTS (tran_index) || REPL_LOG_IS_FULL (tran_index))
      && (error = repl_log_info_alloc (tdes, true)) != NO_ERROR)
    {
      return error;
    }

  repl_rec = (LOG_REPL_RECORD *) (&tdes->repl_records[tdes->cur_repl_record]);
  repl_rec->repl_type = LOG_REPLICATION_STATEMENT;
  repl_rec->tde_encrypted = false;

  repl_rec->rcvindex = RVREPL_STATEMENT;
  repl_rec->must_flush = LOG_REPL_COMMIT_NEED_FLUSH;
  OID_SET_NULL (&repl_rec->inst_oid);

  /* make the common info for the schema replication */
  repl_rec->length = (OR_INT_SIZE	/* REPL_INFO_SCHEMA.statement_type */
		      + or_packed_string_length (repl_info->name, &strlen1)
		      + or_packed_string_length (repl_info->stmt_text, &strlen2)
		      + or_packed_string_length (repl_info->db_user, &strlen3)
		      + or_packed_string_length (repl_info->sys_prm_context, &strlen4));

  ptr = repl_alloc_data (tdes, repl_rec, true);
  if (ptr == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  ptr = or_pack_int (ptr, repl_info->statement_type);
  ptr = or_pack_string_with_length (ptr, repl_info->name, strlen1);
  ptr = or_pack_string_with_length (ptr, repl_info->stmt_text, strlen2);
  ptr = or_pack_string_with_length (ptr, repl_info->db_user, strlen3);
  ptr = or_pack_string_with_length (ptr, repl_info->sys_prm_context, strlen4);

  if (prm_get_bool_value (PRM_ID_DEBUG_REPLICATION_DATA))
    {
      _er_log_debug (ARG_FILE_LINE,
		     "repl_log_insert_statement: repl_info_sbr { type %d, name %s, stmt_txt %s, user %s, "
		     "sys_prm_context %s }\n", repl_info->statement_type, repl_info->name, repl_info->stmt_text,
		     repl_info->db_user, repl_info->sys_prm_context);
    }
  LSA_COPY (&repl_rec->lsa, &tdes->tail_lsa);

  if (tdes->fl_mark_repl_recidx != -1 && tdes->cur_repl_record >= tdes->fl_mark_repl_recidx)
    {
      /*
       * statement replication does not check log conflicts, so
       * use repl_start_flush_mark with caution.
       */
      repl_rec->must_flush = LOG_REPL_NEED_FLUSH;
    }

  tdes->cur_repl_record++;

  return error;
}

/*
 * repl_get_sysop_source - name what produced the replication items of a system operation
 *
 *   tdes(in): transaction ending the system operation
 *   repl_start_index(in): first replication record that belongs to the operation
 *
 * return: "serial" (rows of _db_serial: AUTO_INCREMENT, serial NEXT_VALUE), "incr" (rows of a user class:
 *         INCR/DECR click counters), "checksum" (statement replication: checksumdb runs its updates this way),
 *         "mixed" when more than one of these, or "none" when nothing is pending
 *
 * Note: Trace only. The class name sits after the packed key size in a data record (see repl_log_insert); a
 *       statement record carries no class name and is not read.
 */
static const char *
repl_get_sysop_source (const LOG_TDES * tdes, int repl_start_index)
{
  bool serial = false;
  bool user_data = false;
  bool statement = false;
  int kinds;

  for (int item_index = repl_start_index; item_index < tdes->cur_repl_record; item_index++)
    {
      const LOG_REPL_RECORD *repl_record = &tdes->repl_records[item_index];

      if (repl_record->must_flush != LOG_REPL_NEED_FLUSH)
	{
	  continue;
	}

      if (repl_record->repl_type == LOG_REPLICATION_STATEMENT)
	{
	  statement = true;
	}
      else if (repl_record->repl_type == LOG_REPLICATION_DATA && repl_record->repl_data != NULL)
	{
	  char *class_name = NULL;
	  int packed_key_size;
	  char *ptr = or_unpack_int (repl_record->repl_data, &packed_key_size);

	  (void) or_unpack_string_nocopy (ptr, &class_name);
	  if (class_name != NULL && strcmp (class_name, CT_SERIAL_NAME) == 0)
	    {
	      serial = true;
	    }
	  else
	    {
	      user_data = true;
	    }
	}
    }

  kinds = (serial ? 1 : 0) + (user_data ? 1 : 0) + (statement ? 1 : 0);
  if (kinds == 0)
    {
      return "none";
    }
  if (kinds > 1)
    {
      return "mixed";
    }
  if (serial)
    {
      return "serial";
    }
  if (statement)
    {
      return "checksum";
    }

  return "incr";
}

/*
 * repl_prepare_sysop () - flush replication records before an operation runs its postpone actions
 *   thread_p(in): thread entry
 *   tdes(in/out): transaction ending the operation
 *   info(out): records used to decide and trace the operation's replication policy
 *
 * Note: A nested operation must not flush the records of an open serial/INCR/checksum flush mark. The marking
 *       operation closes the mark before its own end, when its row images have valid log positions.
 */
void
repl_prepare_sysop (THREAD_ENTRY * thread_p, LOG_TDES * tdes, REPL_SYSOP_INFO * info)
{
  int start_index;

  assert (tdes != NULL && info != NULL);
  assert (tdes->topops.last >= 0);
  const LOG_TOPOPS_ADDRESSES *sysop = &tdes->topops.stack[tdes->topops.last];
  info->item_count = 0;
  info->flushed_item_count = 0;
  info->leftover = false;
  info->source = "none";

  if (!LOG_CHECK_LOG_APPLIER (thread_p) && tdes->is_active_worker_transaction ()
      && log_does_allow_replication () == true && tdes->fl_mark_repl_recidx == -1)
    {
      start_index = tdes->append_repl_recidx < 0 ? 0 : tdes->append_repl_recidx;
      for (int item_index = start_index; item_index < tdes->cur_repl_record; item_index++)
	{
	  LOG_REPL_RECORD *repl_record = &tdes->repl_records[item_index];
	  if ((repl_record->repl_type == LOG_REPLICATION_DATA
	       || repl_record->repl_type == LOG_REPLICATION_STATEMENT)
	      && repl_record->must_flush == LOG_REPL_NEED_FLUSH)
	    {
	      info->item_count++;
	      if (item_index < sysop->repl_unit_begin)
		{
		  info->leftover = true;
		}
	    }
	}

      /* classified before the append below marks the items flushed */
      info->source = repl_get_sysop_source (tdes, start_index);

      /* Preserve the flush point before postpone processing. */
      log_append_repl_info (thread_p, tdes);
      info->flushed_item_count = info->item_count;
      for (int item_index = start_index; item_index < tdes->cur_repl_record; item_index++)
	{
	  LOG_REPL_RECORD *repl_record = &tdes->repl_records[item_index];
	  if ((repl_record->repl_type == LOG_REPLICATION_DATA
	       || repl_record->repl_type == LOG_REPLICATION_STATEMENT)
	      && repl_record->must_flush == LOG_REPL_NEED_FLUSH)
	    {
	      info->flushed_item_count--;
	    }
	}
    }

}

/*
 * repl_finish_sysop () - choose replication ordering, append the end with key publication, then discard keys
 *   thread_p(in): thread entry
 *   tdes(in/out): transaction ending the operation; its row locks/page latches are still held
 *   sysop_end(in): end record after postpone processing
 *   data_size(in): recovery data size
 *   data(in): recovery data
 *   append_end(in): false for an empty operation that does not write an end record
 *   info(in): replication records observed before postpone processing
 *
 * Note: repl_flushed also covers checksumdb, which writes its statement before calling log_sysop_commit.
 *       Finish before log_sysop_end_final removes the operation's stack entry. An attached INCR retains its
 *       keys and records for the outer transaction, rather than passing through this commit path.
 */
void
repl_finish_sysop (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_REC_SYSOP_END * sysop_end, int data_size,
		   const char *data, bool append_end, const REPL_SYSOP_INFO * info)
{
  bool sysop_keyed = false;
  bool sysop_commit_order = false;
  size_t sysop_key_begin = 0;
  size_t sysop_key_count = 0;
  LOG_LSA sysop_lsa = LSA_INITIALIZER;

  assert (tdes != NULL && sysop_end != NULL && info != NULL);
  assert (tdes->topops.last >= 0);
  const LOG_TOPOPS_ADDRESSES *sysop = &tdes->topops.stack[tdes->topops.last];

  if (append_end)
    {
      /* log system operation end */
      sysop_key_begin = sysop->wset_mark;
      if (info->item_count > 0
	  || (sysop->repl_flushed && !LOG_CHECK_LOG_APPLIER (thread_p)
	      && tdes->is_active_worker_transaction () && log_does_allow_replication () == true))
	{
	  /* The writeset label (LOG_DUMMY_WSET_LABEL, written right before this SYSOP_END) makes the slave apply the
	   * records written here as their own task at this SYSOP_END. Every system operation whose replication
	   * records reached the log while it was the innermost one is labeled, whatever its end type: checksumdb
	   * appends its statement before log_sysop_commit. Attached operations keep their replication records
	   * with the outer transaction rather than writing an independent SYSOP_END here.
	   *
	   * Commit order: the label holds the log position of the latest commit (or SYSOP_END) written before this
	   * operation, and the history floor is raised to this SYSOP_END, so every later transaction waits for it.
	   * By keys: the label comes from the keys the operation collected, which are published at this SYSOP_END,
	   * so only a later change of the same keys waits for it. */
	  sysop_key_count =
	    tdes->wset_entries.size () > sysop_key_begin ? tdes->wset_entries.size () - sysop_key_begin : 0;

	  /* An operation that declared itself an independent replication unit (repl_start_flush_mark) and collected
	   * the keys it changed is ordered by them, like a commit: only a later change of the same serial or row
	   * waits for it. Commit order stays for a unit without keys (checksumdb, a transaction in fallback) and for a
	   * SYSOP_END that also wrote records made before the operation started, whose keys it does not hold. */
	  sysop_keyed = (sysop->repl_unit && !info->leftover && !tdes->wset_fallback && sysop_key_count > 0);
	  sysop_commit_order = !sysop_keyed;
	  log_append_repl_sysop_end (thread_p, tdes, sysop_end, data_size, data, sysop_keyed,
				     sysop_key_begin, &sysop_lsa);
	}
      else
	{
	  log_append_sysop_end (thread_p, tdes, sysop_end, data_size, data);
	}


      /* Remember last partial result */
      LSA_COPY (&tdes->tail_topresult_lsa, &tdes->tail_lsa);

      if (sysop_keyed)
	{
	  /* Already published with SYSOP_END, just after prior_lsa_mutex; keep the outer commit from publishing again. */
	  wset_discard_sysop_keys (tdes, sysop_key_begin);
	}
      else if (sysop_commit_order)
	{
	  /* Every later transaction waits for this operation: log_append_repl_sysop_end raised the
	   * history floor to it. The keys collected inside it are dropped unpublished: the row lock on a serial
	   * is released at SYSOP_END, so publishing them at the outer commit would describe an order that never
	   * held. */
	  wset_discard_sysop_keys (tdes, sysop_key_begin);
	}
    }

  /* a labeled (serial) fragment is traced at level 1; every other system operation at level 2 */
  WSET_TRACE ((sysop_commit_order || sysop_keyed) ? 1 : 2,
	      "SYSOP master trid=%d type=%s appended=%d sysop_lsa=%lld|%d repl_items=%d flushed_items=%d "
	      "buffered_items=%d append_index=%d\n",
	      tdes->trid, log_sysop_end_type_string (sysop_end->type), (int) append_end,
	      LSA_AS_ARGS (&tdes->tail_lsa), info->item_count, info->flushed_item_count,
	      tdes->cur_repl_record, tdes->append_repl_recidx);

  if (sysop_commit_order)
    {
      WSET_TRACE (1, "SYSOP master commit_order trid=%d dependency=%lld|%d sysop_lsa=%lld|%d "
		  "dropped_keys=%zu fallback=%d source=%s\n",
		  tdes->trid, LSA_AS_ARGS (&tdes->wset_dependency_lsa), LSA_AS_ARGS (&sysop_lsa),
		  sysop_key_count, tdes->wset_fallback ? 1 : 0, info->source);
    }
  else if (sysop_keyed)
    {
      WSET_TRACE (1, "SYSOP master keyed trid=%d dependency=%lld|%d sysop_lsa=%lld|%d "
		  "published_keys=%zu source=%s\n",
		  tdes->trid, LSA_AS_ARGS (&tdes->wset_dependency_lsa), LSA_AS_ARGS (&sysop_lsa),
		  sysop_key_count, info->source);
    }

}

/*
 * repl_start_flush_mark -
 *
 * return:
 *
 * NOTE:start to mark "must_flush" for repl records to be appended after this
 */
void
repl_start_flush_mark (THREAD_ENTRY * thread_p)
{
  LOG_TDES *tdes;

  tdes = LOG_FIND_CURRENT_TDES (thread_p);

  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1,
	      LOG_FIND_THREAD_TRAN_INDEX (thread_p));
      return;
    }
  if (tdes->fl_mark_repl_recidx == -1)
    {
      tdes->fl_mark_repl_recidx = tdes->cur_repl_record;

      /* The system operation that marks its records is an independent replication unit: it commits on its own,
       * so log_sysop_commit_internal orders its SYSOP_END by the keys collected inside it. */
      if (tdes->topops.last >= 0)
	{
	  tdes->topops.stack[tdes->topops.last].repl_unit = true;
	  tdes->topops.stack[tdes->topops.last].repl_unit_begin = tdes->cur_repl_record;
	}
    }				/* else already started, return */
  return;
}

/*
 * repl_end_flush_mark -
 *
 * return:
 *
 *   need_undo(in):
 *
 * NOTE:end to mark "must_flush" for repl records
 */
void
repl_end_flush_mark (THREAD_ENTRY * thread_p, bool need_undo)
{
  LOG_TDES *tdes;
  int i;

  tdes = LOG_FIND_CURRENT_TDES (thread_p);

  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1,
	      LOG_FIND_THREAD_TRAN_INDEX (thread_p));
      return;
    }
  if (need_undo)
    {
      LOG_REPL_RECORD *recsp = tdes->repl_records;
      for (i = tdes->fl_mark_repl_recidx; i < tdes->cur_repl_record; i++)
	{
	  /* initialize repl records to be marked as flush */
	  repl_free_data (&recsp[i]);
	}
      tdes->cur_repl_record = tdes->fl_mark_repl_recidx;
      if (tdes->topops.last >= 0)
	{
	  tdes->topops.stack[tdes->topops.last].repl_unit = false;
	  tdes->topops.stack[tdes->topops.last].repl_unit_begin = 0;
	}
#if !defined (NDEBUG)
      repl_assert_oos_items_follow_row (tdes, tdes->cur_repl_record - 1, true);
#endif
    }
  tdes->fl_mark_repl_recidx = -1;

  return;
}

/*
 * repl_log_abort_after_lsa -drop the replication records of a system operation that is being aborted
 *
 * return: NO_ERROR
 *
 *   tdes (in) : transaction descriptor
 *   start_lsa (in) : LSA at which the aborted system operation started
 *
 * Note: A record whose LSA lies after start_lsa was made inside the aborted operation. An update record is
 *       created without an LSA after the heap update, in locator_update_index, and gets its LSA only at the end of
 *       locator_update_force (repl_add_update_lsa). A statement that fails in between (writeset key collection, the
 *       foreign key check) has its row change rolled back, and its record stays without an LSA. Such a record has
 *       nothing to replicate; left alone it would be written at commit with a null LSA and the applier would receive
 *       an update that never happened. A record without an LSA cannot be placed against start_lsa, so every
 *       update record without one is dropped, also one made before it. No completed update is lost that way: an
 *       update that completed has its LSA, so one without was left by a failed statement, and between creating a
 *       record and filling its LSA (locator_collect_wset_key, locator_check_foreign_key) no system operation that
 *       logs a change is opened, so an update in progress does not reach here.
 */
int
repl_log_abort_after_lsa (LOG_TDES * tdes, LOG_LSA * start_lsa)
{
  LOG_REPL_RECORD *repl_rec_arr = tdes->repl_records;
  LOG_REPL_RECORD *repl_rec;
  int i;

  for (i = 0; i < tdes->cur_repl_record; i++)
    {
      repl_rec = &tdes->repl_records[i];

      if (LSA_GT (&repl_rec->lsa, start_lsa))
	{
	  repl_rec->must_flush = LOG_REPL_DONT_NEED_FLUSH;
	  continue;
	}

      if (LSA_ISNULL (&repl_rec->lsa)
	  && (repl_rec->rcvindex == RVREPL_DATA_UPDATE || repl_rec->rcvindex == RVREPL_DATA_UPDATE_START
	      || repl_rec->rcvindex == RVREPL_DATA_UPDATE_END))
	{
	  repl_rec->must_flush = LOG_REPL_DONT_NEED_FLUSH;
	}
    }

  /* OOS items left without a row by a statement that failed before logging the row */
  repl_remove_oos_items_without_row (tdes, 0);

  /* An OOS item follows its row, whatever its own LSA: a reuse marker has none. */
  for (i = tdes->cur_repl_record - 1; i >= 0; i--)
    {
      if (!repl_is_oos_item (repl_rec_arr[i].rcvindex))
	{
	  repl_oos_items_follow_row (tdes, i);
	}
    }
#if !defined (NDEBUG)
  repl_assert_oos_items_follow_row (tdes, 0, false);
#endif

  return NO_ERROR;
}

/*
 * repl_get_record_count - the number of the replication records of the current transaction
 *
 * return: the number, or -1 when the transaction is not found
 *
 * NOTE: An update takes it on entry to know the records it logs (see repl_cancel_unfilled_update ()).
 */
int
repl_get_record_count (THREAD_ENTRY * thread_p)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);

  return tdes != NULL ? tdes->cur_repl_record : -1;
}

/*
 * repl_cancel_unfilled_update - drop the update records that a failed update logged without their target LSA
 *
 * return: nothing
 *
 *   from(in): the number of the replication records when the failed update began (repl_get_record_count ())
 *
 * NOTE: locator_update_index () logs the record of an updated row with a null target LSA, which
 *	 locator_update_force () fills (repl_add_update_lsa ()) only when the whole update succeeds. When the update
 *	 fails after the record is logged, e.g. on its foreign key check, the record keeps the null LSA and the commit
 *	 writes it: a replica cannot find the row it updates (CBRD-28251). Rolling back the statement does not drop
 *	 it either, since repl_log_abort_after_lsa () drops the records by their LSA. So the failed update drops its
 *	 own unfilled records here, and the OOS items that belong to them. A record that has its LSA, such as one of a
 *	 cascaded foreign key action that succeeded, is left to the rollback.
 */
void
repl_cancel_unfilled_update (THREAD_ENTRY * thread_p, int from)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  LOG_REPL_RECORD *repl_rec_arr;
  int i;

  if (tdes == NULL || from < 0)
    {
      return;
    }

  repl_rec_arr = tdes->repl_records;
  for (i = from; i < tdes->cur_repl_record; i++)
    {
      if ((repl_rec_arr[i].rcvindex == RVREPL_DATA_UPDATE || repl_rec_arr[i].rcvindex == RVREPL_DATA_UPDATE_START
	   || repl_rec_arr[i].rcvindex == RVREPL_DATA_UPDATE_END) && LSA_ISNULL (&repl_rec_arr[i].lsa))
	{
	  repl_rec_arr[i].must_flush = LOG_REPL_DONT_NEED_FLUSH;
	  repl_oos_items_follow_row (tdes, i);
	}
    }

  /* the OOS items of a row the failed update did not log */
  repl_remove_oos_items_without_row (tdes, from);
#if !defined (NDEBUG)
  repl_assert_oos_items_follow_row (tdes, from, true);
#endif
}

/*
 * repl_is_oos_item - whether the replication record is an OOS item of a heap row
 *
 * return: true for RVREPL_OOS_INSERT, RVREPL_INTERNAL_LOB_INSERT, RVREPL_DUMMY_OOS_RECORD and RVREPL_OOS_REUSE
 *
 *   rcvindex(in):
 */
static bool
repl_is_oos_item (LOG_RCVINDEX rcvindex)
{
  return REPL_IS_OOS_RCVINDEX (rcvindex);
}

/*
 * repl_oos_items_follow_row - give the OOS items of a row the "must_flush" of the row
 *
 * return: nothing
 *
 *   tdes(in):
 *   row_idx(in): index of the row's record, which its OOS items immediately precede
 *
 * NOTE: The replica applies a row's OOS items together with the row (xlocator_repl_force), so they must be written
 *	 when the row is written and dropped when the row is dropped. A record's own LSA and OID cannot decide that for
 *	 them: a reuse marker (CBRD-27230) carries neither, a multi-chunk boundary item has no OID, and the OID of a
 *	 new chain is not the row's.
 */
static void
repl_oos_items_follow_row (LOG_TDES * tdes, int row_idx)
{
  LOG_REPL_RECORD *repl_rec_arr = tdes->repl_records;
  int i;

  for (i = row_idx - 1; i >= 0 && repl_is_oos_item (repl_rec_arr[i].rcvindex); i--)
    {
      repl_rec_arr[i].must_flush = repl_rec_arr[row_idx].must_flush;
    }
}

/*
 * repl_remove_oos_items_without_row - remove the last records, if they are OOS items whose row was not logged
 *
 * return: nothing
 *
 *   tdes(in/out):
 *   from(in): index of the first record that may go
 *
 * NOTE: To mark them as not to be written is not enough: they immediately precede the next row that is logged, which
 *	 takes them for its own. The replica stops at such a row.
 */
static void
repl_remove_oos_items_without_row (LOG_TDES * tdes, int from)
{
  while (tdes->cur_repl_record > from && repl_is_oos_item (tdes->repl_records[tdes->cur_repl_record - 1].rcvindex))
    {
      tdes->cur_repl_record--;
      repl_free_data (&tdes->repl_records[tdes->cur_repl_record]);
    }
}

#if !defined (NDEBUG)
/*
 * repl_assert_oos_items_follow_row - assert that every OOS item is written or dropped with its row
 *
 * return: nothing
 *
 *   tdes(in):
 *   from(in): index of the first record to check; the OOS items of the row at or after it are checked too
 *   row_may_follow(in): whether the row of the last OOS items may still be logged
 *
 * NOTE: A run of OOS items is immediately followed by its row, an RVREPL_DATA_INSERT or RVREPL_DATA_UPDATE record,
 *	 and every item has the row's "must_flush" (see repl_oos_items_follow_row ()). Only the last items can lack
 *	 their row: while it is being logged, they are never written before commit; otherwise they must be dropped.
 */
void
repl_assert_oos_items_follow_row (const LOG_TDES * tdes, int from, bool row_may_follow)
{
  const LOG_REPL_RECORD *repl_rec_arr = tdes->repl_records;
  int row_idx = tdes->cur_repl_record;
  int i;

  for (i = tdes->cur_repl_record - 1; i >= 0 && (i >= from || repl_is_oos_item (repl_rec_arr[i].rcvindex)); i--)
    {
      if (!repl_is_oos_item (repl_rec_arr[i].rcvindex))
	{
	  row_idx = i;
	}
      else if (row_idx < tdes->cur_repl_record)
	{
	  assert (repl_rec_arr[row_idx].rcvindex == RVREPL_DATA_INSERT
		  || repl_rec_arr[row_idx].rcvindex == RVREPL_DATA_UPDATE
		  || repl_rec_arr[row_idx].rcvindex == RVREPL_DATA_UPDATE_START
		  || repl_rec_arr[row_idx].rcvindex == RVREPL_DATA_UPDATE_END);
	  assert (repl_rec_arr[i].must_flush == repl_rec_arr[row_idx].must_flush);
	}
      else
	{
	  assert (row_may_follow ? repl_rec_arr[i].must_flush != LOG_REPL_NEED_FLUSH
		  : repl_rec_arr[i].must_flush == LOG_REPL_DONT_NEED_FLUSH);
	}
    }
}
#endif /* !NDEBUG */

#if defined(CUBRID_DEBUG)
/*
 * repl_debug_info - DEBUGGING Function, print out the replication log info.
 *
 * return:
 *
 * NOTE:Dump the replication log info to the stdout.
 */
void
repl_debug_info ()
{
  LOG_TDES *tdes;
  LOG_REPL_RECORD *repl_rec;
  int tnum, rnum;
  char *class_name;
  DB_VALUE key;
  char *ptr;

  fprintf (stdout, "REPLICATION LOG DUMP -- Memory\n");
  for (tnum = 0; tnum < log_Gl.trantable.num_assigned_indices; tnum++)
    {
      fprintf (stdout, "*************************************************\n");
      tdes = log_Gl.trantable.all_tdes[tnum];
      fprintf (stdout, "For the Trid : %d\n", (int) tdes->trid);
      for (rnum = 0; rnum < tdes->cur_repl_record; rnum++)
	{
	  fprintf (stdout, "   RECORD # %d\n", rnum);
	  repl_rec = (LOG_REPL_RECORD *) (&tdes->repl_records[rnum]);
	  fprintf (stdout, "      type: %s\n", log_to_string (repl_rec->repl_type));
	  fprintf (stdout, "      OID: %d - %d - %d\n", repl_rec->inst_oid.volid, repl_rec->inst_oid.pageid,
		   repl_rec->inst_oid.slotid);
	  ptr = or_unpack_string_nocopy (repl_rec->repl_data, &class_name);
	  ptr = or_unpack_mem_value (ptr, &key);
	  fprintf (stdout, "      class_name: %s\n", class_name);
	  fprintf (stdout, "      LSA: %lld | %d\n", repl_rec->lsa.pageid, repl_rec->lsa.offset);
	  db_value_print (&key);
	  fprintf (stdout, "\n----------------------------------------------\n");
	  pr_clear_value (&key);
	}
    }
  fflush (stdout);
}
#endif /* CUBRID_DEBUG */

#endif /* SERVER_MODE || SA_MODE */
