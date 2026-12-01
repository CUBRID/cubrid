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
 * query_hash_join.c
 */

#include "query_hash_join.h"

#include "dbtype.h"		/* db_make_null */
#include "error_manager.h"	/* er_errid, NO_ERROR, assert_release_error */
#include "fetch.h"		/* fetch_val_list */
#include "list_file.h"		/* qfile_open_list, qfile_close_list */
#include "memory_alloc.h"	/* CEIL_PTVDIV */
#include "object_representation.h"	/* TP_DOMAIN */
#include "perf_monitor.h"	/* perfmon_get_from_statistic, PSTAT_... */
#include "px_hash_join.hpp"	/* parallel_query::hash_join::... */
#include "px_parallel.hpp"	/* parallel_query::compute_parallel_degree */
#include "px_worker_manager.hpp"	/* parallel_query::worker_manager */
#include "qfile_tuple_layout.h"	/* qfile_slot_read_column_value, qfile_slot_get_column_data */
#include "query_executor.h"	/* qexec_insert_tuple_into_list */
#include "query_hash_join_constants.hpp"	/* HASHJOIN_PART_MAX_CNT, HASHJOIN_SPLIT_FREE_PAGE_MAX_CNT */
#include "query_hash_join_split.hpp"	/* hjoin_get_split_part_id, HASHJOIN_SPLIT_WRITER, ... */
#include "query_list.h"		/* JOIN_TYPE */
#include "query_manager.h"	/* QMGR_TEMP_FILE */
#include "query_opfunc.h"	/* qdata_get_valptr_type_list */
#include "system_parameter.h"	/* prm_get_bigint_value, PRM_ID_... */
#include "thread_entry.hpp"	/* THREAD_ENTRY */
#include "xasl.h"		/* XASL_NODE, HASHJOIN_PROC_NODE */
#include "domain_rules.h"	/* domain_compare_values */
#include "object_domain_convert.h"	/* tp_value_find_converter, tp_value_convert */

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/*
 * Macro Definitions
 */

/* part of max_hash_list_scan_size a partition aims at, so that a partition sized by estimate still fits */
#define PARTITION_FILL_FACTOR 0.8

/* splits a context may come from: the single context is split, and a partition of it is split again */
#define HASHJOIN_SPLIT_MAX_LEVEL 2

/*
 * Function Declarations
 */

/* Hash Join Execution */
static int hjoin_execute_partitions (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager);
static int hjoin_outer_fill_null_values (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager,
					 HASHJOIN_CONTEXT * context, QFILE_LIST_ID * list_id);
static int hjoin_execute_internal (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
				   QFILE_LIST_ID * list_id);

/* Hash Join Manager */
static int hjoin_init_manager (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, XASL_NODE * xasl,
			       QUERY_ID query_id, VAL_DESCR * val_descr);
static void hjoin_clear_manager (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager);

/* Hash Join Type List */
static int hjoin_init_merge_type_list (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager,
				       QFILE_TUPLE_VALUE_TYPE_LIST * type_list);
static int hjoin_change_to_merge_type_list (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager);

/* Hash Join Domain Info */
static int hjoin_init_domain_info (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager,
				   HASHJOIN_DOMAIN_INFO * domain_info);

/* Hash Join Partitioning */
static HASHJOIN_STATUS hjoin_try_partition (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager,
					    HASHJOIN_CONTEXT * single_context);
static int hjoin_check_partition (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context);
static UINT64 hjoin_calc_part_cnt (QFILE_LIST_ID * build_list_id, UINT64 mem_limit);
static bool hjoin_is_null_key_partition (HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context);
static int hjoin_prepare_partition (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
				    HASHJOIN_SPLIT_INFO * split_info);
static int hjoin_split_context (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
				HASHJOIN_SPLIT_INFO * split_info, HASHJOIN_STATUS status);
static int hjoin_build_partitions (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
				   HASHJOIN_SPLIT_INFO * split_info);
static int hjoin_split_qlist (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
			      HASHJOIN_INPUT_SPLIT_INFO * split_info, HASHJOIN_SPLIT_STAGING_BUFFER * staging_buffer,
			      HASHJOIN_SPLIT_LANDING_BUFFER * landing_buffer, HASH_SCAN_KEY * temp_key);
static int hjoin_split_tuples (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
			       HASHJOIN_FETCH_INFO * fetch_info, QFILE_LIST_SCAN_ID * list_scan_id,
			       HASHJOIN_SPLIT_WRITER * split_writer, HASH_SCAN_KEY * temp_key);
static int hjoin_resplit_tuples (THREAD_ENTRY * thread_p, HASHJOIN_CONTEXT * context, QFILE_LIST_SCAN_ID * list_scan_id,
				 HASHJOIN_SPLIT_WRITER * split_writer);
static int hjoin_resplit_partitions (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_STATUS status);

/* Hash Join Parallel */
static HASHJOIN_STATUS hjoin_try_parallel (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager,
					   HASHJOIN_CONTEXT * single_context);
static HASHJOIN_STATUS hjoin_try_parallel_probe (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager,
						 HASHJOIN_CONTEXT * single_context);

/* Hash Join Worker Temp Files */
static int hjoin_init_worker_tfiles (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager);
static void hjoin_clear_worker_tfiles (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager);

/* Hash Join Split Info */
static int hjoin_init_split_info (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
				  HASHJOIN_SPLIT_INFO * split_info);
static void hjoin_clear_split_info (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager,
				    HASHJOIN_SPLIT_INFO * split_info);

/* Hash Join Context */
static int hjoin_init_context (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context);
static void hjoin_clear_context (THREAD_ENTRY * thread_p, HASHJOIN_CONTEXT * context);
static void hjoin_destroy_qlist (THREAD_ENTRY * thread_p, HASHJOIN_CONTEXT * context);
static int hjoin_init_part_contexts (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
				     HASHJOIN_SPLIT_INFO * split_info, HASHJOIN_CONTEXT ** part_contexts);
static void hjoin_clear_part_contexts (THREAD_ENTRY * thread_p, HASHJOIN_CONTEXT * part_contexts, UINT32 part_cnt);
static int hjoin_init_exec_contexts (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager);
static void hjoin_clear_exec_contexts (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager);

/* Hash List Scan */
static UINT64 hjoin_calc_hash_table_size (QFILE_LIST_ID * list_id, HASH_METHOD method);

/* Hash Join Processing */
static HASHJOIN_STATUS hjoin_check_empty_inputs (HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context);
STATIC_INLINE int hjoin_fetch_val_list (THREAD_ENTRY * thread_p, HASHJOIN_FETCH_INFO * probe,
					HASHJOIN_FETCH_INFO * build, VAL_DESCR * val_descr)
  __attribute__ ((ALWAYS_INLINE));

/* Build Phase */
static int hjoin_build (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context);
static int hjoin_build_key (THREAD_ENTRY * thread_p, HASH_LIST_SCAN * hash_scan,
			    QFILE_LIST_SCAN_ID * list_scan_id, QFILE_TUPLE_RECORD * tuple_record);
static HJOIN_PREHASH *hjoin_prehash_for_build (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager,
					       HASHJOIN_CONTEXT * context);
static void hjoin_prehash_done (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager);
#if !defined (NDEBUG)
static int hjoin_prehash_check (THREAD_ENTRY * thread_p, HASHJOIN_FETCH_INFO * build, HASH_SCAN_KEY * key,
				bool is_null_row, UINT32 hash_key, HASH_METHOD hash_method);
#endif /* !NDEBUG */

/* Probe Phase */
static int hjoin_probe (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
			QFILE_LIST_ID * list_id);
static int hjoin_inner_probe (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
			      QFILE_LIST_ID * list_id);
static int hjoin_outer_probe (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
			      QFILE_LIST_ID * list_id);

/*
 * Function Definitions
 */

/*
 * qexec_hash_join() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   xasl(in): XASL node for hash join execution.
 *   query_id(in): Query identifier.
 *   val_descr(in): Value descriptor for query evaluation.
 */
int
qexec_hash_join (THREAD_ENTRY * thread_p, XASL_NODE * xasl, QUERY_ID query_id, VAL_DESCR * val_descr)
{
  HASHJOIN_MANAGER manager;
  HASHJOIN_CONTEXT *single_context;
  HASHJOIN_STATUS status, part_status;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (xasl != NULL);
  assert (query_id != NULL_QUERY_ID);

  single_context = &manager.single_context;

  error = hjoin_init_manager (thread_p, &manager, xasl, query_id, val_descr);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  status = hjoin_check_empty_inputs (&manager, single_context);
  single_context->status = status;
  if (status == HASHJOIN_STATUS_END)
    {
      /* nothing to join: xasl->list_id stays as it is */
      goto cleanup;
    }

  /* the result list: the single context and the partitions append to it,
   * and the join tasks merge their lists into it */
  single_context->list_id =
    qfile_open_list (thread_p, &manager.type_list, NULL, manager.query_id, manager.qlist_flag, NULL);
  if (single_context->list_id == NULL)
    {
      goto error_exit;
    }

  switch (status)
    {
    case HASHJOIN_STATUS_FILL_NULL_VALUES:
      error = hjoin_outer_fill_null_values (thread_p, &manager, single_context, single_context->list_id);
      break;

    case HASHJOIN_STATUS_TRY:
      part_status = hjoin_try_partition (thread_p, &manager, single_context);
      single_context->status = part_status;
      switch (part_status)
	{
	case HASHJOIN_STATUS_SINGLE:
	  /* monitor */
	  perfmon_inc_stat (thread_p, PSTAT_QM_NUM_HASHJOINS);

	  error = hjoin_execute (thread_p, &manager, single_context, single_context->list_id);

	  if (thread_is_on_trace (thread_p))
	    {
	      xasl->executed_parallelism = manager.num_parallel_threads;
	    }
	  break;

	case HASHJOIN_STATUS_PARTITION:
	  /* monitor */
	  perfmon_inc_stat (thread_p, PSTAT_QM_NUM_HASHJOINS_PARTITIONED);

	  error = hjoin_execute_partitions (thread_p, &manager);
	  break;

#if defined (SERVER_MODE)
	case HASHJOIN_STATUS_PARALLEL:
	  /* monitor */
	  perfmon_inc_stat (thread_p, PSTAT_QM_NUM_HASHJOINS_PARALLEL);

	  if (thread_is_on_trace (thread_p))
	    {
	      xasl->executed_parallelism = manager.num_parallel_threads;
	    }

	  // *INDENT-OFF*
	  error = parallel_query::hash_join::execute_partitions (*thread_p, &manager);
	  // *INDENT-ON*
	  break;
#endif /* defined (SERVER_MODE) */

	case HASHJOIN_STATUS_ERROR:
	  /* hjoin_try_partition always retries as HASHJOIN_STATUS_SINGLE;
	   * except for ER_INTERRUPTED, never returns HASHJOIN_STATUS_ERROR */
	  error = er_errid ();
	  assert_release_error (error == ER_INTERRUPTED);
	  goto error_exit;

	case HASHJOIN_STATUS_END:
	  /* hjoin_check_empty_inputs guarantees HASHJOIN_STATUS_END cannot occur here */
	default:
	  /* impossible case */
	  assert_release_error (false);
	  goto error_exit;
	}
      break;

    case HASHJOIN_STATUS_END:
      /* hjoin_check_empty_inputs returning HASHJOIN_STATUS_END has gone to cleanup already */
    case HASHJOIN_STATUS_ERROR:
    default:
      /* impossible case */
      assert_release_error (false);
      goto error_exit;
    }

  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  /* Check if qfile_close_list was called */
  assert (single_context->list_id->last_pgptr == NULL);

  qfile_destroy_list (thread_p, xasl->list_id);	/* may be unnecessary */
  assert (!XASL_IS_FLAGED (xasl, XASL_TOP_MOST_XASL) || QFILE_LIST_IS_BACKWARD (single_context->list_id));
  error = qfile_copy_list_id (xasl->list_id, single_context->list_id, false, QFILE_MOVE_DEPENDENT);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }
  QFILE_FREE_AND_INIT_LIST_ID (single_context->list_id);

  ASSERT_NO_ERROR_OR_INTERRUPTED ();

cleanup:
  /* once the join opens its list file, it wrote the out list the plan gave it unless hjoin_change_to_merge_type_list ()
   * dropped it */
  xasl->proc.hashjoin.has_pass_through = (single_context->outptr_list == xasl->outptr_list);

  if (thread_is_on_trace (thread_p) && manager.stats_group != NULL)
    {
      manager.stats_group->status = single_context->status;
    }

  hjoin_clear_manager (thread_p, &manager);

  return error;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  goto cleanup;
}

/*
 * hjoin_execute_partitions() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 */
static int
hjoin_execute_partitions (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager)
{
  HASHJOIN_CONTEXT *current_context;
  UINT32 exec_cnt, exec_index;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);

  HASHJOIN_STATS *stats = manager->single_context.stats;
  assert (!thread_is_on_trace (thread_p) || stats != NULL);

  exec_cnt = manager->exec_cnt;

  /* the contexts are executed one by one, so all of them append to the final result list */
  assert (manager->single_context.list_id != NULL);

  for (exec_index = 0; exec_index < exec_cnt; exec_index++)
    {
      current_context = manager->exec_contexts[exec_index];

      error = hjoin_execute (thread_p, manager, current_context, manager->single_context.list_id);

      if (error != NO_ERROR)
	{
	  goto error_exit;
	}

      if (thread_is_on_trace (thread_p))
	{
	  hjoin_trace_merge_stats (stats, current_context->stats, manager->single_context.status);
	}
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  return error;
}

/*
 * hjoin_execute() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): Hash join context containing per-partition state.
 *   list_id(in/out): Result list; it may already hold the tuples of other partitions.
 */
int
hjoin_execute (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context, QFILE_LIST_ID * list_id)
{
  HASHJOIN_STATUS status;
  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (list_id != NULL);

  status = hjoin_check_empty_inputs (manager, context);

  if (hjoin_is_null_key_partition (manager, context))
    {
      status = (status == HASHJOIN_STATUS_TRY) ? HASHJOIN_STATUS_FILL_NULL_VALUES : status;
    }

  context->status = status;

  switch (status)
    {
    case HASHJOIN_STATUS_FILL_NULL_VALUES:
      assert (context != &manager->single_context);
      error = hjoin_outer_fill_null_values (thread_p, manager, context, list_id);
      break;

    case HASHJOIN_STATUS_TRY:
      error = hjoin_execute_internal (thread_p, manager, context, list_id);
      break;

    case HASHJOIN_STATUS_END:
      /* Nothing to do */
      break;

    case HASHJOIN_STATUS_ERROR:
    default:
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
      break;
    }

  /* Check if qfile_close_list was called */
  assert (list_id->last_pgptr == NULL);

  return error;
}

/*
 * hjoin_outer_fill_null_values() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): Hash join context containing per-partition state.
 *   list_id(in/out): Result list; it may already hold the tuples of other partitions.
 */
static int
hjoin_outer_fill_null_values (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
			      QFILE_LIST_ID * list_id)
{
  INT64 start_tuple_cnt = 0;
  QFILE_TUPLE_RECORD overflow_record = QFILE_TUPLE_RECORD_INITIALIZER;
  SCAN_CODE scan_code;

  HASHJOIN_FETCH_INFO *outer, *inner;
  HASHJOIN_FETCH_INFO *build, *probe;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (list_id != NULL);

  HASHJOIN_STATS *stats = context->stats;
  HASHJOIN_START_STATS start_stats = HASHJOIN_START_STATS_INITIALIZER;
  assert (!thread_is_on_trace (thread_p) || stats != NULL);

  error = qfile_reopen_list_as_append_mode (thread_p, list_id);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }
  start_tuple_cnt = list_id->tuple_cnt;

  outer = &context->outer;
  inner = &context->inner;

  switch (manager->join_type)
    {
    case JOIN_LEFT:
    case JOIN_ANTI:
      context->build = inner;
      context->probe = outer;
      break;

    case JOIN_RIGHT:
      context->build = outer;
      context->probe = inner;
      break;

    default:
      /* impossible case */
      assert_release_error (false);
      goto error_exit;
    }

  build = context->build;
  probe = context->probe;

  /* Prevent faults when qfile_close_scan is called */
  probe->list_scan_id.status = S_CLOSED;

  // *INDENT-OFF*
  probe->tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  // *INDENT-ON*

  build->fill_record = NULL;
  probe->fill_record = &probe->tuple_record;

  error = qfile_open_list_scan (probe->list_id, &probe->list_scan_id);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  if (thread_is_on_trace (thread_p))
    {
      hjoin_trace_start (thread_p, &start_stats);

      assert (stats->build.read_rows == 0);
      assert (stats->build.read_keys == 0);
      stats->build.qualified_rows = build->list_id->tuple_cnt;
    }

  if (context->after_join_pred != NULL || context->outptr_list != NULL)
    {
      /* no build match: null-pad the build side for the after-join predicate and the out list */
      for (REGU_VARIABLE_LIST regu_var_p = build->regu_list_pred; regu_var_p != NULL; regu_var_p = regu_var_p->next)
	{
	  pr_clear_value (regu_var_p->value.vfetch_to);
	}
      build->is_ready = true;
    }

  while ((scan_code = qfile_scan_list_next (thread_p, &probe->list_scan_id, &probe->tuple_record, PEEK)) == S_SUCCESS)
    {
      probe->is_ready = false;

      if (context->after_join_pred != NULL)
	{
	  DB_LOGICAL ev_res = hjoin_eval_pred (thread_p, probe, build, context->after_join_pred, context->val_descr);
	  if (ev_res == V_ERROR)
	    {
	      assert_release_error (er_errid () != NO_ERROR);
	      error = er_errid ();
	      break;		/* error_exit */
	    }

	  if (ev_res != V_TRUE)
	    {
	      continue;
	    }
	}			/* if (context->after_join_pred != NULL) */

      /* NULL key on preserved side — emit fill_record (null on null-supplying side) */
      error =
	hjoin_add_tuple_to_list_id (thread_p, context, list_id, outer->fill_record, inner->fill_record,
				    manager->merge_info, &overflow_record);
      if (error != NO_ERROR)
	{
	  break;
	}
    }

  if (thread_is_on_trace (thread_p))
    {
      hjoin_trace_end (thread_p, &stats->probe, &start_stats);
      stats->probe.read_rows = probe->list_id->tuple_cnt;
      assert (stats->probe.read_keys == 0);
      stats->probe.qualified_rows = list_id->tuple_cnt - start_tuple_cnt;
    }

  /* After qfile_open_list_scan, if an error occurs,
   * ensure qfile_close_scan runs here
   * before jumping to error_exit. */
  qfile_close_scan (thread_p, &probe->list_scan_id);

  if (scan_code == S_ERROR || error != NO_ERROR)
    {
      goto error_exit;
    }

  qfile_close_list (thread_p, list_id);

  ASSERT_NO_ERROR_OR_INTERRUPTED ();

cleanup:
  if (overflow_record.tpl != NULL)
    {
      db_private_free_and_init (thread_p, overflow_record.tpl);
    }

  hjoin_destroy_qlist (thread_p, context);

  /* Check if qfile_close_list was called */
  assert (list_id->last_pgptr == NULL);

  return error;

error_exit:
  qfile_close_list (thread_p, list_id);

  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  goto cleanup;
}

/*
 * hjoin_execute_internal() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): Hash join context containing per-partition state.
 *   list_id(in/out): Result list; it may already hold the tuples of other partitions.
 */
static int
hjoin_execute_internal (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
			QFILE_LIST_ID * list_id)
{
  HASHJOIN_FETCH_INFO *outer, *inner;
  HASHJOIN_FETCH_INFO *build = NULL, *probe = NULL;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (list_id != NULL);

  outer = &context->outer;
  inner = &context->inner;

  /* Prevent faults when qfile_close_scan is called */
  outer->list_scan_id.status = S_CLOSED;
  inner->list_scan_id.status = S_CLOSED;

  error = hjoin_init_context (thread_p, manager, context);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  build = context->build;
  probe = context->probe;
  assert (build != NULL);
  assert (probe != NULL);

  /* the hash scan lives in this function only: hjoin_scan_clear () at cleanup frees it on every path */
  error = hjoin_scan_init (thread_p, &context->hash_scan, manager->key_cnt, manager->mem_limit, build->list_id);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  if (thread_is_on_trace (thread_p))
    {
      context->stats->hash_method = context->hash_scan.hash_list_scan_type;
      context->stats->swap_join_inputs = (context->build == outer) ? true : false;
    }

#if defined (SERVER_MODE)
  if (context == &manager->single_context)
    {
      context->status = hjoin_try_parallel_probe (thread_p, manager, context);
      switch (context->status)
	{
	case HASHJOIN_STATUS_SINGLE:
	  if (thread_is_on_trace (thread_p))
	    {
	      assert (context->stats != NULL);
	      assert (context->stats->num_parallel_threads == 0);
	    }
	  break;

	case HASHJOIN_STATUS_PARALLEL_PROBE:
	  if (thread_is_on_trace (thread_p))
	    {
	      assert (context->stats != NULL);
	      context->stats->num_parallel_threads = manager->num_parallel_threads;
	    }
	  break;

	case HASHJOIN_STATUS_ERROR:
	  goto error_exit;

	default:
	  /* impossible case */
	  assert_release_error (false);
	  goto error_exit;
	}
    }
#endif /* defined (SERVER_MODE) */

  error = qfile_open_list_scan (build->list_id, &build->list_scan_id);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = hjoin_build (thread_p, manager, context);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = qfile_open_list_scan (probe->list_id, &probe->list_scan_id);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = hjoin_probe (thread_p, manager, context, list_id);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();

cleanup:
  /* build and probe are still NULL when hjoin_init_context () fails */
  qfile_close_scan (thread_p, &outer->list_scan_id);
  qfile_close_scan (thread_p, &inner->list_scan_id);

  hjoin_destroy_qlist (thread_p, context);

  hjoin_scan_clear (thread_p, &context->hash_scan);

  return error;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  goto cleanup;
}

/*
 * hjoin_init_manager() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in/out): Hash join manager to initialize.
 *   xasl(in): XASL node for hash join execution.
 *   query_id(in): Query identifier.
 *   val_descr(in): Value descriptor for query evaluation.
 */
