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
 * statistics_cl.c - statistics manager (client)
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>

#include "object_representation.h"
#include "statistics.h"
#include "object_primitive.h"
#include "memory_alloc.h"
#include "work_space.h"
#include "schema_manager.h"
#include "network_interface_cl.h"
#include "tz_support.h"
#include "db_date.h"
#include "db.h"
#include "dbtype_function.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

static CLASS_STATS *stats_client_unpack_statistics (char *buffer);

/*
 * stats_get_statistics () - Get class statistics for a caller that goes on without them when they cannot be read now
 *   return: error code
 *   classoid(in): OID of the class
 *   timestamp(in):
 *   stats_p(out): NULL also when the client has the latest ones
 */
int
stats_get_statistics (OID * class_oid_p, unsigned int time_stamp, CLASS_STATS ** stats_p)
{
  int error;

  er_stack_push ();
  error = stats_get_statistics_or_error (class_oid_p, time_stamp, stats_p);
  if ((error == ER_UPDATE_STAT_CANNOT_GET_LOCK || error == ER_HEAP_UNKNOWN_OBJECT) && er_errid () == error)
    {
      /* UPDATE STATISTICS writes them now, or the class was dropped */
      er_stack_pop ();
      return NO_ERROR;
    }
  er_stack_pop_and_keep_error ();

  return error;
}

/*
 * stats_get_statistics_or_error () - Get class statistics
 *   return: error code
 *   classoid(in): OID of the class
 *   timestamp(in):
 *   stats_p(in/out):
 *
 * Note: This function provides an easier interface for the client for
 *       obtaining statistics to the client side by taking care of the
 *       communication details . (Note that the upper levels shouldn't have to
 *       worry about the communication buffer.)
 */
int
stats_get_statistics_or_error (OID * class_oid_p, unsigned int time_stamp, CLASS_STATS ** stats_p)
{
  char *buffer_p = NULL;
  int length = -1;
  int error;
  *stats_p = NULL;

  error = stats_get_statistics_from_server (class_oid_p, time_stamp, &length, &buffer_p);
  if (error == NO_ERROR && buffer_p != NULL)
    {
      assert (length > 0);

      *stats_p = stats_client_unpack_statistics (buffer_p);
      free_and_init (buffer_p);
    }

  return error;
}

/*
 * qst_client_unpack_statistics () - Unpack the buffer containing statistics
 *   return: CLASS_STATS or NULL in case of error
 *   bufp(in): buffer containing the class statistics
 *
 * Note: This function unpacks the statistics on the buffer received from the
 *       server side, and builds a CLASS_STATS structure on the work space
 *       area. This sturucture is returned to the caller.
 */