static int
hjoin_init_manager (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, XASL_NODE * xasl, QUERY_ID query_id,
		    VAL_DESCR * val_descr)
{
  HASHJOIN_PROC_NODE *proc;
  QFILE_LIST_MERGE_INFO *merge_info;
  QFILE_LIST_ID *outer_list_id, *inner_list_id;
  HASHJOIN_DOMAIN_INFO *domain_info;
  HASHJOIN_CONTEXT *context;

  QFILE_TUPLE_VALUE_TYPE_LIST *type_list = NULL;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (xasl != NULL);

  memset (manager, 0, sizeof (HASHJOIN_MANAGER));

  proc = &xasl->proc.hashjoin;
  assert (xasl->spec_list == NULL);

  /* released by hjoin_clear_manager () whatever this join does with it */
  manager->prehash = &proc->prehash;

  manager->outer = &proc->outer;
  manager->inner = &proc->inner;
  assert (manager->outer->xasl != NULL);
  assert (manager->inner->xasl != NULL);

  merge_info = &proc->merge_info;
  manager->merge_info = merge_info;

  manager->has_ineligible = proc->has_ineligible;
  /* merge_info's columns besides the out list are kept only in case the join runs in parallel
   * (qo_init_merge_info ()) */
  assert (manager->has_ineligible == (xasl->outptr_list != NULL && merge_info->ls_pos_cnt > 0));

  outer_list_id = manager->outer->xasl->list_id;
  inner_list_id = manager->inner->xasl->list_id;
  assert (outer_list_id != NULL);
  assert (inner_list_id != NULL);

  /* When aptr_list is executed in qexec_execute_mainblock_internal,
   * it checks the results from outer_xasl and inner_xasl in merge_info.
   * If either has no result, the other is skipped,
   * and the skipped node can have a type count of 0 in list_id.type_list. */
  if (outer_list_id->type_list.type_cnt == 0 || inner_list_id->type_list.type_cnt == 0)
    {
      return NO_ERROR;
    }

  assert (outer_list_id->type_list.domp != NULL);
  assert (inner_list_id->type_list.domp != NULL);

  manager->join_type = merge_info->join_type;
  manager->key_cnt = merge_info->ls_column_cnt;

  manager->num_parallel_threads = xasl->parallelism;

  manager->query_id = query_id;

  manager->mem_limit = prm_get_bigint_value (PRM_ID_MAX_HASH_LIST_SCAN_SIZE);

  domain_info = &proc->domain_info;
  error = hjoin_init_domain_info (thread_p, manager, domain_info);
  if (error != NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      return er_errid ();
    }

  /* single_context */
  context = &manager->single_context;

  assert (context->list_id == NULL);

  context->outer.list_id = outer_list_id;
  context->outer.input = &domain_info->outer;
  context->outer.coerce_domains = domain_info->coerce_domains;
  context->outer.regu_list_pred = proc->outer.regu_list_pred;

  context->inner.list_id = inner_list_id;
  context->inner.input = &domain_info->inner;
  context->inner.coerce_domains = domain_info->coerce_domains;
  context->inner.regu_list_pred = proc->inner.regu_list_pred;

  /* Set in hjoin_init_context or hjoin_outer_fill_null_values. */
  assert (context->build == NULL);
  assert (context->probe == NULL);

  context->outptr_list = xasl->outptr_list;
  context->during_join_pred = xasl->during_join_pred;
  context->after_join_pred = xasl->after_join_pred;
  context->val_descr = val_descr;

  context->hash_multiplier = 1;	/* the mixed hash key itself */

  assert (context->status == HASHJOIN_STATUS_NONE);

  /* contexts */
  assert (context->child_contexts == NULL);
  assert (context->child_cnt == 0);

  /* type_list */
  type_list = &manager->type_list;
  if (context->outptr_list != NULL)
    {
      error = qdata_get_valptr_type_list (thread_p, context->outptr_list, type_list);
    }
  else
    {
      error = hjoin_init_merge_type_list (thread_p, manager, type_list);
    }
  if (error != NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      return er_errid ();
    }

  manager->qlist_merge_method = HASHJOIN_MERGE_CONNECT;
  manager->qlist_flag =
    (manager->qlist_merge_method == HASHJOIN_MERGE_CONNECT) ? QFILE_FLAG_ALL | QFILE_FLAG_NO_MEMBUF : QFILE_FLAG_ALL;
  manager->qlist_flag |= XASL_LIST_BACKWARD_FLAG (xasl);	/* result lists are promoted to xasl->list_id */

  assert (manager->px_worker_manager == NULL);

  /* stats_group */
  if (thread_is_on_trace (thread_p))
    {
      manager->stats_group = &proc->stats_group;
      memset (manager->stats_group, 0, sizeof (HASHJOIN_STATS_GROUP));

      context->stats = &manager->stats_group->stats;
    }
  else
    {
      assert (manager->stats_group == NULL);
      assert (context->stats == NULL);
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;
}

/*
 * hjoin_clear_manager() -
 *   return: None.
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager to clear.
 */
static void
hjoin_clear_manager (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager)
{
  HASHJOIN_CONTEXT *single_context;
  HASHJOIN_CONTEXT *contexts = NULL, *current_context;
  UINT32 context_cnt, context_index;

  assert (thread_p != NULL);
  assert (manager != NULL);

  single_context = &manager->single_context;

  if (single_context->list_id != NULL)
    {
      qfile_close_list (thread_p, single_context->list_id);
      qfile_destroy_list (thread_p, single_context->list_id);
      QFILE_FREE_AND_INIT_LIST_ID (single_context->list_id);
    }

  hjoin_destroy_qlist (thread_p, single_context);

  /* the references before the contexts */
  hjoin_clear_exec_contexts (thread_p, manager);

  if (single_context->child_contexts != NULL)
    {
      contexts = single_context->child_contexts;
      context_cnt = single_context->child_cnt;
      assert (context_cnt > 1);

      for (context_index = 0; context_index < context_cnt; context_index++)
	{
	  current_context = &contexts[context_index];

	  /* A parallel probe context owns its result list, left here if the join failed before it was merged.
	   * A partition context has input lists only: hjoin_execute takes the result list as an argument. */
#if defined (SERVER_MODE)
	  if (current_context->status == HASHJOIN_STATUS_PARALLEL_PROBE)
	    {
	      parallel_query::hash_join::clear_context (*thread_p, current_context);
	    }
	  else
#endif /* defined (SERVER_MODE) */
	    {
	      hjoin_clear_context (thread_p, current_context);
	    }
	}

      free_and_init (contexts);

      single_context->child_contexts = NULL;
      single_context->child_cnt = 0;
    }
  else
    {
      assert (single_context->child_cnt == 0);
    }

  /* after the contexts: their partition lists borrow the worker tfiles */
  hjoin_clear_worker_tfiles (thread_p, manager);

  if (manager->type_list.domp != NULL)
    {
      db_private_free_and_init (thread_p, manager->type_list.domp);
    }

  if (manager->prehash != NULL)
    {
      /* the input's hashes are of no use past the build: freed by the thread that armed them, the one running
       * the join */
      hjoin_prehash_release (thread_p, manager->prehash);
      manager->prehash = NULL;
    }

#if defined (SERVER_MODE)
  if (manager->px_worker_manager != NULL)
    {
      manager->px_worker_manager->release_workers ();
      manager->px_worker_manager = NULL;
    }

  if (manager->px_worker_stats != NULL)
    {
      db_private_free_and_init (thread_p, manager->px_worker_stats);
    }
#else
  assert (manager->px_worker_manager == NULL);
  assert (manager->px_worker_stats == NULL);
  assert (thread_p->m_px_stats == NULL);
#endif /* defined (SERVER_MODE) */
}

/*
 * hjoin_init_merge_type_list() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   type_list(out): Type list of the columns merge_info writes: input columns and a reserved hash key, if any.
 */
static int
hjoin_init_merge_type_list (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager,
			    QFILE_TUPLE_VALUE_TYPE_LIST * type_list)
{
  QFILE_LIST_MERGE_INFO *merge_info;
  QFILE_LIST_ID *outer_list_id, *inner_list_id;
  int type_cnt, type_index;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (type_list != NULL);
  assert (type_list->domp == NULL);
  assert (type_list->type_cnt == 0);

  merge_info = manager->merge_info;
  assert (merge_info->ls_pos_cnt > 0);
  assert (merge_info->ls_pos_list != NULL);

  outer_list_id = manager->outer->xasl->list_id;
  inner_list_id = manager->inner->xasl->list_id;

  type_cnt = merge_info->ls_pos_cnt;

  type_list->domp = (TP_DOMAIN **) db_private_alloc (thread_p, type_cnt * sizeof (TP_DOMAIN *));
  if (type_list->domp == NULL)
    {
      assert_release_error (er_errid () != NO_ERROR);
      return er_errid ();
    }

  type_list->type_cnt = type_cnt;

  for (type_index = 0; type_index < type_cnt; type_index++)
    {
      if (merge_info->ls_pos_list[type_index] == QFILE_RESERVED_HASH_KEY_POS)
	{
	  type_list->domp[type_index] = tp_domain_resolve_default (DB_TYPE_INTEGER);
	}
      else if (merge_info->ls_outer_inner_list[type_index] == QFILE_OUTER_LIST)
	{
	  type_list->domp[type_index] = outer_list_id->type_list.domp[merge_info->ls_pos_list[type_index]];
	}
      else
	{
	  type_list->domp[type_index] = inner_list_id->type_list.domp[merge_info->ls_pos_list[type_index]];
	}
    }

  return NO_ERROR;
}

/*
 * hjoin_change_to_merge_type_list() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *
 * A join that runs in parallel writes its own columns (merge_info) instead of an out list with an SP that a parallel
 * worker may not run (has_ineligible), and the wrapper reads them (qexec_execute_mainblock_internal ()).
 *
 * It drops outptr_list as well: the workers write each row through merge_info, and has_pass_through turns false. The
 * partition contexts that hjoin_prepare_partition () makes after it copy the single context's, so a later fallback
 * that runs them in serial writes the rows the merge type list describes.
 */
static int
hjoin_change_to_merge_type_list (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager)
{
  QFILE_TUPLE_VALUE_TYPE_LIST merge_type_list = { };
  HASHJOIN_CONTEXT *single_context;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);

  single_context = &manager->single_context;
  assert (single_context->child_contexts == NULL);

  /* a single context that falls back from parallel partition contexts has dropped it already */
  if (!manager->has_ineligible || single_context->outptr_list == NULL)
    {
      return NO_ERROR;
    }

  error = hjoin_init_merge_type_list (thread_p, manager, &merge_type_list);
  if (error != NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      return er_errid ();
    }

  assert (manager->type_list.domp != NULL);
  db_private_free_and_init (thread_p, manager->type_list.domp);
  manager->type_list = merge_type_list;

  single_context->outptr_list = NULL;

  return NO_ERROR;
}

/*
 * hjoin_init_domain_info() - the join columns' domains, common domains, converters and comparisons of this execution:
 *   decided at unpack from the inputs' compiled column domains (unpack refuses a join it cannot decide)
 *   return: NO_ERROR
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   domain_info(in): Domain information for join columns.
 */
static int
hjoin_init_domain_info (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_DOMAIN_INFO * domain_info)
{
  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (domain_info != NULL && domain_info->decided);
  assert (manager->merge_info != NULL);
  assert (domain_info->outer.domains != NULL && domain_info->outer.value_indexes != NULL);
  assert (domain_info->inner.domains != NULL && domain_info->inner.value_indexes != NULL);

#if !defined (NDEBUG)
  assert (manager->outer != NULL && manager->outer->xasl != NULL && manager->outer->xasl->list_id != NULL);
  assert (manager->inner != NULL && manager->inner->xasl != NULL && manager->inner->xasl->list_id != NULL);
  const QFILE_LIST_ID *outer_list_id = manager->outer->xasl->list_id;
  const QFILE_LIST_ID *inner_list_id = manager->inner->xasl->list_id;
  for (int domain_index = 0; domain_index < manager->merge_info->ls_column_cnt; domain_index++)
    {
      const TP_DOMAIN *outer = outer_list_id->type_list.domp[domain_info->outer.value_indexes[domain_index]];
      const TP_DOMAIN *inner = inner_list_id->type_list.domp[domain_info->inner.value_indexes[domain_index]];
      /* the lists were opened with the domains unpack read */
      assert (outer != NULL && inner != NULL);
      assert (TP_DOMAIN_TYPE (outer) == TP_DOMAIN_TYPE (domain_info->outer.domains[domain_index])
	      && outer->precision == domain_info->outer.domains[domain_index]->precision
	      && outer->scale == domain_info->outer.domains[domain_index]->scale);
      assert (TP_DOMAIN_TYPE (inner) == TP_DOMAIN_TYPE (domain_info->inner.domains[domain_index])
	      && inner->precision == domain_info->inner.domains[domain_index]->precision
	      && inner->scale == domain_info->inner.domains[domain_index]->scale);
    }
#endif

  return NO_ERROR;
}

/* A join column value coerced as tp_value_coerce does, where no converter does it (domain_decide_hash_join_key):
 * a JSON value's scalar, which converts by its own type. */
static TP_DOMAIN_STATUS
hjoin_coerce_key (const DB_VALUE * value, DB_VALUE * result, const TP_DOMAIN * domain, date_conversion_error *)
{
  return tp_value_coerce (value, result, domain);
}

/*
 * hjoin_key_converter () - the converter of one input's join column value into its key's common domain, by the kind
 *   the compiler decided (domain_decide_hash_join_key); NULL for a value hashed as it is
 */
TP_VALUE_CONVERTER
hjoin_key_converter (int conv_kind, DB_TYPE source, const TP_DOMAIN * common)
{
  return conv_kind == DOMAIN_HASH_KEY_COERCED ? hjoin_coerce_key
    : conv_kind == DOMAIN_HASH_KEY_CONVERTED ? tp_value_find_converter (source, common, DOMAIN_CONVERT_IMPLICIT) : NULL;
}

/*
 * hjoin_try_partition() -
 *   return: One of the following HASHJOIN_STATUS values:
 *           - HASHJOIN_STATUS_SINGLE: Partitioning is not needed or falls back on error.
 *           - HASHJOIN_STATUS_PARTITION: Partitioning is applied.
 *           - HASHJOIN_STATUS_PARALLEL: Parallel execution is applied.
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   single_context(in): Hash join context for single-threaded execution.
 */
static HASHJOIN_STATUS
hjoin_try_partition (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * single_context)
{
  HASHJOIN_STATUS status;
  HASHJOIN_SPLIT_INFO split_info;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (single_context != NULL);
  assert (single_context == &manager->single_context);

  error = hjoin_check_partition (thread_p, manager, single_context);
  if (error != NO_ERROR || single_context->child_cnt == 0)
    {
      /* an error is impossible: hjoin_check_empty_inputs has checked the join type and the inputs */
      assert (error == NO_ERROR);

      return HASHJOIN_STATUS_SINGLE;
    }

  /* each partition builds from its own list: the input's hashes stand for none of them */
  hjoin_prehash_done (thread_p, manager);

  status = HASHJOIN_STATUS_PARTITION;
#if defined (SERVER_MODE)
  status = hjoin_try_parallel (thread_p, manager, single_context);
  single_context->status = status;
  if (status == HASHJOIN_STATUS_ERROR)
    {
      goto error_exit;
    }
#endif /* defined (SERVER_MODE) */

  /* after hjoin_try_parallel: one worker tfile is created for each split worker it reserved */
  error = hjoin_init_worker_tfiles (thread_p, manager);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  /* after the worker tfiles: the partition lists borrow them */
  error = hjoin_prepare_partition (thread_p, manager, single_context, &split_info);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  if (thread_is_on_trace (thread_p))
    {
      assert (single_context->stats != NULL);
      assert (single_context->stats->num_parallel_threads == 0);
      if (status == HASHJOIN_STATUS_PARALLEL)
	{
	  single_context->stats->num_parallel_threads = manager->num_parallel_threads;
	}
    }

  error = hjoin_split_context (thread_p, manager, single_context, &split_info, status);

  /* the references to the partition lists; the partitions that own them stay with the context, even on error */
  hjoin_clear_split_info (thread_p, manager, &split_info);

  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = hjoin_resplit_partitions (thread_p, manager, status);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = hjoin_init_exec_contexts (thread_p, manager);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  /* call hjoin_destroy_qlist after all the splits are done,
   * since HASHJOIN_STATUS_SINGLE may retry on error*/
  hjoin_destroy_qlist (thread_p, single_context);

  assert (status == HASHJOIN_STATUS_PARTITION || status == HASHJOIN_STATUS_PARALLEL);

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return status;

error_exit:
#if defined (SERVER_MODE)
  if (manager->px_worker_manager != NULL)
    {
      manager->px_worker_manager->release_workers ();
      manager->px_worker_manager = NULL;
    }

  /* reserved with the workers by hjoin_try_parallel; a parallel probe of the single join reserves its own */
  if (manager->px_worker_stats != NULL)
    {
      db_private_free_and_init (thread_p, manager->px_worker_stats);
    }
#else
  assert (manager->px_worker_manager == NULL);
#endif /* defined (SERVER_MODE) */

  /* the references before the contexts */
  hjoin_clear_exec_contexts (thread_p, manager);

  if (single_context->child_contexts != NULL)
    {
      assert (single_context->child_cnt > 1);

      hjoin_clear_part_contexts (thread_p, single_context->child_contexts, single_context->child_cnt);
      single_context->child_contexts = NULL;
    }

  /* also when the partitions failed before the contexts were made: a parallel probe expects no partition count */
  single_context->child_cnt = 0;

  /* the single join that follows needs the temporary space the worker tfiles hold */
  hjoin_clear_worker_tfiles (thread_p, manager);

  if (thread_is_on_trace (thread_p))
    {
      assert (manager->stats_group != NULL);
      if (manager->stats_group->context_stats != NULL)
	{
	  free_and_init (manager->stats_group->context_stats);
	}
      manager->stats_group->context_cnt = 0;

      /* hjoin_init_context () asserts that the retry as HASHJOIN_STATUS_SINGLE starts with no parallel workers */
      assert (single_context->stats != NULL);
      single_context->stats->num_parallel_threads = 0;
    }
  else
    {
      assert (manager->stats_group == NULL);
    }

  if (error == ER_INTERRUPTED || er_errid () == ER_INTERRUPTED)
    {
      status = HASHJOIN_STATUS_ERROR;
    }
  else
    {
      /* fallback to HASHJOIN_STATUS_SINGLE */
      er_clear ();
      status = HASHJOIN_STATUS_SINGLE;
    }

  return status;
}

/* Per-entry HYBRID size: ~2 slots (load factor 1/0.7 * power-of-two rounding) + one entry + a tuple position */
static UINT64
hjoin_hybrid_entry_bytes (void)
{
  return 2 * sizeof (MHT_HLS_SLOT) + sizeof (MHT_HLS_ENTRY) + sizeof (QFILE_TUPLE_SIMPLE_POS);
}

/* the most tuples the build side may have for the join to build one context (hjoin_check_partition ():
 * part_cnt is 1 exactly up to this many) */
static INT64
hjoin_single_context_max_tuples (UINT64 mem_limit)
{
  return (INT64) ((double) mem_limit * PARTITION_FILL_FACTOR / (double) hjoin_hybrid_entry_bytes ());
}

/*
 * hjoin_check_partition() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in/out): The single context or a partition; child_cnt is set to the number of partitions, or 0.
 *
 * Note: qo_hjoin_cost () (query_planner.c) prices the partitioned path by a linear estimate: the build side by join
 *	 type, its cardinality times the per-entry size against max_hash_list_scan_size * PARTITION_FILL_FACTOR. This
 *	 function partitions only when the hash table hjoin_scan_init would build does not fit, and splits a partition
 *	 again; the estimate does not follow either.
 */
static int
hjoin_check_partition (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context)
{
  QFILE_LIST_ID *build_list_id;
  UINT64 part_cnt;
  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (context->level < HASHJOIN_SPLIT_MAX_LEVEL);
  assert (context->child_cnt == 0);
  assert (context->child_contexts == NULL);

  if (manager->mem_limit == 0)
    {
      /* 0 turns hash list scans off and no hash join is planned under it, but a statement prepared under another
       * value still runs its hash join plan: do not partition, and hjoin_scan_init chooses HASH_FILE */
      assert (context == &manager->single_context);
      return NO_ERROR;
    }

  /* only a context joined by hash has a hash table to size (hjoin_execute takes the same status) */
  if (hjoin_check_empty_inputs (manager, context) != HASHJOIN_STATUS_TRY)
    {
      return NO_ERROR;
    }

  /* all its tuples are NULL-filled, with no hash table */
  if (hjoin_is_null_key_partition (manager, context))
    {
      return NO_ERROR;
    }

  /* count by the build input hjoin_execute will choose: the smaller input of an inner join, or the input the join
   * type fixes, which may be the larger one */
  error = hjoin_init_context (thread_p, manager, context);
  if (error != NO_ERROR)
    {
      return error;
    }

  build_list_id = context->build->list_id;

  part_cnt = hjoin_calc_part_cnt (build_list_id, manager->mem_limit);
  if (part_cnt == 0)
    {
      return NO_ERROR;
    }

  part_cnt += hjoin_get_null_key_part_cnt (manager, context);

  context->child_cnt = (UINT32) MIN (part_cnt, HASHJOIN_PART_MAX_CNT);

  return NO_ERROR;
}

/*
 * hjoin_calc_part_cnt() - number of partitions a context is split into, by the size hjoin_scan_init gives its hash
 *                         table
 *   return: 0 if its hash table fits in max_hash_list_scan_size as it is; otherwise the number of partitions, neither
 *           limited by HASHJOIN_PART_MAX_CNT nor counting the partition of NULL join keys: the caller adds both.
 *   build_list_id(in): Build input.
 *   mem_limit(in): max_hash_list_scan_size.
 */
static UINT64
hjoin_calc_part_cnt (QFILE_LIST_ID * build_list_id, UINT64 mem_limit)
{
  UINT64 in_mem_size, hybrid_size;

  assert (build_list_id != NULL);
  assert (mem_limit > 0);

  if (build_list_id->tuple_cnt > INT_MAX)
    {
      /* it never fits (hjoin_scan_init chooses HASH_FILE), and its exact size takes an int row count */
      hybrid_size = hjoin_hybrid_entry_bytes () * build_list_id->tuple_cnt;
    }
  else
    {
      in_mem_size = hjoin_calc_hash_table_size (build_list_id, HASH_METH_IN_MEM);
      hybrid_size = hjoin_calc_hash_table_size (build_list_id, HASH_METH_HYBRID);
      if (in_mem_size <= mem_limit || hybrid_size <= mem_limit)
	{
	  return 0;
	}
    }

  /* as many partitions as its hash table needs, with room */
  return CEIL_PTVDIV (hybrid_size, mem_limit * PARTITION_FILL_FACTOR);
}