static CLASS_STATS *
stats_client_unpack_statistics (char *buf_p)
{
  CLASS_STATS *class_stats_p;
  ATTR_STATS *attr_stats_p;
  BTREE_STATS *btree_stats_p;
  int i, j, k;

  if (buf_p == NULL)
    {
      return NULL;
    }

  class_stats_p = (CLASS_STATS *) db_ws_alloc (sizeof (CLASS_STATS));
  if (class_stats_p == NULL)
    {
      return NULL;
    }

  class_stats_p->time_stamp = (unsigned int) OR_GET_INT (buf_p);
  buf_p += OR_INT_SIZE;

  OR_GET_INT64 (buf_p, &class_stats_p->heap_num_objects);
  buf_p += OR_INT64_SIZE;
  if (class_stats_p->heap_num_objects < 0)
    {
      assert (false);
      class_stats_p->heap_num_objects = 0;
    }

  class_stats_p->heap_num_pages = OR_GET_INT (buf_p);
  buf_p += OR_INT_SIZE;
  if (class_stats_p->heap_num_pages < 0)
    {
      assert (false);
      class_stats_p->heap_num_pages = 0;
    }

  /* to get the doubtful statistics to be updated, need to clear timestamp */
  if (class_stats_p->heap_num_objects == 0 || class_stats_p->heap_num_pages == 0)
    {
      class_stats_p->time_stamp = 0;
    }

  class_stats_p->n_attrs = OR_GET_INT (buf_p);
  buf_p += OR_INT_SIZE;
  if (class_stats_p->n_attrs == 0)
    {
      db_ws_free (class_stats_p);
      return NULL;
    }

  class_stats_p->attr_stats = (ATTR_STATS *) db_ws_alloc (class_stats_p->n_attrs * sizeof (ATTR_STATS));
  if (class_stats_p->attr_stats == NULL)
    {
      db_ws_free (class_stats_p);
      return NULL;
    }

  for (i = 0, attr_stats_p = class_stats_p->attr_stats; i < class_stats_p->n_attrs; i++, attr_stats_p++)
    {
      attr_stats_p->id = OR_GET_INT (buf_p);
      buf_p += OR_INT_SIZE;

      attr_stats_p->type = (DB_TYPE) OR_GET_INT (buf_p);
      buf_p += OR_INT_SIZE;

      attr_stats_p->n_btstats = OR_GET_INT (buf_p);
      buf_p += OR_INT_SIZE;

      OR_GET_INT64 (buf_p, &attr_stats_p->ndv);
      buf_p += OR_INT64_SIZE;

      if (attr_stats_p->n_btstats <= 0)
	{
	  attr_stats_p->bt_stats = NULL;
	  continue;
	}

      attr_stats_p->bt_stats = (BTREE_STATS *) db_ws_alloc (attr_stats_p->n_btstats * sizeof (BTREE_STATS));
      if (attr_stats_p->bt_stats == NULL)
	{
	  stats_free_statistics (class_stats_p);
	  return NULL;
	}
      memset (attr_stats_p->bt_stats, 0, attr_stats_p->n_btstats * sizeof (BTREE_STATS));

      for (j = 0, btree_stats_p = attr_stats_p->bt_stats; j < attr_stats_p->n_btstats; j++, btree_stats_p++)
	{
	  OR_GET_BTID (buf_p, &btree_stats_p->btid);
	  buf_p += OR_BTID_ALIGNED_SIZE;

	  btree_stats_p->leafs = OR_GET_INT (buf_p);
	  buf_p += OR_INT_SIZE;

	  btree_stats_p->pages = OR_GET_INT (buf_p);
	  buf_p += OR_INT_SIZE;

	  btree_stats_p->height = OR_GET_INT (buf_p);
	  buf_p += OR_INT_SIZE;

	  btree_stats_p->has_function = OR_GET_INT (buf_p);
	  buf_p += OR_INT_SIZE;

	  OR_GET_INT64 (buf_p, &btree_stats_p->keys);
	  buf_p += OR_INT64_SIZE;

	  buf_p = or_unpack_domain (buf_p, &btree_stats_p->key_type, 0);

	  if (TP_DOMAIN_TYPE (btree_stats_p->key_type) == DB_TYPE_MIDXKEY)
	    {
	      btree_stats_p->pkeys_size = tp_domain_size (btree_stats_p->key_type->setdomain);
	    }
	  else
	    {
	      btree_stats_p->pkeys_size = 1;
	    }

	  /* cut-off to stats */
	  if (btree_stats_p->pkeys_size > BTREE_STATS_PKEYS_NUM)
	    {
	      btree_stats_p->pkeys_size = BTREE_STATS_PKEYS_NUM;
	    }

	  btree_stats_p->pkeys = (INT64 *) db_ws_alloc (btree_stats_p->pkeys_size * sizeof (INT64));
	  if (btree_stats_p->pkeys == NULL)
	    {
	      stats_free_statistics (class_stats_p);
	      return NULL;
	    }

	  assert (btree_stats_p->pkeys_size <= BTREE_STATS_PKEYS_NUM);
	  for (k = 0; k < btree_stats_p->pkeys_size; k++)
	    {
	      OR_GET_INT64 (buf_p, &btree_stats_p->pkeys[k]);
	      buf_p += OR_INT64_SIZE;
	    }
	}
    }

  /* validate key stats info */
  assert (class_stats_p->heap_num_objects >= 0);
  for (i = 0, attr_stats_p = class_stats_p->attr_stats; i < class_stats_p->n_attrs; i++, attr_stats_p++)
    {
      for (j = 0, btree_stats_p = attr_stats_p->bt_stats; j < attr_stats_p->n_btstats; j++, btree_stats_p++)
	{
	  assert (btree_stats_p->keys >= 0);
	  btree_stats_p->keys = MIN (btree_stats_p->keys, class_stats_p->heap_num_objects);
	  for (k = 0; k < btree_stats_p->pkeys_size; k++)
	    {
	      assert (btree_stats_p->pkeys[k] >= 0);
	      btree_stats_p->pkeys[k] = MIN (btree_stats_p->pkeys[k], btree_stats_p->keys);
	    }
	}
    }

  return class_stats_p;
}