/*
 * hjoin_is_null_key_partition() - whether a context is the partition of NULL join keys, the last partition of the
 *                                 single context (hjoin_get_null_key_part_cnt)
 *   return: true if it is.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): Context to check; the single context too, which has no partitions unless it is split.
 */
static bool
hjoin_is_null_key_partition (HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context)
{
  HASHJOIN_CONTEXT *single_context;

  assert (manager != NULL);
  assert (context != NULL);

  single_context = &manager->single_context;

  /* the level first: the single context has no partitions to index unless it is split */
  return (context->level == 1 && hjoin_get_null_key_part_cnt (manager, single_context) > 0
	  && context == &single_context->child_contexts[single_context->child_cnt - 1]);
}

/*
 * hjoin_prepare_partition() - make the partition lists a context is split into, the contexts that own them and their
 *                             statistics
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in/out): The single context or a partition; child_cnt is set (hjoin_check_partition).
 *   split_info(out): The partition lists of each input, referred to by the split.
 */
static int
hjoin_prepare_partition (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
			 HASHJOIN_SPLIT_INFO * split_info)
{
  HASHJOIN_CONTEXT *contexts = NULL;
  HASHJOIN_STATS *context_stats = NULL;

  UINT32 part_cnt, part_index;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (context->child_contexts == NULL);
  assert (split_info != NULL);

  part_cnt = context->child_cnt;
  assert (part_cnt > 1);

  error = hjoin_init_split_info (thread_p, manager, context, split_info);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = hjoin_init_part_contexts (thread_p, manager, context, split_info, &contexts);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  if (thread_is_on_trace (thread_p))
    {
      /* calloc, as the contexts are (hjoin_clear_context and hjoin_clear_manager free them) */
      context_stats = (HASHJOIN_STATS *) calloc (part_cnt, sizeof (HASHJOIN_STATS));
      if (context_stats == NULL)
	{
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, part_cnt * sizeof (HASHJOIN_STATS));
	  goto error_exit;
	}

      for (part_index = 0; part_index < part_cnt; part_index++)
	{
	  contexts[part_index].stats = &context_stats[part_index];
	}

      if (context->level == 0)
	{
	  /* the statistics of the partitions of the single context are dumped after the join (qdump_print_stats) */
	  assert (manager->stats_group != NULL);
	  manager->stats_group->context_stats = context_stats;
	  manager->stats_group->context_cnt = part_cnt;
	}
      else
	{
	  /* the array that owns them; they are merged into the single context's with the other executed contexts */
	  context->child_stats = context_stats;
	}
    }
  else
    {
      assert (manager->stats_group == NULL);
    }

  context->child_contexts = contexts;

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  /* nothing fails after context_stats is allocated, so it is never freed here */
  assert (context_stats == NULL);

  context->child_cnt = 0;

  /* the references to the partition lists, before the contexts that own them */
  hjoin_clear_split_info (thread_p, manager, split_info);

  if (contexts != NULL)
    {
      hjoin_clear_part_contexts (thread_p, contexts, part_cnt);
    }

  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  return error;
}

/*
 * hjoin_split_context() - split the inputs of a context into its partition lists, in serial or in parallel
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): The single context or a partition, split into its child contexts.
 *   split_info(in): Split information.
 *   status(in): HASHJOIN_STATUS_PARTITION or HASHJOIN_STATUS_PARALLEL (hjoin_try_parallel).
 */
static int
hjoin_split_context (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
		     HASHJOIN_SPLIT_INFO * split_info, HASHJOIN_STATUS status)
{
  switch (status)
    {
    case HASHJOIN_STATUS_PARTITION:
      return hjoin_build_partitions (thread_p, manager, context, split_info);

#if defined (SERVER_MODE)
    case HASHJOIN_STATUS_PARALLEL:
      // *INDENT-OFF*
      return parallel_query::hash_join::build_partitions (*thread_p, manager, context, split_info);
      // *INDENT-ON*
#endif /* defined (SERVER_MODE) */

    case HASHJOIN_STATUS_ERROR:
      /* hjoin_try_parallel returning HASHJOIN_STATUS_ERROR has gone to error_exit already */
    default:
      /* impossible case */
      assert_release_error (false);
      return er_errid ();
    }
}

/*
 * hjoin_build_partitions() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): The single context or a partition, split into its child contexts.
 *   split_info(in): Split information.
 */
static int
hjoin_build_partitions (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
			HASHJOIN_SPLIT_INFO * split_info)
{
  HASHJOIN_INPUT_SPLIT_INFO *input;
  HASH_SCAN_KEY *temp_key = NULL;
  HASHJOIN_SPLIT_STAGING_BUFFER staging_buffer;
  HASHJOIN_SPLIT_LANDING_BUFFER landing_buffer;
  int side;
  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (split_info != NULL);

  /* Prevent faults when hjoin_clear_split_staging_buffer and hjoin_clear_split_landing_buffer are called */
  memset (&staging_buffer, 0, sizeof (HASHJOIN_SPLIT_STAGING_BUFFER));
  memset (&landing_buffer, 0, sizeof (HASHJOIN_SPLIT_LANDING_BUFFER));

  HASHJOIN_STATS *stats = manager->single_context.stats;
  HASHJOIN_START_STATS start_stats = HASHJOIN_START_STATS_INITIALIZER;
  assert (!thread_is_on_trace (thread_p) || stats != NULL);

  if (thread_is_on_trace (thread_p))
    {
      hjoin_trace_start (thread_p, &start_stats);
    }

  temp_key = qdata_alloc_hscan_key (thread_p, manager->key_cnt, true);
  if (temp_key == NULL)
    {
      goto error_exit;
    }

  error = hjoin_init_split_staging_buffer (thread_p, &staging_buffer, context->child_cnt);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = hjoin_init_split_landing_buffer (thread_p, &landing_buffer, context->child_cnt);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  for (side = 0; side < 2; side++)
    {
      input = (side == 0) ? &split_info->outer : &split_info->inner;

      error = hjoin_split_qlist (thread_p, manager, context, input, &staging_buffer, &landing_buffer, temp_key);
      if (error != NO_ERROR)
	{
	  goto error_exit;
	}
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();

cleanup:
  if (thread_is_on_trace (thread_p))
    {
      hjoin_trace_end (thread_p, &stats->split, &start_stats);
    }

  hjoin_clear_split_landing_buffer (thread_p, &landing_buffer);
  hjoin_clear_split_staging_buffer (thread_p, &staging_buffer);

  if (temp_key != NULL)
    {
      qdata_free_hscan_key (thread_p, temp_key, manager->key_cnt);
    }

  return error;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  goto cleanup;
}

/*
 * hjoin_split_qlist() -
 *   return: Error code (NO_ERROR if successful, error code otherwise)
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): The single context or a partition, split into its child contexts.
 *   split_info(in): Split information.
 *   staging_buffer(in/out): Staged last pages of the partition lists, kept from one input to the next.
 *   landing_buffer(in/out): Landing buffer of the split, empty when it is flushed at the end of an input.
 *   key(in/out): Space for reading join column values.
 */
static int
hjoin_split_qlist (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
		   HASHJOIN_INPUT_SPLIT_INFO * split_info, HASHJOIN_SPLIT_STAGING_BUFFER * staging_buffer,
		   HASHJOIN_SPLIT_LANDING_BUFFER * landing_buffer, HASH_SCAN_KEY * temp_key)
{
  QFILE_LIST_ID *list_id;
  QFILE_LIST_ID **part_list_id;
  QFILE_LIST_SCAN_ID list_scan_id;
  HASHJOIN_SPLIT_WRITER split_writer;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (split_info != NULL);
  assert (split_info->fetch_info != NULL);
  assert (staging_buffer != NULL);
  assert (landing_buffer != NULL);
  assert (temp_key != NULL);

  list_id = split_info->fetch_info->list_id;
  part_list_id = split_info->part_list_id;
  assert (list_id != NULL);
  assert (part_list_id != NULL);
  assert (context->child_cnt > 1);

  /* Prevent faults when qfile_close_scan is called */
  list_scan_id.status = S_CLOSED;

  hjoin_init_split_writer (&split_writer, landing_buffer, staging_buffer, NULL, &manager->worker_tfiles[0],
			   part_list_id);

  error = qfile_open_list_scan (list_id, &list_scan_id);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  if (context->level == 0)
    {
      error = hjoin_split_tuples (thread_p, manager, context, split_info->fetch_info, &list_scan_id, &split_writer,
				  temp_key);
    }
  else
    {
      error = hjoin_resplit_tuples (thread_p, context, &list_scan_id, &split_writer);
    }

  /* After qfile_open_list_scan, if an error occurs,
   * ensure qfile_close_scan runs here
   * before jumping to error_exit. */
  qfile_close_scan (thread_p, &list_scan_id);

  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = hjoin_flush_split_writer (thread_p, &split_writer);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = hjoin_flush_split_staging_buffer (thread_p, staging_buffer, part_list_id, manager->worker_tfiles[0].tfile);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  return error;
}

/*
 * hjoin_split_tuples() - add the tuples of an input to the partitions of the first split, by the hash keys of their
 *                        join column values
 *   return: Error code (NO_ERROR if successful, error code otherwise)
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): The single context, split into its child contexts.
 *   fetch_info(in): Fetch information of the input.
 *   list_scan_id(in/out): Open scan of the input.
 *   split_writer(in/out): Split writer of the partition lists of the input.
 *   temp_key(in/out): Space for reading join column values.
 */
static int
hjoin_split_tuples (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
		    HASHJOIN_FETCH_INFO * fetch_info, QFILE_LIST_SCAN_ID * list_scan_id,
		    HASHJOIN_SPLIT_WRITER * split_writer, HASH_SCAN_KEY * temp_key)
{
  QFILE_TUPLE_RECORD tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  SCAN_CODE scan_code;

  UINT32 part_id;
  bool is_skipped = false;

  int error = NO_ERROR;

  assert (context->level == 0);

  while ((scan_code = qfile_scan_list_next (thread_p, list_scan_id, &tuple_record, PEEK)) == S_SUCCESS)
    {
      error = hjoin_get_split_part_id (thread_p, manager, fetch_info, &tuple_record, temp_key, context->child_cnt,
				       &part_id, &is_skipped);
      if (error != NO_ERROR)
	{
	  break;		/* error_exit */
	}
      else if (is_skipped)
	{
	  /* next tuple */
	  continue;
	}

      error = hjoin_add_to_split_writer (thread_p, split_writer, part_id, tuple_record.tpl);
      if (error != NO_ERROR)
	{
	  break;		/* error_exit */
	}
    }				/* while (qfile_scan_list_next (list_scan_id)) */

  if (scan_code == S_ERROR || error != NO_ERROR)
    {
      goto error_exit;
    }

  return NO_ERROR;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  return error;
}

/*
 * hjoin_resplit_tuples() - add the tuples of a partition list to the partitions of its split, by the hash keys stored
 *                          in them at the first split; the pages of the list become free pages of the split writer
 *   return: Error code (NO_ERROR if successful, error code otherwise)
 *   thread_p(in): Thread entry.
 *   context(in): A partition, split again into its child contexts.
 *   list_scan_id(in/out): Open scan of the partition list.
 *   split_writer(in/out): Split writer of the partition lists of the input.
 */
static int
hjoin_resplit_tuples (THREAD_ENTRY * thread_p, HASHJOIN_CONTEXT * context, QFILE_LIST_SCAN_ID * list_scan_id,
		      HASHJOIN_SPLIT_WRITER * split_writer)
{
  QFILE_TUPLE_RECORD tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  SCAN_CODE scan_code;
  VPID read_vpid;

  UINT32 part_id;

  int error = NO_ERROR;

  assert (context->level > 0);

  VPID_SET_NULL (&read_vpid);

  while ((scan_code = qfile_scan_list_next (thread_p, list_scan_id, &tuple_record, PEEK)) == S_SUCCESS)
    {
      /* the scan has left the page before and released it: all its tuples are copied */
      if (!VPID_EQ (&read_vpid, &list_scan_id->curr_vpid))
	{
	  if (!VPID_ISNULL (&read_vpid))
	    {
	      hjoin_add_free_page_to_split_writer (split_writer, &read_vpid);
	    }
	  read_vpid = list_scan_id->curr_vpid;
	}

      part_id = hjoin_get_resplit_part_id (&tuple_record, context->hash_multiplier, context->child_cnt);

      if (QFILE_GET_OVERFLOW_PAGE_ID (list_scan_id->curr_pgptr) != NULL_PAGEID)
	{
	  error = hjoin_add_overflow_to_split_writer (thread_p, split_writer, part_id, list_scan_id->curr_pgptr);
	}
      else
	{
	  error = hjoin_add_to_split_writer (thread_p, split_writer, part_id, tuple_record.tpl);
	}

      if (error != NO_ERROR)
	{
	  break;		/* error_exit */
	}
    }				/* while (qfile_scan_list_next (list_scan_id)) */

  if (scan_code == S_ERROR || error != NO_ERROR)
    {
      goto error_exit;
    }

  /* the last page, released at the end of the scan */
  if (!VPID_ISNULL (&read_vpid))
    {
      hjoin_add_free_page_to_split_writer (split_writer, &read_vpid);
    }

  return NO_ERROR;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  return error;
}

/*
 * hjoin_resplit_partitions() - split again the partitions whose hash tables do not fit (hjoin_check_partition), before
 *                              the join; each owns its partitions (HASHJOIN_CONTEXT)
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   status(in): HASHJOIN_STATUS_PARTITION or HASHJOIN_STATUS_PARALLEL: the way the partitions were split.
 */
static int
hjoin_resplit_partitions (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_STATUS status)
{
  HASHJOIN_CONTEXT *single_context, *current_context;
  HASHJOIN_SPLIT_INFO split_info;
  UINT32 context_index;
  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);

  single_context = &manager->single_context;

  for (context_index = 0; context_index < single_context->child_cnt; context_index++)
    {
      current_context = &single_context->child_contexts[context_index];

      error = hjoin_check_partition (thread_p, manager, current_context);
      if (error != NO_ERROR)
	{
	  goto error_exit;
	}

      if (current_context->child_cnt == 0)
	{
	  continue;
	}

      error = hjoin_prepare_partition (thread_p, manager, current_context, &split_info);
      if (error != NO_ERROR)
	{
	  goto error_exit;
	}

      error = hjoin_split_context (thread_p, manager, current_context, &split_info, status);

      /* the references to the partition lists; the partitions that own them stay with the context, even on error */
      hjoin_clear_split_info (thread_p, manager, &split_info);

      if (error != NO_ERROR)
	{
	  goto error_exit;
	}

      /* its pages are free pages now, which the pages of its partitions reuse */
      hjoin_destroy_qlist (thread_p, current_context);
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  return error;
}

/*
 * hjoin_merge_qlist() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   list_id(in/out): Result list to merge into the result list of the single context; NULL after the merge.
 */
int
hjoin_merge_qlist (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, QFILE_LIST_ID ** list_id)
{
  QFILE_LIST_ID *new_list_id = NULL;

  HASHJOIN_CONTEXT *single_context;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (list_id != NULL);

  /* Check if qfile_close_list was called */
  assert (*list_id != NULL);
  assert ((*list_id)->last_pgptr == NULL);

  single_context = &manager->single_context;
  assert (list_id != &single_context->list_id);

  if (single_context->list_id == NULL)
    {
      single_context->list_id = *list_id;
      *list_id = NULL;
      return NO_ERROR;
    }
  else if (single_context->list_id->tuple_cnt == 0)
    {
      qfile_destroy_list (thread_p, single_context->list_id);
      QFILE_FREE_AND_INIT_LIST_ID (single_context->list_id);

      single_context->list_id = *list_id;
      *list_id = NULL;
      return NO_ERROR;
    }
  else if ((*list_id)->tuple_cnt == 0)
    {
      qfile_destroy_list (thread_p, *list_id);
      QFILE_FREE_AND_INIT_LIST_ID (*list_id);
      return NO_ERROR;
    }

  /* Check if qfile_close_list was called */
  assert (single_context->list_id->last_pgptr == NULL);

  switch (manager->qlist_merge_method)
    {
    case HASHJOIN_MERGE_COMBINE:
      {
	/* not chosen (qlist_merge_method is HASHJOIN_MERGE_CONNECT); both lists are this join's, of one type list */
	new_list_id =
	  qfile_combine_two_list (thread_p, single_context->list_id, *list_id, QFILE_FLAG_ALL | QFILE_FLAG_UNION);
	if (new_list_id == NULL)
	  {
	    goto error_exit;
	  }

	qfile_destroy_list (thread_p, single_context->list_id);
	QFILE_FREE_AND_INIT_LIST_ID (single_context->list_id);

	qfile_destroy_list (thread_p, *list_id);
	QFILE_FREE_AND_INIT_LIST_ID (*list_id);

	single_context->list_id = new_list_id;
	new_list_id = NULL;

	break;
      }

    case HASHJOIN_MERGE_APPEND:
      {
	error = qfile_append_list (thread_p, single_context->list_id, *list_id);
	if (error != NO_ERROR)
	  {
	    goto error_exit;
	  }

	qfile_destroy_list (thread_p, *list_id);
	QFILE_FREE_AND_INIT_LIST_ID (*list_id);

	break;
      }

    case HASHJOIN_MERGE_CONNECT:
      {
	error = qfile_connect_list (thread_p, single_context->list_id, *list_id);
	if (error != NO_ERROR)
	  {
	    goto error_exit;
	  }

	/* Do not call QFILE_FREE_AND_INIT_LIST_ID; it must be called through single_context->list_id. */
	*list_id = NULL;
	break;
      }

    default:
      /* impossible case */
      assert_release_error (false);
      goto error_exit;
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  return error;
}

/*
 * hjoin_try_parallel() -
 *   return: One of the following HASHJOIN_STATUS values:
 *           - HASHJOIN_STATUS_PARTITION: Parallel execution is not applied or falls back on error.
 *           - HASHJOIN_STATUS_PARALLEL: Parallel execution is applied.
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   single_context(in): Hash join context for single-threaded execution.
 *
 * Note: the optimizer discounts a hash join it expects to run here in parallel by the same
 *	 conditions in qo_hjoin_side_runs_parallel () (query_planner.c). Change both together.
 */
static HASHJOIN_STATUS
hjoin_try_parallel (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * single_context)
{
  QFILE_LIST_ID *outer_list_id, *inner_list_id;
  INT64 max_page_cnt;

  parallel_query::worker_manager * px_worker_manager = NULL;
  UINT64 *px_worker_stats = NULL;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (single_context != NULL);
  assert (single_context == &manager->single_context);

#if !defined (SERVER_MODE)
  assert (false);
#endif /* defined (SERVER_MODE) */

  outer_list_id = single_context->outer.list_id;
  inner_list_id = single_context->inner.list_id;
  assert (outer_list_id != NULL);
  assert (inner_list_id != NULL);

  /* immutable */
  static const size_t stats_size = perfmon_get_number_of_statistic_values () * sizeof (UINT64);

  /* check if pages are enough for parallel-thread hash join */
  max_page_cnt =
    (outer_list_id->page_cnt > inner_list_id->page_cnt) ? outer_list_id->page_cnt : inner_list_id->page_cnt;
  assert (max_page_cnt >= 0);

  UINT32 degree = parallel_query::compute_parallel_degree (parallel_query::parallel_type::HASH_JOIN, max_page_cnt,
							   manager->num_parallel_threads);
  if (degree < 2)
    {
      /* try single-thread hash join */
      assert (degree == 0);
      manager->num_parallel_threads = 0;
      assert (manager->px_worker_manager == NULL);
      return HASHJOIN_STATUS_PARTITION;
    }

  degree = MIN (degree, manager->single_context.child_cnt /* part_cnt */ );

  px_worker_manager = parallel_query::worker_manager::try_reserve_workers (degree);
  if (px_worker_manager == NULL)
    {
      goto error_exit;
    }

  /* update to actual reserved workers */
  degree = px_worker_manager->get_reserved_workers ();
  manager->num_parallel_threads = degree;

  /* the workers are reserved, so the join runs in parallel */
  if (hjoin_change_to_merge_type_list (thread_p, manager) != NO_ERROR)
    {
      goto error_exit;
    }

  /* one statistics slice per worker whenever anyone reads them, trace or not; drained after each phase */
  if (perfmon_parallel_stats_needed (thread_p))
    {
      px_worker_stats = (UINT64 *) db_private_alloc (thread_p, degree * stats_size);
      if (px_worker_stats == NULL)
	{
	  assert_release_error (er_errid () != NO_ERROR);
	  goto error_exit;
	}
      memset (px_worker_stats, 0, degree * stats_size);

      manager->px_worker_stats = px_worker_stats;
    }
  else
    {
      assert (manager->px_worker_stats == NULL);
    }

  manager->px_worker_manager = px_worker_manager;

  return HASHJOIN_STATUS_PARALLEL;

error_exit:
  manager->num_parallel_threads = 0;

  if (px_worker_manager != NULL)
    {
      px_worker_manager->release_workers ();
    }

  if (px_worker_stats != NULL)
    {
      db_private_free_and_init (thread_p, px_worker_stats);
    }

  if (er_errid () == ER_INTERRUPTED)
    {
      return HASHJOIN_STATUS_ERROR;
    }
  else
    {
      /* fallback to HASHJOIN_STATUS_PARTITION */
      er_clear ();
      return HASHJOIN_STATUS_PARTITION;
    }
}

/*
 * hjoin_try_parallel_probe() -
 *   return: One of the following HASHJOIN_STATUS values:
 *           - HASHJOIN_STATUS_SINGLE: Parallel probe is not applied or falls back on error.
 *           - HASHJOIN_STATUS_PARALLEL_PROBE: Parallel probe is applied.
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   single_context(in): Hash join context for single-threaded execution.
 *
 * Note: the optimizer discounts a hash join it expects to probe here in parallel by the same
 *	 conditions in qo_hjoin_side_runs_parallel () (query_planner.c). Change both together.
 */
static HASHJOIN_STATUS
hjoin_try_parallel_probe (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * single_context)
{
  parallel_query::worker_manager * px_worker_manager = NULL;
  UINT64 *px_worker_stats = NULL;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (manager->single_context.child_cnt == 0);
  assert (single_context != NULL);
  assert (single_context == &manager->single_context);

#if !defined (SERVER_MODE)
  assert (false);
#endif /* defined (SERVER_MODE) */

  /* immutable */
  static const size_t stats_size = perfmon_get_number_of_statistic_values () * sizeof (UINT64);

  UINT32 degree = parallel_query::compute_parallel_degree (parallel_query::parallel_type::HASH_JOIN,
							   single_context->probe->list_id->page_cnt,
							   manager->num_parallel_threads);
  if (degree < 2)
    {
      /* try single-thread hash join */
      assert (degree == 0);
      manager->num_parallel_threads = 0;
      assert (manager->px_worker_manager == NULL);
      return HASHJOIN_STATUS_SINGLE;
    }

  px_worker_manager = parallel_query::worker_manager::try_reserve_workers (degree);
  if (px_worker_manager == NULL)
    {
      goto error_exit;
    }

  /* update to actual reserved workers */
  degree = px_worker_manager->get_reserved_workers ();
  manager->num_parallel_threads = degree;

  /* the workers are reserved, so the join runs in parallel */
  if (hjoin_change_to_merge_type_list (thread_p, manager) != NO_ERROR)
    {
      goto error_exit;
    }

  /* one statistics slice per worker whenever anyone reads them, trace or not; drained after each phase */
  if (perfmon_parallel_stats_needed (thread_p))
    {
      px_worker_stats = (UINT64 *) db_private_alloc (thread_p, degree * stats_size);
      if (px_worker_stats == NULL)
	{
	  assert_release_error (er_errid () != NO_ERROR);
	  goto error_exit;
	}
      memset (px_worker_stats, 0, degree * stats_size);

      manager->px_worker_stats = px_worker_stats;
    }
  else
    {
      assert (manager->px_worker_stats == NULL);
    }

  manager->px_worker_manager = px_worker_manager;

  return HASHJOIN_STATUS_PARALLEL_PROBE;

error_exit:
  manager->num_parallel_threads = 0;

  if (px_worker_manager != NULL)
    {
      px_worker_manager->release_workers ();
    }

  if (px_worker_stats != NULL)
    {
      db_private_free_and_init (thread_p, px_worker_stats);
    }

  if (er_errid () == ER_INTERRUPTED)
    {
      return HASHJOIN_STATUS_ERROR;
    }
  else
    {
      /* fallback to HASHJOIN_STATUS_SINGLE */
      er_clear ();
      return HASHJOIN_STATUS_SINGLE;
    }
}

/*
 * hjoin_init_worker_tfiles() - create the temporary files the partition lists are written to
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager; px_worker_manager is set if the split is parallel.
 */
static int
hjoin_init_worker_tfiles (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager)
{
  HASHJOIN_WORKER_TFILE *worker_tfile;
  VPID *free_vpids;
  int worker_cnt, worker_index;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (manager->worker_tfiles == NULL);

  /* one per reserved split worker, one for a serial split */
  worker_cnt = (manager->px_worker_manager != NULL) ? manager->num_parallel_threads : 1;
  assert (worker_cnt > 0);

  /* one block: the worker tfiles, then their free_vpids */
  manager->worker_tfiles =
    (HASHJOIN_WORKER_TFILE *) db_private_alloc (thread_p,
						worker_cnt * (sizeof (HASHJOIN_WORKER_TFILE)
							      + HASHJOIN_SPLIT_FREE_PAGE_MAX_CNT * sizeof (VPID)));
  if (manager->worker_tfiles == NULL)
    {
      goto error_exit;
    }
  free_vpids = (VPID *) (manager->worker_tfiles + worker_cnt);

  for (worker_index = 0; worker_index < worker_cnt; worker_index++)
    {
      worker_tfile = &manager->worker_tfiles[worker_index];

      worker_tfile->tfile = qmgr_create_new_temp_file (thread_p, manager->query_id, TEMP_FILE_MEMBUF_NONE);
      if (worker_tfile->tfile == NULL)
	{
	  goto error_exit;
	}
      worker_tfile->free_vpids = free_vpids + worker_index * HASHJOIN_SPLIT_FREE_PAGE_MAX_CNT;
      worker_tfile->free_vpid_cnt = 0;
      manager->worker_tfile_cnt = worker_index + 1;
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  hjoin_clear_worker_tfiles (thread_p, manager);

  assert_release_error (er_errid () != NO_ERROR);
  return er_errid ();
}

/*
 * hjoin_clear_worker_tfiles() - free the worker tfiles, after the partition lists that borrow them
 *   return: None.
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager.
 */
static void
hjoin_clear_worker_tfiles (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager)
{
  int worker_index;

  assert (thread_p != NULL);
  assert (manager != NULL);

  /* the contexts that own the partition lists are gone */
  assert (manager->single_context.child_contexts == NULL);

  if (manager->worker_tfiles == NULL)
    {
      assert (manager->worker_tfile_cnt == 0);
      return;
    }

  for (worker_index = 0; worker_index < manager->worker_tfile_cnt; worker_index++)
    {
      (void) qmgr_free_list_temp_file (thread_p, manager->query_id, manager->worker_tfiles[worker_index].tfile);
    }

  db_private_free_and_init (thread_p, manager->worker_tfiles);
  manager->worker_tfile_cnt = 0;
}

/*
 * hjoin_init_split_info() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): Context whose inputs are split into child_cnt partitions.
 *   split_info(in/out): Split information.
 */
static int
hjoin_init_split_info (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
		       HASHJOIN_SPLIT_INFO * split_info)
{
  HASHJOIN_INPUT_SPLIT_INFO *input;
  UINT32 part_cnt;
  int side;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (split_info != NULL);

  part_cnt = context->child_cnt;
  assert (part_cnt > 1);

  /* Prevent faults when hjoin_clear_split_info is called */
  memset (split_info, 0, sizeof (HASHJOIN_SPLIT_INFO));

  for (side = 0; side < 2; side++)
    {
      input = (side == 0) ? &split_info->outer : &split_info->inner;
      input->fetch_info = (side == 0) ? &context->outer : &context->inner;
      input->part_list_id = (QFILE_LIST_ID **) db_private_alloc (thread_p, part_cnt * sizeof (QFILE_LIST_ID *));
      if (input->part_list_id == NULL)
	{
	  goto error_exit;
	}
      memset (input->part_list_id, 0, part_cnt * sizeof (QFILE_LIST_ID *));
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  hjoin_clear_split_info (thread_p, manager, split_info);

  assert_release_error (er_errid () != NO_ERROR);
  return er_errid ();
}

/*
 * hjoin_clear_split_info() -
 *   return: None.
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   split_info(in): Split information.
 */
static void
hjoin_clear_split_info (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_SPLIT_INFO * split_info)
{
  HASHJOIN_INPUT_SPLIT_INFO *input;
  int side;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (split_info != NULL);

  for (side = 0; side < 2; side++)
    {
      input = (side == 0) ? &split_info->outer : &split_info->inner;
      if (input->part_list_id != NULL)
	{
	  db_private_free_and_init (thread_p, input->part_list_id);
	}
    }
}

/*
 * hjoin_init_shared_split_info() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   part_cnt(in): Number of partitions the split writes to.
 *   shared_info(in/out): Shared split information.
 */
int
hjoin_init_shared_split_info (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, UINT32 part_cnt,
			      HASHJOIN_SHARED_SPLIT_INFO * shared_info)
{
  UINT32 part_index;
  UINT32 init_cnt = 0;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (part_cnt > 1);
  assert (shared_info != NULL);

  shared_info->part_cnt = part_cnt;

  if (manager->px_worker_manager != NULL)
    {
      assert (shared_info->part_mutexes == NULL);

      shared_info->part_mutexes = (std::mutex *) db_private_alloc (thread_p, part_cnt * sizeof (std::mutex));
      if (shared_info->part_mutexes == NULL)
	{
	  goto error_exit;
	}

      try
      {
	for (part_index = 0; part_index < part_cnt; part_index++)
	  {
	    placement_new < std::mutex > (&shared_info->part_mutexes[part_index]);
	    ++init_cnt;
	  }
      }
      catch ( ...)
      {
	goto error_exit;
      }
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  if (shared_info->part_mutexes != NULL)
    {
      for (part_index = 0; part_index < init_cnt; part_index++)
	{
	  // *INDENT-OFF*
	  shared_info->part_mutexes[part_index].~mutex ();
	  // *INDENT-ON*
	}
      db_private_free_and_init (thread_p, shared_info->part_mutexes);
    }

  assert_release_error (er_errid () != NO_ERROR);
  return er_errid ();
}

/*
 * hjoin_clear_shared_split_info() -
 *   return: None.
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   shared_info(in): Shared split information.
 */
void
hjoin_clear_shared_split_info (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager,
			       HASHJOIN_SHARED_SPLIT_INFO * shared_info)
{
  UINT32 part_cnt, part_index;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (shared_info != NULL);

  /* NOTE: sector_info must be freed BEFORE the early-return below.
   * Do not move this call into the (part_cnt > 1) branch — doing so would leak
   * sectors/tfiles arrays when part_cnt <= 1. */
  qfile_close_list_sector_scan (thread_p, &shared_info->sector_scan);

  part_cnt = shared_info->part_cnt;
  if (part_cnt <= 1)
    {
      assert (shared_info->part_mutexes == NULL);
      return;			/* nothing more to do */
    }

  if (shared_info->part_mutexes != NULL)
    {
      for (part_index = 0; part_index < part_cnt; part_index++)
	{
	  // *INDENT-OFF*
	  shared_info->part_mutexes[part_index].~mutex ();
	  // *INDENT-ON*
	}
      db_private_free_and_init (thread_p, shared_info->part_mutexes);
    }
}


/*
 * hjoin_init_context() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in/out): Hash join context to initialize.
 */
static int
hjoin_init_context (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context)
{
  HASHJOIN_FETCH_INFO *outer, *inner;
  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (!thread_is_on_trace (thread_p) || context->stats != NULL);

  outer = &context->outer;
  inner = &context->inner;
  assert (outer->list_id != NULL && outer->list_id->tuple_cnt > 0);
  assert (inner->list_id != NULL && inner->list_id->tuple_cnt > 0);

  switch (manager->join_type)
    {
    case JOIN_INNER:
      if (outer->list_id->tuple_cnt < inner->list_id->tuple_cnt)
	{
	  context->build = outer;
	  context->probe = inner;
	}
      else if (outer->list_id->tuple_cnt == inner->list_id->tuple_cnt
	       && outer->list_id->page_cnt < inner->list_id->page_cnt)
	{
	  context->build = outer;
	  context->probe = inner;
	}
      else
	{
	  context->build = inner;
	  context->probe = outer;
	}
      break;

    case JOIN_SEMI:
      context->build = inner;
      context->probe = outer;
      break;

    case JOIN_LEFT:
    case JOIN_ANTI:
      outer->fill_record = &outer->tuple_record;
      inner->fill_record = NULL;

      context->build = inner;
      context->probe = outer;
      break;

    case JOIN_RIGHT:
      outer->fill_record = NULL;
      inner->fill_record = &inner->tuple_record;

      context->build = outer;
      context->probe = inner;
      break;

    default:
      /* impossible case */
      assert_release_error (false);
      goto error_exit;
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  return error;
}

/*
 * hjoin_clear_context() -
 *   return: None.
 *   thread_p(in): Thread entry.
 *   context(in): Partition context to clear; a parallel probe context is cleared by its own clear_context ().
 */
static void
hjoin_clear_context (THREAD_ENTRY * thread_p, HASHJOIN_CONTEXT * context)
{
  HASHJOIN_FETCH_INFO *outer, *inner;

  assert (thread_p != NULL);
  assert (context != NULL);

  outer = &context->outer;
  inner = &context->inner;

  if (context->child_contexts != NULL)
    {
      hjoin_clear_part_contexts (thread_p, context->child_contexts, context->child_cnt);
      context->child_contexts = NULL;
    }

  if (context->child_stats != NULL)
    {
      free_and_init (context->child_stats);
    }

  /* a partition context has no result list: hjoin_execute takes it as an argument */
  assert (context->list_id == NULL);

  if (outer->list_id != NULL)
    {
      qfile_close_list (thread_p, outer->list_id);
      qfile_destroy_list (thread_p, outer->list_id);
      QFILE_FREE_AND_INIT_LIST_ID (outer->list_id);
    }

  if (inner->list_id != NULL)
    {
      qfile_close_list (thread_p, inner->list_id);
      qfile_destroy_list (thread_p, inner->list_id);
      QFILE_FREE_AND_INIT_LIST_ID (inner->list_id);
    }
}

/*
 * hjoin_destroy_qlist() -
 *   return: None.
 *   thread_p(in): Thread entry.
 *   context(in): Hash join context to destroy.
 */
static void
hjoin_destroy_qlist (THREAD_ENTRY * thread_p, HASHJOIN_CONTEXT * context)
{
  HASHJOIN_FETCH_INFO *outer, *inner;

  assert (thread_p != NULL);
  assert (context != NULL);

  outer = &context->outer;
  inner = &context->inner;

  if (outer->list_id != NULL)
    {
      qfile_close_list (thread_p, outer->list_id);
      qfile_destroy_list (thread_p, outer->list_id);
    }

  if (inner->list_id != NULL)
    {
      qfile_close_list (thread_p, inner->list_id);
      qfile_destroy_list (thread_p, inner->list_id);
    }
}

/*
 * hjoin_init_part_contexts() - make the contexts of the partitions of a context, each over its own partition lists
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): Context whose inputs are split into child_cnt partitions; the single context, or a context that is
 *                split again.
 *   split_info(in/out): Made by hjoin_init_split_info; it refers to the partition lists of each input, for the split.
 *   part_contexts(out): Contexts of the partitions; each owns its partition lists (hjoin_clear_part_contexts).
 */
static int
hjoin_init_part_contexts (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
			  HASHJOIN_SPLIT_INFO * split_info, HASHJOIN_CONTEXT ** part_contexts)
{
  HASHJOIN_INPUT_SPLIT_INFO *input;
  HASHJOIN_FETCH_INFO *fetch_info, *part_fetch_info;
  QFILE_LIST_ID *list_id, *part_list_id;

  HASHJOIN_CONTEXT *contexts = NULL, *current_context;

  UINT32 part_cnt, hash_part_cnt, part_index;
  int side;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (context->outer.list_id != NULL);
  assert (context->inner.list_id != NULL);
  assert (split_info != NULL);
  assert (part_contexts != NULL);

  part_cnt = context->child_cnt;
  assert (part_cnt > 1);

  /* the partition of NULL join keys takes no hash value */
  hash_part_cnt = part_cnt - hjoin_get_null_key_part_cnt (manager, context);

  /* calloc, not db_private_alloc: the partitions of a context split again in a worker are freed by the main thread */
  contexts = (HASHJOIN_CONTEXT *) calloc (part_cnt, sizeof (HASHJOIN_CONTEXT));
  if (contexts == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, part_cnt * sizeof (HASHJOIN_CONTEXT));
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto error_exit;
    }

  for (part_index = 0; part_index < part_cnt; part_index++)
    {
      current_context = &contexts[part_index];

      for (side = 0; side < 2; side++)
	{
	  input = (side == 0) ? &split_info->outer : &split_info->inner;

	  fetch_info = (side == 0) ? &context->outer : &context->inner;
	  list_id = fetch_info->list_id;
	  part_fetch_info = (side == 0) ? &current_context->outer : &current_context->inner;

	  part_list_id =
	    qfile_open_list (thread_p, &list_id->type_list, NULL, list_id->query_id,
			     QFILE_FLAG_ALL | QFILE_FLAG_BORROWED_TFILE | QFILE_LIST_BACKWARD_FLAG (list_id), NULL);
	  if (part_list_id == NULL)
	    {
	      goto error_exit;
	    }
	  assert (part_list_id->tfile_vfid == NULL);
	  input->part_list_id[part_index] = part_list_id;

	  part_fetch_info->list_id = part_list_id;
	  part_fetch_info->input = fetch_info->input;
	  part_fetch_info->coerce_domains = fetch_info->coerce_domains;
	  part_fetch_info->regu_list_pred = fetch_info->regu_list_pred;
	}

      current_context->outptr_list = context->outptr_list;
      current_context->during_join_pred = context->during_join_pred;
      current_context->after_join_pred = context->after_join_pred;
      current_context->val_descr = context->val_descr;

      current_context->level = context->level + 1;
      current_context->hash_multiplier = context->hash_multiplier * hash_part_cnt;
    }

  *part_contexts = contexts;

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  /* the caller clears split_info, whose references are not read again */
  if (contexts != NULL)
    {
      hjoin_clear_part_contexts (thread_p, contexts, part_cnt);
    }

  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  return error;
}

/*
 * hjoin_clear_part_contexts() - clear the contexts of the partitions with the partition lists they own, and free them
 *   return: None.
 *   thread_p(in): Thread entry.
 *   part_contexts(in): Contexts made by hjoin_init_part_contexts.
 *   part_cnt(in): Number of partitions.
 */
static void
hjoin_clear_part_contexts (THREAD_ENTRY * thread_p, HASHJOIN_CONTEXT * part_contexts, UINT32 part_cnt)
{
  UINT32 part_index;

  assert (thread_p != NULL);
  assert (part_contexts != NULL);

  for (part_index = 0; part_index < part_cnt; part_index++)
    {
      hjoin_clear_context (thread_p, &part_contexts[part_index]);
    }

  free_and_init (part_contexts);
}

/*
 * hjoin_init_exec_contexts() - list the contexts the join executes, once all the splits are done
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   manager(in/out): Hash join manager; exec_contexts refers to the contexts not split again and to the partitions
 *                    of those split again, in the order of the contexts.
 */
static int
hjoin_init_exec_contexts (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager)
{
  HASHJOIN_CONTEXT *current_context;
  UINT32 context_index, part_index, exec_cnt, exec_index;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (manager->single_context.child_contexts != NULL);
  assert (manager->exec_contexts == NULL);

  exec_cnt = 0;
  for (context_index = 0; context_index < manager->single_context.child_cnt; context_index++)
    {
      current_context = &manager->single_context.child_contexts[context_index];
      exec_cnt += (current_context->child_cnt == 0) ? 1 : current_context->child_cnt;
    }

  manager->exec_contexts = (HASHJOIN_CONTEXT **) db_private_alloc (thread_p, exec_cnt * sizeof (HASHJOIN_CONTEXT *));
  if (manager->exec_contexts == NULL)
    {
      assert_release_error (er_errid () != NO_ERROR);
      return er_errid ();
    }

  exec_index = 0;
  for (context_index = 0; context_index < manager->single_context.child_cnt; context_index++)
    {
      current_context = &manager->single_context.child_contexts[context_index];

      if (current_context->child_cnt == 0)
	{
	  manager->exec_contexts[exec_index++] = current_context;
	  continue;
	}

      for (part_index = 0; part_index < current_context->child_cnt; part_index++)
	{
	  manager->exec_contexts[exec_index++] = &current_context->child_contexts[part_index];
	}
    }
  assert (exec_index == exec_cnt);
  manager->exec_cnt = exec_cnt;

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;
}

/*
 * hjoin_clear_exec_contexts() - free the list of the contexts the join executes; the contexts stay with their owners
 *   return: None.
 *   thread_p(in): Thread entry.
 *   manager(in/out): Hash join manager.
 */
static void
hjoin_clear_exec_contexts (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager)
{
  assert (thread_p != NULL);
  assert (manager != NULL);

  if (manager->exec_contexts != NULL)
    {
      db_private_free_and_init (thread_p, manager->exec_contexts);
    }
  manager->exec_cnt = 0;
}

/*
 * hjoin_calc_hash_table_size() - memory the hash table of a build input takes, as hjoin_scan_init compares it
 *   return: Size in bytes.
 *   list_id(in): Build input; its tuple_cnt fits in int.
 *   method(in): HASH_METH_IN_MEM or HASH_METH_HYBRID.
 */
static UINT64
hjoin_calc_hash_table_size (QFILE_LIST_ID * list_id, HASH_METHOD method)
{
  UINT64 slot_array_size, entries_size, payload_size;

  assert (list_id != NULL);
  assert (list_id->tuple_cnt <= INT_MAX);

  slot_array_size = (UINT64) mht_hls_slot_count ((int) list_id->tuple_cnt) * sizeof (MHT_HLS_SLOT);
  entries_size = (UINT64) list_id->tuple_cnt * sizeof (MHT_HLS_ENTRY);

  if (method == HASH_METH_IN_MEM)
    {
      /* IN_MEM: slot array + one entry (header) per row + the tuples themselves */
      payload_size = (UINT64) list_id->page_cnt * DB_PAGESIZE;
    }
  else
    {
      /* HYBRID: slot array + one entry (header) per row + a tuple position per row; tuples stay on the temp file */
      assert (method == HASH_METH_HYBRID);
      payload_size = (UINT64) list_id->tuple_cnt * sizeof (QFILE_TUPLE_SIMPLE_POS);
    }

  return slot_array_size + entries_size + payload_size;
}

/*
 * hjoin_scan_init() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   hash_scan(in/out): Hash scan structure to initialize.
 *   key_cnt(in): Number of join columns.
 *   mem_limit(in): max_hash_list_scan_size; 0 is possible (see hjoin_check_partition), and then every size check
 *                  fails and HASH_FILE is chosen.
 *   list_id(in): List identifier to be used as build input.
 */
int
hjoin_scan_init (THREAD_ENTRY * thread_p, HASH_LIST_SCAN * hash_scan, int key_cnt, UINT64 mem_limit,
		 QFILE_LIST_ID * list_id)
{
  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (hash_scan != NULL);
  assert (list_id == NULL || list_id->tuple_cnt > 0);
  assert (key_cnt > 0);

  assert (hash_scan->build_regu_list == NULL);	/* Unused */
  assert (hash_scan->probe_regu_list == NULL);	/* Unused */

  hash_scan->temp_key = qdata_alloc_hscan_key (thread_p, key_cnt, true);
  if (hash_scan->temp_key == NULL)
    {
      goto error_exit;
    }

  hash_scan->temp_new_key = qdata_alloc_hscan_key (thread_p, key_cnt, true);
  if (hash_scan->temp_new_key == NULL)
    {
      goto error_exit;
    }

  if (list_id != NULL)
    {
      UINT64 in_mem_size = 0;
      UINT64 hybrid_size = 0;

      /* the slot array is int-indexed; the estimates are computable only when tuple_cnt fits in int */
      if (list_id->tuple_cnt <= INT_MAX)
	{
	  in_mem_size = hjoin_calc_hash_table_size (list_id, HASH_METH_IN_MEM);
	  hybrid_size = hjoin_calc_hash_table_size (list_id, HASH_METH_HYBRID);
	}

      if (list_id->tuple_cnt <= INT_MAX && in_mem_size <= mem_limit)
	{
	  hash_scan->hash_list_scan_type = HASH_METH_IN_MEM;

	  hash_scan->memory.hash_table = mht_create_hls ("Hash Join", list_id->tuple_cnt, NULL, NULL);
	  if (hash_scan->memory.hash_table == NULL)
	    {
	      goto error_exit;
	    }

	  hash_scan->memory.curr_hash_entry = NULL;
	}
      else if (list_id->tuple_cnt <= INT_MAX && hybrid_size <= mem_limit)
	{
	  hash_scan->hash_list_scan_type = HASH_METH_HYBRID;

	  hash_scan->memory.hash_table = mht_create_hls ("Hash Join", list_id->tuple_cnt, NULL, NULL);
	  if (hash_scan->memory.hash_table == NULL)
	    {
	      goto error_exit;
	    }

	  hash_scan->memory.curr_hash_entry = NULL;
	}
      else
	{
	  hash_scan->hash_list_scan_type = HASH_METH_HASH_FILE;

	  hash_scan->file.hash_table = (FHSID *) db_private_alloc (thread_p, sizeof (FHSID));
	  if (hash_scan->file.hash_table == NULL)
	    {
	      goto error_exit;
	    }

	  if (fhs_create (thread_p, hash_scan->file.hash_table, list_id->tuple_cnt) == NULL)
	    {
	      /* the FHSID has no valid files; free it so that hjoin_scan_clear does not destroy them */
	      db_private_free_and_init (thread_p, hash_scan->file.hash_table);
	      goto error_exit;
	    }

	  hash_scan->file.curr_oid = OID_INITIALIZER;
	  hash_scan->file.is_dk_bucket = false;
	}
    }
  else
    {
      /* skip hash table */
      hash_scan->hash_list_scan_type = HASH_METH_NOT_USE;
    }

  hash_scan->curr_hash_key = 0;

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  hjoin_scan_clear (thread_p, hash_scan);

  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  return error;
}

/*
 * hjoin_scan_clear() -
 *   return: None.
 *   thread_p(in): Thread entry.
 *   hash_scan(in): Hash scan structure to clear.
 */
void
hjoin_scan_clear (THREAD_ENTRY * thread_p, HASH_LIST_SCAN * hash_scan)
{
  assert (thread_p != NULL);
  assert (hash_scan != NULL);

  if (hash_scan->temp_key != NULL)
    {
      qdata_free_hscan_key (thread_p, hash_scan->temp_key, hash_scan->temp_key->val_count);
      hash_scan->temp_key = NULL;
    }

  if (hash_scan->temp_new_key != NULL)
    {
      qdata_free_hscan_key (thread_p, hash_scan->temp_new_key, hash_scan->temp_new_key->val_count);
      hash_scan->temp_new_key = NULL;
    }

  switch (hash_scan->hash_list_scan_type)
    {
    case HASH_METH_IN_MEM:
    case HASH_METH_HYBRID:
      if (hash_scan->memory.hash_table != NULL)
	{
	  mht_destroy_hls (hash_scan->memory.hash_table);
	  hash_scan->memory.hash_table = NULL;
	}
      break;

    case HASH_METH_HASH_FILE:
      if (hash_scan->file.hash_table != NULL)
	{
	  fhs_destroy (thread_p, hash_scan->file.hash_table);
	  db_private_free_and_init (thread_p, hash_scan->file.hash_table);
	}
      break;

    case HASH_METH_NOT_USE:
      /* fall through */
    default:
      /* Nothing to do */
      break;
    }

  hash_scan->hash_list_scan_type = HASH_METH_NOT_USE;
}

/*
 * hjoin_check_empty_inputs() -
 *   return: One of the following HASHJOIN_STATUS values:
 *           - HASHJOIN_STATUS_END: Inner join with one empty input, or outer join with empty preserved side.
 *           - HASHJOIN_STATUS_FILL_NULL_VALUES: Outer join with empty null-supplying side.
 *           - HASHJOIN_STATUS_TRY: Both inputs are non-empty; proceed with the join.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): Hash join context containing per-partition state.
 */
static HASHJOIN_STATUS
hjoin_check_empty_inputs (HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context)
{
  HASHJOIN_FETCH_INFO *outer, *inner;
  INT64 outer_tuple_cnt, inner_tuple_cnt;
  HASHJOIN_STATUS status;

  assert (manager != NULL);
  assert (context != NULL);

  outer = &context->outer;
  inner = &context->inner;

  /* When aptr_list is executed in qexec_execute_mainblock_internal,
   * it checks the results from outer_xasl and inner_xasl in merge_info.
   * If either has no result, the other is skipped,
   * and the skipped node can have a type count of 0 in list_id.type_list. */
  if (outer->list_id == NULL || inner->list_id == NULL)
    {
      return HASHJOIN_STATUS_END;
    }

  outer_tuple_cnt = outer->list_id->tuple_cnt;
  inner_tuple_cnt = inner->list_id->tuple_cnt;

  /* HASHJOIN_STATUS_END must be checked first. */

  switch (manager->join_type)
    {
    case JOIN_INNER:
    case JOIN_SEMI:
      status = (outer_tuple_cnt == 0 || inner_tuple_cnt == 0) ? HASHJOIN_STATUS_END : HASHJOIN_STATUS_TRY;
      break;

    case JOIN_LEFT:
    case JOIN_ANTI:
      status =
	(outer_tuple_cnt == 0) ? HASHJOIN_STATUS_END : (inner_tuple_cnt ==
							0) ? HASHJOIN_STATUS_FILL_NULL_VALUES : HASHJOIN_STATUS_TRY;
      break;

    case JOIN_RIGHT:
      status =
	(inner_tuple_cnt == 0) ? HASHJOIN_STATUS_END : (outer_tuple_cnt ==
							0) ? HASHJOIN_STATUS_FILL_NULL_VALUES : HASHJOIN_STATUS_TRY;
      break;

    default:
      /* impossible case */
      assert_release_error (false);
      status = HASHJOIN_STATUS_ERROR;
    }

  return status;
}

/*
 * hjoin_fetch_val_list() - fetch the current probe and build tuples into the buffers their regu_list_pred fills
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   probe(in/out): Probe side; is_ready keeps a fetched tuple from being fetched again.
 *   build(in/out): Build side; is_ready keeps a fetched tuple from being fetched again.
 *   val_descr(in): Value descriptor for query evaluation.
 */
STATIC_INLINE int
hjoin_fetch_val_list (THREAD_ENTRY * thread_p, HASHJOIN_FETCH_INFO * probe, HASHJOIN_FETCH_INFO * build,
		      VAL_DESCR * val_descr)
{
  assert (thread_p != NULL);
  assert (probe != NULL);
  assert (build != NULL);
  assert (val_descr != NULL);

  if (!probe->is_ready)
    {
      if (fetch_val_list (thread_p, probe->regu_list_pred, val_descr, NULL, NULL, &probe->tuple_record, PEEK)
	  != NO_ERROR)
	{
	  assert_release_error (er_errid () != NO_ERROR);
	  return er_errid ();
	}
      probe->is_ready = true;
    }

  if (!build->is_ready)
    {
      if (fetch_val_list (thread_p, build->regu_list_pred, val_descr, NULL, NULL, &build->tuple_record, PEEK)
	  != NO_ERROR)
	{
	  assert_release_error (er_errid () != NO_ERROR);
	  return er_errid ();
	}
      build->is_ready = true;
    }

  return NO_ERROR;
}

/* Two join column values once converted, compared as the compiler decided (tp_value_compare without coercion). No
 * key compares by its values: the compiler reads an OBJECT column as OID and decides no NULL or variable column
 * (xts_pack_hash_join_keys). */
static inline DB_VALUE_COMPARE_RESULT
hjoin_compare_key (const DOMAIN_COMPARE * compare, const DB_VALUE * value1, const DB_VALUE * value2)
{
  assert (compare->method != DOMAIN_COMPARE_OBJECT && compare->method != DOMAIN_COMPARE_VALUES);
  return domain_compare_values (compare, value1, value2, 0, NULL);
}

/*
 * hjoin_fetch_key() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   fetch_info(in): Information for reading join column values. 
 *   tuple_record(in): Tuple to read values from.
 *   key(in/out): Space for reading join column values.
 *   compare_key(in): Key for comparison with the read key. (can be NULL).
 *   need_skip_next(in/out): Set to true if the current tuple should be skipped.
 */
int
hjoin_fetch_key (THREAD_ENTRY * thread_p, HASHJOIN_FETCH_INFO * fetch_info, QFILE_TUPLE_RECORD * tuple_record,
		 HASH_SCAN_KEY * key, HASH_SCAN_KEY * compare_key, bool * need_skip_next)
{
  TP_DOMAIN **domains, **coerce_domains;
  TP_VALUE_CONVERTER *converters;
  int *value_indexes;

  int value_index, key_index;
  bool value_is_null;

  TP_DOMAIN_STATUS domain_status = DOMAIN_COMPATIBLE;
  DB_VALUE pre_coerce_value;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (fetch_info != NULL);
  assert (fetch_info->input != NULL);
  assert (tuple_record != NULL);
  assert (tuple_record->tpl != NULL);
  assert (key != NULL);
  assert (need_skip_next != NULL);
  assert (*need_skip_next == false);

  domains = fetch_info->input->domains;
  value_indexes = fetch_info->input->value_indexes;
  converters = fetch_info->input->converters;
  coerce_domains = fetch_info->coerce_domains;
  assert (domains != NULL);
  assert (value_indexes != NULL);
  assert (converters != NULL);
  assert (coerce_domains != NULL);

  db_make_null (&pre_coerce_value);

  /* value_indexes is non-decreasing (a value may serve several keys), so the slot cache keeps locates O(1) */
  for (key_index = 0; key_index < key->val_count; key_index++)
    {
      value_index = value_indexes[key_index];
      pr_clear_value (key->values[key_index]);

      if (converters[key_index] != NULL)
	{
	  error = qfile_slot_read_column_value (tuple_record, value_index, domains[key_index], &pre_coerce_value, false,
						&value_is_null);
	  if (error != NO_ERROR)
	    {
	      goto error_exit;
	    }
	  /* Skip the tuple if any value is NULL */
	  if (value_is_null)
	    {
	      goto skip_next;
	    }

	  if (TP_DOMAIN_TYPE (coerce_domains[key_index]) == DB_TYPE_NUMERIC
	      && TP_DOMAIN_TYPE (domains[key_index]) == DB_TYPE_NUMERIC
	      && coerce_domains[key_index]->precision == DB_DEFAULT_NUMERIC_PRECISION
	      && pre_coerce_value.domain.numeric_info.precision != DB_DEFAULT_NUMERIC_PRECISION
	      && pre_coerce_value.domain.numeric_info.scale < 0)
	    {
	      /* 
	       * for float numeric and fixed numeric, this is used to recalculate the fixed
	       * numeric's precision later, as it must be known accurately during normalization.
	       * 
	       * note: A value in numeric(38,0) column does not guarantee precision 38.
	       */
	      pre_coerce_value.domain.numeric_info.precision = DB_HJOIN_NUMERIC_PRECISION_DEFERRED;
	    }

	  domain_status =
	    tp_value_convert (converters[key_index], coerce_domains[key_index], &pre_coerce_value,
			      key->values[key_index]);
	  if (domain_status != DOMAIN_COMPATIBLE)
	    {
	      tp_domain_status_er_set (domain_status, ARG_FILE_LINE, &pre_coerce_value, coerce_domains[key_index]);
	      pr_clear_value (key->values[key_index]);
	      pr_clear_value (&pre_coerce_value);
	      goto error_exit;
	    }

	  pr_clear_value (&pre_coerce_value);
	}
      else
	{
	  error =
	    qfile_slot_read_column_value (tuple_record, value_index, domains[key_index], key->values[key_index], false,
					  &value_is_null);
	  if (error != NO_ERROR)
	    {
	      goto error_exit;
	    }
	  /* Skip the tuple if any value is NULL */
	  if (value_is_null)
	    {
	      goto skip_next;
	    }
	}

      /* Skip the tuple if any value does not match */
      if (compare_key != NULL
	  && hjoin_compare_key (&fetch_info->input->compares[key_index], key->values[key_index],
				compare_key->values[key_index]) != DB_EQ)
	{
	  goto skip_next;
	}
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

skip_next:
  *need_skip_next = true;

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  return error;
}

/*
 * hjoin_locate_tuple_hash_key() - locate the body of the leading hash-key column (INT, always bound)
 *   return: pointer to the 4-byte hash key inside the tuple
 *   tuple_record(in): tuple containing the hash key as its first column
 */
QFILE_TUPLE
hjoin_locate_tuple_hash_key (QFILE_TUPLE_RECORD * tuple_record)
{
  int len;
  bool is_null;
  QFILE_TUPLE body;

  body = (QFILE_TUPLE) qfile_slot_get_column_data (tuple_record, 0, &len, &is_null);
  assert (!is_null);
  assert (len == tp_Integer.disksize);	/* FIXED INT column: the body is the aligned 4-byte value itself */

  return body;
}

/*
 * hjoin_update_tuple_hash_key() -
 *   return: None
 *   thread_p(in): Thread entry.
 *   tuple_record(in): Tuple containing the hash key tuple value.
 *   hash_key(in): Hash key to store in the tuple value.
 */
void
hjoin_update_tuple_hash_key (THREAD_ENTRY * thread_p, QFILE_TUPLE_RECORD * tuple_record, UINT32 hash_key)
{
  QFILE_TUPLE tuple_value;

  assert (thread_p != NULL);
  assert (tuple_record != NULL);

  tuple_value = hjoin_locate_tuple_hash_key (tuple_record);
  assert (OR_GET_INT (tuple_value) == -1);

  OR_PUT_INT (tuple_value, hash_key);
}

/*
 * hjoin_build() -
 *   return: Error code (NO_ERROR if successful, error code otherwise)
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): Hash join context containing per-partition state.
 */
static int
hjoin_build (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context)
{
  SCAN_CODE scan_code;
  bool need_skip_next = false;

  HASHJOIN_FETCH_INFO *build = NULL;
  QFILE_TUPLE tuple_value;

  HASH_LIST_SCAN *hash_scan;
  HASH_METHOD hash_method;
  HASH_SCAN_KEY *key;

  HJOIN_PREHASH *prehash = NULL;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);

  HASHJOIN_STATS *stats = context->stats;
  HASHJOIN_START_STATS start_stats = HASHJOIN_START_STATS_INITIALIZER;
  assert (!thread_is_on_trace (thread_p) || stats != NULL);

  build = context->build;
  assert (build != NULL);
  assert (build->list_scan_id.status != S_CLOSED);

  // *INDENT-OFF*
  build->tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  // *INDENT-ON*

  hash_scan = &context->hash_scan;

  hash_method = hash_scan->hash_list_scan_type;
  assert (hash_method != HASH_METH_NOT_USE);

  key = hash_scan->temp_key;
  assert (key != NULL);

  if (thread_is_on_trace (thread_p))
    {
      hjoin_trace_start (thread_p, &start_stats);
    }

  if (manager->single_context.child_cnt == 0)	/* HASHJOIN_STATUS_SINGLE */
    {
      prehash = hjoin_prehash_for_build (thread_p, manager, context);
    }

  if (prehash != NULL)
    {
      /* HASHJOIN_STATUS_SINGLE, the build input's hashes taken as its tuples were written: the i-th tuple of the
       * scan is the i-th written, its hash the i-th, or it is one of the NULL-key tuples hjoin_fetch_key () would
       * have the build skip; the keys are not read */
      INT64 row = 0, null_index = 0;
      UINT32 hash_key;
      bool is_null_row;

      while ((scan_code =
	      qfile_scan_list_next (thread_p, &build->list_scan_id, &build->tuple_record, PEEK)) == S_SUCCESS)
	{
	  assert (row < prehash->cnt);

	  is_null_row = (null_index < prehash->null_cnt && prehash->null_rows[null_index] == row);
	  if (is_null_row)
	    {
	      null_index++;
	    }
	  hash_key = prehash->hashes[row];
	  row++;

#if !defined (NDEBUG)
	  /* the tuple's keys read and hashed as the loop below does: the same skip, the same hash */
	  error = hjoin_prehash_check (thread_p, build, key, is_null_row, hash_key, hash_method);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }
#endif /* !NDEBUG */

	  if (is_null_row)
	    {
	      continue;
	    }

	  hash_scan->curr_hash_key = qdata_hash_scan_key_finish (hash_key, hash_method);

	  error = hjoin_build_key (thread_p, hash_scan, &build->list_scan_id, &build->tuple_record);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }
	}			/* while (qfile_scan_list_next (list_scan_id)) */

      assert (scan_code != S_END || error != NO_ERROR || (row == prehash->cnt && null_index == prehash->null_cnt));

      if (thread_is_on_trace (thread_p))
	{
	  stats->build_prehashed = true;
	}
    }
  else if (manager->single_context.child_cnt == 0)	/* HASHJOIN_STATUS_SINGLE */
    {
      while ((scan_code =
	      qfile_scan_list_next (thread_p, &build->list_scan_id, &build->tuple_record, PEEK)) == S_SUCCESS)
	{
	  error =
	    hjoin_fetch_key (thread_p, build, &build->tuple_record, key, NULL /* compare_key */ , &need_skip_next);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }
	  else if (need_skip_next)
	    {
	      need_skip_next = false;	/* init */
	      continue;
	    }
	  else
	    {
	      hash_scan->curr_hash_key = qdata_hash_scan_key (key, UINT_MAX, hash_method);

	      error = hjoin_build_key (thread_p, hash_scan, &build->list_scan_id, &build->tuple_record);
	      if (error != NO_ERROR)
		{
		  break;	/* error_exit */
		}
	    }
	}			/* while (qfile_scan_list_next (list_scan_id)) */
    }
  else
    {
      while ((scan_code =
	      qfile_scan_list_next (thread_p, &build->list_scan_id, &build->tuple_record, PEEK)) == S_SUCCESS)
	{
	  tuple_value = hjoin_locate_tuple_hash_key (&build->tuple_record);
	  hash_scan->curr_hash_key = (UINT32) OR_GET_INT (tuple_value);

	  error = hjoin_build_key (thread_p, hash_scan, &build->list_scan_id, &build->tuple_record);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }
	}			/* while (qfile_scan_list_next (list_scan_id)) */
    }

  if (thread_is_on_trace (thread_p))
    {
      hjoin_trace_end (thread_p, &stats->build, &start_stats);
      stats->build.read_rows = build->list_id->tuple_cnt;
      assert (stats->build.read_keys == 0);
      stats->build.qualified_rows = build->list_id->tuple_cnt;
    }

  if (manager->single_context.child_cnt == 0)	/* HASHJOIN_STATUS_SINGLE: the one build the hashes were for */
    {
      hjoin_prehash_done (thread_p, manager);
    }

  /* qfile_close_scan is called by the caller. */

  if (scan_code == S_ERROR || error != NO_ERROR)
    {
      error = (error == NO_ERROR) ? er_errid () : error;
      goto error_exit;
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  return error;
}

/*
 * hjoin_build_key() -
 *   return: Error code (NO_ERROR if successful, error code otherwise)
 *   thread_p(in): Thread entry.
 *   hash_scan(in): Hash scan structure used for hash table operations.
 *   list_scan_id(in): Scan identifier for the build input.
 *   tuple_record(in): Tuple to be inserted into the hash table
 */
static int
hjoin_build_key (THREAD_ENTRY * thread_p, HASH_LIST_SCAN * hash_scan, QFILE_LIST_SCAN_ID * list_scan_id,
		 QFILE_TUPLE_RECORD * tuple_record)
{
  MHT_HLS_ENTRY *entry = NULL;
  TFTID tftid;

  assert (thread_p != NULL);
  assert (hash_scan != NULL);
  assert (list_scan_id != NULL);
  assert (tuple_record != NULL && tuple_record->tpl != NULL);

  switch (hash_scan->hash_list_scan_type)
    {
    case HASH_METH_IN_MEM:
      assert (hash_scan->memory.hash_table != NULL);

      entry = qdata_alloc_hscan_value (thread_p, hash_scan->memory.hash_table->heap_id, tuple_record->tpl);
      if (entry == NULL)
	{
	  assert_release_error (er_errid () != NO_ERROR);
	  return er_errid ();
	}

      if (mht_put_hls (hash_scan->memory.hash_table, (void *) &hash_scan->curr_hash_key, entry) == NULL)
	{
	  assert_release_error (er_errid () != NO_ERROR);
	  return er_errid ();
	}
      break;

    case HASH_METH_HYBRID:
      assert (hash_scan->memory.hash_table != NULL);

      entry = qdata_alloc_hscan_value_OID (thread_p, hash_scan->memory.hash_table->heap_id, list_scan_id);
      if (entry == NULL)
	{
	  assert_release_error (er_errid () != NO_ERROR);
	  return er_errid ();
	}

      if (mht_put_hls (hash_scan->memory.hash_table, (void *) &hash_scan->curr_hash_key, entry) == NULL)
	{
	  assert_release_error (er_errid () != NO_ERROR);
	  return er_errid ();
	}
      break;

    case HASH_METH_HASH_FILE:
      assert (hash_scan->file.hash_table != NULL);

      SET_TFTID (tftid, list_scan_id->curr_vpid.volid, list_scan_id->curr_vpid.pageid, list_scan_id->curr_offset);
      if (fhs_insert (thread_p, hash_scan->file.hash_table, (void *) &hash_scan->curr_hash_key, &tftid) == NULL)
	{
	  assert_release_error (er_errid () != NO_ERROR);
	  return er_errid ();
	}
      break;

    case HASH_METH_NOT_USE:
    default:
      /* impossible case */
      assert_release_error (false);
      return er_errid ();
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;
}

/*
 * hjoin_probe() -
 *   return: Error code (NO_ERROR if successful, error code otherwise)
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): Hash join context containing per-partition state.
 *   list_id(in/out): Result list; it may already hold the tuples of other partitions.
 */
static int
hjoin_probe (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context, QFILE_LIST_ID * list_id)
{
  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (list_id != NULL);

#if defined (SERVER_MODE)
  if (context->status == HASHJOIN_STATUS_PARALLEL_PROBE)
    {
      assert (context == &manager->single_context);

      // *INDENT-OFF*
      error = parallel_query::hash_join::probe_prepare (*thread_p, manager);
      if (error != NO_ERROR)
	{
	  goto error_exit;
	}

      error = parallel_query::hash_join::probe_execute (*thread_p, manager);
      if (error != NO_ERROR)
	{
	  goto error_exit;
	}
      // *INDENT-ON*
    }
  else
#endif /* defined (SERVER_MODE) */
    {
      error = qfile_reopen_list_as_append_mode (thread_p, list_id);
      if (error != NO_ERROR)
	{
	  goto error_exit;
	}

      if (IS_NULL_FILL_JOIN_TYPE (manager->join_type))
	{
	  error = hjoin_outer_probe (thread_p, manager, context, list_id);
	}
      else
	{
	  error = hjoin_inner_probe (thread_p, manager, context, list_id);
	}

      qfile_close_list (thread_p, list_id);
    }

cleanup:
  /* Check if qfile_close_list was called */
  assert (list_id->last_pgptr == NULL);

  return error;

error_exit:
  qfile_close_list (thread_p, list_id);

  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  goto cleanup;
}

/*
 * hjoin_inner_probe() -
 *   return: Error code (NO_ERROR if successful, error code otherwise)
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): Hash join context containing per-partition state.
 *   list_id(in/out): Result list; it may already hold the tuples of other partitions.
 */
static int
hjoin_inner_probe (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
		   QFILE_LIST_ID * list_id)
{
  INT64 start_tuple_cnt;
  QFILE_TUPLE_RECORD overflow_record = QFILE_TUPLE_RECORD_INITIALIZER;
  SCAN_CODE scan_code;
  bool need_skip_next = false;

  HASHJOIN_FETCH_INFO *outer, *inner;
  HASHJOIN_FETCH_INFO *build = NULL, *probe = NULL;
  QFILE_TUPLE tuple_value;

  HASH_LIST_SCAN *hash_scan;
  HASH_METHOD hash_method;
  HASH_SCAN_KEY *key, *found_key;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (list_id != NULL);

  HASHJOIN_STATS *stats = context->stats;
  HASHJOIN_START_STATS start_stats = HASHJOIN_START_STATS_INITIALIZER;
  assert (!thread_is_on_trace (thread_p) || stats != NULL);

  outer = &context->outer;
  inner = &context->inner;
  assert (outer->list_scan_id.status != S_CLOSED);
  assert (inner->list_scan_id.status != S_CLOSED);

  build = context->build;
  probe = context->probe;
  assert (build != NULL);
  assert (probe != NULL);

  // *INDENT-OFF*
  probe->tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  build->tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  // *INDENT-ON*

  hash_scan = &context->hash_scan;

  hash_method = hash_scan->hash_list_scan_type;
  assert (hash_method != HASH_METH_NOT_USE);

  key = hash_scan->temp_key;
  found_key = hash_scan->temp_new_key;
  assert (key != NULL);
  assert (found_key != NULL);

  start_tuple_cnt = list_id->tuple_cnt;

  if (thread_is_on_trace (thread_p))
    {
      hjoin_trace_start (thread_p, &start_stats);
    }

  while ((scan_code = qfile_scan_list_next (thread_p, &probe->list_scan_id, &probe->tuple_record, PEEK)) == S_SUCCESS)
    {
      probe->is_ready = false;

      if (manager->single_context.child_cnt == 0)	/* HASHJOIN_STATUS_SINGLE */
	{
	  error = hjoin_fetch_key (thread_p, probe, &probe->tuple_record, key, NULL /* compare_key */ ,
				   &need_skip_next);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }
	  else if (need_skip_next)
	    {
	      need_skip_next = false;	/* init */
	      continue;
	    }
	  else
	    {
	      /* fall through */
	    }

	  hash_scan->curr_hash_key = qdata_hash_scan_key (key, UINT_MAX, hash_method);
	}
      else
	{
	  tuple_value = hjoin_locate_tuple_hash_key (&probe->tuple_record);
	  hash_scan->curr_hash_key = (UINT32) OR_GET_INT (tuple_value);
	}

      do
	{
	  build->is_ready = false;

	  error = hjoin_probe_key (thread_p, hash_scan, &build->list_scan_id, &build->tuple_record);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }

	  if (build->tuple_record.tpl == NULL)
	    {
	      break;		/* not found */
	    }

	  if (thread_is_on_trace (thread_p))
	    {
	      stats->probe.read_keys++;	/* found */
	    }

	  if (manager->single_context.child_cnt != 0)	/* HASHJOIN_STATUS_PARTITION or HASHJOIN_STATUS_PARALLEL */
	    {
	      error = hjoin_fetch_key (thread_p, probe, &probe->tuple_record, key, NULL /* compare_key */ ,
				       &need_skip_next);
	      if (error != NO_ERROR)
		{
		  break;	/* error_exit */
		}
	      else if (need_skip_next)
		{
		  need_skip_next = false;	/* init */

		  /* impossible case */
		  assert_release_error (false);
		  error = er_errid ();
		  break;
		}
	      else
		{
		  /* fall through */
		}
	    }

	  error = hjoin_fetch_key (thread_p, build, &build->tuple_record, found_key, key /* compare_key */ ,
				   &need_skip_next);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }
	  else if (need_skip_next)
	    {
	      need_skip_next = false;	/* init */
	      continue;
	    }
	  else
	    {
	      /* fall through */
	    }

	  if (context->after_join_pred != NULL)
	    {
	      DB_LOGICAL ev_res;

	      ev_res = hjoin_eval_pred (thread_p, probe, build, context->after_join_pred, context->val_descr);
	      if (ev_res == V_ERROR)
		{
		  assert_release_error (er_errid () != NO_ERROR);
		  error = er_errid ();
		  break;	/* error_exit */
		}

	      /* Search the next hash entry if additional conditions are not satisfied */
	      if (ev_res != V_TRUE)
		{
		  continue;
		}
	    }			/* if (context->after_join_pred != NULL) */

	  error =
	    hjoin_add_tuple_to_list_id (thread_p, context, list_id, &outer->tuple_record, &inner->tuple_record,
					manager->merge_info, &overflow_record);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }

	  if (manager->join_type == JOIN_SEMI)
	    {
	      /* semi join: one match is enough to emit this row, so stop scanning. */
	      qfile_slot_reset (&build->tuple_record);
	      break;
	    }
	}
      while (true);

      if (error != NO_ERROR)
	{
	  break;		/* error_exit */
	}
    }				/* while (qfile_scan_list_next (list_scan_id)) */

  if (thread_is_on_trace (thread_p))
    {
      hjoin_trace_end (thread_p, &stats->probe, &start_stats);
      stats->probe.read_rows = probe->list_id->tuple_cnt;
      stats->probe.qualified_rows = list_id->tuple_cnt - start_tuple_cnt;
    }

  /* qfile_close_scan is called by the caller. */

  if (scan_code == S_ERROR || error != NO_ERROR)
    {
      error = (error == NO_ERROR) ? er_errid () : error;
      goto error_exit;
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();

cleanup:
  if (overflow_record.tpl != NULL)
    {
      db_private_free_and_init (thread_p, overflow_record.tpl);
    }

  return error;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  goto cleanup;
}