/*
 * stats_free_statistics () - Frees the given CLASS_STAT structure
 *   return: void
 *   class_statsp(in): class statistics to be freed
 */
void
stats_free_statistics (CLASS_STATS * class_statsp)
{
  ATTR_STATS *attr_statsp;
  int i, j;

  if (class_statsp)
    {
      if (class_statsp->attr_stats)
	{
	  for (i = 0, attr_statsp = class_statsp->attr_stats; i < class_statsp->n_attrs; i++, attr_statsp++)
	    {
	      if (attr_statsp->bt_stats)
		{
		  for (j = 0; j < attr_statsp->n_btstats; j++)
		    {
		      if (attr_statsp->bt_stats[j].pkeys)
			{
			  db_ws_free (attr_statsp->bt_stats[j].pkeys);
			  attr_statsp->bt_stats[j].pkeys = NULL;
			}
		    }

		  db_ws_free (attr_statsp->bt_stats);
		  attr_statsp->bt_stats = NULL;
		}
	    }
	  db_ws_free (class_statsp->attr_stats);
	  class_statsp->attr_stats = NULL;
	}

      db_ws_free (class_statsp);
    }
}

/*
 * stats_dump () - Dumps the given statistics about a class
 *   return:
 *   classname(in): The name of class to be printed
 *   fp(in):
 */