/*
 * hjoin_outer_probe() -
 *   return: Error code (NO_ERROR if successful, error code otherwise)
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 *   context(in): Hash join context containing per-partition state.
 *   list_id(in/out): Result list; it may already hold the tuples of other partitions.
 */
static int
hjoin_outer_probe (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context,
		   QFILE_LIST_ID * list_id)
{
  INT64 start_tuple_cnt;
  QFILE_TUPLE_RECORD overflow_record = QFILE_TUPLE_RECORD_INITIALIZER;
  SCAN_CODE scan_code;
  bool need_skip_next = false;
  bool any_key_matched;

  HASHJOIN_FETCH_INFO *outer, *inner;
  HASHJOIN_FETCH_INFO *build = NULL, *probe = NULL;
  QFILE_TUPLE tuple_value;

  HASH_LIST_SCAN *hash_scan;
  HASH_METHOD hash_method;
  HASH_SCAN_KEY *key, *found_key;

  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (manager != NULL);
  assert (context != NULL);
  assert (list_id != NULL);

  HASHJOIN_STATS *stats = context->stats;
  HASHJOIN_START_STATS start_stats = HASHJOIN_START_STATS_INITIALIZER;
  assert (!thread_is_on_trace (thread_p) || stats != NULL);

  outer = &context->outer;
  inner = &context->inner;
  assert (outer->list_scan_id.status != S_CLOSED);
  assert (inner->list_scan_id.status != S_CLOSED);

  assert (outer->fill_record == NULL || outer->fill_record->tpl == NULL);

  build = context->build;
  probe = context->probe;
  assert (build != NULL);
  assert (probe != NULL);

  // *INDENT-OFF*
  probe->tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  build->tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  // *INDENT-ON*

  hash_scan = &context->hash_scan;

  hash_method = hash_scan->hash_list_scan_type;
  assert (hash_method != HASH_METH_NOT_USE);

  key = hash_scan->temp_key;
  found_key = hash_scan->temp_new_key;
  assert (key != NULL);
  assert (found_key != NULL);

  start_tuple_cnt = list_id->tuple_cnt;

  if (thread_is_on_trace (thread_p))
    {
      hjoin_trace_start (thread_p, &start_stats);
    }

  while ((scan_code = qfile_scan_list_next (thread_p, &probe->list_scan_id, &probe->tuple_record, PEEK)) == S_SUCCESS)
    {
      probe->is_ready = false;

      if (manager->single_context.child_cnt == 0)	/* HASHJOIN_STATUS_SINGLE */
	{
	  error = hjoin_fetch_key (thread_p, probe, &probe->tuple_record, key, NULL /* compare_key */ ,
				   &need_skip_next);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }
	  else if (need_skip_next)
	    {
	      need_skip_next = false;	/* init */

	      if (context->after_join_pred != NULL || context->outptr_list != NULL)
		{
		  /* no build match: null-pad the build side for the after-join predicate and the out list */
		  for (REGU_VARIABLE_LIST regu_var_p = build->regu_list_pred; regu_var_p != NULL;
		       regu_var_p = regu_var_p->next)
		    {
		      pr_clear_value (regu_var_p->value.vfetch_to);
		    }
		  build->is_ready = true;
		}

	      if (context->after_join_pred != NULL)
		{
		  DB_LOGICAL ev_res;

		  ev_res = hjoin_eval_pred (thread_p, probe, build, context->after_join_pred, context->val_descr);
		  if (ev_res == V_ERROR)
		    {
		      assert_release_error (er_errid () != NO_ERROR);
		      error = er_errid ();
		      break;	/* error_exit */
		    }

		  /* Fetch the next row if additional conditions are not satisfied */
		  if (ev_res != V_TRUE)
		    {
		      continue;
		    }
		}		/* if (context->after_join_pred != NULL) */

	      /* NULL key on preserved side — emit fill_record (null on null-supplying side) */
	      error =
		hjoin_add_tuple_to_list_id (thread_p, context, list_id, outer->fill_record, inner->fill_record,
					    manager->merge_info, &overflow_record);
	      if (error != NO_ERROR)
		{
		  break;	/* error_exit */
		}

	      continue;
	    }			/* else if (need_skip_next) */
	  else
	    {
	      /* fall through */
	    }

	  hash_scan->curr_hash_key = qdata_hash_scan_key (key, UINT_MAX, hash_method);
	}
      else
	{
	  tuple_value = hjoin_locate_tuple_hash_key (&probe->tuple_record);
	  hash_scan->curr_hash_key = (UINT32) OR_GET_INT (tuple_value);
	}

      any_key_matched = false;

      do
	{
	  build->is_ready = false;

	  error = hjoin_probe_key (thread_p, hash_scan, &build->list_scan_id, &build->tuple_record);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }

	  if (build->tuple_record.tpl == NULL)
	    {
	      break;		/* not found */
	    }

	  if (thread_is_on_trace (thread_p))
	    {
	      stats->probe.read_keys++;	/* found */
	    }

	  if (manager->single_context.child_cnt != 0)	/* HASHJOIN_STATUS_PARTITION or HASHJOIN_STATUS_PARALLEL */
	    {
	      error = hjoin_fetch_key (thread_p, probe, &probe->tuple_record, key, NULL /* compare_key */ ,
				       &need_skip_next);
	      if (error != NO_ERROR)
		{
		  break;	/* error_exit */
		}
	      else if (need_skip_next)
		{
		  need_skip_next = false;	/* init */

		  /* impossible case */
		  assert_release_error (false);
		  error = er_errid ();
		  break;	/* error_exit */
		}
	      else
		{
		  /* fall through */
		}
	    }

	  error = hjoin_fetch_key (thread_p, build, &build->tuple_record, found_key, key /* compare_key */ ,
				   &need_skip_next);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }
	  else if (need_skip_next)
	    {
	      need_skip_next = false;	/* init */
	      continue;
	    }
	  else
	    {
	      /* fall through */
	    }

	  if (context->during_join_pred != NULL)
	    {
	      DB_LOGICAL ev_res;

	      ev_res = hjoin_eval_pred (thread_p, probe, build, context->during_join_pred, context->val_descr);
	      if (ev_res == V_ERROR)
		{
		  assert_release_error (er_errid () != NO_ERROR);
		  error = er_errid ();
		  break;	/* error_exit */
		}

	      /* Search the next hash entry if additional conditions are not satisfied */
	      if (ev_res != V_TRUE)
		{
		  continue;
		}
	    }			/* if (context->during_join_pred != NULL) */

	  any_key_matched = true;

	  if (manager->join_type == JOIN_ANTI)
	    {
	      /* anti join: one match is enough to suppress this row, so stop scanning.
	       * The unnested subquery condition becomes the ON clause,
	       * so after_join_pred does not decide the match.
	       */
	      qfile_slot_reset (&build->tuple_record);
	      break;
	    }

	  if (context->after_join_pred != NULL)
	    {
	      DB_LOGICAL ev_res;

	      ev_res = hjoin_eval_pred (thread_p, probe, build, context->after_join_pred, context->val_descr);
	      if (ev_res == V_ERROR)
		{
		  assert_release_error (er_errid () != NO_ERROR);
		  error = er_errid ();
		  break;	/* error_exit */
		}

	      /* Search the next hash entry if additional conditions are not satisfied */
	      if (ev_res != V_TRUE)
		{
		  continue;
		}
	    }			/* if (context->after_join_pred != NULL) */

	  error =
	    hjoin_add_tuple_to_list_id (thread_p, context, list_id, &outer->tuple_record, &inner->tuple_record,
					manager->merge_info, &overflow_record);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }
	}
      while (true);

      if (error != NO_ERROR)
	{
	  break;		/* error_exit */
	}

      if (!any_key_matched)
	{
	  if (context->after_join_pred != NULL || context->outptr_list != NULL)
	    {
	      /* no build match: null-pad the build side for the after-join predicate and the out list */
	      for (REGU_VARIABLE_LIST regu_var_p = build->regu_list_pred; regu_var_p != NULL;
		   regu_var_p = regu_var_p->next)
		{
		  pr_clear_value (regu_var_p->value.vfetch_to);
		}
	      build->is_ready = true;
	    }

	  if (context->after_join_pred != NULL)
	    {
	      DB_LOGICAL ev_res;

	      ev_res = hjoin_eval_pred (thread_p, probe, build, context->after_join_pred, context->val_descr);
	      if (ev_res == V_ERROR)
		{
		  assert_release_error (er_errid () != NO_ERROR);
		  error = er_errid ();
		  break;	/* error_exit */
		}

	      /* Fetch the next row if additional conditions are not satisfied */
	      if (ev_res != V_TRUE)
		{
		  continue;
		}
	    }			/* if (context->after_join_pred != NULL) */

	  /* no match — emit fill_record (null on null-supplying side) */
	  error =
	    hjoin_add_tuple_to_list_id (thread_p, context, list_id, outer->fill_record, inner->fill_record,
					manager->merge_info, &overflow_record);
	  if (error != NO_ERROR)
	    {
	      break;		/* error_exit */
	    }
	}			/* if (!any_key_matched) */
    }				/* while (qfile_scan_list_next (probe_scan_id)) */

  if (thread_is_on_trace (thread_p))
    {
      hjoin_trace_end (thread_p, &stats->probe, &start_stats);
      stats->probe.read_rows = probe->list_id->tuple_cnt;
      stats->probe.qualified_rows = list_id->tuple_cnt - start_tuple_cnt;
    }

  /* qfile_close_scan is called by the caller. */

  if (scan_code == S_ERROR || error != NO_ERROR)
    {
      error = (error == NO_ERROR) ? er_errid () : error;
      goto error_exit;
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();

cleanup:
  if (overflow_record.tpl != NULL)
    {
      db_private_free_and_init (thread_p, overflow_record.tpl);
    }

  return error;

error_exit:
  if (error == NO_ERROR || er_errid () == NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  goto cleanup;
}

/*
 * hjoin_probe_key() -
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   hash_scan(in): Hash scan structure used for hash table operations.
 *   list_scan_id(in): Scan identifier for the probe input.
 *   tuple_record(in/out): Tuple found in the hash table.
 */
int
hjoin_probe_key (THREAD_ENTRY * thread_p, HASH_LIST_SCAN * hash_scan, QFILE_LIST_SCAN_ID * list_scan_id,
		 QFILE_TUPLE_RECORD * tuple_record)
{
  MHT_HLS_ENTRY *entry = NULL;
  TFTID tftid;
  EH_SEARCH eh_search;
  QFILE_TUPLE_SIMPLE_POS *simple_pos;
  QFILE_TUPLE_POSITION tuple_position;
  SCAN_CODE scan_code;

  assert (thread_p != NULL);
  assert (hash_scan != NULL);
  assert (list_scan_id != NULL);
  assert (tuple_record != NULL);

  switch (hash_scan->hash_list_scan_type)
    {
    case HASH_METH_IN_MEM:
      assert (hash_scan->memory.hash_table != NULL);

      if (tuple_record->tpl == NULL)
	{
	  entry =
	    mht_get_hls (hash_scan->memory.hash_table, (void *) &hash_scan->curr_hash_key,
			 &hash_scan->memory.curr_hash_entry);
	}
      else
	{
	  entry =
	    mht_get_next_hls (hash_scan->memory.hash_table, (void *) &hash_scan->curr_hash_key,
			      &hash_scan->memory.curr_hash_entry);
	}

      if (entry != NULL)
	{
	  /* in-memory hash entry payload: a raw tuple of the build list, bind it to that list's descriptor */
	  qfile_slot_set_tuple_ptr_and_layout (tuple_record, (QFILE_TUPLE) MHT_HLS_ENTRY_PAYLOAD (entry),
					       0 /* PEEK: the payload is owned by the hash table */ ,
					       &list_scan_id->list_id.type_list);
	}
      else
	{
	  /* not found */
	  qfile_slot_reset (tuple_record);
	}
      break;			/* HASH_METH_IN_MEM */

    case HASH_METH_HYBRID:
      assert (hash_scan->memory.hash_table != NULL);

      if (tuple_record->tpl == NULL)
	{
	  entry =
	    mht_get_hls (hash_scan->memory.hash_table, (void *) &hash_scan->curr_hash_key,
			 &hash_scan->memory.curr_hash_entry);
	}
      else
	{
	  entry =
	    mht_get_next_hls (hash_scan->memory.hash_table,
			      (void *) &hash_scan->curr_hash_key, &hash_scan->memory.curr_hash_entry);
	}

      if (entry != NULL)
	{
	  simple_pos = (QFILE_TUPLE_SIMPLE_POS *) MHT_HLS_ENTRY_PAYLOAD (entry);
	  MAKE_TUPLE_POSTION (tuple_position, simple_pos, list_scan_id);
	  scan_code = qfile_jump_scan_tuple_position (thread_p, list_scan_id, &tuple_position, tuple_record, PEEK);
	  if (scan_code != S_SUCCESS)
	    {
	      assert_release_error (er_errid () != NO_ERROR);
	      return er_errid ();
	    }
	}
      else
	{
	  /* not found */
	  qfile_slot_reset (tuple_record);
	}
      break;			/* HASH_METH_HYBRID */

    case HASH_METH_HASH_FILE:
      assert (hash_scan->file.hash_table != NULL);

      if (tuple_record->tpl == NULL)
	{
	  eh_search = fhs_search (thread_p, hash_scan, &tftid);
	}
      else
	{
	  eh_search = fhs_search_next (thread_p, hash_scan, &tftid);
	}

      if (eh_search == EH_KEY_FOUND)
	{
	  MAKE_TFTID_TO_TUPLE_POSTION (tuple_position, tftid, list_scan_id);
	  scan_code = qfile_jump_scan_tuple_position (thread_p, list_scan_id, &tuple_position, tuple_record, PEEK);
	  if (scan_code != S_SUCCESS)
	    {
	      assert_release_error (er_errid () != NO_ERROR);
	      return er_errid ();
	    }
	}
      else if (eh_search == EH_KEY_NOTFOUND)
	{
	  /* not found */
	  qfile_slot_reset (tuple_record);
	}
      else
	{
	  assert_release_error (er_errid () != NO_ERROR);
	  return er_errid ();
	}
      break;			/* HASH_METH_HASH_FILE */

    case HASH_METH_NOT_USE:
      /* fall through */
    default:
      /* impossible case */
      assert_release_error (false);
      return er_errid ();
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;
}

/*
 * hjoin_eval_pred() -
 *   return: Predicate result (V_TRUE/V_FALSE/V_UNKNOWN), or V_ERROR on a fetch/eval failure.
 *   thread_p(in): Thread entry.
 *   probe(in/out): Probe-side fetch info; is_ready memoizes its fetch.
 *   build(in/out): Build-side fetch info; is_ready memoizes its fetch.
 *   pred(in): Predicate to evaluate.
 *   val_descr(in): Value descriptor for query evaluation.
 */
DB_LOGICAL
hjoin_eval_pred (THREAD_ENTRY * thread_p, HASHJOIN_FETCH_INFO * probe, HASHJOIN_FETCH_INFO * build, PRED_EXPR * pred,
		 VAL_DESCR * val_descr)
{
  assert (thread_p != NULL);
  assert (probe != NULL);
  assert (build != NULL);
  assert (pred != NULL);
  assert (val_descr != NULL);

  if (hjoin_fetch_val_list (thread_p, probe, build, val_descr) != NO_ERROR)
    {
      return V_ERROR;
    }

  return eval_pred (thread_p, pred, val_descr, NULL);
}

/*
 * hjoin_add_tuple_to_list_id() - add the result tuple of the current input tuples
 *   return: Error code (NO_ERROR if successful, error code otherwise).
 *   thread_p(in): Thread entry.
 *   context(in): Hash join context holding the out list, both inputs and the value descriptor.
 *   list_id(in/out): List identifier the tuple is added to.
 *   outer_record(in): Outer tuple to merge. (can be NULL).
 *   inner_record(in): Inner tuple to merge. (can be NULL).
 *   merge_info(in): Information used to merge the joined result.
 *   overflow_record(in/out): Space for a tuple that does not fit on a single page or cannot take the tuple descriptor
 *     path (a set column).
 */
int
hjoin_add_tuple_to_list_id (THREAD_ENTRY * thread_p, HASHJOIN_CONTEXT * context, QFILE_LIST_ID * list_id,
			    QFILE_TUPLE_RECORD * outer_record, QFILE_TUPLE_RECORD * inner_record,
			    QFILE_LIST_MERGE_INFO * merge_info, QFILE_TUPLE_RECORD * overflow_record)
{
  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (context != NULL);
  assert (list_id != NULL);
  assert (outer_record != NULL || inner_record != NULL);
  assert (merge_info != NULL);
  assert (overflow_record != NULL);

  if (context->outptr_list != NULL)
    {
      /* the out list: evaluated with its compiled program as qexec_end_one_iteration () does for the wrapper */
      error = hjoin_fetch_val_list (thread_p, context->probe, context->build, context->val_descr);
      if (error == NO_ERROR)
	{
	  error = qexec_insert_tuple_into_list (thread_p, list_id, context->outptr_list, context->val_descr,
						overflow_record);
	}
    }
  else
    {
      /* merge_info: one deform per input, exact size, page or private buffer */
      error = qfile_merge_tuple_add_list (thread_p, list_id, outer_record, inner_record, merge_info, overflow_record);
    }
  if (error != NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      return er_errid ();
    }

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;
}

/*
 * hjoin_trace_start() -
 *   return: None.
 *   thread_p(in): Thread entry.
 *   start_stats(in/out): Profiling data captured at the start of the step.
 */
void
hjoin_trace_start (THREAD_ENTRY * thread_p, HASHJOIN_START_STATS * start_stats)
{
  assert (thread_p != NULL);
  assert (start_stats != NULL);

  tsc_getticks (&start_stats->tick);
  start_stats->fetches = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES);
  start_stats->ioreads = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS);
}

/*
 * hjoin_trace_end() -
 *   return: None.
 *   thread_p(in): Thread entry.
 *   stats(in/out): Profiling data to accumulate.
 *   start_stats(in): Profiling data captured at the start of the step.
 */
void
hjoin_trace_end (THREAD_ENTRY * thread_p, HASHJOIN_INPUT_STATS * stats, HASHJOIN_START_STATS * start_stats)
{
  TSC_TICKS end_tick;
  TSCTIMEVAL tv_diff;

  assert (thread_p != NULL);
  assert (stats != NULL);
  assert (start_stats != NULL);

  tsc_getticks (&end_tick);
  tsc_elapsed_time_usec (&tv_diff, end_tick, start_stats->tick);

  TSC_ADD_TIMEVAL (stats->elapsed_time, tv_diff);
  stats->fetches += perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES) - start_stats->fetches;
  stats->ioreads += perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS) - start_stats->ioreads;
}

/*
 * hjoin_trace_merge_stats() -
 *   return: None.
 *   stats(in/out): Profiling data to be merged.
 *   context_stats(in): Profiling data per-partition.
 */
void
hjoin_trace_merge_stats (HASHJOIN_STATS * stats, HASHJOIN_STATS * context_stats, HASHJOIN_STATUS status)
{
  assert (stats != NULL);
  assert (context_stats != NULL);

  if (stats == NULL || context_stats == NULL)
    {
      /* impossible case */
      assert (false);
      return;
    }

  if (status != HASHJOIN_STATUS_PARALLEL && status != HASHJOIN_STATUS_PARALLEL_PROBE)
    {
      TSC_ADD_TIMEVAL (stats->build.elapsed_time, context_stats->build.elapsed_time);
    }
  stats->build.fetches += context_stats->build.fetches;
  stats->build.ioreads += context_stats->build.ioreads;
  stats->build.read_rows += context_stats->build.read_rows;
  stats->build.read_keys += context_stats->build.read_keys;
  stats->build.qualified_rows += context_stats->build.qualified_rows;

  switch (context_stats->hash_method)
    {
    case HASH_METH_IN_MEM:
      stats->use_hash_memory = true;
      break;

    case HASH_METH_HYBRID:
      stats->use_hash_hybrid = true;
      break;

    case HASH_METH_HASH_FILE:
      stats->use_hash_file = true;
      break;

    case HASH_METH_NOT_USE:
      stats->use_hash_skip = true;
      break;

    default:
      /* impossible case */
      assert (false);
      return;
    }

  if (status != HASHJOIN_STATUS_PARALLEL && status != HASHJOIN_STATUS_PARALLEL_PROBE)
    {
      TSC_ADD_TIMEVAL (stats->probe.elapsed_time, context_stats->probe.elapsed_time);
    }
  stats->probe.fetches += context_stats->probe.fetches;
  stats->probe.ioreads += context_stats->probe.ioreads;
  stats->probe.read_rows += context_stats->probe.read_rows;
  stats->probe.read_keys += context_stats->probe.read_keys;
  stats->probe.qualified_rows += context_stats->probe.qualified_rows;
}