void
stats_dump (const char *class_name_p, FILE * file_p)
{
  MOP class_mop;
  CLASS_STATS *class_stats_p;
  ATTR_STATS *attr_stats_p;
  BTREE_STATS *bt_stats_p;
  SM_CLASS *smclass_p;
  SM_CLASS_CONSTRAINT *cons_p;
  int i, j, k;
  const char *name_p;
  const char *index_name_p;
  const char *prefix_p = "";
  time_t tloc;

  class_mop = sm_find_class (class_name_p);
  if (class_mop == NULL)
    {
      fprintf (file_p, "\nERROR: %s\n", er_msg ());
      return;
    }

  smclass_p = sm_get_class_with_statistics (class_mop);
  if (smclass_p == NULL)
    {
      return;
    }

  class_stats_p = smclass_p->stats;
  if (class_stats_p == NULL)
    {
      return;
    }

  tloc = (time_t) class_stats_p->time_stamp;

  fprintf (file_p, "\nCLASS STATISTICS\n");
  fprintf (file_p, "****************\n");
  fprintf (file_p, " Class name: %s", class_name_p);
  if (tloc == 0)
    {
      fprintf (file_p, " (The 'stats' is not updated)\n");
    }
  else
    {
      fprintf (file_p, " Timestamp: %s", ctime (&tloc));
    }
  fprintf (file_p, " Total pages in class heap: %d\n", class_stats_p->heap_num_pages);
  fprintf (file_p, " Total objects: %lld\n", (long long) class_stats_p->heap_num_objects);
  fprintf (file_p, " Number of attributes: %d\n", class_stats_p->n_attrs);

  for (i = 0; i < class_stats_p->n_attrs; i++)
    {
      attr_stats_p = &(class_stats_p->attr_stats[i]);

      name_p = sm_get_att_name (class_mop, attr_stats_p->id);
      fprintf (file_p, " Attribute: %s (", (name_p ? name_p : "not found"));
      fprintf (file_p, "%s)\n", pr_type_name (attr_stats_p->type));
      fprintf (file_p, "    Number of Distinct Values: %lld\n", (long long) attr_stats_p->ndv);

      if (attr_stats_p->n_btstats > 0)
	{
	  fprintf (file_p, "    B+tree statistics:\n");

	  for (j = 0; j < attr_stats_p->n_btstats; j++)
	    {
	      bt_stats_p = &(attr_stats_p->bt_stats[j]);

	      index_name_p = NULL;
	      for (cons_p = smclass_p->constraints; cons_p != NULL; cons_p = cons_p->next)
		{
		  if (SM_IS_CONSTRAINT_INDEX_FAMILY (cons_p->type)
		      && BTID_IS_EQUAL (&bt_stats_p->btid, &cons_p->index_btid))
		    {
		      index_name_p = cons_p->name;
		      break;
		    }
		}

	      fprintf (file_p, "        Index: %s , BTID: { %d , %d }\n", (index_name_p ? index_name_p : "not found"),
		       bt_stats_p->btid.vfid.volid, bt_stats_p->btid.vfid.fileid);
	      fprintf (file_p, "        Cardinality: %lld (", (long long) bt_stats_p->keys);

	      prefix_p = "";
	      assert (bt_stats_p->pkeys_size <= BTREE_STATS_PKEYS_NUM);
	      for (k = 0; k < bt_stats_p->pkeys_size; k++)
		{
		  fprintf (file_p, "%s%lld", prefix_p, (long long) bt_stats_p->pkeys[k]);
		  prefix_p = ",";
		}
	      fprintf (file_p, ") ,");
	      fprintf (file_p, " Total pages: %d , Leaf pages: %d , Height: %d\n", bt_stats_p->pages,
		       bt_stats_p->leafs, bt_stats_p->height);
	    }
	}
      fprintf (file_p, "\n");
    }

  fprintf (file_p, "\n\n");
}

/*
 * stats_ndv_dump () - Dumps the stored NDV of every attribute of a class.
 *   return:
 *   classname(in): The name of class to be printed
 *   fp(in):
 *
 * Note: read-only; prints the values collected by the last UPDATE STATISTICS
 *       and never triggers a new collection.
 */
void
stats_ndv_dump (const char *class_name_p, FILE * file_p)
{
  MOP class_mop;
  SM_CLASS *smclass_p;
  CLASS_STATS *class_stats_p;
  ATTR_STATS *attr_stats_p;
  const char *name_p;
  time_t tloc;
  int i;

  class_mop = sm_find_class (class_name_p);
  if (class_mop == NULL)
    {
      fprintf (file_p, "\nERROR: %s\n", er_msg ());
      return;
    }

  smclass_p = sm_get_class_with_statistics (class_mop);
  if (smclass_p == NULL || smclass_p->stats == NULL)
    {
      fprintf (file_p, "\nNo statistics available for \"%s\".\n\n", class_name_p);
      return;
    }
  class_stats_p = smclass_p->stats;

  fprintf (file_p, "\nNumber of Distinct Values\n");
  fprintf (file_p, "****************\n");
  fprintf (file_p, " Class name: %s", class_name_p);
  tloc = (time_t) class_stats_p->time_stamp;
  if (tloc == 0)
    {
      fprintf (file_p, " (The 'stats' is not updated)\n");
    }
  else
    {
      fprintf (file_p, " Timestamp: %s", ctime (&tloc));
    }

  for (i = 0; i < class_stats_p->n_attrs; i++)
    {
      attr_stats_p = &(class_stats_p->attr_stats[i]);
      name_p = sm_get_att_name (class_mop, attr_stats_p->id);
      fprintf (file_p, " Attribute: %s (%s)\n", (name_p ? name_p : "not found"), pr_type_name (attr_stats_p->type));
      fprintf (file_p, "    Number of Distinct Values: %lld\n", (long long) attr_stats_p->ndv);
    }

  fprintf (file_p, "\n");
}