/*
 * hjoin_trace_get_worker_stats() -
 *   return: Parallel worker stats at index.
 *   manager(in): Hash join manager containing shared state.
 *   index(in): Parallel worker index.
 */
UINT64 *
hjoin_trace_get_worker_stats (HASHJOIN_MANAGER * manager, int index)
{
  assert (manager != NULL);
  assert (manager->num_parallel_threads > 1);
  assert (index >= 0 && index < manager->num_parallel_threads);

  if (manager->px_worker_stats == NULL)
    {
      assert (false);
      return NULL;
    }

  /* immutable */
  static const int n_stat_values = perfmon_get_number_of_statistic_values ();

  return manager->px_worker_stats + index * n_stat_values;
}

/*
 * hjoin_trace_drain_worker_stats() -
 *   return: None.
 *   thread_p(in): Thread entry.
 *   manager(in): Hash join manager containing shared state.
 */
void
hjoin_trace_drain_worker_stats (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager)
{
  UINT64 *worker_stats;
  int task_cnt, task_index;

  assert (manager != NULL);
  assert (manager->num_parallel_threads > 1);
  assert (manager->px_worker_stats != NULL);

  /* immutable */
  static const size_t stats_size = perfmon_get_number_of_statistic_values () * sizeof (UINT64);

  task_cnt = manager->num_parallel_threads;

  for (task_index = 0; task_index < task_cnt; task_index++)
    {
      worker_stats = hjoin_trace_get_worker_stats (manager, task_index);

      /* everything the worker counted in this phase */
      perfmon_add_values_to_local (thread_p, worker_stats);
      memset (worker_stats, 0, stats_size);
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* Runtime filter: a hash join hands the keys of its build input to the probe input's scan, which drops the rows
 * that cannot match before the joins and lookups above that scan run on them.
 *
 * A join's two inputs are lists made before the join (the HASHJOIN_PROC's aptr_list, outer then inner).  When one
 * input is small -- at most HJOIN_RTF_MAX_KEYS rows -- and the join drops the other input's unmatched rows (an
 * INNER join either way, a SEMI join's outer), the small input runs first and its keys go into an exact set of
 * integers.  The other input's outermost scan then lets a row through only when its key is in the set: rows it
 * drops have no partner, so the join's result is the same.  Q18: the 624 orders of the IN subquery spare 15M
 * customer lookups under the scan of orders. */

#if defined (SERVER_MODE) || defined (SA_MODE)

#define HJOIN_RTF_MAX_KEYS (1 << 20)

/* The slots: open addressing over a power of two, a key per slot and no mark beside it -- an empty slot holds
 * HJOIN_RTF_EMPTY, and a build key equal to it is remembered apart (has_empty_key) -- so a probe reads one line
 * of one array (a used[] beside the keys cost a second line per probe: 9.2% of the serial cycles on a join every
 * row of which matched). */
#define HJOIN_RTF_EMPTY ((INT64) 0x8000000000000000ULL)

struct hjoin_runtime_filter
{
  INT64 *slots;			/* open addressing, power-of-two size; HJOIN_RTF_EMPTY where no key is */
  UINT64 mask;
  INT64 n_keys;
  bool is_date;			/* DATE keys (else SHORT/INTEGER/BIGINT, compared as integers) */
  bool has_empty_key;		/* a build key equal to HJOIN_RTF_EMPTY */
  int val_index;		/* the key's cell in the target's value list (a worker's clone finds it by position) */
};

static UINT64
hjoin_rtf_hash (INT64 v)
{
  UINT64 x = (UINT64) v * 0x9E3779B97F4A7C15ULL;
  return x ^ (x >> 29);
}

/* the slots for keys the first input's rows may hold: the table starts at HJOIN_RTF_START_SLOTS (or the rows' bound
 * below it) and doubles while the distinct keys fill more than half of it, up to two slots per row -- a build of
 * many rows over few keys stays small, and its probes stay in cache */
#define HJOIN_RTF_START_SLOTS (1 << 12)

/* key k into slots of size mask + 1 (k is not HJOIN_RTF_EMPTY): true when it was not there */
static bool
hjoin_rtf_insert (INT64 * slots, UINT64 mask, INT64 k)
{
  UINT64 h;

  for (h = hjoin_rtf_hash (k) & mask; slots[h] != HJOIN_RTF_EMPTY && slots[h] != k; h = (h + 1) & mask)
    {
      ;
    }
  if (slots[h] == HJOIN_RTF_EMPTY)
    {
      slots[h] = k;
      return true;
    }
  return false;
}

/* the filter's slots twice as many, its keys moved: false without the memory (the old slots stay) */
static bool
hjoin_rtf_grow (THREAD_ENTRY * thread_p, HJOIN_RUNTIME_FILTER * rtf)
{
  UINT64 cap = (rtf->mask + 1) * 2, s;
  INT64 *slots = (INT64 *) db_private_alloc (thread_p, sizeof (INT64) * cap);

  if (slots == NULL)
    {
      return false;
    }
  for (s = 0; s < cap; s++)
    {
      slots[s] = HJOIN_RTF_EMPTY;
    }
  for (s = 0; s <= rtf->mask; s++)
    {
      if (rtf->slots[s] != HJOIN_RTF_EMPTY)
	{
	  (void) hjoin_rtf_insert (slots, cap - 1, rtf->slots[s]);
	}
    }
  db_private_free_and_init (thread_p, rtf->slots);
  rtf->slots = slots;
  rtf->mask = cap - 1;
  return true;
}

/* the key as an integer: 1, or 0 for NULL, or -1 for a type the filter does not compare */
static int
hjoin_rtf_key (const DB_VALUE * v, bool is_date, INT64 * out)
{
  if (DB_IS_NULL (v))
    {
      return 0;
    }
  switch (DB_VALUE_TYPE (v))
    {
    case DB_TYPE_SHORT:
      *out = db_get_short (v);
      return is_date ? -1 : 1;
    case DB_TYPE_INTEGER:
      *out = db_get_int (v);
      return is_date ? -1 : 1;
    case DB_TYPE_BIGINT:
      *out = db_get_bigint (v);
      return is_date ? -1 : 1;
    case DB_TYPE_DATE:
      *out = (INT64) * db_get_date (v);
      return is_date ? 1 : -1;
    default:
      return -1;
    }
}

static bool
hjoin_rtf_type_ok (DB_TYPE t, bool * is_date)
{
  *is_date = (t == DB_TYPE_DATE);
  return t == DB_TYPE_SHORT || t == DB_TYPE_INTEGER || t == DB_TYPE_BIGINT || t == DB_TYPE_DATE;
}

/* the cell of target's value list that the outermost scan fetches list column col into, and its position; NULL
 * when the column is anything else (an expression, a nested scan's value, a hidden column).
 *
 * A partitioned class is taken: the cell is the spec's, and every partition fetches into it -- the partition loop
 * (qexec_init_next_partition ()) ends and opens the same spec again for each partition, its regu lists unchanged.
 * The filter is built before the target runs (IS_XASL_INITIAL_STATUS), when the spec's partition list is not up
 * yet: it is filled when the scan opens (qexec_prune_spec ()) and cleared with the block (qexec_clear_xasl ()). */
static DB_VALUE *
hjoin_rtf_target_cell (XASL_NODE * target, int col, int *val_index)
{
  REGU_VARIABLE_LIST r;
  QPROC_DB_VALUE_LIST v;
  ACCESS_SPEC_TYPE *spec = target->spec_list;
  DB_VALUE *cell = NULL;
  int i = 0, n;

  if (target->outptr_list == NULL || target->val_list == NULL || spec == NULL || spec->next != NULL
      || spec->type != TARGET_CLASS)
    {
      return NULL;
    }
  for (r = target->outptr_list->valptrp; r != NULL; r = r->next)
    {
      if (REGU_VARIABLE_IS_FLAGED (&r->value, REGU_VARIABLE_HIDDEN_COLUMN))
	{
	  continue;
	}
      if (i++ == col)
	{
	  if (r->value.type != TYPE_CONSTANT)
	    {
	      return NULL;
	    }
	  cell = r->value.value.dbvalptr;
	  break;
	}
    }
  if (cell == NULL)
    {
      return NULL;
    }
  for (n = 0, v = target->val_list->valp; v != NULL && v->val != cell; v = v->next, n++)
    {
      ;
    }
  if (v == NULL)
    {
      return NULL;
    }
  /* fetched by the outermost spec itself */
  for (i = 0; i < 2; i++)
    {
      for (r =
	   (i == 0) ? ACCESS_SPEC_CLS_SPEC (spec).cls_regu_list_pred : ACCESS_SPEC_CLS_SPEC (spec).cls_regu_list_rest;
	   r != NULL; r = r->next)
	{
	  if (r->value.type == TYPE_ATTR_ID && r->value.vfetch_to == cell)
	    {
	      *val_index = n;
	      return cell;
	    }
	}
    }
  return NULL;
}

/* the target's rows may be dropped one by one: nothing in it counts, numbers or groups them */
static bool
hjoin_rtf_target_ok (XASL_NODE * target)
{
  return target->type == BUILDLIST_PROC && IS_XASL_INITIAL_STATUS (target->status)
    && target->proc.buildlist.groupby_list == NULL && target->proc.buildlist.a_eval_list == NULL
    && target->instnum_pred == NULL && target->ordbynum_pred == NULL && target->limit_row_count == NULL
    && target->connect_by_ptr == NULL && !XASL_IS_FLAGED (target, XASL_LINK_TO_REGU_VARIABLE);
}

XASL_NODE *
hjoin_rtf_first_input (XASL_NODE * hashjoin_xasl, XASL_NODE ** target)
{
  HASHJOIN_PROC_NODE *hj = &hashjoin_xasl->proc.hashjoin;
  XASL_NODE *outer = hj->outer.xasl, *inner = hj->inner.xasl, *first;
  int col, idx;

  *target = NULL;
  hj->rtf_keys = -1;
  if (outer == NULL || inner == NULL || hj->merge_info.ls_column_cnt != 1 || hj->rtf != NULL)
    {
      return NULL;
    }
  switch (hj->merge_info.join_type)
    {
    case JOIN_INNER:
      /* the inner (the plan's build side) runs first and filters the outer, or the other way round when only the
       * inner can take a filter; a first input that turns out big builds none (hjoin_rtf_build ()) */
      first = inner;
      break;
    case JOIN_SEMI:
      /* the outer's rows without a match in the inner leave */
      first = inner;
      break;
    default:
      /* an outer join keeps its unmatched rows, an anti join wants exactly those */
      return NULL;
    }
  for (;;)
    {
      *target = (first == inner) ? outer : inner;
      col = (*target == outer) ? hj->merge_info.ls_outer_column[0] : hj->merge_info.ls_inner_column[0];
      if (IS_XASL_INITIAL_STATUS (first->status) && hjoin_rtf_target_ok (*target)
	  && hjoin_rtf_target_cell (*target, col, &idx) != NULL)
	{
	  break;
	}
      if (hj->merge_info.join_type != JOIN_INNER || first == outer)
	{
	  *target = NULL;
	  return NULL;
	}
      first = outer;
    }
  return first;
}

int
hjoin_rtf_build (THREAD_ENTRY * thread_p, XASL_NODE * hashjoin_xasl, XASL_NODE * first, XASL_NODE * target)
{
  HASHJOIN_PROC_NODE *hj = &hashjoin_xasl->proc.hashjoin;
  QFILE_LIST_ID *list = first->list_id;
  HJOIN_RUNTIME_FILTER *rtf;
  QFILE_LIST_SCAN_ID sid;
  QFILE_TUPLE_RECORD tr = QFILE_TUPLE_RECORD_INITIALIZER;
  TP_DOMAIN *dom;
  DB_VALUE *cell;
  DB_VALUE v;
  SCAN_CODE sc;
  int fcol, tcol, val_index, error = NO_ERROR;
  bool f_date, t_date;
  UINT64 cap, max_cap, s;
  INT64 k;

  /* a cached clone may still carry the filter a worker bound on it in an earlier execution (freed since by that
   * execution's hjoin_rtf_release ()), and the rows it counted: no decline below may leave them on the target */
  target->rtf = NULL;
  target->rtf_val = NULL;
  target->rtf_rows = 0;
  target->rtf_dropped = 0;
  target->rtf_off = 0;
  target->rtf_applied = false;
  fcol = (first == hj->outer.xasl) ? hj->merge_info.ls_outer_column[0] : hj->merge_info.ls_inner_column[0];
  tcol = (target == hj->outer.xasl) ? hj->merge_info.ls_outer_column[0] : hj->merge_info.ls_inner_column[0];
  if (list == NULL || list->tuple_cnt <= 0 || list->tuple_cnt > HJOIN_RTF_MAX_KEYS || fcol >= list->type_list.type_cnt
      || !IS_XASL_INITIAL_STATUS (target->status))
    {
      /* an empty first input empties the join anyway (the caller skips the other one) */
      return NO_ERROR;
    }
  cell = hjoin_rtf_target_cell (target, tcol, &val_index);
  dom = list->type_list.domp[fcol];
  if (cell == NULL || dom == NULL || !hjoin_rtf_type_ok (TP_DOMAIN_TYPE (dom), &f_date))
    {
      return NO_ERROR;
    }
  {
    /* the target's column must compare as the first's does: both integers, or both DATE */
    REGU_VARIABLE_LIST r;
    int i = 0;

    for (r = target->outptr_list->valptrp; r != NULL; r = r->next)
      {
	if (!REGU_VARIABLE_IS_FLAGED (&r->value, REGU_VARIABLE_HIDDEN_COLUMN) && i++ == tcol)
	  {
	    break;
	  }
      }
    if (r == NULL || r->value.domain == NULL || !hjoin_rtf_type_ok (TP_DOMAIN_TYPE (r->value.domain), &t_date)
	|| t_date != f_date)
      {
	return NO_ERROR;
      }
  }

  for (max_cap = 16; max_cap < (UINT64) list->tuple_cnt * 2; max_cap <<= 1)
    {
      ;
    }
  cap = MIN (max_cap, (UINT64) HJOIN_RTF_START_SLOTS);
  /* the leader's: built here, read by the workers through their clones' aliases (hjoin_rtf_bind_clone ()), freed by
   * the leader once they are drained (hjoin_rtf_release ()).  No memory for it is a decline, not an error: the join
   * runs without the filter, so the allocator's error is cleared */
  rtf = (HJOIN_RUNTIME_FILTER *) db_private_alloc (thread_p, sizeof (HJOIN_RUNTIME_FILTER));
  if (rtf == NULL)
    {
      er_clear ();
      return NO_ERROR;
    }
  memset (rtf, 0, sizeof (*rtf));
  rtf->slots = (INT64 *) db_private_alloc (thread_p, sizeof (INT64) * cap);
  if (rtf->slots == NULL)
    {
      db_private_free_and_init (thread_p, rtf);
      er_clear ();
      return NO_ERROR;
    }
  for (s = 0; s < cap; s++)
    {
      rtf->slots[s] = HJOIN_RTF_EMPTY;
    }
  rtf->mask = cap - 1;
  rtf->is_date = f_date;
  rtf->val_index = val_index;

  if (qfile_open_list_scan (list, &sid) != NO_ERROR)
    {
      ASSERT_ERROR_AND_SET (error);
      goto fail;
    }
  db_make_null (&v);
  while ((sc = qfile_scan_list_next (thread_p, &sid, &tr, PEEK)) == S_SUCCESS)
    {
      bool is_null = false;

      if (qfile_slot_read_column_value (&tr, fcol, dom, &v, false, &is_null) != NO_ERROR)
	{
	  ASSERT_ERROR_AND_SET (error);
	  qfile_close_scan (thread_p, &sid);
	  goto fail;
	}
      if (is_null)
	{
	  pr_clear_value (&v);
	  continue;
	}
      if (hjoin_rtf_key (&v, f_date, &k) != 1)
	{
	  /* the column is read in its domain, a type hjoin_rtf_type_ok () took, so every value keys.  One that did
	   * not would leave its key out of the set, and the probe rows with that key would be dropped
	   * (hjoin_rtf_pass ()): the join runs without the filter, as when its memory is not had */
	  assert (false);
	  pr_clear_value (&v);
	  qfile_close_scan (thread_p, &sid);
	  db_private_free_and_init (thread_p, rtf->slots);
	  db_private_free_and_init (thread_p, rtf);
	  return NO_ERROR;
	}
      pr_clear_value (&v);
      if (k == HJOIN_RTF_EMPTY)
	{
	  /* the empty mark itself as a key: kept beside the slots */
	  rtf->n_keys += rtf->has_empty_key ? 0 : 1;
	  rtf->has_empty_key = true;
	  continue;
	}
      if (hjoin_rtf_insert (rtf->slots, rtf->mask, k))
	{
	  rtf->n_keys++;
	  if ((UINT64) rtf->n_keys * 2 > rtf->mask + 1 && rtf->mask + 1 < max_cap && !hjoin_rtf_grow (thread_p, rtf))
	    {
	      /* no memory to grow: a decline, as at the allocation above */
	      qfile_close_scan (thread_p, &sid);
	      er_clear ();
	      db_private_free_and_init (thread_p, rtf->slots);
	      db_private_free_and_init (thread_p, rtf);
	      return NO_ERROR;
	    }
	}
    }
  qfile_close_scan (thread_p, &sid);
  if (sc != S_END)
    {
      /* the list ended in an error, not past its last key: a filter of the keys read so far would drop every probe
       * row whose key was never read, so none is installed */
      ASSERT_ERROR_AND_SET (error);
      goto fail;
    }

  hj->rtf = rtf;
  hj->rtf_target = target;
  hj->rtf_keys = rtf->n_keys;
  hj->rtf_rows = 0;
  hj->rtf_dropped = 0;
  hj->rtf_off = 0;
  hj->rtf_applied = false;
  target->rtf = rtf;
  target->rtf_val = cell;
  return NO_ERROR;

fail:
  db_private_free_and_init (thread_p, rtf->slots);
  db_private_free_and_init (thread_p, rtf);
  return error;
}

bool
hjoin_rtf_contains (const HJOIN_RUNTIME_FILTER * rtf, INT64 key)
{
  UINT64 h;

  if (key == HJOIN_RTF_EMPTY)
    {
      return rtf->has_empty_key;
    }
  for (h = hjoin_rtf_hash (key) & rtf->mask; rtf->slots[h] != HJOIN_RTF_EMPTY; h = (h + 1) & rtf->mask)
    {
      if (rtf->slots[h] == key)
	{
	  return true;
	}
    }
  return false;
}

void
hjoin_rtf_contains_n (const HJOIN_RUNTIME_FILTER * rtf, const INT64 * keys, int n, unsigned char *hit)
{
  UINT64 h[64];
  int i, j, m;

  for (i = 0; i < n; i += m)
    {
      m = MIN (n - i, 64);
      for (j = 0; j < m; j++)
	{
	  h[j] = hjoin_rtf_hash (keys[i + j]) & rtf->mask;
	  __builtin_prefetch (&rtf->slots[h[j]]);
	}
      for (j = 0; j < m; j++)
	{
	  INT64 k = keys[i + j];
	  UINT64 s;

	  if (k == HJOIN_RTF_EMPTY)
	    {
	      hit[i + j] = rtf->has_empty_key;
	      continue;
	    }
	  hit[i + j] = 0;
	  for (s = h[j]; rtf->slots[s] != HJOIN_RTF_EMPTY; s = (s + 1) & rtf->mask)
	    {
	      if (rtf->slots[s] == k)
		{
		  hit[i + j] = 1;
		  break;
		}
	    }
	}
    }
}

/* The node's sample is complete (HJOIN_RTF_PROBE_SAMPLE rows checked): a filter that dropped fewer than one row in
 * eight of them costs its lookup per row for little, and leaves the node -- this node only: the filter stays for
 * the other nodes that share it (a worker's clone, the leader's node) and is freed by hjoin_rtf_release () as
 * before.  The rows checked so far stay counted; rtf_off records when it left, for the trace. */
bool
hjoin_rtf_sample (XASL_NODE * xasl)
{
  if (xasl->rtf != NULL && xasl->rtf_dropped * 8 < xasl->rtf_rows)
    {
      xasl->rtf_off = xasl->rtf_rows;
      xasl->rtf = NULL;
      return true;
    }
  return false;
}

bool
hjoin_rtf_is_date (const HJOIN_RUNTIME_FILTER * rtf)
{
  return rtf->is_date;
}

/* A lookup only: the filter is read by every worker at once and written by none of them.  The caller counts the
 * row on its own XASL node (rtf_rows, and rtf_dropped on false) -- the leader's node on the row path, a worker's
 * clone, merged once by hjoin_rtf_unbind_clone () -- so no two threads write one word per row. */
bool
hjoin_rtf_pass (const HJOIN_RUNTIME_FILTER * rtf, const DB_VALUE * key)
{
  INT64 k = 0;
  int got = hjoin_rtf_key (key, rtf->is_date, &k);

  if (got < 0)
    {
      /* a value the filter does not compare: the join decides */
      return true;
    }
  /* no build row has the key (a NULL key matches none either) */
  return got == 1 && hjoin_rtf_contains (rtf, k);
}

void
hjoin_rtf_bind_clone (XASL_NODE * clone, const XASL_NODE * orig)
{
  QPROC_DB_VALUE_LIST v;
  int n;

  clone->rtf = NULL;
  clone->rtf_val = NULL;
  clone->rtf_rows = 0;
  clone->rtf_dropped = 0;
  clone->rtf_off = 0;
  clone->rtf_applied = false;
  if (orig->rtf == NULL || clone->val_list == NULL)
    {
      return;
    }
  for (n = 0, v = clone->val_list->valp; v != NULL && n < orig->rtf->val_index; v = v->next, n++)
    {
      ;
    }
  if (v != NULL)
    {
      clone->rtf = orig->rtf;
      clone->rtf_val = v->val;
    }
}

/* The worker's clone goes back to the xcache clone pool: the leader's filter must not go with it.  The rows the
 * worker counted on the clone (hjoin_rtf_pass ()'s callers, the batch leaf) join the leader's node here, once per
 * task -- the one place several threads add to the same words; the leader reads them after wait_for_workers ()
 * (hjoin_rtf_release ()). */
void
hjoin_rtf_unbind_clone (XASL_NODE * clone, XASL_NODE * orig)
{
  /* rtf_val marks a clone that was bound: its rtf is NULL once hjoin_rtf_sample () took the filter off it, and
   * what it counted until then is the leader's all the same */
  if (clone->rtf_val != NULL && orig != NULL)
    {
      __atomic_add_fetch (&orig->rtf_rows, clone->rtf_rows, __ATOMIC_RELAXED);
      __atomic_add_fetch (&orig->rtf_dropped, clone->rtf_dropped, __ATOMIC_RELAXED);
      __atomic_add_fetch (&orig->rtf_off, clone->rtf_off, __ATOMIC_RELAXED);
      if (clone->rtf_applied)
	{
	  __atomic_store_n (&orig->rtf_applied, true, __ATOMIC_RELAXED);
	}
    }
  clone->rtf = NULL;
  clone->rtf_val = NULL;
  clone->rtf_rows = 0;
  clone->rtf_dropped = 0;
  clone->rtf_off = 0;
  clone->rtf_applied = false;
}

void
hjoin_rtf_release (THREAD_ENTRY * thread_p, XASL_NODE * hashjoin_xasl)
{
  HASHJOIN_PROC_NODE *hj = &hashjoin_xasl->proc.hashjoin;
  /* called once the target's scans are closed -- qexec_end_mainblock_iterations () after the aptr loop, or
   * qexec_clear_xasl () after the target's own error exit closed them -- so every worker that shared this
   * filter (hjoin_rtf_bind_clone ()) has been drained (wait_for_workers ()) and has dropped its alias
   * (hjoin_rtf_unbind_clone () in finalize ()): the target node's counters -- its own rows and the workers' merged
   * in -- are read plain, and nothing points at the freed filter */
  HJOIN_RUNTIME_FILTER *rtf = hj->rtf;
  XASL_NODE *target = hj->rtf_target;	/* remembered at the build: the node's own rtf may be NULL by now
					 * (hjoin_rtf_sample () took the filter off it) */

  if (rtf == NULL)
    {
      return;
    }
  if (target != NULL)
    {
      hj->rtf_rows = target->rtf_rows;
      hj->rtf_dropped = target->rtf_dropped;
      hj->rtf_off = target->rtf_off;
      hj->rtf_applied = target->rtf_applied;
      target->rtf = NULL;
      target->rtf_val = NULL;
    }
  db_private_free_and_init (thread_p, rtf->slots);
  db_private_free_and_init (thread_p, rtf);
  hj->rtf = NULL;
  hj->rtf_target = NULL;
}

/*
 * Build input hashes (HJOIN_PREHASH)
 */

/* the first capacity of the hash array, in tuples; it doubles from there */
#define HJOIN_PREHASH_INITIAL_CAP (1024)

/* The input's tuples reach its list each through qexec_end_one_iteration (), in the order its scans produce them,
 * and stay there in that order: nothing groups, sorts, numbers into a top-n or replaces the list afterwards. */
static bool
hjoin_prehash_input_ok (XASL_NODE * input)
{
  return input->type == BUILDLIST_PROC && IS_XASL_INITIAL_STATUS (input->status) && input->hj_prehash == NULL
    && input->proc.buildlist.groupby_list == NULL && input->proc.buildlist.a_eval_list == NULL
    && input->orderby_list == NULL && input->option != Q_DISTINCT && input->topn_items == NULL
    && input->connect_by_ptr == NULL && input->selected_upd_list == NULL && input->scan_op_type == S_SELECT
    && !XASL_IS_FLAGED (input, XASL_LINK_TO_REGU_VARIABLE);
}

/*
 * hjoin_prehash_arm () - arm the input the join builds from to take its tuples' key hashes as they are written
 *   return: none (an input that does not qualify is left as it is: the build reads its keys)
 *   thread_p(in): the thread that runs the join's block, and so its inputs' serial execution and the join
 *   hashjoin_xasl(in): the join, before its inputs run
 *
 * The input is the one the plan builds from: the inner, the outer for a right outer join (hjoin_init_context ()).
 * An inner join builds from the outer instead when the outer turns out the smaller; that build reads its keys.
 */
void
hjoin_prehash_arm (THREAD_ENTRY * thread_p, XASL_NODE * hashjoin_xasl)
{
  HASHJOIN_PROC_NODE *hj = &hashjoin_xasl->proc.hashjoin;
  HJOIN_PREHASH *ph = &hj->prehash;
  XASL_NODE *input;
  const int *key_cols;

  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }

  /* an earlier execution of the node that never reached its join */
  hjoin_prehash_release (thread_p, ph);

  if (hj->merge_info.join_type == JOIN_RIGHT)
    {
      input = hj->outer.xasl;
      key_cols = hj->merge_info.ls_outer_column;
    }
  else
    {
      input = hj->inner.xasl;
      key_cols = hj->merge_info.ls_inner_column;
    }
  if (input == NULL || key_cols == NULL || hj->merge_info.ls_column_cnt <= 0 || !hjoin_prehash_input_ok (input))
    {
      return;
    }
  if (hj->domain_info.decided)
    {
      /* the key converters were decided at unpack: a build that converts a key of this input into the keys' common
       * domain hashes the converted value, never the written one (hjoin_prehash_for_build ()) -- known before any
       * tuple is written, so the input is not armed */
      const HASHJOIN_INPUT_DOMAIN_INFO *di =
	(input == hj->outer.xasl) ? &hj->domain_info.outer : &hj->domain_info.inner;
      int k;

      for (k = 0; di->converters != NULL && k < hj->merge_info.ls_column_cnt; k++)
	{
	  if (di->converters[k] != NULL)
	    {
	      return;
	    }
	}
    }

  ph->input = input;
  ph->owner = thread_p;
  ph->key_cols = key_cols;
  ph->key_cnt = hj->merge_info.ls_column_cnt;
  ph->valid = true;
  ph->tfile = NULL;
  ph->cnt = 0;
  ph->null_cnt = 0;
  ph->mem_limit = (UINT64) prm_get_bigint_value (PRM_ID_MAX_HASH_LIST_SCAN_SIZE);
  /* the join builds one context only up to this many build tuples (hjoin_check_partition ()): past it the armed
   * input's hashes cannot be the build's -- an inner join builds from its smaller input, another type from the
   * input armed here */
  ph->max_cnt = hjoin_single_context_max_tuples (ph->mem_limit);
  input->hj_prehash = ph;
}

/*
 * hjoin_prehash_release () - free the hashes and disarm the input
 *   return: none
 *   thread_p(in): the thread that armed it (the join's, or the node's clear)
 *   ph(in/out): the join's HJOIN_PREHASH
 */
void
hjoin_prehash_release (THREAD_ENTRY * thread_p, HJOIN_PREHASH * ph)
{
  if (ph->input != NULL)
    {
      if (ph->input->hj_prehash == ph)
	{
	  ph->input->hj_prehash = NULL;
	}
      ph->input = NULL;
    }
  if (ph->hashes != NULL)
    {
      db_private_free_and_init (thread_p, ph->hashes);
    }
  if (ph->null_rows != NULL)
    {
      db_private_free_and_init (thread_p, ph->null_rows);
    }
  ph->owner = NULL;
  ph->valid = false;
  ph->tfile = NULL;
  ph->cnt = 0;
  ph->cap = 0;
  ph->null_cnt = 0;
  ph->null_cap = 0;
}

/* the hashes no longer stand for the input's list: taken off the input too, so its later tuples make no call
 * (qexec_end_one_iteration () tests input->hj_prehash); hjoin_prehash_release () still frees the arrays through ph */
static void
hjoin_prehash_invalidate (HJOIN_PREHASH * ph)
{
  ph->valid = false;
  if (ph->input != NULL && ph->input->hj_prehash == ph)
    {
      ph->input->hj_prehash = NULL;
    }
}

/*
 * hjoin_prehash_drop () - the input wrote a tuple whose hash it did not take: its hashes no longer stand for its list
 *   return: none
 *   input(in): an armed input
 */
void
hjoin_prehash_drop (XASL_NODE * input)
{
  assert (input->hj_prehash != NULL);
  hjoin_prehash_invalidate (input->hj_prehash);
}

/* an array of elem_size-byte elements, doubled: the new array (*cap updated), or NULL with the hashes dropped past
 * the hash list scan's memory limit or when there is no memory -- not an error: the build reads the keys.  On NULL
 * the old array stays as it was, freed by hjoin_prehash_release (). */
static void *
hjoin_prehash_grow (THREAD_ENTRY * thread_p, HJOIN_PREHASH * ph, void *array, INT64 * cap, size_t elem_size)
{
  INT64 new_cap = (*cap == 0) ? HJOIN_PREHASH_INITIAL_CAP : *cap * 2;
  void *new_array;

  if ((UINT64) new_cap * elem_size > ph->mem_limit)
    {
      hjoin_prehash_invalidate (ph);
      return NULL;
    }
  if (array == NULL)
    {
      new_array = db_private_alloc (thread_p, (size_t) new_cap * elem_size);
    }
  else
    {
      new_array = db_private_realloc (thread_p, array, (size_t) new_cap * elem_size);
    }
  if (new_array == NULL)
    {
      er_clear ();
      hjoin_prehash_invalidate (ph);
      return NULL;
    }
  *cap = new_cap;
  return new_array;
}

/*
 * hjoin_prehash_value_ok () - the value, read back from its column of the list, hashes as it does now
 *   return: true when mht_get_hash_number () gives the value and the one the build reads back from the list
 *	     (qfile_slot_read_column_value () with the column's domain, hjoin_fetch_key () without coercion) the same
 *	     number; false for every other value
 *   v(in): the value the list's column was written from, after the write
 *   dom(in): the column's domain in the list
 *
 * The list writes the value with its own type (qfile_tuple_put_value ()); the build reads the column back with the
 * column's domain.  With the two types the same:
 *   - INTEGER, SMALLINT, BIGINT, DATE, TIME, TIMESTAMP, DATETIME: fixed-size bits written and read back as they are;
 *     the hash is of those bits.
 *   - NUMERIC of the column's fixed precision and scale: the digits are written without their leading zero bytes
 *     and read back zero-filled into the same 17 bytes, with the precision and scale the write recorded (the
 *     value's) and as a fixed numeric (the column's precision); the hash is of the 17 bytes, a fixed numeric's not
 *     normalized (mr_data_writeval_numeric (), mr_data_readval_numeric (), db_make_numeric ()).
 *   - CHAR, VARCHAR with the column's collation: the bytes are written as the value holds them after the write (a
 *     CHAR is padded in the value itself first), compressed or not, and read back as those bytes with the column's
 *     collation; the hash is of the bytes up to their trailing spaces, by the collation.
 */
static bool
hjoin_prehash_value_ok (const DB_VALUE * v, const TP_DOMAIN * dom)
{
  DB_TYPE type = DB_VALUE_DOMAIN_TYPE (v);

  if (dom == NULL || type != TP_DOMAIN_TYPE (dom))
    {
      return false;
    }
  switch (type)
    {
    case DB_TYPE_INTEGER:
    case DB_TYPE_SMALLINT:
    case DB_TYPE_BIGINT:
    case DB_TYPE_DATE:
    case DB_TYPE_TIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_DATETIME:
      return true;

    case DB_TYPE_NUMERIC:
      return dom->precision != DB_DEFAULT_NUMERIC_PRECISION && db_value_precision (v) == dom->precision
	&& db_value_scale (v) == dom->scale;

    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
      /* a key's collation is never left to its values (domain_decide_hash_join_key) */
      assert (TP_DOMAIN_COLLATION_FLAG (dom) == TP_DOMAIN_COLL_NORMAL);
      return db_get_string_collation (v) == TP_DOMAIN_COLLATION (dom);

    default:
      return false;
    }
}

/*
 * hjoin_prehash_append () - the tuple the input just wrote to its list: its key hash, or its NULL-key mark
 *   return: none (a tuple it cannot hash drops the input's hashes: the build reads the keys)
 *   thread_p(in): the thread that wrote the tuple
 *   input(in): an armed input, its tuple descriptor still holding the values the tuple was written from
 *
 * The hash is qdata_hash_scan_key ()'s over the key values in key order (qdata_hash_scan_key_step (), the same
 * step, with the build's table size UINT_MAX), its file-method step left to the build; a tuple with a NULL key is
 * marked, as hjoin_fetch_key () has the build skip it.
 */
void
hjoin_prehash_append (THREAD_ENTRY * thread_p, XASL_NODE * input)
{
  HJOIN_PREHASH *ph = input->hj_prehash;
  QFILE_LIST_ID *list_id = input->list_id;
  QFILE_TUPLE_DESCRIPTOR *descr;
  DB_VALUE *v;
  unsigned int hash_val = 0;
  int k, col;

  assert (ph != NULL && ph->input == input);
  if (!ph->valid)
    {
      return;
    }
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  if (thread_p != ph->owner || list_id == NULL)
    {
      /* written by another thread (a parallel subquery's worker): the arrays are the owner's, and so is the input's
       * pointer -- only the flag is lowered here */
      ph->valid = false;
      return;
    }
  if (ph->cnt >= ph->max_cnt)
    {
      hjoin_prehash_invalidate (ph);
      return;
    }
  if (ph->cnt == 0)
    {
      ph->tfile = list_id->tfile_vfid;
    }
  else if (ph->tfile != list_id->tfile_vfid)
    {
      hjoin_prehash_invalidate (ph);
      return;
    }
  if (ph->cnt == ph->cap)
    {
      UINT32 *hashes = (UINT32 *) hjoin_prehash_grow (thread_p, ph, ph->hashes, &ph->cap, sizeof (UINT32));

      if (hashes == NULL)
	{
	  return;
	}
      ph->hashes = hashes;
    }

  descr = &list_id->tpl_descr;
  for (k = 0; k < ph->key_cnt; k++)
    {
      col = ph->key_cols[k];
      if (col < 0 || col >= descr->f_cnt || col >= list_id->type_list.type_cnt)
	{
	  hjoin_prehash_invalidate (ph);
	  return;
	}
      v = descr->f_valp[col];
      if (DB_IS_NULL (v))
	{
	  /* the build skips the tuple at its first NULL key */
	  if (ph->null_cnt == ph->null_cap)
	    {
	      INT64 *null_rows = (INT64 *) hjoin_prehash_grow (thread_p, ph, ph->null_rows, &ph->null_cap,
							       sizeof (INT64));

	      if (null_rows == NULL)
		{
		  return;
		}
	      ph->null_rows = null_rows;
	    }
	  ph->null_rows[ph->null_cnt++] = ph->cnt;
	  ph->hashes[ph->cnt++] = 0;
	  return;
	}
      if (!hjoin_prehash_value_ok (v, list_id->type_list.domp[col]))
	{
	  hjoin_prehash_invalidate (ph);
	  return;
	}
      hash_val = qdata_hash_scan_key_step (hash_val, v, UINT_MAX);
    }
  ph->hashes[ph->cnt++] = hash_val;
}

/*
 * hjoin_prehash_for_build () - the hashes the single build reads instead of the keys, if they stand for its list
 *   return: the join's HJOIN_PREHASH, or NULL: the build reads the keys
 *   thread_p(in): the join's thread
 *   manager(in), context(in): the single context, its build input chosen (hjoin_init_context ())
 *
 * They stand for the list when its input was the one armed and is the one built from, every tuple of the list has
 * its hash or its NULL mark in write order (as many as the list has tuples, all appended by the thread that armed
 * them, to this list file), and the build reads every key without conversion (hjoin_fetch_key () reads a key in
 * the column's own domain unless the input has a converter for it into the keys' common domain) -- the domains the
 * hashes were taken with.
 */
static HJOIN_PREHASH *
hjoin_prehash_for_build (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager, HASHJOIN_CONTEXT * context)
{
  HJOIN_PREHASH *ph = manager->prehash;
  HASHJOIN_FETCH_INFO *build = context->build;
  QFILE_LIST_ID *list_id = build->list_id;
  int k;

  if (ph == NULL || !ph->valid || ph->input == NULL || ph->owner != thread_p || context != &manager->single_context
      || manager->single_context.child_cnt != 0)
    {
      return NULL;
    }
  if (list_id == NULL || list_id != ph->input->list_id || ph->cnt != list_id->tuple_cnt
      || ph->tfile != list_id->tfile_vfid)
    {
      return NULL;
    }
  if (ph->key_cnt != manager->key_cnt || ph->key_cols != build->input->value_indexes)
    {
      return NULL;
    }
  for (k = 0; k < ph->key_cnt; k++)
    {
      assert (build->input->domains[k] == list_id->type_list.domp[ph->key_cols[k]]);
      if (build->input->converters != NULL && build->input->converters[k] != NULL)
	{
	  /* the build converts this key into the keys' common domain before it hashes it */
	  return NULL;
	}
    }
  return ph;
}

/*
 * hjoin_prehash_done () - the input's hashes past the one build that could read them
 *   return: none
 *   thread_p(in): the thread running the join
 *   manager(in/out): the join
 *
 * The single build is done, or the join split into partitions, each built from a list of its own: the arrays go
 * now instead of with the join (hjoin_clear_manager ()), so that they are not held through the probe.  Only the
 * thread that armed them frees them (hjoin_prehash_arm ()); another leaves them to the join's clear.
 */
static void
hjoin_prehash_done (THREAD_ENTRY * thread_p, HASHJOIN_MANAGER * manager)
{
  if (manager->prehash != NULL && manager->prehash->owner == thread_p)
    {
      hjoin_prehash_release (thread_p, manager->prehash);
      manager->prehash = NULL;
    }
}

#if !defined (NDEBUG)
/*
 * hjoin_prehash_check () - the build's own read and hash of the tuple's keys against what the hashes say
 *   return: NO_ERROR, or the read's error
 */
static int
hjoin_prehash_check (THREAD_ENTRY * thread_p, HASHJOIN_FETCH_INFO * build, HASH_SCAN_KEY * key, bool is_null_row,
		     UINT32 hash_key, HASH_METHOD hash_method)
{
  bool need_skip_next = false;
  int error;

  error = hjoin_fetch_key (thread_p, build, &build->tuple_record, key, NULL /* compare_key */ , &need_skip_next);
  if (error != NO_ERROR)
    {
      return error;
    }
  assert (need_skip_next == is_null_row);
  assert (is_null_row
	  || qdata_hash_scan_key (key, UINT_MAX, hash_method) == qdata_hash_scan_key_finish (hash_key, hash_method));
  return NO_ERROR;
}
#endif /* !NDEBUG */

#endif /* SERVER_MODE || SA_MODE */
